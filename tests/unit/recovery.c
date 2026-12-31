// SPDX-License-Identifier: GPL-3.0-or-later

#include "cluster.h"

#include <assert.h>
#include <stdarg.h>
#include <string.h>

daemon_state_t g_state;
static uint64_t fake_now_ms;
static bool cleanup_complete;

uint64_t lcs_now_ms(void)
{
    return fake_now_ms;
}

bool resources_startup_cleanup_complete(void)
{
    return cleanup_complete;
}

void lcs_log_info(const char *fmt, ...)
{
    (void)fmt;
}

static void initialize_restarted_voter(void)
{
    memset(&g_state, 0, sizeof(g_state));
    fake_now_ms = 1000;
    cleanup_complete = true;
    g_state.self_index = 1;
    g_state.cfg.node_count = 3;
    for (size_t i = 0; i < 3; i++) g_state.cfg.nodes[i].name[0] = (char)('a' + i);
    g_state.cfg.lease_ms = 5000;
    g_state.cfg.peer_timeout_ms = 1000;
    g_state.quorum_needed = 2;
    g_state.voting_not_before_ms = fake_now_ms +
                                   g_state.cfg.lease_ms +
                                   g_state.cfg.peer_timeout_ms;

    /* A is partitioned. The restarted B can synchronize only with C. */
    g_state.peers[0].online = false;
    g_state.peers[2].online = true;
    g_state.peers[2].last_seen_ms = fake_now_ms;
    g_state.peers[2].initial_sync_complete = true;
}

static void test_partitioned_restart_waits_out_forgotten_grant(void)
{
    initialize_restarted_voter();

    cluster_update_recovery_state();
    assert(!g_state.voting_ready);

    fake_now_ms = g_state.voting_not_before_ms - 1;
    g_state.peers[2].last_seen_ms = fake_now_ms;
    cluster_update_recovery_state();
    assert(!g_state.voting_ready);

    fake_now_ms = g_state.voting_not_before_ms;
    g_state.peers[2].last_seen_ms = fake_now_ms;
    cluster_update_recovery_state();
    assert(g_state.voting_ready);
}

static void test_elapsed_timer_without_sync_is_not_enough(void)
{
    initialize_restarted_voter();
    fake_now_ms = g_state.voting_not_before_ms;
    g_state.peers[2].last_seen_ms = fake_now_ms;
    g_state.peers[2].initial_sync_complete = false;
    cluster_update_recovery_state();
    assert(!g_state.voting_ready);

    g_state.peers[2].initial_sync_complete = true;
    cleanup_complete = false;
    cluster_update_recovery_state();
    assert(!g_state.voting_ready);

    cleanup_complete = true;
    cluster_update_recovery_state();
    assert(g_state.voting_ready);
}

static void test_generation_admission_and_matching_votes(void)
{
    initialize_restarted_voter();
    fake_now_ms = g_state.voting_not_before_ms;
    g_state.peers[2].last_seen_ms = fake_now_ms;
    g_state.peers[2].voting_ready = true;
    g_state.resource_generation_enabled = true;
    g_state.voting_ready = true; g_state.votes_seen = 2;
    assert(!cluster_local_voting_ready() && !cluster_has_quorum());
    assert(cluster_node_state(1) == LCS_NODE_RECOVERING);
    g_state.voting_ready = false;
    cluster_update_recovery_state();
    assert(!g_state.voting_ready);
    g_state.resource_generation_admitted = true;
    cluster_update_recovery_state();
    assert(!g_state.voting_ready); /* A stale state-sync receipt cannot end recovery. */
    g_state.peers[2].resource_generation_matches = true;
    cluster_update_recovery_state();
    assert(cluster_local_voting_ready());
    cluster_recompute_votes();
    assert(g_state.votes_seen == 2 && cluster_has_quorum());
    g_state.config_application_remapping = true;
    assert(!cluster_local_voting_ready() && !cluster_has_quorum());
    g_state.config_application_remapping = false;
    g_state.peers[2].resource_generation_matches = false;
    cluster_recompute_votes();
    assert(g_state.votes_seen == 1 && !cluster_has_quorum());
    assert(cluster_node_state(2) == LCS_NODE_RECOVERING);

    /* It is about to follow a change. Resources wait for it, but no longer than a lease. */
    assert(cluster_quorum_returns());
    uint64_t now = fake_now_ms;
    fake_now_ms += g_state.cfg.lease_ms; g_state.peers[2].last_seen_ms = fake_now_ms;
    cluster_recompute_votes();
    assert(!cluster_quorum_returns());
    fake_now_ms = now; g_state.peers[2].last_seen_ms = now;
    assert(cluster_quorum_returns());
    /* Not for a host which is gone, or which never voted since it came back. */
    g_state.peers[2].online = false;
    cluster_recompute_votes();
    assert(!cluster_quorum_returns());
    g_state.peers[2].online = true;
    cluster_recompute_votes();
    assert(!cluster_has_quorum() && !cluster_quorum_returns());
}

int main(void)
{
    test_partitioned_restart_waits_out_forgotten_grant();
    test_elapsed_timer_without_sync_is_not_enough();
    test_generation_admission_and_matching_votes();
    return 0;
}
