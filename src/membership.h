// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_MEMBERSHIP_H
#define LCS_MEMBERSHIP_H
#include "config_bootstrap.h"
#include "config_export_protocol.h"
#include "config_runtime.h"

/* Creating, joining and leaving a cluster on disk. All functions are
 * synchronous and are used only while this host serves no resources.
 *
 * A marker file is written before and removed after every such change. While it
 * exists, all other state is unfinished or obsolete and the host is waiting. */
#define LCS_JOIN_PACKAGE_MAX LCS_CONFIG_EXPORT_MAX

/* 1 waiting because of the marker, 0 no marker, -1 storage error. */
int lcs_membership_waiting(lcs_config_store_t *store, char *err, size_t err_len);
/* Set all cluster state aside (kept once in state/removed) and wait. */
int lcs_membership_discard(lcs_config_bootstrap_t *bootstrap, char *err, size_t err_len);
/* The name under which this host joins: node = from INI, else its FQDN. */
int lcs_membership_host_name(const lcs_config_t *cfg, char name[LCS_NAME_MAX + 1], char *err, size_t err_len);
/* Identifies this installation, so that a reinstalled host is recognized. */
int lcs_membership_pair_key(lcs_config_store_t *store, char key[LCS_UUID_SIZE], char *err, size_t err_len);
/* Make this host the only member of a new cluster. Restart afterwards. */
int lcs_membership_create(lcs_config_bootstrap_t *bootstrap, const lcs_config_t *cfg, const char *address,
                          char *err, size_t err_len);
/* Everything a new host needs, including the cluster's name and secret. */
char *lcs_membership_package(const lcs_config_runtime_t *runtime, const lcs_config_t *cfg);
/* Become the joining host described by a package. Restart afterwards. */
int lcs_membership_join(lcs_config_bootstrap_t *bootstrap, const lcs_config_t *cfg, const char *package, size_t length,
                        char *err, size_t err_len);
#endif
