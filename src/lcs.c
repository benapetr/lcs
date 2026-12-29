// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "common.h"
#include "protocol.h"
#include "config_status_protocol.h"
#include "config_export_protocol.h"
#include "config_request_status_protocol.h"
#include "config_mutation_protocol.h"
#include "diagnostic_protocol.h"
#include "util.h"
#include "lcs_cli.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <unistd.h>

static bool colors_enabled;
static bool verbose_output;
bool cli_quiet;

#define COLOR_RESET "\033[0m"
#define COLOR_BOLD "\033[1m"
#define COLOR_RED "\033[31m"
#define COLOR_GREEN "\033[32m"
#define COLOR_YELLOW "\033[33m"

static const char *color(const char *code)
{
    return colors_enabled ? code : "";
}

static const char *node_color(uint8_t state)
{
    return color(state == LCS_NODE_ONLINE ? COLOR_GREEN :
                 state == LCS_NODE_RECOVERING ? COLOR_YELLOW : COLOR_RED);
}

static const char *resource_color(uint8_t state, bool disabled)
{
    if (state == LCS_RES_CONFLICT || state == LCS_RES_STOP_FAILED || state == LCS_RES_START_FAILED)
        return color(COLOR_RED);
    if (disabled || state == LCS_RES_STARTING || state == LCS_RES_STOPPING)
        return color(COLOR_YELLOW);
    return color(state == LCS_RES_ACTIVE ? COLOR_GREEN : COLOR_RED);
}

static void usage(FILE *out)
{
    fprintf(out, "usage: lcs [--version]\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] status\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] nrpe\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] reload\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] config status\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] config request-status ID\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] config export [committed|applied]\n");
    fprintf(out, "       lcs [--socket SOCKET] [--json] [--request-id ID] [--expected-revision N] [--expected-digest SHA256] config import FILE|-\n");
    fprintf(out, "       lcs [-c CONFIG|--config CONFIG] [--json] config validate FILE|-\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] resource list\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] resource move RESOURCE NODE\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] resource start RESOURCE\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] resource stop RESOURCE\n");
    fprintf(out, "       lcs [-s SOCKET|--socket SOCKET] [--json] resource clear-conflict RESOURCE\n");
    fprintf(out, "       lcs [--json] [--request-id ID] [--expected-revision N] [--expected-digest SHA256] resource create NAME vip|service key=value...\n");
    fprintf(out, "       lcs [OPTIONS] resource enable|disable NAME (persistent dynamic policy)\n");
    fprintf(out, "       lcs [OPTIONS] resource update NAME key=value... | resource delete NAME\n");
    fprintf(out, "       lcs [--json] cluster init [address=ADDRESS]\n");
    fprintf(out, "       lcs [--json] cluster set [lease_ms=N] [renew_ms=N] [peer_timeout_ms=N]\n");
    fprintf(out, "       lcs [--json] host add ADDRESS [port=PORT] [role=full-member|quorum-only]\n");
    fprintf(out, "       lcs [--json] host list\n");
    fprintf(out, "       lcs [--json] host remove NAME [--force]\n");
    fprintf(out, "       lcs [OPTIONS] resource group create|update|add|remove|delete GROUP [options|resources]\n");
    fprintf(out, "\nUse -v or --verbose for request IDs, committed values and start-failure explanations.\n");
    fprintf(out, "\nColors are enabled on terminals. Use --no-colors to disable them.\n");
}

int connect_socket(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        int saved_errno = errno;
        close(fd);
        if (!cli_quiet) fprintf(stderr, "lcs: failed to connect to %s: %s\n", path, strerror(saved_errno));
        return -1;
    }
    return fd;
}

static const char *role_name(uint16_t role)
{
    return role == LCS_NODE_FULL ? "full-member" : role == LCS_NODE_JOINING ? "joining" : "quorum-only";
}

static const char *node_state_name(uint8_t state)
{
    switch ((lcs_node_state_t)state)
    {
        case LCS_NODE_ONLINE:
            return "online";
        case LCS_NODE_RECOVERING:
            return "recovering";
        default:
            return "offline";
    }
}

void print_json_string(FILE *out, const char *value)
{
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)value; *p; p++)
    {
        switch (*p)
        {
            case '"':
                fputs("\\\"", out);
                break;
            case '\\':
                fputs("\\\\", out);
                break;
            case '\b':
                fputs("\\b", out);
                break;
            case '\f':
                fputs("\\f", out);
                break;
            case '\n':
                fputs("\\n", out);
                break;
            case '\r':
                fputs("\\r", out);
                break;
            case '\t':
                fputs("\\t", out);
                break;
            default:
                if (*p < 0x20)
                    fprintf(out, "\\u%04x", *p);
                else
                    fputc(*p, out);
                break;
        }
    }
    fputc('"', out);
}

/* Local presentation catalog: daemon diagnostics carry only stable codes and
 * data. Keep translations, remediation and examples on this side of the socket. */
const char *diagnostic_message(uint16_t code)
{
    switch (code) {
        case LCS_DIAG_OK: return "operation completed";
        case LCS_DIAG_INVALID_REQUEST: return "invalid request";
        case LCS_DIAG_INVALID_ARGUMENT_COUNT: return "wrong number of arguments provided";
        case LCS_DIAG_INVALID_DEFINITION: return "invalid resource or group definition; check its fields and references";
        case LCS_DIAG_INVALID_ADDRESS: return "VIP address must be IPv4/IPv6 CIDR, including a prefix length";
        case LCS_DIAG_INVALID_INTERFACE: return "VIP interface is required and must be a valid interface name";
        case LCS_DIAG_INTERFACE_NOT_FOUND: return "VIP interface does not exist on the submitting node; use ip -br link on that node to list interfaces";
        case LCS_DIAG_INVALID_SERVICE_UNIT: return "service systemd_unit must be a valid .service unit name";
        case LCS_DIAG_INVALID_RESOURCE_TYPE: return "resource type must be vip or service";
        case LCS_DIAG_INVALID_NAME: return "invalid resource or group name";
        case LCS_DIAG_INVALID_OPTION: return "unknown or invalid definition option; use key=value syntax";
        case LCS_DIAG_DUPLICATE_OPTION: return "definition option was provided more than once";
        case LCS_DIAG_INVALID_PRIORITY: return "priority must be a positive 32-bit integer and unique within its group";
        case LCS_DIAG_INVALID_DEPENDENCY: return "depends_on must reference existing resources and cannot reference itself";
        case LCS_DIAG_DEPENDENCY_CYCLE: return "resource dependency cycle detected";
        case LCS_DIAG_UNKNOWN_RESOURCE: return "resource does not exist";
        case LCS_DIAG_UNKNOWN_GROUP: return "group does not exist";
        case LCS_DIAG_UNKNOWN_NODE: return "node does not exist";
        case LCS_DIAG_GROUP_EXISTS: return "group already exists";
        case LCS_DIAG_RESOURCE_EXISTS: return "resource already exists; use resource update to modify it";
        case LCS_DIAG_NOT_GROUP_MEMBER: return "resource is not a member of this group";
        case LCS_DIAG_INVALID_GROUP_POLICY: return "group type must be keep-together or anti-affinity; mode must be strict or best-effort";
        case LCS_DIAG_INVALID_HOOK: return "resource hook paths must be empty or absolute";
        case LCS_DIAG_REVISION_CONFLICT: return "expected configuration base conflicts; refresh configuration status (known IDs retain their original base)";
        case LCS_DIAG_REVISION_EXHAUSTED: return "resource configuration revision exhausted";
        case LCS_DIAG_INVALID_JSON: return "invalid JSON document; check the reported line";
        case LCS_DIAG_INVALID_DOCUMENT: return "invalid resource JSON envelope, schema version, cluster, or collection limits";
        case LCS_DIAG_DOCUMENT_LIMIT: return "resource JSON document must contain 1 to 524288 bytes";
        case LCS_DIAG_OUT_OF_MEMORY: return "cannot allocate configuration request memory";
        case LCS_DIAG_NOT_ACTIVATED: return "dynamic definitions require an activated JSON cluster; finish upgrading all configured members and inspect config status";
        case LCS_DIAG_HISTORY_UNAVAILABLE: return "request history unavailable; recover it before submitting or retrying definitions";
        case LCS_DIAG_DESCRIPTOR_UNKNOWN: return "client descriptor unknown on this node; query request-status or retry on the original coordinator";
        case LCS_DIAG_REQUEST_CONFLICT: return "request ID conflicts with different arguments; query the original request separately";
        case LCS_DIAG_RESERVATION_PENDING: return "outcome unknown; original reservation retained. Query request-status; exact retries do not submit a second proposal";
        case LCS_DIAG_HISTORY_FULL: return "request history is full"; /* No longer sent. */
        case LCS_DIAG_FULL_MEMBER_REQUIRED: return "this operation requires a full-member node; submit on a full member";
        case LCS_DIAG_RECOVERY_REQUIRED: return "outcome unknown; configuration store/coordinator recovery required. Retain state, repair and restart; query this request ID";
        case LCS_DIAG_APPLICATION_BLOCKED: return "submission not admitted; local application blocked. Inspect config status and daemon logs; repair before retrying";
        case LCS_DIAG_DEFINITIONS_FENCED: return "definition edits are fenced during recovery, application or reload; inspect config status before retrying";
        case LCS_DIAG_NO_QUORUM: return "no quorum; restore peer connectivity before submitting operations";
        case LCS_DIAG_COORDINATOR_BUSY: return "configuration coordinator is busy or not admitted; refresh status and retry";
        case LCS_DIAG_PROPOSAL_NOT_ADMITTED: return "proposal not admitted: coordinator busy, history full or wire-6 quorum unavailable; inspect config status and restore compatible peers before retrying";
        case LCS_DIAG_APPLIED: return "decision durable and local configuration admission completed";
        case LCS_DIAG_COMMITTED_RECOVERY: return "decision committed; configuration store/coordinator recovery required. Retain state, repair and restart; query this request ID";
        case LCS_DIAG_COMMITTED_BLOCKED: return "decision committed; local admission blocked. Inspect config status and daemon logs; repair and restart if cleanup failed";
        case LCS_DIAG_HISTORICAL_COMMIT: return "decision committed; no local admission receipt for this historical request. Query request-status; inspect config status for current progress";
        case LCS_DIAG_ADMISSION_PENDING: return "decision committed; local admission incomplete. Inspect config status and query request-status for this ID";
        case LCS_DIAG_HISTORY_RECOVERY: return "outcome unknown; request history requires recovery. Retain state and inspect config status before retrying this ID";
        case LCS_DIAG_OUTCOME_UNKNOWN: return "outcome unknown; storage/consensus may still complete. Query or retry this request ID on the original node";
        case LCS_DIAG_TRANSPORT_UNKNOWN: return "transport outcome unknown; query or retry this request ID on the original node";
        case LCS_DIAG_INVALID_RESPONSE: return "unsupported or invalid response; outcome unknown, query this ID on the original node";
        case LCS_DIAG_OPERATION_FAILED: return "operation failed; inspect resource status and daemon logs";
        case LCS_DIAG_RELOAD_FROZEN: return "nothing to reload: hosts, groups and resources are managed with lcs commands, not in the configuration file. Restart lcsd to apply changes in [cluster]";
        case LCS_DIAG_RELOAD_UNSUPPORTED: return "the current online quorum does not support resource reload";
        case LCS_DIAG_RELOAD_LOCKED: return "configuration reload candidate is already agreement-locked";
        case LCS_DIAG_RELOAD_REQUESTED: return "configuration reload requested";
        case LCS_DIAG_RESOURCE_STOPPED: return "resource is administratively stopped";
        case LCS_DIAG_MOVE_COMPLETED: return "move completed";
        case LCS_DIAG_CONFLICT_CLEARED: return "conflict cleared";
        case LCS_DIAG_RESOURCE_CONFLICT: return "resource ownership or address conflict; inspect daemon logs before clearing it";
        case LCS_DIAG_START_FAILED: return "resource start failed permanently on this node; repair the cause and run resource start to retry";
        case LCS_DIAG_CONFIG_DISABLED: return "resource is persistently disabled; use resource enable before requesting start";
        case LCS_DIAG_STOP_FAILED: return "resource stop failed; retry stop or fence node before starting; inspect daemon logs";
        case LCS_DIAG_REQUEST_LIMIT: return "definition request exceeds the argument or message size limit; shorten option values or use config import for a full catalog";
        case LCS_DIAG_HOST_EXISTS: return "a host with this name already exists";
        case LCS_DIAG_HOST_LIMIT: return "the cluster already has 32 hosts";
        case LCS_DIAG_LAST_HOST: return "the cluster needs at least one full member";
        case LCS_DIAG_LOCAL_HOST: return "a host cannot remove itself; run this command on another member";
        case LCS_DIAG_HOST_NOT_READY: return "the host is not connected and synchronized yet";
        case LCS_DIAG_WAITING: return "this host is not part of a cluster; run lcs cluster init here, or lcs host add on a cluster member";
        case LCS_DIAG_IN_CLUSTER: return "this host already belongs to a cluster";
        case LCS_DIAG_CLUSTER_INIT_FAILED: return "the cluster could not be created";
        case LCS_DIAG_JOIN_FAILED: return "the host could not join";
        case LCS_DIAG_STORAGE_UNAVAILABLE: return "configuration cannot be saved on this host, so changes wait; running resources are not affected. Check the disk and the daemon log";
        case LCS_DIAG_OVERTAKEN: return "another change was made first and this one was not made; submit it again with a new request ID";
        case LCS_DIAG_DEPENDENCY_ELSEWHERE: return "a resource it depends on does not run on the target node; move that resource, the others follow";
        case LCS_DIAG_ONE_HOST: return "the cluster has quorum; remove one host at a time";
        case LCS_DIAG_BACKEND_USED: return "another resource already uses this address or systemd unit";
        case LCS_DIAG_GROUP_CONFLICT: return "another member of its strict anti-affinity group runs on the target node; move or stop that one first";
        case LCS_DIAG_INVALID_TIMING: return "lease_ms and peer_timeout_ms must be 500 to 300000, renew_ms 100 to 300000 and lower than lease_ms";
        case LCS_DIAG_MOVE_FAILED: return "the move failed";
        case LCS_DIAG_MOVE_STARTED: return "the resource was moved and is still starting; lcs status shows when it runs";
        default: return "unrecognized server error code; inspect daemon logs";
    }
}
static const char *diagnostic_example(const lcs_diagnostic_t *diagnostic)
{
    if (diagnostic->code == LCS_DIAG_INVALID_ARGUMENT_COUNT && !strcmp(diagnostic->field, "command"))
    {
        const char *command = diagnostic->value;
        if (!strcmp(command, "resource enable")) return "lcs resource enable myvip";
        if (!strcmp(command, "resource disable")) return "lcs resource disable myvip";
        if (!strcmp(command, "resource update")) return "lcs resource update myvip priority=10";
        if (!strcmp(command, "resource delete") || !strcmp(command, "resource remove")) return "lcs resource delete myvip";
        if (!strcmp(command, "resource group update")) return "lcs resource group update mygroup type=keep-together mode=best-effort";
        if (!strcmp(command, "resource group create")) return "lcs resource group create mygroup type=keep-together mode=best-effort";
        if (!strcmp(command, "resource group delete")) return "lcs resource group delete mygroup";
        if (!strcmp(command, "resource group remove")) return "lcs resource group remove mygroup myvip";
        if (!strncmp(command, "resource group", 14)) return "lcs resource group add mygroup myvip";
    }
    switch (diagnostic->code) {
        case LCS_DIAG_INTERFACE_NOT_FOUND:
            return "ip -br link";
        case LCS_DIAG_CONFIG_DISABLED:
            return "lcs resource enable myvip";
        case LCS_DIAG_START_FAILED:
            return "lcs resource start myvip";
        case LCS_DIAG_INVALID_ADDRESS:
        case LCS_DIAG_INVALID_INTERFACE:
        case LCS_DIAG_INVALID_RESOURCE_TYPE:
        case LCS_DIAG_INVALID_ARGUMENT_COUNT:
            return "lcs resource create myvip vip address=192.168.1.100/24 interface=eth0";
        case LCS_DIAG_INVALID_SERVICE_UNIT:
            return "lcs resource create myservice service systemd_unit=nginx.service";
        case LCS_DIAG_INVALID_GROUP_POLICY:
            return "lcs resource group update mygroup type=keep-together mode=best-effort";
        case LCS_DIAG_INVALID_PRIORITY:
            return "lcs resource update myvip priority=10";
        case LCS_DIAG_INVALID_DEPENDENCY:
        case LCS_DIAG_DEPENDENCY_CYCLE:
            return "lcs resource update myservice depends_on=myvip";
        case LCS_DIAG_UNKNOWN_GROUP:
            return "lcs resource group add mygroup myvip";
        case LCS_DIAG_INVALID_OPTION:
        case LCS_DIAG_DUPLICATE_OPTION:
            return "lcs resource update myvip address=192.168.1.100/24 interface=eth0";
        default: return NULL;
    }
}
static void diagnostic_json_fields(const lcs_diagnostic_t *d)
{
    printf(",\"code\":"); print_json_string(stdout, lcs_diagnostic_name(d->code));
    printf(",\"error_code\":%u,\"context\":{\"subject\":", d->code); print_json_string(stdout, d->subject);
    printf(",\"field\":"); print_json_string(stdout, d->field);
    printf(",\"value\":"); print_json_string(stdout, d->value);
    printf(",\"line\":%u}", d->line);
    const char *example = diagnostic_example(d);
    printf(",\"example\":"); if (example) print_json_string(stdout, example); else printf("null");
}
static void diagnostic_data(FILE *out, const char *value)
{
    for (const unsigned char *p = (const unsigned char *)value; *p; p++)
        if (*p < 32 || *p == 127) fprintf(out, "\\x%02x", *p);
        else fputc(*p, out);
}
void diagnostic_print(FILE *out, const lcs_diagnostic_t *d)
{
    fprintf(out, "%s", diagnostic_message(d->code));
    if (!strcmp(lcs_diagnostic_name(d->code), "unknown-error")) fprintf(out, " (code %u)", d->code);
    bool host = (d->code >= LCS_DIAG_HOST_EXISTS && d->code <= LCS_DIAG_ONE_HOST) || (d->code == LCS_DIAG_UNKNOWN_NODE && !*d->field);
    if (*d->subject) { fprintf(out, host ? " [host: " : " [resource/group: "); diagnostic_data(out, d->subject); fputc(']', out); }
    if (*d->field) { fprintf(out, " [field: "); diagnostic_data(out, d->field); fputc(']', out); }
    if (*d->value && d->code == LCS_DIAG_MOVE_FAILED) { fprintf(out, ": "); diagnostic_data(out, d->value); }
    else if (*d->value) { fprintf(out, " [value: "); diagnostic_data(out, d->value); fputc(']', out); }
    if (d->line) fprintf(out, " [line: %u]", d->line);
    fprintf(out, "\n");
    const char *example = diagnostic_example(d);
    if (example) fprintf(out, "Example: %s\n", example);
}


static void print_simple_response_json(bool ok, const char *message)
{
    printf("{\"ok\":%s,\"message\":", ok ? "true" : "false");
    print_json_string(stdout, message);
    printf("}\n");
}

/* Only released ordinary responses have a text fallback. Dynamic responses
 * have one current codec and never decode the previous unreleased format. */
int decode_cli_simple(const void *payload, size_t length, int32_t *status,
                               char *message, size_t cap, lcs_diagnostic_t *diagnostic)
{
    const unsigned char *bytes = payload;
    if (length >= 2 && bytes[0] == 0 && bytes[1] == LCS_CLI_RESULT_FORMAT)
    {
        lcs_diagnostic_t decoded;
        if (lcs_cli_result_decode(payload, length, status, &decoded)) return -1;
        snprintf(message, cap, "%s", diagnostic_message(decoded.code));
        if (diagnostic) *diagnostic = decoded;
        return 0;
    }
    int result = lcs_decode_simple_resp(payload, length, status, message, cap);
    if (!result) lcs_diagnostic_set(diagnostic, *status == 0 ? LCS_DIAG_OK : LCS_DIAG_OPERATION_FAILED, NULL, NULL, NULL);
    return result;
}
void print_cli_response_json(bool ok, const char *message, const lcs_diagnostic_t *diagnostic)
{
    printf("{\"ok\":%s,\"message\":", ok ? "true" : "false"); print_json_string(stdout, message);
    diagnostic_json_fields(diagnostic); puts("}");
}

typedef struct
{
    uint16_t id;
    uint16_t role;
    uint8_t state;
    uint8_t self;
    char name[LCS_NAME_MAX + 1];
} status_node_t;

typedef struct
{
    uint16_t id;
    uint16_t owner_node;
    uint64_t epoch;
    uint64_t lease_id;
    uint8_t state;
    char name[LCS_NAME_MAX + 1];
    char address[LCS_ADDR_MAX + 1];
    char interface[LCS_NAME_MAX + 1];
    char group[LCS_NAME_MAX + 1];
    char home_node[LCS_NAME_MAX + 1];
    char resource_type[LCS_NAME_MAX + 1];
    char systemd_unit[LCS_NAME_MAX + 1];
    char reason[LCS_REASON_MAX + 1];
    uint16_t diagnostic_code;
    uint32_t priority;
    uint8_t home_blocked;
    uint8_t disabled, runtime_stopped, configured_disabled, start_failed, cleanup_retryable;
} status_resource_t;

typedef struct
{
    uint16_t node_count;
    uint16_t resource_count;
    uint16_t self_node;
    uint16_t quorum_needed;
    uint16_t votes_seen;
    uint64_t membership_seconds;
    uint8_t has_quorum;
    uint16_t effective_protocol;
    status_node_t nodes[LCS_MAX_NODES];
    status_resource_t resources[LCS_MAX_RESOURCES];
} status_snapshot_t;

static const char *status_owner_name(const status_snapshot_t *status, const status_resource_t *resource, char node_names[LCS_MAX_NODES][LCS_NAME_MAX + 1])
{
    if (resource->owner_node != UINT16_MAX && resource->owner_node < status->node_count)
        return node_names[resource->owner_node];
    return NULL;
}

static void status_node_names(const status_snapshot_t *status, char node_names[LCS_MAX_NODES][LCS_NAME_MAX + 1])
{
    memset(node_names, 0, sizeof(char) * LCS_MAX_NODES * (LCS_NAME_MAX + 1));
    for (uint16_t i = 0; i < status->node_count; i++)
    {
        const status_node_t *node = &status->nodes[i];
        snprintf(node_names[node->id], LCS_NAME_MAX + 1, "%s", node->name);
    }
}

static void print_status_json(const status_snapshot_t *status)
{
    char node_names[LCS_MAX_NODES][LCS_NAME_MAX + 1];
    status_node_names(status, node_names);

    printf("{\"cluster\":{\"quorum\":%s,\"votes_seen\":%u,\"quorum_needed\":%u,\"membership_seconds\":%llu,\"effective_protocol\":%u,\"effective_protocol_release\":",
           status->has_quorum ? "true" : "false",
           status->votes_seen, status->quorum_needed,
           (unsigned long long)status->membership_seconds,
           status->effective_protocol);
    const char *protocol_release =
        lcs_peer_protocol_release(status->effective_protocol);
    if (protocol_release)
        print_json_string(stdout, protocol_release);
    else
        printf("null");
    printf("},");

    printf("\"nodes\":[");
    for (uint16_t i = 0; i < status->node_count; i++)
    {
        const status_node_t *node = &status->nodes[i];
        if (i)
            printf(",");
        printf("{\"id\":%u,\"name\":", node->id);
        print_json_string(stdout, node->name);
        printf(",\"role\":");
        print_json_string(stdout, role_name(node->role));
        printf(",\"state\":");
        print_json_string(stdout, node_state_name(node->state));
        printf(",\"self\":%s}", node->self ? "true" : "false");
    }
    printf("],\"resources\":[");
    for (uint16_t i = 0; i < status->resource_count; i++)
    {
        const status_resource_t *resource = &status->resources[i];
        const char *owner = status_owner_name(status, resource, node_names);
        if (i)
            printf(",");
        printf("{\"id\":%u,\"name\":", resource->id);
        print_json_string(stdout, resource->name);
        printf(",\"type\":");
        print_json_string(stdout, *resource->resource_type ? resource->resource_type : "vip");
        printf(",\"state\":");
        print_json_string(stdout, lcs_resource_state_name((lcs_resource_state_t)resource->state));
        printf(",\"owner\":");
        if (owner)
            print_json_string(stdout, owner);
        else
            printf("null");
        printf(",\"epoch\":%llu,\"lease_id\":%llu", (unsigned long long)resource->epoch, (unsigned long long)resource->lease_id);
        if (*resource->address)
        {
            printf(",\"address\":");
            print_json_string(stdout, resource->address);
            printf(",\"interface\":");
            print_json_string(stdout, resource->interface);
        }
        if (*resource->systemd_unit)
        {
            printf(",\"systemd_unit\":");
            print_json_string(stdout, resource->systemd_unit);
        }
        if (*resource->group)
        {
            printf(",\"group\":");
            print_json_string(stdout, resource->group);
            printf(",\"priority\":%u", resource->priority);
        }
        if (*resource->home_node)
        {
            printf(",\"home_node\":");
            print_json_string(stdout, resource->home_node);
            printf(",\"home_blocked\":%s", resource->home_blocked ? "true" : "false");
        }
        printf(",\"start_failed\":%s,\"cleanup_retryable\":%s", resource->start_failed ? "true" : "false", resource->cleanup_retryable ? "true" : "false");
        printf(",\"disabled\":%s,\"enabled\":%s,\"runtime_stopped\":%s", resource->disabled ? "true" : "false",
            resource->configured_disabled ? "false" : "true", resource->runtime_stopped ? "true" : "false");
        if ((resource->state == LCS_RES_CONFLICT ||
             resource->state == LCS_RES_STOP_FAILED || resource->state == LCS_RES_START_FAILED) && *resource->reason)
        {
            printf(",\"reason\":");
            print_json_string(stdout, resource->reason);
            if (resource->diagnostic_code)
            {
                printf(",\"code\":"); print_json_string(stdout, lcs_diagnostic_name(resource->diagnostic_code));
                printf(",\"error_code\":%u", resource->diagnostic_code);
            }
        }
        printf("}");
    }
    printf("]}\n");
}

static int fetch_status(const char *socket_path, status_snapshot_t *status)
{
    int fd = connect_socket(socket_path);
    if (fd < 0)
        return 1;

    uint32_t seq = lcs_next_seq();
    if (lcs_write_frame(fd, LCS_MSG_STATUS_REQ, seq, NULL, 0) != 0)
    {
        fprintf(stderr, "lcs: failed to send status request\n");
        close(fd);
        return 1;
    }
    unsigned char payload[LCS_MAX_FRAME];
    lcs_frame_header_t hdr;
    int read_rc = lcs_read_frame(fd, &hdr, payload, sizeof(payload));
    if (read_rc <= 0)
    {
        fprintf(stderr, "lcs: invalid status response: %s\n", lcs_protocol_error());
        close(fd);
        return 1;
    }
    if (hdr.type == LCS_MSG_ERROR)
    {
        int32_t result; char message[256]; lcs_diagnostic_t diagnostic = {0};
        close(fd);
        if (decode_cli_simple(payload, hdr.length, &result, message, sizeof(message), &diagnostic)) fprintf(stderr, "lcs: invalid status response\n");
        else fprintf(stderr, "lcs: %s\n", diagnostic_message(diagnostic.code));
        return 1;
    }
    if (hdr.type != LCS_MSG_STATUS_RESP)
    {
        fprintf(stderr, "lcs: invalid status response: got message type %u, expected %u\n", hdr.type, LCS_MSG_STATUS_RESP);
        close(fd);
        return 1;
    }
    close(fd);
    lcs_buf_reader_t r;
    lcs_buf_reader_init(&r, payload, hdr.length);
    memset(status, 0, sizeof(*status));
    if (lcs_decode_status_header(&r, &status->node_count, &status->resource_count,
                                 &status->self_node, &status->quorum_needed,
                                 &status->votes_seen, &status->has_quorum,
                                 &status->membership_seconds,
                                 &status->effective_protocol) != 0 ||
        status->node_count > LCS_MAX_NODES ||
        status->resource_count > LCS_MAX_RESOURCES)
    {
        fprintf(stderr, "lcs: invalid status response header\n");
        return 1;
    }
    for (uint16_t i = 0; i < status->node_count; i++)
    {
        status_node_t *node = &status->nodes[i];
        if (lcs_decode_status_node(&r, &node->id, &node->role, &node->state, &node->self, node->name, sizeof(node->name)) != 0 || node->id >= status->node_count || node->state > LCS_NODE_ONLINE)
        {
            fprintf(stderr, "lcs: invalid status node entry\n");
            return 1;
        }
    }
    for (uint16_t i = 0; i < status->resource_count; i++)
    {
        status_resource_t *resource = &status->resources[i];
        if (lcs_decode_status_resource(&r, &resource->id, &resource->owner_node,
                                  &resource->epoch, &resource->lease_id, &resource->state,
                                  resource->name, sizeof(resource->name),
                                  resource->address, sizeof(resource->address),
                                  resource->interface, sizeof(resource->interface),
                                  resource->group, sizeof(resource->group),
                                  &resource->priority,
                                  resource->home_node, sizeof(resource->home_node),
                                  resource->resource_type, sizeof(resource->resource_type),
                                  resource->systemd_unit, sizeof(resource->systemd_unit),
                                  &resource->home_blocked,
                                  &resource->disabled,
                                  resource->reason,
                                  sizeof(resource->reason)) != 0 ||
            resource->id >= status->resource_count)
        {
            fprintf(stderr, "lcs: invalid status resource entry\n");
            return 1;
        }
    }
    if (r.off != r.len) {
        fprintf(stderr, "lcs: trailing bytes in status response\n");
        return 1;
    }
    for (size_t i = 0; i < status->resource_count; i++)
    {
        status_resource_t *resource = &status->resources[i];
        resource->start_failed = (resource->disabled & 4u) != 0;
        resource->cleanup_retryable = (resource->disabled & 8u) == 0;
        resource->runtime_stopped = resource->disabled & 1u;
        resource->configured_disabled = (resource->disabled & 2u) != 0;
        resource->disabled = resource->runtime_stopped || resource->configured_disabled;
        resource->diagnostic_code = resource->start_failed && resource->owner_node == UINT16_MAX ? LCS_DIAG_START_FAILED : !strcmp(resource->reason, "resource-conflict") ? LCS_DIAG_RESOURCE_CONFLICT :
            !strcmp(resource->reason, "stop-failed") ? LCS_DIAG_STOP_FAILED : LCS_DIAG_OK;
        if (resource->diagnostic_code)
            snprintf(resource->reason, sizeof(resource->reason), "%s", diagnostic_message(resource->diagnostic_code));
    }
    return 0;
}

int cli_host_states(const char *socket_path, cli_host_states_t *states)
{
    status_snapshot_t *status = malloc(sizeof(*status));
    int result = status ? fetch_status(socket_path, status) : 1;
    memset(states, 0, sizeof(*states));
    for (uint16_t i = 0; !result && i < status->node_count; i++)
    {
        snprintf(states->hosts[i].name, sizeof(states->hosts[i].name), "%s", status->nodes[i].name);
        states->hosts[i].state = status->nodes[i].state;
        states->count++;
    }
    if (!result) states->quorum = status->has_quorum;
    free(status);
    return result;
}

static int cmd_status(const char *socket_path, bool json_output)
{
    status_snapshot_t status;
    if (fetch_status(socket_path, &status) != 0)
        return 1;

    if (json_output)
    {
        print_status_json(&status);
        return 0;
    }

    char membership_for[64];
    lcs_format_duration(status.membership_seconds, membership_for, sizeof(membership_for));
    printf("%sCluster%s\n", color(COLOR_BOLD), color(COLOR_RESET));
    printf("  quorum: %s%s%s (%u votes, need %u, membership for %s)\n",
           color(status.has_quorum ? COLOR_GREEN : COLOR_RED),
           status.has_quorum ? "yes" : "no", color(COLOR_RESET), status.votes_seen,
           status.quorum_needed, membership_for);
    const char *protocol_release =
        lcs_peer_protocol_release(status.effective_protocol);
    if (protocol_release)
        printf("  protocol: %s (wire %u)\n", protocol_release,
               status.effective_protocol);
    else
        printf("  protocol: wire %u\n", status.effective_protocol);
    printf("%sNodes%s\n", color(COLOR_BOLD), color(COLOR_RESET));
    char node_names[LCS_MAX_NODES][LCS_NAME_MAX + 1];
    memset(node_names, 0, sizeof(node_names));
    for (uint16_t i = 0; i < status.node_count; i++)
    {
        status_node_t *node = &status.nodes[i];
        snprintf(node_names[node->id], sizeof(node_names[node->id]), "%s", node->name);
        printf("  %s role=%s state=%s%s%s%s\n", node->name, role_name(node->role),
               node_color(node->state), node_state_name(node->state), color(COLOR_RESET),
               node->self ? " (self)" : "");
    }
    printf("%sResources%s\n", color(COLOR_BOLD), color(COLOR_RESET));
    for (uint16_t i = 0; i < status.resource_count; i++)
    {
        status_resource_t *resource = &status.resources[i];
        const char *owner = "-";
        if (resource->owner_node != UINT16_MAX && resource->owner_node < status.node_count)
            owner = node_names[resource->owner_node];

        if (strcmp(resource->resource_type, "service") == 0)
        {
            printf("  %s type=service unit=%s state=%s%s%s owner=%s epoch=%llu",
                   resource->name, resource->systemd_unit, resource_color(resource->state, resource->disabled),
                   lcs_resource_state_name((lcs_resource_state_t)resource->state), color(COLOR_RESET),
                   owner, (unsigned long long)resource->epoch);
        } else
        {
            printf("  %s %s dev=%s state=%s%s%s owner=%s epoch=%llu",
                   resource->name, resource->address, resource->interface, resource_color(resource->state, resource->disabled),
                   lcs_resource_state_name((lcs_resource_state_t)resource->state), color(COLOR_RESET),
                   owner, (unsigned long long)resource->epoch);
        }
        if (*resource->group)
            printf(" group=%s priority=%u", resource->group, resource->priority);
        if (*resource->home_node)
            printf(" home=%s%s", resource->home_node, resource->home_blocked ? " blocked=yes" : "");
        if (resource->disabled)
            printf(" %sdisabled=yes%s", color(COLOR_YELLOW), color(COLOR_RESET));
        if (resource->configured_disabled)
            printf(" enabled=no");
        if (resource->runtime_stopped)
            printf(" runtime_stopped=yes");
        printf("\n");

        if ((resource->state == LCS_RES_CONFLICT || resource->state == LCS_RES_STOP_FAILED || resource->state == LCS_RES_START_FAILED) &&
            *resource->reason && (resource->state != LCS_RES_START_FAILED || verbose_output))
            printf("    %s%s: %s%s\n", color(COLOR_RED),
                   lcs_resource_state_name(resource->state),
                   resource->reason, color(COLOR_RESET));
    }
    return 0;
}

static int cmd_resource_list(const char *socket_path, bool json_output)
{
    status_snapshot_t status;
    if (fetch_status(socket_path, &status) != 0)
        return 1;

    char node_names[LCS_MAX_NODES][LCS_NAME_MAX + 1];
    memset(node_names, 0, sizeof(node_names));
    for (uint16_t i = 0; i < status.node_count; i++)
    {
        status_node_t *node = &status.nodes[i];
        snprintf(node_names[node->id], sizeof(node_names[node->id]), "%s", node->name);
    }

    if (json_output)
    {
        printf("{\"resources\":[");
        for (uint16_t i = 0; i < status.resource_count; i++)
        {
            status_resource_t *resource = &status.resources[i];
            const char *owner = status_owner_name(&status, resource, node_names);
            if (i)
                printf(",");
            printf("{\"name\":");
            print_json_string(stdout, resource->name);
            printf(",\"type\":");
            print_json_string(stdout, *resource->resource_type ? resource->resource_type : "vip");
            printf(",\"state\":");
            print_json_string(stdout, lcs_resource_state_name((lcs_resource_state_t)resource->state));
            printf(",\"owner\":");
            if (owner)
                print_json_string(stdout, owner);
            else
                printf("null");
            if (*resource->address)
            {
                printf(",\"address\":");
                print_json_string(stdout, resource->address);
                printf(",\"interface\":");
                print_json_string(stdout, resource->interface);
            }
            if (*resource->systemd_unit)
            {
                printf(",\"systemd_unit\":");
                print_json_string(stdout, resource->systemd_unit);
            }
            printf(",\"start_failed\":%s,\"cleanup_retryable\":%s", resource->start_failed ? "true" : "false", resource->cleanup_retryable ? "true" : "false");
            printf(",\"disabled\":%s,\"enabled\":%s,\"runtime_stopped\":%s", resource->disabled ? "true" : "false",
                resource->configured_disabled ? "false" : "true", resource->runtime_stopped ? "true" : "false");
            if (*resource->group)
            {
                printf(",\"group\":");
                print_json_string(stdout, resource->group);
                printf(",\"priority\":%u", resource->priority);
            }
            if (*resource->home_node)
            {
                printf(",\"home_node\":");
                print_json_string(stdout, resource->home_node);
                printf(",\"home_blocked\":%s", resource->home_blocked ? "true" : "false");
            }
            if ((resource->state == LCS_RES_CONFLICT ||
                 resource->state == LCS_RES_STOP_FAILED || resource->state == LCS_RES_START_FAILED) && *resource->reason)
            {
                printf(",\"reason\":");
                print_json_string(stdout, resource->reason);
                if (resource->diagnostic_code)
                {
                    printf(",\"code\":"); print_json_string(stdout, lcs_diagnostic_name(resource->diagnostic_code));
                    printf(",\"error_code\":%u", resource->diagnostic_code);
                }
            }
            printf("}");
        }
        printf("]}\n");
        return 0;
    }

    for (uint16_t i = 0; i < status.resource_count; i++)
    {
        status_resource_t *resource = &status.resources[i];
        const char *owner = "-";
        if (resource->owner_node != UINT16_MAX && resource->owner_node < status.node_count)
            owner = node_names[resource->owner_node];

        printf("%s type=%s state=%s%s%s owner=%s",
               resource->name, *resource->resource_type ? resource->resource_type : "vip",
               resource_color(resource->state, resource->disabled),
               lcs_resource_state_name((lcs_resource_state_t)resource->state), color(COLOR_RESET), owner);
        if (*resource->address)
            printf(" address=%s dev=%s", resource->address, resource->interface);
        if (*resource->systemd_unit)
            printf(" unit=%s", resource->systemd_unit);
        if (resource->disabled)
            printf(" %sdisabled=yes%s", color(COLOR_YELLOW), color(COLOR_RESET));
        if (resource->configured_disabled)
            printf(" enabled=no");
        if (resource->runtime_stopped)
            printf(" runtime_stopped=yes");
        if (*resource->group)
            printf(" group=%s priority=%u", resource->group, resource->priority);
        if (*resource->home_node)
            printf(" home=%s%s", resource->home_node, resource->home_blocked ? " home_blocked=yes" : "");
        if ((resource->state == LCS_RES_CONFLICT || resource->state == LCS_RES_STOP_FAILED || resource->state == LCS_RES_START_FAILED) &&
            *resource->reason && (resource->state != LCS_RES_START_FAILED || verbose_output))
            printf(" reason=\"%s\"", resource->reason);
        printf("\n");
    }
    return 0;
}

static int cmd_nrpe(const char *socket_path, bool json_output)
{
    status_snapshot_t status;
    if (fetch_status(socket_path, &status) != 0)
    {
        if (json_output)
            printf("{\"state\":\"UNKNOWN\",\"ok\":false,\"message\":\"failed to read local lcsd status\"}\n");
        else
            printf("UNKNOWN - failed to read local lcsd status\n");
        return 3;
    }

    uint16_t online_nodes = 0;
    uint16_t down_resources = 0;
    uint16_t active_resources = 0;
    uint16_t disabled_resources = 0;
    char down_detail[512] = "";
    size_t down_len = 0;
    for (uint16_t i = 0; i < status.node_count; i++)
    {
        if (status.nodes[i].state == LCS_NODE_ONLINE)
            online_nodes++;
    }
    for (uint16_t i = 0; i < status.resource_count; i++)
    {
        status_resource_t *resource = &status.resources[i];
        if (resource->disabled)
        {
            disabled_resources++;
            continue;
        }
        if (resource->state == LCS_RES_ACTIVE)
        {
            active_resources++;
            continue;
        }
        down_resources++;
        int n = snprintf(down_detail + down_len, sizeof(down_detail) - down_len,
                         "%s%s=%s", down_len ? "," : "", resource->name,
                         lcs_resource_state_name((lcs_resource_state_t)resource->state));
        if (n > 0 && (size_t)n < sizeof(down_detail) - down_len)
            down_len += (size_t)n;
    }

    char membership_for[64];
    lcs_format_duration(status.membership_seconds, membership_for,
                        sizeof(membership_for));
    const char *state = "OK";
    int rc = 0;
    if (!status.has_quorum || down_resources > 0)
    {
        state = "CRITICAL";
        rc = 2;
    } else if (online_nodes < status.node_count)
    {
        state = "WARNING";
        rc = 1;
    }

    if (json_output)
    {
        printf("{\"state\":");
        print_json_string(stdout, state);
        printf(",\"exit_code\":%d,\"quorum\":%s,\"votes_seen\":%u,\"node_count\":%u,\"quorum_needed\":%u,\"membership_seconds\":%llu,\"online_nodes\":%u,\"active_resources\":%u,\"resource_count\":%u,\"disabled_resources\":%u,\"down_resources\":%u",
               rc, status.has_quorum ? "true" : "false", status.votes_seen,
               status.node_count, status.quorum_needed,
               (unsigned long long)status.membership_seconds,
               online_nodes, active_resources, status.resource_count,
               disabled_resources, down_resources);
        if (down_resources > 0)
        {
            printf(",\"down_detail\":");
            print_json_string(stdout, down_detail);
        }
        printf("}\n");
        return rc;
    }

    printf("%s - quorum=%s votes=%u/%u need=%u membership_for=%s nodes=%u/%u resources=%u/%u active",
           state, status.has_quorum ? "yes" : "no", status.votes_seen,
           status.node_count, status.quorum_needed, membership_for,
           online_nodes, status.node_count,
           active_resources, status.resource_count);
    if (disabled_resources > 0)
        printf(" disabled=%u", disabled_resources);
    if (down_resources > 0)
        printf(" down=%s", down_detail);
    printf("\n");
    return rc;
}

static int cmd_clear_conflict(const char *socket_path, const char *vip, bool json_output)
{
    int fd = connect_socket(socket_path);
    if (fd < 0)
        return 1;

    unsigned char req[LCS_MAX_FRAME];
    size_t req_len = 0;
    if (lcs_encode_clear_conflict_req(req, sizeof(req), &req_len, vip) != 0)
    {
        fprintf(stderr, "lcs: failed to encode clear-conflict request\n");
        close(fd);
        return 1;
    }
    uint32_t seq = lcs_next_seq();
    if (lcs_write_frame(fd, LCS_MSG_CLEAR_CONFLICT_REQ, seq, req, (uint32_t)req_len) != 0)
    {
        fprintf(stderr, "lcs: failed to send clear-conflict request\n");
        close(fd);
        return 1;
    }
    unsigned char payload[LCS_MAX_FRAME];
    lcs_frame_header_t hdr;
    int read_rc = lcs_read_frame(fd, &hdr, payload, sizeof(payload));
    if (read_rc <= 0)
    {
        fprintf(stderr, "lcs: invalid clear-conflict response: %s\n", lcs_protocol_error());
        close(fd);
        return 1;
    }
    if (hdr.type != LCS_MSG_CLEAR_CONFLICT_RESP && hdr.type != LCS_MSG_ERROR)
    {
        fprintf(stderr, "lcs: invalid clear-conflict response: got message type %u, expected %u or %u\n", hdr.type, LCS_MSG_CLEAR_CONFLICT_RESP, LCS_MSG_ERROR);
        close(fd);
        return 1;
    }
    close(fd);
    int32_t status = -1;
    char message[128]; lcs_diagnostic_t diagnostic = {0};
    if (decode_cli_simple(payload, hdr.length, &status, message, sizeof(message), &diagnostic) != 0)
    {
        fprintf(stderr, "lcs: invalid clear-conflict response payload\n");
        return 1;
    }
    if (status != 0)
    {
        if (json_output)
            print_cli_response_json(false, message, &diagnostic);
        else
            { fprintf(stderr, "lcs: ");
                if (diagnostic.code) diagnostic_print(stderr, &diagnostic);
                else fprintf(stderr, "%s\n", message); }
        return 1;
    }
    if (json_output)
        print_cli_response_json(true, message, &diagnostic);
    else
        printf("%s\n", message);
    return 0;
}

static int cmd_config_validate(const char *config_path, const char *input_path, bool json_output)
{
    lcs_config_t *configs = calloc(2, sizeof(*configs));
    char *document = NULL, error[256] = ""; uint64_t revision = 0;
    lcs_diagnostic_t diagnostic = {0};
    size_t length = 0; FILE *input = NULL; bool valid = false;
    if (!configs) { snprintf(error, sizeof(error), "cannot allocate validation context"); goto result; }
    if (lcs_config_load(config_path, &configs[0], error, sizeof(error))) goto result;
    input = !strcmp(input_path, "-") ? stdin : fopen(input_path, "rb");
    if (!input) { snprintf(error, sizeof(error), "cannot open resource JSON: %s", strerror(errno)); goto result; }
    document = malloc(LCS_RESOURCE_DOCUMENT_MAX + 1u);
    if (!document) { snprintf(error, sizeof(error), "cannot allocate resource JSON input"); goto result; }
    while (length < LCS_RESOURCE_DOCUMENT_MAX + 1u)
    {
        size_t count = fread(document + length, 1, LCS_RESOURCE_DOCUMENT_MAX + 1u - length, input);
        length += count;
        if (ferror(input)) { snprintf(error, sizeof(error), "cannot read resource JSON input"); goto result; }
        if (!count) break;
    }
    valid = !lcs_resource_config_decode_diagnostic(document, length, &configs[0], &configs[1], &revision, error, sizeof(error), &diagnostic) &&
        !lcs_resource_config_check_duplicates(&configs[0], &configs[1], error, sizeof(error), &diagnostic);
result:
    if (input && input != stdin) fclose(input);
    if (json_output)
    {
        printf("{\"valid\":%s", valid ? "true" : "false");
        if (valid)
            printf(",\"schema_version\":%u,\"revision\":%llu,\"resource_count\":%zu,\"group_count\":%zu",
                configs[1].resource_schema_version, (unsigned long long)revision, configs[1].resource_count, configs[1].group_count);
        else { printf(",\"error\":"); print_json_string(stdout, diagnostic.code ? diagnostic_message(diagnostic.code) : error);
            if (diagnostic.code) diagnostic_json_fields(&diagnostic); }
        printf("}\n");
    }
    else if (valid)
        printf("Resource configuration is valid: schema=%u revision=%llu resources=%zu groups=%zu\n",
            configs[1].resource_schema_version, (unsigned long long)revision, configs[1].resource_count, configs[1].group_count);
    else if (diagnostic.code) { fprintf(stderr, "lcs: "); diagnostic_print(stderr, &diagnostic); }
    else fprintf(stderr, "lcs: %s\n", error);
    free(document); free(configs);
    if (fflush(stdout)) return 1;
    return valid ? 0 : 1;
}

char *cli_export(const char *socket_path, uint8_t selection, uint32_t *total, char message[256], lcs_diagnostic_t *diagnostic)
{
    memset(diagnostic, 0, sizeof(*diagnostic));
    int fd = connect_socket(socket_path);
    if (fd < 0) { diagnostic->code = LCS_DIAG_TRANSPORT_UNKNOWN; return NULL; }
    unsigned char payload[LCS_MAX_FRAME]; size_t length;
    uint32_t seq = lcs_next_seq(), received = 0;
    char *document = NULL;
    lcs_config_export_chunk_t first = {0};
    if (lcs_config_export_request_encode(selection, payload, sizeof(payload), &length) ||
        lcs_write_frame(fd, LCS_MSG_CONFIG_EXPORT_REQ, seq, payload, (uint32_t)length)) goto invalid;
    do
    {
        lcs_frame_header_t header;
        if (lcs_read_frame(fd, &header, payload, sizeof(payload)) <= 0 || header.seq != seq) goto invalid;
        if (header.type == LCS_MSG_ERROR)
        {
            int32_t status;
            if (decode_cli_simple(payload, header.length, &status, message, 256, diagnostic)) goto invalid;
            free(document); close(fd); return NULL;
        }
        lcs_config_export_chunk_t chunk; const void *data; size_t size;
        if (header.type != LCS_MSG_CONFIG_EXPORT_CHUNK ||
            lcs_config_export_chunk_decode(payload, header.length, &chunk, &data, &size) ||
            chunk.selection != selection || chunk.offset != received) goto invalid;
        if (!document)
        {
            first = chunk; document = malloc((size_t)first.total + 1u);
            if (!document) goto invalid;
        }
        if (chunk.total != first.total || chunk.revision != first.revision || chunk.authority != first.authority) goto invalid;
        memcpy(document + received, data, size); received += (uint32_t)size;
    } while (received < first.total);
    close(fd);
    document[received] = 0; *total = received;
    return document;
invalid:
    diagnostic->code = LCS_DIAG_INVALID_RESPONSE;
    free(document); close(fd); return NULL;
}

static int cmd_config_export(const char *socket_path, uint8_t selection)
{
    uint32_t total; char message[256]; lcs_diagnostic_t diagnostic;
    char *document = cli_export(socket_path, selection, &total, message, &diagnostic);
    if (!document)
    {
        if (diagnostic.code == LCS_DIAG_INVALID_RESPONSE) fprintf(stderr, "lcs: invalid or incomplete configuration export response\n");
        else if (diagnostic.code != LCS_DIAG_TRANSPORT_UNKNOWN) fprintf(stderr, "lcs: %s\n", message);
        return 1;
    }
    int failed = fwrite(document, 1, total, stdout) != total || fflush(stdout) != 0;
    free(document); return failed ? 1 : 0;
}

static int cmd_config_request_status(const char *socket_path, const char *id, bool json_output)
{
    unsigned char payload[LCS_MAX_FRAME]; size_t length;
    if (lcs_config_request_id_encode(id, payload, sizeof(payload), &length))
    { fprintf(stderr, "lcs: invalid request ID (use 1-63 letters, digits, underscores, dots or hyphens)\n"); return 2; }
    int fd = connect_socket(socket_path); if (fd < 0) return 1;
    uint32_t seq = lcs_next_seq(); lcs_frame_header_t header;
    int failed = lcs_write_frame(fd, LCS_MSG_CONFIG_REQUEST_STATUS_REQ, seq, payload, (uint32_t)length) ||
        lcs_read_frame(fd, &header, payload, sizeof(payload)) <= 0;
    close(fd);
    if (failed) { fprintf(stderr, "lcs: request-status query failed: %s\n", lcs_protocol_error()); return 1; }
    if (header.seq != seq) { fprintf(stderr, "lcs: mismatched request-status response\n"); return 1; }
    if (header.type == LCS_MSG_ERROR)
    {
        int32_t status; char message[256]; lcs_diagnostic_t diagnostic = {0};
        if (!decode_cli_simple(payload, header.length, &status, message, sizeof(message), &diagnostic)) fprintf(stderr, "lcs: %s\n", message);
        else fprintf(stderr, "lcs: invalid request-status error\n");
        return 1;
    }
    lcs_config_request_view_t view;
    if (header.type != LCS_MSG_CONFIG_REQUEST_STATUS_RESP ||
        lcs_config_request_view_decode(payload, header.length, &view) || strcmp(view.id, id))
    { fprintf(stderr, "lcs: invalid request-status response\n"); return 1; }
    const char *state = view.state == LCS_CONFIG_REQUEST_APPLIED ? "applied" : view.state == LCS_CONFIG_REQUEST_COMMITTED ? "committed" :
        view.state == LCS_CONFIG_REQUEST_RESERVED ? "reserved" : "unknown";
    const char *history = view.history == LCS_CONFIG_HISTORY_AVAILABLE ? "available" :
        view.history == LCS_CONFIG_HISTORY_RECOVERY ? "recovery-required" : "unavailable";
    if (json_output)
    {
        printf("{\"scope\":\"local\",\"request_id\":"); print_json_string(stdout, view.id);
        printf(",\"history\":\"%s\",\"state\":\"%s\",\"base_revision\":", history, state);
        if (view.state) printf("%llu,\"value_revision\":%llu,\"base_digest\":\"%s\",\"value_digest\":\"%s\"",
            (unsigned long long)view.base_revision, (unsigned long long)(view.base_revision + 1), view.base_digest, view.value_digest);
        else printf("null,\"value_revision\":null,\"base_digest\":null,\"value_digest\":null");
        puts("}");
    }
    else
    {
        printf("request: %s\nscope: local\nhistory: %s\nstate: %s%s\n", view.id, history, state,
            view.state == LCS_CONFIG_REQUEST_RESERVED ? " (outcome unknown)" : "");
        if (view.state) printf("expected base: %llu %s\nvalue: %llu %s\n",
            (unsigned long long)view.base_revision, view.base_digest, (unsigned long long)(view.base_revision + 1), view.value_digest);
    }
    return fflush(stdout) ? 1 : 0;
}

static int cmd_config_status(const char *socket_path, bool json_output)
{
    int fd = connect_socket(socket_path);
    if (fd < 0)
        return 1;
    unsigned char payload[LCS_MAX_FRAME];
    lcs_frame_header_t header;
    uint32_t seq = lcs_next_seq();
    if (lcs_write_frame(fd, LCS_MSG_CONFIG_STATUS_REQ, seq, NULL, 0) ||
        lcs_read_frame(fd, &header, payload, sizeof(payload)) <= 0)
    {
        fprintf(stderr, "lcs: configuration status request failed: %s\n", lcs_protocol_error());
        close(fd);
        return 1;
    }
    close(fd);
    if (header.type == LCS_MSG_ERROR)
    {
        int32_t status;
        char message[256]; lcs_diagnostic_t diagnostic = {0};
        if (!decode_cli_simple(payload, header.length, &status, message, sizeof(message), &diagnostic))
            fprintf(stderr, "lcs: %s\n", message);
        else
            fprintf(stderr, "lcs: invalid configuration status error\n");
        return 1;
    }
    lcs_config_status_view_t view;
    if (header.type != LCS_MSG_CONFIG_STATUS_RESP || header.seq != seq ||
        lcs_config_status_view_decode(payload, header.length, &view))
    {
        fprintf(stderr, "lcs: invalid configuration status response\n");
        return 1;
    }
    unsigned prepared = 0, matching = 0;
    for (size_t i = 0; i < view.count; i++)
    {
        prepared += view.nodes[i].known && view.nodes[i].status.prepared;
        matching += lcs_config_status_node_matches(&view, i);
    }
    if (view.diagnostic.code)
        snprintf(view.error, sizeof(view.error), "%s", diagnostic_message(view.diagnostic.code));
    const lcs_config_status_t *local = &view.nodes[view.self].status;
    if (json_output)
    {
        printf("{\"authority\":\"%s\",\"dynamic_commands\":%s,\"activation_ready\":false,\"prepared\":%s,",
               view.authority == LCS_CONFIG_AUTHORITY_JSON ? "json" : "ini", view.dynamic_commands ? "true" : "false", local->prepared ? "true" : "false");
        if (view.phase == LCS_CONFIG_DIAG_FROZEN)
        {
            printf("\"application_state\":\"frozen\",\"admitted\":false,\"error\":");
            if (*view.error) print_json_string(stdout, view.error); else printf("null");
            putchar(',');
        }
        if (view.authority == LCS_CONFIG_AUTHORITY_JSON)
        {
            printf("\"application_state\":"); print_json_string(stdout, lcs_config_status_phase_name(view.phase));
            printf(",\"admitted\":%s,\"committed_revision\":%llu,\"committed_digest\":",
                view.admitted ? "true" : "false", (unsigned long long)view.committed_revision);
            print_json_string(stdout, view.committed_digest);
            printf(",\"applied_revision\":%llu,\"applied_digest\":", (unsigned long long)view.applied_revision);
            print_json_string(stdout, view.applied_digest);
            printf(",\"pending_revision\":");
            if (view.pending_revision) printf("%llu", (unsigned long long)view.pending_revision); else printf("null");
            printf(",\"pending_digest\":");
            if (view.pending_revision) print_json_string(stdout, view.pending_digest); else printf("null");
            printf(",\"error\":");
            if (*view.error) print_json_string(stdout, view.error); else printf("null");
            putchar(',');
        }
        printf("\"cluster_uuid\":");
        if (*local->cluster_uuid) print_json_string(stdout, local->cluster_uuid); else printf("null");
        printf(",\"membership\":"); print_json_string(stdout, local->membership);
        diagnostic_json_fields(&view.diagnostic);
        printf(",\"baseline_digest\":"); print_json_string(stdout, local->baseline);
        printf(",\"prepared_members\":%u,\"matching_members\":%u,\"configured_members\":%u,\"nodes\":[",
               prepared, matching, view.count);
        for (size_t i = 0; i < view.count; i++)
        {
            const lcs_config_status_node_t *node = &view.nodes[i];
            if (i) putchar(',');
            printf("{\"name\":"); print_json_string(stdout, node->name);
            printf(",\"role\":"); print_json_string(stdout, role_name(node->role));
            printf(",\"self\":%s,\"connected\":%s,\"protocol\":%u,\"metadata_known\":%s,\"prepared\":",
                   i == view.self ? "true" : "false", node->connected ? "true" : "false",
                   node->protocol, node->known ? "true" : "false");
            printf("%s,\"matches\":%s,\"baseline_digest\":",
                   node->known ? (node->status.prepared ? "true" : "false") : "null",
                   lcs_config_status_node_matches(&view, i) ? "true" : "false");
            if (node->known) print_json_string(stdout, node->status.baseline); else printf("null");
            putchar('}');
        }
        printf("]}\n");
    }
    else
    {
        printf("Resource configuration: %s\n", view.authority == LCS_CONFIG_AUTHORITY_JSON ? "JSON" : "INI");
        if (*local->cluster_uuid)
            printf("Cluster UUID: %s\n", local->cluster_uuid);
        if (view.phase == LCS_CONFIG_DIAG_FROZEN)
            printf("Definition state: frozen; awaiting coordinated initialization\n");
        if (view.authority == LCS_CONFIG_AUTHORITY_JSON)
        {
            printf("Application: %s; admitted: %s\nCommitted: %llu %s\nApplied: %llu %s\n",
                lcs_config_status_phase_name(view.phase), view.admitted ? "yes" : "no",
                (unsigned long long)view.committed_revision, view.committed_digest,
                (unsigned long long)view.applied_revision, view.applied_digest);
            if (view.pending_revision) printf("Pending: %llu %s\n", (unsigned long long)view.pending_revision, view.pending_digest);
            else printf("Pending: none\n");
            if (*view.error) printf("%s: %s\n", view.diagnostic.code == LCS_DIAG_STORAGE_UNAVAILABLE ? "Storage problem" : "Recovery error", view.error);
        }
        printf("Dynamic definition commands: %s\n", view.dynamic_commands ? "enabled" : "unavailable");
        printf("Prepared snapshots: %u/%u; matching local snapshot: %u/%u\n", prepared, view.count, matching, view.count);
        for (size_t i = 0; i < view.count; i++)
        {
            const lcs_config_status_node_t *node = &view.nodes[i];
            printf("%s role=%s connected=%s protocol=%u prepared=%s matching=%s\n",
                   node->name, role_name(node->role), node->connected ? "yes" : "no", node->protocol,
                   node->known ? (node->status.prepared ? "yes" : "no") : "unknown",
                   lcs_config_status_node_matches(&view, i) ? "yes" : "no");
        }
    }
    return 0;
}

static int cmd_reload(const char *socket_path, bool json_output)
{
    int fd = connect_socket(socket_path);
    if (fd < 0)
        return 1;

    uint32_t seq = lcs_next_seq();
    if (lcs_write_frame(fd, LCS_MSG_RELOAD_REQ, seq, NULL, 0) != 0)
    {
        fprintf(stderr, "lcs: failed to send configuration reload request\n");
        close(fd);
        return 1;
    }
    unsigned char payload[LCS_MAX_FRAME];
    lcs_frame_header_t hdr;
    int read_rc = lcs_read_frame(fd, &hdr, payload, sizeof(payload));
    if (read_rc <= 0)
    {
        fprintf(stderr, "lcs: invalid configuration reload response: %s\n",
                lcs_protocol_error());
        close(fd);
        return 1;
    }
    if (hdr.type != LCS_MSG_RELOAD_RESP && hdr.type != LCS_MSG_ERROR)
    {
        fprintf(stderr, "lcs: invalid configuration reload response: got message type %u, expected %u or %u\n",
                hdr.type, LCS_MSG_RELOAD_RESP, LCS_MSG_ERROR);
        close(fd);
        return 1;
    }
    close(fd);

    int32_t status = -1;
    char message[128]; lcs_diagnostic_t diagnostic = {0};
    if (decode_cli_simple(payload, hdr.length, &status, message, sizeof(message), &diagnostic) != 0)
    {
        fprintf(stderr, "lcs: invalid configuration reload response payload\n");
        return 1;
    }
    if (json_output)
        print_cli_response_json(status == 0, message, &diagnostic);
    else if (status == 0)
        printf("%s\n", message);
    else
        { fprintf(stderr, "lcs: ");
                if (diagnostic.code) diagnostic_print(stderr, &diagnostic);
                else fprintf(stderr, "%s\n", message); }
    return status == 0 ? 0 : 1;
}

static int cmd_resource_control(const char *socket_path, const char *resource, uint16_t req_type, uint16_t resp_type, const char *action, bool json_output)
{
    int fd = connect_socket(socket_path);
    if (fd < 0)
        return 1;

    unsigned char req[LCS_MAX_FRAME];
    size_t req_len = 0;
    if (lcs_encode_resource_req(req, sizeof(req), &req_len, resource) != 0)
    {
        fprintf(stderr, "lcs: failed to encode resource %s request\n", action);
        close(fd);
        return 1;
    }
    uint32_t seq = lcs_next_seq();
    if (lcs_write_frame(fd, req_type, seq, req, (uint32_t)req_len) != 0)
    {
        fprintf(stderr, "lcs: failed to send resource %s request\n", action);
        close(fd);
        return 1;
    }
    unsigned char payload[LCS_MAX_FRAME];
    lcs_frame_header_t hdr;
    int read_rc = lcs_read_frame(fd, &hdr, payload, sizeof(payload));
    if (read_rc <= 0)
    {
        fprintf(stderr, "lcs: invalid resource %s response: %s\n", action, lcs_protocol_error());
        close(fd);
        return 1;
    }
    if (hdr.type != resp_type && hdr.type != LCS_MSG_ERROR)
    {
        fprintf(stderr, "lcs: invalid resource %s response: got message type %u, expected %u or %u\n", action, hdr.type, resp_type, LCS_MSG_ERROR);
        close(fd);
        return 1;
    }
    close(fd);
    int32_t status = -1;
    char message[128]; lcs_diagnostic_t diagnostic = {0};
    if (decode_cli_simple(payload, hdr.length, &status, message, sizeof(message), &diagnostic) != 0)
    {
        fprintf(stderr, "lcs: invalid resource %s response payload\n", action);
        return 1;
    }
    if (status != 0)
    {
        if (json_output)
            print_cli_response_json(false, message, &diagnostic);
        else
            { fprintf(stderr, "lcs: ");
                if (diagnostic.code) diagnostic_print(stderr, &diagnostic);
                else fprintf(stderr, "%s\n", message); }
        return 1;
    }
    if (json_output)
        print_cli_response_json(true, message, &diagnostic);
    else
        printf("%s\n", message);
    return 0;
}

static int cmd_move(const char *socket_path, const char *vip, const char *node, bool json_output)
{
    int fd = connect_socket(socket_path);
    if (fd < 0)
        return 1;

    unsigned char req[LCS_MAX_FRAME];
    size_t req_len = 0;
    if (lcs_encode_move_req(req, sizeof(req), &req_len, vip, node) != 0)
    {
        fprintf(stderr, "lcs: failed to encode move request\n");
        close(fd);
        return 1;
    }
    uint32_t seq = lcs_next_seq();
    if (lcs_write_frame(fd, LCS_MSG_MOVE_REQ, seq, req, (uint32_t)req_len) != 0)
    {
        fprintf(stderr, "lcs: failed to send move request\n");
        close(fd);
        return 1;
    }
    unsigned char payload[LCS_MAX_FRAME];
    lcs_frame_header_t hdr;
    int read_rc = lcs_read_frame(fd, &hdr, payload, sizeof(payload));
    if (read_rc <= 0)
    {
        fprintf(stderr, "lcs: invalid move response: %s\n", lcs_protocol_error());
        close(fd);
        return 1;
    }
    if (hdr.type != LCS_MSG_MOVE_RESP && hdr.type != LCS_MSG_ERROR)
    {
        fprintf(stderr, "lcs: invalid move response: got message type %u, expected %u or %u\n", hdr.type, LCS_MSG_MOVE_RESP, LCS_MSG_ERROR);
        close(fd);
        return 1;
    }
    close(fd);
    int32_t status = -1;
    char message[128]; lcs_diagnostic_t diagnostic = {0};
    if (decode_cli_simple(payload, hdr.length, &status, message, sizeof(message), &diagnostic) != 0)
    {
        fprintf(stderr, "lcs: invalid move response payload\n");
        return 1;
    }
    if (status != 0)
    {
        if (json_output)
            print_cli_response_json(false, message, &diagnostic);
        else
            { fprintf(stderr, "lcs: ");
                if (diagnostic.code) diagnostic_print(stderr, &diagnostic);
                else fprintf(stderr, "%s\n", message); }
        return 1;
    }
    if (json_output)
        print_cli_response_json(true, message, &diagnostic);
    else
        printf("%s\n", message);
    return 0;
}

static int print_mutation_result(const lcs_config_mutation_result_t *response, bool json_output)
{
    static const char *names[] = {"applied", "rejected", "pending", "unknown", "unchanged"};
    const lcs_config_request_view_t *view = &response->request;
    if (json_output)
    {
        printf("{\"scope\":\"local\",\"request_id\":"); print_json_string(stdout, view->id);
        printf(",\"result\":\"%s\",\"committed_revision\":", names[response->result]);
        if (response->result == LCS_CONFIG_MUTATION_UNCHANGED)
        { printf("%llu,\"committed_digest\":", (unsigned long long)response->unchanged_revision); print_json_string(stdout, response->unchanged_digest); }
        else if (view->state >= LCS_CONFIG_REQUEST_COMMITTED)
        { printf("%llu,\"committed_digest\":", (unsigned long long)(view->base_revision + 1)); print_json_string(stdout, view->value_digest); }
        else printf("null,\"committed_digest\":null");
        printf(",\"applied_revision\":");
        if (response->result == LCS_CONFIG_MUTATION_UNCHANGED) printf("%llu", (unsigned long long)response->unchanged_revision);
        else if (view->state == LCS_CONFIG_REQUEST_APPLIED) printf("%llu", (unsigned long long)(view->base_revision + 1)); else printf("null");
        printf(",\"reason\":"); print_json_string(stdout, diagnostic_message(response->diagnostic.code));
        diagnostic_json_fields(&response->diagnostic); puts("}");
    }
    else
    {
        if (verbose_output) printf("request: %s\n", view->id);
        bool done = response->result == LCS_CONFIG_MUTATION_APPLIED || response->result == LCS_CONFIG_MUTATION_UNCHANGED;
        const char *result_color = done ? COLOR_GREEN :
            response->result == LCS_CONFIG_MUTATION_REJECTED ? COLOR_RED : COLOR_YELLOW;
        printf("result: %s%s%s", color(result_color), done ? "done" : names[response->result], color(COLOR_RESET));
        if (done)
            putchar('\n');
        else
        {
            if (!verbose_output && (response->result == LCS_CONFIG_MUTATION_PENDING || response->result == LCS_CONFIG_MUTATION_UNKNOWN))
                printf(" [request_id=%s]", view->id);
            printf(": ");
            diagnostic_print(stdout, &response->diagnostic);
        }
        if (verbose_output && view->state >= LCS_CONFIG_REQUEST_COMMITTED)
            printf("committed value: %llu %s\n", (unsigned long long)(view->base_revision + 1), view->value_digest);
    }
    return response->result == LCS_CONFIG_MUTATION_UNCHANGED ? 0 : response->result;
}
static int submit_once(const char *socket_path, const lcs_config_mutation_t *request, const char *import_document,
               size_t import_length, lcs_config_mutation_result_t *response)
{
    unsigned char payload[LCS_MAX_FRAME]; size_t length;
    memset(response, 0, sizeof(*response));
    response->result = LCS_CONFIG_MUTATION_UNKNOWN;
    strcpy(response->request.id, request->id);
    if (import_document ? lcs_config_import_begin_encode(request, (uint32_t)import_length, payload, sizeof(payload), &length) :
        lcs_config_mutation_encode(request, payload, sizeof(payload), &length))
    { lcs_diagnostic_set(&response->diagnostic, LCS_DIAG_REQUEST_LIMIT, NULL, NULL, NULL); return -1; }
    if (verbose_output) fprintf(stderr, "lcs: request_id=%s\n", response->request.id);
    lcs_diagnostic_set(&response->diagnostic, LCS_DIAG_TRANSPORT_UNKNOWN, NULL, NULL, NULL);
    int fd = connect_socket(socket_path);
    if (fd < 0) return 0;
    struct timeval timeout = {.tv_sec = 35};
    /* A peer may reject BEGIN or disconnect while a bulk body is still being
     * written. Preserve the request ID/unknown outcome rather than dying on EPIPE. */
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) || signal(SIGPIPE, SIG_IGN) == SIG_ERR)
    { close(fd); return 0; }
    uint32_t seq = lcs_next_seq(); lcs_frame_header_t header;
    int failed = lcs_write_frame(fd, import_document ? LCS_MSG_CONFIG_IMPORT_BEGIN : LCS_MSG_CONFIG_MUTATION_REQ,
        seq, payload, (uint32_t)length);
    for (size_t offset = 0; import_document && !failed && offset < import_length; )
    {
        size_t count = import_length - offset;
        if (count > LCS_MAX_FRAME - LCS_CONFIG_IMPORT_CHUNK_HEADER) count = LCS_MAX_FRAME - LCS_CONFIG_IMPORT_CHUNK_HEADER;
        failed = lcs_config_import_chunk_encode((uint32_t)offset, import_document + offset, count, payload, sizeof(payload), &length) ||
            lcs_write_frame(fd, LCS_MSG_CONFIG_IMPORT_CHUNK, seq, payload, (uint32_t)length);
        offset += count;
    }
    if (!failed) failed = lcs_read_frame(fd, &header, payload, sizeof(payload)) <= 0;
    close(fd);
    if (failed) return 0;
    lcs_config_mutation_result_t decoded; int32_t status; char message[256]; lcs_diagnostic_t diagnostic = {0};
    if (header.seq == seq && header.type == LCS_MSG_ERROR &&
        !decode_cli_simple(payload, header.length, &status, message, sizeof(message), &diagnostic) && diagnostic.code == LCS_DIAG_WAITING)
    { response->result = LCS_CONFIG_MUTATION_REJECTED; response->diagnostic = diagnostic; }
    else if (header.seq != seq || header.type != LCS_MSG_CONFIG_MUTATION_RESP ||
        lcs_config_mutation_result_decode(payload, header.length, &decoded) || strcmp(decoded.request.id, response->request.id))
        lcs_diagnostic_set(&response->diagnostic, LCS_DIAG_INVALID_RESPONSE, NULL, NULL, NULL);
    else *response = decoded;
    return 0;
}

static void new_request_id(char id[LCS_CONFIG_REQUEST_MAX + 1])
{ snprintf(id, LCS_CONFIG_REQUEST_MAX + 1, "cli-%016llx-%016llx", (unsigned long long)lcs_random_u64(), (unsigned long long)lcs_random_u64()); }

/* Returns -1 when the request does not fit. Otherwise response holds the
 * outcome, which stays unknown when the connection breaks. Members exchange
 * their state regularly, and apply a change at slightly different times. A
 * request which arrives then is refused without any effect; repeat it briefly.
 * Without a request ID this chooses one, and a change overtaken by another one
 * is submitted again on top of it. */
int cli_submit(const char *socket_path, lcs_config_mutation_t *request, const char *import_document,
               size_t import_length, lcs_config_mutation_result_t *response)
{
    bool choose_id = !*request->id;
    uint64_t start = lcs_now_ms(), deadline = start + 2000u;
    if (choose_id) new_request_id(request->id);
    for (;; usleep(100000))
    {
        int result = submit_once(socket_path, request, import_document, import_length, response);
        if (result || response->result != LCS_CONFIG_MUTATION_REJECTED) return result;
        uint64_t now = lcs_now_ms();
        if (response->diagnostic.code == LCS_DIAG_OVERTAKEN)
        {
            if (!choose_id || now - start >= 30000u) return result;
            new_request_id(request->id);
            deadline = now + 2000u;
        }
        else if (now >= deadline ||
            (response->diagnostic.code != LCS_DIAG_COORDINATOR_BUSY && response->diagnostic.code != LCS_DIAG_PROPOSAL_NOT_ADMITTED &&
             response->diagnostic.code != LCS_DIAG_DEFINITIONS_FENCED))
            return result;
    }
}

static int cmd_definition_mutation(const char *socket_path, int argc, char **argv, const char *id,
                                     bool revision_set, uint64_t revision, const char *digest, bool json_output,
                                     const char *import_document, size_t import_length)
{
    if (!import_document)
    {
        int minimum = 3, maximum = LCS_CONFIG_MUTATION_ARG_MAX;
        if (argc >= 2 && !strcmp(argv[1], "create")) minimum = 4;
        else if (argc >= 2 && !strcmp(argv[1], "update")) minimum = 4;
        else if (argc >= 2 && (!strcmp(argv[1], "delete") || !strcmp(argv[1], "remove") || !strcmp(argv[1], "enable") || !strcmp(argv[1], "disable"))) maximum = 3;
        else if (argc >= 2 && !strcmp(argv[1], "group"))
        {
            minimum = 4;
            if (argc >= 3 && (!strcmp(argv[2], "update") || !strcmp(argv[2], "add"))) minimum = 5;
        }
        if (argc < minimum || argc > maximum)
        {
            lcs_diagnostic_t diagnostic = {.code = LCS_DIAG_INVALID_ARGUMENT_COUNT};
            strcpy(diagnostic.field, "command");
            snprintf(diagnostic.value, sizeof(diagnostic.value), "resource %s%s%s", argv[1],
                !strcmp(argv[1], "group") && argc >= 3 ? " " : "",
                !strcmp(argv[1], "group") && argc >= 3 ? argv[2] : "");
            if (json_output) print_cli_response_json(false, diagnostic_message(diagnostic.code), &diagnostic);
            else { fprintf(stderr, "lcs: "); diagnostic_print(stderr, &diagnostic); }
            return 2;
        }
    }
    lcs_config_mutation_t *request = calloc(1, sizeof(*request));
    if (!request) { fprintf(stderr, "lcs: cannot allocate request\n"); return 1; }
    if (id && (strlen(id) > LCS_CONFIG_REQUEST_MAX || !lcs_valid_name(id)))
    { free(request); fprintf(stderr, "lcs: invalid request ID\n"); return 2; }
    if (id) strcpy(request->id, id);
    request->revision_set = revision_set; request->revision = revision;
    if (digest)
    {
        if (strlen(digest) != 64 || strspn(digest, "0123456789abcdef") != 64)
        {
            free(request); lcs_diagnostic_t diagnostic;
            lcs_diagnostic_set(&diagnostic, LCS_DIAG_INVALID_OPTION, NULL, "expected-digest", digest);
            if (json_output) print_cli_response_json(false, "expected digest must be 64 lowercase hexadecimal characters", &diagnostic);
            else fprintf(stderr, "lcs: expected digest must be 64 lowercase hexadecimal characters\n");
            return 2;
        }
        request->digest_set = true; strcpy(request->digest, digest);
    }
    request->argc = argc;
    if (argc > LCS_CONFIG_MUTATION_ARG_MAX) { free(request); fprintf(stderr, "lcs: too many definition arguments\n"); return 2; }
    for (int i = 0; i < argc; i++) request->argv[i] = argv[i];
    lcs_config_mutation_result_t response;
    if (cli_submit(socket_path, request, import_document, import_length, &response))
    {
        free(request);
        if (json_output) print_cli_response_json(false, diagnostic_message(response.diagnostic.code), &response.diagnostic);
        else { fprintf(stderr, "lcs: "); diagnostic_print(stderr, &response.diagnostic); }
        return 2;
    }
    free(request);
    return print_mutation_result(&response, json_output);
}

static int cmd_config_import(const char *socket_path, const char *path, const char *id,
                                bool revision_set, uint64_t revision, const char *digest, bool json_output)
{
    FILE *input = !strcmp(path, "-") ? stdin : fopen(path, "rb");
    char *document = NULL, error[256] = ""; size_t length = 0;
    if (!input) snprintf(error, sizeof(error), "cannot open resource JSON: %s", strerror(errno));
    else if (!(document = malloc(LCS_RESOURCE_DOCUMENT_MAX + 1u))) snprintf(error, sizeof(error), "cannot allocate import input");
    else
    {
        while (length <= LCS_RESOURCE_DOCUMENT_MAX)
        {
            size_t count = fread(document + length, 1, LCS_RESOURCE_DOCUMENT_MAX + 1u - length, input);
            length += count;
            if (ferror(input)) { snprintf(error, sizeof(error), "cannot read import input"); break; }
            if (!count) break;
        }
        if (!*error && (!length || length > LCS_RESOURCE_DOCUMENT_MAX))
            snprintf(error, sizeof(error), "import document must contain 1 to 524288 bytes");
    }
    if (input && input != stdin) fclose(input);
    if (*error)
    {
        if (json_output) print_simple_response_json(false, error); else fprintf(stderr, "lcs: %s\n", error);
        free(document); return 1; /* No request was constructed or sent. */
    }
    char *arguments[] = {"config", "import", "json"};
    int result = cmd_definition_mutation(socket_path, 3, arguments, id, revision_set, revision, digest,
        json_output, document, length);
    free(document); return result;
}

static int cmd_resource(const char *socket_path, int argc, char **argv, int optind, bool json_output)
{
    if (optind >= argc)
    {
        usage(stderr);
        return 2;
    }

    const char *cmd = argv[optind++];
    if (strcmp(cmd, "list") == 0)
    {
        if (optind != argc)
        {
            usage(stderr);
            return 2;
        }
        return cmd_resource_list(socket_path, json_output);
    }
    if (strcmp(cmd, "move") == 0)
    {
        if (optind + 2 != argc)
        {
            usage(stderr);
            return 2;
        }
        return cmd_move(socket_path, argv[optind], argv[optind + 1], json_output);
    }
    if (strcmp(cmd, "start") == 0)
    {
        if (optind + 1 != argc)
        {
            usage(stderr);
            return 2;
        }
        return cmd_resource_control(socket_path, argv[optind], LCS_MSG_RESOURCE_START_REQ, LCS_MSG_RESOURCE_START_RESP, "start", json_output);
    }
    if (strcmp(cmd, "stop") == 0)
    {
        if (optind + 1 != argc)
        {
            usage(stderr);
            return 2;
        }
        return cmd_resource_control(socket_path, argv[optind],
                                    LCS_MSG_RESOURCE_STOP_REQ,
                                    LCS_MSG_RESOURCE_STOP_RESP,
                                    "stop",
                                    json_output);
    }
    if (strcmp(cmd, "clear-conflict") == 0)
    {
        if (optind + 1 != argc)
        {
            usage(stderr);
            return 2;
        }
        return cmd_clear_conflict(socket_path, argv[optind], json_output);
    }

    usage(stderr);
    return 2;
}

int main(int argc, char **argv)
{
    const char *socket_path = LCS_DEFAULT_SOCKET_PATH;
    const char *config_path = NULL;
    const char *request_id = NULL, *expected_digest = NULL;
    bool expected_revision_set = false; uint64_t expected_revision = 0;
    bool socket_selected = false;
    bool json_output = false;
    bool show_version = false;
    bool no_colors = false, force = false;
    int opt;
    static const struct option long_opts[] = {
        { "socket", required_argument, NULL, 's' },
        { "config", required_argument, NULL, 'c' },
        { "json", no_argument, NULL, 'j' },
        { "no-colors", no_argument, NULL, 1000 },
        { "request-id", required_argument, NULL, 1001 },
        { "expected-revision", required_argument, NULL, 1002 },
        { "expected-digest", required_argument, NULL, 1003 },
        { "force", no_argument, NULL, 1004 },
        { "verbose", no_argument, NULL, 'v' },
        { "version", no_argument, NULL, 'V' },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    while ((opt = getopt_long(argc, argv, "s:c:jvhV", long_opts, NULL)) != -1)
    {
        switch (opt)
        {
            case 's':
                socket_path = optarg;
                socket_selected = true;
                break;
            case 'c':
                config_path = optarg;
                break;
            case 'j':
                json_output = true;
                break;
            case 1000:
                no_colors = true;
                break;
            case 1001:
                if (request_id) { fprintf(stderr, "lcs: repeated --request-id\n"); return 2; }
                request_id = optarg; break;
            case 1002:
                if (expected_revision_set || !*optarg) return 2;
                for (const unsigned char *p = (const unsigned char *)optarg; *p; p++)
                {
                    if (*p < '0' || *p > '9' || expected_revision > ((uint64_t)INT64_MAX - 1 - (*p - '0')) / 10)
                    { fprintf(stderr, "lcs: invalid expected revision\n"); return 2; }
                    expected_revision = expected_revision * 10 + (*p - '0');
                }
                expected_revision_set = true; break;
            case 1003:
                if (expected_digest) return 2;
                expected_digest = optarg; break;
            case 1004:
                force = true; break;
            case 'v':
                verbose_output = true;
                break;
            case 'V':
                show_version = true;
                break;
            case 'h':
                usage(stdout);
                return 0;
            default:
                usage(stderr);
                return 2;
        }
    }
    const char *term = getenv("TERM");
    const char *no_color = getenv("NO_COLOR");
    colors_enabled = !no_colors && !json_output && isatty(STDOUT_FILENO) &&
                     !(no_color && *no_color) && !(term && strcmp(term, "dumb") == 0);
    if (show_version)
    {
        if (json_output)
        {
            printf("{\"version\":");
            print_json_string(stdout, LCS_VERSION);
            printf(",\"build_flags\":{\"WITH_SYSTEMD\":%s}}\n", LCS_SYSTEMD_SUPPORT ? "true" : "false");
        } else
        {
            printf("lcs %s build_flags=WITH_SYSTEMD=%s\n", LCS_VERSION, LCS_WITH_SYSTEMD_VALUE);
        }
        return 0;
    }
    if (optind >= argc)
    {
        usage(stderr);
        return 2;
    }
    const char *cmd = argv[optind++];
    if (!strcmp(cmd, "host") || !strcmp(cmd, "cluster"))
    {
        if (config_path || request_id || expected_revision_set || expected_digest) { usage(stderr); return 2; }
        int result = !strcmp(cmd, "host") ? cmd_host(socket_path, argc - optind, argv + optind, force, json_output) :
            force ? 2 : cmd_cluster(socket_path, argc - optind, argv + optind, json_output);
        if (result == 2) usage(stderr);
        return result;
    }
    if (force) { usage(stderr); return 2; }
    bool definition_mutation = !strcmp(cmd, "resource") && optind < argc &&
        (!strcmp(argv[optind], "create") || !strcmp(argv[optind], "update") || !strcmp(argv[optind], "delete") ||
         !strcmp(argv[optind], "remove") || !strcmp(argv[optind], "enable") || !strcmp(argv[optind], "disable") || !strcmp(argv[optind], "group"));
    if (definition_mutation)
    {
        if (config_path) { fprintf(stderr, "lcs: --config is only supported for config validate\n"); return 2; }
        return cmd_definition_mutation(socket_path, argc - optind + 1, argv + optind - 1, request_id,
            expected_revision_set, expected_revision, expected_digest, json_output, NULL, 0);
    }
    bool import_command = !strcmp(cmd, "config") && optind < argc && !strcmp(argv[optind], "import");
    if (import_command)
    {
        if (config_path || optind + 2 != argc) { usage(stderr); return 2; }
        return cmd_config_import(socket_path, argv[optind + 1], request_id,
            expected_revision_set, expected_revision, expected_digest, json_output);
    }
    if (request_id || expected_revision_set || expected_digest)
    { fprintf(stderr, "lcs: request/base options require a resource definition or config import command\n"); return 2; }
    bool validation_command = !strcmp(cmd, "config") && optind < argc && !strcmp(argv[optind], "validate");
    if (config_path && !validation_command)
    { fprintf(stderr, "lcs: --config is only supported for config validate\n"); return 2; }
    if (validation_command)
    {
        if (optind + 2 != argc) { usage(stderr); return 2; }
        if (socket_selected)
        { fprintf(stderr, "lcs: config validate is offline; --socket is not supported\n"); return 2; }
        return cmd_config_validate(config_path ? config_path : LCS_DEFAULT_CONFIG_PATH, argv[optind + 1], json_output);
    }

    /*
     * Temporary compatibility alias for the pre-resource CLI syntax.
     * Remove this entire block once `lcs move` compatibility is retired.
     */
    if (strcmp(cmd, "move") == 0)
    {
        fprintf(stderr, "lcs: warning: 'lcs move' is deprecated; use 'lcs resource move' instead\n");
        if (optind + 2 != argc)
        {
            usage(stderr);
            return 2;
        }
        return cmd_move(socket_path, argv[optind], argv[optind + 1], json_output);
    }
    /* End temporary `lcs move` compatibility alias. */

    if (strcmp(cmd, "status") == 0)
    {
        if (optind != argc)
        {
            usage(stderr);
            return 2;
        }
        return cmd_status(socket_path, json_output);
    }
    if (strcmp(cmd, "nrpe") == 0)
    {
        if (optind != argc)
        {
            usage(stderr);
            return 2;
        }
        return cmd_nrpe(socket_path, json_output);
    }
    if (strcmp(cmd, "reload") == 0)
    {
        if (optind != argc)
        {
            usage(stderr);
            return 2;
        }
        return cmd_reload(socket_path, json_output);
    }
    if (strcmp(cmd, "config") == 0)
    {
        if (optind + 2 == argc && !strcmp(argv[optind], "request-status"))
            return cmd_config_request_status(socket_path, argv[optind + 1], json_output);
        if (optind + 1 == argc && !strcmp(argv[optind], "status"))
            return cmd_config_status(socket_path, json_output);
        if (optind < argc && !strcmp(argv[optind], "export") && optind + 2 >= argc)
        {
            uint8_t selection = LCS_CONFIG_EXPORT_COMMITTED;
            if (optind + 2 == argc)
            {
                if (!strcmp(argv[optind + 1], "applied")) selection = LCS_CONFIG_EXPORT_APPLIED;
                else if (strcmp(argv[optind + 1], "committed")) { usage(stderr); return 2; }
            }
            return cmd_config_export(socket_path, selection);
        }
        usage(stderr);
        return 2;
    }
    if (strcmp(cmd, "resource") == 0)
        return cmd_resource(socket_path, argc, argv, optind, json_output);
    usage(stderr);
    return 2;
}
