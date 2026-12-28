// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "scheduler.h"

#include "group.h"
#include "config_reload.h"
#include "config_peer.h"
#include "config_manager.h"
#include "lease.h"
#include "cli_server.h"
#include "log.h"
#include "metrics.h"
#include "move.h"
#include "peer.h"
#include "resources.h"

#include <errno.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "util.h"

static int scheduler_is_peer_event(uint32_t event_id)
{
    return event_id == LCS_EPOLL_PEER || (event_id >= LCS_EPOLL_PEER_CONN_BASE && event_id < LCS_EPOLL_HANDSHAKE_BASE + LCS_HANDSHAKE_MAX);
}

static void scheduler_handle_metrics_clients(const scheduler_t *sched)
{
    if (sched->metrics_fd < 0)
        return;
    for (;;)
    {
        int client = accept4(sched->metrics_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (client < 0)
        {
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                lcs_log_debug("metrics accept failed: %s", strerror(errno));
            break;
        }
        lcs_metrics_handle_client(client);
        close(client);
    }
}

static void scheduler_dispatch_event(const scheduler_t *sched, const struct epoll_event *ev)
{
    uint32_t event_id = ev->data.u32;
    if (scheduler_is_peer_event(event_id))
    {
        peer_pump_epoll_event(sched->epoll_fd, ev);
        return;
    }
    if (cli_server_index_from_epoll_id(event_id) >= 0)
    {
        cli_server_pump_epoll_event(sched->epoll_fd, ev);
        return;
    }

    if (!(ev->events & EPOLLIN))
        return;
        
    if (event_id == LCS_EPOLL_CLI_SERVER_LISTENER)
        cli_server_accept(sched->epoll_fd, sched->cli_server_fd);
    else if (event_id == LCS_EPOLL_METRICS)
        scheduler_handle_metrics_clients(sched);
}

void scheduler_exec_subsystems(const scheduler_t *sched)
{
    uint64_t now = lcs_now_ms();
    bool run_placement = !g_state.next_placement_ms || now >= g_state.next_placement_ms;

    peer_poll(sched->epoll_fd);
    if (config_manager_enabled())
    {
        handshake_expire(sched->epoll_fd); cli_server_expire(sched->epoll_fd);
        config_peer_process(sched->epoll_fd);
        config_manager_process(sched->epoll_fd);
        if (config_manager_recovering() || config_manager_failed()) return;
    }
    resources_process_vip_operations(sched->epoll_fd);
    resources_check_vips();
    resources_process_service_operations(sched->epoll_fd);
    resources_retry_failed_stops(sched->epoll_fd);
    resources_progress_handoffs(sched->epoll_fd);
    resources_progress_startup_cleanup(sched->epoll_fd);
    handshake_expire(sched->epoll_fd);
    cli_server_expire(sched->epoll_fd);
    move_process(sched->epoll_fd);
    lease_process_operations(sched->epoll_fd);
    lease_expire_remote();
    resources_process_hooks(sched->epoll_fd);
    resources_maintain_owned_leases(sched->epoll_fd);
    config_reload_process(sched->epoll_fd);
    if (g_state.config_bootstrap_initialized)
    {
        char error[256];
        int result = lcs_config_bootstrap_process(&g_state.config_bootstrap,
                                                 &g_state.cfg, error, sizeof(error));
        if (result < 0)
            lcs_log_error("resource JSON background preparation failed: %s", error);
        else if (result > 0)
            lcs_log_debug("resource JSON bootstrap refreshed after INI reload");
    }
    if (!config_manager_enabled())
    {
        config_peer_process(sched->epoll_fd);
        config_manager_process(sched->epoll_fd);
        if (config_manager_recovering() || config_manager_failed()) return;
    }
    if (run_placement && !config_reload_in_progress() && !config_manager_placement_paused())
    {
        g_state.next_placement_ms = now + LCS_PLACEMENT_INTERVAL_MS;
        resources_auto_place(sched->epoll_fd);
        if (config_manager_applying()) return; /* Only failover while a change waits. */
        resources_home_rebalance(sched->epoll_fd);
        group_rebalance(sched->epoll_fd);
    }
}

int scheduler_run_once(const scheduler_t *sched)
{
    struct epoll_event events[64];

    // Check if any of the open sockets has buffered data waiting for ingestion
    int rc = epoll_wait(sched->epoll_fd, events, 64, LCS_DEFAULT_LOOP_TIMEOUT_MS);
    if (rc < 0)
    {
        if (errno == EINTR)
            return 0;
        lcs_log_error("epoll_wait failed: %s", strerror(errno));
        return -1;
    }

    // Process all incoming frames
    for (int i = 0; i < rc; i++)
        scheduler_dispatch_event(sched, &events[i]);

    scheduler_exec_subsystems(sched);
    return 0;
}

int scheduler_run_shutdown_once(const scheduler_t *sched)
{
    struct epoll_event events[64];
    int rc = epoll_wait(sched->epoll_fd, events, 64, LCS_DEFAULT_LOOP_TIMEOUT_MS);
    if (rc < 0)
    {
        if (errno == EINTR)
            return 0;
        lcs_log_error("shutdown epoll_wait failed: %s", strerror(errno));
        return -1;
    }
    for (int i = 0; i < rc; i++)
    {
        if (scheduler_is_peer_event(events[i].data.u32))
            scheduler_dispatch_event(sched, &events[i]);
    }

    peer_poll(sched->epoll_fd);
    handshake_expire(sched->epoll_fd);
    lease_process_operations(sched->epoll_fd);
    resources_process_vip_operations(sched->epoll_fd);
    resources_check_vips();
    resources_process_service_operations(sched->epoll_fd);
    resources_retry_failed_stops(sched->epoll_fd);
    resources_progress_handoffs(sched->epoll_fd);
    resources_process_hooks(sched->epoll_fd);
    resources_progress_graceful_shutdown(sched->epoll_fd);
    resources_maintain_owned_leases(sched->epoll_fd);
    config_peer_shutdown_process();
    config_manager_shutdown_process();
    return 0;
}
