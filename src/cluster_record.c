// SPDX-License-Identifier: GPL-3.0-or-later
#include "cluster_record.h"
#include "util.h"
#include <jansson.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fail(char *err, size_t len, const char *message)
{
    if (err && len) snprintf(err, len, "cluster record: %s", message);
    return -1;
}

static int checksum(json_t *root, char hash[65])
{
    char *text = json_dumps(root, JSON_SORT_KEYS | JSON_COMPACT | JSON_ENSURE_ASCII);
    unsigned char digest[SHA256_DIGEST_LENGTH];
    if (!text || !SHA256((const unsigned char *)text, strlen(text), digest)) { free(text); return -1; }
    free(text);
    for (size_t i = 0; i < sizeof(digest); i++) snprintf(hash + 2 * i, 3, "%02x", digest[i]);
    return 0;
}

char *lcs_cluster_record_encode(const lcs_config_t *cfg, const char *member, uint32_t member_id)
{
    const lcs_genesis_t *g = &cfg->genesis;
    char voting[17], full[17], hash[65], *text = NULL;
    snprintf(voting, sizeof(voting), "%016llx", (unsigned long long)g->voting_fingerprint);
    snprintf(full, sizeof(full), "%016llx", (unsigned long long)g->full_fingerprint);
    json_t *hosts = json_array(), *root = json_pack("{s:i,s:s,s:s,s:I,s:I,s:I,s:I,s:s,s:I,s:I,s:I,s:I,s:s,s:s}",
        "record_version", 1, "cluster", cfg->cluster_name, "member", member, "member_id", (json_int_t)member_id,
        "lease_ms", (json_int_t)cfg->lease_ms, "renew_ms", (json_int_t)cfg->renew_ms,
        "peer_timeout_ms", (json_int_t)cfg->peer_timeout_ms, "membership", g->membership,
        "members", (json_int_t)g->members, "node_count", (json_int_t)g->node_count,
        "group_count", (json_int_t)g->group_count, "resource_count", (json_int_t)g->resource_count,
        "voting_fingerprint", voting, "full_fingerprint", full);
    bool ok = hosts && root;
    for (size_t i = 0; ok && !cfg->dynamic_hosts && i < cfg->node_count; i++)
        ok = !json_array_append_new(hosts, json_pack("{s:s,s:i,s:s,s:i}", "name", cfg->nodes[i].name,
            "role", (int)cfg->nodes[i].role, "address", cfg->nodes[i].address_set ? cfg->nodes[i].address : "",
            "port", (int)cfg->nodes[i].port));
    if (ok && !json_object_set(root, "hosts", hosts) && !checksum(root, hash) &&
        !json_object_set_new(root, "checksum", json_string(hash)))
        text = json_dumps(root, JSON_SORT_KEYS | JSON_INDENT(2) | JSON_ENSURE_ASCII);
    json_decref(hosts); json_decref(root);
    return text;
}

static int text_field(json_t *root, const char *key, char *dst, size_t cap)
{
    json_t *value = json_object_get(root, key); const char *text = json_string_value(value);
    if (!text || strlen(text) != json_string_length(value) || strlen(text) >= cap) return -1;
    memcpy(dst, text, strlen(text) + 1); return 0;
}

static int number(json_t *root, const char *key, uint64_t maximum, uint64_t *out)
{
    json_t *value = json_object_get(root, key);
    if (!json_is_integer(value) || json_integer_value(value) < 0 || (uint64_t)json_integer_value(value) > maximum) return -1;
    *out = (uint64_t)json_integer_value(value); return 0;
}

static int hexadecimal(json_t *root, const char *key, uint64_t *out)
{
    char text[17]; char *end;
    if (text_field(root, key, text, sizeof(text)) || strlen(text) != 16 || strspn(text, "0123456789abcdef") != 16) return -1;
    *out = strtoull(text, &end, 16); return 0;
}

int lcs_cluster_record_decode(const char *text, size_t length, lcs_config_t *cfg, char member[LCS_NAME_MAX + 1],
                              char *err, size_t err_len)
{
    json_error_t error; char expected[65], actual[65], cluster[LCS_NAME_MAX + 1];
    json_t *root = json_loadb(text, length, JSON_REJECT_DUPLICATES, &error), *hosts = json_object_get(root, "hosts");
    lcs_genesis_t g = {0}; uint64_t version, member_id, lease, renew, timeout, members, nodes, groups, resources;
    lcs_config_t *next = malloc(sizeof(*next));
    bool ok = next && json_is_object(root) && json_object_size(root) == 16 &&
        !text_field(root, "checksum", expected, sizeof(expected)) && !json_object_del(root, "checksum") &&
        !checksum(root, actual) && !strcmp(expected, actual) && !number(root, "record_version", 1, &version) && version == 1 &&
        !text_field(root, "cluster", cluster, sizeof(cluster)) && !text_field(root, "member", member, LCS_NAME_MAX + 1) &&
        lcs_valid_name(member) && !number(root, "member_id", UINT32_MAX, &member_id) && member_id && !number(root, "lease_ms", UINT32_MAX, &lease) && !number(root, "renew_ms", UINT32_MAX, &renew) &&
        !number(root, "peer_timeout_ms", UINT32_MAX, &timeout) && lease && timeout && /* 1.1 allowed renew_ms = 0. */
        !text_field(root, "membership", g.membership, sizeof(g.membership)) && strlen(g.membership) == 64 &&
        !number(root, "members", UINT32_MAX, &members) && members && !number(root, "node_count", LCS_MAX_NODES, &nodes) &&
        !number(root, "group_count", LCS_MAX_GROUPS, &groups) && !number(root, "resource_count", LCS_MAX_RESOURCES, &resources) &&
        !hexadecimal(root, "voting_fingerprint", &g.voting_fingerprint) && !hexadecimal(root, "full_fingerprint", &g.full_fingerprint) &&
        json_is_array(hosts) && json_array_size(hosts) <= LCS_MAX_NODES;
    if (!ok) { free(next); json_decref(root); return fail(err, err_len, "invalid or corrupt; restore the state directory"); }
    if (strcmp(cluster, cfg->cluster_name))
    {
        free(next); json_decref(root);
        if (err && err_len) snprintf(err, err_len, "this node belongs to cluster '%s', but its configuration names '%s'", cluster, cfg->cluster_name);
        return -1;
    }
    *next = *cfg;
    g.members = (uint32_t)members; g.node_count = (uint16_t)nodes; g.group_count = (uint16_t)groups; g.resource_count = (uint16_t)resources;
    next->self_id = (uint32_t)member_id; next->genesis = g; next->lease_ms = (uint32_t)lease; next->renew_ms = (uint32_t)renew; next->peer_timeout_ms = (uint32_t)timeout;
    if (json_array_size(hosts))
    {
        memset(next->nodes, 0, sizeof(next->nodes)); next->node_count = 0;
        size_t i; json_t *host;
        json_array_foreach(hosts, i, host)
        {
            lcs_node_config_t *node = &next->nodes[next->node_count++]; uint64_t role, port;
            if (text_field(host, "name", node->name, sizeof(node->name)) || !lcs_valid_name(node->name) ||
                text_field(host, "address", node->address, sizeof(node->address)) ||
                number(host, "role", 255, &role) || number(host, "port", UINT16_MAX, &port)) { ok = false; break; }
            node->role = (lcs_node_role_t)role; node->port = (uint16_t)port; node->address_set = *node->address != 0;
            int own = lcs_config_node_index(cfg, node->name);
            if (own >= 0 && cfg->nodes[own].local)
            {
                if (cfg->nodes[own].address_set)
                { memcpy(node->address, cfg->nodes[own].address, sizeof(node->address)); node->address_set = true; }
                node->port = cfg->nodes[own].port; node->local = true;
            }
        }
    }
    json_decref(root);
    if (ok) *cfg = *next;
    free(next);
    return ok ? 0 : fail(err, err_len, "invalid host entry");
}

int lcs_cluster_record_save(lcs_config_store_t *store, const lcs_config_t *cfg, char *err, size_t err_len)
{
    /* Conversion numbers the original members in their sorted order. */
    char *text = lcs_cluster_record_encode(cfg, cfg->self_name,
        cfg->self_id ? cfg->self_id : (uint32_t)lcs_config_node_index(cfg, cfg->self_name) + 1);
    int result = text ? lcs_config_store_write(store, LCS_CLUSTER_RECORD, text, strlen(text), err, err_len) :
        fail(err, err_len, "out of memory");
    free(text);
    return result;
}

int lcs_cluster_record_load(lcs_config_store_t *store, lcs_config_t *cfg, bool explicit_name, char *err, size_t err_len)
{
    char *text = NULL, member[LCS_NAME_MAX + 1]; size_t length;
    int result = lcs_config_store_read(store, LCS_CLUSTER_RECORD, &text, &length, LCS_CLUSTER_RECORD_MAX, err, err_len);
    if (result) return result;
    result = lcs_cluster_record_decode(text, length, cfg, member, err, err_len);
    free(text);
    if (result) return -1;
    if (explicit_name && strcmp(member, cfg->self_name))
    {
        if (err && err_len) snprintf(err, err_len, "this node joined as '%s', but its configuration names it '%s'", member, cfg->self_name);
        return -1;
    }
    snprintf(cfg->self_name, sizeof(cfg->self_name), "%s", member);
    return lcs_config_finalize(cfg, err, err_len);
}
