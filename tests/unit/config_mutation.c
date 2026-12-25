// SPDX-License-Identifier: GPL-3.0-or-later
#include "config_mutation_protocol.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void test_typed_response(void)
{
    unsigned char payload[1024], saved[1024]; size_t length;
    lcs_diagnostic_t diagnostic, decoded;
    lcs_diagnostic_set(&diagnostic, LCS_DIAG_INVALID_ADDRESS, "vip1", "address", "192.0.2.1");
    diagnostic.line = 17;
    assert(!lcs_cli_result_encode(payload, sizeof(payload), &length, -1, &diagnostic));
    assert(length == 6u + LCS_DIAGNOSTIC_SIZE);
    memcpy(saved, payload, length); int32_t status;
    assert(!lcs_cli_result_decode(payload, length, &status, &decoded));
    assert(status == -1 && decoded.code == LCS_DIAG_INVALID_ADDRESS && decoded.line == 17);
    assert(!strcmp(decoded.subject, "vip1") && !strcmp(decoded.field, "address") && !strcmp(decoded.value, "192.0.2.1"));
    for (size_t i = 0; i < length; i++) assert(lcs_cli_result_decode(payload, i, &status, &decoded) < 0);
    assert(lcs_cli_result_decode(payload, length + 1, &status, &decoded) < 0);
    payload[1] = 1; assert(lcs_cli_result_decode(payload, length, &status, &decoded) < 0);
    memcpy(payload, saved, length); payload[length - 1] = 'x';
    assert(lcs_cli_result_decode(payload, length, &status, &decoded) < 0);
    diagnostic.code = UINT16_MAX; /* Unknown codes remain displayable as numeric data. */
    assert(!lcs_cli_result_encode(payload, sizeof(payload), &length, -1, &diagnostic));
    assert(!lcs_cli_result_decode(payload, length, &status, &decoded) && decoded.code == UINT16_MAX);
    assert(!strcmp(lcs_diagnostic_name(decoded.code), "unknown-error"));
}

int main(void)
{
    test_typed_response();
    lcs_config_mutation_t *request = calloc(1, sizeof(*request)), *decoded = malloc(sizeof(*decoded));
    assert(request && decoded); strcpy(request->id, "edit-a"); request->argc = 4;
    request->argv[0] = "resource"; request->argv[1] = "update"; request->argv[2] = "vip1"; request->argv[3] = "home_node=";
    unsigned char payload[LCS_MAX_FRAME + 1], copy[LCS_MAX_FRAME + 1]; size_t length;
    assert(!lcs_config_mutation_encode(request, payload, sizeof(payload), &length));
    assert(!lcs_config_mutation_decode(payload, length, decoded));
    assert(!decoded->revision_set && !decoded->digest_set && !strcmp(decoded->argv[3], "home_node="));
    for (size_t n = 0; n < length; n++) assert(lcs_config_mutation_decode(payload, n, decoded) < 0);
    memcpy(copy, payload, length); copy[length] = 0; assert(lcs_config_mutation_decode(copy, length + 1, decoded) < 0);
    copy[1] = 1; assert(lcs_config_mutation_decode(copy, length, decoded) < 0);
    memcpy(copy, payload, length); copy[2 + strlen(request->id) + 1] = 'x';
    assert(lcs_config_mutation_decode(copy, length, decoded) < 0); /* Noncanonical fixed padding. */
    memcpy(copy, payload, length); copy[66] = 4; assert(lcs_config_mutation_decode(copy, length, decoded) < 0);
    memcpy(copy, payload, length); copy[74] = 1; assert(lcs_config_mutation_decode(copy, length, decoded) < 0); /* Unset revision must be zero. */
    memcpy(copy, payload, length); copy[length - 1] = 0; assert(lcs_config_mutation_decode(copy, length, decoded) < 0);
    request->revision_set = request->digest_set = true; request->revision = 7;
    memset(request->digest, 'a', 64); request->digest[64] = 0;
    assert(!lcs_config_mutation_encode(request, payload, sizeof(payload), &length));
    assert(!lcs_config_mutation_decode(payload, length, decoded) && decoded->revision == 7 && decoded->digest_set);
    request->digest[0] = 'A'; assert(lcs_config_mutation_encode(request, payload, sizeof(payload), &length) < 0); request->digest[0] = 'a';
    request->argc = 65; assert(lcs_config_mutation_encode(request, payload, sizeof(payload), &length) < 0);
    request->argc = 4; request->argv[3] = NULL; assert(lcs_config_mutation_encode(request, payload, sizeof(payload), &length) < 0);
    request->argc = 3; request->argv[0] = "config"; request->argv[1] = "import"; request->argv[2] = "json";
    uint32_t total, offset; const void *data; size_t size;
    assert(!lcs_config_import_begin_encode(request, LCS_RESOURCE_DOCUMENT_MAX, payload, sizeof(payload), &length));
    assert(!lcs_config_import_begin_decode(payload, length, decoded, &total) && total == LCS_RESOURCE_DOCUMENT_MAX);
    for (size_t n = 0; n < length; n++) assert(lcs_config_import_begin_decode(payload, n, decoded, &total) < 0);
    assert(lcs_config_import_begin_decode(payload, length + 1, decoded, &total) < 0);
    assert(lcs_config_import_begin_encode(request, 0, payload, sizeof(payload), &length) < 0);
    assert(lcs_config_import_begin_encode(request, LCS_RESOURCE_DOCUMENT_MAX + 1u, payload, sizeof(payload), &length) < 0);
    request->argv[2] = "other"; assert(lcs_config_import_begin_encode(request, 1, payload, sizeof(payload), &length) < 0);
    char *block = malloc(LCS_MAX_FRAME); assert(block); memset(block, 'x', LCS_MAX_FRAME);
    assert(!lcs_config_import_chunk_encode(0, block, LCS_MAX_FRAME - LCS_CONFIG_IMPORT_CHUNK_HEADER, payload, sizeof(payload), &length));
    assert(length == LCS_MAX_FRAME && !lcs_config_import_chunk_decode(payload, length, &offset, &data, &size));
    assert(offset == 0 && size == LCS_MAX_FRAME - LCS_CONFIG_IMPORT_CHUNK_HEADER && !memcmp(data, block, size));
    assert(lcs_config_import_chunk_decode(payload, length + 1, &offset, &data, &size) < 0);
    assert(lcs_config_import_chunk_encode(0, block, LCS_MAX_FRAME, payload, sizeof(payload), &length) < 0);
    assert(lcs_config_import_chunk_encode(LCS_RESOURCE_DOCUMENT_MAX - 1, block, 2, payload, sizeof(payload), &length) < 0);
    assert(lcs_config_import_chunk_encode(0, block, 0, payload, sizeof(payload), &length) < 0);
    assert(!lcs_config_import_chunk_encode(LCS_RESOURCE_DOCUMENT_MAX - 1, block, 1, payload, sizeof(payload), &length));
    assert(!lcs_config_import_chunk_decode(payload, length, &offset, &data, &size) && size == 1);
    payload[1] = 2; assert(lcs_config_import_chunk_decode(payload, length, &offset, &data, &size) < 0);
    free(block);
    free(request); free(decoded);

    lcs_config_mutation_result_t unchanged = {.result = LCS_CONFIG_MUTATION_UNCHANGED}, no_op;
    strcpy(unchanged.request.id, "no-op-a"); unchanged.request.history = LCS_CONFIG_HISTORY_AVAILABLE;
    unchanged.unchanged_revision = 7; memset(unchanged.unchanged_digest, 'a', 64);
    assert(!lcs_config_mutation_result_encode(&unchanged, payload, sizeof(payload), &length));
    assert(!lcs_config_mutation_result_decode(payload, length, &no_op));
    assert(no_op.result == LCS_CONFIG_MUTATION_UNCHANGED && no_op.unchanged_revision == 7);
    assert(no_op.request.state == LCS_CONFIG_REQUEST_UNKNOWN && !no_op.request.base_revision);
    unchanged.unchanged_revision = 0;
    assert(lcs_config_mutation_result_encode(&unchanged, payload, sizeof(payload), &length) < 0);
    lcs_config_mutation_result_t result = {.result = LCS_CONFIG_MUTATION_UNKNOWN}; strcpy(result.request.id, "edit-a"); lcs_diagnostic_set(&result.diagnostic, LCS_DIAG_INVALID_ADDRESS, "vip1", "address", "192.0.2.1");
    lcs_config_mutation_result_t outcome;
    assert(!lcs_config_mutation_result_encode(&result, payload, sizeof(payload), &length));
    assert(length == LCS_CONFIG_MUTATION_RESPONSE_SIZE && !lcs_config_mutation_result_decode(payload, length, &outcome));
    assert(outcome.diagnostic.code == LCS_DIAG_INVALID_ADDRESS && !strcmp(outcome.diagnostic.value, "192.0.2.1"));
    for (size_t n = 0; n < length; n++) assert(lcs_config_mutation_result_decode(payload, n, &outcome) < 0);
    assert(lcs_config_mutation_result_decode(payload, length + 1, &outcome) < 0);
    result.result = LCS_CONFIG_MUTATION_APPLIED; assert(lcs_config_mutation_result_encode(&result, payload, sizeof(payload), &length) < 0);
    result.result = LCS_CONFIG_MUTATION_PENDING; assert(lcs_config_mutation_result_encode(&result, payload, sizeof(payload), &length) < 0);
    result.request.history = LCS_CONFIG_HISTORY_AVAILABLE; result.request.state = LCS_CONFIG_REQUEST_COMMITTED;
    memset(result.request.base_digest, 'b', 64); memset(result.request.value_digest, 'c', 64);
    assert(!lcs_config_mutation_result_encode(&result, payload, sizeof(payload), &length));
    assert(!lcs_config_mutation_result_decode(payload, length, &outcome) && outcome.result == LCS_CONFIG_MUTATION_PENDING);
    result.request.state = LCS_CONFIG_REQUEST_APPLIED; result.result = LCS_CONFIG_MUTATION_APPLIED;
    assert(!lcs_config_mutation_result_encode(&result, payload, sizeof(payload), &length));
    assert(!lcs_config_mutation_result_decode(payload, length, &outcome) && outcome.request.state == LCS_CONFIG_REQUEST_APPLIED);
    payload[2] = LCS_CONFIG_MUTATION_REJECTED; assert(lcs_config_mutation_result_decode(payload, length, &outcome) < 0);
    result.result = LCS_CONFIG_MUTATION_REJECTED; assert(lcs_config_mutation_result_encode(&result, payload, sizeof(payload), &length) < 0);
    puts("bounded definition mutation request/result codec unit tests passed");
    return 0;
}
