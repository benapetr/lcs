// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "move.h"

#include "cluster.h"
#include "config_reload.h"
#include "diagnostic.h"
#include "group.h"
#include "lease.h"
#include "cli_server.h"
#include "log.h"
#include "peer.h"
#include "protocol.h"
#include "resources.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

static uint32_t move_backend_allowance_ms(int resource_idx)
{
    return resources_handoff_operation_timeout_ms(resource_idx);
}

static uint64_t move_deadline_after_ms(int resource_idx)
{
    return (uint64_t)g_state.cfg.peer_timeout_ms * 3u +
           g_state.cfg.lease_ms + 1000u +
           move_backend_allowance_ms(resource_idx);
}

/* The target answers when the resource runs. */
static uint32_t move_forward_timeout_ms(int resource_idx)
{
    uint64_t timeout = move_deadline_after_ms(resource_idx) + resources_start_timeout_ms(resource_idx) + 1000u;
    return timeout > UINT32_MAX ? UINT32_MAX : (uint32_t)timeout;
}

static void move_clear(move_runtime_t *move)
{
    for (size_t i = 0; i < LCS_MAX_NODES; i++)
        peer_detach_rpcs_by_context(&move->rpc_ctx[i]);
    memset(move, 0, sizeof(*move));
    move->cli_server_slot = -1;
    move->source_node_idx = -1;
    move->resource_idx = -1;
    move->target_idx = -1;
    move->old_owner_idx = -1;
}

static move_runtime_t *move_alloc(void)
{
    for (size_t i = 0; i < LCS_MOVE_OP_MAX; i++)
    {
        if (!g_state.moves[i].active)
        {
            move_clear(&g_state.moves[i]);
            g_state.moves[i].active = true;
            g_state.moves[i].id = ++g_state.next_move_id;
            if (!g_state.moves[i].id)
                g_state.moves[i].id = ++g_state.next_move_id;
            return &g_state.moves[i];
        }
    }
    return NULL;
}

static bool move_succeeded(const move_runtime_t *move)
{
    return move->final_code == LCS_DIAG_MOVE_COMPLETED || move->final_code == LCS_DIAG_MOVE_STARTED;
}

static void move_set_result(move_runtime_t *move, uint16_t code, const char *message)
{
    move->final_code = code;
    snprintf(move->final_message, sizeof(move->final_message), "%s", message);
}

static void move_set_failed(move_runtime_t *move, const char *message)
{
    move_set_result(move, LCS_DIAG_MOVE_FAILED, message);
}

/* The answer which other hosts get: 0, or a code which is negative for failures.
 * Hosts before wire 6 know only zero and nonzero. */
static int32_t move_peer_status(uint16_t code, int peer_idx)
{
    if (code == LCS_DIAG_MOVE_COMPLETED) return 0;
    if (code != LCS_DIAG_MOVE_STARTED) return -(int32_t)code;
    return g_state.peers[peer_idx].protocol_version < LCS_PROTO_FEATURE_MOVE_RESULT ? 0 : code;
}

static void move_set_home_blocked(int epoll_fd, const move_runtime_t *move, bool blocked)
{
    resource_runtime_t *res = &g_state.resources[move->resource_idx];
    if (res->home_blocked == blocked)
        return;
    uint64_t now = lcs_now_ms();
    res->home_blocked = blocked;
    res->home_generation = now > res->home_generation ? now : res->home_generation + 1;
    lcs_log_info("resource %s %s to its home node automatically",
                 g_state.cfg.resources[move->resource_idx].name, blocked ? "no longer returns" : "returns");
    peer_broadcast_state_sync(epoll_fd);
}

/* A manual move decides whether the resource returns to its home node. This is
 * set as soon as the target has it, before another host could move it back. */
static void move_note_home(int epoll_fd, move_runtime_t *move)
{
    int home = g_state.cfg.resources[move->resource_idx].home_node_idx;
    if (!move->manual || move->home_noted || home < 0)
        return;
    move->home_noted = true;
    move->home_before = g_state.resources[move->resource_idx].home_blocked;
    move_set_home_blocked(epoll_fd, move, move->target_idx != home);
}

static void move_complete(int epoll_fd, move_runtime_t *move)
{
    bool ok = move_succeeded(move);
    if (move->resource_idx >= 0 && move->target_idx >= 0)
    {
        const char *origin = "internal move";
        if (move->manual)
            origin = "CLI move";
        else if (move->origin == LCS_MOVE_ORIGIN_PEER)
            origin = "peer move";

        if (ok)
        {
            move_note_home(epoll_fd, move);
            lcs_log_info("%s of resource %s to %s completed: %s",
                         origin, g_state.cfg.resources[move->resource_idx].name,
                         cluster_node_name_or_none(move->target_idx),
                         move->final_message);
        } else
        {
            if (move->home_noted)
                move_set_home_blocked(epoll_fd, move, move->home_before);
            lcs_log_warn("%s of resource %s to %s failed: %s",
                         origin, g_state.cfg.resources[move->resource_idx].name,
                         cluster_node_name_or_none(move->target_idx),
                         move->final_message);
        }
    }

    if (move->origin == LCS_MOVE_ORIGIN_CLI_SERVER)
        cli_server_complete_move(epoll_fd, move->cli_server_slot, move->cli_server_id, move->cli_server_seq, ok ? 0 : -1, move->final_code, move->final_message);
    else if (move->origin == LCS_MOVE_ORIGIN_PEER)
        peer_queue_simple_resp(epoll_fd, move->source_node_idx, move->peer_seq, LCS_MSG_MOVE_RESP, move_peer_status(move->final_code, move->source_node_idx), move->final_message);
    move_clear(move);
}

/* The move is not followed any longer: report what is known about it. */
static void move_settle(move_runtime_t *move, const char *reason)
{
    const resource_runtime_t *res = &g_state.resources[move->resource_idx];
    bool there = cluster_has_quorum() && res->owner_node == move->target_idx && !res->shutdown_release_required &&
        (move->target_idx == g_state.self_index || cluster_node_is_online((size_t)move->target_idx));
    if (there && res->state == LCS_RES_ACTIVE)
        move_set_result(move, LCS_DIAG_MOVE_COMPLETED, "move completed");
    else if (there && res->state == LCS_RES_STARTING)
        move_set_result(move, LCS_DIAG_MOVE_STARTED, "move accepted, activation in progress");
    else
        move_set_result(move, cluster_has_quorum() ? LCS_DIAG_MOVE_FAILED : LCS_DIAG_NO_QUORUM, reason);
}

static void move_peer_callback(void *ctx, int status, const unsigned char *payload, uint32_t len)
{
    move_rpc_context_t *rpc_ctx = ctx;
    move_runtime_t *move = rpc_ctx->move;
    if (!move || !move->active || move->id != rpc_ctx->move_id)
        return;

    move->peer_done = true;
    move->peer_status = status;
    move->peer_resp_len = 0;
    if (status == 0 && payload && len <= sizeof(move->peer_resp))
    {
        memcpy(move->peer_resp, payload, len);
        move->peer_resp_len = len;
    }
}

static void move_rpc_callback(void *ctx, int status, const unsigned char *payload, uint32_t len)
{
    move_rpc_context_t *rpc_ctx = ctx;
    move_runtime_t *move = rpc_ctx->move;
    int node_idx = rpc_ctx->node_idx;
    if (!move || !move->active || move->id != rpc_ctx->move_id || node_idx < 0 || node_idx >= LCS_MAX_NODES)
        return;

    move->rpc_done[node_idx] = true;
    move->rpc_status[node_idx] = status;
    move->rpc_resp_len[node_idx] = 0;

    if (status == 0 && payload && len <= sizeof(move->rpc_resp[node_idx]))
    {
        memcpy(move->rpc_resp[node_idx], payload, len);
        move->rpc_resp_len[node_idx] = len;
    }

    if (move->pending_rpcs > 0)
        move->pending_rpcs--;
}

static void move_fail_immediate_cli_server(int epoll_fd, int cli_server_slot, uint64_t cli_server_id, uint32_t cli_server_seq, uint16_t code, const char *message)
{
    cli_server_complete_move(epoll_fd, cli_server_slot, cli_server_id, cli_server_seq, -1, code, message);
}

static int move_validate_request(const void *payload, uint32_t len, int *resource_idx, int *target_idx, char *message, size_t message_len)
{
    if (g_state.config_application_remapping)
    {
        snprintf(message, message_len, "cluster resource definitions are being reconciled; moves are temporarily fenced");
        return -LCS_DIAG_DEFINITIONS_FENCED;
    }
    char vip_name[LCS_NAME_MAX + 1];
    char target_name[LCS_NAME_MAX + 1];
    if (lcs_decode_move_req(payload, len, vip_name, sizeof(vip_name), target_name, sizeof(target_name)) != 0)
    {
        snprintf(message, message_len, "invalid move request length");
        return -LCS_DIAG_INVALID_REQUEST;
    }
    *resource_idx = lcs_config_resource_index(&g_state.cfg, vip_name);
    *target_idx = lcs_config_node_index(&g_state.cfg, target_name);
    if (*resource_idx < 0 || *target_idx < 0)
    {
        snprintf(message, message_len, "unknown VIP or target node");
        return *resource_idx < 0 ? -LCS_DIAG_UNKNOWN_RESOURCE : -LCS_DIAG_UNKNOWN_NODE;
    }
    if (resource_config_is_fenced(*resource_idx))
    {
        snprintf(message, message_len, "this resource is being changed");
        return -LCS_DIAG_DEFINITIONS_FENCED;
    }
    if (!cluster_has_quorum())
    {
        snprintf(message, message_len, "majority quorum is not available");
        return -LCS_DIAG_NO_QUORUM;
    }
    if (g_state.cfg.nodes[*target_idx].role != LCS_NODE_FULL)
    {
        snprintf(message, message_len, "target node is not a full-member");
        return -LCS_DIAG_FULL_MEMBER_REQUIRED;
    }
    if (g_state.resources[*resource_idx].disabled || g_state.cfg.resources[*resource_idx].configured_disabled)
    {
        snprintf(message, message_len, "resource is administratively stopped");
        return -LCS_DIAG_RESOURCE_STOPPED;
    }
    return 0;
}

static void move_start_owner_release(int epoll_fd, move_runtime_t *move)
{
    unsigned char req[LCS_MAX_FRAME];
    size_t req_len = 0;
    move->rpc_ctx[move->old_owner_idx].move = move;
    move->rpc_ctx[move->old_owner_idx].move_id = move->id;
    move->rpc_ctx[move->old_owner_idx].node_idx = move->old_owner_idx;
    move->wait_until_ms = g_state.resources[move->resource_idx].lease_deadline_ms;
    if (lease_encode_msg(req, sizeof(req), &req_len, (uint16_t)move->resource_idx,
                         (uint16_t)move->old_owner_idx, move->old_epoch,
                         move->old_lease_id, 0, g_state.instance_id) != 0 ||
        peer_rpc_async(epoll_fd, move->old_owner_idx,
                       LCS_MSG_OWNER_RELEASE_REQ, req, (uint32_t)req_len,
                       LCS_MSG_OWNER_RELEASE_RESP,
                       move->rpc_resp[move->old_owner_idx],
                       sizeof(move->rpc_resp[move->old_owner_idx]),
                       &move->rpc_resp_len[move->old_owner_idx],
                       g_state.cfg.peer_timeout_ms +
                       move_backend_allowance_ms(move->resource_idx),
                       move_rpc_callback,
                       &move->rpc_ctx[move->old_owner_idx]) != 0)
    {
        move->phase = LCS_MOVE_PHASE_WAIT_OLD_LEASE_EXPIRY;
        if (!move->wait_until_ms)
            move->wait_until_ms = g_state.resources[move->resource_idx].lease_deadline_ms;
        lcs_log_info("old owner %s did not accept release request for resource %s; waiting for lease expiry",
                     cluster_node_name_or_none(move->old_owner_idx),
                     g_state.cfg.resources[move->resource_idx].name);
        return;
    }
    move->pending_rpcs = 1;
    move->phase = LCS_MOVE_PHASE_WAIT_OWNER_RELEASE;
}

static void move_apply_local_lease(move_runtime_t *move)
{
    resource_runtime_t *res = &g_state.resources[move->resource_idx];
    uint64_t now = lcs_now_ms();
    res->epoch = move->epoch;
    res->lease_id = move->lease_id;
    res->owner_node = g_state.self_index;
    res->owner_instance_id = g_state.instance_id;
    res->state = LCS_RES_ACTIVE;
    res->lease_deadline_ms = move->grant_deadline_ms;
    res->renew_after_ms = now + g_state.cfg.renew_ms;
    res->conflict_reason[0] = '\0';
}

static void move_start_failed_release(int epoll_fd, move_runtime_t *move)
{
    unsigned char req[LCS_MAX_FRAME];
    size_t req_len = 0;
    move->pending_rpcs = 0;
    lease_grant_local_release(move->resource_idx, g_state.self_index,
                              move->epoch, move->lease_id);
    if (lease_encode_msg(req, sizeof(req), &req_len, (uint16_t)move->resource_idx,
                         (uint16_t)g_state.self_index, move->epoch, move->lease_id,
                         g_state.cfg.lease_ms, g_state.instance_id) != 0)
    {
        move_complete(epoll_fd, move);
        return;
    }
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i == g_state.self_index || !move->lease_acked[i])
            continue;
        move->rpc_done[i] = false;
        move->rpc_status[i] = -1;
        move->rpc_resp_len[i] = 0;
        move->rpc_ctx[i].move = move;
        move->rpc_ctx[i].move_id = move->id;
        move->rpc_ctx[i].node_idx = (int)i;
        if (peer_rpc_async(epoll_fd, (int)i, LCS_MSG_LEASE_RELEASE,
                           req, (uint32_t)req_len, LCS_MSG_LEASE_ACK,
                           move->rpc_resp[i], sizeof(move->rpc_resp[i]),
                           &move->rpc_resp_len[i], g_state.cfg.peer_timeout_ms,
                           move_rpc_callback, &move->rpc_ctx[i]) == 0)
            move->pending_rpcs++;
    }
    if (move->pending_rpcs == 0)
        move_complete(epoll_fd, move);
    else
        move->phase = LCS_MOVE_PHASE_RELEASE_FAILED_LEASE;
}

/* Wait for the activation which holds the resource's current lease. */
static void move_wait_active(int epoll_fd, move_runtime_t *move)
{
    if (move->origin == LCS_MOVE_ORIGIN_PEER &&
        g_state.peers[move->source_node_idx].protocol_version < LCS_PROTO_FEATURE_MOVE_RESULT)
    {
        move_settle(move, "target node move request failed"); /* It does not wait long enough. */
        move_complete(epoll_fd, move);
        return;
    }
    move->phase = LCS_MOVE_PHASE_WAIT_ACTIVE;
    move->deadline_ms = lcs_now_ms() + resources_start_timeout_ms(move->resource_idx);
    if (move->origin == LCS_MOVE_ORIGIN_CLI_SERVER)
        g_state.cli_servers[move->cli_server_slot].deadline_ms = move->deadline_ms + 1000u;
}

/* Automatic placement may have started it here already. */
static bool move_join_activation(int epoll_fd, move_runtime_t *move)
{
    const resource_runtime_t *res = &g_state.resources[move->resource_idx];
    if (res->owner_node != g_state.self_index || res->owner_instance_id != g_state.instance_id ||
        (res->state != LCS_RES_STARTING && res->state != LCS_RES_ACTIVE))
        return false;
    move->epoch = res->epoch;
    move->lease_id = res->lease_id;
    move_wait_active(epoll_fd, move);
    return true;
}

static void move_start_lease_acquire(int epoll_fd, move_runtime_t *move)
{
    unsigned char req[LCS_MAX_FRAME];
    size_t req_len = 0;
    resource_runtime_t *res = &g_state.resources[move->resource_idx];
    if (lease_operation_active(move->resource_idx))
    {
        move->phase = LCS_MOVE_PHASE_WAIT_OLD_LEASE_EXPIRY;
        move->wait_until_ms = lcs_now_ms(); /* Again as soon as it ended. */
        return;
    }
    if (move_join_activation(epoll_fd, move))
        return;
    if (!cluster_local_voting_ready())
    {
        move_set_result(move, LCS_DIAG_HOST_NOT_READY, "target node is still recovering and cannot vote");
        move_complete(epoll_fd, move);
        return;
    }
    if (res->state == LCS_RES_CONFLICT || res->state == LCS_RES_STOP_FAILED)
    {
        move_set_result(move, res->state == LCS_RES_CONFLICT ? LCS_DIAG_RESOURCE_CONFLICT : LCS_DIAG_STOP_FAILED, "resource is in unsafe state");
        move_complete(epoll_fd, move);
        return;
    }
    move->epoch = lease_next_epoch(move->resource_idx);
    if (!move->epoch)
    {
        move_set_failed(move, "resource lease epoch space is exhausted");
        move_complete(epoll_fd, move);
        return;
    }
    move->lease_id = lcs_random_u64();
    move->grant_deadline_ms = lcs_now_ms() + g_state.cfg.lease_ms;
    move->votes = 1;
    move->pending_rpcs = 0;
    memset(move->lease_acked, 0, sizeof(move->lease_acked));
    if (lease_grant_local_acquire(move->resource_idx, g_state.self_index,
                                  move->epoch, move->lease_id,
                                  move->grant_deadline_ms) != 0)
    {
        move_set_failed(move, "local voter rejected lease request");
        move_complete(epoll_fd, move);
        return;
    }
    if (lease_encode_msg(req, sizeof(req), &req_len, (uint16_t)move->resource_idx,
                         (uint16_t)g_state.self_index, move->epoch, move->lease_id,
                         g_state.cfg.lease_ms, g_state.instance_id) != 0)
    {
        lease_grant_local_release(move->resource_idx, g_state.self_index,
                                  move->epoch, move->lease_id);
        move_set_failed(move, "failed to encode lease request");
        move_complete(epoll_fd, move);
        return;
    }
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i == g_state.self_index || !lcs_config_host_votes(&g_state.cfg, i))
            continue;
        move->rpc_done[i] = false;
        move->rpc_status[i] = -1;
        move->rpc_resp_len[i] = 0;
        move->rpc_ctx[i].move = move;
        move->rpc_ctx[i].move_id = move->id;
        move->rpc_ctx[i].node_idx = (int)i;
        if (peer_rpc_async(epoll_fd, (int)i, LCS_MSG_LEASE_REQ,
                           req, (uint32_t)req_len, LCS_MSG_LEASE_ACK,
                           move->rpc_resp[i], sizeof(move->rpc_resp[i]),
                           &move->rpc_resp_len[i], g_state.cfg.peer_timeout_ms,
                           move_rpc_callback, &move->rpc_ctx[i]) == 0)
            move->pending_rpcs++;
    }
    move->phase = LCS_MOVE_PHASE_WAIT_LEASE;
}

static void move_set_start_failed(move_runtime_t *move)
{
    const resource_runtime_t *res = &g_state.resources[move->resource_idx];
    if (res->disabled || g_state.cfg.resources[move->resource_idx].configured_disabled)
        move_set_result(move, LCS_DIAG_RESOURCE_STOPPED, "resource is administratively stopped");
    else if (res->state == LCS_RES_CONFLICT || res->state == LCS_RES_STOP_FAILED)
        move_set_result(move, res->state == LCS_RES_CONFLICT ? LCS_DIAG_RESOURCE_CONFLICT : LCS_DIAG_STOP_FAILED, res->conflict_reason);
    else
        move_set_failed(move, res->start_error ? res->start_error : "the resource did not stay on the target node");
}

static void move_process_active(int epoll_fd, move_runtime_t *move)
{
    const resource_runtime_t *res = &g_state.resources[move->resource_idx];
    bool mine = res->owner_node == g_state.self_index && res->owner_instance_id == g_state.instance_id &&
        res->epoch == move->epoch && res->lease_id == move->lease_id;
    if (mine && res->state == LCS_RES_STARTING)
        return;
    if (mine && res->state == LCS_RES_ACTIVE)
        move_settle(move, "");
    else
        move_set_start_failed(move);
    move_complete(epoll_fd, move);
}

static void move_finish_activation(int epoll_fd, move_runtime_t *move)
{
    move_apply_local_lease(move);
    lease_broadcast_commit(epoll_fd, move->resource_idx, g_state.self_index,
                           move->epoch, move->lease_id,
                           move->grant_deadline_ms);
    if (resources_activate_acquired_local(move->resource_idx, move->epoch, move->lease_id, epoll_fd) == 0)
    {
        move_note_home(epoll_fd, move);
        move_wait_active(epoll_fd, move);
        return;
    }
    move_set_start_failed(move);
    move_complete(epoll_fd, move);
}

static void move_start_target(int epoll_fd, move_runtime_t *move)
{
    resource_runtime_t *res = &g_state.resources[move->resource_idx];
    if (move_join_activation(epoll_fd, move))
        return;
    if (res->owner_node == g_state.self_index && res->owner_instance_id == g_state.instance_id && res->state == LCS_RES_STOPPING)
    {
        move_set_failed(move, "the resource is still stopping on the target node");
        move_complete(epoll_fd, move);
        return;
    }
    /* Check before the owner stops it. */
    if (!cluster_local_voting_ready() || !resource_dependencies_active_locally(move->resource_idx))
    {
        if (cluster_local_voting_ready())
            move_set_result(move, LCS_DIAG_DEPENDENCY_ELSEWHERE, "a resource it depends on does not run on the target node");
        else
            move_set_result(move, LCS_DIAG_HOST_NOT_READY, "target node is still recovering and cannot vote");
        move_complete(epoll_fd, move);
        return;
    }
    if (group_keeps_away(move->resource_idx, g_state.self_index))
    {
        move_set_result(move, LCS_DIAG_GROUP_CONFLICT, "another member of its strict anti-affinity group runs on the target node");
        move_complete(epoll_fd, move);
        return;
    }
    move->old_owner_idx = res->owner_node;
    move->old_epoch = res->epoch;
    move->old_lease_id = res->lease_id;
    if (move->old_owner_idx >= 0 && move->old_owner_idx != g_state.self_index)
    {
        if (cluster_node_is_online((size_t)move->old_owner_idx))
        {
            move_start_owner_release(epoll_fd, move);
            return;
        }
        move->wait_until_ms = res->lease_deadline_ms;
        if (!move->wait_until_ms)
        {
            move_set_failed(move, "old owner did not release and lease expiry is unknown");
            move_complete(epoll_fd, move);
            return;
        }
        lcs_log_info("old owner %s is offline for resource %s; waiting for lease expiry",
                     cluster_node_name_or_none(move->old_owner_idx),
                     g_state.cfg.resources[move->resource_idx].name);
        move->phase = LCS_MOVE_PHASE_WAIT_OLD_LEASE_EXPIRY;
        return;
    }
    move_start_lease_acquire(epoll_fd, move);
}

static int move_start_remote_target(int epoll_fd, int cli_server_slot, uint32_t cli_server_seq, const void *payload, uint32_t len, int resource_idx, int target_idx)
{
    uint64_t cli_server_id = g_state.cli_servers[cli_server_slot].id;
    move_runtime_t *move = move_alloc();
    if (!move)
    {
        move_fail_immediate_cli_server(epoll_fd, cli_server_slot, cli_server_id, cli_server_seq, LCS_DIAG_MOVE_FAILED, "move table is full");
        return -1;
    }
    move->origin = LCS_MOVE_ORIGIN_CLI_SERVER;
    move->manual = true;
    move->phase = LCS_MOVE_PHASE_WAIT_TARGET;
    move->cli_server_slot = cli_server_slot;
    move->cli_server_id = cli_server_id;
    move->cli_server_seq = cli_server_seq;
    move->resource_idx = resource_idx;
    move->target_idx = target_idx;
    uint32_t timeout_ms = move_forward_timeout_ms(resource_idx);
    move->deadline_ms = lcs_now_ms() + timeout_ms;
    g_state.cli_servers[cli_server_slot].deadline_ms = move->deadline_ms + 1000u;
    move_set_failed(move, "target node move request failed");
    move->rpc_ctx[0].move = move;
    move->rpc_ctx[0].move_id = move->id;
    move->rpc_ctx[0].node_idx = target_idx;

    if (peer_rpc_async(epoll_fd, target_idx, LCS_MSG_MOVE_REQ, payload, len,
                       LCS_MSG_MOVE_RESP, move->peer_resp,
                       sizeof(move->peer_resp), &move->peer_resp_len,
                       timeout_ms, move_peer_callback, &move->rpc_ctx[0]) != 0)
    {
        if (!move->active)
            return -1;
        move_settle(move, "the target node did not answer");
        move_complete(epoll_fd, move);
        return -1;
    }
    lcs_log_debug3("move operation forwarded resource=%s target=%s cli_server_slot=%d",
                   g_state.cfg.resources[resource_idx].name, g_state.cfg.nodes[target_idx].name,
                   cli_server_slot);
    return 0;
}

bool move_any_active(void)
{
    for (size_t i = 0; i < LCS_MOVE_OP_MAX; i++)
    {
        if (g_state.moves[i].active)
            return true;
    }
    return false;
}

bool move_brings_here(int resource_idx)
{
    for (size_t i = 0; i < LCS_MOVE_OP_MAX; i++)
        if (g_state.moves[i].active && g_state.moves[i].resource_idx == resource_idx && g_state.moves[i].target_idx == g_state.self_index)
            return true;
    return false;
}

bool move_active_for_resource(int resource_idx)
{
    for (size_t i = 0; i < LCS_MOVE_OP_MAX; i++)
    {
        if (g_state.moves[i].active && g_state.moves[i].resource_idx == resource_idx)
            return true;
    }
    return false;
}

int move_start_internal(int epoll_fd, int resource_idx, int target_idx, const char *reason)
{
    if (config_reload_in_progress() || g_state.config_application_fenced)
        return -1;
    if (resource_idx < 0 || (size_t)resource_idx >= g_state.cfg.resource_count ||
        target_idx < 0 || (size_t)target_idx >= g_state.cfg.node_count)
        return -1;
    if (!cluster_has_quorum() ||
        g_state.cfg.nodes[target_idx].role != LCS_NODE_FULL ||
        !group_node_can_start(resource_idx, target_idx) ||
        move_active_for_resource(resource_idx) ||
        lease_operation_active(resource_idx))
        return -1;

    resource_runtime_t *res = &g_state.resources[resource_idx];
    if (res->owner_node == target_idx && res->state == LCS_RES_ACTIVE)
        return 0;

    move_runtime_t *move = move_alloc();
    if (!move)
        return -1;

    move->origin = LCS_MOVE_ORIGIN_NONE;
    move->resource_idx = resource_idx;
    move->target_idx = target_idx;
    move->deadline_ms = lcs_now_ms() + move_deadline_after_ms(resource_idx);
    move_set_failed(move, "internal move failed");
    lcs_log_info("starting internal move of resource %s to %s%s%s",
                 g_state.cfg.resources[resource_idx].name,
                 g_state.cfg.nodes[target_idx].name,
                 reason && *reason ? ": " : "",
                 reason && *reason ? reason : "");

    if (target_idx == g_state.self_index)
    {
        move->phase = LCS_MOVE_PHASE_PREPARE_TARGET;
        move_start_target(epoll_fd, move);
        return 0;
    }

    unsigned char req[LCS_MOVE_REQ_PAYLOAD_SIZE];
    size_t req_len = 0;
    if (lcs_encode_move_req(req, sizeof(req), &req_len,
                            g_state.cfg.resources[resource_idx].name,
                            g_state.cfg.nodes[target_idx].name) != 0)
    {
        move_clear(move);
        return -1;
    }

    move->phase = LCS_MOVE_PHASE_WAIT_TARGET;
    move->rpc_ctx[0].move = move;
    move->rpc_ctx[0].move_id = move->id;
    move->rpc_ctx[0].node_idx = target_idx;
    uint32_t timeout_ms = move_forward_timeout_ms(resource_idx);
    if (peer_rpc_async(epoll_fd, target_idx, LCS_MSG_MOVE_REQ, req,
                       (uint32_t)req_len, LCS_MSG_MOVE_RESP, move->peer_resp,
                       sizeof(move->peer_resp), &move->peer_resp_len,
                       timeout_ms, move_peer_callback, &move->rpc_ctx[0]) != 0)
    {
        move_complete(epoll_fd, move);
        return -1;
    }
    return 0;
}

int move_start_cli_server(int epoll_fd, int cli_server_slot, uint32_t cli_server_seq, const void *payload, uint32_t len)
{
    if (config_reload_in_progress())
    {
        cli_server_complete_move(epoll_fd, cli_server_slot,
                                 g_state.cli_servers[cli_server_slot].id,
                                 cli_server_seq, -1, LCS_DIAG_DEFINITIONS_FENCED,
                                 "cluster configuration reload is in progress");
        return -1;
    }
    int resource_idx = -1;
    int target_idx = -1;
    char message[128] = "";
    uint64_t cli_server_id = g_state.cli_servers[cli_server_slot].id;
    int validation = move_validate_request(payload, len, &resource_idx, &target_idx, message, sizeof(message));
    if (validation != 0)
    {
        move_fail_immediate_cli_server(epoll_fd, cli_server_slot, cli_server_id, cli_server_seq, (uint16_t)-validation, message);
        return -1;
    }
    int anchor_idx = group_move_anchor_resource(resource_idx);
    if (anchor_idx >= 0 && anchor_idx != resource_idx)
    {
        lcs_log_info("move request for resource %s redirected to keep-together anchor resource %s",
                     g_state.cfg.resources[resource_idx].name,
                     g_state.cfg.resources[anchor_idx].name);
        resource_idx = anchor_idx;
    }
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    for (size_t i = 0; i < resource->depends_on_count; i++)
        if (g_state.resources[resource->depends_on_idx[i]].owner_node != target_idx)
        {
            move_fail_immediate_cli_server(epoll_fd, cli_server_slot, cli_server_id, cli_server_seq, LCS_DIAG_DEPENDENCY_ELSEWHERE,
                                           "a resource it depends on does not run on the target node");
            return -1;
        }
    if (group_keeps_away(resource_idx, target_idx))
    {
        move_fail_immediate_cli_server(epoll_fd, cli_server_slot, cli_server_id, cli_server_seq, LCS_DIAG_GROUP_CONFLICT,
                                       "another member of its strict anti-affinity group runs on the target node");
        return -1;
    }
    unsigned char planned_req[LCS_MOVE_REQ_PAYLOAD_SIZE];
    size_t planned_req_len = 0;
    if (lcs_encode_move_req(planned_req, sizeof(planned_req), &planned_req_len,
                            g_state.cfg.resources[resource_idx].name,
                            g_state.cfg.nodes[target_idx].name) != 0)
    {
        move_fail_immediate_cli_server(epoll_fd, cli_server_slot, cli_server_id, cli_server_seq, LCS_DIAG_MOVE_FAILED, "failed to encode move request");
        return -1;
    }
    if (target_idx != g_state.self_index)
        return move_start_remote_target(epoll_fd, cli_server_slot, cli_server_seq,
                                        planned_req, (uint32_t)planned_req_len,
                                        resource_idx, target_idx);

    move_runtime_t *move = move_alloc();
    if (!move)
    {
        move_fail_immediate_cli_server(epoll_fd, cli_server_slot, cli_server_id, cli_server_seq, LCS_DIAG_MOVE_FAILED, "move table is full");
        return -1;
    }
    move->origin = LCS_MOVE_ORIGIN_CLI_SERVER;
    move->manual = true;
    move->phase = LCS_MOVE_PHASE_PREPARE_TARGET;
    move->cli_server_slot = cli_server_slot;
    move->cli_server_id = cli_server_id;
    move->cli_server_seq = cli_server_seq;
    move->resource_idx = resource_idx;
    move->target_idx = target_idx;
    move->deadline_ms = lcs_now_ms() + move_deadline_after_ms(resource_idx);
    g_state.cli_servers[cli_server_slot].deadline_ms = move->deadline_ms + 1000u;
    move_start_target(epoll_fd, move);
    return 0;
}

int move_start_peer_request(int epoll_fd, int source_node_idx, uint32_t peer_seq, const void *payload, uint32_t len)
{
    if (config_reload_in_progress())
        return peer_queue_simple_resp(epoll_fd, source_node_idx, peer_seq,
                                      LCS_MSG_MOVE_RESP, -1,
                                      "cluster configuration reload is in progress");
    int resource_idx = -1;
    int target_idx = -1;
    char message[128] = "";
    int validation = move_validate_request(payload, len, &resource_idx, &target_idx, message, sizeof(message));
    if (validation != 0)
    {
        peer_queue_simple_resp(epoll_fd, source_node_idx, peer_seq, LCS_MSG_MOVE_RESP, validation, message);
        return -1;
    }
    if (target_idx != g_state.self_index)
    {
        peer_queue_simple_resp(epoll_fd, source_node_idx, peer_seq, LCS_MSG_MOVE_RESP, -1, "move request reached non-target node");
        return -1;
    }
    move_runtime_t *move = move_alloc();
    if (!move)
    {
        peer_queue_simple_resp(epoll_fd, source_node_idx, peer_seq, LCS_MSG_MOVE_RESP, -1, "move table is full");
        return -1;
    }
    move->origin = LCS_MOVE_ORIGIN_PEER;
    move->phase = LCS_MOVE_PHASE_PREPARE_TARGET;
    move->source_node_idx = source_node_idx;
    move->peer_seq = peer_seq;
    move->resource_idx = resource_idx;
    move->target_idx = target_idx;
    move->deadline_ms = lcs_now_ms() + move_deadline_after_ms(resource_idx);
    move_start_target(epoll_fd, move);
    return 0;
}

static void move_process_target(move_runtime_t *move, int epoll_fd, uint64_t now)
{
    if (move->phase == LCS_MOVE_PHASE_WAIT_OWNER_RELEASE)
    {
        if (!move->rpc_done[move->old_owner_idx])
            return;
        int32_t status = -1;
        char msg[128];
        if (move->rpc_status[move->old_owner_idx] == 0 &&
            lcs_decode_simple_resp(move->rpc_resp[move->old_owner_idx],
                                   move->rpc_resp_len[move->old_owner_idx],
                                   &status, msg, sizeof(msg)) == 0 &&
            status == 0)
        {
            lcs_log_info("old owner %s confirmed release of resource %s",
                         g_state.cfg.nodes[move->old_owner_idx].name,
                         g_state.cfg.resources[move->resource_idx].name);
            move_start_lease_acquire(epoll_fd, move);
            return;
        }
        if (!move->wait_until_ms)
            move->wait_until_ms = g_state.resources[move->resource_idx].lease_deadline_ms;
        if (!move->wait_until_ms)
        {
            move_set_failed(move, "old owner did not release and lease expiry is unknown");
            move_complete(epoll_fd, move);
            return;
        }
        lcs_log_info("old owner %s did not confirm release of resource %s; waiting for lease expiry",
                     cluster_node_name_or_none(move->old_owner_idx),
                     g_state.cfg.resources[move->resource_idx].name);
        move->phase = LCS_MOVE_PHASE_WAIT_OLD_LEASE_EXPIRY;
    }
    if (move->phase == LCS_MOVE_PHASE_WAIT_OLD_LEASE_EXPIRY)
    {
        if (move->wait_until_ms && now < move->wait_until_ms)
            return;
        move_start_lease_acquire(epoll_fd, move);
    }
}

static void move_process_lease(move_runtime_t *move, int epoll_fd)
{
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i == g_state.self_index || !move->rpc_done[i] ||
            move->lease_acked[i])
            continue;
        int32_t status = -1;
        char msg[128];
        if (move->rpc_status[i] == 0 &&
            lcs_decode_simple_resp(move->rpc_resp[i], move->rpc_resp_len[i],
                                   &status, msg, sizeof(msg)) == 0 &&
            status == 0)
        {
            move->lease_acked[i] = true;
            move->votes++;
            lcs_log_debug("lease request for resource %s epoch=%llu acked by %s",
                          g_state.cfg.resources[move->resource_idx].name,
                          (unsigned long long)move->epoch,
                          g_state.cfg.nodes[i].name);
        }
    }
    if ((uint32_t)move->votes >= g_state.quorum_needed)
    {
        if (!move->grant_deadline_ms || lcs_now_ms() >= move->grant_deadline_ms)
        {
            move_set_failed(move, "majority lease grants expired before activation");
            move_start_failed_release(epoll_fd, move);
            return;
        }
        lcs_log_debug("lease acquired for resource %s epoch=%llu votes=%d need=%u",
                      g_state.cfg.resources[move->resource_idx].name,
                      (unsigned long long)move->epoch, move->votes,
                      g_state.quorum_needed);
        move_finish_activation(epoll_fd, move);
        return;
    }
    if (move->pending_rpcs == 0)
    {
        lcs_log_debug("lease acquire failed for resource %s epoch=%llu votes=%d need=%u",
                      g_state.cfg.resources[move->resource_idx].name,
                      (unsigned long long)move->epoch, move->votes,
                      g_state.quorum_needed);
        move_set_failed(move, "could not acquire majority lease");
        move_start_failed_release(epoll_fd, move);
    }
}

static void move_read_answer(move_runtime_t *move)
{
    int32_t status;
    char message[sizeof(move->final_message)];
    if (move->peer_status != 0 ||
        lcs_decode_simple_resp(move->peer_resp, move->peer_resp_len, &status, message, sizeof(message)) != 0)
        move_settle(move, "the target node did not answer");
    else if (status == 0 && g_state.peers[move->target_idx].protocol_version < LCS_PROTO_FEATURE_MOVE_RESULT)
        move_set_result(move, g_state.resources[move->resource_idx].owner_node == move->target_idx &&
            g_state.resources[move->resource_idx].state == LCS_RES_ACTIVE ? LCS_DIAG_MOVE_COMPLETED : LCS_DIAG_MOVE_STARTED,
            message); /* It answers before the resource runs. */
    else if (status == 0)
        move_set_result(move, LCS_DIAG_MOVE_COMPLETED, message);
    else if (status == LCS_DIAG_MOVE_STARTED)
        move_set_result(move, LCS_DIAG_MOVE_STARTED, message);
    else
        move_set_result(move, status < -1 && status >= -UINT16_MAX ? (uint16_t)-status : LCS_DIAG_MOVE_FAILED, message);
}

void move_process(int epoll_fd)
{
    uint64_t now = lcs_now_ms();
    for (size_t i = 0; i < LCS_MOVE_OP_MAX; i++)
    {
        move_runtime_t *move = &g_state.moves[i];
        if (!move->active)
            continue;
        if (move->deadline_ms && now >= move->deadline_ms)
        {
            move_settle(move, "move timed out");
            if (move->phase == LCS_MOVE_PHASE_WAIT_LEASE)
                move_start_failed_release(epoll_fd, move);
            else
                move_complete(epoll_fd, move);
            continue;
        }
        if (move->phase == LCS_MOVE_PHASE_WAIT_TARGET)
        {
            if (g_state.resources[move->resource_idx].owner_node == move->target_idx)
                move_note_home(epoll_fd, move);
            if (!move->peer_done)
                continue;
            move_read_answer(move);
            move_complete(epoll_fd, move);
        } else if (move->phase == LCS_MOVE_PHASE_WAIT_OWNER_RELEASE || move->phase == LCS_MOVE_PHASE_WAIT_OLD_LEASE_EXPIRY)
        {
            move_process_target(move, epoll_fd, now);
        } else if (move->phase == LCS_MOVE_PHASE_WAIT_LEASE)
        {
            move_process_lease(move, epoll_fd);
        } else if (move->phase == LCS_MOVE_PHASE_WAIT_ACTIVE)
        {
            move_process_active(epoll_fd, move);
        } else if (move->phase == LCS_MOVE_PHASE_RELEASE_FAILED_LEASE && move->pending_rpcs == 0)
        {
            move_complete(epoll_fd, move);
        }
    }
}

void move_cancel_cli_server(int cli_server_slot, uint64_t cli_server_id)
{
    for (size_t i = 0; i < LCS_MOVE_OP_MAX; i++)
    {
        move_runtime_t *move = &g_state.moves[i];
        if (move->active &&
            move->origin == LCS_MOVE_ORIGIN_CLI_SERVER &&
            move->cli_server_slot == cli_server_slot &&
            move->cli_server_id == cli_server_id)
        {
            move->origin = LCS_MOVE_ORIGIN_NONE;
            move->cli_server_slot = -1;
            move->cli_server_id = 0;
            move->cli_server_seq = 0;
        }
    }
}

void move_cancel_all(int epoll_fd, const char *reason)
{
    for (size_t i = 0; i < LCS_MOVE_OP_MAX; i++)
    {
        move_runtime_t *move = &g_state.moves[i];
        if (!move->active)
            continue;
        move_settle(move, reason ? reason : "operation cancelled");
        move_complete(epoll_fd, move);
    }
}
