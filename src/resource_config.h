// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef LCS_RESOURCE_CONFIG_H
#define LCS_RESOURCE_CONFIG_H

#include "config.h"

#define LCS_RESOURCE_SCHEMA_VERSION 1
#define LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION 2
#define LCS_RESOURCE_DOCUMENT_MAX (512u * 1024u)
#define LCS_RESOURCE_REVISION_MAX INT64_MAX

/* A JSON string, or an object with the bytes in hex if text is not valid UTF-8. */
struct json_t *lcs_resource_config_text(const char *text, size_t length);

int lcs_resource_config_decode_diagnostic(const char *document, size_t length,
                               const lcs_config_t *base, lcs_config_t *candidate,
                               uint64_t *revision, char *err, size_t err_len, lcs_diagnostic_t *diagnostic);
int lcs_resource_config_edit_diagnostic(const lcs_config_t *base, uint64_t current_revision,
                             uint64_t expected_revision, int argc,
                             const char *const *argv, lcs_config_t *candidate,
                             char *err, size_t err_len, lcs_diagnostic_t *diagnostic);
int lcs_resource_config_import_diagnostic(const lcs_config_t *base, uint64_t current_revision,
                                 uint64_t expected_revision, const char *document, size_t length,
                                 lcs_config_t *candidate, char *err, size_t err_len, lcs_diagnostic_t *diagnostic);

int lcs_resource_config_check_import(const lcs_config_t *local, const char *document, size_t length, lcs_config_t *candidate,
                                     uint32_t *schema, uint64_t *revision, char *err, size_t err_len, lcs_diagnostic_t *diagnostic);

/* Refuse an address or unit which is unusable, or which two resources would
 * use. What base already has is left alone, or no other change would be possible. */
int lcs_resource_config_check_backends(const lcs_config_t *base, const lcs_config_t *candidate,
                                         char *err, size_t err_len, lcs_diagnostic_t *diagnostic);

/* These helpers construct candidates only. They never authorize a commit or
 * change the running daemon. Caller owns the malloc-allocated encoded result.
 * Decoding replaces only groups/resources in a copy of base. Outputs are left
 * untouched on failure. Revision zero is reserved for legacy bootstrap. */
int lcs_resource_config_encode(const lcs_config_t *cfg, uint64_t revision,
                               char **document, size_t *length,
                               char *err, size_t err_len);
int lcs_resource_config_decode(const char *document, size_t length,
                               const lcs_config_t *base, lcs_config_t *candidate,
                               uint64_t *revision, char *err, size_t err_len);

/* Construct a validated candidate from pcs-style argv (starting with resource).
 * This helper does not submit: the live CLI must authorize and durably commit
 * the result through the shared transaction path before runtime application. */
int lcs_resource_config_edit(const lcs_config_t *base, uint64_t current_revision,
                             uint64_t expected_revision, int argc,
                             const char *const *argv, lcs_config_t *candidate,
                             char *err, size_t err_len);

/* Replace all resource/group definitions from a schema-1/2 document. Source
 * revision/incarnations are validated but never used as successor authority.
 * Allocate identities from the active predecessor; output unchanged on failure. */
int lcs_resource_config_import(const lcs_config_t *base, uint64_t current_revision,
                                 uint64_t expected_revision, const char *document, size_t length,
                                 lcs_config_t *candidate, char *err, size_t err_len);

/* Identity-aware candidates for future dynamic authority. Activation is a
 * definitions-preserving successor from schema 1 to 2; later edits allocate
 * birth_revision only for new/replaced backends. validate_successor verifies
 * immediate history (including schema downgrade rejection), not quorum proof.
 * assign validates a private candidate and leaves output untouched on error. */
int lcs_resource_config_assign_identities(const lcs_config_t *base,
                                          uint64_t current_revision,
                                          const lcs_config_t *proposed,
                                          lcs_config_t *candidate,
                                          char *err, size_t err_len);
int lcs_resource_config_validate_successor(const lcs_config_t *base,
                                           uint64_t current_revision,
                                           const lcs_config_t *candidate,
                                           uint64_t revision,
                                           char *err, size_t err_len);

/* How many voting hosts were added or removed between two snapshots. Consecutive
 * decisions may differ by one, so that their majorities always overlap. */
size_t lcs_resource_config_voter_changes(const lcs_config_t *before, const lcs_config_t *after);
/* Raise both to the timing in a snapshot, if it has one and that is longer. */
void lcs_resource_config_longest_timing(const char *document, size_t length, uint32_t *lease_ms, uint32_t *peer_timeout_ms);
/* Give base the timing and hosts of a decoded newer snapshot, keeping the
 * addresses which this node's INI file overrides. */
void lcs_resource_config_adopt_cluster(lcs_config_t *base, const lcs_config_t *snapshot, uint64_t revision);

#endif
