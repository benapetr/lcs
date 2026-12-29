// SPDX-License-Identifier: GPL-3.0-or-later
#include "config_startup.h"
#include "config_candidate.h"
#include "vip.h"
#include "systemd_service.h"
#include "worker.h"
#include "backend_result.h"
#include "log.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static uint32_t all_resources(size_t count)
{
    return count == 32 ? UINT32_MAX : (UINT32_C(1) << count) - 1;
}

static const lcs_config_t *cleanup_config(const lcs_config_startup_t *startup)
{
    return startup->snapshot ? &startup->other_configs[startup->snapshot - 1] : startup->config;
}

static uint32_t *cleanup_completed(lcs_config_startup_t *startup)
{
    return startup->snapshot ? &startup->other_completed[startup->snapshot - 1] : &startup->completed;
}

/* The value which belongs at this place of startup->others, or NULL. */
static const lcs_config_value_t *other_value(const lcs_config_application_t *application, size_t place)
{
    if (application->pending.document && !place--) return &application->pending;
    return place < LCS_CONFIG_APPLICATION_HISTORY && application->history[place].document ? &application->history[place] : NULL;
}

static void clear_snapshots(lcs_config_startup_t *startup)
{
    free(startup->config); free(startup->other_configs);
    lcs_config_value_clear(&startup->applied);
    for (size_t i = 0; i < LCS_CONFIG_STARTUP_OTHERS; i++) lcs_config_value_clear(&startup->others[i]);
}

static bool bound(const lcs_config_startup_t *startup)
{
    const lcs_config_runtime_t *runtime = startup->runtime;
    if (!runtime) return false;
    for (size_t i = 0; i < LCS_CONFIG_STARTUP_OTHERS; i++)
    {
        const lcs_config_value_t *value = other_value(&runtime->application, i);
        if (value ? !lcs_config_value_equal(&startup->others[i], value) : startup->others[i].document != NULL)
            return false;
    }
    return runtime->requires_recovery && runtime->base &&
        lcs_config_barrier_valid(&runtime->barrier, &runtime->activation, &runtime->agreement, &runtime->application) &&
        lcs_config_value_equal(&startup->applied, &runtime->application.applied);
}

static int fail(lcs_config_startup_t *startup, const char *message)
{
    startup->phase = LCS_CONFIG_STARTUP_BLOCKED;
    snprintf(startup->error, sizeof(startup->error), "%s", message);
    return -1;
}

int lcs_config_startup_begin(lcs_config_startup_t *startup, const lcs_config_runtime_t *runtime,
                               uint64_t instance, char *err, size_t err_len)
{
    if (!startup || startup->config || startup->pid > 0 || !runtime || !runtime->base || !instance ||
        !runtime->requires_recovery || !runtime->application.applied.document ||
        (!runtime->application.history[0].document && runtime->application.history[1].document) || !lcs_config_barrier_valid(&runtime->barrier,
            &runtime->activation, &runtime->agreement, &runtime->application))
        goto invalid;
    lcs_config_startup_t next = { .runtime = runtime, .instance = instance, .phase = LCS_CONFIG_STARTUP_NEXT };
    next.config = malloc(sizeof(*next.config));
    uint64_t revision;
    if (!next.config || lcs_config_value_copy(&next.applied, &runtime->application.applied) ||
        lcs_resource_config_decode(next.applied.document, next.applied.length, runtime->base,
            next.config, &revision, err, err_len) || revision != next.applied.revision)
    {
        clear_snapshots(&next);
        goto invalid;
    }
    const lcs_config_value_t *value;
    if (other_value(&runtime->application, 0))
    {
        next.other_configs = calloc(LCS_CONFIG_STARTUP_OTHERS, sizeof(*next.other_configs));
        if (!next.other_configs) { clear_snapshots(&next); goto invalid; }
    }
    for (size_t i = 0; (value = other_value(&runtime->application, i)); i++)
        if (lcs_config_value_copy(&next.others[i], value) ||
            lcs_resource_config_decode(value->document, value->length, runtime->base,
                &next.other_configs[i], &revision, err, err_len) || revision != value->revision)
        { clear_snapshots(&next); goto invalid; }
    /* A resource which the pending change keeps is cleaned up with the applied ones. */
    if (runtime->application.pending.document)
        for (size_t i = 0; i < next.other_configs[0].resource_count; i++)
        {
            const lcs_resource_config_t *resource = &next.other_configs[0].resources[i];
            int same = lcs_config_resource_index(next.config, resource->name);
            if (same >= 0 && next.config->resources[same].birth_revision == resource->birth_revision &&
                lcs_config_backend_equal(&next.config->resources[same], resource))
                next.other_completed[0] |= UINT32_C(1) << i;
        }
    int self = lcs_config_self_index(next.config);
    if (self < 0)
    {
        clear_snapshots(&next);
        goto invalid;
    }
    next.quorum_only = next.config->nodes[self].role != LCS_NODE_FULL;
    if (runtime->application.pending.document && (self = lcs_config_self_index(&next.other_configs[0])) >= 0 &&
        next.other_configs[0].nodes[self].role == LCS_NODE_FULL)
        next.quorum_only = false; /* It became a full member with the pending change. */
    if (next.quorum_only || (!next.config->resource_count && !next.others[0].document))
        next.phase = LCS_CONFIG_STARTUP_DONE;
    *startup = next;
    return 0;
invalid:
    if (err && err_len)
        snprintf(err, err_len, "startup cleanup requires recovered frozen authority and an unchanged valid catalog");
    return -1;
}

/* The hooks of another definition may be gone, together with the resource, or not
 * be there yet. The backend is confirmed stopped, which is what matters here. */
static bool ignore_old_hook(const lcs_config_startup_t *startup, const char *event)
{
    if (!startup->snapshot) return false;
    const lcs_resource_config_t *resource = &cleanup_config(startup)->resources[startup->index];
    lcs_log_warn("%s hook of another definition of resource %s failed; the resource is stopped, continuing", event, resource->name);
    return true;
}

static int start_hook(lcs_config_startup_t *startup, const char *path, const char *event)
{
    const lcs_config_t *cfg = cleanup_config(startup);
    const lcs_resource_config_t *resource = &cfg->resources[startup->index];
    pid_t parent = getpid(), child = fork();
    if (child < 0)
        return -1;
    if (!child)
    {
        lcs_worker_bind_parent(parent);
        (void)setpgid(0, 0);
        (void)close_range(3, ~0u, 0);
        char revision[32], timeout[32];
        snprintf(revision, sizeof(revision), "%llu", (unsigned long long)(startup->snapshot ? startup->others[startup->snapshot - 1].revision : startup->applied.revision));
        snprintf(timeout, sizeof(timeout), "%u", cfg->hook_timeout_ms);
        setenv("LCS_CLUSTER", cfg->cluster_name, 1);
        setenv("LCS_NODE", cfg->self_name, 1);
        setenv("LCS_RESOURCE", resource->name, 1);
        setenv("LCS_RESOURCE_TYPE", lcs_resource_type_name(resource->type), 1);
        setenv("LCS_SYSTEMD_UNIT", resource->systemd_unit, 1);
        setenv("LCS_VIP", resource->name, 1);
        setenv("LCS_ADDRESS", resource->address, 1);
        setenv("LCS_INTERFACE", resource->interface, 1);
        setenv("LCS_EVENT", event, 1);
        setenv("LCS_EPOCH", "0", 1); setenv("LCS_LEASE_ID", "0", 1);
        setenv("LCS_RECOVERY", "1", 1); setenv("LCS_CONFIG_REVISION", revision, 1);
        setenv("LCS_HOOK_TIMEOUT_MS", timeout, 1);
        lcs_worker_exec_hook(path);
    }
    (void)setpgid(child, child);
    startup->pid = child; startup->hook_worker = true;
    return 0;
}

static void cancel_worker(lcs_config_startup_t *startup)
{
    if (startup->pid <= 0 || startup->killed)
        return;
    if (startup->hook_worker)
    {
        if (kill(-startup->pid, SIGKILL))
            (void)kill(startup->pid, SIGKILL);
    }
    else if (startup->service_worker)
        lcs_systemd_service_cancel(startup->pid);
    else
        lcs_vip_operation_cancel(startup->pid);
    startup->killed = true;
}

static int collect_worker(lcs_config_startup_t *startup, int *result)
{
    if (!startup->hook_worker)
        return startup->service_worker ? lcs_systemd_service_collect(startup->pid, result) :
            lcs_vip_operation_collect(startup->pid, result);
    int status;
    pid_t got;
    do { got = waitpid(startup->pid, &status, WNOHANG); } while (got < 0 && errno == EINTR);
    if (!got) return 0;
    if (got < 0) return -1;
    *result = WIFEXITED(status) && !WEXITSTATUS(status) ? 0 :
        WIFEXITED(status) && WEXITSTATUS(status) != 75 ? LCS_BACKEND_PERMANENT : LCS_BACKEND_RETRY;
    return 1;
}

int lcs_config_startup_process(lcs_config_startup_t *startup, uint64_t now_ms)
{
    if (!startup || !startup->config)
        return -1;
    if (!bound(startup))
    {
        startup->invalid = true;
        cancel_worker(startup);
    }
    if (startup->pid > 0)
    {
        bool timed_out = now_ms >= startup->deadline_ms;
        if (timed_out) cancel_worker(startup);
        int result = -1, collected = collect_worker(startup, &result);
        if (!collected) return 0;
        bool interrupted = collected < 0 || startup->killed || timed_out;
        bool failed = result || interrupted;
        startup->pid = 0; startup->killed = false;
        startup->hook_worker = startup->service_worker = false;
        if (collected < 0) startup->invalid = true;
        if (startup->closing || startup->invalid)
            goto terminal;
        if (startup->phase == LCS_CONFIG_STARTUP_PRE_STOP)
        {
            startup->pre_failed = failed; /* Still remove the backend on pre-stop failure. */
            startup->pre_result = interrupted ? LCS_BACKEND_RETRY : result;
            startup->phase = LCS_CONFIG_STARTUP_BACKEND;
        }
        else if (failed && startup->phase == LCS_CONFIG_STARTUP_POST_STOP && ignore_old_hook(startup, "post-stop"))
            startup->phase = LCS_CONFIG_STARTUP_NEXT;
        else if (failed)
        {
            startup->backend_result = interrupted ? LCS_BACKEND_RETRY : result;
            return fail(startup, "startup backend removal or post-stop hook failed; cleanup/fencing repair required");
        }
        else
            startup->phase = startup->phase == LCS_CONFIG_STARTUP_BACKEND ? LCS_CONFIG_STARTUP_POST_STOP : LCS_CONFIG_STARTUP_NEXT;
        if (startup->phase == LCS_CONFIG_STARTUP_NEXT)
        {
            if (startup->pre_failed && !ignore_old_hook(startup, "pre-stop"))
            {
                startup->backend_result = startup->pre_result;
                return fail(startup, "startup pre-stop hook failed; backend removed but cleanup requires repair");
            }
            *cleanup_completed(startup) |= UINT32_C(1) << startup->index;
        }
        return 0;
    }
    if (startup->closing || startup->invalid)
        goto terminal;
    if (startup->phase == LCS_CONFIG_STARTUP_DONE)
        return 1;
    if (startup->phase == LCS_CONFIG_STARTUP_BLOCKED || startup->phase == LCS_CONFIG_STARTUP_RECOVERY ||
        startup->phase == LCS_CONFIG_STARTUP_STOPPED)
        return -1;
    const lcs_config_t *cfg = cleanup_config(startup);
    uint32_t completed = *cleanup_completed(startup);
    if (startup->phase == LCS_CONFIG_STARTUP_NEXT)
    {
        if (completed == all_resources(cfg->resource_count))
        {
            if (startup->snapshot < LCS_CONFIG_STARTUP_OTHERS && startup->others[startup->snapshot].document)
            { startup->snapshot++; return 0; }
            startup->phase = LCS_CONFIG_STARTUP_DONE; return 1;
        }
        for (size_t i = 0; i < cfg->resource_count; i++)
        {
            if (completed & (UINT32_C(1) << i)) continue;
            bool dependent = false;
            for (size_t j = 0; j < cfg->resource_count; j++)
                if (!(completed & (UINT32_C(1) << j)))
                    for (size_t d = 0; d < cfg->resources[j].depends_on_count; d++)
                        if (cfg->resources[j].depends_on_idx[d] == (int)i) dependent = true;
            if (dependent) continue;
            startup->index = i; startup->pre_failed = false; startup->phase = LCS_CONFIG_STARTUP_PRE_STOP;
            return 0;
        }
        startup->invalid = true;
        goto terminal;
    }
    const lcs_resource_config_t *resource = &cfg->resources[startup->index];
    uint64_t timeout = cfg->hook_timeout_ms;
    if (startup->phase == LCS_CONFIG_STARTUP_BACKEND)
    {
        startup->service_worker = resource->type == LCS_RESOURCE_SERVICE;
        int result = startup->service_worker ? lcs_systemd_service_stop_async(resource, &startup->pid) :
            resource->type == LCS_RESOURCE_VIP ? lcs_vip_operation_async(cfg, resource, LCS_VIP_WORKER_DEL, &startup->pid) : -1;
        if (result)
            return fail(startup, "cannot start startup backend cleanup worker");
        if (timeout < 5000u) timeout = 5000u;
        if (startup->service_worker) timeout = UINT64_MAX; /* systemd limits it. */
    }
    else
    {
        bool pre = startup->phase == LCS_CONFIG_STARTUP_PRE_STOP;
        const char *path = pre ? resource->pre_stop : resource->post_stop;
        if (!*path)
        {
            if (pre) startup->phase = LCS_CONFIG_STARTUP_BACKEND;
            else if (startup->pre_failed && !ignore_old_hook(startup, "pre-stop")) { startup->backend_result = startup->pre_result; return fail(startup, "startup pre-stop hook failed; backend removed but cleanup requires repair"); }
            else { *cleanup_completed(startup) |= UINT32_C(1) << startup->index; startup->phase = LCS_CONFIG_STARTUP_NEXT; }
            return 0;
        }
        if (start_hook(startup, path, pre ? "pre-stop" : "post-stop"))
        {
            if (!pre)
            {
                startup->backend_result = LCS_BACKEND_RETRY;
                return fail(startup, "cannot start startup post-stop hook");
            }
            startup->pre_failed = true; startup->pre_result = LCS_BACKEND_RETRY;
            startup->phase = LCS_CONFIG_STARTUP_BACKEND;
            return 0;
        }
    }
    startup->deadline_ms = now_ms > UINT64_MAX - timeout ? UINT64_MAX : now_ms + timeout;
    return 0;
terminal:
    startup->phase = startup->closing ? LCS_CONFIG_STARTUP_STOPPED : LCS_CONFIG_STARTUP_RECOVERY;
    snprintf(startup->error, sizeof(startup->error), "startup cleanup cancelled or catalog changed; recover before admission");
    return -1;
}

int lcs_config_startup_retry(lcs_config_startup_t *startup)
{
    if (!startup || startup->pid > 0 || startup->phase != LCS_CONFIG_STARTUP_BLOCKED || startup->closing || !bound(startup))
        return -1;
    startup->phase = LCS_CONFIG_STARTUP_PRE_STOP;
    startup->pre_failed = false; startup->backend_result = startup->pre_result = 0; startup->error[0] = 0;
    return 0;
}

bool lcs_config_startup_verified(const lcs_config_startup_t *startup,
                                   const lcs_config_runtime_t *runtime, uint64_t instance)
{
    if (!startup || !startup->config || startup->runtime != runtime || startup->instance != instance || startup->closing ||
        startup->invalid || startup->pid > 0 || startup->phase != LCS_CONFIG_STARTUP_DONE || !bound(startup))
        return false;
    if (startup->quorum_only) return true;
    if (startup->completed != all_resources(startup->config->resource_count)) return false;
    for (size_t i = 0; i < LCS_CONFIG_STARTUP_OTHERS; i++)
        if (startup->others[i].document && startup->other_completed[i] != all_resources(startup->other_configs[i].resource_count))
            return false;
    return true;
}

void lcs_config_startup_stop(lcs_config_startup_t *startup)
{
    if (!startup || !startup->config) return;
    startup->closing = true;
    cancel_worker(startup);
    if (startup->pid <= 0) startup->phase = LCS_CONFIG_STARTUP_STOPPED;
}

int lcs_config_startup_close(lcs_config_startup_t *startup)
{
    if (!startup || startup->pid > 0 || (startup->config && startup->phase != LCS_CONFIG_STARTUP_DONE &&
        startup->phase != LCS_CONFIG_STARTUP_STOPPED && startup->phase != LCS_CONFIG_STARTUP_BLOCKED &&
        startup->phase != LCS_CONFIG_STARTUP_RECOVERY))
        return -1;
    clear_snapshots(startup);
    memset(startup, 0, sizeof(*startup));
    return 0;
}
