// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_DIAGNOSTIC_H
#define LCS_DIAGNOSTIC_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>
/* Stable local API codes. Never renumber or reuse values. Context is data,
 * never an English template or a fragment of a daemon diagnostic. */
enum {
    LCS_DIAG_OK = 0,
    LCS_DIAG_INVALID_REQUEST = 1,
    LCS_DIAG_INVALID_ARGUMENT_COUNT = 2,
    LCS_DIAG_INVALID_DEFINITION = 3,
    LCS_DIAG_INVALID_ADDRESS = 4,
    LCS_DIAG_INVALID_INTERFACE = 5,
    LCS_DIAG_INVALID_SERVICE_UNIT = 6,
    LCS_DIAG_INVALID_RESOURCE_TYPE = 7,
    LCS_DIAG_INVALID_NAME = 8,
    LCS_DIAG_INVALID_OPTION = 9,
    LCS_DIAG_DUPLICATE_OPTION = 10,
    LCS_DIAG_INVALID_PRIORITY = 11,
    LCS_DIAG_INVALID_DEPENDENCY = 12,
    LCS_DIAG_DEPENDENCY_CYCLE = 13,
    LCS_DIAG_UNKNOWN_RESOURCE = 14,
    LCS_DIAG_UNKNOWN_GROUP = 15,
    LCS_DIAG_UNKNOWN_NODE = 16,
    LCS_DIAG_GROUP_EXISTS = 17,
    LCS_DIAG_RESOURCE_EXISTS = 18,
    LCS_DIAG_NOT_GROUP_MEMBER = 19,
    LCS_DIAG_INVALID_GROUP_POLICY = 20,
    LCS_DIAG_INVALID_HOOK = 21,
    LCS_DIAG_REVISION_CONFLICT = 22,
    LCS_DIAG_REVISION_EXHAUSTED = 23,
    LCS_DIAG_INVALID_JSON = 24,
    LCS_DIAG_INVALID_DOCUMENT = 25,
    LCS_DIAG_DOCUMENT_LIMIT = 26,
    LCS_DIAG_OUT_OF_MEMORY = 27,
    LCS_DIAG_NOT_ACTIVATED = 28,
    LCS_DIAG_HISTORY_UNAVAILABLE = 29,
    LCS_DIAG_DESCRIPTOR_UNKNOWN = 30,
    LCS_DIAG_REQUEST_CONFLICT = 31,
    LCS_DIAG_RESERVATION_PENDING = 32,
    LCS_DIAG_HISTORY_FULL = 33,
    LCS_DIAG_FULL_MEMBER_REQUIRED = 34,
    LCS_DIAG_RECOVERY_REQUIRED = 35,
    LCS_DIAG_APPLICATION_BLOCKED = 36,
    LCS_DIAG_DEFINITIONS_FENCED = 37,
    LCS_DIAG_NO_QUORUM = 38,
    LCS_DIAG_COORDINATOR_BUSY = 39,
    LCS_DIAG_PROPOSAL_NOT_ADMITTED = 40,
    LCS_DIAG_APPLIED = 41,
    LCS_DIAG_COMMITTED_RECOVERY = 42,
    LCS_DIAG_COMMITTED_BLOCKED = 43,
    LCS_DIAG_HISTORICAL_COMMIT = 44,
    LCS_DIAG_ADMISSION_PENDING = 45,
    LCS_DIAG_HISTORY_RECOVERY = 46,
    LCS_DIAG_OUTCOME_UNKNOWN = 47,
    LCS_DIAG_TRANSPORT_UNKNOWN = 48,
    LCS_DIAG_INVALID_RESPONSE = 49,
    LCS_DIAG_OPERATION_FAILED = 50,
    LCS_DIAG_RELOAD_FROZEN = 51,
    LCS_DIAG_RELOAD_UNSUPPORTED = 52,
    LCS_DIAG_RELOAD_LOCKED = 53,
    LCS_DIAG_RELOAD_REQUESTED = 54,
    LCS_DIAG_RESOURCE_STOPPED = 55,
    LCS_DIAG_MOVE_COMPLETED = 56,
    LCS_DIAG_CONFLICT_CLEARED = 57,
    LCS_DIAG_RESOURCE_CONFLICT = 58,
    LCS_DIAG_STOP_FAILED = 59,
    LCS_DIAG_REQUEST_LIMIT = 60,
    LCS_DIAG_INTERFACE_NOT_FOUND = 61,
    LCS_DIAG_START_FAILED = 62,
    LCS_DIAG_CONFIG_DISABLED = 63,
    LCS_DIAG_HOST_EXISTS = 64,
    LCS_DIAG_HOST_LIMIT = 65,
    LCS_DIAG_LAST_HOST = 66,
    LCS_DIAG_LOCAL_HOST = 67,
    LCS_DIAG_HOST_NOT_READY = 68,
    LCS_DIAG_WAITING = 69,
    LCS_DIAG_IN_CLUSTER = 70,
    LCS_DIAG_CLUSTER_INIT_FAILED = 71,
    LCS_DIAG_JOIN_FAILED = 72,
    LCS_DIAG_ONE_HOST = 73,
    LCS_DIAG_STORAGE_UNAVAILABLE = 74,
    LCS_DIAG_OVERTAKEN = 75,
    LCS_DIAG_DEPENDENCY_ELSEWHERE = 76,
    LCS_DIAG_MOVE_FAILED = 77,
    LCS_DIAG_MOVE_STARTED = 78,
    LCS_DIAG_BACKEND_USED = 79,
    LCS_DIAG_GROUP_CONFLICT = 80,
    LCS_DIAG_INVALID_TIMING = 81,
    LCS_DIAG_DAEMON_UNREACHABLE = 82, /* These two come from the CLI itself. */
    LCS_DIAG_DAEMON_TOO_OLD = 83,
    LCS_DIAG_TARGET_QUORUM_ONLY = 84,
    LCS_DIAG_STOP_REQUESTED = 85,
    LCS_DIAG_START_REQUESTED = 86,
    LCS_DIAG_NO_CONFLICT = 87,
    LCS_DIAG_DAEMON_STOPPING = 88,
};
typedef struct {
    uint16_t code;
    uint32_t line;
    char subject[65], field[33], value[257];
} lcs_diagnostic_t;
static inline void lcs_diagnostic_set(lcs_diagnostic_t *d, uint16_t code,
                                      const char *subject, const char *field, const char *value)
{
    if (!d) return;
    memset(d, 0, sizeof(*d)); d->code = code;
    if (subject) snprintf(d->subject, sizeof(d->subject), "%s", subject);
    if (field) snprintf(d->field, sizeof(d->field), "%s", field);
    if (value) snprintf(d->value, sizeof(d->value), "%s", value);
}
static inline const char *lcs_diagnostic_name(uint16_t code)
{
    switch (code) {
        case LCS_DIAG_OK: return "ok";
        case LCS_DIAG_INVALID_REQUEST: return "invalid-request";
        case LCS_DIAG_INVALID_ARGUMENT_COUNT: return "invalid-argument-count";
        case LCS_DIAG_INVALID_DEFINITION: return "invalid-definition";
        case LCS_DIAG_INVALID_ADDRESS: return "invalid-address";
        case LCS_DIAG_INVALID_INTERFACE: return "invalid-interface";
        case LCS_DIAG_INVALID_SERVICE_UNIT: return "invalid-service-unit";
        case LCS_DIAG_INVALID_RESOURCE_TYPE: return "invalid-resource-type";
        case LCS_DIAG_INVALID_NAME: return "invalid-name";
        case LCS_DIAG_INVALID_OPTION: return "invalid-option";
        case LCS_DIAG_DUPLICATE_OPTION: return "duplicate-option";
        case LCS_DIAG_INVALID_PRIORITY: return "invalid-priority";
        case LCS_DIAG_INVALID_DEPENDENCY: return "invalid-dependency";
        case LCS_DIAG_DEPENDENCY_CYCLE: return "dependency-cycle";
        case LCS_DIAG_UNKNOWN_RESOURCE: return "unknown-resource";
        case LCS_DIAG_UNKNOWN_GROUP: return "unknown-group";
        case LCS_DIAG_UNKNOWN_NODE: return "unknown-node";
        case LCS_DIAG_GROUP_EXISTS: return "group-exists";
        case LCS_DIAG_RESOURCE_EXISTS: return "resource-exists";
        case LCS_DIAG_NOT_GROUP_MEMBER: return "not-group-member";
        case LCS_DIAG_INVALID_GROUP_POLICY: return "invalid-group-policy";
        case LCS_DIAG_INVALID_HOOK: return "invalid-hook";
        case LCS_DIAG_REVISION_CONFLICT: return "revision-conflict";
        case LCS_DIAG_REVISION_EXHAUSTED: return "revision-exhausted";
        case LCS_DIAG_INVALID_JSON: return "invalid-json";
        case LCS_DIAG_INVALID_DOCUMENT: return "invalid-document";
        case LCS_DIAG_DOCUMENT_LIMIT: return "document-limit";
        case LCS_DIAG_OUT_OF_MEMORY: return "out-of-memory";
        case LCS_DIAG_NOT_ACTIVATED: return "not-activated";
        case LCS_DIAG_HISTORY_UNAVAILABLE: return "history-unavailable";
        case LCS_DIAG_DESCRIPTOR_UNKNOWN: return "descriptor-unknown";
        case LCS_DIAG_REQUEST_CONFLICT: return "request-conflict";
        case LCS_DIAG_RESERVATION_PENDING: return "reservation-pending";
        case LCS_DIAG_HISTORY_FULL: return "history-full";
        case LCS_DIAG_FULL_MEMBER_REQUIRED: return "full-member-required";
        case LCS_DIAG_RECOVERY_REQUIRED: return "recovery-required";
        case LCS_DIAG_APPLICATION_BLOCKED: return "application-blocked";
        case LCS_DIAG_DEFINITIONS_FENCED: return "definitions-fenced";
        case LCS_DIAG_NO_QUORUM: return "no-quorum";
        case LCS_DIAG_COORDINATOR_BUSY: return "coordinator-busy";
        case LCS_DIAG_PROPOSAL_NOT_ADMITTED: return "proposal-not-admitted";
        case LCS_DIAG_APPLIED: return "applied";
        case LCS_DIAG_COMMITTED_RECOVERY: return "committed-recovery";
        case LCS_DIAG_COMMITTED_BLOCKED: return "committed-blocked";
        case LCS_DIAG_HISTORICAL_COMMIT: return "historical-commit";
        case LCS_DIAG_ADMISSION_PENDING: return "admission-pending";
        case LCS_DIAG_HISTORY_RECOVERY: return "history-recovery";
        case LCS_DIAG_OUTCOME_UNKNOWN: return "outcome-unknown";
        case LCS_DIAG_TRANSPORT_UNKNOWN: return "transport-unknown";
        case LCS_DIAG_INVALID_RESPONSE: return "invalid-response";
        case LCS_DIAG_OPERATION_FAILED: return "operation-failed";
        case LCS_DIAG_RELOAD_FROZEN: return "reload-frozen";
        case LCS_DIAG_RELOAD_UNSUPPORTED: return "reload-unsupported";
        case LCS_DIAG_RELOAD_LOCKED: return "reload-locked";
        case LCS_DIAG_RELOAD_REQUESTED: return "reload-requested";
        case LCS_DIAG_RESOURCE_STOPPED: return "resource-stopped";
        case LCS_DIAG_MOVE_COMPLETED: return "move-completed";
        case LCS_DIAG_CONFLICT_CLEARED: return "conflict-cleared";
        case LCS_DIAG_RESOURCE_CONFLICT: return "resource-conflict";
        case LCS_DIAG_STOP_FAILED: return "stop-failed";
        case LCS_DIAG_REQUEST_LIMIT: return "request-limit";
        case LCS_DIAG_INTERFACE_NOT_FOUND: return "interface-not-found";
        case LCS_DIAG_START_FAILED: return "start-failed";
        case LCS_DIAG_CONFIG_DISABLED: return "resource-disabled";
        case LCS_DIAG_HOST_EXISTS: return "host-exists";
        case LCS_DIAG_HOST_LIMIT: return "host-limit";
        case LCS_DIAG_LAST_HOST: return "last-host";
        case LCS_DIAG_LOCAL_HOST: return "local-host";
        case LCS_DIAG_HOST_NOT_READY: return "host-not-ready";
        case LCS_DIAG_WAITING: return "not-in-cluster";
        case LCS_DIAG_IN_CLUSTER: return "already-in-cluster";
        case LCS_DIAG_CLUSTER_INIT_FAILED: return "cluster-init-failed";
        case LCS_DIAG_JOIN_FAILED: return "join-failed";
        case LCS_DIAG_ONE_HOST: return "one-host-at-a-time";
        case LCS_DIAG_STORAGE_UNAVAILABLE: return "storage-unavailable";
        case LCS_DIAG_OVERTAKEN: return "overtaken";
        case LCS_DIAG_DEPENDENCY_ELSEWHERE: return "dependency-elsewhere";
        case LCS_DIAG_MOVE_FAILED: return "move-failed";
        case LCS_DIAG_MOVE_STARTED: return "move-started";
        case LCS_DIAG_BACKEND_USED: return "backend-used";
        case LCS_DIAG_GROUP_CONFLICT: return "group-conflict";
        case LCS_DIAG_INVALID_TIMING: return "invalid-timing";
        case LCS_DIAG_DAEMON_UNREACHABLE: return "daemon-unreachable";
        case LCS_DIAG_DAEMON_TOO_OLD: return "daemon-too-old";
        case LCS_DIAG_TARGET_QUORUM_ONLY: return "target-quorum-only";
        case LCS_DIAG_STOP_REQUESTED: return "stop-requested";
        case LCS_DIAG_START_REQUESTED: return "start-requested";
        case LCS_DIAG_NO_CONFLICT: return "no-conflict";
        case LCS_DIAG_DAEMON_STOPPING: return "daemon-stopping";
        default: return "unknown-error";
    }
}
#endif
