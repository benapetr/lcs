// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#ifndef LCS_CLUSTER_H
#define LCS_CLUSTER_H

#include "daemon_state.h"

#include <stddef.h>

bool        cluster_node_is_online(size_t node_idx);
lcs_node_state_t cluster_node_state(size_t node_idx);
int         cluster_first_online_full_member(void);
const char *cluster_node_name_or_none(int node_idx);
int         cluster_has_quorum(void);
/* For status, monitoring and metrics. Every configuration change takes the votes
 * of connected hosts away for a moment, in which their resources keep running. */
lcs_node_state_t cluster_reported_node_state(size_t node_idx);
uint32_t    cluster_reported_votes(void);
bool        cluster_reported_quorum(void);
bool cluster_quorum_returns(void);
bool        cluster_local_voting_ready(void);
void        cluster_update_recovery_state(void);
void        cluster_recompute_votes(void);

// Decode and merge a peer's cluster-state snapshot (mix of resource ownership, lease epochs, conflict state, and counters)
// received over the peer network protocol.

// Returns 0 on success, -1 on invalid payload or if the sender's instance ID doesn't match
// the expected one for the source node index.
int cluster_apply_state(const void *payload, size_t len, int source_node_idx);

// Encode this daemon's current cluster-state snapshot for transmission to
// peers. Used for periodic state sync and state-sync replies.

// Returns 0 on success, -1 if the payload buffer is too small.
int cluster_encode_state(unsigned char *payload, size_t cap, size_t *len);

#endif
