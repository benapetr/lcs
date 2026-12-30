// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#ifndef LCS_CONFIG_H
#define LCS_CONFIG_H
#include "diagnostic.h"

#include "common.h"
#include "source_allowlist.h"

#include <netdb.h>

// Node
typedef struct
{
    char name[LCS_NAME_MAX + 1];
    lcs_node_role_t role;
    char address[LCS_ADDR_MAX + 1];
    uint16_t port;
    bool address_set;
    struct sockaddr_storage numeric_address;
    /* Agreed host record. address/port above are what this node uses: its own
     * INI section, when present, overrides the agreed address of a host which
     * was imported from INI. A vacant slot has an empty name and no role. */
    uint32_t id;                         /* Permanent, never reused. 0 for INI only. */
    char shared_address[LCS_ADDR_MAX + 1];
    uint16_t shared_port;
    lcs_node_role_t joining_role;        /* Role after joining, while role is JOINING. */
    char pair_key[LCS_UUID_SIZE];        /* Identifies the installation which was added. */
    bool local;                          /* Has an INI section on this node. */
} lcs_node_config_t;

/* Identity of the member list which existed when definitions became dynamic.
 * It names the cluster in journals and HELLO while the host list changes. */
typedef struct
{
    char membership[65];
    uint32_t members;
    uint16_t node_count, group_count, resource_count;
    uint64_t voting_fingerprint, full_fingerprint;
} lcs_genesis_t;

// Resource group
typedef struct
{
    char name[LCS_NAME_MAX + 1];
    lcs_group_type_t type;
    lcs_group_mode_t mode;
} lcs_group_config_t;

// Resource
typedef struct
{
    lcs_resource_type_t type;
    char name[LCS_NAME_MAX + 1];
    char group_name[LCS_NAME_MAX + 1];
    char home_node_name[LCS_NAME_MAX + 1];
    char systemd_unit[LCS_NAME_MAX + 1];
    char depends_on_names[LCS_MAX_RESOURCE_DEPS][LCS_NAME_MAX + 1];
    char address[LCS_ADDR_MAX + 1];
    char interface[LCS_NAME_MAX + 1];
    char interface_original[LCS_ADDR_MAX + 1];
    char pre_start[LCS_PATH_MAX + 1];
    char post_start[LCS_PATH_MAX + 1];
    char pre_stop[LCS_PATH_MAX + 1];
    char post_stop[LCS_PATH_MAX + 1];
    int group_idx;
    int home_node_idx;
    int depends_on_idx[LCS_MAX_RESOURCE_DEPS];
    size_t depends_on_count;
    uint32_t priority;
    bool priority_set;
    bool interface_normalized;
    bool force_kill; /* Service only: SIGKILL if it still runs when its lease ended. */
    bool configured_disabled; /* Durable dynamic enabled=false policy. */
    uint64_t policy_revision; /* Last enabled-policy change; zero is default. */
    uint64_t birth_revision; /* Dynamic backend incarnation; zero for INI/bootstrap. */
} lcs_resource_config_t;

typedef struct
{
    char cluster_name[LCS_NAME_MAX + 1];
    char self_name[LCS_NAME_MAX + 1];
    char bind_address[LCS_ADDR_MAX + 1];
    char metrics_bind_address[LCS_ADDR_MAX + 1];
    char socket_path[LCS_PATH_MAX + 1];
    char pidfile_path[LCS_PATH_MAX + 1];
    char secret[LCS_NAME_MAX + 1];
    char allow_from[LCS_ALLOW_FROM_MAX + 1];
    lcs_source_allowlist_t source_allowlist;
    uint16_t port;
    uint16_t metrics_port;
    uint32_t lease_ms;
    uint32_t renew_ms;
    uint32_t peer_timeout_ms;
    uint32_t probe_count;
    uint32_t probe_timeout_ms;
    uint32_t hook_timeout_ms;
    bool syslog_enabled;
    bool metrics_enabled;
    bool peers_only;
    lcs_vip_backend_t vip_backend;
    size_t node_count;
    size_t group_count;
    size_t resource_count;
    uint32_t resource_schema_version; /* 0/1: legacy shadow; 2: incarnation snapshot. */
    char cluster_uuid[LCS_UUID_SIZE]; /* Agreed at conversion; empty for INI/bootstrap. */
    uint32_t self_id;                 /* This host's permanent number, once known. */
    bool self_named;                  /* node = is set in the INI file. */
    size_t ignored_sections;          /* Skipped by lcs_config_load_cluster. */
    bool dynamic_hosts;               /* nodes[] are fixed slots from an agreed snapshot. */
    uint32_t next_host_id;
    uint64_t hosts_revision;          /* Snapshot revision which supplied nodes[]. */
    lcs_genesis_t genesis;
    lcs_node_config_t nodes[LCS_MAX_NODES];
    lcs_group_config_t groups[LCS_MAX_GROUPS];
    lcs_resource_config_t resources[LCS_MAX_RESOURCES];
} lcs_config_t;

void      lcs_config_init_defaults(lcs_config_t *cfg);
int       lcs_config_load(const char *path, lcs_config_t *cfg, char *err, size_t err_len);
/* For a host whose state directory describes the cluster: other sections than
 * [cluster] are skipped, whatever they contain. Kept [node] entries only tell how
 * this host reaches original members; the list may lack this host. */
int       lcs_config_load_cluster(const char *path, lcs_config_t *cfg, char *err, size_t err_len);
int       lcs_config_self_index(const lcs_config_t *cfg);
int       lcs_config_node_index(const lcs_config_t *cfg, const char *name);
int       lcs_config_group_index(const lcs_config_t *cfg, const char *name);
int       lcs_config_resource_index(const lcs_config_t *cfg, const char *name);
/* Whether both would use the same address or systemd unit. */
bool      lcs_config_same_backend(const lcs_resource_config_t *a, const lcs_resource_config_t *b);
/* Stricter than what a configuration may contain, because 1.1 accepted more: a
 * VIP address which a host can have, and a unit which can be started. */
bool      lcs_config_backend_usable(const lcs_resource_config_t *resource);
int       lcs_config_validate(lcs_config_t *cfg, char *err, size_t err_len);
/* Canonical ordering followed by the common INI/JSON candidate validation. */
int lcs_config_finalize_diagnostic(lcs_config_t *cfg, char *err, size_t err_len, lcs_diagnostic_t *diagnostic);
int lcs_config_validate_diagnostic(lcs_config_t *cfg, char *err, size_t err_len, lcs_diagnostic_t *diagnostic);
int       lcs_config_finalize(lcs_config_t *cfg, char *err, size_t err_len);
uint32_t  lcs_config_quorum(const lcs_config_t *cfg);
size_t    lcs_config_host_count(const lcs_config_t *cfg);
static inline bool lcs_config_host_present(const lcs_config_t *cfg, size_t slot)
{ return slot < cfg->node_count && cfg->nodes[slot].name[0]; }
/* Counts for quorum. Vacant slots and joining hosts do not. */
static inline bool lcs_config_host_votes(const lcs_config_t *cfg, size_t slot)
{ return lcs_config_host_present(cfg, slot) && cfg->nodes[slot].role != LCS_NODE_JOINING; }
static inline lcs_node_role_t lcs_config_member_role(const lcs_node_config_t *node)
{ return node->role == LCS_NODE_JOINING ? node->joining_role : node->role; }
/* Slot of the host with this permanent number, or -1. */
int       lcs_config_host_by_id(const lcs_config_t *cfg, uint32_t id);
uint64_t  lcs_config_voting_fingerprint(const lcs_config_t *cfg);
uint64_t  lcs_config_full_fingerprint(const lcs_config_t *cfg);
bool      lcs_config_source_is_peer(const lcs_config_t *cfg, const struct sockaddr *source);

#endif
