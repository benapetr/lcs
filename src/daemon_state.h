// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#ifndef LCS_DAEMON_STATE_H
#define LCS_DAEMON_STATE_H

#include "config.h"
#include "config_bootstrap.h"
#include "config_runtime.h"
#include "protocol.h"
#include "config_status_protocol.h"
#include "config_readiness.h"
#include "config_freeze_protocol.h"
#include "config_coordinator.h"
#include "config_transaction.h"
#include "config_reconcile.h"
#include "config_stops.h"
#include "util.h"
#include "resource_frame.h"

#include <sys/socket.h>
#include <sys/types.h>

#define LCS_FRAME_HEADER_SIZE ((size_t)sizeof(lcs_frame_header_t))
#define LCS_PEER_INBUF_SIZE   (LCS_FRAME_HEADER_SIZE + LCS_MAX_FRAME)
#define LCS_PEER_OUTBUF_SIZE  ((LCS_FRAME_HEADER_SIZE + LCS_MAX_FRAME) * 4u)
#define LCS_HANDSHAKE_MAX     (LCS_MAX_NODES * 2)
#define LCS_CLI_SERVER_MAX 32
#define LCS_CLI_SERVER_INBUF_SIZE  LCS_PEER_INBUF_SIZE
#define LCS_CLI_SERVER_OUTBUF_SIZE LCS_PEER_INBUF_SIZE
#define LCS_MOVE_OP_MAX 16
#define LCS_MOVE_REQ_PAYLOAD_SIZE ((LCS_NAME_MAX + 1u) * 2u)
#define LCS_MOVE_RESP_PAYLOAD_SIZE 256u
#define LCS_LEASE_OP_MAX LCS_MAX_RESOURCES
/* A lease operation or a move has at most one request to each peer. */
#define LCS_MAX_PEER_RPC_INFLIGHT (LCS_LEASE_OP_MAX + LCS_MOVE_OP_MAX)
#define LCS_LEASE_RESP_PAYLOAD_SIZE 256u
#define LCS_PEER_ADDR_MAX 8

typedef enum
{
    LCS_PEER_DISCONNECTED = 0,
    LCS_PEER_CONNECTING,
    LCS_PEER_HELLO_SENT,
    LCS_PEER_ESTABLISHED,
} peer_conn_state_t;

typedef enum
{
    LCS_HOOK_NONE = 0,
    LCS_HOOK_PRE_START,
    LCS_HOOK_POST_START,
    LCS_HOOK_PRE_STOP,
    LCS_HOOK_POST_STOP,
} resource_hook_type_t;

typedef enum
{
    LCS_SERVICE_OP_NONE = 0,
    LCS_SERVICE_OP_START,
    LCS_SERVICE_OP_STOP,
    LCS_SERVICE_OP_ROLLBACK_STOP,
    LCS_SERVICE_OP_HEALTH,
    LCS_SERVICE_OP_STARTUP_CLEANUP,
    LCS_SERVICE_OP_STATE_REPLACE,
    LCS_SERVICE_OP_CANCELLING,
} resource_service_op_type_t;

typedef struct
{
    pid_t pid;
    resource_hook_type_t type;
    resource_hook_type_t next_type;
    uint64_t deadline_ms;
    uint64_t epoch;
    uint64_t lease_id;
    uint64_t next_epoch;
    uint64_t next_lease_id;
    bool kill_sent;
    bool discard_result;
} resource_hook_runtime_t;

typedef struct
{
    pid_t pid;
    uint64_t deadline_ms;
    uint64_t epoch;
    uint64_t lease_id;
    bool kill_sent;
    bool discard_result;
} resource_vip_probe_runtime_t;

typedef enum
{
    LCS_VIP_OP_NONE = 0,
    LCS_VIP_OP_ADD,
    LCS_VIP_OP_STOP,
    LCS_VIP_OP_ROLLBACK_STOP,
    LCS_VIP_OP_STARTUP_CLEANUP,
    LCS_VIP_OP_STATE_REPLACE,
    LCS_VIP_OP_ANNOUNCE,
    LCS_VIP_OP_CANCELLING,
    LCS_VIP_OP_REPAIR,
} resource_vip_op_type_t;

typedef struct
{
    int owner_node;
    uint64_t owner_instance_id;
    lcs_resource_state_t state;
    uint64_t epoch;
    uint64_t lease_id;
    uint64_t deadline_ms;
    char reason[LCS_REASON_MAX + 1];
} resource_replacement_runtime_t;

typedef struct
{
    pid_t pid;
    resource_vip_op_type_t op;
    resource_vip_op_type_t next_op;
    uint64_t deadline_ms;
    bool kill_sent;
    uint64_t epoch;
    uint64_t lease_id;
    bool stop_post_hook;
    bool handoff;
    int handoff_source_node;
    uint32_t handoff_response_seq;
    resource_replacement_runtime_t replacement;
} resource_vip_runtime_t;

typedef struct
{
    int owner_node;
    uint64_t owner_instance_id;
    lcs_resource_state_t state;
    uint64_t epoch;
    uint64_t lease_id;
    uint64_t deadline_ms;
    char reason[LCS_REASON_MAX + 1];
} resource_service_replacement_runtime_t;

typedef struct
{
    pid_t pid;
    resource_service_op_type_t op;
    resource_service_op_type_t next_op;
    uint64_t deadline_ms;
    bool kill_sent;
    uint64_t epoch;
    uint64_t lease_id;
    uint64_t next_health_ms;
    uint64_t next_kill_ms;
    bool stop_post_hook;
    bool handoff;
    int handoff_source_node;
    uint32_t handoff_response_seq;
    resource_service_replacement_runtime_t replacement;
} resource_service_runtime_t;

typedef struct
{
    lcs_resource_state_t state;
    int owner_node;
    uint64_t owner_instance_id;
    /* Observed ownership/safety epoch; never a failed acquisition proposal. */
    uint64_t epoch;
    uint64_t lease_id;
    uint64_t lease_deadline_ms;
    uint64_t renew_after_ms;
    uint64_t next_activation_attempt_ms;
    uint64_t failover_count;
    uint64_t home_generation;
    uint64_t disabled_generation;
    bool failover_pending;
    bool home_blocked;
    bool disabled;
    bool start_failed;
    uint64_t start_trouble_until_ms; /* A start failed here lately; running elsewhere is better. */
    int activation_result, cleanup_result;
    const char *start_error;         /* Why the last start here failed. */
    unsigned activation_attempts, cleanup_attempts;
    uint64_t next_cleanup_attempt_ms, last_failure_log_ms;
    bool shutdown_release_required;
    bool shutdown_release_confirmed;
    bool handoff_pending;            /* Waits for dependent resources or its pre_stop hook. */
    bool handoff_pre_stop;           /* That hook still has to run. */
    int handoff_source_node;
    uint32_t handoff_response_seq;
    uint64_t handoff_epoch;
    uint64_t handoff_lease_id;
    bool startup_cleanup_failed;
    bool startup_cleanup_broadcast_pending;
    uint64_t next_startup_cleanup_attempt_ms;
    uint64_t logged_lease_id;        /* log_once(): the lease, and what was logged about it. */
    uint8_t logged;
    resource_hook_runtime_t hook;
    resource_vip_probe_runtime_t vip_probe;
    resource_vip_runtime_t vip;
    resource_service_runtime_t service;
    char conflict_reason[LCS_REASON_MAX + 1];
} resource_runtime_t;

/* Private voter promise.  This must never be serialized as resource state. */
typedef struct
{
    bool active;
    int owner_node;
    uint64_t owner_instance_id;
    uint64_t epoch;
    uint64_t lease_id;
    uint64_t deadline_ms;
    uint64_t promised_epoch;
} lease_grant_t;

typedef void (*peer_rpc_callback_t)(void *ctx, int status, const unsigned char *payload, uint32_t len);

typedef struct
{
    bool active;
    bool done;
    int status;
    int peer_idx;
    uint32_t seq;
    uint16_t req_type;
    uint16_t expected_type;
    uint64_t deadline_ms;
    unsigned char *resp_payload;
    size_t resp_cap;
    uint32_t *resp_len;
    peer_rpc_callback_t callback;
    void *callback_ctx;
} peer_rpc_runtime_t;

typedef struct
{
    bool online;
    bool voting_ready;
    bool initial_sync_complete;
    int fd;
    peer_conn_state_t conn_state;
    bool outbound;
    peer_rpc_runtime_t in_flight[LCS_MAX_PEER_RPC_INFLIGHT];
    uint64_t instance_id;
    uint64_t last_seen_ms;
    uint64_t next_connect_attempt_ms;
    uint64_t next_heartbeat_ms;
    bool state_sync_pending;
    uint32_t start_failed_mask;
    uint32_t start_trouble_mask;
    uint64_t recovering_since_ms;
    bool was_ready; /* Voted since it came online. */
    uint64_t connect_deadline_ms;
    uint32_t hello_seq;
    uint32_t backoff_ms;
    struct sockaddr_storage resolved_addrs[LCS_PEER_ADDR_MAX];
    socklen_t resolved_addr_lens[LCS_PEER_ADDR_MAX];
    size_t resolved_addr_count;
    size_t connect_addr_index;
    size_t failed_addr_count; /* Tried since the last pause between attempts. */
    uint32_t seen_request_seqs[LCS_SEQ_CACHE_SIZE];
    size_t seen_request_pos;
    unsigned char *inbuf;
    size_t in_len;
    unsigned char *outbuf;
    size_t out_off;
    size_t out_len;
    uint16_t protocol_version;
    lcs_config_status_t config_status;
    bool config_status_known;
    uint64_t config_status_sent;
    lcs_resource_generation_t resource_generation;
    bool resource_generation_known, resource_generation_matches;
} peer_runtime_t;

typedef struct
{
    bool active;
    int fd;
    struct sockaddr_storage source_address;
    uint64_t deadline_ms;
    unsigned char *inbuf;
    size_t in_len;
    unsigned char *outbuf;
    size_t out_off;
    size_t out_len;
    int node_idx;
    uint64_t instance_id;
    bool voting_ready;
    uint16_t protocol_version;
    bool reject_after_flush;
} inbound_handshake_t;

typedef struct
{
    bool active;
    int fd;
    uint64_t id;
    uint64_t deadline_ms;
    unsigned char *inbuf;
    size_t in_len;
    unsigned char *outbuf;
    size_t out_off;
    size_t out_len;
    bool close_after_flush;
    char *import_document;
    uint32_t import_total, import_used, import_seq;
    unsigned char import_metadata[256];
    size_t import_metadata_length;
    bool mutation_waiting;
    char mutation_id[LCS_CONFIG_REQUEST_MAX + 1];
    uint32_t mutation_seq;
    uint64_t mutation_base; /* The revision which the change was made for. */
    char mutation_value[LCS_CONFIG_DIGEST_SIZE];
    bool mutation_overtaken;
    char *export_document;
    size_t export_length, export_offset;
    uint64_t export_revision;
    uint32_t export_seq;
    uint8_t export_authority, export_selection;
} cli_server_runtime_t;

typedef enum
{
    LCS_MOVE_ORIGIN_NONE = 0,
    LCS_MOVE_ORIGIN_CLI_SERVER,
    LCS_MOVE_ORIGIN_PEER,
} move_origin_t;

typedef enum
{
    LCS_MOVE_PHASE_NONE = 0,
    LCS_MOVE_PHASE_WAIT_TARGET,
    LCS_MOVE_PHASE_PREPARE_TARGET,
    LCS_MOVE_PHASE_WAIT_OWNER_RELEASE,
    LCS_MOVE_PHASE_WAIT_OLD_LEASE_EXPIRY,
    LCS_MOVE_PHASE_WAIT_LEASE,
    LCS_MOVE_PHASE_RELEASE_FAILED_LEASE,
    LCS_MOVE_PHASE_WAIT_ACTIVE,
} move_phase_t;

struct move_runtime;

typedef struct
{
    struct move_runtime *move;
    uint64_t move_id;
    int node_idx;
} move_rpc_context_t;

typedef struct move_runtime
{
    bool active;
    uint64_t id;
    move_origin_t origin;
    move_phase_t phase;
    uint64_t deadline_ms;
    uint64_t wait_until_ms;
    int cli_server_slot;
    uint64_t cli_server_id;
    uint32_t cli_server_seq;
    int source_node_idx;
    uint32_t peer_seq;
    int resource_idx;
    int target_idx;
    int old_owner_idx;
    uint64_t old_epoch;
    uint64_t old_lease_id;
    uint64_t epoch;
    uint64_t lease_id;
    uint64_t grant_deadline_ms;
    int votes;
    int pending_rpcs;
    bool peer_done;
    int peer_status;
    unsigned char peer_resp[LCS_MOVE_RESP_PAYLOAD_SIZE];
    uint32_t peer_resp_len;
    bool rpc_done[LCS_MAX_NODES];
    int rpc_status[LCS_MAX_NODES];
    bool lease_acked[LCS_MAX_NODES];
    unsigned char rpc_resp[LCS_MAX_NODES][LCS_MOVE_RESP_PAYLOAD_SIZE];
    uint32_t rpc_resp_len[LCS_MAX_NODES];
    move_rpc_context_t rpc_ctx[LCS_MAX_NODES];
    bool manual;                     /* Requested by a user here, who may be gone. */
    bool home_noted, home_before;
    uint16_t final_code;
    char final_message[128];
} move_runtime_t;

typedef enum
{
    LCS_LEASE_OP_NONE = 0,
    LCS_LEASE_OP_ACQUIRE,
    LCS_LEASE_OP_RENEW,
    LCS_LEASE_OP_RELEASE,
} lease_op_type_t;

struct lease_runtime;

typedef struct
{
    struct lease_runtime *op;
    uint64_t op_id;
    int node_idx;
} lease_rpc_context_t;

typedef struct lease_runtime
{
    bool active;
    uint64_t id;
    lease_op_type_t type;
    int resource_idx;
    int owner_idx;
    uint64_t epoch;
    uint64_t lease_id;
    uint64_t grant_deadline_ms;
    uint64_t deadline_ms;
    int votes;
    int pending_rpcs;
    bool release_notify;
    bool release_notified;
    int release_response_node;
    uint32_t release_response_seq;
    bool rpc_done[LCS_MAX_NODES];
    int rpc_status[LCS_MAX_NODES];
    bool acked[LCS_MAX_NODES];
    unsigned char rpc_resp[LCS_MAX_NODES][LCS_LEASE_RESP_PAYLOAD_SIZE];
    uint32_t rpc_resp_len[LCS_MAX_NODES];
    lease_rpc_context_t rpc_ctx[LCS_MAX_NODES];
} lease_runtime_t;

typedef struct
{
    lcs_config_t candidate;
    char config_path[LCS_PATH_MAX + 1];
    bool loaded;
    bool request_pending;
    bool auto_load_blocked;
    bool agreed;
    bool drain_started;
    bool ready;
    bool commit_requested;
    bool commit_broadcast;
    bool committed_transition;
    bool catchup;
    bool catchup_proof;
    bool catchup_require_full_fingerprint;
    uint32_t participant_mask;
    uint32_t pending_participant_mask;
    uint64_t active_generation;
    uint64_t voting_fingerprint;
    uint64_t full_fingerprint;
    uint64_t catchup_voting_fingerprint;
    uint64_t catchup_full_fingerprint;
    uint64_t next_announce_ms;
    uint64_t all_ready_since_ms;
    uint64_t commit_not_before_ms;
    uint64_t excluded_lease_not_before_ms;
    bool mismatch_logged;
    bool peer_loaded[LCS_MAX_NODES];
    bool peer_agreed[LCS_MAX_NODES];
    bool peer_ready[LCS_MAX_NODES];
    uint32_t peer_participant_mask[LCS_MAX_NODES];
    uint64_t peer_voting_fingerprint[LCS_MAX_NODES];
    uint64_t peer_full_fingerprint[LCS_MAX_NODES];
} config_reload_runtime_t;

typedef struct
{
    lcs_config_t cfg;
    int self_index;
    uint64_t instance_id;
    bool voting_ready;
    uint64_t voting_not_before_ms;
    uint32_t quorum_needed;
    uint32_t votes_seen;
    uint64_t started_ms;
    uint16_t effective_protocol_version;
    uint64_t next_placement_ms;
    uint64_t membership_mask;
    uint64_t membership_since_ms;
    bool had_quorum;
    bool no_quorum_state_cleared;
    peer_runtime_t peers[LCS_MAX_NODES];
    inbound_handshake_t handshakes[LCS_HANDSHAKE_MAX];
    cli_server_runtime_t cli_servers[LCS_CLI_SERVER_MAX];
    uint64_t next_cli_server_id;
    uint64_t next_move_id;
    move_runtime_t moves[LCS_MOVE_OP_MAX];
    uint64_t next_lease_op_id;
    lease_runtime_t lease_ops[LCS_LEASE_OP_MAX];
    resource_runtime_t resources[LCS_MAX_RESOURCES];
    lease_grant_t lease_grants[LCS_MAX_RESOURCES];
    uint32_t old_lease_ms, old_renew_ms; /* Before the timing changed; see lease_timing_changed. */
    uint64_t old_timing_until_ms;
    config_reload_runtime_t config_reload;
    lcs_resource_generation_t resource_generation;
    bool resource_generation_enabled, resource_generation_admitted;
    bool config_application_fenced, config_application_remapping;
    bool stopping; /* The daemon is shutting down. */
    uint32_t config_application_drain_mask;
    lcs_config_bootstrap_t config_bootstrap;
    lcs_config_runtime_t config_runtime;
    lcs_config_status_t config_status;
    uint64_t config_status_generation;
    uint64_t config_status_retry_ms;
    uint64_t config_status_keepalive_ms;
    lcs_config_readiness_t config_readiness;
    lcs_config_initialization_round_t config_initialization;
    uint64_t config_initialization_attempt, config_initialization_next_send_ms;
    bool config_initialization_requested;
    bool config_initialization_auto_resume;
    bool config_freeze_draining, config_freeze_drained, config_freeze_locks_confirmed;
    lcs_config_initialization_round_t config_freeze_locks;
    uint64_t config_freeze_locks_next_ms, config_freeze_locks_retry_ms;
    char config_freeze_error[256];
    bool config_activation_auto_resume;
    uint64_t config_activation_attempt, config_activation_retry_ms;
    uint64_t config_initialization_retry_ms;
    struct
    {
        lcs_config_freeze_message_t query;
        uint64_t deadline_ms, next_send_ms;
        bool pending;
    } config_freeze_waiters[LCS_MAX_NODES];
    lcs_config_coordinator_t config_coordinator;
    lcs_config_transactions_t config_transactions;
    lcs_config_stops_t config_stops;
    /* After an unverified installation, refuse grants for resources born after
     * the older revision until leases of an excused member must have expired. */
    uint64_t config_hold_until_ms, config_hold_after_revision;
    uint64_t config_readiness_attempt;
    uint64_t config_readiness_next_send_ms;
    uint64_t config_readiness_retry_ms;
    bool config_bootstrap_initialized;
} daemon_state_t;

extern daemon_state_t g_state;

static inline bool resource_config_is_fenced(int resource_idx)
{
    return g_state.config_application_fenced &&
        (g_state.config_application_remapping || (resource_idx >= 0 && resource_idx < LCS_MAX_RESOURCES &&
         (g_state.config_application_drain_mask & (UINT32_C(1) << resource_idx))));
}

static inline bool resource_grant_held(int resource_idx)
{
    return g_state.config_hold_until_ms && resource_idx >= 0 && (size_t)resource_idx < g_state.cfg.resource_count &&
        g_state.cfg.resources[resource_idx].birth_revision > g_state.config_hold_after_revision &&
        lcs_now_ms() < g_state.config_hold_until_ms;
}

enum
{
    LCS_EPOLL_CLI_SERVER_LISTENER            = 1,
    LCS_EPOLL_PEER             = 2,
    LCS_EPOLL_METRICS          = 3,
    LCS_EPOLL_PEER_CONN_BASE   = 1000,
    LCS_EPOLL_HANDSHAKE_BASE   = 5000,
    LCS_EPOLL_CLI_SERVER_BASE = 9000,
    LCS_EPOLL_METRICS_CLIENT_BASE = 10000,
};

enum
{
    LCS_HELLO_MODE_PERSISTENT = 1,
};

#endif
