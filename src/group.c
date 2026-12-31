// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "group.h"

#include "cluster.h"
#include "daemon_state.h"
#include "lease.h"
#include "log.h"
#include "move.h"

/* A host which just returned gets its resources when it recovered. One which
 * does not recover must not keep them stopped. */
static bool group_node_recovers_soon(int node)
{
    uint64_t since = g_state.peers[node].recovering_since_ms;
    return cluster_node_is_online((size_t)node) && since &&
        lcs_now_ms() - since < (uint64_t)g_state.cfg.lease_ms + g_state.cfg.peer_timeout_ms + 2000u;
}

static bool group_node_hosts_member(int resource_idx, int node_idx);
static bool group_same(int resource_idx, int other_idx);

/* Whether only one member of its group may run on a host. A resource with
 * dependencies follows them instead. Hosts with 1.1 let home nodes ignore this,
 * and all hosts must choose the same target. */
static bool group_is_exclusive(int resource_idx)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    if (resource->group_idx < 0 || resource->depends_on_count || !g_state.resource_generation_enabled)
        return false;
    const lcs_group_config_t *group = &g_state.cfg.groups[resource->group_idx];
    return group->type == LCS_GROUP_ANTI_AFFINITY && group->mode == LCS_GROUP_MODE_STRICT;
}

bool group_keeps_away(int resource_idx, int node)
{
    return group_is_exclusive(resource_idx) && group_node_hosts_member(resource_idx, node);
}

bool group_node_can_start(int resource_idx, int node)
{
    if (node < 0 || (size_t)node >= g_state.cfg.node_count || g_state.cfg.nodes[node].role != LCS_NODE_FULL ||
        cluster_node_state((size_t)node) != LCS_NODE_ONLINE) return false;
    const resource_runtime_t *own = &g_state.resources[resource_idx];
    if (node == g_state.self_index ? own->start_failed || own->start_trouble_until_ms :
        ((g_state.peers[node].start_failed_mask | g_state.peers[node].start_trouble_mask) >> resource_idx) & 1u) return false;
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    for (size_t i = 0; i < resource->depends_on_count; i++)
    {
        const resource_runtime_t *dependency = &g_state.resources[resource->depends_on_idx[i]];
        if (dependency->owner_node != node || dependency->state != LCS_RES_ACTIVE) return false;
    }
    return !group_keeps_away(resource_idx, node);
}

/* Hosts with 1.1 do not share this, and all hosts must choose the same target. */
static bool group_node_had_trouble(int resource_idx, int node)
{
    return g_state.resource_generation_enabled &&
        (node == g_state.self_index ? g_state.resources[resource_idx].start_trouble_until_ms != 0 :
         ((g_state.peers[node].start_trouble_mask >> resource_idx) & 1u) != 0);
}

/* Reliable: only a host where no start of the resource failed lately. */
static bool group_node_available(int resource_idx, int node, bool reliable)
{
    if (node < 0 || (reliable && group_node_had_trouble(resource_idx, node)) || g_state.cfg.nodes[node].role != LCS_NODE_FULL ||
        (node != g_state.self_index && cluster_node_state((size_t)node) != LCS_NODE_ONLINE && !group_node_recovers_soon(node))) return false;
    return node == g_state.self_index ? !g_state.resources[resource_idx].start_failed :
        !(g_state.peers[node].start_failed_mask & (UINT32_C(1) << resource_idx));
}

/* Whether the host is the home of another member; returning: of one which will
 * move there soon. */
static bool group_node_is_home(int resource_idx, int node, bool returning)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const resource_runtime_t *res = &g_state.resources[i];
        if ((int)i == resource_idx || !group_same(resource_idx, (int)i) || g_state.cfg.resources[i].home_node_idx != node)
            continue;
        if (!returning || (res->state == LCS_RES_ACTIVE && res->owner_node >= 0 && res->owner_node != node &&
                           !res->home_blocked && group_node_can_start((int)i, node)))
            return true;
    }
    return false;
}

/* Hosts to leave out. Each includes the ones before. */
typedef enum { AVOID_NONE, AVOID_MEMBERS, AVOID_RETURNING, AVOID_HOMES } group_avoid_t;

/* The first suitable host. If starts failed on all of them, they take turns: the
 * epoch, which every attempt changes, is the same on all hosts. */
static int group_choose_node(int resource_idx, bool reliable, group_avoid_t avoid)
{
    int nodes[LCS_MAX_NODES];
    size_t count = 0;
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
        if (group_node_available(resource_idx, (int)i, reliable) &&
            (avoid < AVOID_MEMBERS || !group_node_hosts_member(resource_idx, (int)i)) &&
            (avoid < AVOID_RETURNING || !group_node_is_home(resource_idx, (int)i, avoid == AVOID_RETURNING)))
            nodes[count++] = (int)i;
    if (!count)
        return -1;
    uint64_t mixed = g_state.resources[resource_idx].epoch * UINT64_C(0x9E3779B97F4A7C15);
    return nodes[reliable ? 0 : (size_t)(mixed >> 33) % count];
}

static int group_normal_target(int resource_idx, bool reliable)
{
    return group_choose_node(resource_idx, reliable, AVOID_NONE);
}

/* Whether a stopped resource will start by itself soon, on any host. */
static bool group_resource_may_start(int resource_idx)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    const resource_runtime_t *res = &g_state.resources[resource_idx];
    if (res->disabled || resource->configured_disabled || res->state == LCS_RES_CONFLICT || res->state == LCS_RES_STOP_FAILED)
        return false;
    int node = -1;
    for (size_t i = 0; i < resource->depends_on_count; i++)
    {
        int dependency = resource->depends_on_idx[i];
        if (g_state.resources[dependency].state == LCS_RES_ACTIVE)
            node = g_state.resources[dependency].owner_node;
        else if (!group_resource_may_start(dependency))
            return false;
    }
    if (node >= 0)
        return group_node_available(resource_idx, node, true);
    return group_choose_node(resource_idx, true, group_is_exclusive(resource_idx) ? AVOID_MEMBERS : AVOID_NONE) >= 0;
}

static bool group_same(int resource_idx, int other_idx)
{
    if (resource_idx < 0 || other_idx < 0 || (size_t)resource_idx >= g_state.cfg.resource_count || (size_t)other_idx >= g_state.cfg.resource_count)
        return false;

    int group_idx = g_state.cfg.resources[resource_idx].group_idx;
    return group_idx >= 0 && group_idx == g_state.cfg.resources[other_idx].group_idx;
}

static bool group_resource_depends_on(int resource_idx, int dependency_idx)
{
    if (resource_idx < 0 || dependency_idx < 0 ||
        (size_t)resource_idx >= g_state.cfg.resource_count ||
        (size_t)dependency_idx >= g_state.cfg.resource_count)
        return false;

    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    for (size_t i = 0; i < resource->depends_on_count; i++)
    {
        int dep_idx = resource->depends_on_idx[i];
        if (dep_idx == dependency_idx ||
            group_resource_depends_on(dep_idx, dependency_idx))
            return true;
    }
    return false;
}

static bool group_has_waiting_higher_priority_resource(int resource_idx)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        if ((int)i == resource_idx || !group_same(resource_idx, (int)i))
            continue;

        const lcs_resource_config_t *other_resource = &g_state.cfg.resources[i];
        const resource_runtime_t *other_res = &g_state.resources[i];
        if (other_resource->priority <= resource->priority)
            continue;
        if (group_resource_depends_on((int)i, resource_idx))
            continue;
        if (other_res->owner_node >= 0 || !group_resource_may_start((int)i))
            continue;
        return true;
    }
    return false;
}

static int group_active_owner(int resource_idx)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        if (!group_same(resource_idx, (int)i))
            continue;

        const resource_runtime_t *res = &g_state.resources[i];
        if (res->owner_node >= 0)
            return res->owner_node;
    }
    return -1;
}

static bool group_node_hosts_member(int resource_idx, int node_idx)
{
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        if ((int)i == resource_idx || !group_same(resource_idx, (int)i))
            continue;

        const resource_runtime_t *res = &g_state.resources[i];
        if (res->owner_node == node_idx)
            return true;
    }
    return false;
}

static bool group_resource_at_unblocked_home(int resource_idx)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    const resource_runtime_t *res = &g_state.resources[resource_idx];
    return resource->home_node_idx >= 0 &&
           !res->home_blocked &&
           res->owner_node == resource->home_node_idx &&
           cluster_node_is_online((size_t)resource->home_node_idx);
}

static int group_keep_together_target(int resource_idx, bool reliable)
{
    int owner = group_active_owner(resource_idx);
    if (group_node_available(resource_idx, owner, reliable))
        return owner;
    if (owner >= 0 && g_state.cfg.groups[g_state.cfg.resources[resource_idx].group_idx].mode == LCS_GROUP_MODE_STRICT)
        return -1;
    return group_normal_target(resource_idx, reliable);
}

static int group_anti_affinity_target(int resource_idx, bool reliable)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    const lcs_group_config_t *group = &g_state.cfg.groups[resource->group_idx];
    if (group_is_exclusive(resource_idx))
    {
        /* Members on the homes of each other could never return. */
        int free_node = reliable ? group_choose_node(resource_idx, true, AVOID_HOMES) : -1;
        return free_node >= 0 ? free_node : group_choose_node(resource_idx, reliable, AVOID_RETURNING);
    }
    int unused = group_choose_node(resource_idx, reliable, AVOID_MEMBERS);
    if (unused >= 0)
        return unused;
    if (group->mode == LCS_GROUP_MODE_STRICT)
        return -1;
    return group_normal_target(resource_idx, reliable);
}

static int group_dependency_target(int resource_idx, bool reliable)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    int target = -1;
    for (size_t i = 0; i < resource->depends_on_count; i++)
    {
        int dep_idx = resource->depends_on_idx[i];
        if (dep_idx < 0 || (size_t)dep_idx >= g_state.cfg.resource_count)
            return -1;

        const resource_runtime_t *dep_res = &g_state.resources[dep_idx];
        if (dep_res->state != LCS_RES_ACTIVE ||
            dep_res->owner_node < 0 ||
            !cluster_node_is_online((size_t)dep_res->owner_node))
            return -1;

        if (target < 0)
        {
            target = dep_res->owner_node;
        } else if (target != dep_res->owner_node)
        {
            return -1;
        }
    }
    return group_node_available(resource_idx, target, reliable) ? target : -1;
}

static int group_target(int resource_idx, bool reliable)
{
    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    const resource_runtime_t *res = &g_state.resources[resource_idx];
    if (resource->depends_on_count > 0)
        return group_dependency_target(resource_idx, reliable);

    if (group_is_exclusive(resource_idx) && group_has_waiting_higher_priority_resource(resource_idx))
        return -1;

    if (resource->home_node_idx >= 0 && reliable &&
        !res->home_blocked && !group_keeps_away(resource_idx, resource->home_node_idx) &&
        group_node_available(resource_idx, resource->home_node_idx, true))
        return resource->home_node_idx;

    if (resource->group_idx < 0)
        return group_normal_target(resource_idx, reliable);

    if (group_has_waiting_higher_priority_resource(resource_idx))
        return -1;

    const lcs_group_config_t *group = &g_state.cfg.groups[resource->group_idx];
    switch (group->type)
    {
        case LCS_GROUP_KEEP_TOGETHER:
            return group_keep_together_target(resource_idx, reliable);
        case LCS_GROUP_ANTI_AFFINITY:
            return group_anti_affinity_target(resource_idx, reliable);
        default:
            return group_normal_target(resource_idx, reliable);
    }
}

int group_auto_place_target(int resource_idx)
{
    if (resource_idx < 0 || (size_t)resource_idx >= g_state.cfg.resource_count)
        return -1;
    int target = group_target(resource_idx, true);
    return target >= 0 ? target : group_target(resource_idx, false);
}

int group_move_anchor_resource(int resource_idx)
{
    if (resource_idx < 0 || (size_t)resource_idx >= g_state.cfg.resource_count)
        return resource_idx;

    const lcs_resource_config_t *resource = &g_state.cfg.resources[resource_idx];
    if (resource->group_idx < 0)
        return resource_idx;

    const lcs_group_config_t *group = &g_state.cfg.groups[resource->group_idx];
    if (group->type != LCS_GROUP_KEEP_TOGETHER)
        return resource_idx;

    int anchor = resource_idx;
    uint32_t anchor_priority = resource->priority;
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const lcs_resource_config_t *candidate = &g_state.cfg.resources[i];
        if (candidate->group_idx != resource->group_idx)
            continue;
        if (candidate->priority > anchor_priority)
        {
            anchor = (int)i;
            anchor_priority = candidate->priority;
        }
    }
    return anchor;
}

static size_t group_member_count(int group_idx)
{
    size_t count = 0;
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        if (g_state.cfg.resources[i].group_idx == group_idx)
            count++;
    }
    return count;
}

static size_t group_full_member_count(void)
{
    size_t count = 0;
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if (g_state.cfg.nodes[i].role == LCS_NODE_FULL)
            count++;
    }
    return count;
}

void group_log_strict_warnings(void)
{
    size_t full_members = group_full_member_count();
    for (size_t i = 0; i < g_state.cfg.group_count; i++)
    {
        const lcs_group_config_t *group = &g_state.cfg.groups[i];
        if (group->mode != LCS_GROUP_MODE_STRICT)
            continue;

        size_t members = group_member_count((int)i);
        if (members == 0)
            continue;

        if (full_members == 0)
        {
            lcs_log_warn("strict group %s has %zu resources but no full-member nodes; resources cannot be placed", group->name, members);
            continue;
        }

        if (group->type == LCS_GROUP_ANTI_AFFINITY && members > full_members)
        {
            lcs_log_warn("strict anti-affinity group %s has %zu resources but only %zu full-member nodes; lower-priority resources may remain stopped",
                         group->name, members, full_members);
        }
    }
}

static int group_active_member_count_on_node(int group_idx, int node_idx)
{
    int count = 0;
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const lcs_resource_config_t *resource = &g_state.cfg.resources[i];
        const resource_runtime_t *res = &g_state.resources[i];
        if (resource->group_idx == group_idx &&
            res->owner_node == node_idx &&
            res->state == LCS_RES_ACTIVE)
            count++;
    }
    return count;
}

static int group_keep_together_rebalance(int epoll_fd, int group_idx)
{
    int target = -1;
    uint32_t target_priority = 0;
    int candidate = -1;
    uint32_t candidate_priority = 0;

    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const lcs_resource_config_t *resource = &g_state.cfg.resources[i];
        const resource_runtime_t *res = &g_state.resources[i];
        if (resource->group_idx != group_idx ||
            res->state != LCS_RES_ACTIVE ||
            res->owner_node < 0)
            continue;

        if (target < 0 || resource->priority > target_priority)
        {
            target = res->owner_node;
            target_priority = resource->priority;
        }
    }

    if (target < 0 || !cluster_node_is_online((size_t)target))
        return 0;

    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const lcs_resource_config_t *resource = &g_state.cfg.resources[i];
        const resource_runtime_t *res = &g_state.resources[i];
        if (resource->group_idx != group_idx ||
            res->state != LCS_RES_ACTIVE ||
            res->owner_node < 0 ||
            res->owner_node == target ||
            !group_node_can_start((int)i, target) ||
            group_resource_at_unblocked_home((int)i))
            continue;

        if (candidate < 0 || resource->priority < candidate_priority)
        {
            candidate = (int)i;
            candidate_priority = resource->priority;
        }
    }

    if (candidate < 0)
        return 0;
    return move_start_internal(epoll_fd, candidate, target, "group keep-together rebalance");
}

static int group_anti_affinity_rebalance(int epoll_fd, int group_idx)
{
    int candidate = -1;
    uint32_t candidate_priority = 0;
    bool candidate_home = false;
    int target = -1;

    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const lcs_resource_config_t *resource = &g_state.cfg.resources[i];
        const resource_runtime_t *res = &g_state.resources[i];
        if (resource->group_idx != group_idx ||
            res->state != LCS_RES_ACTIVE ||
            res->owner_node < 0 ||
            group_active_member_count_on_node(group_idx, res->owner_node) < 2)
            continue;

        /* Only a strict group moves a member away from its home, if no other will do. */
        bool at_home = group_resource_at_unblocked_home((int)i);
        if (at_home && !group_is_exclusive((int)i))
            continue;

        int unused = -1;
        for (size_t node = 0; node < g_state.cfg.node_count && unused < 0; node++)
            if (group_node_can_start((int)i, (int)node) && !group_node_hosts_member((int)i, (int)node))
                unused = (int)node;
        if (unused < 0)
            continue;

        if (candidate < 0 || (at_home == candidate_home ? resource->priority < candidate_priority : candidate_home))
        {
            candidate = (int)i;
            candidate_priority = resource->priority;
            candidate_home = at_home;
            target = unused;
        }
    }

    if (candidate < 0 || target < 0)
        return 0;
    return move_start_internal(epoll_fd, candidate, target, "group anti-affinity rebalance");
}

void group_rebalance(int epoll_fd)
{
    if (!cluster_has_quorum() || move_any_active())
        return;

    int coordinator = cluster_first_online_full_member();
    if (coordinator != g_state.self_index)
        return;

    for (size_t i = 0; i < g_state.cfg.group_count; i++)
    {
        const lcs_group_config_t *group = &g_state.cfg.groups[i];
        int rc = 0;
        if (group->type == LCS_GROUP_KEEP_TOGETHER)
            rc = group_keep_together_rebalance(epoll_fd, (int)i);
        else if (group->type == LCS_GROUP_ANTI_AFFINITY)
            rc = group_anti_affinity_rebalance(epoll_fd, (int)i);

        if (rc != 0 || move_any_active())
            return;
    }
}
