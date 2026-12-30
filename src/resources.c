// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "resources.h"
#include "config_live.h"

#include "cluster.h"
#include "group.h"
#include "lease.h"
#include "log.h"
#include "move.h"
#include "peer.h"
#include "systemd_service.h"
#include "util.h"
#include "vip.h"
#include "worker.h"
#include "backend_result.h"
#include <net/if.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static void resources_release_local_internal(int resource_idx, int epoll_fd, bool allow_hooks);
static int resources_begin_vip_stop(int resource_idx,
                                    resource_vip_op_type_t type,
                                    uint64_t epoch, uint64_t lease_id,
                                    bool post_hook);

static uint64_t resources_vip_probe_timeout_ms(void)
{
    uint64_t count = g_state.cfg.probe_count ? g_state.cfg.probe_count : 1u;
    uint64_t per_probe = g_state.cfg.probe_timeout_ms ?
                         g_state.cfg.probe_timeout_ms : 300u;
    uint64_t timeout = count * per_probe + 1000u;
    return timeout < 5000u ? 5000u : timeout;
}

enum { LOGGED_DISABLED = 1, LOGGED_EXPIRED = 2, LOGGED_NOT_RENEWED = 4, LOGGED_SHUTDOWN = 8 };

/* A stop may take long, and is requested again in every pass of the event loop. */
static bool log_once(resource_runtime_t *res, uint8_t what)
{
    if (res->logged_lease_id != res->lease_id)
        res->logged = 0;
    res->logged_lease_id = res->lease_id;
    bool first = !(res->logged & what);
    res->logged |= what;
    return first;
}

static void resources_clear_vip_probe(resource_runtime_t *res)
{
    memset(&res->vip_probe, 0, sizeof(res->vip_probe));
}

static void resources_cancel_vip_probe(resource_runtime_t *res)
{
    if (res->vip_probe.pid <= 0)
        return;
    if (!res->vip_probe.kill_sent)
    {
        lcs_vip_probe_cancel(res->vip_probe.pid);
        lcs_log_debug("requested asynchronous VIP probe cancellation pid=%ld", (long)res->vip_probe.pid);
    }
    res->vip_probe.deadline_ms = 0;
    res->vip_probe.kill_sent = true;
    res->vip_probe.discard_result = true;
}

static int resources_start_vip_probe(int resource_idx, uint64_t epoch, uint64_t lease_id, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    if (res->vip_probe.pid > 0)
        return -1;
    pid_t pid = -1;
    if (lcs_vip_conflict_check_async(&g_state.cfg, &g_state.cfg.resources[resource_idx], &pid) != 0)
        return -1;
    res->vip_probe.pid = pid;
    res->vip_probe.deadline_ms = lcs_now_ms() + resources_vip_probe_timeout_ms();
    res->vip_probe.epoch = epoch;
    res->vip_probe.lease_id = lease_id;
    res->vip_probe.kill_sent = false;
    res->vip_probe.discard_result = false;
    res->state = LCS_RES_STARTING;
    lcs_log_debug("started asynchronous VIP conflict probe resource=%s pid=%ld", g_state.cfg.resources[resource_idx].name, (long)pid);
    peer_broadcast_state_sync(epoll_fd);
    return 0;
}

static uint64_t resources_vip_operation_timeout_ms(void)
{
    uint64_t announce_ms = (uint64_t)(g_state.cfg.probe_count ?
                                      g_state.cfg.probe_count : 1u) * 50u +
                           1000u;
    uint64_t timeout = g_state.cfg.hook_timeout_ms;
    if (timeout < 5000u)
        timeout = 5000u;
    return timeout > announce_ms ? timeout : announce_ms;
}

static void resources_clear_vip_operation(resource_runtime_t *res)
{
    memset(&res->vip, 0, sizeof(res->vip));
    res->vip.handoff_source_node = -1;
}

static int resources_start_vip_operation(int resource_idx,
                                         resource_vip_op_type_t type)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    if (res->vip.pid > 0 || res->vip.op != LCS_VIP_OP_NONE)
        return -1;

    lcs_vip_worker_action_t action = LCS_VIP_WORKER_DEL;
    if (type == LCS_VIP_OP_ADD)
        action = LCS_VIP_WORKER_ADD;
    else if (type == LCS_VIP_OP_ANNOUNCE)
        action = LCS_VIP_WORKER_ANNOUNCE;
    else if (type == LCS_VIP_OP_REPAIR)
        action = LCS_VIP_WORKER_REPAIR;

    pid_t pid = -1;
    if (lcs_vip_operation_async(&g_state.cfg,
                                &g_state.cfg.resources[resource_idx],
                                action, &pid) != 0)
        return -1;
    res->vip.pid = pid;
    res->vip.op = type;
    res->vip.next_op = LCS_VIP_OP_NONE;
    res->vip.deadline_ms = lcs_now_ms() +
                           resources_vip_operation_timeout_ms();
    res->vip.kill_sent = false;
    lcs_log_debug("started asynchronous VIP operation resource=%s op=%u pid=%ld",
                  g_state.cfg.resources[resource_idx].name, (unsigned)type,
                  (long)pid);
    return 0;
}

static void resources_cancel_vip_operation(resource_runtime_t *res,
                                           resource_vip_op_type_t next_op)
{
    if (res->vip.pid <= 0)
    {
        resources_clear_vip_operation(res);
        return;
    }
    if (!res->vip.kill_sent)
    {
        lcs_vip_operation_cancel(res->vip.pid);
        lcs_log_debug("requested asynchronous VIP operation cancellation pid=%ld",
                      (long)res->vip.pid);
    }
    res->vip.op = LCS_VIP_OP_CANCELLING;
    res->vip.next_op = next_op;
    res->vip.deadline_ms = 0;
    res->vip.kill_sent = true;
}

/* Time for a check of a service. systemd itself limits starts and stops. */
uint32_t resources_service_operation_timeout_ms(void)
{
    uint32_t timeout = g_state.cfg.hook_timeout_ms;
    return timeout < 5000u ? 5000u : timeout;
}

static uint64_t resources_handoff_timeout_recursive(int resource_idx,
                                                    bool visiting[LCS_MAX_RESOURCES])
{
    if (resource_idx < 0 ||
        (size_t)resource_idx >= g_state.cfg.resource_count ||
        visiting[resource_idx])
        return 0;
    visiting[resource_idx] = true;
    uint64_t child_max = 0;
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const lcs_resource_config_t *candidate = &g_state.cfg.resources[i];
        for (size_t d = 0; d < candidate->depends_on_count; d++)
        {
            if (candidate->depends_on_idx[d] != resource_idx)
                continue;
            uint64_t child = resources_handoff_timeout_recursive((int)i,
                                                                 visiting);
            if (child > child_max)
                child_max = child;
            break;
        }
    }
    visiting[resource_idx] = false;
    uint64_t own = g_state.cfg.resources[resource_idx].type == LCS_RESOURCE_SERVICE ?
        LCS_SERVICE_STOP_ALLOWANCE_MS : resources_vip_operation_timeout_ms();
    if (*g_state.cfg.resources[resource_idx].pre_stop)
        own += g_state.cfg.hook_timeout_ms;
    return own + child_max;
}

uint32_t resources_handoff_operation_timeout_ms(int resource_idx)
{
    bool visiting[LCS_MAX_RESOURCES] = { false };
    uint64_t timeout = resources_handoff_timeout_recursive(resource_idx,
                                                           visiting);
    return timeout > UINT32_MAX ? UINT32_MAX : (uint32_t)timeout;
}

uint32_t resources_start_timeout_ms(int resource_idx)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    uint64_t timeout = resource->type == LCS_RESOURCE_SERVICE ? LCS_SERVICE_STOP_ALLOWANCE_MS :
        resources_vip_probe_timeout_ms() + resources_vip_operation_timeout_ms();
    if (*resource->pre_start) timeout += g_state.cfg.hook_timeout_ms;
    return timeout > UINT32_MAX ? UINT32_MAX : (uint32_t)timeout;
}

static void resources_clear_service_operation(resource_runtime_t *res)
{
    res->service.pid = 0;
    res->service.op = LCS_SERVICE_OP_NONE;
    res->service.next_op = LCS_SERVICE_OP_NONE;
    res->service.deadline_ms = 0;
    res->service.kill_sent = false;
    res->service.epoch = 0;
    res->service.lease_id = 0;
    res->service.stop_post_hook = false;
    res->service.handoff = false;
    res->service.handoff_source_node = -1;
    res->service.handoff_response_seq = 0;
}

static void resources_cancel_service_operation(resource_runtime_t *res, resource_service_op_type_t next_op)
{
    if (res->service.pid <= 0)
    {
        resources_clear_service_operation(res);
        return;
    }
    if (!res->service.kill_sent)
    {
        lcs_systemd_service_cancel(res->service.pid);
        lcs_log_debug("requested asynchronous systemd worker cancellation pid=%ld", (long)res->service.pid);
    }
    res->service.op = LCS_SERVICE_OP_CANCELLING;
    res->service.next_op = next_op;
    res->service.deadline_ms = 0;
    res->service.kill_sent = true;
}

static int resources_start_service_operation(int resource_idx, resource_service_op_type_t type)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    if (res->service.pid > 0 || res->service.op != LCS_SERVICE_OP_NONE)
        return -1;

    pid_t pid = -1;
    int rc;
    if (type == LCS_SERVICE_OP_START)
        rc = lcs_systemd_service_start_async(resource, &pid);
    else if (type == LCS_SERVICE_OP_HEALTH)
        rc = lcs_systemd_service_check_async(resource, &pid);
    else
        rc = lcs_systemd_service_stop_async(resource, &pid);
    if (rc != 0)
        return -1;

    res->service.pid = pid;
    res->service.op = type;
    res->service.next_op = LCS_SERVICE_OP_NONE;
    res->service.deadline_ms = type == LCS_SERVICE_OP_HEALTH ? lcs_now_ms() + resources_service_operation_timeout_ms() : 0;
    res->service.kill_sent = false;
    lcs_log_debug("started asynchronous systemd operation resource=%s op=%u pid=%ld", resource->name, (unsigned)type, (long)pid);
    return 0;
}

static const char *resources_hook_name(resource_hook_type_t type)
{
    switch (type)
    {
        case LCS_HOOK_PRE_START:
            return "pre-start";
        case LCS_HOOK_POST_START:
            return "post-start";
        case LCS_HOOK_PRE_STOP:
            return "pre-stop";
        case LCS_HOOK_POST_STOP:
            return "post-stop";
        default:
            return "none";
    }
}

static const char *resources_hook_path(const lcs_resource_config_t *resource, resource_hook_type_t type)
{
    switch (type)
    {
        case LCS_HOOK_PRE_START:
            return resource->pre_start;
        case LCS_HOOK_POST_START:
            return resource->post_start;
        case LCS_HOOK_PRE_STOP:
            return resource->pre_stop;
        case LCS_HOOK_POST_STOP:
            return resource->post_stop;
        default:
            return "";
    }
}

static const char *resource_kind(const lcs_resource_config_t *res)
{
    switch (res->type)
    {
        case LCS_RESOURCE_VIP:
            return "VIP";
        case LCS_RESOURCE_SERVICE:
            return "service";
        default:
            return "unknown resource";
    }
}

static void resources_clear_hook(resource_runtime_t *res)
{
    memset(&res->hook, 0, sizeof(res->hook));
}

static void resources_cancel_hook(int resource_idx)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    if (res->hook.pid <= 0)
        return;

    if (!res->hook.kill_sent)
    {
        lcs_log_warn("cancelling %s hook for resource %s pid=%ld", resources_hook_name(res->hook.type), g_state.cfg.resources[resource_idx].name, (long)res->hook.pid);
        if (kill(-res->hook.pid, SIGKILL) != 0)
            (void)kill(res->hook.pid, SIGKILL);
    }
    res->hook.deadline_ms = 0;
    res->hook.kill_sent = true;
    res->hook.discard_result = true;
    res->hook.next_type = LCS_HOOK_NONE; /* One which waited for it is not wanted either. */
}

static int resources_start_hook(int resource_idx, resource_hook_type_t type, uint64_t epoch, uint64_t lease_id)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    const char *path = resources_hook_path(resource, type);
    if (!*path)
        return 0;

    if (res->hook.pid > 0)
    {
        if (res->hook.kill_sent && res->hook.next_type == LCS_HOOK_NONE)
        {
            res->hook.next_type = type;
            res->hook.next_epoch = epoch;
            res->hook.next_lease_id = lease_id;
            return 0;
        }
        lcs_log_warn("cannot start %s hook for resource %s: %s hook pid=%ld still running",
                     resources_hook_name(type), resource->name, resources_hook_name(res->hook.type),
                     (long)res->hook.pid);
        return -1;
    }

    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid < 0)
    {
        lcs_log_warn("failed to fork %s hook for resource %s: %s", resources_hook_name(type), resource->name, strerror(errno));
        return -1;
    }
    if (pid == 0)
    {
        lcs_worker_bind_parent(parent);
        (void)setpgid(0, 0);
        char epoch_buf[32];
        char lease_buf[32];
        char timeout_buf[32];
        snprintf(epoch_buf, sizeof(epoch_buf), "%llu", (unsigned long long)epoch);
        snprintf(lease_buf, sizeof(lease_buf), "%llu", (unsigned long long)lease_id);
        snprintf(timeout_buf, sizeof(timeout_buf), "%u", g_state.cfg.hook_timeout_ms);
        setenv("LCS_CLUSTER", g_state.cfg.cluster_name, 1);
        setenv("LCS_NODE", g_state.cfg.nodes[g_state.self_index].name, 1);
        setenv("LCS_RESOURCE", resource->name, 1);
        setenv("LCS_RESOURCE_TYPE", lcs_resource_type_name(resource->type), 1);
        setenv("LCS_SYSTEMD_UNIT", resource->systemd_unit, 1);
        setenv("LCS_VIP", resource->name, 1);
        setenv("LCS_ADDRESS", resource->address, 1);
        setenv("LCS_INTERFACE", resource->interface, 1);
        setenv("LCS_EVENT", resources_hook_name(type), 1);
        setenv("LCS_EPOCH", epoch_buf, 1);
        setenv("LCS_LEASE_ID", lease_buf, 1);
        setenv("LCS_HOOK_TIMEOUT_MS", timeout_buf, 1);
        (void)close_range(3, ~0u, 0);
        lcs_worker_exec_hook(path);
    }

    (void)setpgid(pid, pid);
    res->hook.pid = pid;
    res->hook.type = type;
    res->hook.deadline_ms = lcs_now_ms() + g_state.cfg.hook_timeout_ms;
    res->hook.epoch = epoch;
    res->hook.lease_id = lease_id;
    lcs_log_info("started %s hook for resource %s pid=%ld path=%s timeout_ms=%u", resources_hook_name(type), resource->name, (long)pid, path, g_state.cfg.hook_timeout_ms);
    return 0;
}

static void resources_clear_local_lease(resource_runtime_t *res, uint64_t epoch)
{
    res->epoch = epoch;
    res->owner_node = -1;
    res->owner_instance_id = 0;
    res->state = LCS_RES_STOPPED;
    res->lease_id = 0;
    res->lease_deadline_ms = 0;
    res->renew_after_ms = 0;
    res->conflict_reason[0] = '\0';
}

static bool resource_locally_owned_active(int resource_idx)
{
    if (resource_idx < 0 || (size_t)resource_idx >= g_state.cfg.resource_count)
        return false;

    const resource_runtime_t *res = &g_state.resources[resource_idx];
    return res->owner_node == g_state.self_index &&
           res->owner_instance_id == g_state.instance_id &&
           res->state == LCS_RES_ACTIVE;
}

static bool resource_locally_owned_running(int resource_idx)
{
    if (resource_idx < 0 || (size_t)resource_idx >= g_state.cfg.resource_count)
        return false;

    const resource_runtime_t *res = &g_state.resources[resource_idx];
    return res->owner_node == g_state.self_index &&
           res->owner_instance_id == g_state.instance_id &&
           (res->state == LCS_RES_ACTIVE ||
            res->state == LCS_RES_STARTING ||
            res->state == LCS_RES_STOPPING ||
            res->state == LCS_RES_STOP_FAILED);
}

bool resource_dependencies_active_locally(int resource_idx)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    for (size_t i = 0; i < resource->depends_on_count; i++)
    {
        int dep_idx = resource->depends_on_idx[i];
        if (!resource_locally_owned_active(dep_idx))
            return false;
    }
    return true;
}

static bool resources_release_local_dependents(int resource_idx, int epoll_fd, bool allow_hooks)
{
    bool pending = false;
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        if ((int)i == resource_idx)
            continue;

        const lcs_resource_config_t *candidate = &g_state.cfg.resources[i];
        bool depends = false;
        for (size_t d = 0; d < candidate->depends_on_count; d++)
        {
            if (candidate->depends_on_idx[d] == resource_idx)
            {
                depends = true;
                break;
            }
        }
        if (!depends || !resource_locally_owned_running((int)i))
            continue;

        if (g_state.resources[i].state == LCS_RES_STOP_FAILED)
        {
            pending = true;
            continue;
        }

        if (g_state.resources[i].state != LCS_RES_STOPPING)
            lcs_log_info("releasing dependent resource %s before %s", candidate->name, g_state.cfg.resources[resource_idx].name);
        resources_release_local_internal((int)i, epoll_fd, allow_hooks);
        if (resource_locally_owned_running((int)i))
            pending = true;
    }
    return pending;
}

static void resources_activation_failed(int index, int result, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[index];
    uint64_t now = lcs_now_ms();
    bool permanent = !lcs_backend_retryable(result);
    bool changed = res->activation_result != result || !res->activation_attempts;
    res->activation_result = result; res->start_failed = permanent;
    res->next_activation_attempt_ms = permanent ? 0 : now + lcs_backend_backoff(&res->activation_attempts);
    res->start_trouble_until_ms = now + LCS_START_TROUBLE_MS;
    if (changed || !res->last_failure_log_ms || now - res->last_failure_log_ms >= 60000)
    {
        lcs_log_warn("resource %s start %s; %s", g_state.cfg.resources[index].name,
            permanent ? "failed permanently" : "failed temporarily",
            permanent ? "manual resource start required after repair" : "retrying with capped backoff");
        res->last_failure_log_ms = now;
    }
    peer_broadcast_state_sync(epoll_fd);
}

static void resources_mark_local_active(int resource_idx, uint64_t epoch, uint64_t lease_id, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    res->state = LCS_RES_ACTIVE;
    res->start_failed = false; res->activation_result = 0; res->activation_attempts = 0;
    res->start_trouble_until_ms = 0;
    res->next_activation_attempt_ms = 0;
    res->service.next_health_ms = lcs_now_ms() + 1000u;
    if (resource->type == LCS_RESOURCE_VIP &&
        resources_start_vip_operation(resource_idx,
                                      LCS_VIP_OP_ANNOUNCE) != 0)
        lcs_log_warn("failed to start asynchronous VIP announcement for %s",
                     resource->name);
    if (res->failover_pending)
    {
        res->failover_count++;
        res->failover_pending = false;
        lcs_log_info("counted failover for resource %s total=%llu", resource->name, (unsigned long long)res->failover_count);
    }
    lcs_log_info("activated %s %s on %s epoch=%llu", resource_kind(resource), resource->name, g_state.cfg.nodes[g_state.self_index].name, (unsigned long long)epoch);
    peer_broadcast_state_sync(epoll_fd);
    resources_start_hook(resource_idx, LCS_HOOK_POST_START, epoch, lease_id);
}

static int resources_complete_local_activation(int resource_idx, uint64_t epoch, uint64_t lease_id, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    if (resource_config_is_fenced(resource_idx))
    {
        lease_release_majority(resource_idx, g_state.self_index, epoch, lease_id, epoll_fd);
        resources_clear_local_lease(res, epoch);
        return -1;
    }
    uint64_t now = lcs_now_ms();
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    if (resource->type == LCS_RESOURCE_SERVICE)
    {
        res->state = LCS_RES_STARTING;
        res->service.epoch = epoch;
        res->service.lease_id = lease_id;
        if (resources_start_service_operation(resource_idx, LCS_SERVICE_OP_START) == 0)
        {
            peer_broadcast_state_sync(epoll_fd);
            return 0;
        }
        res->start_error = "systemd could not be asked to start the unit";
        lcs_log_warn("auto-place failed service %s: failed to start asynchronous systemd operation", resource->name);
        lease_release_majority(resource_idx, g_state.self_index, epoch, lease_id, epoll_fd);
        resources_clear_local_lease(res, epoch);
        res->next_activation_attempt_ms = now + lcs_jittered_delay_ms(g_state.cfg.lease_ms);
        return -1;
    }
    if (resource->type == LCS_RESOURCE_VIP)
    {
        if (resources_start_vip_probe(resource_idx, epoch, lease_id, epoll_fd) == 0)
            return 0;
        res->start_error = "the address could not be checked for conflicts";
        lcs_log_warn("auto-place failed VIP %s: failed to start asynchronous conflict probe", resource->name);
        lease_release_majority(resource_idx, g_state.self_index, epoch, lease_id, epoll_fd);
        resources_clear_local_lease(res, epoch);
        res->next_activation_attempt_ms = now + lcs_jittered_delay_ms(g_state.cfg.lease_ms);
        return -1;
    }
    lcs_log_warn("auto-place failed resource %s: unknown resource type %u", resource->name, (unsigned)resource->type);
    return -1;
}

static int resources_begin_service_stop(int resource_idx, resource_service_op_type_t type, uint64_t epoch, uint64_t lease_id, bool post_hook)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    res->service.epoch = epoch;
    res->service.lease_id = lease_id;
    res->service.stop_post_hook = post_hook;
    res->state = LCS_RES_STOPPING;
    if (res->service.pid > 0)
    {
        resources_cancel_service_operation(res, type);
        return 0;
    }
    if (resources_start_service_operation(resource_idx, type) != 0)
        return -1;
    return 0;
}

static int resources_begin_vip_stop(int resource_idx,
                                    resource_vip_op_type_t type,
                                    uint64_t epoch, uint64_t lease_id,
                                    bool post_hook)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    res->vip.epoch = epoch;
    res->vip.lease_id = lease_id;
    res->vip.stop_post_hook = post_hook;
    res->state = LCS_RES_STOPPING;
    if (res->vip.pid > 0)
    {
        resources_cancel_vip_operation(res, type);
        return 0;
    }
    return resources_start_vip_operation(resource_idx, type);
}

static bool resources_pre_stop_pending(const resource_runtime_t *res)
{
    return res->hook.pid > 0 && (res->hook.next_type == LCS_HOOK_PRE_STOP ||
        (res->hook.type == LCS_HOOK_PRE_STOP && !res->hook.discard_result));
}

static void resources_release_local_internal(int resource_idx, int epoll_fd, bool allow_hooks)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    uint64_t old_epoch = res->epoch;
    uint64_t release_epoch = old_epoch + 1;
    uint64_t old_lease_id = res->lease_id;
    bool locally_owned = res->owner_node == g_state.self_index && res->owner_instance_id == g_state.instance_id;

    resources_cancel_vip_probe(res);

    if (!locally_owned)
    {
        resources_clear_local_lease(res, release_epoch);
        return;
    }
    if (allow_hooks && resources_pre_stop_pending(res))
        return; /* The end of the hook continues. */
    if (!allow_hooks && res->handoff_pending)
    {
        res->handoff_pending = false; /* The lease is lost: stop at once. */
        (void)peer_queue_simple_resp(epoll_fd, res->handoff_source_node, res->handoff_response_seq,
                                     LCS_MSG_OWNER_RELEASE_RESP, -1, "owner lost its lease while stopping");
    }

    if (resources_release_local_dependents(resource_idx, epoll_fd, allow_hooks))
        return;

    resources_cancel_hook(resource_idx);
    if (allow_hooks && res->state == LCS_RES_ACTIVE && *g_state.cfg.resources[resource_idx].pre_stop)
    {
        res->state = LCS_RES_STOPPING;
        if (resources_start_hook(resource_idx, LCS_HOOK_PRE_STOP, res->epoch, res->lease_id) == 0)
            return;
        lcs_log_warn("continuing resource %s stop without pre-stop hook",  g_state.cfg.resources[resource_idx].name);
    }

    if (g_state.cfg.resources[resource_idx].type == LCS_RESOURCE_SERVICE &&
        (res->state == LCS_RES_ACTIVE ||
         res->state == LCS_RES_STARTING ||
         res->state == LCS_RES_STOPPING ||
         res->state == LCS_RES_STOP_FAILED))
    {
        if (res->service.op == LCS_SERVICE_OP_STOP || res->service.op == LCS_SERVICE_OP_ROLLBACK_STOP)
            return;
        if (resources_begin_service_stop(resource_idx, LCS_SERVICE_OP_STOP, old_epoch, old_lease_id, allow_hooks) != 0)
            resources_enter_stop_failed_state(resource_idx, release_epoch, "failed to start asynchronous systemd stop; service may still be running", epoll_fd);
        return;
    }

    if (g_state.cfg.resources[resource_idx].type == LCS_RESOURCE_VIP &&
        (res->state == LCS_RES_ACTIVE ||
         res->state == LCS_RES_STOPPING ||
         res->state == LCS_RES_STOP_FAILED ||
         res->vip.pid > 0))
    {
        if (res->vip.op == LCS_VIP_OP_STOP ||
            res->vip.op == LCS_VIP_OP_ROLLBACK_STOP)
            return;
        if (resources_begin_vip_stop(resource_idx, LCS_VIP_OP_STOP,
                                     old_epoch, old_lease_id,
                                     allow_hooks) != 0)
            resources_enter_stop_failed_state(resource_idx, release_epoch,
                                              "failed to start asynchronous VIP removal; address may still be present",
                                              epoll_fd);
        return;
    }

    lease_release_majority(resource_idx, g_state.self_index, old_epoch, old_lease_id, epoll_fd);
    resources_clear_local_lease(res, release_epoch);
    if (allow_hooks)
        resources_start_hook(resource_idx, LCS_HOOK_POST_STOP, release_epoch, old_lease_id);
}

static void resources_clear_volatile_state_after_quorum_loss(int epoll_fd)
{
    lcs_log_warn("quorum lost; dropping local resources and clearing volatile cluster state");

    move_cancel_all(epoll_fd, "majority quorum is not available");

    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        uint64_t epoch = g_state.resources[i].epoch;
        uint64_t failover_count = g_state.resources[i].failover_count;
        uint64_t home_generation = g_state.resources[i].home_generation;
        uint64_t disabled_generation = g_state.resources[i].disabled_generation;
        bool home_blocked = g_state.resources[i].home_blocked;
        bool disabled = g_state.resources[i].disabled;
        if (g_state.resources[i].owner_node == g_state.self_index &&
            g_state.resources[i].owner_instance_id == g_state.instance_id)
        {
            resources_release_local_internal((int)i, epoll_fd, false);
            if (g_state.resources[i].owner_node == g_state.self_index &&
                g_state.resources[i].owner_instance_id == g_state.instance_id)
            {
                g_state.resources[i].failover_count = failover_count;
                g_state.resources[i].home_generation = home_generation;
                g_state.resources[i].disabled_generation = disabled_generation;
                g_state.resources[i].home_blocked = home_blocked;
                g_state.resources[i].disabled = disabled;
                continue;
            }
        }
        resources_cancel_hook((int)i);
        resources_cancel_vip_probe(&g_state.resources[i]);
        /* The clean-up of this start goes on, and this host does not vote before. */
        if (g_state.resources[i].vip.op != LCS_VIP_OP_STARTUP_CLEANUP)
            resources_cancel_vip_operation(&g_state.resources[i], LCS_VIP_OP_NONE);
        resource_hook_runtime_t hook = g_state.resources[i].hook;
        resource_vip_probe_runtime_t vip_probe =
            g_state.resources[i].vip_probe;
        resource_vip_runtime_t vip = g_state.resources[i].vip;
        resource_service_runtime_t service = g_state.resources[i].service;
        memset(&g_state.resources[i], 0, sizeof(g_state.resources[i]));
        g_state.resources[i].hook = hook;
        g_state.resources[i].vip_probe = vip_probe;
        g_state.resources[i].vip = vip;
        g_state.resources[i].service = service;
        g_state.resources[i].owner_node = -1;
        g_state.resources[i].state = LCS_RES_STOPPED;
        g_state.resources[i].epoch = epoch;
        g_state.resources[i].failover_count = failover_count;
        g_state.resources[i].home_generation = home_generation;
        g_state.resources[i].disabled_generation = disabled_generation;
        g_state.resources[i].home_blocked = home_blocked;
        g_state.resources[i].disabled = disabled;
    }

    lease_cancel_all_operations();
    g_state.no_quorum_state_cleared = true;
}

static uint64_t resources_next_epoch(uint64_t epoch)
{
    return epoch == UINT64_MAX ? UINT64_MAX : epoch + 1;
}

static int resources_finish_startup_cleanup(int resource_idx, int result)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    res->cleanup_result = result;
    if (!result)
    {
        if (res->startup_cleanup_failed)
        {
            res->epoch = resources_next_epoch(res->epoch);
            if (res->epoch > g_state.lease_grants[resource_idx].promised_epoch)
                g_state.lease_grants[resource_idx].promised_epoch = res->epoch;
            res->owner_node = -1;
            res->owner_instance_id = 0;
            res->state = LCS_RES_STOPPED;
            res->lease_id = 0;
            res->lease_deadline_ms = 0;
            res->renew_after_ms = 0;
            res->conflict_reason[0] = '\0';
            res->startup_cleanup_failed = false;
            res->startup_cleanup_broadcast_pending = true;
            lcs_log_info("startup cleanup recovered for %s %s; resource is confirmed inactive",
                         resource_kind(resource), resource->name);
        } else
        {
            lcs_log_info("startup cleanup verified %s %s inactive",
                         resource_kind(resource), resource->name);
        }
        res->next_startup_cleanup_attempt_ms = 0;
        return 0;
    }

    if (!res->startup_cleanup_failed)
    {
        res->epoch = resources_next_epoch(res->epoch);
        res->owner_node = g_state.self_index;
        res->owner_instance_id = g_state.instance_id;
        res->state = LCS_RES_STOP_FAILED;
        res->lease_id = 0;
        res->lease_deadline_ms = 0;
        res->renew_after_ms = 0;
        res->startup_cleanup_failed = true;
        res->startup_cleanup_broadcast_pending = true;
        snprintf(res->conflict_reason, sizeof(res->conflict_reason),
                 "startup cleanup failed; local resource may still be active");
        lcs_log_warn("startup cleanup failed for %s %s; node remains recovering and resource is blocked cluster-wide until cleanup succeeds or the node is fenced",
                     resource_kind(resource), resource->name);
    }
    res->next_startup_cleanup_attempt_ms = lcs_now_ms() + lcs_backend_backoff(&res->cleanup_attempts);
    return -1;
}

static int resources_try_startup_cleanup(int resource_idx)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    if (resource->type == LCS_RESOURCE_SERVICE)
    {
        if (res->service.op == LCS_SERVICE_OP_STARTUP_CLEANUP)
            return -1;
        if (res->service.op != LCS_SERVICE_OP_NONE ||
            resources_start_service_operation(resource_idx,
                                               LCS_SERVICE_OP_STARTUP_CLEANUP) != 0)
            return resources_finish_startup_cleanup(resource_idx, LCS_BACKEND_RETRY);
        res->next_startup_cleanup_attempt_ms = 0;
        return -1;
    }
    if (resource->type == LCS_RESOURCE_VIP)
    {
        if (res->vip.op == LCS_VIP_OP_STARTUP_CLEANUP)
            return -1;
        if (res->vip.op != LCS_VIP_OP_NONE ||
            resources_start_vip_operation(resource_idx,
                                          LCS_VIP_OP_STARTUP_CLEANUP) != 0)
            return resources_finish_startup_cleanup(resource_idx, LCS_BACKEND_RETRY);
        res->next_startup_cleanup_attempt_ms = 0;
        return -1;
    }
    return resources_finish_startup_cleanup(resource_idx, LCS_BACKEND_RETRY);
}

void resources_begin_startup_cleanup(void)
{
    if (g_state.cfg.nodes[g_state.self_index].role != LCS_NODE_FULL)
    {
        lcs_log_debug("skipping local resource cleanup on quorum-only node");
        return;
    }
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
        (void)resources_try_startup_cleanup((int)i);
}

void resources_progress_startup_cleanup(int epoll_fd)
{
    if (g_state.cfg.nodes[g_state.self_index].role != LCS_NODE_FULL)
        return;

    uint64_t now = lcs_now_ms();
    bool broadcast = false;
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->startup_cleanup_failed && lcs_backend_retryable(res->cleanup_result) &&
            (!res->next_startup_cleanup_attempt_ms ||
             now >= res->next_startup_cleanup_attempt_ms))
            (void)resources_try_startup_cleanup((int)i);
        /* The cleanup of this start also covers a stop which failed before it. */
        if (res->state == LCS_RES_STOP_FAILED && res->owner_node == g_state.self_index &&
            res->owner_instance_id != g_state.instance_id && cluster_local_voting_ready())
        {
            lcs_log_info("resource %s was stopped by the restart of this host", g_state.cfg.resources[i].name);
            resources_clear_local_lease(res, resources_next_epoch(res->epoch));
            broadcast = true;
        }
        if (res->start_trouble_until_ms && now >= res->start_trouble_until_ms)
        {
            res->start_trouble_until_ms = 0;
            broadcast = true;
        }
        if (res->startup_cleanup_broadcast_pending)
        {
            res->startup_cleanup_broadcast_pending = false;
            broadcast = true;
        }
    }
    if (broadcast)
        peer_broadcast_state_sync(epoll_fd);
}

bool resources_startup_cleanup_complete(void)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        if (g_state.resources[i].startup_cleanup_failed ||
            g_state.resources[i].vip.op == LCS_VIP_OP_STARTUP_CLEANUP ||
            g_state.resources[i].service.op == LCS_SERVICE_OP_STARTUP_CLEANUP)
            return false;
    }
    return true;
}

bool resources_preserve_startup_cleanup_failure(int resource_idx, uint64_t incoming_epoch)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    if (!res->startup_cleanup_failed)
        return false;

    if (incoming_epoch >= res->epoch)
    {
        res->epoch = resources_next_epoch(incoming_epoch);
        if (res->epoch > g_state.lease_grants[resource_idx].promised_epoch)
            g_state.lease_grants[resource_idx].promised_epoch = res->epoch;
        res->startup_cleanup_broadcast_pending = true;
    }
    res->owner_node = g_state.self_index;
    res->owner_instance_id = g_state.instance_id;
    res->state = LCS_RES_STOP_FAILED;
    res->lease_id = 0;
    res->lease_deadline_ms = 0;
    res->renew_after_ms = 0;
    snprintf(res->conflict_reason, sizeof(res->conflict_reason),
             "startup cleanup failed; local resource may still be active");
    return true;
}

void resources_enter_conflict_state(int resource_idx, uint64_t epoch, const char *reason)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    lease_cancel_operations(resource_idx);
    resources_cancel_vip_probe(res);
    resources_cancel_vip_operation(res, LCS_VIP_OP_NONE);
    res->epoch = epoch > res->epoch ? epoch : res->epoch + 1;
    res->owner_node = -1;
    res->owner_instance_id = 0;
    res->state = LCS_RES_CONFLICT;
    res->lease_id = 0;
    res->lease_deadline_ms = 0;
    res->renew_after_ms = 0;
    res->next_activation_attempt_ms = 0;
    snprintf(res->conflict_reason, sizeof(res->conflict_reason), "%s", reason ? reason : "VIP conflict detected");
    lcs_log_warn("resource %s entered conflict state at epoch=%llu: %s; admin clear required", g_state.cfg.resources[resource_idx].name, (unsigned long long)res->epoch, res->conflict_reason);
}

void resources_enter_stop_failed_state(int resource_idx, uint64_t epoch, const char *reason, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    lease_cancel_operations(resource_idx);
    resources_cancel_hook(resource_idx);
    resources_cancel_vip_probe(res);
    resources_cancel_vip_operation(res, LCS_VIP_OP_NONE);
    resources_cancel_service_operation(res, LCS_SERVICE_OP_NONE);
    res->epoch = epoch > res->epoch ? epoch : res->epoch + 1;
    res->state = LCS_RES_STOP_FAILED;
    res->lease_deadline_ms = 0;
    res->renew_after_ms = 0;
    res->next_activation_attempt_ms = 0;
    snprintf(res->conflict_reason, sizeof(res->conflict_reason), "%s", reason ? reason : "local resource stop failed; node may still be running resource");
    uint64_t now = lcs_now_ms();
    bool first_failure = !res->cleanup_attempts;
    res->next_cleanup_attempt_ms = now + lcs_backend_backoff(&res->cleanup_attempts);
    if (first_failure || !res->last_failure_log_ms || now - res->last_failure_log_ms >= 60000)
    {
        lcs_log_warn("resource %s entered stop_failed state at epoch=%llu: %s; retry stop or fence node",
                     g_state.cfg.resources[resource_idx].name, (unsigned long long)res->epoch, res->conflict_reason);
        res->last_failure_log_ms = now;
    }
    if (epoll_fd >= 0)
        peer_broadcast_state_sync(epoll_fd);
}

int resources_begin_state_replacement(int resource_idx, int owner_node, uint64_t owner_instance_id, lcs_resource_state_t state, uint64_t epoch, uint64_t lease_id, uint64_t deadline_ms, const char *reason, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    if (g_state.cfg.resources[resource_idx].type == LCS_RESOURCE_VIP)
    {
        lease_cancel_operations(resource_idx);
        resources_cancel_hook(resource_idx);
        resources_cancel_vip_probe(res);
        res->vip.replacement.owner_node = owner_node;
        res->vip.replacement.owner_instance_id = owner_instance_id;
        res->vip.replacement.state = state;
        res->vip.replacement.epoch = epoch;
        res->vip.replacement.lease_id = lease_id;
        res->vip.replacement.deadline_ms = deadline_ms;
        snprintf(res->vip.replacement.reason,
                 sizeof(res->vip.replacement.reason), "%s",
                 reason ? reason : "");
        if (resources_begin_vip_stop(resource_idx,
                                     LCS_VIP_OP_STATE_REPLACE,
                                     res->epoch, res->lease_id, false) != 0)
        {
            resources_enter_stop_failed_state(resource_idx, epoch + 1,
                                              "failed to start asynchronous VIP removal while replacing local ownership",
                                              epoll_fd);
            return -1;
        }
        return 0;
    }
    if (g_state.cfg.resources[resource_idx].type != LCS_RESOURCE_SERVICE)
        return -1;

    lease_cancel_operations(resource_idx);
    resources_cancel_hook(resource_idx);
    res->service.replacement.owner_node = owner_node;
    res->service.replacement.owner_instance_id = owner_instance_id;
    res->service.replacement.state = state;
    res->service.replacement.epoch = epoch;
    res->service.replacement.lease_id = lease_id;
    res->service.replacement.deadline_ms = deadline_ms;
    snprintf(res->service.replacement.reason, sizeof(res->service.replacement.reason), "%s", reason ? reason : "");
    res->state = LCS_RES_STOPPING;
    if (res->service.pid > 0)
    {
        resources_cancel_service_operation(res, LCS_SERVICE_OP_STATE_REPLACE);
        return 1;
    }
    if (resources_start_service_operation(resource_idx, LCS_SERVICE_OP_STATE_REPLACE) != 0)
    {
        resources_enter_stop_failed_state(resource_idx, epoch + 1, "failed to start asynchronous systemd stop while replacing local ownership", epoll_fd);
        return -1;
    }
    return 0;
}

int resources_activate_acquired_local(int resource_idx, uint64_t epoch, uint64_t lease_id, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    uint64_t now = lcs_now_ms();
    res->start_error = NULL;
    if (resource_config_is_fenced(resource_idx) || !resource_dependencies_active_locally(resource_idx))
    {
        res->start_error = "a resource it depends on is not active, or it is being changed";
        lcs_log_warn("auto-place failed %s %s: configuration fence or inactive dependencies", resource_kind(&g_state.cfg.resources[resource_idx]), g_state.cfg.resources[resource_idx].name);
        lease_release_majority(resource_idx, g_state.self_index, epoch, lease_id, epoll_fd);
        resources_clear_local_lease(res, epoch);
        res->next_activation_attempt_ms = now + lcs_jittered_delay_ms(g_state.cfg.lease_ms);
        return -1;
    }
    if (group_keeps_away(resource_idx, g_state.self_index)) /* Both were placed at the same time. */
    {
        res->start_error = "another member of its strict anti-affinity group runs on this node";
        lcs_log_info("not starting resource %s: %s", g_state.cfg.resources[resource_idx].name, res->start_error);
        lease_release_majority(resource_idx, g_state.self_index, epoch, lease_id, epoll_fd);
        resources_clear_local_lease(res, epoch);
        return -1;
    }
    if (*g_state.cfg.resources[resource_idx].pre_start)
    {
        res->state = LCS_RES_STARTING;
        if (resources_start_hook(resource_idx, LCS_HOOK_PRE_START, epoch, lease_id) == 0)
        {
            peer_broadcast_state_sync(epoll_fd);
            return 0;
        }
        res->start_error = "the pre_start hook could not be started";
        lcs_log_warn("auto-place failed resource %s: failed to start pre-start hook", g_state.cfg.resources[resource_idx].name);
        lease_release_majority(resource_idx, g_state.self_index, epoch, lease_id, epoll_fd);
        resources_clear_local_lease(res, epoch);
        res->next_activation_attempt_ms = now + lcs_jittered_delay_ms(g_state.cfg.lease_ms);
        return -1;
    }
    return resources_complete_local_activation(resource_idx, epoch, lease_id, epoll_fd);
}

int resources_activate_local(int resource_idx, uint64_t epoch, int epoll_fd)
{
    if (resource_config_is_fenced(resource_idx))
        return -1;
    if (g_state.cfg.nodes[g_state.self_index].role != LCS_NODE_FULL)
    {
        lcs_log_debug("refusing to activate resource %s on non-full-member node", g_state.cfg.resources[resource_idx].name);
        return -1;
    }
    resource_runtime_t *res = &g_state.resources[resource_idx];
    uint64_t now = lcs_now_ms();
    if (res->disabled || g_state.cfg.resources[resource_idx].configured_disabled)
    {
        lcs_log_debug("refusing to activate resource %s because it is administratively stopped", g_state.cfg.resources[resource_idx].name);
        return -1;
    }
    if (res->start_failed) return -1;
    if (res->state == LCS_RES_CONFLICT || res->state == LCS_RES_STOP_FAILED)
    {
        lcs_log_warn("refusing to activate resource %s because it is in %s state", g_state.cfg.resources[resource_idx].name, lcs_resource_state_name(res->state));
        return -1;
    }
    if (res->next_activation_attempt_ms && now < res->next_activation_attempt_ms)
    {
        lcs_log_debug2("auto-place skip resource %s: activation retry backoff %llu ms remaining", g_state.cfg.resources[resource_idx].name, (unsigned long long)(res->next_activation_attempt_ms - now));
        return -1;
    }
    if (!resource_dependencies_active_locally(resource_idx))
    {
        lcs_log_debug2("auto-place skip resource %s: dependencies are not active locally", g_state.cfg.resources[resource_idx].name);
        return -1;
    }
    if (g_state.cfg.resources[resource_idx].type == LCS_RESOURCE_VIP)
    {
        errno = 0;
        if (!if_nametoindex(g_state.cfg.resources[resource_idx].interface))
        {
            int error = errno;
            lcs_log_warn("resource %s cannot start VIP %s: interface %s is unavailable: %s",
                g_state.cfg.resources[resource_idx].name, g_state.cfg.resources[resource_idx].address,
                g_state.cfg.resources[resource_idx].interface, error ? strerror(error) : "unknown interface");
            resources_activation_failed(resource_idx, error == ENODEV || error == ENXIO || !error ?
                LCS_BACKEND_PERMANENT_INACTIVE : LCS_BACKEND_RETRY_INACTIVE, epoll_fd);
            return -1;
        }
    }
    uint64_t lease_id = lcs_random_u64();
    if (lease_start_acquire(resource_idx, g_state.self_index, epoch, lease_id, epoll_fd) != 0)
    {
        lcs_log_debug2("auto-place failed resource %s: could not start majority lease acquire for epoch=%llu", g_state.cfg.resources[resource_idx].name, (unsigned long long)epoch);
        res->next_activation_attempt_ms = now + lcs_jittered_delay_ms(g_state.cfg.renew_ms);
        return -1;
    }
    return 0;
}

void resources_release_local(int resource_idx, int epoll_fd)
{
    resources_release_local_internal(resource_idx, epoll_fd, true);
}

int resources_release_for_handoff(int resource_idx, uint64_t epoch, uint64_t lease_id, int source_node_idx, uint32_t response_seq, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];

    if (!res->handoff_pending)
        res->handoff_pre_stop = res->state == LCS_RES_ACTIVE && *g_state.cfg.resources[resource_idx].pre_stop;
    bool waiting = resources_release_local_dependents(resource_idx, epoll_fd, true);
    if (!waiting)
    {
        resources_cancel_hook(resource_idx);
        waiting = res->handoff_pre_stop && resources_start_hook(resource_idx, LCS_HOOK_PRE_STOP, epoch, lease_id) == 0;
        res->handoff_pre_stop = false;
    } else if (!res->handoff_pending)
        lcs_log_info("waiting for dependent resources before handing off %s", g_state.cfg.resources[resource_idx].name);
    res->handoff_pending = waiting;
    if (waiting)
    {
        res->state = LCS_RES_STOPPING;
        res->handoff_source_node = source_node_idx;
        res->handoff_response_seq = response_seq;
        res->handoff_epoch = epoch;
        res->handoff_lease_id = lease_id;
        return 1;
    }

    if (g_state.cfg.resources[resource_idx].type == LCS_RESOURCE_SERVICE)
    {
        if (resources_begin_service_stop(resource_idx, LCS_SERVICE_OP_STOP, epoch, lease_id, true) != 0)
        {
            resources_enter_stop_failed_state(resource_idx, epoch + 1, "failed to start asynchronous systemd stop during handoff", epoll_fd);
            return -1;
        }
        res->service.handoff = true;
        res->service.handoff_source_node = source_node_idx;
        res->service.handoff_response_seq = response_seq;
        return 1;
    }
    if (g_state.cfg.resources[resource_idx].type == LCS_RESOURCE_VIP)
    {
        if (resources_begin_vip_stop(resource_idx, LCS_VIP_OP_STOP,
                                     epoch, lease_id, true) != 0)
        {
            resources_enter_stop_failed_state(resource_idx, epoch + 1,
                                              "failed to start asynchronous VIP removal during handoff",
                                              epoll_fd);
            return -1;
        }
        res->vip.handoff = true;
        res->vip.handoff_source_node = source_node_idx;
        res->vip.handoff_response_seq = response_seq;
        return 1;
    }
    return -1;
}

void resources_progress_handoffs(int epoll_fd)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (!res->handoff_pending || resources_pre_stop_pending(res))
            continue;
        int source_node = res->handoff_source_node;
        uint32_t response_seq = res->handoff_response_seq;
        uint64_t epoch = res->handoff_epoch;
        uint64_t lease_id = res->handoff_lease_id;
        bool current = res->owner_node == g_state.self_index && res->owner_instance_id == g_state.instance_id &&
            res->state == LCS_RES_STOPPING && res->epoch == epoch && res->lease_id == lease_id;
        if (!current)
            res->handoff_pending = false;
        int rc = !current ? -1 : resources_release_for_handoff((int)i, epoch, lease_id,
                                                               source_node, response_seq,
                                                               epoll_fd);
        if (rc > 0)
            continue;
        if (rc == 0 &&
            lease_complete_owner_release((int)i, g_state.self_index,
                                         epoch, lease_id, source_node,
                                         response_seq, epoll_fd) >= 0)
            continue;
        (void)peer_queue_simple_resp(epoll_fd, source_node, response_seq,
                                     LCS_MSG_OWNER_RELEASE_RESP, -1,
                                     "owner could not complete dependent shutdown");
    }
}

void resources_drop_local(int resource_idx, int epoll_fd)
{
    resources_release_local_internal(resource_idx, epoll_fd, false);
}

void resources_begin_graceful_shutdown(int epoll_fd)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->owner_node == g_state.self_index && res->owner_instance_id == g_state.instance_id)
        {
            res->shutdown_release_required = true;
            res->shutdown_release_confirmed = false;
        }
    }
    move_cancel_all(epoll_fd, "daemon is shutting down");
    resources_progress_graceful_shutdown(epoll_fd);
}

void resources_progress_graceful_shutdown(int epoll_fd)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->shutdown_release_required &&
            res->owner_node == g_state.self_index &&
            res->owner_instance_id == g_state.instance_id &&
            res->hook.pid <= 0 &&
            res->state != LCS_RES_STOPPING &&
            res->state != LCS_RES_STOP_FAILED)
        {
            if (log_once(res, LOGGED_SHUTDOWN))
                lcs_log_info("releasing resource %s before shutdown", g_state.cfg.resources[i].name);
            resources_release_local((int)i, epoll_fd);
        }
    }
}

bool resources_graceful_shutdown_complete(void)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const resource_runtime_t *res = &g_state.resources[i];
        if (!res->shutdown_release_required)
            continue;
        if (res->hook.pid > 0 ||
            (res->owner_node == g_state.self_index &&
             res->owner_instance_id == g_state.instance_id) ||
            !res->shutdown_release_confirmed)
            return false;
    }
    return true;
}

bool resources_service_stopping(void)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const resource_runtime_t *res = &g_state.resources[i];
        if (res->state == LCS_RES_STOPPING && res->service.pid > 0)
            return true;
    }
    return false;
}

void resources_finish_graceful_shutdown(void)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resources_cancel_hook((int)i);
        resources_cancel_vip_probe(&g_state.resources[i]);
        resources_cancel_vip_operation(&g_state.resources[i],
                                       LCS_VIP_OP_NONE);
        resources_cancel_service_operation(&g_state.resources[i], LCS_SERVICE_OP_NONE);
    }
}

static void resources_start_activation_rollback(int resource_idx, uint64_t epoch, uint64_t lease_id, int epoll_fd)
{
    if (resources_begin_service_stop(resource_idx, LCS_SERVICE_OP_ROLLBACK_STOP, epoch, lease_id, false) == 0)
    {
        lcs_log_warn("service %s start was not confirmed; stopping it before releasing lease", g_state.cfg.resources[resource_idx].name);
        return;
    }
    resources_enter_stop_failed_state(resource_idx, epoch + 1, "service start was not confirmed and rollback stop could not be started", epoll_fd);
}

static void resources_finish_backend_stop(int resource_idx, bool handoff, int handoff_source, uint32_t handoff_seq, uint64_t epoch, uint64_t lease_id, bool post_hook, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    if (handoff)
    {
        res->owner_node = -1;
        res->owner_instance_id = 0;
        res->state = LCS_RES_STOPPED;
        res->lease_id = 0;
        res->lease_deadline_ms = 0;
        res->renew_after_ms = 0;
        res->conflict_reason[0] = '\0';
        res->next_activation_attempt_ms = lcs_now_ms() + lcs_jittered_delay_ms(g_state.cfg.lease_ms);
        lease_cancel_operations(resource_idx);
        if (post_hook)
            resources_start_hook(resource_idx, LCS_HOOK_POST_STOP, epoch, lease_id);
        if (lease_complete_owner_release(resource_idx, g_state.self_index, epoch, lease_id, handoff_source, handoff_seq, epoll_fd) < 0)
            (void)peer_queue_simple_resp(epoll_fd, handoff_source, handoff_seq, LCS_MSG_OWNER_RELEASE_RESP, -1, "release quorum operation could not be started");
        return;
    }

    bool repaired = res->cleanup_attempts > 0;
    lease_release_majority(resource_idx, g_state.self_index, epoch, lease_id, epoll_fd);
    resources_clear_local_lease(res, resources_next_epoch(epoch));
    res->cleanup_result = 0; res->cleanup_attempts = 0;
    if (repaired)
    {
        lcs_log_info("resource %s is stopped after an earlier failure", g_state.cfg.resources[resource_idx].name);
        peer_broadcast_state_sync(epoll_fd); /* The others still refuse to start it. */
    }
    if (res->activation_result) resources_activation_failed(resource_idx, res->activation_result, epoll_fd);
    if (post_hook)
        resources_start_hook(resource_idx, LCS_HOOK_POST_STOP, resources_next_epoch(epoch), lease_id);
}

static bool resources_activation_lease_current(const resource_runtime_t *res, uint64_t epoch, uint64_t lease_id, uint64_t now)
{
    return !resource_config_is_fenced((int)(res - g_state.resources)) &&
           res->owner_node == g_state.self_index &&
           res->owner_instance_id == g_state.instance_id &&
           res->state == LCS_RES_STARTING &&
           res->epoch == epoch &&
           res->lease_id == lease_id &&
           res->lease_deadline_ms > now &&
           cluster_has_quorum();
}

/* The host may have stalled meanwhile, and another one may run the resource. */
static void resources_activation_lease_lost(int resource_idx, uint64_t epoch, uint64_t lease_id, int epoll_fd)
{
    resource_runtime_t *res = &g_state.resources[resource_idx];
    if (res->owner_node != g_state.self_index || res->owner_instance_id != g_state.instance_id || res->epoch != epoch || res->lease_id != lease_id)
        return;
    res->start_error = "the lease was lost";
    lcs_log_warn("not starting resource %s because its activation lease is no longer valid", g_state.cfg.resources[resource_idx].name);
    lease_release_majority(resource_idx, g_state.self_index, epoch, lease_id, epoll_fd);
    resources_clear_local_lease(res, epoch);
    res->next_activation_attempt_ms = lcs_now_ms() + lcs_jittered_delay_ms(g_state.cfg.lease_ms);
}

void resources_process_vip_operations(int epoll_fd)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->vip_probe.pid <= 0)
            continue;

        uint64_t now = lcs_now_ms();
        bool timed_out = res->vip_probe.deadline_ms &&
                         now >= res->vip_probe.deadline_ms;
        int result = -1;
        int collect_rc = lcs_vip_probe_collect(res->vip_probe.pid, &result);
        if (collect_rc == 0)
        {
            if (timed_out && !res->vip_probe.kill_sent)
            {
                lcs_log_warn("asynchronous VIP conflict probe timed out resource=%s pid=%ld; requesting cancellation", g_state.cfg.resources[i].name, (long)res->vip_probe.pid);
                lcs_vip_probe_cancel(res->vip_probe.pid);
                res->vip_probe.kill_sent = true;
                res->vip_probe.deadline_ms = 0;
            }
            continue;
        }

        uint64_t epoch = res->vip_probe.epoch;
        uint64_t lease_id = res->vip_probe.lease_id;
        bool discard = res->vip_probe.discard_result;
        bool killed = res->vip_probe.kill_sent;
        if (collect_rc < 0)
        {
            lcs_log_warn("failed to collect VIP conflict probe resource=%s pid=%ld", g_state.cfg.resources[i].name, (long)res->vip_probe.pid);
            result = -1;
        } else if (timed_out || killed)
        {
            result = -1;
        }
        resources_clear_vip_probe(res);
        if (discard)
            continue;

        now = lcs_now_ms();
        bool still_current = resources_activation_lease_current(res, epoch, lease_id, now);
        if (!still_current)
        {
            resources_activation_lease_lost((int)i, epoch, lease_id, epoll_fd);
            continue;
        }
        if (result > 0)
        {
            lease_release_majority((int)i, g_state.self_index, epoch, lease_id, epoll_fd);
            resources_enter_conflict_state((int)i, epoch + 1, "VIP answered conflict probe before activation");
            peer_broadcast_state_sync(epoll_fd);
            continue;
        }
        if (result < 0)
        {
            res->start_error = "the address could not be checked for conflicts";
            lcs_log_warn("auto-place failed VIP %s: conflict probe failed", g_state.cfg.resources[i].name);
            lease_release_majority((int)i, g_state.self_index, epoch, lease_id, epoll_fd);
            resources_clear_local_lease(res, epoch);
            resources_activation_failed((int)i, result, epoll_fd);
            continue;
        }

        res->vip.epoch = epoch;
        res->vip.lease_id = lease_id;
        if (resources_start_vip_operation((int)i, LCS_VIP_OP_ADD) != 0)
        {
            res->start_error = "the address could not be added";
            lcs_log_warn("auto-place failed VIP %s: failed to start asynchronous address add", g_state.cfg.resources[i].name);
            lease_release_majority((int)i, g_state.self_index, epoch, lease_id, epoll_fd);
            resources_clear_local_lease(res, epoch);
            res->next_activation_attempt_ms = lcs_now_ms() + lcs_jittered_delay_ms(g_state.cfg.lease_ms);
            continue;
        }
    }

    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->vip.pid <= 0 || res->vip.op == LCS_VIP_OP_NONE)
            continue;

        uint64_t now = lcs_now_ms();
        bool timed_out = res->vip.deadline_ms &&
                         now >= res->vip.deadline_ms;
        int result = -1;
        int collect_rc = lcs_vip_operation_collect(res->vip.pid, &result);
        if (collect_rc == 0)
        {
            if (timed_out && !res->vip.kill_sent)
            {
                lcs_log_warn("asynchronous VIP operation timed out resource=%s op=%u pid=%ld; requesting cancellation",
                             g_state.cfg.resources[i].name,
                             (unsigned)res->vip.op, (long)res->vip.pid);
                lcs_vip_operation_cancel(res->vip.pid);
                res->vip.kill_sent = true;
                res->vip.deadline_ms = 0;
            }
            continue;
        }
        if (collect_rc < 0)
        {
            lcs_log_warn("failed to collect VIP worker resource=%s pid=%ld",
                         g_state.cfg.resources[i].name,
                         (long)res->vip.pid);
            result = -1;
        } else if (timed_out || res->vip.kill_sent)
        {
            result = -1;
        }

        resource_vip_op_type_t type = res->vip.op;
        if (type == LCS_VIP_OP_CANCELLING)
        {
            resource_vip_op_type_t next_type = res->vip.next_op;
            bool handoff = res->vip.handoff;
            int handoff_source = res->vip.handoff_source_node;
            uint32_t handoff_seq = res->vip.handoff_response_seq;
            uint64_t replacement_epoch = res->vip.replacement.epoch;
            res->vip.pid = 0;
            res->vip.op = LCS_VIP_OP_NONE;
            res->vip.next_op = LCS_VIP_OP_NONE;
            res->vip.deadline_ms = 0;
            res->vip.kill_sent = false;
            if (next_type == LCS_VIP_OP_NONE)
            {
                resources_clear_vip_operation(res);
                continue;
            }
            if (resources_start_vip_operation((int)i, next_type) == 0)
                continue;

            resources_enter_stop_failed_state(
                (int)i,
                next_type == LCS_VIP_OP_STATE_REPLACE ?
                replacement_epoch + 1 : res->vip.epoch + 1,
                next_type == LCS_VIP_OP_STATE_REPLACE ?
                "failed to start asynchronous VIP removal while replacing local ownership" :
                "failed to start asynchronous VIP removal after cancelling superseded operation",
                epoll_fd);
            if (handoff)
                (void)peer_queue_simple_resp(epoll_fd, handoff_source,
                                             handoff_seq,
                                             LCS_MSG_OWNER_RELEASE_RESP, -1,
                                             "owner could not start VIP removal");
            continue;
        }

        uint64_t epoch = res->vip.epoch;
        uint64_t lease_id = res->vip.lease_id;
        bool post_hook = res->vip.stop_post_hook;
        bool handoff = res->vip.handoff;
        int handoff_source = res->vip.handoff_source_node;
        uint32_t handoff_seq = res->vip.handoff_response_seq;
        resource_replacement_runtime_t replacement = res->vip.replacement;
        resources_clear_vip_operation(res);

        if (type == LCS_VIP_OP_STARTUP_CLEANUP)
        {
            (void)resources_finish_startup_cleanup((int)i, result);
            continue;
        }
        if (type == LCS_VIP_OP_ANNOUNCE)
        {
            if (result != 0)
                lcs_log_warn("VIP announcement failed for resource %s",
                             g_state.cfg.resources[i].name);
            continue;
        }
        if (type == LCS_VIP_OP_REPAIR)
        {
            if (res->state != LCS_RES_ACTIVE)
                continue;
            if (result == 0)
                (void)resources_start_vip_operation((int)i, LCS_VIP_OP_ANNOUNCE);
            else
            {
                lcs_log_warn("the address of resource %s could not be added again; stopping it for failover", g_state.cfg.resources[i].name);
                res->failover_pending = true;
                res->activation_result = LCS_BACKEND_RETRY; /* Another host is better now. */
                resources_release_local_internal((int)i, epoll_fd, true);
                peer_broadcast_state_sync(epoll_fd);
            }
            continue;
        }
        if (type == LCS_VIP_OP_ADD)
        {
            bool still_current = result == 0 &&
                                 resources_activation_lease_current(
                                     res, epoch, lease_id, lcs_now_ms());
            if (still_current)
            {
                resources_mark_local_active((int)i, epoch, lease_id,
                                            epoll_fd);
                continue;
            }
            res->activation_result = result ? result : LCS_BACKEND_RETRY;
            res->start_error = result ? "the address could not be added" : "the lease was lost";
            lcs_log_warn("VIP %s add was not confirmed under a current lease; removing it before releasing ownership",
                         g_state.cfg.resources[i].name);
            if (resources_begin_vip_stop((int)i,
                                         LCS_VIP_OP_ROLLBACK_STOP,
                                         epoch, lease_id, false) == 0)
                continue;
            resources_enter_stop_failed_state(
                (int)i, epoch + 1,
                "VIP add was not confirmed and rollback removal could not be started",
                epoll_fd);
            continue;
        }
        if (type == LCS_VIP_OP_STATE_REPLACE)
        {
            if (result != 0)
            {
                resources_enter_stop_failed_state(
                    (int)i, replacement.epoch + 1,
                    "VIP removal failed while replacing local ownership",
                    epoll_fd);
                continue;
            }
            res->owner_node = replacement.owner_node;
            res->owner_instance_id = replacement.owner_instance_id;
            res->state = replacement.state;
            res->epoch = replacement.epoch;
            res->lease_id = replacement.lease_id;
            res->lease_deadline_ms = replacement.deadline_ms;
            res->renew_after_ms = 0;
            snprintf(res->conflict_reason, sizeof(res->conflict_reason),
                     "%s", replacement.reason);
            peer_broadcast_state_sync(epoll_fd);
            continue;
        }
        if (result != 0)
        {
            res->cleanup_result = result;
            resources_enter_stop_failed_state(
                (int)i, epoch + 1,
                type == LCS_VIP_OP_ROLLBACK_STOP ?
                "VIP add was not confirmed and rollback removal failed" :
                "local resource stop failed; VIP address may still be present",
                epoll_fd);
            if (handoff)
                (void)peer_queue_simple_resp(epoll_fd, handoff_source,
                                             handoff_seq,
                                             LCS_MSG_OWNER_RELEASE_RESP, -1,
                                             "owner could not confirm VIP removal");
            continue;
        }
        resources_finish_backend_stop((int)i, handoff, handoff_source,
                                      handoff_seq, epoch, lease_id,
                                      post_hook, epoll_fd);
    }
}

/* Another host may start the resource once its lease ended. While others wait
 * for this host, as during a configuration change, systemd has all the time. */
static bool resources_lease_lost(int resource_idx, uint64_t now)
{
    const resource_runtime_t *res = &g_state.resources[resource_idx];
    if (!resource_locally_owned_running(resource_idx))
        return false;
    if (resource_config_is_fenced(resource_idx) &&
        !g_state.config_coordinator.failed &&
        (g_state.config_application_remapping ? g_state.config_freeze_draining : cluster_has_quorum()))
        return false;
    return res->lease_deadline_ms ? now >= res->lease_deadline_ms : !cluster_has_quorum();
}

static void resources_kill_services(uint64_t now)
{
    static pid_t workers[LCS_MAX_RESOURCES];
    for (size_t i = 0; i < LCS_MAX_RESOURCES; i++)
    {
        int result;
        if (workers[i] > 0 && lcs_systemd_service_collect(workers[i], &result) != 0)
            workers[i] = 0;
        if (workers[i] > 0 || i >= g_state.cfg.resource_count || !g_state.cfg.resources[i].force_kill ||
            now < g_state.resources[i].service.next_kill_ms || !resources_lease_lost((int)i, now))
            continue;
        g_state.resources[i].service.next_kill_ms = now + 500u;
        lcs_log_warn("service %s still runs although its lease ended; killing unit %s as configured",
                     g_state.cfg.resources[i].name, g_state.cfg.resources[i].systemd_unit);
        if (lcs_systemd_service_kill_async(&g_state.cfg.resources[i], &workers[i]) != 0)
            workers[i] = 0;
    }
}

void resources_process_service_operations(int epoll_fd)
{
    uint64_t now = lcs_now_ms();
    resources_kill_services(now);
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->service.pid <= 0 || res->service.op == LCS_SERVICE_OP_NONE)
            continue;

        bool timed_out = res->service.deadline_ms && now >= res->service.deadline_ms;
        int result = -1;
        int collect_rc = lcs_systemd_service_collect(res->service.pid, &result);
        if (collect_rc == 0)
        {
            if (timed_out && !res->service.kill_sent)
            {
                lcs_log_warn("asynchronous systemd operation timed out resource=%s op=%u pid=%ld; requesting cancellation",
                             g_state.cfg.resources[i].name,
                             (unsigned)res->service.op,
                             (long)res->service.pid);
                lcs_systemd_service_cancel(res->service.pid);
                res->service.kill_sent = true;
                res->service.deadline_ms = 0;
            }
            continue;
        }
        if (collect_rc < 0)
        {
            lcs_log_warn("failed to collect systemd worker resource=%s pid=%ld", g_state.cfg.resources[i].name, (long)res->service.pid);
            result = -1;
        } else if (timed_out || res->service.kill_sent)
        {
            result = -1;
        }

        resource_service_op_type_t type = res->service.op;
        if (type == LCS_SERVICE_OP_CANCELLING)
        {
            resource_service_op_type_t next_type = res->service.next_op;
            bool handoff = res->service.handoff;
            int handoff_source = res->service.handoff_source_node;
            uint32_t handoff_seq = res->service.handoff_response_seq;
            uint64_t replacement_epoch = res->service.replacement.epoch;
            res->service.pid = 0;
            res->service.op = LCS_SERVICE_OP_NONE;
            res->service.next_op = LCS_SERVICE_OP_NONE;
            res->service.deadline_ms = 0;
            res->service.kill_sent = false;
            if (next_type == LCS_SERVICE_OP_NONE)
            {
                resources_clear_service_operation(res);
                continue;
            }
            if (resources_start_service_operation((int)i, next_type) == 0)
                continue;

            resources_enter_stop_failed_state(
                (int)i,
                next_type == LCS_SERVICE_OP_STATE_REPLACE ?
                replacement_epoch + 1 : res->service.epoch + 1,
                next_type == LCS_SERVICE_OP_STATE_REPLACE ?
                "failed to start asynchronous systemd stop while replacing local ownership" :
                "failed to start asynchronous systemd stop after cancelling superseded operation",
                epoll_fd);
            if (handoff)
                (void)peer_queue_simple_resp(epoll_fd, handoff_source, handoff_seq, LCS_MSG_OWNER_RELEASE_RESP, -1, "owner could not start service stop");

            continue;
        }

        uint64_t epoch = res->service.epoch;
        uint64_t lease_id = res->service.lease_id;
        bool post_hook = res->service.stop_post_hook;
        bool handoff = res->service.handoff;
        int handoff_source = res->service.handoff_source_node;
        uint32_t handoff_seq = res->service.handoff_response_seq;
        resources_clear_service_operation(res);

        if (type == LCS_SERVICE_OP_STARTUP_CLEANUP)
        {
            (void)resources_finish_startup_cleanup((int)i, result);
            continue;
        }
        if (type == LCS_SERVICE_OP_HEALTH)
        {
            res->service.next_health_ms = now + 1000u;
            if (result == 1)
                continue;
            if (result < 0)
            {
                lcs_log_warn("owned service %s health check failed; keeping lease for retry", g_state.cfg.resources[i].name);
                continue;
            }
            if (res->owner_node == g_state.self_index && res->owner_instance_id == g_state.instance_id && res->state == LCS_RES_ACTIVE)
            {
                /* It may be restarting, so stop it before another host may start it. */
                lcs_log_warn("owned service %s is no longer active; stopping it for failover", g_state.cfg.resources[i].name);
                res->failover_pending = true;
                resources_release_local_internal((int)i, epoll_fd, true);
                peer_broadcast_state_sync(epoll_fd);
            }
            continue;
        }
        if (type == LCS_SERVICE_OP_START)
        {
            bool still_current = !resource_config_is_fenced((int)i) && res->owner_node == g_state.self_index &&
                                 res->owner_instance_id == g_state.instance_id &&
                                 res->state == LCS_RES_STARTING &&
                                 res->epoch == epoch &&
                                 res->lease_id == lease_id &&
                                 res->lease_deadline_ms > now &&
                                 cluster_has_quorum();
            if (result == 0 && still_current)
                resources_mark_local_active((int)i, epoch, lease_id, epoll_fd);
            else
            {
                res->activation_result = result ? result : LCS_BACKEND_RETRY;
                res->start_error = result ? "systemd did not start the unit" : "the lease was lost";
                resources_start_activation_rollback((int)i, epoch, lease_id, epoll_fd);
            }
            continue;
        }
        if (type == LCS_SERVICE_OP_STATE_REPLACE)
        {
            if (result != 0)
            {
                resources_enter_stop_failed_state((int)i,
                                                  res->service.replacement.epoch + 1,
                                                  "systemd service stop failed while replacing local ownership",
                                                  epoll_fd);
                continue;
            }
            res->owner_node = res->service.replacement.owner_node;
            res->owner_instance_id = res->service.replacement.owner_instance_id;
            res->state = res->service.replacement.state;
            res->epoch = res->service.replacement.epoch;
            res->lease_id = res->service.replacement.lease_id;
            res->lease_deadline_ms = res->service.replacement.deadline_ms;
            res->renew_after_ms = 0;
            snprintf(res->conflict_reason, sizeof(res->conflict_reason), "%s", res->service.replacement.reason);
            peer_broadcast_state_sync(epoll_fd);
            continue;
        }
        if (result != 0)
        {
            res->cleanup_result = result;
            resources_enter_stop_failed_state((int)i, epoch + 1,
                                             type == LCS_SERVICE_OP_ROLLBACK_STOP ?
                                             "service start was not confirmed and rollback stop failed" :
                                             "asynchronous systemd service stop failed; service may still be running",
                                             epoll_fd);
            if (handoff)
                (void)peer_queue_simple_resp(epoll_fd, handoff_source, handoff_seq, LCS_MSG_OWNER_RELEASE_RESP, -1, "owner could not confirm service stop");
            continue;
        }
        resources_finish_backend_stop((int)i, handoff, handoff_source, handoff_seq, epoch, lease_id, post_hook, epoll_fd);
    }
}

/* One worker looks at all VIPs of this host. Leases identify them, because a
 * configuration change may move resources to other slots meanwhile. */
static struct
{
    pid_t pid;
    uint64_t deadline_ms, next_ms;
    size_t count;
    uint64_t leases[LCS_MAX_RESOURCES];
    uint32_t *missing;
} g_vip_check;

static bool vip_checkable(int resource_idx)
{
    const resource_runtime_t *res = &g_state.resources[resource_idx];
    return g_state.cfg.resources[resource_idx].type == LCS_RESOURCE_VIP && res->state == LCS_RES_ACTIVE &&
        res->owner_node == g_state.self_index && res->owner_instance_id == g_state.instance_id &&
        res->vip.op == LCS_VIP_OP_NONE && !resource_config_is_fenced(resource_idx);
}

static void resources_repair_vip(uint64_t lease_id, uint64_t now)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->lease_id != lease_id || !vip_checkable((int)i))
            continue;
        if (!res->last_failure_log_ms || now - res->last_failure_log_ms >= 60000)
        {
            lcs_log_warn("address %s of resource %s was removed by something else; adding it again",
                         g_state.cfg.resources[i].address, g_state.cfg.resources[i].name);
            res->last_failure_log_ms = now;
        }
        res->vip.epoch = res->epoch;
        res->vip.lease_id = lease_id;
        (void)resources_start_vip_operation((int)i, LCS_VIP_OP_REPAIR);
    }
}

void resources_check_vips(void)
{
    uint64_t now = lcs_now_ms();
    if (g_vip_check.pid > 0)
    {
        int result = -1, done = lcs_vip_operation_collect(g_vip_check.pid, &result);
        if (done == 0)
        {
            if (g_vip_check.deadline_ms && now >= g_vip_check.deadline_ms)
            {
                lcs_vip_operation_cancel(g_vip_check.pid);
                g_vip_check.deadline_ms = 0;
            }
            return;
        }
        g_vip_check.pid = 0;
        for (size_t i = 0; done > 0 && result == 0 && i < g_vip_check.count; i++)
            if (*g_vip_check.missing & (UINT32_C(1) << i))
                resources_repair_vip(g_vip_check.leases[i], now);
        return;
    }
    if (now < g_vip_check.next_ms || lcs_vip_dry_run_enabled())
        return;
    g_vip_check.next_ms = now + 1000u;
    const lcs_resource_config_t *vips[LCS_MAX_RESOURCES];
    g_vip_check.count = 0;
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
        if (vip_checkable((int)i))
        {
            g_vip_check.leases[g_vip_check.count] = g_state.resources[i].lease_id;
            vips[g_vip_check.count++] = &g_state.cfg.resources[i];
        }
    if (!g_vip_check.count)
        return;
    if (!g_vip_check.missing)
    {
        void *shared = mmap(NULL, sizeof(*g_vip_check.missing), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (shared == MAP_FAILED)
            return;
        g_vip_check.missing = shared;
    }
    if (lcs_vip_check_async(vips, g_vip_check.count, g_vip_check.missing, &g_vip_check.pid) == 0)
        g_vip_check.deadline_ms = now + 5000u;
}

int resources_set_disabled(int resource_idx, bool disabled, int epoll_fd, char *message, size_t message_len)
{
    if (resource_idx < 0 || (size_t)resource_idx >= g_state.cfg.resource_count)
    {
        snprintf(message, message_len, "unknown resource");
        return -1;
    }

    if (!disabled && g_state.cfg.resources[resource_idx].configured_disabled)
    { snprintf(message, message_len, "resource is persistently disabled; use resource enable"); return -1; }
    if (!disabled && resource_config_is_fenced(resource_idx))
    {
        snprintf(message, message_len, "resource definition is being reconciled; start is temporarily fenced");
        return -1;
    }
    resource_runtime_t *res = &g_state.resources[resource_idx];
    bool retry_stop_failed = disabled &&
                             res->disabled &&
                             res->owner_node == g_state.self_index &&
                             res->owner_instance_id == g_state.instance_id &&
                             res->state == LCS_RES_STOP_FAILED;
    if (!disabled && res->state == LCS_RES_STOP_FAILED)
    {
        snprintf(message, message_len, "resource stop failed; retry stop or fence node before starting");
        return -1;
    }
    if (res->disabled == disabled && !retry_stop_failed && !res->start_failed && !res->start_trouble_until_ms)
    {
        snprintf(message, message_len, "resource already %s", disabled ? "stopped" : "started");
        return 0;
    }

    uint64_t now = lcs_now_ms();
    if (!disabled) { res->start_failed = false; res->activation_result = 0; res->activation_attempts = 0; res->start_trouble_until_ms = 0; }
    else { res->cleanup_result = LCS_BACKEND_RETRY; res->cleanup_attempts = 0; res->next_cleanup_attempt_ms = 0; }
    res->disabled = disabled;
    res->disabled_generation = now > res->disabled_generation ?
                               now : res->disabled_generation + 1;
    res->next_activation_attempt_ms = 0;
    if (disabled)
    {
        lcs_log_info("%s resource %s", retry_stop_failed ? "admin retrying stop for" : "admin stopped", g_state.cfg.resources[resource_idx].name);
        if (res->startup_cleanup_failed)
        {
            if (res->service.pid <= 0 && res->vip.pid <= 0)
                (void)resources_try_startup_cleanup(resource_idx);
        }
        else if (res->owner_node == g_state.self_index &&
            res->owner_instance_id == g_state.instance_id &&
            (res->state == LCS_RES_ACTIVE ||
             res->state == LCS_RES_STARTING ||
             res->state == LCS_RES_STOPPING ||
             res->state == LCS_RES_STOP_FAILED))
            resources_release_local(resource_idx, epoll_fd);
        snprintf(message, message_len, "%s", retry_stop_failed ? "resource stop retry requested" : "resource stop requested");
    } else
    {
        lcs_log_info("admin started resource %s", g_state.cfg.resources[resource_idx].name);
        snprintf(message, message_len, "resource start requested");
    }
    peer_broadcast_state_sync(epoll_fd);
    return 0;
}

void resources_retry_failed_stops(int epoll_fd)
{
    uint64_t now = lcs_now_ms();
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->state != LCS_RES_STOP_FAILED || res->startup_cleanup_failed ||
            !lcs_backend_retryable(res->cleanup_result) || res->owner_node != g_state.self_index ||
            res->owner_instance_id != g_state.instance_id || res->vip.pid > 0 || res->service.pid > 0 || res->hook.pid > 0 ||
            now < res->next_cleanup_attempt_ms) continue;
        resources_release_local_internal((int)i, epoll_fd, false);
    }
}

void resources_auto_place(int epoll_fd)
{
    uint64_t now = lcs_now_ms();
    if (g_state.started_ms && now - g_state.started_ms < LCS_STARTUP_AUTOPLACE_DELAY_MS)
    {
        lcs_log_debug4("auto-place skip: startup settle delay");
        return;
    }
    if (!cluster_has_quorum())
    {
        lcs_log_debug4("auto-place skip: quorum is not available (%u votes, need %u)", g_state.votes_seen, g_state.quorum_needed);
        return;
    }
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->disabled || res->start_failed || g_state.cfg.resources[i].configured_disabled)
        {
            lcs_log_debug4("auto-place skip resource %s: resource is administratively stopped", g_state.cfg.resources[i].name);
            continue;
        }
        if (res->owner_node >= 0)
        {
            lcs_log_debug4("auto-place skip resource %s: owner is %s state=%u epoch=%llu",
                           g_state.cfg.resources[i].name,
                           cluster_node_name_or_none(res->owner_node),
                           (unsigned)res->state,
                           (unsigned long long)res->epoch);
            continue;
        }
        if (res->state == LCS_RES_CONFLICT || res->state == LCS_RES_STOP_FAILED)
        {
            lcs_log_debug4("auto-place skip resource %s: resource is in %s state epoch=%llu",
                           g_state.cfg.resources[i].name, lcs_resource_state_name(res->state),
                           (unsigned long long)res->epoch);
            continue;
        }
        if (move_brings_here((int)i))
            continue;
        if (lease_operation_active((int)i))
        {
            lcs_log_debug4("auto-place skip resource %s: lease operation already pending", g_state.cfg.resources[i].name);
            continue;
        }
        int target = group_auto_place_target((int)i);
        if (target < 0)
        {
            lcs_log_debug4("auto-place skip resource %s: group policy has no valid target", g_state.cfg.resources[i].name);
            continue;
        }
        if (target != g_state.self_index)
        {
            lcs_log_debug4("auto-place skip resource %s: selected full-member is %s, self is %s",
                           g_state.cfg.resources[i].name,
                           cluster_node_name_or_none(target),
                           g_state.cfg.nodes[g_state.self_index].name);
            continue;
        }
        uint64_t next_epoch = lease_next_epoch((int)i);
        if (!next_epoch)
            continue;
        lcs_log_debug2("auto-place try resource %s on %s current_epoch=%llu next_epoch=%llu",
                       g_state.cfg.resources[i].name,
                       g_state.cfg.nodes[g_state.self_index].name,
                       (unsigned long long)res->epoch,
                       (unsigned long long)next_epoch);
        resources_activate_local((int)i, next_epoch, epoll_fd);
    }
}

void resources_home_rebalance(int epoll_fd)
{
    if (!cluster_has_quorum() || move_any_active())
        return;

    int coordinator = cluster_first_online_full_member();
    if (coordinator != g_state.self_index)
        return;

    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const lcs_resource_config_t *resource = &g_state.cfg.resources[i];
        resource_runtime_t *res = &g_state.resources[i];
        if (resource->home_node_idx < 0 ||
            (res->disabled || g_state.cfg.resources[i].configured_disabled) ||
            res->home_blocked ||
            res->state != LCS_RES_ACTIVE ||
            res->owner_node < 0 ||
            res->owner_node == resource->home_node_idx ||
            !group_node_can_start((int)i, resource->home_node_idx) ||
            lease_operation_active((int)i) ||
            move_active_for_resource((int)i))
            continue;

        if (move_start_internal(epoll_fd, (int)i, resource->home_node_idx, "home-node rebalance") != 0 || move_any_active())
            return;
    }
}

void resources_maintain_owned_leases(int epoll_fd)
{
    uint64_t now = lcs_now_ms();
    if (lcs_config_live_maintain_leases(epoll_fd))
        return;
    if (!cluster_has_quorum())
    {
        if (cluster_quorum_returns())
        {
            for (size_t i = 0; i < g_state.cfg.resource_count; i++)
            {
                resource_runtime_t *res = &g_state.resources[i];
                if (!resource_locally_owned_running((int)i) || res->state == LCS_RES_STOP_FAILED ||
                    (res->lease_deadline_ms && now < res->lease_deadline_ms))
                    continue;
                if (log_once(res, LOGGED_EXPIRED))
                    lcs_log_warn("dropping resource %s because local lease expired", g_state.cfg.resources[i].name);
                resources_release_local_internal((int)i, epoll_fd, false);
            }
            return;
        }
        if (g_state.had_quorum && !g_state.no_quorum_state_cleared)
            resources_clear_volatile_state_after_quorum_loss(epoll_fd);
        else if (g_state.had_quorum)
        {
            /* The first pass can only start asynchronous dependent stops.
             * Keep progressing their parents after the volatile-state reset;
             * otherwise those VIPs can remain active indefinitely without quorum.
             * Failed stops retain ownership and use the backend retry path. */
            for (size_t i = 0; i < g_state.cfg.resource_count; i++)
            {
                const resource_runtime_t *res = &g_state.resources[i];
                if (res->owner_node == g_state.self_index &&
                    res->owner_instance_id == g_state.instance_id &&
                    res->state != LCS_RES_STOP_FAILED)
                    resources_release_local_internal((int)i, epoll_fd, false);
            }
        }
        return;
    }

    g_state.had_quorum = true;
    g_state.no_quorum_state_cleared = false;

    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        bool stopping = res->state == LCS_RES_STOPPING && (res->hook.pid > 0 || res->vip.pid > 0 || res->service.pid > 0);
        if ((res->disabled || g_state.cfg.resources[i].configured_disabled) && !stopping &&
            res->owner_node == g_state.self_index &&
            res->owner_instance_id == g_state.instance_id &&
            (res->state == LCS_RES_ACTIVE ||
             res->state == LCS_RES_STARTING ||
             res->state == LCS_RES_STOPPING))
        {
            if (log_once(res, LOGGED_DISABLED))
                lcs_log_info("releasing administratively stopped resource %s", g_state.cfg.resources[i].name);
            resources_release_local((int)i, epoll_fd);
        }
        if (res->owner_node != g_state.self_index ||
            res->owner_instance_id != g_state.instance_id ||
            (res->state != LCS_RES_ACTIVE &&
             res->state != LCS_RES_STARTING &&
             res->state != LCS_RES_STOPPING))
            continue;
        if (res->lease_deadline_ms && now >= res->lease_deadline_ms)
        {
            if (log_once(res, LOGGED_EXPIRED))
                lcs_log_warn("dropping resource %s because local lease expired", g_state.cfg.resources[i].name);
            resources_release_local_internal((int)i, epoll_fd, false);
            continue;
        }
        if (resource_config_is_fenced((int)i))
            continue; /* The adapter drains it with old hooks; never renew it. */
        if (g_state.cfg.resources[i].type == LCS_RESOURCE_SERVICE)
        {
            if (res->state == LCS_RES_ACTIVE &&
                res->service.op == LCS_SERVICE_OP_NONE &&
                (!res->service.next_health_ms ||
                 now >= res->service.next_health_ms))
            {
                if (resources_start_service_operation((int)i,
                                                      LCS_SERVICE_OP_HEALTH) != 0)
                    res->service.next_health_ms = now + 1000u;
            }
        }
        if (res->renew_after_ms && now < res->renew_after_ms)
            continue;
            
        if (lease_operation_active((int)i))
        {
            lcs_log_debug3("renew resource %s skipped: lease operation already pending", g_state.cfg.resources[i].name);
            continue;
        }
        if (lease_start_renew((int)i, epoll_fd) != 0)
        {
            if (now + lease_renew_ms() >= res->lease_deadline_ms)
            {
                if (log_once(res, LOGGED_NOT_RENEWED))
                    lcs_log_warn("dropping resource %s because lease renewal could not start", g_state.cfg.resources[i].name);
                resources_release_local_internal((int)i, epoll_fd, false);
            } else
            {
                res->renew_after_ms = now + lease_renew_ms();
            }
        }
    }
}

void resources_process_hooks(int epoll_fd)
{
    uint64_t now = lcs_now_ms();
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        resource_runtime_t *res = &g_state.resources[i];
        if (res->hook.pid <= 0)
            continue;

        int status = 0;
        pid_t rc;
        do
        {
            rc = waitpid(res->hook.pid, &status, WNOHANG);
        } while (rc < 0 && errno == EINTR);
        bool done = rc == res->hook.pid || rc < 0;
        bool ok = done && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (!done && res->hook.deadline_ms && now >= res->hook.deadline_ms)
        {
            lcs_log_warn("%s hook for resource %s timed out; killing pid=%ld",
                         resources_hook_name(res->hook.type), g_state.cfg.resources[i].name,
                         (long)res->hook.pid);
            if (kill(-res->hook.pid, SIGKILL) != 0)
                (void)kill(res->hook.pid, SIGKILL);
            res->hook.deadline_ms = 0;
            res->hook.kill_sent = true;
            continue;
        }
        if (!done)
            continue;
        if (rc < 0)
        {
            lcs_log_warn("%s hook for resource %s waitpid failed: %s",
                         resources_hook_name(res->hook.type), g_state.cfg.resources[i].name,
                         strerror(errno));
            ok = false;
        }

        resource_hook_type_t type = res->hook.type;
        uint64_t hook_epoch = res->hook.epoch;
        uint64_t hook_lease_id = res->hook.lease_id;
        bool discard = res->hook.discard_result;
        resource_hook_type_t next_type = res->hook.next_type;
        uint64_t next_epoch = res->hook.next_epoch;
        uint64_t next_lease_id = res->hook.next_lease_id;
        lcs_log_info("%s hook for resource %s completed status=%s", resources_hook_name(type), g_state.cfg.resources[i].name, ok ? "ok" : "failed");
        resources_clear_hook(res);

        if (next_type != LCS_HOOK_NONE)
        {
            if (resources_start_hook((int)i, next_type, next_epoch,
                                     next_lease_id) != 0)
                lcs_log_warn("failed to start queued %s hook for resource %s",
                             resources_hook_name(next_type),
                             g_state.cfg.resources[i].name);
            if (res->hook.pid <= 0 && next_type == LCS_HOOK_PRE_STOP && !res->handoff_pending)
                resources_release_local_internal((int)i, epoll_fd, false);
            continue;
        }
        if (discard)
            continue;

        if (type == LCS_HOOK_PRE_START)
        {
            bool still_current = res->owner_node == g_state.self_index &&
                                 res->owner_instance_id == g_state.instance_id &&
                                 res->state == LCS_RES_STARTING &&
                                 res->epoch == hook_epoch &&
                                 res->lease_id == hook_lease_id;
            if (!ok || !still_current)
            {
                lcs_log_warn("aborting resource %s activation after pre-start hook status=%s current=%s",
                             g_state.cfg.resources[i].name, ok ? "ok" : "failed",
                             still_current ? "true" : "false");
                if (still_current)
                {
                    res->start_error = "the pre_start hook failed";
                    lease_release_majority((int)i, g_state.self_index, hook_epoch, hook_lease_id, epoll_fd);
                    resources_clear_local_lease(res, hook_epoch);
                    resources_activation_failed((int)i, rc > 0 && WIFEXITED(status) && WEXITSTATUS(status) != 75 ?
                        LCS_BACKEND_PERMANENT_INACTIVE : LCS_BACKEND_RETRY_INACTIVE, epoll_fd);
                }
                continue;
            }
            if (!resources_activation_lease_current(res, hook_epoch, hook_lease_id, lcs_now_ms()))
            {
                resources_activation_lease_lost((int)i, hook_epoch, hook_lease_id, epoll_fd);
                continue;
            }
            resources_complete_local_activation((int)i, hook_epoch, hook_lease_id, epoll_fd);
        } else if (type == LCS_HOOK_PRE_STOP)
        {
            if (!resource_locally_owned_running((int)i) || res->state != LCS_RES_STOPPING ||
                res->epoch != hook_epoch || res->lease_id != hook_lease_id)
                continue; /* It belongs to an earlier activation. */
            if (!ok)
            {
                lcs_log_warn("pre-stop hook for resource %s failed; stopping VIP anyway", g_state.cfg.resources[i].name);
            }
            if (res->handoff_pending)
                continue; /* resources_progress_handoffs() stops it. */
            resources_release_local_internal((int)i, epoll_fd, false);
            if (res->service.pid > 0 &&
                (res->service.op == LCS_SERVICE_OP_STOP ||
                 (res->service.op == LCS_SERVICE_OP_CANCELLING &&
                  res->service.next_op == LCS_SERVICE_OP_STOP)))
                res->service.stop_post_hook = true;
            else if (res->vip.pid > 0 &&
                     (res->vip.op == LCS_VIP_OP_STOP ||
                      (res->vip.op == LCS_VIP_OP_CANCELLING &&
                       res->vip.next_op == LCS_VIP_OP_STOP)))
                res->vip.stop_post_hook = true;
            else
                resources_start_hook((int)i, LCS_HOOK_POST_STOP,
                                     hook_epoch + 1, hook_lease_id);
        } else if (!ok)
        {
            lcs_log_warn("%s hook for resource %s failed after VIP event", resources_hook_name(type), g_state.cfg.resources[i].name);
        }
    }
}
