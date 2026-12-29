// SPDX-License-Identifier: GPL-3.0-or-later
#include "config_stops.h"
#include <stdio.h>

bool lcs_config_claims_valid(const lcs_config_claims_t *claims)
{
    return claims->stopped <= INT64_MAX && claims->cleared <= INT64_MAX && claims->cleared_verified <= 1 &&
        claims->failed <= 1 && (claims->cleared || !claims->cleared_verified);
}

bool lcs_config_claims_equal(const lcs_config_claims_t *a, const lcs_config_claims_t *b)
{
    return a->stopped == b->stopped && a->cleared == b->cleared &&
        a->cleared_verified == b->cleared_verified && a->failed == b->failed;
}

lcs_config_claims_t lcs_config_stops_claims(const lcs_config_stops_t *stops)
{
    return (lcs_config_claims_t){ .stopped = stops->stopped, .cleared = stops->cleared,
        .cleared_verified = stops->cleared && stops->verified >= stops->cleared, .failed = stops->failed };
}

void lcs_config_stops_claim(lcs_config_stops_t *stops, uint64_t revision)
{
    if (revision > stops->stopped) stops->stopped = revision;
    stops->failed = false;
}

void lcs_config_stops_clear(lcs_config_stops_t *stops, uint64_t revision, bool verified)
{
    if (revision > stops->cleared) stops->cleared = revision;
    if (verified && revision > stops->verified) stops->verified = revision;
}

void lcs_config_stops_observe(lcs_config_stops_t *stops, size_t node, const lcs_config_claims_t *claims)
{
    if (node >= LCS_MAX_NODES || !lcs_config_claims_valid(claims)) return;
    if (claims->stopped > stops->peer_stopped[node]) stops->peer_stopped[node] = claims->stopped;
    if (claims->cleared > stops->peer_cleared[node]) stops->peer_cleared[node] = claims->cleared;
    if (claims->cleared_verified && claims->cleared > stops->peer_verified[node])
        stops->peer_verified[node] = claims->cleared;
    if (claims->failed) stops->peer_failed |= UINT32_C(1) << node;
    else stops->peer_failed &= ~(UINT32_C(1) << node);
}

void lcs_config_stops_forget(lcs_config_stops_t *stops, size_t node)
{
    if (node >= LCS_MAX_NODES) return;
    stops->peer_stopped[node] = stops->peer_cleared[node] = stops->peer_verified[node] = stops->absent_since[node] = 0;
    stops->peer_failed &= ~(UINT32_C(1) << node);
}

void lcs_config_stops_process(lcs_config_stops_t *stops, const lcs_config_t *cfg, uint32_t online, uint64_t now_ms)
{
    stops->online = online;
    for (size_t i = 0; i < cfg->node_count; i++)
        if (!lcs_config_host_present(cfg, i)) stops->absent_since[i] = 0;
        else if (online & (UINT32_C(1) << i)) stops->absent_since[i] = 0;
        else if (!stops->absent_since[i]) stops->absent_since[i] = now_ms ? now_ms : 1;
}

static bool promoted(const lcs_config_t *cfg, const lcs_config_t *target, size_t node)
{
    int slot = target && cfg->nodes[node].role == LCS_NODE_JOINING ? lcs_config_host_by_id(target, cfg->nodes[node].id) : -1;
    return slot >= 0 && lcs_config_host_votes(target, (size_t)slot);
}

/* Whether the switch would leave this member without a majority, while a
 * connected host whose vote gives one has not stored the change yet. */
static bool majority_not_ready(const lcs_config_stops_t *stops, const lcs_config_t *cfg, const lcs_config_t *target,
                               size_t self, uint64_t revision)
{
    if (!target) target = cfg;
    size_t ready = 0, waiting = 0;
    for (size_t i = 0; i < target->node_count; i++)
    {
        int slot = lcs_config_node_index(cfg, target->nodes[i].name);
        if (slot < 0 || !lcs_config_host_votes(target, i)) continue;
        if ((size_t)slot == self || ((stops->online & (UINT32_C(1) << slot)) && stops->peer_stopped[slot] >= revision)) ready++;
        else if (stops->online & (UINT32_C(1) << slot)) waiting++;
    }
    size_t needed = (size_t)lcs_config_quorum(target);
    return ready < needed && ready + waiting >= needed;
}

bool lcs_config_stops_check(const lcs_config_stops_t *stops, const lcs_config_t *cfg, const lcs_config_t *target, size_t self,
                           uint64_t revision, uint64_t now_ms, bool *verified, char *err, size_t err_len)
{
    bool followed = false;
    *verified = false;
    if (err && err_len) err[0] = 0;
    for (size_t i = 0; i < cfg->node_count; i++)
    {
        if (i == self || cfg->nodes[i].role != LCS_NODE_FULL) continue;
        /* Its verification covered every full member and cannot expire. */
        if (stops->peer_verified[i] >= revision) { *verified = true; return true; }
        if (stops->peer_cleared[i] >= revision) followed = true;
    }
    /* Leaving early would take the majority away from running resources. */
    if (cfg->nodes[self].role != LCS_NODE_FULL) return followed;
    if (stops->stopped < revision) return false;
    bool complete = true;
    for (size_t i = 0; i < cfg->node_count; i++)
    {
        uint32_t bit = UINT32_C(1) << i;
        if (i != self && promoted(cfg, target, i) && (stops->online & bit) && stops->peer_stopped[i] < revision) return false;
        if (i == self || cfg->nodes[i].role != LCS_NODE_FULL || stops->peer_stopped[i] >= revision) continue;
        if (stops->online & bit)
        {
            if ((stops->peer_failed & bit) && err && err_len)
                snprintf(err, err_len, "node %s could not stop its old resources; repair it there", cfg->nodes[i].name);
            return false;
        }
        if (!stops->absent_since[i] || now_ms < stops->absent_since[i] ||
            now_ms - stops->absent_since[i] < cfg->peer_timeout_ms) return false;
        complete = false;
    }
    if (majority_not_ready(stops, cfg, target, self, revision)) return false;
    *verified = complete;
    return true;
}
