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

typedef struct
{
    lcs_config_bootstrap_t *bootstrap;
    const lcs_config_t *cfg;
    char error[256];
} waiting_t;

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
        return 0;
    }
    char address[LCS_ADDR_MAX + 1] = "";
    if (header->length > LCS_ADDR_MAX)
    {
        send_result(fd, LCS_MSG_ERROR, header->seq, LCS_DIAG_INVALID_REQUEST, NULL);
        return 0;
    }
    memcpy(address, payload, header->length);
    address[header->length] = 0;
    if (lcs_membership_create(waiting->bootstrap, waiting->cfg, address, waiting->error, sizeof(waiting->error)))
    {
        lcs_log_error("cannot create cluster %s: %s", waiting->cfg->cluster_name, waiting->error);
        send_result(fd, LCS_MSG_ERROR, header->seq, LCS_DIAG_CLUSTER_INIT_FAILED, waiting->error);
        return 0;
    }
    lcs_log_info("created cluster %s", waiting->cfg->cluster_name);
    send_result(fd, LCS_MSG_CLUSTER_INIT_RESP, header->seq, LCS_DIAG_OK, NULL);
    return 1;
}

static int receive_join(waiting_t *waiting, int fd, lcs_frame_header_t *header, unsigned char *payload)
{
    uint64_t deadline = lcs_now_ms() + JOIN_TIMEOUT_MS;
    char *package = NULL; uint32_t total = 0, used = 0;
    int result = -1;
    snprintf(waiting->error, sizeof(waiting->error), "incomplete join data");
    for (;;)
    {
        lcs_buf_reader_t reader; uint32_t size, offset;
        lcs_buf_reader_init(&reader, payload, header->length);
        if (header->type != LCS_MSG_JOIN_CHUNK || lcs_buf_get_u32(&reader, &size) || lcs_buf_get_u32(&reader, &offset) ||
            !size || size > LCS_JOIN_PACKAGE_MAX || (package && size != total) || offset != used || reader.off == reader.len ||
            reader.len - reader.off > size - offset) break;
        if (!package && !(package = malloc(size))) break;
        total = size;
        memcpy(package + used, payload + reader.off, reader.len - reader.off);
        used += (uint32_t)(reader.len - reader.off);
        if (used == total)
        {
            result = lcs_membership_join(waiting->bootstrap, waiting->cfg, package, total, waiting->error, sizeof(waiting->error));
            break;
        }
        if (lcs_now_ms() >= deadline || lcs_read_frame(fd, header, payload, LCS_MAX_FRAME) <= 0) break;
    }
    free(package);
    if (result) lcs_log_error("cannot join cluster %s: %s", waiting->cfg->cluster_name, waiting->error);
    else lcs_log_info("joining cluster %s", waiting->cfg->cluster_name);
    send_result(fd, LCS_MSG_JOIN_RESULT, header->seq, result ? LCS_DIAG_JOIN_FAILED : LCS_DIAG_OK, result ? waiting->error : NULL);
    return result ? 0 : 1;
}

static int serve_peer(waiting_t *waiting, int fd, lcs_frame_header_t *header, unsigned char *payload)
{
    if (header->type == LCS_MSG_JOIN_CHUNK) return receive_join(waiting, fd, header, payload);
    if (header->type != LCS_MSG_PAIR_QUERY) return 0; /* Former peers may still try to connect. */
    char name[LCS_NAME_MAX + 1] = "", key[LCS_UUID_SIZE] = "";
    bool usable = !lcs_membership_host_name(waiting->cfg, name, waiting->error, sizeof(waiting->error)) &&
        !lcs_membership_pair_key(&waiting->bootstrap->state, key, waiting->error, sizeof(waiting->error));
    send_text(fd, LCS_MSG_PAIR_INFO, header->seq,
        lcs_pairing_answer(waiting->cfg, name, key, NULL, usable ? NULL : waiting->error, payload, header->length));
    return 0;
}

static int serve(waiting_t *waiting, int listener, bool peer)
{
    struct sockaddr_storage source; socklen_t source_len = sizeof(source);
    int fd = accept4(listener, (struct sockaddr *)&source, &source_len, SOCK_CLOEXEC);
    if (fd < 0) return 0;
    int result = 0;
    struct timeval timeout = {.tv_sec = REQUEST_TIMEOUT_MS / 1000u};
    static unsigned char payload[LCS_MAX_FRAME]; lcs_frame_header_t header;
    if ((!peer || lcs_source_allowlist_contains(&waiting->cfg->source_allowlist, (const struct sockaddr *)&source)) &&
        !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
        !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) &&
        lcs_read_frame(fd, &header, payload, sizeof(payload)) > 0)
        result = peer ? serve_peer(waiting, fd, &header, payload) : serve_cli(waiting, fd, &header, payload);
    close(fd);
    return result;
}

int lcs_waiting_run(lcs_config_bootstrap_t *bootstrap, const lcs_config_t *cfg, int cli_fd, int tcp_fd,
                    const volatile sig_atomic_t *stop)
{
    waiting_t waiting = {.bootstrap = bootstrap, .cfg = cfg};
    char name[LCS_NAME_MAX + 1];
    if (lcs_membership_host_name(cfg, name, waiting.error, sizeof(waiting.error))) lcs_log_warn("%s", waiting.error);
    else lcs_log_info("%s is not part of a cluster; waiting to be added to cluster %s", name, cfg->cluster_name);
    struct pollfd fds[2] = {{.fd = cli_fd, .events = POLLIN}, {.fd = tcp_fd, .events = POLLIN}};
    while (!*stop)
    {
        int ready = poll(fds, 2, 1000);
        if (ready < 0 && errno != EINTR) return -1;
        for (int i = 0; ready > 0 && i < 2; i++)
            if ((fds[i].revents & POLLIN) && serve(&waiting, fds[i].fd, i == 1)) return 1;
    }
    return 0;
}
