// SPDX-License-Identifier: GPL-3.0-or-later
#include "pairing.h"
#include <jansson.h>
#include <string.h>

static char *text(json_t *root)
{
    char *result = root ? json_dumps(root, JSON_COMPACT | JSON_SORT_KEYS) : NULL;
    json_decref(root);
    return result;
}

char *lcs_pairing_query(const char *cluster, const char *secret, const char *uuid)
{ return text(json_pack("{s:s,s:s,s:s}", "cluster", cluster, "secret", secret, "uuid", uuid)); }

char *lcs_pairing_answer(const lcs_config_t *cfg, const char *name, const char *pair_key, const char *uuid,
                         const char *problem, const void *query, size_t length)
{
    json_error_t error;
    json_t *root = json_loadb(query, length, JSON_REJECT_DUPLICATES, &error);
    const char *cluster = json_string_value(json_object_get(root, "cluster"));
    const char *secret = json_string_value(json_object_get(root, "secret"));
    char *answer;
    if (!cluster || !secret) answer = text(json_pack("{s:s}", "error", "invalid"));
    else if (strcmp(cluster, cfg->cluster_name)) answer = text(json_pack("{s:s}", "error", "cluster-name"));
    else if (strcmp(secret, cfg->secret)) answer = text(json_pack("{s:s}", "error", "secret"));
    else if (problem) answer = text(json_pack("{s:s,s:s}", "error", "host-name", "message", problem));
    else answer = text(json_pack("{s:s,s:s,s:s,s:s,s:s}", "name", name, "pair_key", pair_key,
        "state", uuid ? "member" : "waiting", "uuid", uuid ? uuid : "", "version", LCS_VERSION));
    json_decref(root);
    return answer;
}
