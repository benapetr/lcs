// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_PAIRING_H
#define LCS_PAIRING_H
#include "config.h"

/* JSON messages between "lcs host add" and the new host. Cluster name and
 * secret must match on both sides; afterwards the cluster UUID decides. */
#define LCS_JOIN_CHUNK_HEADER 8u /* total and offset, 32 bits each */

char *lcs_pairing_query(const char *cluster, const char *secret, const char *uuid);
/* uuid is NULL while waiting. problem explains why this host has no usable name. */
char *lcs_pairing_answer(const lcs_config_t *cfg, const char *name, const char *pair_key, const char *uuid,
                         const char *problem, const void *query, size_t length);
#endif
