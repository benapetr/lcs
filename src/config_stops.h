// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_CONFIG_STOPS_H
#define LCS_CONFIG_STOPS_H
#include "config.h"

/* Evidence that old backends cannot run beside new definitions.
 *
 * A member claims a revision once every local backend outside that revision is
 * stopped and fenced. The claim holds for the rest of the cluster's history:
 * committed revisions are linear, the pending target was durable before the
 * claim, and a restarted daemon cleans up and catches up before hosting. Claims
 * therefore survive lost sessions and need neither rounds nor retirement.
 *
 * A full member may install a revision when every other full member claimed it.
 * An unreachable member without a claim is excused after its timeout, but the
 * installation is then UNVERIFIED: voters must withhold grants for resources
 * introduced by it until a lease granted before their own installation has
 * expired. Any majority that could renew the old lease shares a voter with the
 * majority granting the new one, as in ordinary restart recovery. */
typedef struct
{
    uint64_t stopped, cleared, verified; /* Local; 0 means no claim. */
    bool failed;                         /* Local cleanup failed; an operator must repair it. */
    uint64_t peer_stopped[LCS_MAX_NODES], peer_cleared[LCS_MAX_NODES], peer_verified[LCS_MAX_NODES];
    uint32_t peer_failed, online;
    uint64_t absent_since[LCS_MAX_NODES];
} lcs_config_stops_t;

/* Advertised in the post-HELLO metadata; advisory until bound to a session. */
typedef struct
{
    uint64_t stopped, cleared;
    uint8_t cleared_verified, failed;
} lcs_config_claims_t;

bool lcs_config_claims_valid(const lcs_config_claims_t *claims);
bool lcs_config_claims_equal(const lcs_config_claims_t *a, const lcs_config_claims_t *b);
lcs_config_claims_t lcs_config_stops_claims(const lcs_config_stops_t *stops);

/* Only after complete local drain/cleanup, with reactivation fenced. From then on
 * the switch depends on the other members only, not on local storage. */
void lcs_config_stops_claim(lcs_config_stops_t *stops, uint64_t revision);
/* This member may install revision now. A quorum-only member follows it. */
void lcs_config_stops_clear(lcs_config_stops_t *stops, uint64_t revision, bool verified);
/* Caller authenticates the configured peer and its cluster first. */
void lcs_config_stops_observe(lcs_config_stops_t *stops, size_t node, const lcs_config_claims_t *claims);
/* A different host now occupies this slot. */
void lcs_config_stops_forget(lcs_config_stops_t *stops, size_t node);
/* Call every tick with currently online peers, before check. */
void lcs_config_stops_process(lcs_config_stops_t *stops, const lcs_config_t *cfg, uint32_t online, uint64_t now_ms);
/* May this member install? See verified. A reachable member is never excused:
 * it may still be stopping. err names one whose cleanup needs repair, and is
 * otherwise empty; keep asking, since the repair needs no action here.
 * target, when known, is the configuration being installed. A connected host
 * which becomes a member with it must have stored it first: leases depend on its
 * vote from then on. The same holds for a quorum-only host without which there
 * would be no majority. */
bool lcs_config_stops_check(const lcs_config_stops_t *stops, const lcs_config_t *cfg, const lcs_config_t *target, size_t self,
                           uint64_t revision, uint64_t now_ms, bool *verified, char *err, size_t err_len);
#endif
