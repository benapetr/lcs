// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "metrics.h"

#include "cluster.h"
#include "daemon_state.h"
#include "epoll_util.h"
#include "log.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define METRICS_CLIENT_MAX 16
#define METRICS_REQUEST_MAX (64u * 1024u)
#define METRICS_TIMEOUT_MS 10000u

typedef struct
{
    bool active;
    int fd;
    unsigned newlines;      /* In a row; two end the request. */
    size_t received;
    uint64_t deadline_ms;
    char *output;           /* Set once the request is complete. */
    size_t length, sent;
} metrics_client_t;

static metrics_client_t g_clients[METRICS_CLIENT_MAX];

static void family(FILE *out, const char *name, const char *type, const char *help)
{
    if (help) fprintf(out, "# HELP %s %s\n", name, help);
    fprintf(out, "# TYPE %s %s\n", name, type);
}

/* Leaves the braces open for more labels. */
static void resource_sample(FILE *out, const char *name, const char *cluster, size_t index)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[index];
    fprintf(out, "%s{cluster=\"%s\",resource=\"%s\",type=\"%s\"", name, cluster, resource->name, lcs_resource_type_name(resource->type));
}

static void node_sample(FILE *out, const char *name, const char *cluster, size_t index, bool value)
{
    const lcs_node_config_t *node = &g_state.cfg.nodes[index];
    const char *role = node->role == LCS_NODE_FULL ? "full-member" : node->role == LCS_NODE_JOINING ? "joining" : "quorum-only";
    fprintf(out, "%s{cluster=\"%s\",node=\"%s\",role=\"%s\"} %u\n", name, cluster, node->name, role, value ? 1u : 0u);
}

/* The format requires all samples of a family in one group. */
static void render(FILE *out)
{
    uint64_t now = lcs_now_ms();
    const char *cluster = *g_state.cfg.cluster_name ? g_state.cfg.cluster_name : "default";
    size_t nodes = g_state.cfg.node_count, resources = g_state.cfg.resource_count;

    family(out, "lcs_cluster_quorum", "gauge", "Whether this node currently sees cluster quorum.");
    fprintf(out, "lcs_cluster_quorum{cluster=\"%s\"} %u\n", cluster, cluster_reported_quorum() ? 1u : 0u);
    family(out, "lcs_cluster_votes_seen", "gauge", NULL);
    fprintf(out, "lcs_cluster_votes_seen{cluster=\"%s\"} %u\n", cluster, cluster_reported_votes());
    family(out, "lcs_cluster_votes_needed", "gauge", NULL);
    fprintf(out, "lcs_cluster_votes_needed{cluster=\"%s\"} %u\n", cluster, g_state.quorum_needed);
    uint64_t membership_seconds = g_state.membership_since_ms && now >= g_state.membership_since_ms ?
        (now - g_state.membership_since_ms) / 1000u : 0;
    family(out, "lcs_cluster_membership_seconds", "gauge", "Seconds since this node's observed online/offline cluster membership last changed.");
    fprintf(out, "lcs_cluster_membership_seconds{cluster=\"%s\"} %llu\n", cluster, (unsigned long long)membership_seconds);

    family(out, "lcs_node_online", "gauge", NULL);
    for (size_t i = 0; i < nodes; i++)
        if (lcs_config_host_present(&g_state.cfg, i)) node_sample(out, "lcs_node_online", cluster, i, cluster_node_is_online(i));
    family(out, "lcs_node_voting_ready", "gauge", NULL);
    for (size_t i = 0; i < nodes; i++)
        if (lcs_config_host_present(&g_state.cfg, i))
            node_sample(out, "lcs_node_voting_ready", cluster, i, cluster_reported_node_state(i) == LCS_NODE_ONLINE);

    family(out, "lcs_resource_state", "gauge", NULL);
    for (size_t i = 0; i < resources; i++)
    {
        const resource_runtime_t *res = &g_state.resources[i];
        resource_sample(out, "lcs_resource_state", cluster, i);
        fprintf(out, ",state=\"%s\"} 1\n", lcs_resource_state_name(res->start_failed && res->owner_node < 0 ? LCS_RES_START_FAILED : res->state));
    }
    family(out, "lcs_resource_owner", "gauge", NULL);
    for (size_t i = 0; i < resources; i++)
        for (size_t n = 0; n < nodes; n++)
        {
            if (!lcs_config_host_present(&g_state.cfg, n)) continue;
            resource_sample(out, "lcs_resource_owner", cluster, i);
            fprintf(out, ",node=\"%s\"} %u\n", g_state.cfg.nodes[n].name, g_state.resources[i].owner_node == (int)n ? 1u : 0u);
        }
    family(out, "lcs_resource_epoch", "gauge", NULL);
    for (size_t i = 0; i < resources; i++)
    {
        resource_sample(out, "lcs_resource_epoch", cluster, i);
        fprintf(out, "} %llu\n", (unsigned long long)g_state.resources[i].epoch);
    }
    family(out, "lcs_resource_lease_remaining_seconds", "gauge", NULL);
    for (size_t i = 0; i < resources; i++)
    {
        uint64_t deadline = g_state.resources[i].lease_deadline_ms;
        resource_sample(out, "lcs_resource_lease_remaining_seconds", cluster, i);
        fprintf(out, "} %.3f\n", deadline > now ? (double)(deadline - now) / 1000.0 : 0.0);
    }
    family(out, "lcs_resource_conflict", "gauge", NULL);
    for (size_t i = 0; i < resources; i++)
    {
        resource_sample(out, "lcs_resource_conflict", cluster, i);
        fprintf(out, "} %u\n", g_state.resources[i].state == LCS_RES_CONFLICT ? 1u : 0u);
    }
    family(out, "lcs_resource_stop_failed", "gauge", NULL);
    for (size_t i = 0; i < resources; i++)
    {
        resource_sample(out, "lcs_resource_stop_failed", cluster, i);
        fprintf(out, "} %u\n", g_state.resources[i].state == LCS_RES_STOP_FAILED ? 1u : 0u);
    }
    family(out, "lcs_resource_priority", "gauge", NULL);
    for (size_t i = 0; i < resources; i++)
    {
        const lcs_resource_config_t *resource = &g_state.cfg.resources[i];
        resource_sample(out, "lcs_resource_priority", cluster, i);
        fprintf(out, ",group=\"%s\"} %u\n", resource->group_idx >= 0 ? g_state.cfg.groups[resource->group_idx].name : "", resource->priority);
    }
    family(out, "lcs_resource_failovers_total", "counter", NULL);
    for (size_t i = 0; i < resources; i++)
    {
        resource_sample(out, "lcs_resource_failovers_total", cluster, i);
        fprintf(out, "} %llu\n", (unsigned long long)g_state.resources[i].failover_count);
    }
}

static int prepare_answer(metrics_client_t *client)
{
    char *body = NULL; size_t length = 0;
    FILE *out = open_memstream(&body, &length);
    if (!out) return -1;
    render(out);
    int failed = fclose(out);
    char header[256];
    int header_length = snprintf(header, sizeof(header), "HTTP/1.0 200 OK\r\n"
        "Content-Type: text/plain; version=0.0.4\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n", length);
    client->output = failed ? NULL : malloc((size_t)header_length + length);
    if (client->output)
    {
        memcpy(client->output, header, (size_t)header_length);
        memcpy(client->output + header_length, body, length);
        client->length = (size_t)header_length + length;
    }
    free(body);
    return client->output ? 0 : -1;
}

static void close_client(metrics_client_t *client)
{
    if (!client->active) return;
    close(client->fd);
    free(client->output);
    memset(client, 0, sizeof(*client));
}

/* 1 once the request is complete, 0 if more must arrive, -1 on error. All of it
 * is read: closing a connection with unread data resets it. */
static int receive_request(metrics_client_t *client)
{
    char data[4096];
    for (;;)
    {
        ssize_t n = read(client->fd, data, sizeof(data));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return errno != EAGAIN && errno != EWOULDBLOCK ? -1 : client->newlines >= 2;
        if (!n) return client->received ? 1 : -1;
        client->received += (size_t)n;
        if (client->received > METRICS_REQUEST_MAX) return -1;
        for (ssize_t i = 0; i < n && client->newlines < 2; i++)
            if (data[i] == '\n') client->newlines++;
            else if (data[i] != '\r') client->newlines = 0;
    }
}

/* 1 once everything is sent, 0 if the client must read first, -1 on error. */
static int send_answer(metrics_client_t *client)
{
    while (client->sent < client->length)
    {
        ssize_t n = write(client->fd, client->output + client->sent, client->length - client->sent);
        if (n > 0) client->sent += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    }
    return 1;
}

bool lcs_metrics_is_event(uint32_t event_id)
{
    return event_id == LCS_EPOLL_METRICS ||
        (event_id >= LCS_EPOLL_METRICS_CLIENT_BASE && event_id < LCS_EPOLL_METRICS_CLIENT_BASE + METRICS_CLIENT_MAX);
}

static void accept_clients(int epoll_fd, int listen_fd)
{
    for (;;)
    {
        int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0)
        {
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                lcs_log_debug("metrics accept failed: %s", strerror(errno));
            return;
        }
        /* If all are in use, the oldest one gives way. */
        size_t slot = 0;
        for (size_t i = 0; i < METRICS_CLIENT_MAX && g_clients[slot].active; i++)
            if (!g_clients[i].active || g_clients[i].deadline_ms < g_clients[slot].deadline_ms) slot = i;
        metrics_client_t *client = &g_clients[slot];
        close_client(client);
        *client = (metrics_client_t){.active = true, .fd = fd, .deadline_ms = lcs_now_ms() + METRICS_TIMEOUT_MS};
        if (lcs_add_epoll_fd(epoll_fd, fd, LCS_EPOLL_METRICS_CLIENT_BASE + (uint32_t)slot)) close_client(client);
    }
}

void lcs_metrics_event(int epoll_fd, int listen_fd, const struct epoll_event *event)
{
    if (event->data.u32 == LCS_EPOLL_METRICS)
    {
        if (listen_fd >= 0 && (event->events & EPOLLIN)) accept_clients(epoll_fd, listen_fd);
        return;
    }
    metrics_client_t *client = &g_clients[event->data.u32 - LCS_EPOLL_METRICS_CLIENT_BASE];
    if (!client->active) return;
    if (!client->output)
    {
        int complete = receive_request(client);
        if (!complete) return;
        /* From now on only writing matters. */
        struct epoll_event wanted = {.events = EPOLLOUT, .data.u32 = event->data.u32};
        if (complete < 0 || prepare_answer(client) || epoll_ctl(epoll_fd, EPOLL_CTL_MOD, client->fd, &wanted))
        {
            close_client(client);
            return;
        }
    }
    if (send_answer(client)) close_client(client);
}

void lcs_metrics_expire(void)
{
    uint64_t now = lcs_now_ms();
    for (size_t i = 0; i < METRICS_CLIENT_MAX; i++)
        if (g_clients[i].active && now >= g_clients[i].deadline_ms) close_client(&g_clients[i]);
}

void lcs_metrics_close_all(void)
{
    for (size_t i = 0; i < METRICS_CLIENT_MAX; i++) close_client(&g_clients[i]);
}
