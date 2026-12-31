// SPDX-License-Identifier: GPL-3.0-or-later
#include "waiting.h"
#include "diagnostic_protocol.h"
#include "log.h"
#include "membership.h"
#include "pairing.h"
#include "protocol.h"
#include "source_allowlist.h"
#include "util.h"
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define REQUEST_TIMEOUT_MS 5000u
#define JOIN_TIMEOUT_MS 30000u
#define CLI_MAX 4
#define CONNECTION_MAX (CLI_MAX + 8)

typedef struct
{
    lcs_config_bootstrap_t *bootstrap;
    const lcs_config_t *cfg;
    char error[256];
} waiting_t;

typedef struct
{
    int fd;
    bool peer;
    uint64_t deadline;               /* For everything the other side sends. */
    size_t used;
    unsigned char *frame;
    char *package;                   /* Join data received so far. */
    uint32_t total, received;
} connection_t;

enum { SERVE_CLOSE, SERVE_DONE, SERVE_MORE };

static void send_text(int fd, uint16_t type, uint32_t seq, char *text)
{
    if (text) (void)lcs_write_frame(fd, type, seq, text, (uint32_t)strlen(text));
    free(text);
}

static void send_result(int fd, uint16_t type, uint32_t seq, uint16_t code, const char *detail)
{
    unsigned char payload[6u + LCS_DIAGNOSTIC_SIZE]; size_t length;
    lcs_diagnostic_t diagnostic;
    lcs_diagnostic_set(&diagnostic, code, NULL, NULL, detail);
    if (!lcs_cli_result_encode(payload, sizeof(payload), &length, code == LCS_DIAG_OK ? 0 : -1, &diagnostic))
        (void)lcs_write_frame(fd, type, seq, payload, (uint32_t)length);
}

static int serve_cli(waiting_t *waiting, int fd, const lcs_frame_header_t *header, const unsigned char *payload)
{
    if (header->type != LCS_MSG_CLUSTER_INIT_REQ)
    {
        send_result(fd, LCS_MSG_ERROR, header->seq, LCS_DIAG_WAITING, NULL);
        return SERVE_CLOSE;
    }
    char address[LCS_ADDR_MAX + 1] = "";
    if (header->length > LCS_ADDR_MAX)
    {
        send_result(fd, LCS_MSG_ERROR, header->seq, LCS_DIAG_INVALID_REQUEST, NULL);
        return SERVE_CLOSE;
    }
    memcpy(address, payload, header->length);
    address[header->length] = 0;
    if (lcs_membership_create(waiting->bootstrap, waiting->cfg, address, waiting->error, sizeof(waiting->error)))
    {
        lcs_log_error("cannot create cluster %s: %s", waiting->cfg->cluster_name, waiting->error);
        send_result(fd, LCS_MSG_ERROR, header->seq, LCS_DIAG_CLUSTER_INIT_FAILED, waiting->error);
        return SERVE_CLOSE;
    }
    lcs_log_info("created cluster %s", waiting->cfg->cluster_name);
    send_result(fd, LCS_MSG_CLUSTER_INIT_RESP, header->seq, LCS_DIAG_OK, NULL);
    return SERVE_DONE;
}

static int receive_join(waiting_t *waiting, connection_t *connection, const lcs_frame_header_t *header, const unsigned char *payload)
{
    lcs_buf_reader_t reader; uint32_t size, offset;
    int result = -1;
    snprintf(waiting->error, sizeof(waiting->error), "incomplete join data");
    lcs_buf_reader_init(&reader, payload, header->length);
    if (header->type == LCS_MSG_JOIN_CHUNK && !lcs_buf_get_u32(&reader, &size) && !lcs_buf_get_u32(&reader, &offset) &&
        size && size <= LCS_JOIN_PACKAGE_MAX && (!connection->package || size == connection->total) &&
        offset == connection->received && reader.off < reader.len && reader.len - reader.off <= size - offset)
    {
        if (!connection->package) connection->deadline += JOIN_TIMEOUT_MS;
        if (connection->package || (connection->package = malloc(size)))
        {
            connection->total = size;
            memcpy(connection->package + offset, payload + reader.off, reader.len - reader.off);
            connection->received += (uint32_t)(reader.len - reader.off);
            if (connection->received < size) return SERVE_MORE;
            result = lcs_membership_join(waiting->bootstrap, waiting->cfg, connection->package, size, waiting->error, sizeof(waiting->error));
        }
    }
    if (result) lcs_log_error("cannot join cluster %s: %s", waiting->cfg->cluster_name, waiting->error);
    else lcs_log_info("joining cluster %s", waiting->cfg->cluster_name);
    send_result(connection->fd, LCS_MSG_JOIN_RESULT, header->seq, result ? LCS_DIAG_JOIN_FAILED : LCS_DIAG_OK, result ? waiting->error : NULL);
    return result ? SERVE_CLOSE : SERVE_DONE;
}

static int serve_peer(waiting_t *waiting, connection_t *connection, const lcs_frame_header_t *header, const unsigned char *payload)
{
    if (header->type == LCS_MSG_JOIN_CHUNK || connection->package) return receive_join(waiting, connection, header, payload);
    if (header->type != LCS_MSG_PAIR_QUERY) return SERVE_CLOSE; /* Former peers may still try to connect. */
    char name[LCS_NAME_MAX + 1] = "", key[LCS_UUID_SIZE] = "";
    bool usable = !lcs_membership_host_name(waiting->cfg, name, waiting->error, sizeof(waiting->error)) &&
        !lcs_membership_pair_key(&waiting->bootstrap->state, key, waiting->error, sizeof(waiting->error));
    send_text(connection->fd, LCS_MSG_PAIR_INFO, header->seq,
        lcs_pairing_answer(waiting->cfg, name, key, NULL, usable ? NULL : waiting->error, payload, header->length));
    return SERVE_CLOSE;
}

static void close_connection(connection_t *connection)
{
    if (connection->fd >= 0) close(connection->fd);
    free(connection->frame); free(connection->package);
    *connection = (connection_t){.fd = -1};
}

static void accept_connection(const waiting_t *waiting, int listener, bool peer, connection_t *connection)
{
    struct sockaddr_storage source; socklen_t source_len = sizeof(source);
    int fd = accept4(listener, (struct sockaddr *)&source, &source_len, SOCK_CLOEXEC);
    if (fd < 0) return;
    struct timeval timeout = {.tv_sec = REQUEST_TIMEOUT_MS / 1000u}; /* Answers are short; nothing is read while blocked. */
    *connection = (connection_t){.fd = fd, .peer = peer, .deadline = lcs_now_ms() + REQUEST_TIMEOUT_MS,
        .frame = malloc(sizeof(lcs_frame_header_t) + LCS_MAX_FRAME)};
    if ((peer && !lcs_source_allowlist_contains(&waiting->cfg->source_allowlist, (const struct sockaddr *)&source)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) || !connection->frame)
        close_connection(connection);
}

/* Read what has arrived, and handle the frame when it is complete. */
static int serve(waiting_t *waiting, connection_t *connection)
{
    lcs_frame_header_t header = {0};
    size_t wanted = sizeof(header);
    for (;;)
    {
        if (connection->used >= sizeof(header))
        {
            if (lcs_decode_frame_header(connection->frame, &header, LCS_MAX_FRAME)) return SERVE_CLOSE;
            wanted = sizeof(header) + header.length;
        }
        if (connection->used == wanted) break;
        ssize_t n = recv(connection->fd, connection->frame + connection->used, wanted - connection->used, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return SERVE_MORE;
        if (n <= 0) return SERVE_CLOSE;
        connection->used += (size_t)n;
    }
    connection->used = 0;
    const unsigned char *payload = connection->frame + sizeof(header);
    return connection->peer ? serve_peer(waiting, connection, &header, payload) : serve_cli(waiting, connection->fd, &header, payload);
}

/* Several connections are served at once, so that a slow one blocks nobody. */
static bool serve_all(waiting_t *waiting, connection_t connections[CONNECTION_MAX], const int listeners[2])
{
    struct pollfd fds[CONNECTION_MAX + 2];
    int unused[2] = {-1, -1};
    for (int i = 0; i < CONNECTION_MAX; i++)
    {
        fds[i] = (struct pollfd){.fd = connections[i].fd, .events = POLLIN};
        if (connections[i].fd < 0) unused[i >= CLI_MAX] = i;
    }
    for (int i = 0; i < 2; i++)
        fds[CONNECTION_MAX + i] = (struct pollfd){.fd = unused[i] < 0 ? -1 : listeners[i], .events = POLLIN};
    int ready = poll(fds, CONNECTION_MAX + 2, 1000);
    bool done = false;
    for (int i = 0; i < CONNECTION_MAX && !done; i++)
    {
        if (connections[i].fd < 0) continue;
        int result = ready > 0 && fds[i].revents ? serve(waiting, &connections[i]) : SERVE_MORE;
        done = result == SERVE_DONE;
        if (result != SERVE_MORE || lcs_now_ms() >= connections[i].deadline) close_connection(&connections[i]);
    }
    for (int i = 0; i < 2 && !done; i++)
        if (ready > 0 && (fds[CONNECTION_MAX + i].revents & POLLIN))
            accept_connection(waiting, listeners[i], i == 1, &connections[unused[i]]);
    return done;
}

int lcs_waiting_run(lcs_config_bootstrap_t *bootstrap, const lcs_config_t *cfg, int cli_fd, int tcp_fd,
                    const volatile sig_atomic_t *stop)
{
    waiting_t waiting = {.bootstrap = bootstrap, .cfg = cfg};
    char name[LCS_NAME_MAX + 1];
    if (lcs_membership_host_name(cfg, name, waiting.error, sizeof(waiting.error))) lcs_log_warn("%s", waiting.error);
    else lcs_log_info("%s is not part of a cluster; waiting to be added to cluster %s", name, cfg->cluster_name);
    const int listeners[2] = {cli_fd, tcp_fd};
    connection_t connections[CONNECTION_MAX];
    for (int i = 0; i < CONNECTION_MAX; i++) connections[i] = (connection_t){.fd = -1};
    bool done = false;
    while (!*stop && !done) done = serve_all(&waiting, connections, listeners);
    for (int i = 0; i < CONNECTION_MAX; i++) close_connection(&connections[i]);
    return done;
}
