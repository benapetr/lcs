// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_PAIRING_H
#define LCS_PAIRING_H
#include "config.h"

/* JSON messages between "lcs host add" and the new host. Cluster name and
 * secret must match on both sides; afterwards the cluster UUID decides. */
#define LCS_JOIN_CHUNK_HEADER 8u /* total and offset, 32 bits each */

/* JSON holds only valid UTF-8, a secret may be anything. Messages contain this text. */
#define LCS_PAIRING_SECRET_SIZE (2u * LCS_NAME_MAX + 1u)
void lcs_pairing_secret(const char *secret, char text[LCS_PAIRING_SECRET_SIZE]);
/* secret as given by lcs_pairing_secret. removed_id: number of the asked host, if it
 * was removed from this cluster, whose list then has this revision; otherwise 0. */
char *lcs_pairing_query(const char *cluster, const char *secret, const char *uuid, uint32_t removed_id, uint64_t revision);
/* uuid is NULL while waiting. problem explains why this host has no usable name. */
char *lcs_pairing_answer(const lcs_config_t *cfg, const char *name, const char *pair_key, const char *uuid,
                         const char *problem, const void *query, size_t length);
/* Revision of the list from which the sender says this member was removed, or 0. */
uint64_t lcs_pairing_removed(const lcs_config_t *cfg, uint32_t id, const void *query, size_t length);
#endif
