// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcs_cli.h"
#include "config_export_protocol.h"
#include "pairing.h"
#include "util.h"
#include <errno.h>
#include <jansson.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define SYNC_TIMEOUT_MS 60000u

static int success(bool json_output, const char *format, const char *name)
{
    char message[256]; snprintf(message, sizeof(message), format, name);
    if (json_output) { lcs_diagnostic_t none = {0}; print_cli_response_json(true, message, &none); }
    else puts(message);
    return fflush(stdout) ? 1 : 0;
}

static int submit(const char *socket_path, int argc, const char *const *argv, lcs_config_mutation_result_t *response)
{
    lcs_config_mutation_t *request = calloc(1, sizeof(*request));
    *response = (lcs_config_mutation_result_t){.result = LCS_CONFIG_MUTATION_REJECTED, .diagnostic.code = LCS_DIAG_OUT_OF_MEMORY};
    if (!request) return -1;
    request->argc = argc;
    for (int i = 0; i < argc; i++) request->argv[i] = argv[i];
    int result = cli_submit(socket_path, request, NULL, 0, response);
    free(request);
    return result || (response->result != LCS_CONFIG_MUTATION_APPLIED && response->result != LCS_CONFIG_MUTATION_UNCHANGED) ? -1 : 0;
}

/* The preceding change, or a peer reconnecting after it, needs a moment. */
static bool temporary(uint16_t code)
{
    return code == LCS_DIAG_HOST_NOT_READY || code == LCS_DIAG_DEFINITIONS_FENCED || code == LCS_DIAG_COORDINATOR_BUSY ||
        code == LCS_DIAG_NO_QUORUM || code == LCS_DIAG_PROPOSAL_NOT_ADMITTED;
}

static int submit_patiently(const char *socket_path, int argc, const char *const *argv, uint64_t deadline,
                            lcs_config_mutation_result_t *response)
{
    while (submit(socket_path, argc, argv, response))
    {
        if (response->result != LCS_CONFIG_MUTATION_REJECTED || !temporary(response->diagnostic.code) || lcs_now_ms() >= deadline) return -1;
        usleep(250000);
    }
    return 0;
}

static json_t *join_data(const char *socket_path, char **text, uint32_t *length, uint64_t deadline, lcs_diagnostic_t *diagnostic)
{
    for (;;)
    {
        *text = cli_export(socket_path, LCS_CONFIG_EXPORT_JOIN, length, diagnostic);
        json_error_t error;
        json_t *root = *text ? json_loadb(*text, *length, 0, &error) : NULL;
        if (root) return root;
        if (*text) { free(*text); *text = NULL; diagnostic->code = LCS_DIAG_INVALID_RESPONSE; }
        if (diagnostic->code != LCS_DIAG_DEFINITIONS_FENCED || lcs_now_ms() >= deadline) return NULL;
        usleep(250000);
    }
}

/* Where the new host is. Something else may accept connections on some addresses
 * of its name, so the one which gave a usable answer is kept. */
typedef struct
{
    const char *address, *port;
    struct sockaddr_storage found;
    socklen_t length;
} target_t;

static int connect_address(const struct sockaddr *address, socklen_t length, char *error, size_t error_len)
{
    int fd = socket(address->sa_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct timeval timeout = {.tv_sec = 10}; /* Also bounds connect. */
    if (fd >= 0 && !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
        !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) && !connect(fd, address, length)) return fd;
    snprintf(error, error_len, "%s", errno == EINPROGRESS || errno == EAGAIN ? "connection timed out" : strerror(errno));
    if (fd >= 0) close(fd);
    return -1;
}

static json_t *pair_address(const struct sockaddr *address, socklen_t length, const char *query, char *error, size_t error_len)
{
    int fd = connect_address(address, length, error, error_len);
    if (fd < 0) return NULL;
    static unsigned char payload[LCS_MAX_FRAME]; lcs_frame_header_t header;
    uint32_t seq = lcs_next_seq(); json_t *answer = NULL; json_error_t parse;
    if (!lcs_write_frame(fd, LCS_MSG_PAIR_QUERY, seq, query, (uint32_t)strlen(query)) &&
        lcs_read_frame(fd, &header, payload, sizeof(payload)) > 0 && header.type == LCS_MSG_PAIR_INFO && header.seq == seq)
        answer = json_loadb((const char *)payload, header.length, 0, &parse);
    if (!answer) snprintf(error, error_len, "no answer; check that it runs LCS %s or newer and that its allow_from permits this host", LCS_VERSION);
    close(fd);
    return answer;
}

static json_t *pair(target_t *target, json_t *join, uint32_t removed_id, uint64_t revision, char *error, size_t error_len)
{
    char *query = lcs_pairing_query(json_string_value(json_object_get(join, "cluster")),
        json_string_value(json_object_get(join, "secret")), json_string_value(json_object_get(join, "uuid")), removed_id, revision);
    if (!query) { snprintf(error, error_len, "out of memory"); return NULL; }
    json_t *answer = NULL;
    if (target->length) answer = pair_address((const struct sockaddr *)&target->found, target->length, query, error, error_len);
    else
    {
        struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *found = NULL;
        int gai = getaddrinfo(target->address, target->port, &hints, &found);
        if (gai) snprintf(error, error_len, "%s", gai_strerror(gai));
        for (const struct addrinfo *ai = gai ? NULL : found; ai && !target->length; ai = ai->ai_next)
        {
            json_t *next = pair_address(ai->ai_addr, ai->ai_addrlen, query, error, error_len);
            /* A refusal counts if no other address has a better answer. */
            if (!next || (answer && json_object_get(next, "error"))) { json_decref(next); continue; }
            json_decref(answer); answer = next;
            if (json_object_get(answer, "error")) continue;
            memcpy(&target->found, ai->ai_addr, ai->ai_addrlen); target->length = ai->ai_addrlen;
        }
        if (found) freeaddrinfo(found);
    }
    free(query);
    return answer;
}

static int send_join(const target_t *target, const char *text, uint32_t length, char *error, size_t error_len)
{
    int fd = connect_address((const struct sockaddr *)&target->found, target->length, error, error_len);
    if (fd < 0) return -1;
    static unsigned char payload[LCS_MAX_FRAME]; lcs_frame_header_t header; uint32_t seq = lcs_next_seq();
    int failed = 0;
    for (uint32_t offset = 0; !failed && offset < length; )
    {
        uint32_t size = length - offset; lcs_buf_writer_t writer;
        if (size > LCS_MAX_FRAME - LCS_JOIN_CHUNK_HEADER) size = LCS_MAX_FRAME - LCS_JOIN_CHUNK_HEADER;
        lcs_buf_writer_init(&writer, payload, sizeof(payload));
        failed = lcs_buf_put_u32(&writer, length) || lcs_buf_put_u32(&writer, offset);
        memcpy(payload + writer.len, text + offset, size);
        failed = failed || lcs_write_frame(fd, LCS_MSG_JOIN_CHUNK, seq, payload, (uint32_t)writer.len + size);
        offset += size;
    }
    int32_t status = -1; char message[256]; lcs_diagnostic_t diagnostic = {0};
    snprintf(error, error_len, "the connection was lost");
    if (!failed && lcs_read_frame(fd, &header, payload, sizeof(payload)) > 0 && header.type == LCS_MSG_JOIN_RESULT &&
        !decode_cli_simple(payload, header.length, &status, message, sizeof(message), &diagnostic) && status)
        snprintf(error, error_len, "%.*s", (int)error_len - 1, *diagnostic.value ? diagnostic.value : "unknown reason");
    close(fd);
    return status ? -1 : 0;
}

static const char *string_of(json_t *object, const char *key)
{ const char *value = json_string_value(json_object_get(object, key)); return value ? value : ""; }

static int refused(json_t *answer, const char *address, bool json_output)
{
    const char *error = string_of(answer, "error");
    return cli_error(json_output, "cannot add %s: %s", address,
        !strcmp(error, "cluster-name") ? "it is configured for a cluster with another name" :
        !strcmp(error, "secret") ? "its cluster secret differs" :
        !strcmp(error, "host-name") ? string_of(answer, "message") : "it refused the request");
}

/* An unfinished attempt is recognized by the installation, since the name of a
 * waiting host may have changed. It continues under the name it began with. */
static json_t *find_host(json_t *snapshot, const char **name, const char *pair_key)
{
    json_t *hosts = json_object_get(snapshot, "hosts"), *host; const char *other;
    json_object_foreach(hosts, other, host)
        if (json_object_get(host, "joining") && !strcmp(string_of(host, "pair_key"), pair_key)) { *name = other; return host; }
    return json_object_get(hosts, *name);
}

/* A removed host which was down learns about it when it reaches another host, or
 * from this. It then restarts and waits, and only that lets it join again. */
static json_t *pair_when_waiting(target_t *target, json_t *join, json_t *snapshot, json_int_t id, uint64_t deadline)
{
    char error[256];
    /* Numbers are never used again: a lower one which is not in the list was removed. */
    bool removed = id > 0 && id < json_integer_value(json_object_get(snapshot, "next_host_id"));
    const char *name; json_t *host;
    json_object_foreach(json_object_get(snapshot, "hosts"), name, host)
        if (json_integer_value(json_object_get(host, "id")) == id) removed = false;
    uint64_t revision = (uint64_t)json_integer_value(json_object_get(snapshot, "revision"));
    while (lcs_now_ms() < deadline)
    {
        usleep(500000);
        json_t *answer = pair(target, join, removed ? (uint32_t)id : 0, revision, error, sizeof(error));
        if (answer && (*string_of(answer, "error") || !strcmp(string_of(answer, "state"), "waiting"))) return answer;
        json_decref(answer);
    }
    return NULL;
}

static int host_add(const char *socket_path, int argc, char **argv, bool json_output)
{
    if (argc < 1 || strchr(argv[0], '=')) return CLI_USAGE;
    const char *address = argv[0], *port = "3322", *role = "full-member";
    for (int i = 1; i < argc; i++)
        if (!strncmp(argv[i], "port=", 5) && argv[i][5]) port = argv[i] + 5;
        else if (!strcmp(argv[i], "role=full-member") || !strcmp(argv[i], "role=quorum-only")) role = argv[i] + 5;
        else return CLI_USAGE;
    char *end; long number = strtol(port, &end, 10);
    if (*port < '0' || *port > '9' || *end || number < 1 || number > UINT16_MAX) { cli_error(json_output, "port must be 1 to 65535"); return 2; }
    uint64_t deadline = lcs_now_ms() + SYNC_TIMEOUT_MS;
    char *text = NULL, error[256]; uint32_t length; lcs_diagnostic_t diagnostic;
    json_t *snapshot = NULL, *join = join_data(socket_path, &text, &length, deadline, &diagnostic), *answer = NULL;
    lcs_config_mutation_result_t response;
    int result = 1;
    if (!join) { result = cli_failure(json_output, &diagnostic); goto out; }
    target_t target = {.address = address, .port = port};
    answer = pair(&target, join, 0, 0, error, sizeof(error));
    if (!answer) { result = cli_error(json_output, "cannot reach %s port %s: %s", address, port, error); goto out; }
    if (*string_of(answer, "error")) { result = refused(answer, address, json_output); goto out; }
    const char *name = string_of(answer, "name"), *key = string_of(answer, "pair_key"), *uuid = string_of(join, "uuid");
    bool waiting = !strcmp(string_of(answer, "state"), "waiting");
    if (!waiting && strcmp(string_of(answer, "uuid"), uuid))
    { result = cli_error(json_output, "cannot add %s: it already belongs to another cluster", name); goto out; }
    json_error_t parse;
    snapshot = json_loads(string_of(join, "snapshot"), 0, &parse);
    json_t *known = find_host(snapshot, &name, key);
    if (!known && !waiting)
    {
        json_t *later = pair_when_waiting(&target, join, snapshot, json_integer_value(json_object_get(answer, "id")), deadline);
        if (!later)
        {
            result = cli_error(json_output, "host %s was removed but has not noticed it yet; check that it can reach the other hosts, then run the same command again", name);
            goto out;
        }
        json_decref(answer); answer = later;
        if (*string_of(answer, "error")) { result = refused(answer, address, json_output); goto out; }
        name = string_of(answer, "name"); key = string_of(answer, "pair_key"); waiting = true;
        known = find_host(snapshot, &name, key);
    }
    if (known && (!json_object_get(known, "joining") || strcmp(string_of(known, "pair_key"), key)))
    {
        result = cli_error(json_output, waiting ? "host %s is already in the cluster; if it was reinstalled or removed, run lcs host remove %s first" :
            "host %s is already in the cluster", name, name);
        goto out;
    }
    if (known && (strcmp(string_of(known, "role"), role) || strcmp(string_of(known, "address"), address) ||
        json_integer_value(json_object_get(known, "port")) != number))
    {
        result = cli_error(json_output, "host %s is already being added as %s at %s port %lld; repeat the command with these values, or run lcs host remove %s first",
            name, string_of(known, "role"), string_of(known, "address"), (long long)json_integer_value(json_object_get(known, "port")), name);
        goto out;
    }
    if (!known)
    {
        char options[4][LCS_ADDR_MAX + 16];
        snprintf(options[0], sizeof(options[0]), "address=%s", address); snprintf(options[1], sizeof(options[1]), "port=%s", port);
        snprintf(options[2], sizeof(options[2]), "role=%s", role); snprintf(options[3], sizeof(options[3]), "pair_key=%s", key);
        const char *arguments[] = {"host", "add", name, options[0], options[1], options[2], options[3]};
        if (submit_patiently(socket_path, 7, arguments, deadline, &response)) { result = cli_change_failure(json_output, &response); goto out; }
        json_decref(join); free(text);
        join = join_data(socket_path, &text, &length, deadline, &diagnostic);
        if (!join) { result = cli_failure(json_output, &diagnostic); goto out; }
    }
    if (waiting && send_join(&target, text, length, error, sizeof(error)))
    { result = cli_error(json_output, "%s did not join: %s; run the same command again to retry", name, error); goto out; }
    const char *arguments[] = {"host", "ready", name};
    if (submit_patiently(socket_path, 3, arguments, deadline, &response))
    {
        result = response.diagnostic.code == LCS_DIAG_HOST_NOT_READY ?
            cli_error(json_output, "host %s joined but did not synchronize yet; check its log and that it can reach the other hosts, then run the same command again", name) :
            cli_change_failure(json_output, &response);
        goto out;
    }
    result = success(json_output, "host %s added", name);
out:
    json_decref(answer); json_decref(snapshot); json_decref(join); free(text);
    return result;
}

static int host_remove(const char *socket_path, int argc, char **argv, bool force, bool json_output)
{
    if (argc < 1 || argc > LCS_MAX_NODES || (argc > 1 && !force)) return CLI_USAGE;
    const char *arguments[LCS_MAX_NODES + 3] = {"host", force ? "force-remove" : "remove"};
    for (int i = 0; i < argc; i++) arguments[i + 2] = argv[i];
    lcs_config_mutation_result_t response;
    if (submit(socket_path, argc + 2, arguments, &response)) return cli_change_failure(json_output, &response);
    char names[200] = "";
    for (int i = 0; i < argc; i++)
        snprintf(names + strlen(names), sizeof(names) - strlen(names), "%s%s", i ? ", " : "", argv[i]);
    return success(json_output, argc > 1 ? "hosts %s removed" : "host %s removed", names);
}

static int by_id(const void *a, const void *b)
{
    json_int_t x = json_integer_value(json_object_get(json_object_iter_value(*(void *const *)a), "id"));
    json_int_t y = json_integer_value(json_object_get(json_object_iter_value(*(void *const *)b), "id"));
    return (x > y) - (x < y);
}

static int host_list(const char *socket_path, bool json_output)
{
    uint32_t length; lcs_diagnostic_t diagnostic; json_error_t error; cli_host_states_t states;
    char *text = cli_export(socket_path, LCS_CONFIG_EXPORT_COMMITTED, &length, &diagnostic);
    if (!text) return cli_failure(json_output, &diagnostic);
    json_t *root = json_loadb(text, length, 0, &error), *hosts = json_object_get(root, "hosts");
    free(text);
    if (!hosts) { json_decref(root); diagnostic = (lcs_diagnostic_t){.code = LCS_DIAG_NOT_ACTIVATED}; return cli_failure(json_output, &diagnostic); }
    if (cli_host_states(socket_path, &states, &diagnostic)) { json_decref(root); return cli_failure(json_output, &diagnostic); }
    void *items[LCS_MAX_NODES]; size_t count = 0;
    for (void *i = json_object_iter(hosts); i && count < LCS_MAX_NODES; i = json_object_iter_next(hosts, i)) items[count++] = i;
    qsort(items, count, sizeof(items[0]), by_id);
    if (json_output) printf("[");
    else printf("%-4s %-24s %-12s %-12s %s\n", "ID", "NAME", "ROLE", "STATE", "ADDRESS");
    for (size_t i = 0; i < count; i++)
    {
        const char *name = json_object_iter_key(items[i]); json_t *host = json_object_iter_value(items[i]);
        const char *state = "offline", *address = string_of(host, "address");
        for (size_t j = 0; j < states.count; j++)
            if (!strcmp(states.hosts[j].name, name) && states.hosts[j].state != LCS_NODE_OFFLINE)
                state = states.hosts[j].state == LCS_NODE_ONLINE ? "online" : "recovering";
        if (json_object_get(host, "joining")) state = "joining";
        long long id = json_integer_value(json_object_get(host, "id")), port = json_integer_value(json_object_get(host, "port"));
        if (json_output)
        {
            printf("%s{\"id\":%lld,\"name\":", i ? "," : "", id); print_json_string(stdout, name);
            printf(",\"role\":\"%s\",\"state\":\"%s\",\"address\":", string_of(host, "role"), state);
            if (*address) print_json_string(stdout, address); else printf("null");
            printf(",\"port\":%lld}", port);
        }
        else printf("%-4lld %-24s %-12s %-12s %s port %lld\n", id, name, string_of(host, "role"), state, *address ? address : name, port);
    }
    if (json_output) printf("]\n");
    json_decref(root);
    return fflush(stdout) ? 1 : 0;
}

int cmd_host(const char *socket_path, int argc, char **argv, bool force, bool json_output)
{
    if (argc < 1) return CLI_USAGE;
    if (!strcmp(argv[0], "remove")) return host_remove(socket_path, argc - 1, argv + 1, force, json_output);
    if (force) return CLI_USAGE;
    if (!strcmp(argv[0], "add")) return host_add(socket_path, argc - 1, argv + 1, json_output);
    if (!strcmp(argv[0], "list") && argc == 1) return host_list(socket_path, json_output);
    return CLI_USAGE;
}

static int cluster_set(const char *socket_path, int argc, char **argv, bool json_output)
{
    if (argc < 1 || argc > 3) return CLI_USAGE;
    const char *arguments[5] = {"cluster", "set"};
    for (int i = 0; i < argc; i++) arguments[i + 2] = argv[i];
    lcs_config_mutation_result_t response;
    if (submit(socket_path, argc + 2, arguments, &response)) return cli_change_failure(json_output, &response);
    return success(json_output, "cluster timing %s", response.result == LCS_CONFIG_MUTATION_UNCHANGED ? "unchanged" : "changed");
}

int cmd_cluster(const char *socket_path, int argc, char **argv, bool json_output)
{
    if (argc > 1 && !strcmp(argv[0], "set")) return cluster_set(socket_path, argc - 1, argv + 1, json_output);
    if (argc < 1 || argc > 2 || strcmp(argv[0], "init") || (argc == 2 && (strncmp(argv[1], "address=", 8) || !argv[1][8]))) return CLI_USAGE;
    const char *address = argc == 2 ? argv[1] + 8 : "";
    static unsigned char payload[LCS_MAX_FRAME]; uint32_t length; lcs_diagnostic_t diagnostic = {0};
    if (strlen(address) > LCS_ADDR_MAX) return cli_error(json_output, "the address is too long");
    if (cli_exchange(socket_path, LCS_MSG_CLUSTER_INIT_REQ, address, strlen(address), LCS_MSG_CLUSTER_INIT_RESP, payload, &length, &diagnostic))
        return cli_failure(json_output, &diagnostic);
    /* The daemon restarts itself as the first member. */
    for (uint64_t deadline = lcs_now_ms() + SYNC_TIMEOUT_MS; lcs_now_ms() < deadline; usleep(250000))
    {
        char *text = cli_export(socket_path, LCS_CONFIG_EXPORT_JOIN, &length, &diagnostic);
        json_error_t error; json_t *root = text ? json_loadb(text, length, 0, &error) : NULL;
        free(text);
        if (!root) continue;
        int result = success(json_output, "cluster %s created", string_of(root, "cluster"));
        json_decref(root);
        return result;
    }
    return cli_error(json_output, "the cluster was created, but it is not ready yet; check lcs status and the daemon log");
}
