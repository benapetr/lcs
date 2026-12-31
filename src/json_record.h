// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_JSON_RECORD_H
#define LCS_JSON_RECORD_H

#include <jansson.h>
#include <stdbool.h>
#include <stddef.h>

/* What the records in the state directory have in common. */
int lcs_sha256_hex(const void *data, size_t length, char digest[65]);
/* Digest of the compact, sorted, ASCII-only text of an object. */
int lcs_json_digest(json_t *object, char digest[65]);
/* The object has all of these keys and no others. */
bool lcs_json_exact_keys(json_t *object, const char *const *keys);
/* Adds "checksum" and returns the text to store, NULL on failure. */
char *lcs_json_seal(json_t *root);
/* Checks "checksum" and removes it. */
bool lcs_json_unseal(json_t *root);

#endif
