// SPDX-License-Identifier: GPL-3.0-or-later
#include "pairing.h"
#include <jansson.h>
#include <stdio.h>
#include <string.h>

static char *text(json_t *root)
{
    char *result = root ? json_dumps(root, JSON_COMPACT | JSON_SORT_KEYS) : NULL;
    json_decref(root);
    return result;
}

void lcs_pairing_secret(const char *secret, char text[LCS_PAIRING_SECRET_SIZE])
{
    *text = 0;
    for (size_t i = 0; secret[i] && i < LCS_NAME_MAX; i++) snprintf(text + 2 * i, 3, "%02x", (unsigned char)secret[i]);
}

char *lcs_pairing_query(const char *cluster, const char *secret, const char *uuid, uint32_t removed_id, uint64_t revision)
{
    return text(json_pack("{s:s,s:s,s:s,s:I,s:I}", "cluster", cluster, "secret", secret, "uuid", uuid,
        "removed", (json_int_t)removed_id, "revision", (json_int_t)revision));
}

char *lcs_pairing_answer(const lcs_config_t *cfg, const char *name, const char *pair_key, const char *uuid,
                         const char *problem, const void *query, size_t length)
{
    json_error_t error;
    json_t *root = json_loadb(query, length, JSON_REJECT_DUPLICATES, &error);
    const char *cluster = json_string_value(json_object_get(root, "cluster"));
    const char *secret = json_string_value(json_object_get(root, "secret"));
    char *answer, own[LCS_PAIRING_SECRET_SIZE];
    lcs_pairing_secret(cfg->secret, own);
    int self = uuid ? lcs_config_node_index(cfg, name) : -1;
    if (!cluster || !secret) answer = text(json_pack("{s:s}", "error", "invalid"));
    else if (strcmp(cluster, cfg->cluster_name)) answer = text(json_pack("{s:s}", "error", "cluster-name"));
    else if (strcmp(secret, own)) answer = text(json_pack("{s:s}", "error", "secret"));
    else if (problem) answer = text(json_pack("{s:s,s:s}", "error", "host-name", "message", problem));
    else answer = text(json_pack("{s:s,s:s,s:s,s:s,s:s,s:I}", "name", name, "pair_key", pair_key,
        "state", uuid ? "member" : "waiting", "uuid", uuid ? uuid : "", "version", LCS_VERSION,
        "id", (json_int_t)(self < 0 ? 0 : cfg->nodes[self].id)));
    json_decref(root);
    return answer;
}

uint64_t lcs_pairing_removed(const lcs_config_t *cfg, uint32_t id, const void *query, size_t length)
{
    json_error_t error;
    json_t *root = json_loadb(query, length, JSON_REJECT_DUPLICATES, &error);
    const char *cluster, *secret, *uuid; json_int_t removed, revision; char own[LCS_PAIRING_SECRET_SIZE];
    lcs_pairing_secret(cfg->secret, own);
    bool told = root && id && !json_unpack(root, "{s:s,s:s,s:s,s:I,s:I}", "cluster", &cluster, "secret", &secret, "uuid", &uuid,
            "removed", &removed, "revision", &revision) &&
        !strcmp(cluster, cfg->cluster_name) && !strcmp(secret, own) && !strcmp(uuid, cfg->cluster_uuid) &&
        removed == (json_int_t)id && revision > 0;
    json_decref(root);
    return told ? (uint64_t)revision : 0;
}
