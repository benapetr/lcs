// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_CLUSTER_RECORD_H
#define LCS_CLUSTER_RECORD_H
#include "config_store.h"
#include "config.h"

#define LCS_CLUSTER_RECORD "cluster.json"
#define LCS_CLUSTER_RECORD_MAX 65536u

/* What every member must know before it can read its journals: the cluster's
 * name and timers, this node's name, and the member list which existed when the
 * cluster was created or converted. INI [node] sections are not needed once
 * this record exists. Later host changes live in the agreed snapshots. */

/* cfg supplies the original members and a bound genesis identity. Replaces
 * a record left by an interrupted attempt. Synchronous; use before listeners or in the worker. */
int lcs_cluster_record_save(lcs_config_store_t *store, const lcs_config_t *cfg, char *err, size_t err_len);
/* 0 applied to cfg, 1 no record, -1 invalid or for another cluster. Addresses
 * from this node's INI sections keep precedence. explicit_name tells whether
 * the INI file names this node; a contradiction is an error. */
int lcs_cluster_record_load(lcs_config_store_t *store, lcs_config_t *cfg, bool explicit_name, char *err, size_t err_len);
/* The same record as text, for a new member. */
char *lcs_cluster_record_encode(const lcs_config_t *cfg, const char *member, uint32_t member_id);
int lcs_cluster_record_decode(const char *text, size_t length, lcs_config_t *cfg, char member[LCS_NAME_MAX + 1],
                              char *err, size_t err_len);
#endif
