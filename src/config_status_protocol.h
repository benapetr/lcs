// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_CONFIG_STATUS_PROTOCOL_H
#define LCS_CONFIG_STATUS_PROTOCOL_H

#include "protocol.h"
#include "diagnostic_protocol.h"
#include "config_stops.h"

#define LCS_CONFIG_STATUS_DIGEST_SIZE 65
#define LCS_CONFIG_STATUS_FORMAT 1
#define LCS_CONFIG_STATUS_LOCAL_FORMAT 6

enum { LCS_CONFIG_AUTHORITY_INI = 0, LCS_CONFIG_AUTHORITY_JSON = 1 };
enum
{
    LCS_CONFIG_DIAG_LEGACY = 0,
    LCS_CONFIG_DIAG_RECOVERING,
    LCS_CONFIG_DIAG_BLOCKED,
    LCS_CONFIG_DIAG_ADMITTING,
    LCS_CONFIG_DIAG_ACTIVE,
    LCS_CONFIG_DIAG_FAILED,
    LCS_CONFIG_DIAG_STOPPING,
    LCS_CONFIG_DIAG_FROZEN,
};

/* Advisory bootstrap status, bound to the established peer session. It is not
 * a promise, acceptance, activation-readiness acknowledgement, or authority. */
typedef struct
{
    uint64_t serial;
    uint8_t prepared;
    char membership[LCS_CONFIG_STATUS_DIGEST_SIZE];
    char baseline[LCS_CONFIG_STATUS_DIGEST_SIZE];
    char cluster_uuid[LCS_UUID_SIZE]; /* Empty until dynamic definitions are installed. */
    lcs_config_claims_t claims;
} lcs_config_status_t;

typedef struct
{
    char name[LCS_NAME_MAX + 1];
    uint16_t role;
    uint16_t protocol;
    uint8_t connected;
    uint8_t known;
    lcs_config_status_t status;
} lcs_config_status_node_t;

typedef struct
{
    uint16_t count;
    uint16_t self;
    lcs_config_status_node_t nodes[LCS_MAX_NODES];
    /* Local format 6 only, never peer readiness/agreement evidence. The
     * separate advisory peer metadata stays format 1. No previous unreleased
     * local diagnostic format is accepted. */
    uint8_t authority, admitted, dynamic_commands;
    uint16_t phase;
    uint64_t committed_revision, applied_revision, pending_revision;
    char committed_digest[LCS_CONFIG_STATUS_DIGEST_SIZE];
    char applied_digest[LCS_CONFIG_STATUS_DIGEST_SIZE];
    char pending_digest[LCS_CONFIG_STATUS_DIGEST_SIZE];
    char error[256]; /* Internal daemon log detail; never serialized. */
    lcs_diagnostic_t diagnostic;
} lcs_config_status_view_t;

const char *lcs_config_status_phase_name(uint16_t phase);

int lcs_config_status_encode(const lcs_config_status_t *status, void *payload, size_t cap, size_t *length);
int lcs_config_status_decode(const void *payload, size_t length, lcs_config_status_t *status);
bool lcs_config_status_equal(const lcs_config_status_t *a, const lcs_config_status_t *b);
int lcs_config_status_view_encode(const lcs_config_status_view_t *view, void *payload, size_t cap, size_t *length);
int lcs_config_status_view_decode(const void *payload, size_t length, lcs_config_status_view_t *view);
bool lcs_config_status_node_matches(const lcs_config_status_view_t *view, size_t node);

#endif
