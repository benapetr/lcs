// SPDX-License-Identifier: GPL-3.0-or-later

#include "cluster.h"
#include "lease.h"
#include "peer.h"
#include "protocol.h"

#include <assert.h>
#include <stdarg.h>
#include <string.h>

daemon_state_t g_state;

static uint64_t fake_now_ms;
static bool quorum_available;
static int activation_count;
static int drop_count;
static int commit_count;

typedef struct
{
    bool active;
    int node_idx;
    uint16_t type;
    peer_rpc_callback_t callback;
    void *callback_ctx;
} pending_rpc_t;

static pending_rpc_t pending[LCS_MAX_NODES];

uint64_t lcs_now_ms(void)
{
    return fake_now_ms;
}

uint64_t lcs_jittered_delay_ms(uint32_t base_ms)
{
    return base_ms;
}

static bool quorum_returns;
bool cluster_quorum_returns(void) { return quorum_returns; }

int cluster_has_quorum(void)
{
    return quorum_available;
}

bool cluster_local_voting_ready(void)
{
    return g_state.voting_ready;
}

const char *cluster_node_name_or_none(int node_idx)
{
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count)
        return "-";
    return g_state.cfg.nodes[node_idx].name;
}

int peer_rpc_async(int epoll_fd, int node_idx, uint16_t req_type,
                   const void *req_payload, uint32_t req_len,
                   uint16_t expected_type, unsigned char *resp_payload,
                   size_t resp_cap, uint32_t *resp_len, uint32_t timeout_ms,
                   peer_rpc_callback_t callback, void *callback_ctx)
{
    (void)epoll_fd;
    (void)req_payload;
    (void)req_len;
    (void)expected_type;
    (void)resp_payload;
    (void)resp_cap;
    (void)resp_len;
    (void)timeout_ms;
    assert(node_idx > 0 && (size_t)node_idx < g_state.cfg.node_count);
    assert(!pending[node_idx].active);
    pending[node_idx].active = true;
    pending[node_idx].node_idx = node_idx;
    pending[node_idx].type = req_type;
    pending[node_idx].callback = callback;
    pending[node_idx].callback_ctx = callback_ctx;
    return 0;
}

void peer_detach_rpcs_by_context(void *callback_ctx)
{
    for (size_t i = 0; i < LCS_MAX_NODES; i++)
    {
        if (pending[i].active && pending[i].callback_ctx == callback_ctx)
            pending[i].active = false;
    }
}

void peer_broadcast_lease_commit(int epoll_fd, const void *payload, uint32_t len)
{
    (void)epoll_fd;
    (void)payload;
    (void)len;
    commit_count++;
}

int peer_queue_simple_resp(int epoll_fd, int node_idx, uint32_t seq,
                           uint16_t type, int32_t status,
                           const char *message)
{
    (void)epoll_fd;
    (void)node_idx;
    (void)seq;
    (void)type;
    (void)status;
    (void)message;
    return 0;
}

int resources_activate_acquired_local(int resource_idx, uint64_t epoch,
                                      uint64_t lease_id, int epoll_fd)
{
    (void)resource_idx;
    (void)epoch;
    (void)lease_id;
    (void)epoll_fd;
    activation_count++;
    return 0;
}

void resources_drop_local(int resource_idx, int epoll_fd)
{
    (void)epoll_fd;
    resource_runtime_t *res = &g_state.resources[resource_idx];
    drop_count++;
    res->owner_node = -1;
    res->owner_instance_id = 0;
    res->state = LCS_RES_STOPPED;
    res->lease_id = 0;
    res->lease_deadline_ms = 0;
    res->renew_after_ms = 0;
}

int resources_begin_state_replacement(int resource_idx, int owner_node,
                                      uint64_t owner_instance_id,
                                      lcs_resource_state_t state,
                                      uint64_t epoch, uint64_t lease_id,
                                      uint64_t deadline_ms,
                                      const char *reason, int epoll_fd)
{
    (void)resource_idx;
    (void)owner_node;
    (void)owner_instance_id;
    (void)state;
    (void)epoch;
    (void)lease_id;
    (void)deadline_ms;
    (void)reason;
    (void)epoll_fd;
    assert(!"unexpected local ownership replacement");
    return -1;
}

int resources_release_for_handoff(int resource_idx, uint64_t epoch,
                                  uint64_t lease_id, int epoll_fd)
{
    (void)resource_idx;
    (void)epoch;
    (void)lease_id;
    (void)epoll_fd;
    return 0;
}

void lcs_log_info(const char *fmt, ...)
{
    (void)fmt;
}

void lcs_log_warn(const char *fmt, ...)
{
    (void)fmt;
}

void lcs_log_debug(const char *fmt, ...)
{
    (void)fmt;
}

static void initialize_state(void)
{
    memset(&g_state, 0, sizeof(g_state));
    memset(pending, 0, sizeof(pending));
    fake_now_ms = 1000;
    quorum_available = true;
    activation_count = 0;
    drop_count = 0;
    commit_count = 0;

    g_state.self_index = 0;
    g_state.instance_id = 100;
    g_state.voting_ready = true;
    g_state.quorum_needed = 2;
    g_state.votes_seen = 3;
    g_state.cfg.node_count = 3;
    g_state.cfg.resource_count = 1;
    g_state.cfg.lease_ms = 5000;
    g_state.cfg.renew_ms = 1000;
    g_state.cfg.peer_timeout_ms = 500;
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        g_state.cfg.nodes[i].role = LCS_NODE_FULL;
        g_state.cfg.nodes[i].name[0] = (char)('A' + i);
        g_state.cfg.nodes[i].name[1] = '\0';
    }
    strcpy(g_state.cfg.resources[0].name, "resource");
    g_state.resources[0].owner_node = -1;
    g_state.resources[0].state = LCS_RES_STOPPED;
    for (size_t i = 0; i < LCS_LEASE_OP_MAX; i++)
    {
        g_state.lease_ops[i].resource_idx = -1;
        g_state.lease_ops[i].owner_idx = -1;
        g_state.lease_ops[i].release_response_node = -1;
    }
}

static void finish_rpc(int node_idx, int status)
{
    pending_rpc_t rpc = pending[node_idx];
    assert(rpc.active);
    pending[node_idx].active = false;

    unsigned char response[LCS_LEASE_RESP_PAYLOAD_SIZE];
    size_t response_len = 0;
    assert(lcs_encode_simple_resp(response, sizeof(response), &response_len,
                                  status, status == 0 ? "ack" : "reject") == 0);
    rpc.callback(rpc.callback_ctx, 0, response, (uint32_t)response_len);
}

static lease_runtime_t *active_operation(void)
{
    for (size_t i = 0; i < LCS_LEASE_OP_MAX; i++)
    {
        if (g_state.lease_ops[i].active)
            return &g_state.lease_ops[i];
    }
    return NULL;
}

static void establish_local_ownership(uint64_t deadline_ms)
{
    resource_runtime_t *res = &g_state.resources[0];
    res->owner_node = 0;
    res->owner_instance_id = g_state.instance_id;
    res->state = LCS_RES_ACTIVE;
    res->epoch = 7;
    res->lease_id = 77;
    res->lease_deadline_ms = deadline_ms;
    res->renew_after_ms = fake_now_ms;

    lease_grant_t *grant = &g_state.lease_grants[0];
    grant->active = true;
    grant->owner_node = 0;
    grant->owner_instance_id = g_state.instance_id;
    grant->epoch = 7;
    grant->lease_id = 77;
    grant->deadline_ms = deadline_ms;
    grant->promised_epoch = 7;
}

static void test_acquire_requires_processed_majority(void)
{
    initialize_state();
    assert(lease_start_acquire(0, 0, 1, 11, -1) == 0);

    /* A peer may have granted while its ACK remains lost or unprocessed. */
    assert(pending[1].type == LCS_MSG_LEASE_REQ);
    assert(g_state.resources[0].owner_node == -1);
    assert(activation_count == 0);

    finish_rpc(1, -1);
    finish_rpc(2, -1);
    lease_process_operations(-1);
    assert(!lease_operation_active(0));
    assert(g_state.resources[0].owner_node == -1);
    assert(activation_count == 0);
    assert(commit_count == 0);
}

static void test_acquire_commits_after_majority(void)
{
    initialize_state();
    assert(lease_start_acquire(0, 0, 1, 11, -1) == 0);
    finish_rpc(1, 0);
    finish_rpc(2, -1);
    lease_process_operations(-1);

    assert(g_state.resources[0].owner_node == 0);
    assert(g_state.resources[0].lease_deadline_ms == 6000);
    assert(activation_count == 1);
    assert(commit_count == 1);
}

static void test_majority_does_not_wait_for_silent_host(void)
{
    initialize_state();
    assert(lease_start_acquire(0, 0, 1, 11, -1) == 0);
    fake_now_ms += 20;
    finish_rpc(1, 0);
    lease_process_operations(-1);
    assert(!lease_operation_active(0) && activation_count == 1 && commit_count == 1);
    assert(!pending[2].active);
    assert(g_state.resources[0].lease_deadline_ms == 6000);
    assert(g_state.resources[0].renew_after_ms == 2000);

    fake_now_ms = 2000;
    assert(lease_start_renew(0, -1) == 0);
    fake_now_ms += 20;
    lease_process_operations(-1);
    assert(lease_operation_active(0) && commit_count == 1);
    finish_rpc(1, 0);
    lease_process_operations(-1);
    assert(!lease_operation_active(0) && commit_count == 2 && drop_count == 0);
    assert(g_state.resources[0].lease_deadline_ms == 7000);
    assert(g_state.resources[0].renew_after_ms == 3000);
}

static void test_unanswered_renewal_is_repeated_in_time(void)
{
    initialize_state();
    g_state.cfg.peer_timeout_ms = g_state.cfg.lease_ms;
    establish_local_ownership(5000);
    assert(lease_start_renew(0, -1) == 0);
    finish_rpc(1, -1);
    lease_process_operations(-1);
    assert(lease_operation_active(0));
    fake_now_ms += 1700;
    lease_process_operations(-1);
    assert(!lease_operation_active(0) && drop_count == 0);
    assert(g_state.resources[0].lease_deadline_ms == 5000);
    assert(g_state.resources[0].renew_after_ms <= fake_now_ms);
    assert(lease_start_renew(0, -1) == 0);
    finish_rpc(1, 0);
    lease_process_operations(-1);
    assert(!lease_operation_active(0) && drop_count == 0);
    assert(g_state.resources[0].lease_deadline_ms == fake_now_ms + g_state.cfg.lease_ms);
}

static void test_discarded_acquire_is_released_on_silent_host(void)
{
    initialize_state();
    assert(lease_start_acquire(0, 0, 1, 11, -1) == 0);
    finish_rpc(1, 0);
    quorum_available = false;
    lease_process_operations(-1);
    assert(activation_count == 0);
    assert(pending[1].active && pending[1].type == LCS_MSG_LEASE_RELEASE);
    assert(pending[2].active && pending[2].type == LCS_MSG_LEASE_RELEASE);
}

static void test_failed_renew_does_not_extend_owner_deadline(void)
{
    initialize_state();
    establish_local_ownership(4000);
    assert(lease_start_renew(0, -1) == 0);
    finish_rpc(1, -1);
    finish_rpc(2, -1);
    lease_process_operations(-1);

    assert(g_state.resources[0].lease_deadline_ms == 4000);
    assert(g_state.resources[0].owner_node == 0);
    assert(drop_count == 0);
    assert(commit_count == 0);

    fake_now_ms = 3100;
    assert(lease_start_renew(0, -1) == 0);
    finish_rpc(1, -1);
    finish_rpc(2, -1);
    lease_process_operations(-1);
    assert(drop_count == 1);
    assert(g_state.resources[0].state == LCS_RES_STOPPED);
}

/* Without quorum a renewal drops the resource, unless the others are about to
 * follow a change of the configuration, and the lease still lasts. */
static void test_renewal_without_quorum(void)
{
    for (int returns = 0; returns < 2; returns++)
    {
        initialize_state();
        establish_local_ownership(4000);
        assert(lease_start_renew(0, -1) == 0);
        quorum_available = 0; quorum_returns = returns;
        finish_rpc(1, -1);
        finish_rpc(2, -1);
        lease_process_operations(-1);
        assert(drop_count == !returns);
    }
    quorum_available = 1;
    assert(lease_start_renew(0, -1) == 0);
    quorum_available = 0;
    fake_now_ms = 4000;
    lease_process_operations(-1);
    assert(drop_count == 1);
    quorum_returns = false; quorum_available = 1;
}

static void test_slow_majority_uses_operation_deadline(void)
{
    initialize_state();
    establish_local_ownership(7000);
    assert(lease_start_renew(0, -1) == 0);
    lease_runtime_t *op = active_operation();
    assert(op != NULL);
    uint64_t proposed_deadline = op->grant_deadline_ms;

    fake_now_ms += 400;
    finish_rpc(1, 0);
    finish_rpc(2, -1);
    lease_process_operations(-1);
    assert(g_state.resources[0].lease_deadline_ms == proposed_deadline);
    assert(g_state.resources[0].lease_deadline_ms != fake_now_ms + g_state.cfg.lease_ms);
    assert(commit_count == 1);
}

static void test_failed_acquire_preserves_committed_epoch(void)
{
    initialize_state();
    g_state.cfg.nodes[2].role = LCS_NODE_QUORUM_ONLY;
    g_state.peers[1].instance_id = 101;
    resource_runtime_t *res = &g_state.resources[0];
    res->epoch = 7;

    /* Node1 still owns epoch 7 with the witness. Our observation expired. */
    for (uint64_t epoch = 8; epoch < 12; epoch += 2)
    {
        assert(lease_next_epoch(0) == epoch);
        assert(lease_start_acquire(0, 0, epoch, epoch * 10, -1) == 0);
        finish_rpc(1, -1);
        finish_rpc(2, -1);
        lease_process_operations(-1);
        assert(!lease_operation_active(0));
        assert(res->epoch == 7);
        assert(res->owner_node == -1);
        assert(g_state.lease_grants[0].promised_epoch == epoch + 1);
    }

    unsigned char payload[LCS_MAX_FRAME];
    size_t len = 0;
    assert(lease_encode_msg(payload, sizeof(payload), &len,
                            0, 1, 7, 77, 4000, 101) == 0);
    lease_grant_t promise = g_state.lease_grants[0];
    assert(lease_apply_commit(payload, len, 1, -1) == 0);
    assert(res->owner_node == 1);
    assert(res->epoch == 7);
    assert(res->lease_id == 77);
    assert(res->lease_deadline_ms == fake_now_ms + 4000);
    assert(memcmp(&promise, &g_state.lease_grants[0], sizeof(promise)) == 0);
    assert(activation_count == 0);
    assert(commit_count == 0);
}

static void test_commit_during_unsuccessful_acquire_preserves_promise(void)
{
    initialize_state();
    g_state.peers[1].instance_id = 101;
    g_state.resources[0].epoch = 7;
    assert(lease_start_acquire(0, 0, 8, 88, -1) == 0);
    lease_grant_t promise = g_state.lease_grants[0];

    unsigned char payload[LCS_MAX_FRAME];
    size_t len = 0;
    assert(lease_encode_msg(payload, sizeof(payload), &len,
                            0, 1, 7, 77, 4000, 101) == 0);
    assert(lease_apply_commit(payload, len, 1, -1) == 0);
    assert(g_state.resources[0].owner_node == 1);
    assert(g_state.resources[0].epoch == 7);
    assert(memcmp(&promise, &g_state.lease_grants[0], sizeof(promise)) == 0);

    finish_rpc(1, -1);
    finish_rpc(2, -1);
    lease_process_operations(-1);
    assert(!lease_operation_active(0));
    assert(g_state.resources[0].owner_node == 1);
    assert(g_state.resources[0].epoch == 7);
    assert(g_state.lease_grants[0].promised_epoch == 9);
    assert(activation_count == 0);
}

static void test_no_quorum_cannot_propose_or_commit(void)
{
    initialize_state();
    quorum_available = false;
    g_state.resources[0].epoch = 7;
    assert(lease_start_acquire(0, 0, 8, 88, -1) != 0);
    assert(g_state.resources[0].epoch == 7);
    assert(g_state.lease_grants[0].promised_epoch == 0);
    assert(!pending[1].active && !pending[2].active);
}

static void test_lost_quorum_and_expired_acquires_preserve_observation(void)
{
    for (int expired = 0; expired <= 1; expired++)
    {
        initialize_state();
        g_state.resources[0].epoch = 7;
        assert(lease_start_acquire(0, 0, 8, 88, -1) == 0);
        finish_rpc(1, 0);
        finish_rpc(2, -1);
        if (expired)
            fake_now_ms += g_state.cfg.lease_ms;
        else
            quorum_available = false;
        lease_process_operations(-1);
        assert(g_state.resources[0].epoch == 7);
        assert(g_state.resources[0].owner_node == -1);
        assert(g_state.lease_grants[0].promised_epoch == 9);
        assert(activation_count == 0);
        assert(commit_count == 0);
        assert(pending[1].type == LCS_MSG_LEASE_RELEASE);
        finish_rpc(1, 0);
        lease_process_operations(-1);
        assert(!lease_operation_active(0));
    }
}

static void test_frozen_lock_blocks_acquire_but_preserves_renewal(void)
{
    initialize_state();
    lcs_config_store_t store = {0}; g_state.config_runtime.activation.store = &store;
    assert(lease_start_acquire(0, 0, 1, 11, -1) < 0);
    assert(lease_grant_local_acquire(0, 0, 1, 11, fake_now_ms + 5000) < 0);
    assert(!active_operation() && !pending[1].active && !pending[2].active);
    establish_local_ownership(fake_now_ms + 5000);
    assert(!lease_start_renew(0, -1));
    assert(active_operation() && pending[1].active && pending[2].active);
    finish_rpc(1, 0); finish_rpc(2, 0); lease_process_operations(-1);
    assert(!active_operation() && g_state.resources[0].state == LCS_RES_ACTIVE);
    g_state.resources[0].lease_id = 78;
    assert(lease_start_renew(0, -1) < 0);
    g_state.resources[0].lease_id = 77;
    fake_now_ms = g_state.lease_grants[0].deadline_ms;
    assert(lease_start_renew(0, -1) < 0);
    assert(!active_operation() && g_state.lease_grants[0].promised_epoch == 7);
}

/* The request shortens the grants of the others, whether or not they answer. */
static void test_reduced_lease_binds_owner_before_others(void)
{
    initialize_state();
    establish_local_ownership(fake_now_ms + 5000);
    g_state.cfg.lease_ms = 1000; g_state.cfg.renew_ms = 200;
    assert(lease_start_renew(0, -1) == 0);
    assert(g_state.resources[0].lease_deadline_ms == fake_now_ms + 1000);
    assert(g_state.lease_grants[0].deadline_ms == fake_now_ms + 1000);
}

/* A longer renew_ms does not apply to a lease which still has the old length. */
static void test_longer_timing_keeps_short_lease(void)
{
    initialize_state();
    establish_local_ownership(fake_now_ms + 1200);
    g_state.cfg.lease_ms = 9000; g_state.cfg.renew_ms = 1000; g_state.cfg.peer_timeout_ms = 5000;
    lease_timing_changed(1200, 250);
    /* The others refuse while they still switch. */
    fake_now_ms += 300;
    assert(lease_start_renew(0, -1) == 0);
    finish_rpc(1, -1); finish_rpc(2, -1); lease_process_operations(-1);
    assert(!lease_operation_active(0) && drop_count == 0);
    assert(g_state.resources[0].renew_after_ms == fake_now_ms + 250);
    /* One does not answer. */
    fake_now_ms += 250;
    assert(lease_start_renew(0, -1) == 0);
    finish_rpc(1, -1);
    fake_now_ms += 390;
    lease_process_operations(-1);
    assert(lease_operation_active(0));
    fake_now_ms += 10;
    lease_process_operations(-1);
    /* 250 ms before its end the lease is given up, as with the old timing. */
    assert(!lease_operation_active(0) && drop_count == 1);
}

static void test_repeated_timing_changes(void)
{
    initialize_state();
    lease_timing_changed(1200, 250);
    assert(lease_renew_ms() == 250);
    /* A second change meanwhile does not forget the shorter values. */
    g_state.cfg.renew_ms = 2000;
    lease_timing_changed(9000, 1000);
    assert(lease_renew_ms() == 250);
    fake_now_ms += 9000;
    assert(lease_renew_ms() == 2000);
    /* A shorter interval applies at once. */
    g_state.cfg.renew_ms = 300;
    lease_timing_changed(9000, 2000);
    assert(lease_renew_ms() == 300);
}

static void test_dynamic_recovery_does_not_delay_renewal(void)
{
    initialize_state();
    g_state.resource_generation_enabled = true;
    g_state.peers[1].voting_ready = true;
    g_state.peers[2].voting_ready = false;
    establish_local_ownership(fake_now_ms + 5000);
    assert(!lease_start_renew(0, -1));
    assert(pending[1].active && !pending[2].active);
    finish_rpc(1, 0); lease_process_operations(-1);
    assert(!active_operation() && g_state.resources[0].state == LCS_RES_ACTIVE);
    assert(commit_count == 1 && drop_count == 0);
    lease_release_majority(0, 0, g_state.resources[0].epoch, g_state.resources[0].lease_id, -1);
    assert(pending[1].active && pending[2].active);
    assert(pending[2].type == LCS_MSG_LEASE_RELEASE);
    finish_rpc(1, 0); finish_rpc(2, 0); lease_process_operations(-1);
    assert(!active_operation());
}

int main(void)
{
    test_dynamic_recovery_does_not_delay_renewal();
    test_reduced_lease_binds_owner_before_others();
    test_longer_timing_keeps_short_lease();
    test_repeated_timing_changes();
    test_frozen_lock_blocks_acquire_but_preserves_renewal();
    test_acquire_requires_processed_majority();
    test_acquire_commits_after_majority();
    test_majority_does_not_wait_for_silent_host();
    test_unanswered_renewal_is_repeated_in_time();
    test_discarded_acquire_is_released_on_silent_host();
    test_failed_renew_does_not_extend_owner_deadline();
    test_renewal_without_quorum();
    test_slow_majority_uses_operation_deadline();
    test_failed_acquire_preserves_committed_epoch();
    test_commit_during_unsuccessful_acquire_preserves_promise();
    test_no_quorum_cannot_propose_or_commit();
    test_lost_quorum_and_expired_acquires_preserve_observation();
    return 0;
}
