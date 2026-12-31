// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "peer.h"
#include "pairing.h"

#include "cluster.h"
#include "config_reload.h"
#include "config_peer.h"
#include "epoll_util.h"
#include "lease.h"
#include "log.h"
#include "move.h"
#include "protocol.h"
#include "util.h"
#include "worker.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* Forward declarations */
static int peer_update_epoll(int epoll_fd, int node_idx);
static int peer_queue_frame(int epoll_fd, int node_idx, uint16_t type, uint32_t seq, const void *payload, uint32_t length);
static int peer_flush_output(int epoll_fd, int node_idx);
static int peer_queue_outbound_hello(int epoll_fd, int node_idx);
static void peer_handle_event(int epoll_fd, int node_idx);
static int peer_register_connection(int epoll_fd, int node_idx, int fd, bool outbound);
static void peer_mark_seen(int node_idx, uint64_t instance_id);
static int peer_validate_instance_for_hello(int node_idx, uint64_t instance_id);
static int handshake_update_epoll(int epoll_fd, int slot_idx);
static int handshake_flush_output(int epoll_fd, int slot_idx);
static void peer_mark_sync_failed(int node_idx);
static int peer_send_state_sync(int epoll_fd, int node_idx);
static void peer_free_buffers(peer_runtime_t *peer);
static void handshake_free_buffers(inbound_handshake_t *hs);

typedef struct
{
    bool attempted, finished;
    char address[LCS_ADDR_MAX + 1]; /* Which question was answered. */
    uint16_t port;
    int resolve_status;
    size_t addr_count;
    struct sockaddr_storage addrs[LCS_PEER_ADDR_MAX];
    socklen_t addr_lens[LCS_PEER_ADDR_MAX];
} peer_dns_refresh_entry_t;

typedef struct
{
    peer_dns_refresh_entry_t entries[LCS_MAX_NODES];
} peer_dns_refresh_result_t;

static struct
{
    pid_t pid;
    uint64_t deadline_ms;
    bool kill_sent;
    bool request_pending;
    peer_dns_refresh_result_t *result;
} g_dns_refresh;
static size_t g_dns_first; /* A slow name must not always hide those behind it. */
static uint64_t g_dns_retry_ms, g_dns_next_warning_ms[LCS_MAX_NODES];

static bool peer_address_is_numeric(const char *address)
{
    struct in_addr ipv4;
    struct in6_addr ipv6;
    return inet_pton(AF_INET, address, &ipv4) == 1 ||
           inet_pton(AF_INET6, address, &ipv6) == 1;
}

static bool resolved_address_exists(const struct sockaddr_storage *addrs,
                                    const socklen_t *lens, size_t count,
                                    const struct sockaddr *candidate,
                                    socklen_t candidate_len)
{
    for (size_t i = 0; i < count; i++)
    {
        if (lens[i] == candidate_len &&
            memcmp(&addrs[i], candidate, candidate_len) == 0)
            return true;
    }
    return false;
}

static int resolve_node_address(const lcs_node_config_t *node, struct sockaddr_storage *addrs, socklen_t *addr_lens, size_t *addr_count)
{
    char port_buf[16];
    snprintf(port_buf, sizeof(port_buf), "%u", node->port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *resolved = NULL;
    int gai = getaddrinfo(node->address, port_buf, &hints, &resolved);
    if (gai != 0)
        return gai;

    *addr_count = 0;
    for (const struct addrinfo *ai = resolved; ai && *addr_count < LCS_PEER_ADDR_MAX; ai = ai->ai_next)
    {
        if (ai->ai_addrlen > sizeof(struct sockaddr_storage) ||
            resolved_address_exists(addrs, addr_lens, *addr_count,
                                    ai->ai_addr, (socklen_t)ai->ai_addrlen))
            continue;
        size_t slot = (*addr_count)++;
        memset(&addrs[slot], 0, sizeof(addrs[slot]));
        memcpy(&addrs[slot], ai->ai_addr, ai->ai_addrlen);
        addr_lens[slot] = (socklen_t)ai->ai_addrlen;
    }
    freeaddrinfo(resolved);
    return *addr_count ? 0 : EAI_NONAME;
}

static bool resolved_address_sets_equal(const peer_runtime_t *peer, const peer_dns_refresh_entry_t *entry)
{
    if (peer->resolved_addr_count != entry->addr_count)
        return false;
    for (size_t i = 0; i < peer->resolved_addr_count; i++)
    {
        if (!resolved_address_exists(entry->addrs, entry->addr_lens, entry->addr_count, (const struct sockaddr *)&peer->resolved_addrs[i], peer->resolved_addr_lens[i]))
            return false;
    }
    return true;
}

static void peer_dns_refresh_start(void)
{
    peer_dns_refresh_result_t *result = mmap(NULL, sizeof(*result), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (result == MAP_FAILED)
    {
        lcs_log_warn("DNS cache refresh could not allocate shared result memory: %s", strerror(errno));
        return;
    }
    memset(result, 0, sizeof(*result));
    pid_t parent = getpid(), pid = fork();
    if (pid < 0)
    {
        lcs_log_warn("DNS cache refresh worker could not start: %s", strerror(errno));
        munmap(result, sizeof(*result));
        return;
    }
    if (pid == 0)
    {
        lcs_worker_bind_parent(parent);
        (void)close_range(3, ~0u, 0); /* Not the sockets of the daemon. */
        const char *forced_failure = getenv("LCS_DNS_REFRESH_TEST_FAILURE");
        for (size_t n = 0; n < g_state.cfg.node_count; n++)
        {
            size_t i = (g_dns_first + n) % g_state.cfg.node_count;
            if ((int)i == g_state.self_index || !lcs_config_host_present(&g_state.cfg, i) ||
                peer_address_is_numeric(g_state.cfg.nodes[i].address))
                continue;
            peer_dns_refresh_entry_t *entry = &result->entries[i];
            entry->attempted = true;
            memcpy(entry->address, g_state.cfg.nodes[i].address, sizeof(entry->address));
            entry->port = g_state.cfg.nodes[i].port;
            if (forced_failure && g_state.peers[i].resolved_addr_count && (strcmp(forced_failure, "*") == 0 || strcmp(forced_failure, g_state.cfg.nodes[i].name) == 0))
            {
                entry->resolve_status = EAI_AGAIN;
                entry->finished = true;
                continue;
            }
            entry->resolve_status = resolve_node_address(&g_state.cfg.nodes[i], entry->addrs, entry->addr_lens, &entry->addr_count);
            entry->finished = true;
        }
        _exit(0);
    }

    g_dns_refresh.pid = pid;
    g_dns_refresh.result = result;
    g_dns_refresh.kill_sent = false;
    uint64_t timeout_ms = g_state.cfg.peer_timeout_ms;
    if (timeout_ms < 5000u)
        timeout_ms = 5000u;
    if (timeout_ms > 30000u)
        timeout_ms = 30000u;
    g_dns_refresh.deadline_ms = lcs_now_ms() + timeout_ms;
    lcs_log_debug("started asynchronous DNS cache refresh pid=%ld", (long)pid);
}

void peer_dns_refresh_request(void)
{
    if (g_dns_refresh.pid > 0)
    {
        g_dns_refresh.request_pending = true;
        return;
    }
    peer_dns_refresh_start();
}

void peer_dns_refresh_process(void)
{
    if (g_dns_refresh.pid <= 0)
        return;
    int worker_status = 0;
    pid_t rc = waitpid(g_dns_refresh.pid, &worker_status, WNOHANG);
    if (rc == 0)
    {
        if (!g_dns_refresh.kill_sent && lcs_now_ms() >= g_dns_refresh.deadline_ms)
        {
            (void)kill(g_dns_refresh.pid, SIGKILL);
            g_dns_refresh.kill_sent = true;
            lcs_log_warn("DNS cache refresh timed out; retaining cached addresses of peers without an answer");
        }
        return;
    }
    if (rc < 0)
    {
        if (errno == EINTR)
            return;
        lcs_log_warn("DNS cache refresh worker wait failed: %s; retaining cached addresses",
                     strerror(errno));
    } else if (!g_dns_refresh.kill_sent && (!WIFEXITED(worker_status) || WEXITSTATUS(worker_status) != 0))
    {
        lcs_log_warn("DNS cache refresh worker failed; retaining all cached peer addresses");
    } else
    {
        for (size_t i = 0; i < g_state.cfg.node_count; i++)
        {
            const peer_dns_refresh_entry_t *entry = &g_dns_refresh.result->entries[i];
            if (entry->attempted && !entry->finished)
                g_dns_first = i + 1;
            if (!entry->finished)
                continue;
            /* Another host may use this slot meanwhile. */
            if (strcmp(entry->address, g_state.cfg.nodes[i].address) || entry->port != g_state.cfg.nodes[i].port)
                continue;
            peer_runtime_t *peer = &g_state.peers[i];
            if (entry->resolve_status != 0 || !entry->addr_count)
            {
                uint64_t now = lcs_now_ms();
                bool repeated = !peer->resolved_addr_count && now < g_dns_next_warning_ms[i];
                if (!repeated)
                    g_dns_next_warning_ms[i] = now + 60000u;
                if (!repeated && (!g_state.cfg.dynamic_hosts || (int)i > g_state.self_index))
                    lcs_log_warn("DNS refresh for peer %s address %s failed: %s; retaining %zu cached address%s",
                             g_state.cfg.nodes[i].name,
                             g_state.cfg.nodes[i].address,
                             gai_strerror(entry->resolve_status),
                             peer->resolved_addr_count,
                             peer->resolved_addr_count == 1 ? "" : "es");
                continue;
            }
            bool changed = !resolved_address_sets_equal(peer, entry);
            if (changed)
            {
                if (!peer->resolved_addr_count) /* Connect at once. */
                {
                    peer->next_connect_attempt_ms = 0;
                    peer->backoff_ms = 0;
                }
                memcpy(peer->resolved_addrs, entry->addrs, sizeof(peer->resolved_addrs));
                memcpy(peer->resolved_addr_lens, entry->addr_lens, sizeof(peer->resolved_addr_lens));
                peer->resolved_addr_count = entry->addr_count;
                peer->connect_addr_index = peer->failed_addr_count = 0;
                lcs_log_info("DNS cache refreshed for peer %s address %s: installed %zu address%s for future connections",
                             g_state.cfg.nodes[i].name,
                             g_state.cfg.nodes[i].address,
                             entry->addr_count,
                             entry->addr_count == 1 ? "" : "es");
            } else
            {
                lcs_log_debug("DNS cache refresh for peer %s address %s is unchanged",
                              g_state.cfg.nodes[i].name,
                              g_state.cfg.nodes[i].address);
	    }
        }
    }

    munmap(g_dns_refresh.result, sizeof(*g_dns_refresh.result));
    bool repeat = g_dns_refresh.request_pending;
    memset(&g_dns_refresh, 0, sizeof(g_dns_refresh));
    if (repeat)
        peer_dns_refresh_start();
}

/* Names are resolved in the background, so that a slow or missing name service
 * delays neither the cleanup of a start nor the host itself. */
void peer_resolve_configured_addresses(void)
{
    bool names = false;
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        peer_runtime_t *peer = &g_state.peers[i];
        const lcs_node_config_t *node = &g_state.cfg.nodes[i];
        peer->resolved_addr_count = 0;
        if ((int)i == g_state.self_index || !lcs_config_host_present(&g_state.cfg, i) || !*node->address)
            continue;
        if (peer_address_is_numeric(node->address))
            (void)resolve_node_address(node, peer->resolved_addrs, peer->resolved_addr_lens, &peer->resolved_addr_count);
        else
            names = true;
    }
    if (names)
        peer_dns_refresh_request();
}

/* A name which could not be resolved, perhaps because DNS started later. */
static void peer_dns_retry(void)
{
    uint64_t now = lcs_now_ms();
    if (now < g_dns_retry_ms || g_dns_refresh.pid > 0)
        return;
    g_dns_retry_ms = now + 5000u;
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
        if ((int)i != g_state.self_index && lcs_config_host_present(&g_state.cfg, i) && !g_state.peers[i].resolved_addr_count &&
            g_state.peers[i].fd < 0 && *g_state.cfg.nodes[i].address && !peer_address_is_numeric(g_state.cfg.nodes[i].address))
        {
            peer_dns_refresh_request();
            return;
        }
}

void peer_dns_refresh_cancel(void)
{
    if (g_dns_refresh.pid <= 0)
        return;
    (void)kill(g_dns_refresh.pid, SIGKILL);
    (void)waitpid(g_dns_refresh.pid, NULL, WNOHANG);
    g_dns_refresh.pid = 0;
}

static int peer_ensure_buffers(peer_runtime_t *peer)
{
    if (!peer->inbuf)
    {
        peer->inbuf = malloc(LCS_PEER_INBUF_SIZE);
        if (!peer->inbuf)
            return -1;
    }
    if (!peer->outbuf)
    {
        peer->outbuf = malloc(LCS_PEER_OUTBUF_SIZE);
        if (!peer->outbuf)
        {
            peer_free_buffers(peer);
            return -1;
        }
    }
    return 0;
}

static void peer_free_buffers(peer_runtime_t *peer)
{
    free(peer->inbuf);
    free(peer->outbuf);
    peer->inbuf = NULL;
    peer->outbuf = NULL;
}

static int handshake_ensure_buffers(inbound_handshake_t *hs)
{
    if (!hs->inbuf)
    {
        hs->inbuf = malloc(LCS_PEER_INBUF_SIZE);
        if (!hs->inbuf)
            return -1;
    }
    if (!hs->outbuf)
    {
        hs->outbuf = malloc(LCS_PEER_INBUF_SIZE);
        if (!hs->outbuf)
        {
            handshake_free_buffers(hs);
            return -1;
        }
    }
    return 0;
}

static void handshake_free_buffers(inbound_handshake_t *hs)
{
    free(hs->inbuf);
    free(hs->outbuf);
    hs->inbuf = NULL;
    hs->outbuf = NULL;
}

static bool peer_is_request_type(uint16_t type)
{
    switch (type)
    {
        case LCS_MSG_HEARTBEAT:
        case LCS_MSG_STATE_SYNC_REQ:
        case LCS_MSG_LEASE_REQ:
        case LCS_MSG_LEASE_RENEW:
        case LCS_MSG_LEASE_RELEASE:
        case LCS_MSG_LEASE_COMMIT:
        case LCS_MSG_OWNER_RELEASE_REQ:
        case LCS_MSG_MOVE_REQ:
        case LCS_MSG_CONFIG_BOOTSTRAP_STATUS:
        case LCS_MSG_CONFIG_READINESS_QUERY:
        case LCS_MSG_CONFIG_READINESS_REPLY:
        case LCS_MSG_CONFIG_FREEZE_QUERY:
        case LCS_MSG_CONFIG_FREEZE_REPLY:
        case LCS_MSG_CONFIG_TX_CONTROL:
        case LCS_MSG_CONFIG_TX_BEGIN:
        case LCS_MSG_CONFIG_TX_CHUNK:
        case LCS_MSG_CONFIG_TX_END:
        case LCS_MSG_CONFIG_RELOAD:
        case LCS_MSG_CONFIG_RELOAD_COMMIT:
            return true;
        default:
            return false;
    }
}

static uint64_t peer_heartbeat_interval_ms(int node_idx)
{
    /* The other host may still use another, much shorter peer timeout. */
    if (g_state.resource_generation_enabled && !g_state.peers[node_idx].resource_generation_matches)
        return g_state.cfg.peer_timeout_ms < 750u ? g_state.cfg.peer_timeout_ms / 3u + 1u : 250u;
    uint64_t interval = g_state.cfg.peer_timeout_ms / 3u;
    if (interval < 1000u)
        interval = 1000u;
    if (interval >= g_state.cfg.peer_timeout_ms)
        interval = g_state.cfg.peer_timeout_ms > 1u ? g_state.cfg.peer_timeout_ms / 2u : 1u;
    return interval;
}

static uint32_t peer_epoll_id(int node_idx)
{
    return LCS_EPOLL_PEER_CONN_BASE + (uint32_t)node_idx;
}

static int peer_index_from_epoll_id(uint32_t id)
{
    if (id < LCS_EPOLL_PEER_CONN_BASE)
        return -1;
    if (id >= LCS_EPOLL_HANDSHAKE_BASE)
        return -1;
    return (int)(id - LCS_EPOLL_PEER_CONN_BASE);
}

static uint32_t handshake_epoll_id(int slot_idx)
{
    return LCS_EPOLL_HANDSHAKE_BASE + (uint32_t)slot_idx;
}

static int handshake_index_from_epoll_id(uint32_t id)
{
    if (id < LCS_EPOLL_HANDSHAKE_BASE || id >= LCS_EPOLL_HANDSHAKE_BASE + LCS_HANDSHAKE_MAX)
        return -1;
    return (int)(id - LCS_EPOLL_HANDSHAKE_BASE);
}

static int peer_update_epoll(int epoll_fd, int node_idx)
{
    if (epoll_fd < 0)
        return 0;
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count)
        return -1;
    peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->fd < 0)
        return -1;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP;
    if (peer->conn_state == LCS_PEER_CONNECTING || peer->out_len > peer->out_off)
        ev.events |= EPOLLOUT;
    ev.data.u32 = peer_epoll_id(node_idx);
    return epoll_ctl(epoll_fd, EPOLL_CTL_MOD, peer->fd, &ev);
}

/* Dynamic members identify the cluster by its original members and their
 * definitions, which a member still finishing conversion also has. */
static const lcs_genesis_t *cluster_identity(void)
{
    const lcs_config_t *base = g_state.config_runtime.base;
    return base && (g_state.resource_generation_enabled || base->dynamic_hosts) ? &base->genesis : NULL;
}

static int peer_encode_hello(unsigned char *payload, size_t cap, size_t *len, uint8_t mode)
{
    const lcs_config_t *cfg = &g_state.cfg;
    lcs_genesis_t g = {.node_count = (uint16_t)cfg->node_count, .group_count = (uint16_t)cfg->group_count,
        .resource_count = (uint16_t)cfg->resource_count};
    if (cluster_identity()) g = *cluster_identity();
    else
    {
        g.voting_fingerprint = lcs_config_voting_fingerprint(cfg);
        g.full_fingerprint = lcs_config_full_fingerprint(cfg);
    }
    bool legacy_reload = !g_state.resource_generation_enabled;
    lcs_buf_writer_t w;
    lcs_buf_writer_init(&w, payload, cap);
    if (lcs_buf_put_u16(&w, LCS_PEER_PROTO_MIN_VERSION) != 0 ||
        lcs_buf_put_u16(&w, LCS_PEER_PROTO_VERSION) != 0 ||
        lcs_buf_put_u16(&w, (uint16_t)g_state.self_index) != 0 ||
        lcs_buf_put_u16(&w, g.node_count) != 0 ||
        lcs_buf_put_u16(&w, g.group_count) != 0 ||
        lcs_buf_put_u16(&w, g.resource_count) != 0 ||
        lcs_buf_put_u16(&w, (uint16_t)lcs_config_member_role(&g_state.cfg.nodes[g_state.self_index])) != 0 ||
        lcs_buf_put_u8(&w, mode) != 0 ||
        lcs_buf_put_u8(&w, !g_state.resource_generation_enabled && cluster_local_voting_ready() ? 1 : 0) != 0 ||
        lcs_buf_put_u64(&w, g_state.instance_id) != 0 ||
        lcs_buf_put_u64(&w, g.voting_fingerprint) != 0 ||
        lcs_buf_put_u64(&w, g.full_fingerprint) != 0 ||
        lcs_buf_put_u8(&w, legacy_reload && g_state.config_reload.loaded ? 1 : 0) != 0 ||
        lcs_buf_put_u8(&w, legacy_reload && g_state.config_reload.agreed ? 1 : 0) != 0 ||
        lcs_buf_put_u8(&w, legacy_reload && g_state.config_reload.ready ? 1 : 0) != 0 ||
        lcs_buf_put_u8(&w, legacy_reload && g_state.config_reload.committed_transition ? 1 : 0) != 0 ||
        lcs_buf_put_u64(&w, legacy_reload && g_state.config_reload.loaded ?
                        g_state.config_reload.voting_fingerprint : 0) != 0 ||
        lcs_buf_put_u64(&w, legacy_reload && g_state.config_reload.loaded ?
                        g_state.config_reload.full_fingerprint : 0) != 0 ||
        lcs_buf_put_fixed_string(&w, g_state.cfg.nodes[g_state.self_index].name, LCS_NAME_MAX + 1) != 0 ||
        lcs_buf_put_fixed_string(&w, g_state.cfg.cluster_name, LCS_NAME_MAX + 1) != 0 ||
        lcs_buf_put_fixed_string(&w, g_state.cfg.secret, LCS_NAME_MAX + 1) != 0)
        return -1;
    *len = w.len;
    return 0;
}

static bool g_hello_from_removed_host;

/* Agreed hosts may be known by name; use the addresses it resolved to. */
static bool source_is_host(size_t node_idx, const struct sockaddr *source)
{
    const peer_runtime_t *peer = &g_state.peers[node_idx];
    if (!lcs_config_host_present(&g_state.cfg, node_idx) || (int)node_idx == g_state.self_index)
        return false;
    if (lcs_source_same_ip(source, (const struct sockaddr *)&g_state.cfg.nodes[node_idx].numeric_address))
        return true;
    for (size_t i = 0; g_state.cfg.dynamic_hosts && i < peer->resolved_addr_count; i++)
        if (lcs_source_same_ip(source, (const struct sockaddr *)&peer->resolved_addrs[i]))
            return true;
    return false;
}

/* Addresses of hosts removed since this daemon started. With peers_only they are
 * still let in as far as HELLO, whose answer tells them about their removal. */
static struct sockaddr_storage g_former_hosts[2 * LCS_MAX_NODES];
static size_t g_former_host_count;

static void remember_former_host(const struct sockaddr_storage *address)
{
    if (address->ss_family)
        g_former_hosts[g_former_host_count++ % (2 * LCS_MAX_NODES)] = *address;
}

static bool source_may_ask(const struct sockaddr *source)
{
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
        if (source_is_host(i, source))
            return true;
    for (size_t i = 0; i < g_former_host_count && i < 2 * LCS_MAX_NODES; i++)
        if (lcs_source_same_ip(source, (const struct sockaddr *)&g_former_hosts[i]))
            return true;
    return false;
}

static int peer_decode_hello(const void *payload, size_t len, const struct sockaddr *source, int *node_idx,
                             uint64_t *instance_id, uint8_t *mode,
                             bool *voting_ready, uint16_t *protocol_version,
                             bool *transition_only,
                             char *error, size_t error_len)
{
    lcs_buf_reader_t r;
    lcs_buf_reader_init(&r, payload, len);
    uint16_t proto_min, proto_max, remote_idx, node_count, group_count, resource_count, role;
    uint64_t voting_fingerprint, full_fingerprint;
    uint64_t candidate_voting_fingerprint, candidate_full_fingerprint;
    uint8_t ready, candidate_present, candidate_agreed, candidate_ready;
    uint8_t commit_proof;
    char name[LCS_NAME_MAX + 1];
    char cluster_name[LCS_NAME_MAX + 1];
    char secret[LCS_NAME_MAX + 1];
    if (lcs_buf_get_u16(&r, &proto_min) != 0 ||
        lcs_buf_get_u16(&r, &proto_max) != 0 ||
        lcs_buf_get_u16(&r, &remote_idx) != 0 ||
        lcs_buf_get_u16(&r, &node_count) != 0 ||
        lcs_buf_get_u16(&r, &group_count) != 0 ||
        lcs_buf_get_u16(&r, &resource_count) != 0 ||
        lcs_buf_get_u16(&r, &role) != 0 ||
        lcs_buf_get_u8(&r, mode) != 0 ||
        lcs_buf_get_u8(&r, &ready) != 0 ||
        lcs_buf_get_u64(&r, instance_id) != 0 ||
        lcs_buf_get_u64(&r, &voting_fingerprint) != 0 ||
        lcs_buf_get_u64(&r, &full_fingerprint) != 0 ||
        lcs_buf_get_u8(&r, &candidate_present) != 0 ||
        lcs_buf_get_u8(&r, &candidate_agreed) != 0 ||
        lcs_buf_get_u8(&r, &candidate_ready) != 0 ||
        lcs_buf_get_u8(&r, &commit_proof) != 0 ||
        lcs_buf_get_u64(&r, &candidate_voting_fingerprint) != 0 ||
        lcs_buf_get_u64(&r, &candidate_full_fingerprint) != 0 ||
        lcs_buf_get_fixed_string(&r, name, sizeof(name), LCS_NAME_MAX + 1) != 0 ||
        lcs_buf_get_fixed_string(&r, cluster_name, sizeof(cluster_name), LCS_NAME_MAX + 1) != 0 ||
        lcs_buf_get_fixed_string(&r, secret, sizeof(secret), LCS_NAME_MAX + 1) != 0 ||
        r.off != r.len || ready > 1 || candidate_present > 1 ||
        candidate_agreed > 1 || candidate_ready > 1 || commit_proof > 1 ||
        (candidate_ready && !candidate_agreed) || (!candidate_present &&
        (candidate_agreed || candidate_ready || candidate_voting_fingerprint ||
         candidate_full_fingerprint)))
    {
        snprintf(error, error_len, "invalid HELLO payload");
        return -1;
    }

    if (lcs_protocol_negotiate(LCS_PEER_PROTO_MIN_VERSION, LCS_PEER_PROTO_VERSION, proto_min, proto_max, protocol_version) != 0)
    {
        lcs_log_debug("rejecting HELLO with peer protocol range %u-%u, local range is %u-%u",
                      proto_min, proto_max, LCS_PEER_PROTO_MIN_VERSION,
                      LCS_PEER_PROTO_VERSION);
        snprintf(error, error_len,
                 "peer protocol mismatch (local=%u-%u remote=%u-%u)",
                 LCS_PEER_PROTO_MIN_VERSION, LCS_PEER_PROTO_VERSION,
                 proto_min, proto_max);
        return -1;
    }
    int idx = lcs_config_node_index(&g_state.cfg, name);
    g_hello_from_removed_host = g_state.resource_generation_enabled && g_state.cfg.dynamic_hosts &&
        *protocol_version >= LCS_PROTO_FEATURE_RESOURCE_GENERATION &&
        (idx < 0 || idx != (int)remote_idx) && !strcmp(cluster_name, g_state.cfg.cluster_name) &&
        !strcmp(secret, g_state.cfg.secret);
    if (idx < 0)
    {
        snprintf(error, error_len, "configuration mismatch: node '%s' is not in the local cluster membership", name);
        return -1;
    }
    const lcs_genesis_t *genesis = cluster_identity();
    if (idx != (int)remote_idx || node_count != (genesis ? genesis->node_count : g_state.cfg.node_count) ||
        role != (uint16_t)lcs_config_member_role(&g_state.cfg.nodes[idx]))
    {
        snprintf(error, error_len,
                 "configuration mismatch with node %s: membership differs", name);
        return -1;
    }

    if (strcmp(cluster_name, g_state.cfg.cluster_name) != 0)
    {
        snprintf(error, error_len, "cluster name mismatch (local=%s remote=%s)",
                 g_state.cfg.cluster_name, cluster_name);
        return -1;
    }

    if (*g_state.cfg.secret && strcmp(secret, g_state.cfg.secret) != 0)
    {
        snprintf(error, error_len, "cluster secret mismatch");
        return -1;
    }

    /* Check identity before considering configuration-transition proofs below,
     * since processing those proofs can change local reload state. Outbound
     * connections already target the configured numeric peer IP. */
    if (g_state.cfg.peers_only && source &&
        !source_is_host((size_t)idx, source))
    {
        snprintf(error, error_len, "peer source IP does not match the claimed node's configured address");
        return -1;
    }

    if (*mode != LCS_HELLO_MODE_PERSISTENT)
    {
        snprintf(error, error_len, "unsupported HELLO mode %u", *mode);
        return -1;
    }

    if (g_state.resource_generation_enabled && *protocol_version < LCS_PROTO_FEATURE_RESOURCE_GENERATION)
    {
        snprintf(error, error_len, "dynamic resource authority requires wire 6 resource-generation binding");
        return -1;
    }
    if (!g_state.resource_generation_enabled && g_state.config_runtime.activation.store && (g_state.config_runtime.activation.phase == LCS_CONFIG_ACTIVATION_FROZEN ||
        lcs_config_runtime_initialization_prepared(&g_state.config_runtime) ||
        lcs_config_runtime_activation_pending(&g_state.config_runtime) ||
         lcs_config_runtime_activation_chosen(&g_state.config_runtime)) &&
        *protocol_version < LCS_PROTO_FEATURE_CONFIG_FREEZE)
    {
        snprintf(error, error_len, "frozen configuration coordination requires wire 6");
        return -1;
    }
    uint64_t local_voting = genesis ? genesis->voting_fingerprint : lcs_config_voting_fingerprint(&g_state.cfg);
    uint64_t local_full = genesis ? genesis->full_fingerprint : lcs_config_full_fingerprint(&g_state.cfg);
    bool compare_full = g_state.cfg.nodes[g_state.self_index].role == LCS_NODE_FULL &&
                        role == LCS_NODE_FULL;
    bool active_matches = voting_fingerprint == local_voting &&
                          (!compare_full || full_fingerprint == local_full) &&
                          resource_count == (genesis ? genesis->resource_count : g_state.cfg.resource_count) &&
                          group_count == (genesis ? genesis->group_count : g_state.cfg.group_count);
    *transition_only = false;
    if (!g_state.resource_generation_enabled && commit_proof && g_state.config_reload.loaded &&
        voting_fingerprint == g_state.config_reload.voting_fingerprint &&
        full_fingerprint == g_state.config_reload.full_fingerprint)
    {
        if (g_state.config_reload.ready)
            g_state.config_reload.commit_requested = true;
        snprintf(error, error_len, "peer has committed the prepared configuration; local commit scheduled");
        lcs_log_info("configuration reload convergence detected from %s; scheduling local commit", name);
        return -1;
    }
    if (!g_state.resource_generation_enabled && commit_proof && !active_matches)
    {
        bool local_full = g_state.cfg.nodes[g_state.self_index].role == LCS_NODE_FULL;
        bool remote_full = role == LCS_NODE_FULL;
        if (!local_full || remote_full)
        {
            config_reload_runtime_t *reload = &g_state.config_reload;
            reload->catchup_proof = true;
            reload->catchup_require_full_fingerprint = local_full;
            reload->catchup_voting_fingerprint = voting_fingerprint;
            reload->catchup_full_fingerprint = full_fingerprint;
            lcs_log_warn("configuration mismatch with %s: committed configuration proof received; deploy the matching file and run lcs reload", name);
        }
        snprintf(error, error_len, "configuration mismatch: peer has committed a newer resource configuration; deploy the matching config on this node and run lcs reload");
        return -1;
    }
    if (!g_state.resource_generation_enabled && !active_matches && g_state.config_reload.committed_transition)
        *transition_only = true;
    else if (!active_matches)
    {
        if (voting_fingerprint != local_voting)
            snprintf(error, error_len, "configuration mismatch: quorum settings differ; check lease_ms/renew_ms/peer_timeout_ms, node roles, and resource names/types");
        else if (compare_full && full_fingerprint != local_full)
            snprintf(error, error_len, "configuration mismatch: full-member resources differ; check groups, placement, dependencies, VIP addresses, and service units");
        else
            snprintf(error, error_len, "configuration mismatch: active and prepared resource schemas do not match");
        lcs_log_warn("configuration mismatch with node %s: active=%016llx/%016llx remote=%016llx/%016llx",
                     name, (unsigned long long)local_voting,
                     (unsigned long long)local_full,
                     (unsigned long long)voting_fingerprint,
                     (unsigned long long)full_fingerprint);
        return -1;
    }

    *node_idx = idx;
    *voting_ready = !g_state.resource_generation_enabled && ready != 0;
    return 0;
}

static int peer_queue_raw_frame(unsigned char *outbuf, size_t outbuf_cap,
                           size_t *out_off, size_t *out_len,
                           uint16_t type, uint32_t seq, const void *payload,
                           uint32_t length)
{
    if (length > LCS_MAX_FRAME)
        return -1;
    size_t frame_len = LCS_FRAME_HEADER_SIZE + (size_t)length;
    size_t queued = *out_len - *out_off;
    if (frame_len > outbuf_cap - queued)
        return -1;
    if (*out_off && queued)
        memmove(outbuf, outbuf + *out_off, queued);
    *out_off = 0;
    *out_len = queued;
    lcs_frame_header_t wire;
    wire.magic = htonl(LCS_PROTO_MAGIC);
    wire.type = htons(type);
    wire.flags = 0;
    wire.length = htonl(length);
    wire.seq = htonl(seq);
    memcpy(outbuf + *out_len, &wire, sizeof(wire));
    *out_len += sizeof(wire);
    if (length)
    {
        memcpy(outbuf + *out_len, payload, length);
        *out_len += length;
    }
    return 0;
}

static int peer_queue_frame(int epoll_fd, int node_idx, uint16_t type, uint32_t seq, const void *payload, uint32_t length)
{
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count || length > LCS_MAX_FRAME)
        return -1;
    peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->fd < 0 || !peer->outbuf || (length && !payload))
        return -1;
    unsigned char prefix[LCS_RESOURCE_FRAME_PREFIX];
    size_t prefix_length = 0;
    uint32_t body_length = length;
    if (g_state.config_application_remapping && lcs_resource_frame_type(type) &&
        !(g_state.resource_generation_enabled && type == LCS_MSG_HEARTBEAT))
        return 1;
    if (g_state.resource_generation_enabled && (type == LCS_MSG_CONFIG_RELOAD || type == LCS_MSG_CONFIG_RELOAD_COMMIT))
        return -1;
    if (g_state.resource_generation_enabled && lcs_resource_frame_type(type))
    {
        if ((!g_state.resource_generation_admitted && type != LCS_MSG_HEARTBEAT) || peer->conn_state != LCS_PEER_ESTABLISHED ||
            peer->protocol_version < LCS_PROTO_FEATURE_RESOURCE_GENERATION ||
            (!peer->resource_generation_matches && type != LCS_MSG_HEARTBEAT &&
             type != LCS_MSG_STATE_SYNC_REQ && type != LCS_MSG_STATE_SYNC_RESP))
            return 1;
        if (lcs_resource_frame_prefix(&g_state.resource_generation, g_state.instance_id, peer->instance_id,
                                         type, body_length, prefix, sizeof(prefix), &prefix_length))
            return -1;
        type = LCS_MSG_RESOURCE_FRAME;
        length += (uint32_t)prefix_length;
    }
    size_t frame_len = LCS_FRAME_HEADER_SIZE + (size_t)length;
    size_t queued = peer->out_len - peer->out_off;
    if (frame_len > LCS_PEER_OUTBUF_SIZE - queued)
    {
        lcs_log_debug3("peer %s output queue full while queuing type=%u seq=%u queued=%zu need=%zu", g_state.cfg.nodes[node_idx].name, type, seq, queued, frame_len);
        return -1;
    }
    if (peer->out_off && queued)
        memmove(peer->outbuf, peer->outbuf + peer->out_off, queued);
    peer->out_off = 0;
    peer->out_len = queued;
    lcs_frame_header_t wire;
    wire.magic = htonl(LCS_PROTO_MAGIC);
    wire.type = htons(type);
    wire.flags = 0;
    wire.length = htonl(length);
    wire.seq = htonl(seq);
    memcpy(peer->outbuf + peer->out_len, &wire, sizeof(wire));
    peer->out_len += sizeof(wire);
    if (prefix_length)
    {
        memcpy(peer->outbuf + peer->out_len, prefix, prefix_length);
        peer->out_len += prefix_length;
    }
    if (body_length)
    {
        memcpy(peer->outbuf + peer->out_len, payload, body_length);
        peer->out_len += body_length;
    }
    lcs_log_debug3("queued peer %s frame type=%u seq=%u length=%u pending_bytes=%zu",
                   g_state.cfg.nodes[node_idx].name, type, seq, length,
                   peer->out_len - peer->out_off);
    return peer_update_epoll(epoll_fd, node_idx);
}

int peer_queue_config_status(int epoll_fd, int node_idx, const void *payload, uint32_t length)
{
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count || node_idx == g_state.self_index)
        return 1;
    const peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->fd < 0 || peer->conn_state != LCS_PEER_ESTABLISHED ||
        peer->protocol_version < LCS_PROTO_FEATURE_CONFIG_STATUS)
        return 1;
    return peer_queue_frame(epoll_fd, node_idx, LCS_MSG_CONFIG_BOOTSTRAP_STATUS,
                            lcs_next_seq(), payload, length);
}

int peer_queue_config_readiness(int epoll_fd, int node_idx, uint16_t type,
                                 const void *payload, uint32_t length)
{
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count || node_idx == g_state.self_index ||
        (type != LCS_MSG_CONFIG_READINESS_QUERY && type != LCS_MSG_CONFIG_READINESS_REPLY))
        return 1;
    const peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->fd < 0 || peer->conn_state != LCS_PEER_ESTABLISHED ||
        peer->protocol_version < LCS_PROTO_FEATURE_CONFIG_READINESS)
        return 1;
    /* Both envelopes use fresh frame sequences; request correlation and replay
     * protection are carried by the daemon-instance/attempt fields. */
    return peer_queue_frame(epoll_fd, node_idx, type, lcs_next_seq(), payload, length);
}

int peer_queue_config_freeze(int epoll_fd, int node_idx, uint16_t type,
    const void *payload, uint32_t length)
{
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count || node_idx == g_state.self_index ||
        (type != LCS_MSG_CONFIG_FREEZE_QUERY && type != LCS_MSG_CONFIG_FREEZE_REPLY)) return 1;
    const peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->fd < 0 || peer->conn_state != LCS_PEER_ESTABLISHED || !peer->instance_id ||
        peer->protocol_version < LCS_PROTO_FEATURE_CONFIG_FREEZE) return 1;
    return peer_queue_frame(epoll_fd, node_idx, type, lcs_next_seq(), payload, length);
}

int peer_queue_config_transaction(int epoll_fd, int node_idx, uint16_t type,
                                   const void *payload, uint32_t length)
{
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count || node_idx == g_state.self_index ||
        type < LCS_MSG_CONFIG_TX_CONTROL || type > LCS_MSG_CONFIG_TX_END)
        return 1;
    const peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->fd < 0 || peer->conn_state != LCS_PEER_ESTABLISHED ||
        peer->protocol_version < LCS_PROTO_FEATURE_CONFIG_TRANSACTIONS)
        return 1;
    /* The caller tries again. When the other host reads slowly, a long document must
     * not take the room of heartbeats and lease requests, which cannot wait. */
    if (peer->out_len - peer->out_off >= LCS_MAX_FRAME)
        return 1;
    return peer_queue_frame(epoll_fd, node_idx, type, lcs_next_seq(), payload, length);
}

int peer_queue_simple_resp(int epoll_fd, int node_idx, uint32_t seq, uint16_t type, int32_t status, const char *msg)
{
    unsigned char payload[256];
    size_t len = 0;
    if (lcs_encode_simple_resp(payload, sizeof(payload), &len, status, msg) != 0)
        return -1;
        
    return peer_queue_frame(epoll_fd, node_idx, type, seq, payload, (uint32_t)len);
}

static int peer_flush_output(int epoll_fd, int node_idx)
{
    peer_runtime_t *peer = &g_state.peers[node_idx];
    while (peer->out_off < peer->out_len)
    {
        ssize_t n = write(peer->fd, peer->outbuf + peer->out_off, peer->out_len - peer->out_off);
        if (n > 0)
        {
            peer->out_off += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return peer_update_epoll(epoll_fd, node_idx);
        lcs_log_debug3("peer %s write failed: %s", g_state.cfg.nodes[node_idx].name, n == 0 ? "short write" : strerror(errno));
        return -1;
    }
    peer->out_off = 0;
    peer->out_len = 0;
    return peer_update_epoll(epoll_fd, node_idx);
}

static int peer_handle_connect_ready(int epoll_fd, int node_idx)
{
    peer_runtime_t *peer = &g_state.peers[node_idx];
    int so_error = 0;
    socklen_t len = sizeof(so_error);
    if (getsockopt(peer->fd, SOL_SOCKET, SO_ERROR, &so_error, &len) != 0 || so_error != 0)
    {
        errno = so_error ? so_error : errno;
        lcs_log_debug3("peer %s outbound connect failed: %s",
                       g_state.cfg.nodes[node_idx].name, strerror(errno));
        return -1;
    }
    lcs_log_debug3("peer %s outbound connect completed", g_state.cfg.nodes[node_idx].name);
    return peer_queue_outbound_hello(epoll_fd, node_idx);
}

static int handshake_update_epoll(int epoll_fd, int slot_idx)
{
    inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
    if (!hs->active || hs->fd < 0)
        return -1;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP;
    if (hs->out_len > hs->out_off)
        ev.events |= EPOLLOUT;
    ev.data.u32 = handshake_epoll_id(slot_idx);
    return epoll_ctl(epoll_fd, EPOLL_CTL_MOD, hs->fd, &ev);
}

void handshake_close(int epoll_fd, int slot_idx, const char *reason)
{
    inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
    if (!hs->active)
        return;
    lcs_log_debug3("closing inbound handshake slot=%d fd=%d reason=%s in=%zu out=%zu",
                   slot_idx, hs->fd, reason ? reason : "-",
                   hs->in_len, hs->out_len > hs->out_off ? hs->out_len - hs->out_off : 0);
    if (hs->fd >= 0)
    {
        epoll_ctl(epoll_fd, EPOLL_CTL_DEL, hs->fd, NULL);
        close(hs->fd);
    }
    handshake_free_buffers(hs);
    memset(hs, 0, sizeof(*hs));
    hs->fd = -1;
    hs->node_idx = -1;
}

static int handshake_promote(int epoll_fd, int slot_idx)
{
    inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
    int fd = hs->fd;
    int node_idx = hs->node_idx;
    uint64_t instance_id = hs->instance_id;
    bool voting_ready = hs->voting_ready;
    uint16_t protocol_version = hs->protocol_version;
    if (fd < 0 || node_idx < 0)
        return -1;
    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, NULL);
    hs->active = false;
    hs->fd = -1;
    peer_mark_seen(node_idx, instance_id);
    handshake_free_buffers(hs);
    hs->in_len = 0;
    hs->out_off = 0;
    hs->out_len = 0;
    if (peer_register_connection(epoll_fd, node_idx, fd, false) != 0)
    {
        close(fd);
        return -1;
    }
    g_state.peers[node_idx].voting_ready = voting_ready;
    g_state.peers[node_idx].protocol_version = protocol_version;
    return 0;
}

static int handshake_flush_output(int epoll_fd, int slot_idx)
{
    inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
    while (hs->out_off < hs->out_len)
    {
        ssize_t n = write(hs->fd, hs->outbuf + hs->out_off, hs->out_len - hs->out_off);
        if (n > 0)
        {
            hs->out_off += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return handshake_update_epoll(epoll_fd, slot_idx);
        return -1;
    }
    hs->out_off = 0;
    hs->out_len = 0;
    if (hs->reject_after_flush)
    {
        handshake_close(epoll_fd, slot_idx, "HELLO rejected");
        return 0;
    }
    return handshake_promote(epoll_fd, slot_idx);
}

static int handshake_reject(int epoll_fd, int slot_idx, uint32_t seq, const char *message)
{
    inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
    unsigned char payload[512];
    size_t payload_len = 0;
    lcs_log_warn("rejecting peer HELLO: %s", message);
    if (lcs_encode_simple_resp(payload, sizeof(payload), &payload_len, -1, message) != 0 ||
        peer_queue_raw_frame(hs->outbuf, LCS_PEER_INBUF_SIZE, &hs->out_off, &hs->out_len,
                             LCS_MSG_ERROR, seq, payload, (uint32_t)payload_len) != 0)
        return -1;
    hs->reject_after_flush = true;
    return handshake_flush_output(epoll_fd, slot_idx);
}

/* A host which was removed while it was away still believes in its old list. */
static int handshake_tell_removed(int epoll_fd, int slot_idx, uint32_t seq, const char *message)
{
    inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
    unsigned char payload[64];
    lcs_buf_writer_t w;
    lcs_buf_writer_init(&w, payload, sizeof(payload));
    lcs_log_info("telling a removed host to leave: %s", message);
    if (lcs_buf_put_fixed_string(&w, g_state.cfg.cluster_uuid, LCS_UUID_SIZE) != 0 ||
        lcs_buf_put_u64(&w, g_state.resource_generation.revision) != 0 ||
        lcs_buf_put_u32(&w, g_state.cfg.next_host_id) != 0 ||
        peer_queue_raw_frame(hs->outbuf, LCS_PEER_INBUF_SIZE, &hs->out_off, &hs->out_len,
                             LCS_MSG_HOST_REMOVED, seq, payload, (uint32_t)w.len) != 0)
        return -1;
    hs->reject_after_flush = true;
    return handshake_flush_output(epoll_fd, slot_idx);
}

/* Without a majority nothing contradicts the notice. With one, this host
 * learns the decision itself. */
static void peer_receive_removed(int node_idx, const void *payload, size_t length)
{
    lcs_config_runtime_t *runtime = &g_state.config_runtime;
    lcs_buf_reader_t r;
    lcs_buf_reader_init(&r, payload, length);
    char uuid[LCS_UUID_SIZE];
    uint64_t revision;
    uint32_t next_id;
    if (lcs_buf_get_fixed_string(&r, uuid, sizeof(uuid), LCS_UUID_SIZE) != 0 || lcs_buf_get_u64(&r, &revision) != 0 ||
        lcs_buf_get_u32(&r, &next_id) != 0 || r.off != r.len || !revision || !runtime->base || cluster_has_quorum())
        return;
    if (runtime->base->dynamic_hosts)
    {
        /* Numbers are never used again. A list which reached this one and does not
         * contain it was changed later, whatever its revision after a forced removal;
         * otherwise it is merely older than this host. */
        int self = lcs_config_self_index(runtime->base);
        if (strcmp(uuid, g_state.cfg.cluster_uuid) != 0 || self < 0 || runtime->base->nodes[self].id >= next_id)
            return;
    } else if (!runtime->requires_recovery || revision <= runtime->agreement.committed.revision)
        return; /* A host which did not finish the conversion knows neither UUID nor number yet. */
    lcs_log_warn("%s says that this host was removed from the cluster (revision %llu)",
                 g_state.cfg.nodes[node_idx].name, (unsigned long long)revision);
    runtime->removed_revision = revision;
}

static int handshake_process_frame(int epoll_fd, int slot_idx, const lcs_frame_header_t *hdr, const unsigned char *payload)
{
    inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
    if (hdr->type == LCS_MSG_PAIR_QUERY && g_state.self_index >= 0)
    {
        const lcs_node_config_t *self = &g_state.cfg.nodes[g_state.self_index];
        char *answer = lcs_pairing_answer(&g_state.cfg, self->name, self->pair_key, g_state.cfg.cluster_uuid, NULL,
                                          payload, hdr->length);
        int queued = !answer ? -1 : peer_queue_raw_frame(hs->outbuf, LCS_PEER_INBUF_SIZE, &hs->out_off, &hs->out_len,
                                                        LCS_MSG_PAIR_INFO, hdr->seq, answer, (uint32_t)strlen(answer));
        free(answer);
        uint64_t revision = lcs_pairing_removed(&g_state.cfg, self->id, payload, hdr->length);
        if (revision && !cluster_has_quorum())
        {
            lcs_log_warn("this host was removed from the cluster (revision %llu), according to lcs host add", (unsigned long long)revision);
            g_state.config_runtime.removed_revision = revision;
        }
        hs->reject_after_flush = true;
        return queued ? -1 : handshake_flush_output(epoll_fd, slot_idx);
    }
    if (hdr->type != LCS_MSG_HELLO)
    {
        lcs_log_warn("peer client sent message type %u before HELLO", hdr->type);
        return -1;
    }
    int node_idx = -1;
    uint64_t instance_id = 0;
    uint8_t mode = 0;
    bool voting_ready = false;
    uint16_t protocol_version = 0;
    bool transition_only = false;
    char hello_error[512];
    if (peer_decode_hello(payload, hdr->length, (const struct sockaddr *)&hs->source_address,
                          &node_idx, &instance_id,
                          &mode, &voting_ready, &protocol_version,
                          &transition_only,
                          hello_error, sizeof(hello_error)) != 0)
    {
        return g_hello_from_removed_host ? handshake_tell_removed(epoll_fd, slot_idx, hdr->seq, hello_error) :
            handshake_reject(epoll_fd, slot_idx, hdr->seq, hello_error);
    }
    if (node_idx == g_state.self_index)
    {
        lcs_log_debug("rejecting persistent connection from self");
        return -1;
    }
    if (node_idx > g_state.self_index)
    {
        lcs_log_debug("rejecting inbound persistent connection from %s; lower node owns outbound side",
                      g_state.cfg.nodes[node_idx].name);
        return -1;
    }
    if (peer_validate_instance_for_hello(node_idx, instance_id) != 0)
    {
        lcs_log_debug("rejecting stale inbound HELLO from %s", g_state.cfg.nodes[node_idx].name);
        return -1;
    }
    unsigned char resp[LCS_MAX_FRAME];
    size_t resp_len = 0;
    if (peer_encode_hello(resp, sizeof(resp), &resp_len, mode) != 0 ||
        peer_queue_raw_frame(hs->outbuf, LCS_PEER_INBUF_SIZE, &hs->out_off, &hs->out_len,
                        LCS_MSG_HELLO_ACK, hdr->seq, resp, (uint32_t)resp_len) != 0)
        return -1;
    hs->node_idx = node_idx;
    hs->instance_id = instance_id;
    hs->voting_ready = voting_ready;
    hs->protocol_version = protocol_version;
    if (transition_only)
        hs->reject_after_flush = true;
    lcs_log_debug3("inbound HELLO accepted from %s slot=%d seq=%u", g_state.cfg.nodes[node_idx].name, slot_idx, hdr->seq);
    return handshake_flush_output(epoll_fd, slot_idx);
}

static int handshake_parse_frames(int epoll_fd, int slot_idx)
{
    inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
    if (hs->in_len < LCS_FRAME_HEADER_SIZE)
        return 0;
    lcs_frame_header_t wire;
    memcpy(&wire, hs->inbuf, sizeof(wire));
    lcs_frame_header_t hdr;
    hdr.magic = ntohl(wire.magic);
    hdr.type = ntohs(wire.type);
    hdr.flags = ntohs(wire.flags);
    hdr.length = ntohl(wire.length);
    hdr.seq = ntohl(wire.seq);
    if (hdr.magic != LCS_PROTO_MAGIC || hdr.flags != 0 || hdr.length > LCS_MAX_FRAME)
        return -1;
    size_t frame_len = LCS_FRAME_HEADER_SIZE + (size_t)hdr.length;
    if (hs->in_len < frame_len)
        return 0;
    return handshake_process_frame(epoll_fd, slot_idx, &hdr,
                                   hs->inbuf + LCS_FRAME_HEADER_SIZE);
}

static void handshake_handle_event(int epoll_fd, int slot_idx, uint32_t events)
{
    inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
    if (!hs->active)
        return;
    if (events & (EPOLLHUP | EPOLLRDHUP | EPOLLERR))
    {
        handshake_close(epoll_fd, slot_idx, "connection closed");
        return;
    }
    if ((events & EPOLLOUT) && handshake_flush_output(epoll_fd, slot_idx) != 0)
    {
        handshake_close(epoll_fd, slot_idx, "write failed");
        return;
    }
    if (!(events & EPOLLIN) || !hs->active)
        return;
    for (;;)
    {
        if (hs->in_len == LCS_PEER_INBUF_SIZE)
        {
            handshake_close(epoll_fd, slot_idx, "input buffer full");
            return;
        }
        ssize_t n = read(hs->fd, hs->inbuf + hs->in_len, LCS_PEER_INBUF_SIZE - hs->in_len);
        if (n > 0)
        {
            hs->in_len += (size_t)n;
            if (handshake_parse_frames(epoll_fd, slot_idx) != 0)
            {
                handshake_close(epoll_fd, slot_idx, "invalid handshake");
                return;
            }
            if (!hs->active || hs->out_len > hs->out_off)
                return;
            continue;
        }
        if (n == 0)
        {
            handshake_close(epoll_fd, slot_idx, "connection closed");
            return;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        if (errno == EINTR)
            continue;
        handshake_close(epoll_fd, slot_idx, "read failed");
        return;
    }
}

static const char *peer_error_message(const void *payload, size_t len, char *buf, size_t buf_len)
{
    int32_t status = -1;
    if (lcs_decode_simple_resp(payload, len, &status, buf, buf_len) == 0 && *buf)
        return buf;
    snprintf(buf, buf_len, "undecodable error payload length=%zu", len);
    return buf;
}

static size_t peer_inflight_count(const peer_runtime_t *peer)
{
    size_t count = 0;
    for (size_t i = 0; i < LCS_MAX_PEER_RPC_INFLIGHT; i++)
    {
        if (peer->in_flight[i].active)
            count++;
    }
    return count;
}

static void peer_clear_rpc(peer_rpc_runtime_t *rpc)
{
    memset(rpc, 0, sizeof(*rpc));
}

/* The operation no longer needs the answers; late ones are ignored. */
void peer_detach_rpcs_by_context(void *callback_ctx)
{
    if (!callback_ctx)
        return;
    for (size_t node = 0; node < g_state.cfg.node_count; node++)
    {
        for (size_t i = 0; i < LCS_MAX_PEER_RPC_INFLIGHT; i++)
        {
            peer_rpc_runtime_t *rpc = &g_state.peers[node].in_flight[i];
            if (rpc->active && rpc->callback_ctx == callback_ctx)
                peer_clear_rpc(rpc);
        }
    }
}

static void peer_complete_rpc(peer_rpc_runtime_t *rpc, int status)
{
    rpc->status = status;
    rpc->done = true;
    if (rpc->callback)
    {
        uint32_t len = rpc->resp_len ? *rpc->resp_len : 0;
        rpc->callback(rpc->callback_ctx, status, rpc->resp_payload, len);
        peer_clear_rpc(rpc);
    }
}

static peer_rpc_runtime_t *peer_find_rpc_by_seq(peer_runtime_t *peer, uint32_t seq)
{
    for (size_t i = 0; i < LCS_MAX_PEER_RPC_INFLIGHT; i++)
    {
        if (peer->in_flight[i].active && peer->in_flight[i].seq == seq)
            return &peer->in_flight[i];
    }
    return NULL;
}

static peer_rpc_runtime_t *peer_find_rpc(peer_runtime_t *peer, uint32_t seq, uint16_t expected_type)
{
    peer_rpc_runtime_t *rpc = peer_find_rpc_by_seq(peer, seq);
    if (!rpc || rpc->expected_type != expected_type)
        return NULL;
    return rpc;
}

static peer_rpc_runtime_t *peer_register_rpc(peer_runtime_t *peer, int peer_idx,
                                             uint16_t req_type,
                                             uint16_t expected_type,
                                             uint64_t deadline_ms,
                                             unsigned char *resp_payload,
                                             size_t resp_cap,
                                             uint32_t *resp_len,
                                             peer_rpc_callback_t callback,
                                             void *callback_ctx)
{
    for (size_t i = 0; i < LCS_MAX_PEER_RPC_INFLIGHT; i++)
    {
        peer_rpc_runtime_t *rpc = &peer->in_flight[i];
        if (rpc->active)
            continue;
        peer_clear_rpc(rpc);
        rpc->active = true;
        rpc->peer_idx = peer_idx;
        rpc->seq = lcs_next_seq();
        rpc->req_type = req_type;
        rpc->expected_type = expected_type;
        rpc->deadline_ms = deadline_ms;
        rpc->resp_payload = resp_payload;
        rpc->resp_cap = resp_cap;
        rpc->resp_len = resp_len;
        rpc->callback = callback;
        rpc->callback_ctx = callback_ctx;
        if (resp_len)
            *resp_len = 0;
        return rpc;
    }
    return NULL;
}

static void peer_fail_inflight_rpcs(peer_runtime_t *peer)
{
    for (size_t i = 0; i < LCS_MAX_PEER_RPC_INFLIGHT; i++)
    {
        peer_rpc_runtime_t *rpc = &peer->in_flight[i];
        if (rpc->active && !rpc->done)
            peer_complete_rpc(rpc, -1);
    }
}

/* Keep configuration traffic and the byte stream intact. Partially sent old
 * resource frames must drain in order; their generation envelope fences them. */
void peer_invalidate_resource_rpcs(void)
{
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
        for (size_t j = 0; j < LCS_MAX_PEER_RPC_INFLIGHT; j++)
        {
            peer_rpc_runtime_t *rpc = &g_state.peers[i].in_flight[j];
            if (rpc->active && !rpc->done && lcs_resource_frame_type(rpc->req_type))
                peer_complete_rpc(rpc, -1);
        }
}

static void peer_reset_sequence_cache(peer_runtime_t *peer)
{
    memset(peer->seen_request_seqs, 0, sizeof(peer->seen_request_seqs));
    peer->seen_request_pos = 0;
}

static int peer_remember_request_sequence(int source_node_idx, const lcs_frame_header_t *hdr)
{
    if (source_node_idx < 0 || (size_t)source_node_idx >= g_state.cfg.node_count ||
        !peer_is_request_type(hdr->type))
        return 0;
    peer_runtime_t *peer = &g_state.peers[source_node_idx];
    for (size_t i = 0; i < LCS_SEQ_CACHE_SIZE; i++)
    {
        if (peer->seen_request_seqs[i] == hdr->seq)
        {
            lcs_log_debug("rejecting duplicate peer request from %s seq=%u type=%u",
                          g_state.cfg.nodes[source_node_idx].name, hdr->seq, hdr->type);
            return -1;
        }
    }
    peer->seen_request_seqs[peer->seen_request_pos] = hdr->seq;
    peer->seen_request_pos = (peer->seen_request_pos + 1) % LCS_SEQ_CACHE_SIZE;
    return 0;
}

static int peer_handle_request_frame(int epoll_fd, int source_node_idx, const lcs_frame_header_t *hdr, unsigned char *payload)
{
    size_t len = 0;
    if ((hdr->type == LCS_MSG_CONFIG_RELOAD || hdr->type == LCS_MSG_CONFIG_RELOAD_COMMIT) && g_state.peers[source_node_idx].protocol_version < LCS_PROTO_FEATURE_RESOURCE_RELOAD)
    {
        peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_ERROR, -1, "message requires a newer negotiated protocol");
        return -1;
    }
    if (hdr->type == LCS_MSG_CONFIG_BOOTSTRAP_STATUS &&
        g_state.peers[source_node_idx].protocol_version < LCS_PROTO_FEATURE_CONFIG_STATUS)
        return -1;
    if ((hdr->type == LCS_MSG_CONFIG_READINESS_QUERY || hdr->type == LCS_MSG_CONFIG_READINESS_REPLY) &&
        g_state.peers[source_node_idx].protocol_version < LCS_PROTO_FEATURE_CONFIG_READINESS)
        return -1;
    if (hdr->type >= LCS_MSG_CONFIG_TX_CONTROL && hdr->type <= LCS_MSG_CONFIG_TX_END &&
        g_state.peers[source_node_idx].protocol_version < LCS_PROTO_FEATURE_CONFIG_TRANSACTIONS)
        return -1;
    if ((hdr->type == LCS_MSG_CONFIG_FREEZE_QUERY || hdr->type == LCS_MSG_CONFIG_FREEZE_REPLY) &&
        g_state.peers[source_node_idx].protocol_version < LCS_PROTO_FEATURE_CONFIG_FREEZE)
        return -1;
    if (hdr->seq == 0)
    {
        peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_ERROR, -1, "invalid sequence");
        return -1;
    }
    if (peer_remember_request_sequence(source_node_idx, hdr) != 0)
    {
        peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_ERROR, -1, "duplicate request sequence");
        return -1;
    }
    switch (hdr->type)
    {
        case LCS_MSG_CONFIG_FREEZE_QUERY:
        case LCS_MSG_CONFIG_FREEZE_REPLY:
            return config_peer_receive_freeze(epoll_fd, source_node_idx, hdr->type, payload, hdr->length);
        case LCS_MSG_CONFIG_BOOTSTRAP_STATUS:
            return config_peer_receive(source_node_idx, payload, hdr->length);
        case LCS_MSG_CONFIG_READINESS_QUERY:
        case LCS_MSG_CONFIG_READINESS_REPLY:
            return config_peer_receive_readiness(epoll_fd, source_node_idx, hdr->type, payload, hdr->length);
        case LCS_MSG_CONFIG_TX_CONTROL:
        case LCS_MSG_CONFIG_TX_BEGIN:
        case LCS_MSG_CONFIG_TX_CHUNK:
        case LCS_MSG_CONFIG_TX_END:
            return config_peer_receive_transaction(epoll_fd, source_node_idx, hdr->type, payload, hdr->length);
        case LCS_MSG_HEARTBEAT:
        {
            lcs_buf_reader_t reader;
            uint8_t voting_ready = 0;
            lcs_buf_reader_init(&reader, payload, hdr->length);
            if (lcs_buf_get_u8(&reader, &voting_ready) != 0 || reader.off != reader.len || voting_ready > 1)
                return -1;
            g_state.peers[source_node_idx].voting_ready = voting_ready != 0;
            return 0;
        }
        case LCS_MSG_STATE_SYNC_REQ:
            if (!hdr->length || cluster_apply_state(payload, hdr->length, source_node_idx) != 0)
            {
                peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_ERROR, -1, "failed to apply state");
                return -1;
            }
            g_state.peers[source_node_idx].initial_sync_complete = true;
            unsigned char state_payload[LCS_MAX_FRAME];
            if (cluster_encode_state(state_payload, sizeof(state_payload), &len) != 0)
            {
                peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_ERROR, -1, "failed to encode state");
                return -1;
            }
            return peer_queue_frame(epoll_fd, source_node_idx, LCS_MSG_STATE_SYNC_RESP, hdr->seq, state_payload, (uint32_t)len);
        case LCS_MSG_LEASE_REQ:
        case LCS_MSG_LEASE_RENEW:
        case LCS_MSG_LEASE_RELEASE:
            if (lease_accept_message(hdr->type, payload, hdr->length, source_node_idx) == 0)
                return peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_LEASE_ACK, 0, "ok");

            return peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_LEASE_ACK, -1, "lease rejected");
        case LCS_MSG_LEASE_COMMIT:
            return lease_apply_commit(payload, hdr->length, source_node_idx, epoll_fd);
        case LCS_MSG_OWNER_RELEASE_REQ:
        {
            int release_rc = lease_handle_owner_release_request(payload, hdr->length, source_node_idx, hdr->seq, epoll_fd);
            if (release_rc > 0)
                return 0;
            if (release_rc == 0)
                return peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_OWNER_RELEASE_RESP, 0, "ok");

            return peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_OWNER_RELEASE_RESP, -1, "owner release rejected");
        }
        case LCS_MSG_MOVE_REQ:
            move_start_peer_request(epoll_fd, source_node_idx, hdr->seq, payload, hdr->length);
            return 0;
        case LCS_MSG_CONFIG_RELOAD:
            return config_reload_handle_announcement(payload, hdr->length, source_node_idx);
        case LCS_MSG_CONFIG_RELOAD_COMMIT:
            return config_reload_handle_commit(payload, hdr->length, source_node_idx);
        default:
            peer_queue_simple_resp(epoll_fd, source_node_idx, hdr->seq, LCS_MSG_ERROR, -1, "unsupported peer message");
            return -1;
    }
}

static void peer_mark_seen(int node_idx, uint64_t instance_id)
{
    if (node_idx == g_state.self_index || node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count)
        return;

    bool was_online = g_state.peers[node_idx].online;
    if (g_state.peers[node_idx].instance_id != 0 && g_state.peers[node_idx].instance_id != instance_id)
    {
        peer_reset_sequence_cache(&g_state.peers[node_idx]);
        g_state.peers[node_idx].voting_ready = false;
        g_state.peers[node_idx].initial_sync_complete = false;
    }

    g_state.peers[node_idx].online = true;
    g_state.peers[node_idx].instance_id = instance_id;
    g_state.peers[node_idx].last_seen_ms = lcs_now_ms();
    g_state.peers[node_idx].backoff_ms = 0;
    if (!was_online)
        lcs_log_info("peer %s online instance=%llu", g_state.cfg.nodes[node_idx].name, (unsigned long long)instance_id);
}

static int peer_validate_instance_for_hello(int node_idx, uint64_t instance_id)
{
    if (node_idx == g_state.self_index || node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count)
        return -1;
    const peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->conn_state == LCS_PEER_ESTABLISHED && peer->instance_id != 0 && peer->instance_id != instance_id)
        return -1;
    return 0;
}

static void peer_mark_sync_failed(int node_idx)
{
    if (node_idx == g_state.self_index || node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count)
        return;
    peer_runtime_t *peer = &g_state.peers[node_idx];
    uint64_t now = lcs_now_ms();
    if (peer->online && now - peer->last_seen_ms > g_state.cfg.peer_timeout_ms)
    {
        lcs_log_info("peer %s offline", g_state.cfg.nodes[node_idx].name);
        peer->online = false;
    }
    /* Members close sessions on purpose when they install definitions. Rejoin
     * quickly: running resources live on leases which are not renewed meanwhile. */
    uint32_t next_backoff = peer->backoff_ms ? peer->backoff_ms * 2u : g_state.config_application_fenced ? 100u : 1000u;
    if (next_backoff > g_state.cfg.peer_timeout_ms)
        next_backoff = g_state.cfg.peer_timeout_ms;
    peer->backoff_ms = next_backoff;
    peer->next_connect_attempt_ms = now + next_backoff;
}

/* An address works if the host behind it completed the handshake: something else
 * may accept connections as well. Try the others before the next pause. */
static void peer_address_failed(peer_runtime_t *peer)
{
    if (peer->resolved_addr_count < 2)
        return;
    peer->connect_addr_index = (peer->connect_addr_index + 1) % peer->resolved_addr_count;
    if (++peer->failed_addr_count < peer->resolved_addr_count)
        peer->next_connect_attempt_ms = 0;
    else
        peer->failed_addr_count = 0;
}

void peer_close_connection(int epoll_fd, int node_idx, bool mark_offline, const char *reason)
{
    if (node_idx == g_state.self_index || node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count)
        return;
    peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->fd >= 0)
    {
        lcs_log_debug3("closing peer %s fd=%d mark_offline=%s reason=%s inflight=%zu out_bytes=%zu in_bytes=%zu",
                       g_state.cfg.nodes[node_idx].name, peer->fd,
                       mark_offline ? "true" : "false", reason ? reason : "-",
                       peer_inflight_count(peer),
                       peer->out_len > peer->out_off ? peer->out_len - peer->out_off : 0,
                       peer->in_len);
        epoll_ctl(epoll_fd, EPOLL_CTL_DEL, peer->fd, NULL);
        close(peer->fd);
        peer->fd = -1;
    }
    peer_free_buffers(peer);
    peer_fail_inflight_rpcs(peer);
    bool address_failed = mark_offline && (peer->conn_state == LCS_PEER_CONNECTING || peer->conn_state == LCS_PEER_HELLO_SENT);
    uint32_t backoff_ms = peer->backoff_ms;
    peer->outbound = false;
    peer->conn_state = LCS_PEER_DISCONNECTED;
    peer->start_failed_mask = 0;
    peer->start_trouble_mask = 0;
    peer->connect_deadline_ms = 0;
    peer->hello_seq = 0;
    peer->in_len = 0;
    peer->out_off = 0;
    peer->out_len = 0;
    peer->next_heartbeat_ms = 0;
    peer->state_sync_pending = false;
    peer->initial_sync_complete = false;
    peer->resource_generation_known = false;
    peer->resource_generation_matches = false;
    memset(&peer->resource_generation, 0, sizeof(peer->resource_generation));
    peer->config_status_known = false;
    lcs_config_transactions_disconnect(&g_state.config_transactions, (size_t)node_idx);
    peer->config_status_sent = 0;
    memset(&peer->config_status, 0, sizeof(peer->config_status));
    peer->voting_ready = false;
    if (mark_offline && peer->online)
    {
        peer->online = false;
        lcs_log_info("peer %s offline%s%s", g_state.cfg.nodes[node_idx].name, reason ? ": " : "", reason ? reason : "");
    }

    if (mark_offline)
        peer_mark_sync_failed(node_idx);
    if (address_failed)
    {
        peer_address_failed(peer);
        if (!peer->next_connect_attempt_ms)
            peer->backoff_ms = backoff_ms;
    }
}

static int peer_register_connection(int epoll_fd, int node_idx, int fd, bool outbound)
{
    peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->fd >= 0)
        peer_close_connection(epoll_fd, node_idx, false, "duplicate session replaced");
    if (peer_ensure_buffers(peer) != 0 || lcs_set_fd_nonblocking(fd) != 0 || lcs_add_epoll_fd(epoll_fd, fd, peer_epoll_id(node_idx)) != 0)
    {
        peer_free_buffers(peer);
        return -1;
    }
    peer->fd = fd;
    peer->conn_state = LCS_PEER_ESTABLISHED;
    peer->outbound = outbound;
    peer->in_len = 0;
    peer->out_off = 0;
    peer->out_len = 0;
    peer->connect_deadline_ms = 0;
    peer->hello_seq = 0;
    peer->state_sync_pending = true;
    peer->initial_sync_complete = false;
    peer->resource_generation_known = false;
    peer->resource_generation_matches = false;
    memset(&peer->resource_generation, 0, sizeof(peer->resource_generation));
    peer->next_heartbeat_ms = lcs_now_ms() + peer_heartbeat_interval_ms(node_idx);
    lcs_log_debug("peer %s persistent connection established direction=%s", g_state.cfg.nodes[node_idx].name, outbound ? "outbound" : "inbound");
    return 0;
}

static int peer_queue_outbound_hello(int epoll_fd, int node_idx)
{
    unsigned char hello[LCS_MAX_FRAME];
    size_t hello_len = 0;
    peer_runtime_t *peer = &g_state.peers[node_idx];
    peer->hello_seq = lcs_next_seq();
    if (peer_encode_hello(hello, sizeof(hello), &hello_len, LCS_HELLO_MODE_PERSISTENT) != 0 ||
        peer_queue_frame(epoll_fd, node_idx, LCS_MSG_HELLO, peer->hello_seq,
                         hello, (uint32_t)hello_len) != 0)
        return -1;
    peer->conn_state = LCS_PEER_HELLO_SENT;
    lcs_log_debug3("peer %s HELLO queued seq=%u", g_state.cfg.nodes[node_idx].name, peer->hello_seq);
    return 0;
}

static int peer_complete_outbound_hello(int epoll_fd, int node_idx, const lcs_frame_header_t *hdr, const unsigned char *payload)
{
    peer_runtime_t *peer = &g_state.peers[node_idx];
    if (hdr->type != LCS_MSG_HELLO_ACK || hdr->seq != peer->hello_seq)
    {
        if (hdr->type == LCS_MSG_HOST_REMOVED && hdr->seq == peer->hello_seq)
            peer_receive_removed(node_idx, payload, hdr->length);
        else if (hdr->type == LCS_MSG_ERROR)
        {
            char msg[512];
            lcs_log_warn("persistent peer %s rejected HELLO: %s",
                         g_state.cfg.nodes[node_idx].name,
                         peer_error_message(payload, hdr->length, msg, sizeof(msg)));
        } else
        {
            lcs_log_debug("persistent peer %s invalid HELLO_ACK: type=%u seq=%u expected_type=%u expected_seq=%u",
                          g_state.cfg.nodes[node_idx].name, hdr->type, hdr->seq,
                          LCS_MSG_HELLO_ACK, peer->hello_seq);
        }
        return -1;
    }
    int remote_idx = -1;
    uint64_t instance_id = 0;
    uint8_t mode = 0;
    bool voting_ready = false;
    uint16_t protocol_version = 0;
    bool transition_only = false;
    char hello_error[512];
    if (peer_decode_hello(payload, hdr->length, NULL, &remote_idx, &instance_id,
                          &mode, &voting_ready, &protocol_version,
                          &transition_only,
                          hello_error, sizeof(hello_error)) != 0)
    {
        lcs_log_warn("persistent peer %s HELLO_ACK rejected: %s",
                     g_state.cfg.nodes[node_idx].name, hello_error);
        return -1;
    }
    if (
        peer_validate_instance_for_hello(remote_idx, instance_id) != 0 ||
        mode != LCS_HELLO_MODE_PERSISTENT ||
        remote_idx != node_idx)
    {
        lcs_log_debug("persistent peer %s invalid HELLO_ACK payload", g_state.cfg.nodes[node_idx].name);
        return -1;
    }
    if (transition_only)
        return -1;
    peer->conn_state = LCS_PEER_ESTABLISHED;
    peer->failed_addr_count = 0;
    peer->hello_seq = 0;
    peer->connect_deadline_ms = 0;
    peer_mark_seen(node_idx, instance_id);
    peer->voting_ready = voting_ready;
    peer->protocol_version = protocol_version;
    if (peer_update_epoll(epoll_fd, node_idx) != 0)
        return -1;

    lcs_log_debug("peer %s persistent connection established direction=outbound", g_state.cfg.nodes[node_idx].name);
    return 0;
}

int peer_rpc_async(int epoll_fd, int node_idx, uint16_t req_type,
                   const void *req_payload, uint32_t req_len,
                   uint16_t expected_type, unsigned char *resp_payload,
                   size_t resp_cap, uint32_t *resp_len, uint32_t timeout_ms,
                   peer_rpc_callback_t callback, void *callback_ctx)
{
    peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->fd < 0 || peer->conn_state != LCS_PEER_ESTABLISHED)
    {
        lcs_log_debug("peer %s persistent request type=%u unavailable: fd=%d state=%d inflight=%zu",
                      g_state.cfg.nodes[node_idx].name, req_type, peer->fd, peer->conn_state,
                      peer_inflight_count(peer));
        return -1;
    }
    /* A fenced legacy release may still be attempted by backend completion.
     * Refuse it before registering an RPC: queue refusal must not close the
     * separate configuration channel during freeze/application coordination. */
    if (g_state.config_application_remapping && lcs_resource_frame_type(req_type)) return -1;
    if (g_state.resource_generation_enabled && lcs_resource_frame_type(req_type) &&
        (!g_state.resource_generation_admitted || !peer->resource_generation_matches ||
         peer->protocol_version < LCS_PROTO_FEATURE_RESOURCE_GENERATION))
        return -1;
    uint64_t deadline_ms = lcs_now_ms() + timeout_ms;
    peer_rpc_runtime_t *rpc = peer_register_rpc(peer, node_idx, req_type, expected_type,
                                                deadline_ms, resp_payload, resp_cap,
                                                resp_len, callback, callback_ctx);
    if (!rpc)
    {
        lcs_log_debug("peer %s persistent request type=%u unavailable: in-flight table full", g_state.cfg.nodes[node_idx].name, req_type);
        return -1;
    }

    lcs_log_debug3("peer %s registered RPC request type=%u expected=%u seq=%u deadline_ms=%llu",
                   g_state.cfg.nodes[node_idx].name, req_type, expected_type, rpc->seq,
                   (unsigned long long)deadline_ms);
    if (peer_queue_frame(epoll_fd, node_idx, req_type, rpc->seq, req_payload, req_len) != 0 || peer_flush_output(epoll_fd, node_idx) != 0)
    {
        lcs_log_debug("peer %s persistent request type=%u seq=%u queue/write failed", g_state.cfg.nodes[node_idx].name, req_type, rpc->seq);
        peer_clear_rpc(rpc); /* The caller learns it from the result, not from the callback. */
        peer_close_connection(epoll_fd, node_idx, true, "request queue/write failed");
        return -1;
    }
    return 0;
}

static int peer_send_state_sync(int epoll_fd, int node_idx)
{
    unsigned char payload[LCS_MAX_FRAME];
    size_t len = 0;
    if (cluster_encode_state(payload, sizeof(payload), &len) != 0)
        return -1;
    return peer_queue_frame(epoll_fd, node_idx, LCS_MSG_STATE_SYNC_REQ, lcs_next_seq(), payload, (uint32_t)len);
}

static int peer_send_heartbeat(int epoll_fd, int node_idx)
{
    unsigned char payload[1];
    payload[0] = g_state.voting_ready ? 1 : 0;
    return peer_queue_frame(epoll_fd, node_idx, LCS_MSG_HEARTBEAT,
                            lcs_next_seq(), payload, sizeof(payload));
}

static int peer_process_frame(int epoll_fd, int node_idx, const lcs_frame_header_t *hdr, unsigned char *payload)
{
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count || g_state.peers[node_idx].fd < 0)
        return -1;

    lcs_log_debug2("peer %s frame type=%u seq=%u length=%u", g_state.cfg.nodes[node_idx].name, hdr->type, hdr->seq, hdr->length);
    peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->conn_state == LCS_PEER_HELLO_SENT)
        return peer_complete_outbound_hello(epoll_fd, node_idx, hdr, payload);
    if (peer->conn_state != LCS_PEER_ESTABLISHED)
    {
        lcs_log_debug3("peer %s frame ignored in connection state=%d", g_state.cfg.nodes[node_idx].name, peer->conn_state);
        return -1;
    }
    peer_mark_seen(node_idx, g_state.peers[node_idx].instance_id);
    lcs_frame_header_t decoded;
    const void *body;
    int admitted = peer_decode_resource_frame(node_idx, hdr, payload, &decoded, &body);
    if (admitted)
        return admitted < 0 ? -1 : 0;
    hdr = &decoded;
    payload = (unsigned char *)body;
    if (peer_is_request_type(hdr->type))
        return peer_handle_request_frame(epoll_fd, node_idx, hdr, payload);

    peer_rpc_runtime_t *rpc = peer_find_rpc(peer, hdr->seq, hdr->type);
    if (rpc)
    {
        uint32_t seq = hdr->seq;
        uint16_t type = hdr->type;
        size_t resp_cap = rpc->resp_cap;
        if (hdr->length > resp_cap)
        {
            peer_complete_rpc(rpc, -1);
            lcs_log_warn("peer %s invalid RPC response: type=%u seq=%u length=%u buffer=%zu",
                         g_state.cfg.nodes[node_idx].name, hdr->type, hdr->seq, hdr->length,
                         resp_cap);
            return -1;
        }
        if (hdr->length)
            memcpy(rpc->resp_payload, payload, hdr->length);
        if (rpc->resp_len)
            *rpc->resp_len = hdr->length;
        peer_complete_rpc(rpc, 0);
        lcs_log_debug3("peer %s completed RPC seq=%u type=%u", g_state.cfg.nodes[node_idx].name, seq, type);
        return 0;
    }
    peer_rpc_runtime_t *same_seq_rpc = peer_find_rpc_by_seq(peer, hdr->seq);
    if (same_seq_rpc)
    {
        uint16_t expected_type = same_seq_rpc->expected_type;
        peer_complete_rpc(same_seq_rpc, -1);
        lcs_log_warn("peer %s invalid RPC response: type=%u seq=%u expected_type=%u",
                     g_state.cfg.nodes[node_idx].name, hdr->type, hdr->seq,
                     expected_type);
        return -1;
    }
    if (hdr->type == LCS_MSG_STATE_SYNC_RESP)
    {
        if (cluster_apply_state(payload, hdr->length, node_idx) != 0)
            return -1;
        peer->initial_sync_complete = true;
        return 0;
    }

    if (hdr->type == LCS_MSG_LEASE_ACK || hdr->type == LCS_MSG_OWNER_RELEASE_RESP || hdr->type == LCS_MSG_MOVE_RESP)
    {
        lcs_log_debug2("peer %s answered finished request seq=%u type=%u", g_state.cfg.nodes[node_idx].name, hdr->seq, hdr->type);
        return 0;
    }

    lcs_log_warn("peer %s unexpected response frame: type=%u seq=%u length=%u inflight=%zu",
                 g_state.cfg.nodes[node_idx].name, hdr->type, hdr->seq, hdr->length,
                 peer_inflight_count(peer));
    return -1;
}

static int peer_parse_frames(int epoll_fd, int node_idx)
{
    peer_runtime_t *peer = &g_state.peers[node_idx];
    size_t off = 0;
    while (peer->in_len - off >= LCS_FRAME_HEADER_SIZE)
    {
        lcs_frame_header_t wire;
        memcpy(&wire, peer->inbuf + off, sizeof(wire));
        lcs_frame_header_t hdr;
        hdr.magic = ntohl(wire.magic);
        hdr.type = ntohs(wire.type);
        hdr.flags = ntohs(wire.flags);
        hdr.length = ntohl(wire.length);
        hdr.seq = ntohl(wire.seq);
        if (hdr.magic != LCS_PROTO_MAGIC || hdr.flags != 0 || hdr.length > LCS_MAX_FRAME)
        {
            lcs_log_debug3("peer %s invalid frame header magic=0x%08x flags=0x%04x length=%u",
                           g_state.cfg.nodes[node_idx].name, hdr.magic, hdr.flags, hdr.length);
            return -1;
        }
        size_t frame_len = LCS_FRAME_HEADER_SIZE + (size_t)hdr.length;
        if (peer->in_len - off < frame_len)
            break;
        if (peer_process_frame(epoll_fd, node_idx, &hdr, peer->inbuf + off + LCS_FRAME_HEADER_SIZE) != 0)
        {
            lcs_log_debug("peer %s sent an unacceptable message: type=%u seq=%u length=%u",
                          g_state.cfg.nodes[node_idx].name, hdr.type, hdr.seq, hdr.length);
            return -1;
        }
        off += frame_len;
    }
    if (off)
    {
        size_t remaining = peer->in_len - off;
        if (remaining)
            memmove(peer->inbuf, peer->inbuf + off, remaining);
        peer->in_len = remaining;
    }
    return 0;
}

static void peer_handle_event(int epoll_fd, int node_idx)
{
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count ||
        g_state.peers[node_idx].fd < 0)
        return;
    peer_runtime_t *peer = &g_state.peers[node_idx];
    for (;;)
    {
        if (peer->in_len == LCS_PEER_INBUF_SIZE)
        {
            peer_close_connection(epoll_fd, node_idx, true, "input buffer full");
            return;
        }
        ssize_t n = read(peer->fd, peer->inbuf + peer->in_len, LCS_PEER_INBUF_SIZE - peer->in_len);
        if (n > 0)
        {
            peer->in_len += (size_t)n;
            lcs_log_debug3("peer %s read %zd bytes buffered=%zu", g_state.cfg.nodes[node_idx].name, n, peer->in_len);
            if (peer_parse_frames(epoll_fd, node_idx) != 0)
            {
                peer_close_connection(epoll_fd, node_idx, true, "protocol error");
                return;
            }
            continue;
        }
        if (n == 0)
        {
            peer_close_connection(epoll_fd, node_idx, true, "connection closed");
            return;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        if (errno == EINTR)
            continue;
        char reason[128];
        snprintf(reason, sizeof(reason), "connection read failed: %s", strerror(errno));
        peer_close_connection(epoll_fd, node_idx, true, reason);
        return;
    }
}

static uint32_t peer_handshake_timeout_ms(void)
{
    return g_state.cfg.peer_timeout_ms < LCS_DEFAULT_HANDSHAKE_TIMEOUT_MS ?
           g_state.cfg.peer_timeout_ms : LCS_DEFAULT_HANDSHAKE_TIMEOUT_MS;
}

uint16_t peer_effective_protocol_version(void)
{
    uint16_t effective = LCS_PEER_PROTO_VERSION;
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i == g_state.self_index || !lcs_config_host_present(&g_state.cfg, i))
            continue;
        uint16_t peer_version = g_state.peers[i].protocol_version;
        if (g_state.peers[i].conn_state != LCS_PEER_ESTABLISHED ||
            !peer_version)
            peer_version = LCS_PEER_PROTO_MIN_VERSION;
        if (peer_version < effective)
            effective = peer_version;
    }
    return effective;
}

void peer_pump_epoll_event(int epoll_fd, const struct epoll_event *ev)
{
    uint32_t event_id = ev->data.u32;
    int handshake_idx = handshake_index_from_epoll_id(event_id);
    if (handshake_idx >= 0)
    {
        handshake_handle_event(epoll_fd, handshake_idx, ev->events);
        return;
    }
    int peer_idx = peer_index_from_epoll_id(event_id);
    if (peer_idx >= 0)
    {
        peer_runtime_t *peer = &g_state.peers[peer_idx];
        if (peer->conn_state == LCS_PEER_CONNECTING && (ev->events & EPOLLOUT))
        {
            if (peer_handle_connect_ready(epoll_fd, peer_idx) != 0)
            {
                peer_close_connection(epoll_fd, peer_idx, true, "connect failed");
            }
            return;
        }
        if (ev->events & (EPOLLHUP | EPOLLRDHUP | EPOLLERR))
        {
            /* A final HELLO_ACK/configuration proof can arrive together with
             * FIN. Consume complete readable frames before closing the stream. */
            if ((ev->events & EPOLLIN) && peer->conn_state != LCS_PEER_CONNECTING)
            {
                int old_fd = peer->fd;
                peer_handle_event(epoll_fd, peer_idx);
                if (peer->fd != old_fd || peer->fd < 0)
                    return;
            }
            lcs_log_debug("peer %s epoll close event mask=0x%x", g_state.cfg.nodes[peer_idx].name, ev->events);
            peer_close_connection(epoll_fd, peer_idx, true, "connection closed");
        } else
        {
            if ((ev->events & EPOLLOUT) && peer_flush_output(epoll_fd, peer_idx) != 0)
            {
                peer_close_connection(epoll_fd, peer_idx, true, "connection write failed");
                return;
            }
            if (ev->events & EPOLLIN)
                peer_handle_event(epoll_fd, peer_idx);
        }
        return;
    }
    if (event_id == LCS_EPOLL_PEER && (ev->events & EPOLLIN) && g_peer_listener_fd >= 0)
    {
        for (;;)
        {
            struct sockaddr_storage source;
            socklen_t source_len = sizeof(source);
            int peer_fd = accept4(g_peer_listener_fd, (struct sockaddr *)&source,
                                 &source_len, SOCK_CLOEXEC);
            if (peer_fd < 0)
            {
                if (errno != EAGAIN && errno != EWOULDBLOCK)
                    lcs_log_debug("peer accept failed: %s", strerror(errno));
                break;
            }
            if (!lcs_source_allowlist_contains(&g_state.cfg.source_allowlist,
                                               (const struct sockaddr *)&source) ||
                (g_state.cfg.peers_only &&
                 !source_may_ask((const struct sockaddr *)&source)))
            {
                char address[NI_MAXHOST] = "unknown";
                (void)getnameinfo((const struct sockaddr *)&source, source_len,
                                  address, sizeof(address), NULL, 0, NI_NUMERICHOST);
                lcs_log_debug("rejecting peer connection from %s: source address is not allowed by allow_from or peers_only",
                              address);
                close(peer_fd);
                continue;
            }
            if (lcs_set_fd_nonblocking(peer_fd) != 0)
            {
                close(peer_fd);
                continue;
            }
            int slot_idx = -1;
            for (size_t i = 0; i < LCS_HANDSHAKE_MAX; i++)
            {
                if (!g_state.handshakes[i].active)
                {
                    slot_idx = (int)i;
                    break;
                }
            }
            if (slot_idx < 0)
            {
                lcs_log_warn("rejecting inbound peer connection: handshake table full");
                close(peer_fd);
                continue;
            }
            inbound_handshake_t *hs = &g_state.handshakes[slot_idx];
            memset(hs, 0, sizeof(*hs));
            if (handshake_ensure_buffers(hs) != 0)
            {
                lcs_log_warn("rejecting inbound peer connection: failed to allocate handshake buffers");
                close(peer_fd);
                memset(hs, 0, sizeof(*hs));
                hs->fd = -1;
                hs->node_idx = -1;
                continue;
            }
            hs->active = true;
            hs->fd = peer_fd;
            hs->source_address = source;
            hs->node_idx = -1;
            hs->deadline_ms = lcs_now_ms() + peer_handshake_timeout_ms();
            if (lcs_add_epoll_fd_events(epoll_fd, peer_fd, handshake_epoll_id(slot_idx), EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP) != 0)
            {
                handshake_close(epoll_fd, slot_idx, "epoll add failed");
                continue;
            }
            lcs_log_debug3("accepted inbound peer handshake slot=%d fd=%d deadline_ms=%llu", slot_idx, peer_fd, (unsigned long long)hs->deadline_ms);
            cluster_recompute_votes();
        }
    }
}

static int peer_connect(int epoll_fd, int node_idx)
{
    if (g_state.peers[node_idx].fd >= 0)
        return 0;
    peer_runtime_t *peer = &g_state.peers[node_idx];
    if (peer->resolved_addr_count == 0)
        return -1;
    int fd = -1;
    int saved_errno = ECONNREFUSED;
    if (peer->connect_addr_index >= peer->resolved_addr_count)
        peer->connect_addr_index = 0;
    for (size_t attempt = 0; attempt < peer->resolved_addr_count; attempt++)
    {
        size_t addr_index =
            (peer->connect_addr_index + attempt) % peer->resolved_addr_count;
        const struct sockaddr_storage *addr = &peer->resolved_addrs[addr_index];
        fd = socket(addr->ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0)
        {
            saved_errno = errno;
            continue;
        }
        if (lcs_set_fd_nonblocking(fd) != 0)
        {
            saved_errno = errno;
            close(fd);
            fd = -1;
            continue;
        }
        int rc = connect(fd, (const struct sockaddr *)addr,
                         peer->resolved_addr_lens[addr_index]);
        if (rc == 0 || errno == EINPROGRESS)
        {
            peer->connect_addr_index = addr_index;
            break;
        }
        saved_errno = errno;
        close(fd);
        fd = -1;
    }
    if (fd < 0)
    {
        errno = saved_errno;
        return -1;
    }
    if (peer_ensure_buffers(peer) != 0)
    {
        close(fd);
        errno = ENOMEM;
        return -1;
    }
    peer->fd = fd;
    peer->conn_state = LCS_PEER_CONNECTING;
    peer->outbound = true;
    peer->connect_deadline_ms = lcs_now_ms() + peer_handshake_timeout_ms();
    peer->in_len = 0;
    peer->out_off = 0;
    peer->out_len = 0;
    if (lcs_add_epoll_fd_events(epoll_fd, fd, peer_epoll_id(node_idx), EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLERR | EPOLLHUP) != 0)
    {
        close(fd);
        peer->fd = -1;
        peer_free_buffers(peer);
        peer->conn_state = LCS_PEER_DISCONNECTED;
        return -1;
    }
    lcs_log_debug3("peer %s outbound connect started fd=%d deadline_ms=%llu",
                   g_state.cfg.nodes[node_idx].name, fd,
                   (unsigned long long)peer->connect_deadline_ms);
    return 0;
}

void peer_broadcast_state_sync(int epoll_fd)
{
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i == g_state.self_index || g_state.peers[i].fd < 0 ||
            g_state.peers[i].conn_state != LCS_PEER_ESTABLISHED)
            continue;

        if (peer_send_state_sync(epoll_fd, (int)i) != 0)
            lcs_log_debug("state sync broadcast to %s failed", g_state.cfg.nodes[i].name);
        else
            g_state.peers[i].state_sync_pending = false;
    }
}

void peer_broadcast_lease_commit(int epoll_fd, const void *payload, uint32_t len)
{
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i == g_state.self_index || g_state.peers[i].fd < 0 ||
            g_state.peers[i].conn_state != LCS_PEER_ESTABLISHED)
            continue;
        if (peer_queue_frame(epoll_fd, (int)i, LCS_MSG_LEASE_COMMIT,
                             lcs_next_seq(), payload, len) != 0)
            lcs_log_debug("lease commit broadcast to %s failed",
                          g_state.cfg.nodes[i].name);
    }
}

void peer_broadcast_config_reload(int epoll_fd)
{
    unsigned char payload[32];
    size_t len = 0;
    if (config_reload_encode_announcement(payload, sizeof(payload), &len) != 0)
        return;
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i == g_state.self_index ||
            g_state.peers[i].conn_state != LCS_PEER_ESTABLISHED ||
            g_state.peers[i].protocol_version < LCS_PROTO_FEATURE_RESOURCE_RELOAD)
            continue;
        if (peer_queue_frame(epoll_fd, (int)i, LCS_MSG_CONFIG_RELOAD,
                             lcs_next_seq(), payload, (uint32_t)len) != 0 ||
            peer_flush_output(epoll_fd, (int)i) != 0)
            peer_close_connection(epoll_fd, (int)i, true,
                                  "configuration reload announcement failed");
    }
}

void peer_broadcast_config_reload_commit(int epoll_fd, const void *payload,
                                         uint32_t len)
{
    uint32_t participants = g_state.config_reload.participant_mask;
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i == g_state.self_index ||
            !(participants & (UINT32_C(1) << i)) ||
            g_state.peers[i].conn_state != LCS_PEER_ESTABLISHED)
            continue;
        if (peer_queue_frame(epoll_fd, (int)i, LCS_MSG_CONFIG_RELOAD_COMMIT,
                             lcs_next_seq(), payload, len) != 0 ||
            peer_flush_output(epoll_fd, (int)i) != 0)
            peer_close_connection(epoll_fd, (int)i, true,
                                  "configuration reload commit failed");
    }
}

void peer_close_all_for_config_reload(int epoll_fd)
{
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i != g_state.self_index && g_state.peers[i].fd >= 0)
            peer_close_connection(epoll_fd, (int)i, false,
                                  "configuration reload committed");
    }
    for (size_t i = 0; i < LCS_HANDSHAKE_MAX; i++)
    {
        if (g_state.handshakes[i].active)
            handshake_close(epoll_fd, (int)i,
                            "configuration reload committed");
    }
}

void peer_adopt_hosts(int epoll_fd, const lcs_config_t *previous)
{
    bool resolve = false;
    for (size_t i = 0; i < LCS_MAX_NODES; i++)
    {
        uint32_t before = i < previous->node_count ? previous->nodes[i].id : 0;
        uint32_t after = i < g_state.cfg.node_count ? g_state.cfg.nodes[i].id : 0;
        if ((int)i == g_state.self_index || before == after ||
            /* Conversion only numbered this host. */
            (lcs_config_host_present(previous, i) && !before && lcs_config_host_present(&g_state.cfg, i)))
            continue;
        /* Nothing observed from the previous occupant applies to this slot. */
        peer_runtime_t *peer = &g_state.peers[i];
        if (lcs_config_host_present(previous, i))
        {
            remember_former_host(&previous->nodes[i].numeric_address);
            for (size_t j = 0; j < peer->resolved_addr_count; j++)
                remember_former_host(&peer->resolved_addrs[j]);
        }
        if (peer->fd >= 0)
        {
            /* The slot may be beyond the new list, where peer_close_connection() does nothing. */
            epoll_ctl(epoll_fd, EPOLL_CTL_DEL, peer->fd, NULL);
            close(peer->fd);
        }
        peer_fail_inflight_rpcs(peer);
        peer_free_buffers(peer);
        memset(peer, 0, sizeof(*peer));
        peer->fd = -1;
        lcs_config_transactions_disconnect(&g_state.config_transactions, i);
        lcs_config_stops_forget(&g_state.config_stops, i);
        lease_forget_host((int)i);
        if (!after)
            continue;
        const lcs_node_config_t *node = &g_state.cfg.nodes[i];
        if (!peer_address_is_numeric(node->address))
            resolve = true;
        else
            (void)resolve_node_address(node, peer->resolved_addrs, peer->resolved_addr_lens, &peer->resolved_addr_count);
    }
    g_state.quorum_needed = lcs_config_quorum(&g_state.cfg);
    if (resolve)
        peer_dns_refresh_request();
}

/* Normally the lower slot connects. A host which hears nothing for long asks
 * the others too: they refuse the session, but say so if it was removed. */
static bool peer_should_ask(size_t node_idx, uint64_t now)
{
    uint64_t since = g_state.peers[node_idx].last_seen_ms > g_state.started_ms ?
        g_state.peers[node_idx].last_seen_ms : g_state.started_ms;
    return (g_state.cfg.dynamic_hosts || g_state.config_runtime.requires_recovery) && !cluster_has_quorum() &&
        now - since > 2u * (uint64_t)g_state.cfg.peer_timeout_ms + 1000u;
}

void peer_poll(int epoll_fd)
{
    peer_dns_refresh_process();
    peer_dns_retry();
    uint64_t now = lcs_now_ms();

    // Check state of each peer defined in config and sync state via timer
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i == g_state.self_index || !lcs_config_host_present(&g_state.cfg, i))
            continue;

        // If the peer is disconnected, try to reconnect, but only if we are supposed to initiate the connection
        // to prevent double sided connections, only peer with index < target starts it
        if (g_state.peers[i].fd < 0 && (g_state.self_index < (int)i || peer_should_ask(i, now)) &&
            (!g_state.peers[i].next_connect_attempt_ms || now >= g_state.peers[i].next_connect_attempt_ms))
        {
            if (peer_connect(epoll_fd, (int)i) != 0)
            {
                peer_mark_sync_failed((int)i);
                continue;
            }
        }

        // Skip disconnected peers
        if (g_state.peers[i].fd < 0)
            continue;

        if (g_state.peers[i].conn_state != LCS_PEER_ESTABLISHED)
        {
            // Connection is open, but handshake didn't finish, enforce timeout
            if (g_state.peers[i].connect_deadline_ms && now >= g_state.peers[i].connect_deadline_ms)
            {
                lcs_log_debug3("peer %s setup timed out state=%d", g_state.cfg.nodes[i].name, g_state.peers[i].conn_state);
                peer_close_connection(epoll_fd, (int)i, true, "connect/hello timeout");
            }
            continue;
        }

        for (size_t j = 0; j < LCS_MAX_PEER_RPC_INFLIGHT; j++)
        {
            // Enforce timeout on enqued RPC calls
            peer_rpc_runtime_t *rpc = &g_state.peers[i].in_flight[j];
            if (rpc->active && !rpc->done && rpc->deadline_ms && now >= rpc->deadline_ms)
            {
                lcs_log_debug3("peer %s RPC seq=%u type=%u timed out waiting for type=%u",
                               g_state.cfg.nodes[i].name, rpc->seq, rpc->req_type,
                               rpc->expected_type);
                peer_complete_rpc(rpc, -1);
            }
        }

        if (g_state.peers[i].last_seen_ms &&
            now - g_state.peers[i].last_seen_ms > g_state.cfg.peer_timeout_ms)
        {
            peer_close_connection(epoll_fd, (int)i, true, "peer timeout");
            continue;
        }

        // Full state sync is sent on join and explicit broadcasts. Heartbeat
        // frames carry liveness when no state has changed.
        if (g_state.peers[i].state_sync_pending)
        {
            int sync_result = peer_send_state_sync(epoll_fd, (int)i);
            if (sync_result < 0)
            {
                peer_close_connection(epoll_fd, (int)i, true, "state sync failed");
                continue;
            }
            if (!sync_result)
                g_state.peers[i].state_sync_pending = false;
        }

        if (!g_state.peers[i].next_heartbeat_ms || now >= g_state.peers[i].next_heartbeat_ms)
        {
            int heartbeat_result = peer_send_heartbeat(epoll_fd, (int)i);
            if (heartbeat_result < 0)
            {
                peer_close_connection(epoll_fd, (int)i, true, "heartbeat failed");
                continue;
            }
            if (!heartbeat_result)
                g_state.peers[i].next_heartbeat_ms = now + peer_heartbeat_interval_ms((int)i);
        }
    }
    cluster_update_recovery_state();
    cluster_recompute_votes();
    uint16_t effective = peer_effective_protocol_version();
    if (effective != g_state.effective_protocol_version)
    {
        lcs_log_info("cluster effective peer protocol changed from %u to %u",
                     g_state.effective_protocol_version, effective);
        g_state.effective_protocol_version = effective;
    }
}

void handshake_expire(int epoll_fd)
{
    uint64_t now = lcs_now_ms();
    for (size_t i = 0; i < LCS_HANDSHAKE_MAX; i++)
    {
        if (g_state.handshakes[i].active && g_state.handshakes[i].deadline_ms && now >= g_state.handshakes[i].deadline_ms)
            handshake_close(epoll_fd, (int)i, "handshake timeout");
    }
}

int peer_decode_resource_frame(int node_idx, const lcs_frame_header_t *wire, const void *payload,
                                 lcs_frame_header_t *inner, const void **body)
{
    if (node_idx < 0 || (size_t)node_idx >= g_state.cfg.node_count || wire->flags || wire->length > LCS_MAX_FRAME)
        return -1;
    peer_runtime_t *peer = &g_state.peers[node_idx];
    *inner = *wire; *body = payload;
    if (wire->type == LCS_MSG_RESOURCE_FRAME)
    {
        lcs_resource_generation_t generation;
        uint16_t type;
        size_t length;
        if (!wire->seq || peer->protocol_version < LCS_PROTO_FEATURE_RESOURCE_GENERATION ||
            lcs_resource_frame_decode(payload, wire->length, peer->instance_id, g_state.instance_id,
                                         &generation, &type, body, &length))
            return -1;
        if (peer->resource_generation_known)
        {
            if (strcmp(peer->resource_generation.membership, generation.membership)) return -1;
            /* Late/queued old messages cannot roll back observations, readiness
             * or satisfy an RPC in the new generation. */
            if (generation.revision < peer->resource_generation.revision) return 1;
            if (generation.revision == peer->resource_generation.revision &&
                strcmp(peer->resource_generation.digest, generation.digest)) return -1;
            if (generation.revision > peer->resource_generation.revision)
            {
                peer->voting_ready = false;
                peer->initial_sync_complete = false;
                peer->start_failed_mask = 0;
                peer->start_trouble_mask = 0;
                peer->state_sync_pending = true;
                peer->next_heartbeat_ms = 0;
            }
        }
        peer->resource_generation = generation;
        peer->resource_generation_known = true;
        peer->resource_generation_matches = g_state.resource_generation_enabled && g_state.resource_generation_admitted &&
            !g_state.config_application_remapping &&
            lcs_resource_generation_equal(&generation, &g_state.resource_generation);
        if (peer->resource_generation_matches)
        {
            inner->type = type; inner->length = (uint32_t)length;
            return 0;
        }
    }
    else if (g_state.resource_generation_enabled &&
             (wire->type == LCS_MSG_CONFIG_RELOAD || wire->type == LCS_MSG_CONFIG_RELOAD_COMMIT))
        return -1;
    else if (!lcs_resource_frame_type(wire->type) ||
             (!g_state.resource_generation_enabled && !g_state.config_application_remapping && !peer->resource_generation_known))
        return 0;
    /* Resource mismatch is recovery-only, not a disconnected config channel. */
    peer->voting_ready = false;
    peer->initial_sync_complete = false;
    peer->resource_generation_matches = false;
    return 1;
}
