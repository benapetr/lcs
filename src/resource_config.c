// SPDX-License-Identifier: GPL-3.0-or-later

#include "resource_config.h"
#include "config_candidate.h"
#include "util.h"

#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fail(char *err, size_t len, const char *message)
{
    if (err && len)
        snprintf(err, len, "%s", message);
    return -1;
}

static int fail_diagnostic(lcs_diagnostic_t *diagnostic, char *err, size_t len, const char *message)
{
    if (diagnostic && diagnostic->code == LCS_DIAG_OK)
        diagnostic->code = LCS_DIAG_INVALID_DEFINITION;
    return fail(err, len, message);
}

static int fail_code(lcs_diagnostic_t *diagnostic, uint16_t code,
                     const char *subject, const char *field, const char *value,
                     char *err, size_t len, const char *message)
{
    lcs_diagnostic_set(diagnostic, code, subject, field, value);
    return fail_diagnostic(diagnostic, err, len, message);
}

static bool name_valid(const char *name)
{
    return name && strlen(name) <= LCS_NAME_MAX && lcs_valid_name(name);
}

static bool keys_valid(json_t *object, const char *const *allowed)
{
    if (!json_is_object(object))
        return false;
    const char *key;
    json_t *value;
    json_object_foreach(object, key, value)
    {
        (void)value;
        bool found = false;
        for (size_t i = 0; allowed[i]; i++)
            if (strcmp(key, allowed[i]) == 0)
                found = true;
        if (!found)
            return false;
    }
    return true;
}

/* JSON holds only valid UTF-8, but a path may be any bytes. Such a text is
 * written as {"hex": "2f..."} instead of a string. */
json_t *lcs_resource_config_text(const char *text, size_t length)
{
    json_t *plain = json_stringn(text, length);
    if (plain) return plain;
    static const char digits[] = "0123456789abcdef";
    char *hex = malloc(2 * length + 1);
    if (!hex) return NULL;
    for (size_t i = 0; i < length; i++)
    {
        hex[2 * i] = digits[(unsigned char)text[i] >> 4];
        hex[2 * i + 1] = digits[(unsigned char)text[i] & 15];
    }
    json_t *result = json_pack("{s:s#}", "hex", hex, (int)(2 * length));
    free(hex);
    return result;
}

static int hex_field(json_t *field, char *dst, size_t cap)
{
    json_t *hex = json_object_get(field, "hex");
    const char *digits = json_string_value(hex);
    size_t length = json_string_length(hex) / 2;
    if (!digits || json_object_size(field) != 1 || !length || length >= cap || json_string_length(hex) != 2 * length ||
        strspn(digits, "0123456789abcdefABCDEF") != 2 * length)
        return -1;
    for (size_t i = 0; i < length; i++)
    {
        const char pair[] = {digits[2 * i], digits[2 * i + 1], 0};
        dst[i] = (char)strtoul(pair, NULL, 16);
        if (!dst[i]) return -1;
    }
    dst[length] = 0;
    return 0;
}

static int string_field(json_t *object, const char *key, char *dst, size_t cap,
                        bool required)
{
    json_t *field = json_object_get(object, key);
    if (!field)
        return required ? -1 : 0;
    const char *value = json_string_value(field);
    if (!value || json_string_length(field) != strlen(value) ||
        strlen(value) >= cap || (required && !*value))
        return -1;
    memcpy(dst, value, strlen(value) + 1);
    return 0;
}

static int path_field(json_t *object, const char *key, char *dst, size_t cap)
{
    json_t *field = json_object_get(object, key);
    return json_is_object(field) ? hex_field(field, dst, cap) : string_field(object, key, dst, cap, false);
}

static int put_string(json_t *object, const char *key, const char *value)
{
    return json_object_set_new(object, key, lcs_resource_config_text(value, strlen(value)));
}

static int decode_group(const char *name, json_t *object, lcs_group_config_t *group)
{
    static const char *const keys[] = { "type", "mode", NULL };
    char type[32] = "", mode[32] = "";
    if (!name_valid(name) || !keys_valid(object, keys) ||
        string_field(object, "type", type, sizeof(type), true) ||
        string_field(object, "mode", mode, sizeof(mode), true))
        return -1;
    snprintf(group->name, sizeof(group->name), "%s", name);
    group->type = strcmp(type, "keep-together") == 0 ? LCS_GROUP_KEEP_TOGETHER :
                  strcmp(type, "anti-affinity") == 0 ? LCS_GROUP_ANTI_AFFINITY : 0;
    group->mode = strcmp(mode, "strict") == 0 ? LCS_GROUP_MODE_STRICT :
                  strcmp(mode, "best-effort") == 0 ? LCS_GROUP_MODE_BEST_EFFORT : 0;
    return group->type && group->mode ? 0 : -1;
}

static int decode_resource(const char *name, json_t *object,
                           lcs_resource_config_t *resource, bool dynamic, uint64_t revision, lcs_diagnostic_t *diagnostic)
{
    static const char *const keys[] = {
        "type", "address", "interface", "systemd_unit", "group", "home_node",
        "priority", "depends_on", "pre_start", "post_start", "pre_stop", "post_stop", "force_kill", "birth_revision", "enabled", "policy_revision", NULL
    };
    char type[32] = "";
    if (!name_valid(name) || !keys_valid(object, keys) ||
        string_field(object, "type", type, sizeof(type), true))
        return -1;
    json_t *birth = json_object_get(object, "birth_revision");
    if (dynamic)
    {
        if (!json_is_integer(birth) || json_integer_value(birth) < 0 ||
            (uint64_t)json_integer_value(birth) > revision)
            return -1;
        resource->birth_revision = (uint64_t)json_integer_value(birth);
    }
    else if (birth)
        return -1;
    json_t *enabled = json_object_get(object, "enabled"), *policy = json_object_get(object, "policy_revision");
    if ((!dynamic && (enabled || policy)) || (enabled && !json_is_boolean(enabled)) ||
        (policy && (!json_is_integer(policy) || json_integer_value(policy) < 0 || (uint64_t)json_integer_value(policy) > revision)))
        return -1;
    resource->configured_disabled = enabled && json_is_false(enabled);
    resource->policy_revision = policy ? (uint64_t)json_integer_value(policy) : 0;
    snprintf(resource->name, sizeof(resource->name), "%s", name);
    resource->type = strcmp(type, "vip") == 0 ? LCS_RESOURCE_VIP :
                     strcmp(type, "service") == 0 ? LCS_RESOURCE_SERVICE : 0;
    if (!resource->type)
    {
        lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_RESOURCE_TYPE, name, "type", type);
        return -1;
    }
#define READ(failed, key) \
    if (failed) { \
        lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_OPTION, name, key, json_string_value(json_object_get(object, key))); \
        return -1; }
#define GET(key, member) READ(string_field(object, key, resource->member, sizeof(resource->member), false), key)
#define GET_PATH(key) READ(path_field(object, #key, resource->key, sizeof(resource->key)), #key)
    GET("address", address);
    GET("interface", interface);
    GET("systemd_unit", systemd_unit);
    GET("group", group_name);
    GET("home_node", home_node_name);
    GET_PATH(pre_start);
    GET_PATH(post_start);
    GET_PATH(pre_stop);
    GET_PATH(post_stop);
#undef GET_PATH
#undef GET
#undef READ
    if (resource->type == LCS_RESOURCE_VIP && json_object_get(object, "systemd_unit"))
        return -1;
    json_t *force_kill = json_object_get(object, "force_kill");
    if (force_kill && (resource->type != LCS_RESOURCE_SERVICE || !json_is_boolean(force_kill)))
    { lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_OPTION, name, "force_kill", NULL); return -1; }
    resource->force_kill = json_is_true(force_kill);
    if (resource->type == LCS_RESOURCE_SERVICE &&
        (json_object_get(object, "address") || json_object_get(object, "interface")))
        return -1;
    json_t *priority = json_object_get(object, "priority");
    if (priority)
    {
        if (!json_is_integer(priority) || json_integer_value(priority) <= 0 ||
            (uint64_t)json_integer_value(priority) > UINT32_MAX)
        { lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_PRIORITY, name, "priority", NULL); return -1; }
        resource->priority_set = true;
        resource->priority = (uint32_t)json_integer_value(priority);
    }
    json_t *deps = json_object_get(object, "depends_on");
    if (deps)
    {
        if (!json_is_array(deps) || json_array_size(deps) > LCS_MAX_RESOURCE_DEPS)
            return -1;
        for (size_t i = 0; i < json_array_size(deps); i++)
        {
            json_t *dep = json_array_get(deps, i);
            const char *value = json_string_value(dep);
            if (!name_valid(value) || json_string_length(dep) != strlen(value))
                return -1;
            for (size_t j = 0; j < i; j++)
                if (strcmp(value, resource->depends_on_names[j]) == 0)
                    return -1;
            snprintf(resource->depends_on_names[i], sizeof(resource->depends_on_names[i]), "%s", value);
            resource->depends_on_count++;
        }
    }
    return 0;
}

/* INI sections describe how this node reaches the original members. Agreed
 * addresses apply to everyone else, and to a host re-added under an old name. */
static void apply_local_address(lcs_node_config_t *node, const lcs_config_t *base)
{
    int local = lcs_config_node_index(base, node->name);
    memmove(node->address, node->shared_address, sizeof(node->address));
    node->address_set = *node->shared_address != 0; node->port = node->shared_port; node->local = false;
    if (local < 0 || !base->nodes[local].local || node->id > base->genesis.node_count ||
        (base->nodes[local].id && base->nodes[local].id != node->id)) return;
    const lcs_node_config_t *own = &base->nodes[local];
    if (own->address_set) { memcpy(node->address, own->address, sizeof(node->address)); node->address_set = true; }
    node->port = own->port; node->local = true;
}

static int decode_hosts(json_t *hosts, json_t *next_id, const lcs_config_t *base, lcs_config_t *next)
{
    static const char *const keys[] = {"id", "slot", "role", "address", "port", "pair_key", "joining", NULL};
    if (!json_is_object(hosts) || !json_object_size(hosts) || json_object_size(hosts) > LCS_MAX_NODES ||
        !json_is_integer(next_id) || json_integer_value(next_id) < 2 || json_integer_value(next_id) > UINT32_MAX) return -1;
    memset(next->nodes, 0, sizeof(next->nodes)); next->node_count = 0;
    next->next_host_id = (uint32_t)json_integer_value(next_id); next->dynamic_hosts = true;
    bool full = false;
    const char *name; json_t *object;
    json_object_foreach(hosts, name, object)
    {
        json_t *id = json_object_get(object, "id"), *slot = json_object_get(object, "slot"), *port = json_object_get(object, "port"),
            *joining = json_object_get(object, "joining");
        char role[32] = "";
        if (!name_valid(name) || !keys_valid(object, keys) || !json_is_integer(id) || json_integer_value(id) < 1 ||
            json_integer_value(id) >= next->next_host_id || !json_is_integer(slot) || json_integer_value(slot) < 0 ||
            json_integer_value(slot) >= LCS_MAX_NODES || !json_is_integer(port) || json_integer_value(port) < 1 ||
            json_integer_value(port) > UINT16_MAX || (joining && !json_is_true(joining)) || string_field(object, "role", role, sizeof(role), true)) return -1;
        size_t index = (size_t)json_integer_value(slot);
        lcs_node_config_t *node = &next->nodes[index];
        if (*node->name || lcs_config_host_by_id(next, (uint32_t)json_integer_value(id)) >= 0) return -1;
        node->role = !strcmp(role, "full-member") ? LCS_NODE_FULL : !strcmp(role, "quorum-only") ? LCS_NODE_QUORUM_ONLY : 0;
        if (!node->role || string_field(object, "address", node->shared_address, sizeof(node->shared_address), false) ||
            string_field(object, "pair_key", node->pair_key, sizeof(node->pair_key), false) ||
            (*node->pair_key && !lcs_valid_uuid(node->pair_key))) return -1;
        snprintf(node->name, sizeof(node->name), "%s", name);
        if (joining) { node->joining_role = node->role; node->role = LCS_NODE_JOINING; }
        node->id = (uint32_t)json_integer_value(id); node->shared_port = (uint16_t)json_integer_value(port);
        apply_local_address(node, base);
        if (index >= next->node_count) next->node_count = index + 1;
        full = full || node->role == LCS_NODE_FULL;
    }
    return full ? 0 : -1;
}

static int decode_timing(json_t *timing, lcs_config_t *next)
{
    static const char *const keys[] = {"lease_ms", "renew_ms", "peer_timeout_ms", NULL};
    uint32_t *const fields[] = {&next->lease_ms, &next->renew_ms, &next->peer_timeout_ms};
    if (!keys_valid(timing, keys)) return -1;
    for (size_t i = 0; keys[i]; i++)
    {
        json_t *value = json_object_get(timing, keys[i]);
        if (!json_is_integer(value) || json_integer_value(value) < 0 || json_integer_value(value) > UINT32_MAX) return -1;
        *fields[i] = (uint32_t)json_integer_value(value);
    }
    return 0;
}

static int encode_timing(json_t *root, const lcs_config_t *cfg)
{
    return json_object_set_new(root, "timing", json_pack("{s:I,s:I,s:I}", "lease_ms", (json_int_t)cfg->lease_ms,
        "renew_ms", (json_int_t)cfg->renew_ms, "peer_timeout_ms", (json_int_t)cfg->peer_timeout_ms));
}

void lcs_resource_config_longest_timing(const char *document, size_t length, uint32_t *lease_ms, uint32_t *peer_timeout_ms)
{
    json_error_t error; lcs_config_t *timing = calloc(1, sizeof(*timing));
    json_t *root = document ? json_loadb(document, length, 0, &error) : NULL;
    if (timing && !decode_timing(json_object_get(root, "timing"), timing))
    {
        if (timing->lease_ms > *lease_ms) *lease_ms = timing->lease_ms;
        if (timing->peer_timeout_ms > *peer_timeout_ms) *peer_timeout_ms = timing->peer_timeout_ms;
    }
    json_decref(root); free(timing);
}

void lcs_resource_config_adopt_cluster(lcs_config_t *base, const lcs_config_t *snapshot, uint64_t revision)
{
    base->lease_ms = snapshot->lease_ms; base->renew_ms = snapshot->renew_ms; base->peer_timeout_ms = snapshot->peer_timeout_ms;
    memcpy(base->nodes, snapshot->nodes, sizeof(base->nodes));
    base->node_count = snapshot->node_count; base->next_host_id = snapshot->next_host_id;
    base->dynamic_hosts = true; base->hosts_revision = revision;
}

static bool voter(const lcs_config_t *cfg, uint32_t id)
{
    int slot = lcs_config_host_by_id(cfg, id);
    return slot >= 0 && lcs_config_host_votes(cfg, (size_t)slot);
}

size_t lcs_resource_config_voter_changes(const lcs_config_t *before, const lcs_config_t *after)
{
    size_t changes = 0;
    for (size_t i = 0; i < before->node_count; i++)
        if (lcs_config_host_votes(before, i) && !voter(after, before->nodes[i].id)) changes++;
    for (size_t i = 0; i < after->node_count; i++)
        if (lcs_config_host_votes(after, i) && !voter(before, after->nodes[i].id)) changes++;
    return changes;
}

/* Numbers and slots are permanent. A new host gets an unused number and joins
 * without a vote; the only later change of a host is becoming a member. */
static bool hosts_follow(const lcs_config_t *before, const lcs_config_t *after)
{
    if (after->next_host_id < before->next_host_id) return false;
    for (size_t i = 0; i < after->node_count; i++)
    {
        const lcs_node_config_t *node = &after->nodes[i];
        if (!node->name[0]) continue;
        int old = lcs_config_host_by_id(before, node->id);
        if (old < 0 ? node->id < before->next_host_id || node->role != LCS_NODE_JOINING :
            (size_t)old != i || strcmp(before->nodes[i].name, node->name) ||
            lcs_config_member_role(&before->nodes[i]) != lcs_config_member_role(node) ||
            (node->role == LCS_NODE_JOINING && before->nodes[i].role != LCS_NODE_JOINING) ||
            strcmp(before->nodes[i].pair_key, node->pair_key) || strcmp(before->nodes[i].shared_address, node->shared_address) ||
            before->nodes[i].shared_port != node->shared_port) return false;
    }
    return true;
}

int lcs_resource_config_decode_diagnostic(const char *document, size_t length,
                               const lcs_config_t *base, lcs_config_t *candidate,
                               uint64_t *revision, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_DEFINITION, NULL, NULL, NULL);
    static const char *const keys[] = {
        "schema_version", "cluster", "cluster_uuid", "timing", "hosts", "next_host_id", "revision", "groups", "resources", NULL
    };
    if (!document || !length || length > LCS_RESOURCE_DOCUMENT_MAX)
        return fail_code(diagnostic, LCS_DIAG_DOCUMENT_LIMIT, NULL, NULL, NULL, err, err_len, "resource JSON document is empty or exceeds 512 KiB");
    json_error_t json_error;
    json_t *root = json_loadb(document, length, JSON_REJECT_DUPLICATES, &json_error);
    if (!root)
    {
        if (err && err_len)
            snprintf(err, err_len, "resource JSON line %d: %s", json_error.line, json_error.text);
        lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_JSON, NULL, NULL, NULL);
        if (diagnostic) diagnostic->line = (uint32_t)json_error.line;
        return -1;
    }
    int rc = -1;
    lcs_config_t *next = NULL;
    json_t *schema = json_object_get(root, "schema_version");
    json_t *rev = json_object_get(root, "revision");
    json_t *groups = json_object_get(root, "groups");
    json_t *resources = json_object_get(root, "resources");
    char cluster[LCS_NAME_MAX + 1] = "", uuid[LCS_UUID_SIZE] = "";
    /* Required exactly when the document carries dynamic authority. */
    bool dynamic = json_is_integer(schema) && json_integer_value(schema) == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION;
    if (!keys_valid(root, keys) || !json_is_integer(schema) ||
        (json_integer_value(schema) != LCS_RESOURCE_SCHEMA_VERSION &&
         json_integer_value(schema) != LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION) ||
        !json_is_integer(rev) || json_integer_value(rev) < 0 ||
        (json_integer_value(schema) == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION && !json_integer_value(rev)) ||
        string_field(root, "cluster", cluster, sizeof(cluster), true) ||
        strcmp(cluster, base->cluster_name) != 0 ||
        (dynamic ? string_field(root, "cluster_uuid", uuid, sizeof(uuid), true) || !lcs_valid_uuid(uuid) :
                   json_object_get(root, "cluster_uuid") || json_object_get(root, "timing") || json_object_get(root, "hosts") ||
                   json_object_get(root, "next_host_id")) || !json_is_object(groups) ||
        !json_is_object(resources) || json_object_size(groups) > LCS_MAX_GROUPS ||
        json_object_size(resources) > LCS_MAX_RESOURCES)
    {
        fail_code(diagnostic, LCS_DIAG_INVALID_DOCUMENT, NULL, NULL, NULL, err, err_len, "invalid resource JSON envelope, schema version, cluster identity, or collection limits");
        goto out;
    }
    next = malloc(sizeof(*next));
    if (!next)
    {
        fail_code(diagnostic, LCS_DIAG_OUT_OF_MEMORY, NULL, NULL, NULL, err, err_len, "out of memory decoding resource configuration");
        goto out;
    }
    *next = *base;
    next->resource_schema_version = (uint32_t)json_integer_value(schema);
    memcpy(next->cluster_uuid, uuid, sizeof(next->cluster_uuid));
    if (dynamic && decode_hosts(json_object_get(root, "hosts"), json_object_get(root, "next_host_id"), base, next))
    {
        fail_code(diagnostic, LCS_DIAG_INVALID_DOCUMENT, NULL, "hosts", NULL, err, err_len, "invalid host list in resource JSON");
        goto out;
    }
    if (dynamic && decode_timing(json_object_get(root, "timing"), next))
    {
        fail_code(diagnostic, LCS_DIAG_INVALID_DOCUMENT, NULL, "timing", NULL, err, err_len, "invalid cluster timing in resource JSON");
        goto out;
    }
    next->group_count = next->resource_count = 0;
    memset(next->groups, 0, sizeof(next->groups));
    memset(next->resources, 0, sizeof(next->resources));
    const char *name;
    json_t *value;
    json_object_foreach(groups, name, value)
    {
        if (decode_group(name, value, &next->groups[next->group_count++]))
        {
            fail_code(diagnostic, LCS_DIAG_INVALID_GROUP_POLICY, name, NULL, NULL, err, err_len, "invalid group definition in resource JSON");
            goto out;
        }
    }
    json_object_foreach(resources, name, value)
    {
        if (decode_resource(name, value, &next->resources[next->resource_count++],
                            next->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION,
                            (uint64_t)json_integer_value(rev), diagnostic))
        {
            if (diagnostic && diagnostic->code == LCS_DIAG_INVALID_DEFINITION)
                lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_DEFINITION, name, NULL, NULL);
            fail_diagnostic(diagnostic, err, err_len, "invalid resource definition in resource JSON");
            goto out;
        }
    }
    if (lcs_config_candidate_prepare_diagnostic(base, next, next, err, err_len, diagnostic))
        goto out;
    *candidate = *next;
    *revision = (uint64_t)json_integer_value(rev);
    rc = 0;
out:
    free(next);
    json_decref(root);
    return rc;
}

static json_t *encode_resource(const lcs_resource_config_t *resource,
                               const lcs_config_t *cfg)
{
    json_t *object = json_object();
    json_t *deps = json_array();
    if (!object || !deps)
        goto error;
    if (cfg->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION &&
        json_object_set_new(object, "birth_revision", json_integer((json_int_t)resource->birth_revision)))
        goto error;
    if (cfg->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION &&
        ((resource->configured_disabled && json_object_set_new(object, "enabled", json_false())) ||
         (resource->policy_revision && json_object_set_new(object, "policy_revision", json_integer((json_int_t)resource->policy_revision)))))
        goto error;
    if (put_string(object, "type", lcs_resource_type_name(resource->type)))
        goto error;
#define PUT(key, member) \
    if (*resource->member && put_string(object, key, resource->member)) \
        goto error
    PUT("address", address);
    PUT("interface", interface);
    PUT("systemd_unit", systemd_unit);
    PUT("group", group_name);
    PUT("home_node", home_node_name);
    PUT("pre_start", pre_start);
    PUT("post_start", post_start);
    PUT("pre_stop", pre_stop);
    PUT("post_stop", post_stop);
#undef PUT
    if (resource->force_kill && json_object_set_new(object, "force_kill", json_true()))
        goto error;
    if (resource->priority_set &&
        json_object_set_new(object, "priority", json_integer(resource->priority)))
        goto error;
    /* Dependencies are a set; serialize in canonical resource-name order. */
    for (size_t i = 0; i < cfg->resource_count; i++)
        for (size_t j = 0; j < resource->depends_on_count; j++)
            if (resource->depends_on_idx[j] == (int)i &&
                json_array_append_new(deps, json_string(cfg->resources[i].name)))
                goto error;
    if (json_object_set(object, "depends_on", deps))
        goto error;
    json_decref(deps);
    return object;
error:
    json_decref(deps);
    json_decref(object);
    return NULL;
}

static int encode_hosts(json_t *root, const lcs_config_t *cfg)
{
    json_t *hosts = json_object();
    if (!hosts || json_object_set_new(root, "hosts", hosts) ||
        json_object_set_new(root, "next_host_id", json_integer(cfg->next_host_id))) return -1;
    for (size_t i = 0; i < cfg->node_count; i++)
    {
        const lcs_node_config_t *node = &cfg->nodes[i];
        if (!node->name[0]) continue;
        json_t *object = json_pack("{s:I,s:I,s:s,s:I}", "id", (json_int_t)node->id, "slot", (json_int_t)i,
            "role", lcs_config_member_role(node) == LCS_NODE_FULL ? "full-member" : "quorum-only", "port", (json_int_t)node->shared_port);
        if (!object || json_object_set_new(hosts, node->name, object) ||
            (*node->shared_address && put_string(object, "address", node->shared_address)) ||
            (*node->pair_key && put_string(object, "pair_key", node->pair_key)) ||
            (node->role == LCS_NODE_JOINING && json_object_set_new(object, "joining", json_true()))) return -1;
    }
    return 0;
}

int lcs_resource_config_encode(const lcs_config_t *cfg, uint64_t revision,
                               char **document, size_t *length,
                               char *err, size_t err_len)
{
    if (cfg->resource_schema_version > LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION)
        return fail(err, err_len, "unsupported resource schema version");
    if (cfg->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION && !revision)
        return fail(err, err_len, "dynamic incarnation snapshots require an activation revision");
    if (cfg->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION && !lcs_valid_uuid(cfg->cluster_uuid))
        return fail(err, err_len, "dynamic snapshots require a cluster UUID");
    if (cfg->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION && !cfg->dynamic_hosts)
        return fail(err, err_len, "dynamic snapshots require numbered hosts");
    if (revision > LCS_RESOURCE_REVISION_MAX)
        return fail(err, err_len, "resource revision exceeds signed 64-bit range");
    lcs_config_t *ordered = malloc(sizeof(*ordered));
    if (!ordered)
        return fail(err, err_len, "out of memory encoding resource configuration");
    *ordered = *cfg;
    if (lcs_config_finalize(ordered, err, err_len))
    {
        free(ordered);
        return -1;
    }
    for (size_t i = 0; i < ordered->resource_count; i++)
    {
        if (ordered->resources[i].birth_revision > revision ||
            (ordered->resource_schema_version != LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION &&
             ordered->resources[i].birth_revision))
        {
            free(ordered);
            return fail(err, err_len, "invalid resource incarnation for snapshot revision/schema");
        }
    }
    json_t *root = json_object(), *groups = json_object(), *resources = json_object();
    char *result = NULL;
    int rc = -1;
    if (!root || !groups || !resources ||
        json_object_set_new(root, "schema_version", json_integer(ordered->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION ?
            LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION : LCS_RESOURCE_SCHEMA_VERSION)) ||
        put_string(root, "cluster", ordered->cluster_name) ||
        (ordered->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION &&
         (put_string(root, "cluster_uuid", ordered->cluster_uuid) || encode_timing(root, ordered) || encode_hosts(root, ordered))) ||
        json_object_set_new(root, "revision", json_integer((json_int_t)revision)))
        goto out;
    for (size_t i = 0; i < ordered->group_count; i++)
    {
        const lcs_group_config_t *group = &ordered->groups[i];
        json_t *object = json_pack("{s:s,s:s}", "type",
            group->type == LCS_GROUP_KEEP_TOGETHER ? "keep-together" : "anti-affinity",
            "mode", group->mode == LCS_GROUP_MODE_STRICT ? "strict" : "best-effort");
        if (!object || json_object_set_new(groups, group->name, object))
            goto out;
    }
    for (size_t i = 0; i < ordered->resource_count; i++)
        if (json_object_set_new(resources, ordered->resources[i].name,
                                encode_resource(&ordered->resources[i], ordered)))
            goto out;
    if (json_object_set(root, "groups", groups) || json_object_set(root, "resources", resources))
        goto out;
    result = json_dumps(root, JSON_SORT_KEYS | JSON_INDENT(2) | JSON_ENSURE_ASCII);
    if (!result || strlen(result) > LCS_RESOURCE_DOCUMENT_MAX)
        goto out;
    *document = result;
    *length = strlen(result);
    result = NULL;
    rc = 0;
out:
    free(result);
    free(ordered);
    json_decref(root);
    json_decref(groups);
    json_decref(resources);
    if (rc)
        fail(err, err_len, "cannot encode resource JSON within document limits");
    return rc;
}

static int apply_options(json_t *object, int argc, const char *const *argv,
                          bool group, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    static const char *const resource_options[] = {
        "address", "interface", "systemd_unit", "group", "home_node", "priority",
        "depends_on", "pre_start", "post_start", "pre_stop", "post_stop", "force_kill", NULL
    };
    static const char *const group_options[] = {"type", "mode", NULL};
    const char *const *allowed = group ? group_options : resource_options;
    json_t *seen = json_object();
    if (!seen)
        return fail_code(diagnostic, LCS_DIAG_OUT_OF_MEMORY, NULL, NULL, NULL, err, err_len, "out of memory editing resource configuration");
    int result = -1;
    for (int i = 0; i < argc; i++)
    {
        const char *eq = strchr(argv[i], '=');
        char key[32];
        if (!eq || eq == argv[i] || (size_t)(eq - argv[i]) >= sizeof(key))
        {
            fail_code(diagnostic, LCS_DIAG_INVALID_OPTION, NULL, NULL, argv[i], err, err_len, "definition options must use key=value syntax");
            goto out;
        }
        memcpy(key, argv[i], (size_t)(eq - argv[i]));
        key[eq - argv[i]] = '\0';
        bool supported = false;
        for (size_t j = 0; allowed[j]; j++)
            if (!strcmp(key, allowed[j]))
                supported = true;
        if (!supported || json_object_get(seen, key))
        {
            fail_code(diagnostic, json_object_get(seen, key) ? LCS_DIAG_DUPLICATE_OPTION : LCS_DIAG_INVALID_OPTION, NULL, key, eq + 1, err, err_len, "unknown or repeated definition option");
            goto out;
        }
        if (json_object_set(seen, key, json_true()))
            goto memory;
        const char *value = eq + 1;
        /* Like pcs resource update, an empty value removes the option. */
        if (!*value)
        {
            (void)json_object_del(object, key);
            continue;
        }
        json_t *field = NULL;
        if (!group && !strcmp(key, "priority"))
        {
            uint64_t number = 0;
            for (const char *p = value; *p; p++)
            {
                if (*p < '0' || *p > '9' || number > UINT32_MAX / 10u)
                {
                    fail_code(diagnostic, LCS_DIAG_INVALID_PRIORITY, NULL, key, value, err, err_len, "priority must be a positive 32-bit integer");
                    goto out;
                }
                number = number * 10u + (unsigned)(*p - '0');
                if (number > UINT32_MAX)
                {
                    fail_code(diagnostic, LCS_DIAG_INVALID_PRIORITY, NULL, key, value, err, err_len, "priority must be a positive 32-bit integer");
                    goto out;
                }
            }
            if (!number)
            {
                fail_code(diagnostic, LCS_DIAG_INVALID_PRIORITY, NULL, key, value, err, err_len, "priority must be a positive 32-bit integer");
                goto out;
            }
            field = json_integer((json_int_t)number);
        }
        else if (!group && !strcmp(key, "force_kill"))
        {
            if (strcmp(value, "true") && strcmp(value, "false"))
            {
                fail_code(diagnostic, LCS_DIAG_INVALID_OPTION, NULL, key, value, err, err_len, "force_kill must be true or false");
                goto out;
            }
            field = json_boolean(!strcmp(value, "true"));
        }
        else if (!group && !strcmp(key, "depends_on"))
        {
            field = json_array();
            const char *start = value;
            for (const char *p = value;; p++)
            {
                if (*p != ',' && *p)
                    continue;
                size_t length = (size_t)(p - start);
                if (!length || length > LCS_NAME_MAX)
                {
                    json_decref(field);
                    fail_code(diagnostic, LCS_DIAG_INVALID_DEPENDENCY, NULL, key, value, err, err_len, "depends_on must contain comma-separated resource names");
                    goto out;
                }
                if (json_array_append_new(field, json_stringn(start, length)))
                {
                    json_decref(field);
                    goto memory;
                }
                if (!*p)
                    break;
                start = p + 1;
            }
        }
        else
            field = lcs_resource_config_text(value, strlen(value));
        if (!field || json_object_set_new(object, key, field))
            goto memory;
    }
    result = 0;
    goto out;
memory:
    fail_code(diagnostic, LCS_DIAG_OUT_OF_MEMORY, NULL, NULL, NULL, err, err_len, "out of memory editing resource configuration");
out:
    json_decref(seen);
    return result;
}

static int edit_group(json_t *groups, json_t *resources, int argc,
                       const char *const *argv, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    if (argc < 4 || !name_valid(argv[3]))
        return fail_code(diagnostic, LCS_DIAG_INVALID_ARGUMENT_COUNT, NULL, NULL, NULL, err, err_len, "expected resource group ACTION GROUP [resources or options]");
    const char *action = argv[2], *name = argv[3];
    json_t *group = json_object_get(groups, name);
    if (!strcmp(action, "create"))
    {
        if (group)
            return fail_code(diagnostic, LCS_DIAG_GROUP_EXISTS, name, NULL, NULL, err, err_len, "group already exists");
        group = json_pack("{s:s,s:s}", "type", "keep-together", "mode", "best-effort");
        if (!group || json_object_set_new(groups, name, group))
            return fail_diagnostic(diagnostic, err, err_len, "cannot create group definition");
        return apply_options(group, argc - 4, argv + 4, true, err, err_len, diagnostic);
    }
    if (!strcmp(action, "update"))
    {
        if (!group || argc == 4)
            return fail_code(diagnostic, !group ? LCS_DIAG_UNKNOWN_GROUP : LCS_DIAG_INVALID_ARGUMENT_COUNT, name, NULL, NULL, err, err_len, "group update requires an existing group and key=value options");
        return apply_options(group, argc - 4, argv + 4, true, err, err_len, diagnostic);
    }
    if (!strcmp(action, "add"))
    {
        if (argc == 4)
            return fail_code(diagnostic, LCS_DIAG_INVALID_ARGUMENT_COUNT, name, NULL, NULL, err, err_len, "group add requires at least one resource");
        if (!group)
        {
            group = json_pack("{s:s,s:s}", "type", "keep-together", "mode", "best-effort");
            if (!group || json_object_set_new(groups, name, group))
                return fail_diagnostic(diagnostic, err, err_len, "cannot create group definition");
        }
        for (int i = 4; i < argc; i++)
        {
            json_t *resource = json_object_get(resources, argv[i]);
            if (!resource)
                return fail_code(diagnostic, LCS_DIAG_UNKNOWN_RESOURCE, argv[i], "group", name, err, err_len, "group add references an unknown resource");
            if (put_string(resource, "group", name))
                return fail_diagnostic(diagnostic, err, err_len, "cannot assign resource to group");
        }
        return 0;
    }
    if (!strcmp(action, "remove") || !strcmp(action, "delete"))
    {
        if (!group)
            return fail_code(diagnostic, LCS_DIAG_UNKNOWN_GROUP, name, NULL, NULL, err, err_len, "group does not exist");
        for (int i = 4; i < argc; i++)
        {
            json_t *resource = json_object_get(resources, argv[i]);
            const char *assigned = json_string_value(json_object_get(resource, "group"));
            if (!assigned || strcmp(assigned, name))
                return fail_code(diagnostic, LCS_DIAG_NOT_GROUP_MEMBER, argv[i], "group", name, err, err_len, "resource is not a member of this group");
            json_object_del(resource, "group");
        }
        const char *resource_name;
        json_t *resource;
        bool members_remain = false;
        json_object_foreach(resources, resource_name, resource)
        {
            (void)resource_name;
            const char *assigned = json_string_value(json_object_get(resource, "group"));
            if (!assigned || strcmp(assigned, name))
                continue;
            if (argc == 4)
                json_object_del(resource, "group");
            else
                members_remain = true;
        }
        if (!members_remain)
            json_object_del(groups, name);
        return 0;
    }
    return fail_code(diagnostic, LCS_DIAG_INVALID_REQUEST, name, NULL, action, err, err_len, "unknown resource group definition action");
}

static int add_host(json_t *root, json_t *hosts, const lcs_config_t *base, int argc, const char *const *argv,
                    char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    /* New hosts are appended, so that a removed host's slot stays recognizable
     * as long as possible. The permanent number is what identifies a host. */
    size_t slot = base->node_count;
    for (size_t i = 0; slot >= LCS_MAX_NODES && i < base->node_count; i++)
        if (!lcs_config_host_present(base, i)) slot = i;
    if (slot >= LCS_MAX_NODES || base->next_host_id == UINT32_MAX)
        return fail_code(diagnostic, LCS_DIAG_HOST_LIMIT, argv[2], NULL, NULL, err, err_len, "the cluster already has 32 hosts");
    json_t *host = json_pack("{s:I,s:I,s:s,s:I,s:b}", "id", (json_int_t)base->next_host_id, "slot", (json_int_t)slot,
        "role", "full-member", "port", (json_int_t)LCS_DEFAULT_PORT, "joining", 1);
    if (!host || json_object_set_new(hosts, argv[2], host) ||
        json_object_set_new(root, "next_host_id", json_integer((json_int_t)base->next_host_id + 1)))
        return fail_diagnostic(diagnostic, err, err_len, "cannot create host definition");
    static const char *const allowed[] = {"role", "address", "port", "pair_key"};
    for (int i = 3; i < argc; i++)
    {
        const char *eq = strchr(argv[i], '='), *key = NULL;
        for (size_t j = 0; eq && j < sizeof(allowed) / sizeof(allowed[0]); j++)
            if (strlen(allowed[j]) == (size_t)(eq - argv[i]) && !strncmp(argv[i], allowed[j], (size_t)(eq - argv[i]))) key = allowed[j];
        if (!key || !eq[1])
            return fail_code(diagnostic, LCS_DIAG_INVALID_OPTION, argv[2], key, argv[i], err, err_len, "unknown host option");
        char *end; long port = strcmp(key, "port") ? 0 : strtol(eq + 1, &end, 10);
        if (!strcmp(key, "port") && (*end || port < 1 || port > UINT16_MAX))
            return fail_code(diagnostic, LCS_DIAG_INVALID_OPTION, argv[2], key, eq + 1, err, err_len, "invalid host port");
        if (json_object_set_new(host, key, strcmp(key, "port") ? json_string(eq + 1) : json_integer((json_int_t)port)))
            return fail_diagnostic(diagnostic, err, err_len, "cannot set host option");
    }
    return 0;
}

static int edit_host(json_t *root, const lcs_config_t *base, int argc, const char *const *argv,
                     char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    if (base->resource_schema_version != LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION)
        return fail_code(diagnostic, LCS_DIAG_NOT_ACTIVATED, NULL, NULL, NULL, err, err_len, "host changes require dynamic configuration");
    const char *action = argv[1], *name = argv[2];
    json_t *hosts = json_object_get(root, "hosts"), *host = json_object_get(hosts, name);
    int slot = lcs_config_node_index(base, name);
    if (!strcmp(action, "add"))
    {
        if (!name_valid(name)) return fail_code(diagnostic, LCS_DIAG_INVALID_NAME, name, NULL, NULL, err, err_len, "invalid host name");
        if (host) return fail_code(diagnostic, LCS_DIAG_HOST_EXISTS, name, NULL, NULL, err, err_len, "host already exists");
        return add_host(root, hosts, base, argc, argv, err, err_len, diagnostic);
    }
    if (!host || slot < 0) return fail_code(diagnostic, LCS_DIAG_UNKNOWN_NODE, name, NULL, NULL, err, err_len, "host does not exist");
    if (!strcmp(action, "ready") && argc == 3)
    {
        if (json_object_del(host, "joining"))
            return fail_code(diagnostic, LCS_DIAG_HOST_EXISTS, name, NULL, NULL, err, err_len, "host already is a member");
        return 0;
    }
    if (strcmp(action, "remove") && strcmp(action, "force-remove"))
        return fail_code(diagnostic, LCS_DIAG_INVALID_REQUEST, name, NULL, action, err, err_len, "unknown host action");
    if (argc > 3 && strcmp(action, "force-remove"))
        return fail_code(diagnostic, LCS_DIAG_ONE_HOST, NULL, NULL, NULL, err, err_len, "ordinary removal takes one host");
    for (int i = 2; i < argc; i++)
    {
        if (json_object_del(hosts, argv[i]))
            return fail_code(diagnostic, LCS_DIAG_UNKNOWN_NODE, argv[i], NULL, NULL, err, err_len, "host does not exist");
        const char *resource_name; json_t *resource;
        json_object_foreach(json_object_get(root, "resources"), resource_name, resource)
        {
            (void)resource_name;
            const char *home = json_string_value(json_object_get(resource, "home_node"));
            if (home && !strcmp(home, argv[i])) json_object_del(resource, "home_node");
        }
    }
    const char *other; json_t *remaining; bool full = false;
    json_object_foreach(hosts, other, remaining)
    {
        (void)other;
        const char *role = json_string_value(json_object_get(remaining, "role"));
        full = full || (!json_object_get(remaining, "joining") && role && !strcmp(role, "full-member"));
    }
    return full ? 0 : fail_code(diagnostic, LCS_DIAG_LAST_HOST, name, NULL, NULL, err, err_len, "the cluster needs at least one full member");
}

/* Values far outside would keep the cluster from ever having quorum again. */
static int edit_cluster(json_t *root, const lcs_config_t *base, int argc, const char *const *argv,
                        char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    if (base->resource_schema_version != LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION)
        return fail_code(diagnostic, LCS_DIAG_NOT_ACTIVATED, NULL, NULL, NULL, err, err_len, "cluster changes require dynamic configuration");
    if (strcmp(argv[1], "set"))
        return fail_code(diagnostic, LCS_DIAG_INVALID_REQUEST, NULL, NULL, argv[1], err, err_len, "unknown cluster action");
    static const struct { const char *key; long minimum; } allowed[] = {{"lease_ms", 500}, {"renew_ms", 100}, {"peer_timeout_ms", 500}};
    json_t *timing = json_object_get(root, "timing");
    for (int i = 2; i < argc; i++)
    {
        const char *eq = strchr(argv[i], '='); size_t option = 0; char *end = NULL;
        while (eq && option < 3 && (strlen(allowed[option].key) != (size_t)(eq - argv[i]) ||
               strncmp(argv[i], allowed[option].key, (size_t)(eq - argv[i])))) option++;
        if (!eq || option == 3)
            return fail_code(diagnostic, LCS_DIAG_INVALID_OPTION, NULL, NULL, argv[i], err, err_len, "unknown cluster option");
        long value = strtol(eq + 1, &end, 10);
        if (eq[1] < '0' || eq[1] > '9' || *end || value < allowed[option].minimum || value > 300000)
            return fail_code(diagnostic, LCS_DIAG_INVALID_TIMING, NULL, allowed[option].key, eq + 1, err, err_len, "timing is out of range");
        if (json_object_set_new(timing, allowed[option].key, json_integer(value)))
            return fail_diagnostic(diagnostic, err, err_len, "cannot set cluster option");
    }
    if (json_integer_value(json_object_get(timing, "renew_ms")) >= json_integer_value(json_object_get(timing, "lease_ms")))
        return fail_code(diagnostic, LCS_DIAG_INVALID_TIMING, NULL, "renew_ms", NULL, err, err_len, "renew_ms must be lower than lease_ms");
    return 0;
}

int lcs_resource_config_check_backends(const lcs_config_t *base, const lcs_config_t *candidate,
                                         char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    for (size_t i = 0; i < candidate->resource_count; i++)
    {
        const lcs_resource_config_t *resource = &candidate->resources[i];
        int old = lcs_config_resource_index(base, resource->name);
        if (lcs_config_backend_usable(resource) || (old >= 0 && lcs_config_backend_equal(&base->resources[old], resource))) continue;
        bool vip = resource->type == LCS_RESOURCE_VIP;
        return fail_code(diagnostic, vip ? LCS_DIAG_INVALID_ADDRESS : LCS_DIAG_INVALID_SERVICE_UNIT, resource->name,
            vip ? "address" : "systemd_unit", vip ? resource->address : resource->systemd_unit, err, err_len, "unusable address or systemd unit");
    }
    for (size_t i = 0; i < candidate->resource_count; i++)
        for (size_t j = i + 1; j < candidate->resource_count; j++)
        {
            const lcs_resource_config_t *a = &candidate->resources[i], *b = &candidate->resources[j];
            if (!lcs_config_same_backend(a, b)) continue;
            int old_a = lcs_config_resource_index(base, a->name), old_b = lcs_config_resource_index(base, b->name);
            if (old_a >= 0 && old_b >= 0 && lcs_config_same_backend(&base->resources[old_a], &base->resources[old_b])) continue;
            const lcs_resource_config_t *added = old_a >= 0 && lcs_config_same_backend(&base->resources[old_a], a) ? b : a;
            bool vip = added->type == LCS_RESOURCE_VIP;
            return fail_code(diagnostic, LCS_DIAG_BACKEND_USED, added->name, vip ? "address" : "systemd_unit",
                vip ? added->address : added->systemd_unit, err, err_len, "another resource uses this address or systemd unit");
        }
    return 0;
}

int lcs_resource_config_edit_diagnostic(const lcs_config_t *base, uint64_t current_revision,
                             uint64_t expected_revision, int argc,
                             const char *const *argv, lcs_config_t *candidate,
                             char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_DEFINITION, NULL, NULL, NULL);
    if (expected_revision != current_revision)
        return fail_code(diagnostic, LCS_DIAG_REVISION_CONFLICT, NULL, NULL, NULL, err, err_len, "configuration revision conflict; refresh and retry");
    if (current_revision >= LCS_RESOURCE_REVISION_MAX)
        return fail_code(diagnostic, LCS_DIAG_REVISION_EXHAUSTED, NULL, NULL, NULL, err, err_len, "resource configuration revision exhausted");
    if (argc < 3 || argc > 64 || !argv)
        return fail_code(diagnostic, LCS_DIAG_INVALID_ARGUMENT_COUNT, NULL, NULL, NULL, err, err_len, "expected a resource definition command");
    for (int i = 0; i < argc; i++)
        if (!argv[i] || strlen(argv[i]) > LCS_PATH_MAX + 32u)
            return fail_diagnostic(diagnostic, err, err_len, "definition argument is missing or too long");
    bool host = !strcmp(argv[0], "host"), cluster = !strcmp(argv[0], "cluster");
    if (strcmp(argv[0], "resource") && !host && !cluster)
        return fail_code(diagnostic, LCS_DIAG_INVALID_ARGUMENT_COUNT, NULL, NULL, NULL, err, err_len, "expected a resource definition command");
    char *document = NULL;
    size_t length;
    if (lcs_resource_config_encode(base, current_revision, &document, &length, err, err_len))
        return -1;
    json_error_t parse_error;
    json_t *root = json_loadb(document, length, JSON_REJECT_DUPLICATES, &parse_error);
    free(document);
    if (!root)
        return fail_diagnostic(diagnostic, err, err_len, "cannot construct definition candidate");
    int rc = -1;
    json_t *resources = json_object_get(root, "resources");
    json_t *groups = json_object_get(root, "groups");
    if (cluster)
    {
        if (edit_cluster(root, base, argc, argv, err, err_len, diagnostic))
            goto out;
    }
    else if (host)
    {
        if (edit_host(root, base, argc, argv, err, err_len, diagnostic))
            goto out;
    }
    else if (!strcmp(argv[1], "group"))
    {
        if (edit_group(groups, resources, argc, argv, err, err_len, diagnostic))
            goto out;
    }
    else
    {
        if (!name_valid(argv[2]))
        {
            fail_code(diagnostic, LCS_DIAG_INVALID_NAME, argv[2], NULL, NULL, err, err_len, "invalid resource name");
            goto out;
        }
        json_t *resource = json_object_get(resources, argv[2]);
        if (!strcmp(argv[1], "create"))
        {
            if (resource || argc < 4 || (strcmp(argv[3], "vip") && strcmp(argv[3], "service")))
            {
                fail_code(diagnostic, resource ? LCS_DIAG_RESOURCE_EXISTS : argc < 4 ? LCS_DIAG_INVALID_ARGUMENT_COUNT : LCS_DIAG_INVALID_RESOURCE_TYPE, argv[2], "type", argc >= 4 ? argv[3] : "", err, err_len, "resource create requires a new name and type vip or service");
                goto out;
            }
            resource = json_pack("{s:s}", "type", argv[3]);
            if (!resource || json_object_set_new(resources, argv[2], resource))
            {
                fail_diagnostic(diagnostic, err, err_len, "cannot create resource definition");
                goto out;
            }
            if (apply_options(resource, argc - 4, argv + 4, false, err, err_len, diagnostic))
                goto out;
        }
        else if (!strcmp(argv[1], "enable") || !strcmp(argv[1], "disable"))
        {
            if (base->resource_schema_version != LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION)
            { fail_code(diagnostic, LCS_DIAG_NOT_ACTIVATED, argv[2], NULL, NULL, err, err_len, "persistent policy requires dynamic configuration"); goto out; }
            if (!resource || argc != 3)
            { fail_code(diagnostic, !resource ? LCS_DIAG_UNKNOWN_RESOURCE : LCS_DIAG_INVALID_ARGUMENT_COUNT, argv[2], NULL, NULL, err, err_len, "enable/disable requires one resource name"); goto out; }
            bool enabled = !strcmp(argv[1], "enable");
            bool was_enabled = !json_is_false(json_object_get(resource, "enabled"));
            if (enabled != was_enabled && (json_object_set_new(resource, "enabled", json_boolean(enabled)) ||
                json_object_set_new(resource, "policy_revision", json_integer((json_int_t)current_revision + 1))))
            { fail_diagnostic(diagnostic, err, err_len, "cannot set resource policy"); goto out; }
        }
        else if (!strcmp(argv[1], "update"))
        {
            if (!resource || argc < 4)
            {
                fail_code(diagnostic, !resource ? LCS_DIAG_UNKNOWN_RESOURCE : LCS_DIAG_INVALID_ARGUMENT_COUNT, argv[2], NULL, NULL, err, err_len, "resource update requires an existing resource and key=value options");
                goto out;
            }
            if (apply_options(resource, argc - 3, argv + 3, false, err, err_len, diagnostic))
                goto out;
        }
        else if (!strcmp(argv[1], "delete") || !strcmp(argv[1], "remove"))
        {
            if (!resource || argc != 3)
            {
                fail_code(diagnostic, !resource ? LCS_DIAG_UNKNOWN_RESOURCE : LCS_DIAG_INVALID_ARGUMENT_COUNT, argv[2], NULL, NULL, err, err_len, "resource delete requires one existing resource name");
                goto out;
            }
            json_object_del(resources, argv[2]);
        }
        else
        {
            fail_code(diagnostic, LCS_DIAG_INVALID_REQUEST, argv[2], NULL, argv[1], err, err_len, "unknown resource definition action");
            goto out;
        }
    }
    if (base->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION)
    {
        const char *name;
        json_t *resource;
        json_object_foreach(resources, name, resource)
        {
            if (!json_object_get(resource, "birth_revision") &&
                json_object_set_new(resource, "birth_revision", json_integer((json_int_t)current_revision + 1)))
            {
                fail_code(diagnostic, LCS_DIAG_OUT_OF_MEMORY, NULL, NULL, NULL, err, err_len, "cannot allocate resource incarnation");
                goto out;
            }
        }
    }
    if (json_object_set_new(root, "revision", json_integer((json_int_t)current_revision + 1)))
    {
        fail_diagnostic(diagnostic, err, err_len, "cannot assign candidate revision");
        goto out;
    }
    document = json_dumps(root, JSON_SORT_KEYS | JSON_COMPACT);
    if (!document)
    {
        fail_diagnostic(diagnostic, err, err_len, "cannot encode definition candidate");
        goto out;
    }
    uint64_t revision;
    lcs_config_t *edited = malloc(sizeof(*edited));
    if (!edited)
        rc = fail_code(diagnostic, LCS_DIAG_OUT_OF_MEMORY, NULL, NULL, NULL, err, err_len, "out of memory editing resource candidate");
    else
    {
        rc = lcs_resource_config_decode_diagnostic(document, strlen(document), base, edited,
                                        &revision, err, err_len, diagnostic);
        if (!rc)
            rc = lcs_resource_config_check_backends(base, edited, err, err_len, diagnostic);
        if (!rc && base->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION)
            rc = lcs_resource_config_assign_identities(base, current_revision, edited,
                                                        candidate, err, err_len);
        else if (!rc)
            *candidate = *edited;
        free(edited);
    }
    free(document);
out:
    if (rc && diagnostic && !cluster && !*diagnostic->subject)
        snprintf(diagnostic->subject, sizeof(diagnostic->subject), "%s",
            !host && !strcmp(argv[1], "group") && argc >= 4 ? argv[3] : argv[2]);
    json_decref(root);
    return rc;
}

static void number_hosts(lcs_config_t *cfg)
{
    for (size_t i = 0; i < cfg->node_count; i++)
    {
        lcs_node_config_t *node = &cfg->nodes[i];
        node->id = (uint32_t)i + 1; node->shared_port = node->port;
        snprintf(node->shared_address, sizeof(node->shared_address), "%s", node->address_set ? node->address : "");
    }
    cfg->dynamic_hosts = true; cfg->next_host_id = (uint32_t)cfg->node_count + 1;
}

int lcs_resource_config_import_diagnostic(const lcs_config_t *base, uint64_t current_revision,
                                 uint64_t expected_revision, const char *document, size_t length,
                                 lcs_config_t *candidate, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_DEFINITION, NULL, NULL, NULL);
    if (current_revision != expected_revision)
        return fail_code(diagnostic, LCS_DIAG_REVISION_CONFLICT, NULL, NULL, NULL, err, err_len, "configuration revision conflict; refresh and retry");
    if (base->resource_schema_version != LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION)
        return fail_code(diagnostic, LCS_DIAG_NOT_ACTIVATED, NULL, NULL, NULL, err, err_len, "import requires activated dynamic definitions");
    lcs_config_t *proposed = malloc(sizeof(*proposed));
    if (!proposed) return fail_code(diagnostic, LCS_DIAG_OUT_OF_MEMORY, NULL, NULL, NULL, err, err_len, "cannot allocate imported definitions");
    uint64_t source_revision;
    /* Hosts and timing are changed only through their commands, never by an import. */
    json_error_t parse;
    json_t *root = json_loadb(document, length, JSON_REJECT_DUPLICATES, &parse);
    char *local = NULL;
    if (json_integer_value(json_object_get(root, "schema_version")) == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION &&
        !encode_hosts(root, base) && !encode_timing(root, base))
        local = json_dumps(root, JSON_COMPACT);
    json_decref(root);
    int result = lcs_resource_config_decode_diagnostic(local ? local : document, local ? strlen(local) : length, base, proposed,
        &source_revision, err, err_len, diagnostic);
    free(local);
    /* Version 1 documents may name a host which was removed, but not in an import. */
    for (size_t i = 0; !result && i < proposed->resource_count; i++)
    {
        const lcs_resource_config_t *resource = &proposed->resources[i];
        if (*resource->home_node_name && lcs_config_node_index(base, resource->home_node_name) < 0)
            result = fail_code(diagnostic, LCS_DIAG_UNKNOWN_NODE, resource->name, "home_node", resource->home_node_name,
                err, err_len, "resource references unknown home node");
    }
    /* Imported revision/identity metadata describes the source only. Even an
     * exported old or future snapshot must get identities from this predecessor. */
    if (!result)
        for (size_t i = 0; i < proposed->resource_count; i++)
        {
            int old = lcs_config_resource_index(base, proposed->resources[i].name);
            proposed->resources[i].policy_revision = old >= 0 ? base->resources[old].policy_revision : 0;
        }
    if (!result) result = lcs_resource_config_check_backends(base, proposed, err, err_len, diagnostic);
    if (!result) result = lcs_resource_config_assign_identities(base, current_revision, proposed, candidate, err, err_len);
    free(proposed); return result;
}

/* What an import into a cluster with these hosts would say. They come from the
 * document, else from the configuration file. If neither lists any, home nodes
 * cannot be checked and count as known. */
int lcs_resource_config_check_import(const lcs_config_t *local, const char *document, size_t length, lcs_config_t *candidate,
                                     uint32_t *schema, uint64_t *revision, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    lcs_config_t *base = malloc(sizeof(*base));
    if (!base) return fail_code(diagnostic, LCS_DIAG_OUT_OF_MEMORY, NULL, NULL, NULL, err, err_len, "out of memory checking an import");
    *base = *local;
    json_error_t parse;
    json_t *root = document && length <= LCS_RESOURCE_DOCUMENT_MAX ? json_loadb(document, length, JSON_REJECT_DUPLICATES, &parse) : NULL;
    if (decode_hosts(json_object_get(root, "hosts"), json_object_get(root, "next_host_id"), local, base))
    {
        memcpy(base->nodes, local->nodes, sizeof(base->nodes)); base->node_count = local->node_count;
        const char *name; json_t *resource;
        if (!local->node_count)
            json_object_foreach(json_object_get(root, "resources"), name, resource)
            {
                const char *home = json_string_value(json_object_get(resource, "home_node"));
                if (!name_valid(home) || lcs_config_node_index(base, home) >= 0 || base->node_count == LCS_MAX_NODES) continue;
                snprintf(base->nodes[base->node_count++].name, sizeof(base->nodes[0].name), "%s", home);
            }
        if (!base->node_count) snprintf(base->nodes[base->node_count++].name, sizeof(base->nodes[0].name), "node");
        for (size_t i = 0; !local->node_count && i < base->node_count; i++)
        { base->nodes[i].role = LCS_NODE_FULL; base->nodes[i].port = LCS_DEFAULT_PORT; }
        number_hosts(base);
    }
    base->resource_schema_version = LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION;
    snprintf(base->cluster_uuid, sizeof(base->cluster_uuid), "00000000-0000-4000-8000-000000000000");
    if (!*base->self_name) snprintf(base->self_name, sizeof(base->self_name), "node");
    int result = lcs_resource_config_import_diagnostic(base, 1, 1, document, length, candidate, err, err_len, diagnostic);
    *schema = (uint32_t)json_integer_value(json_object_get(root, "schema_version"));
    *revision = (uint64_t)json_integer_value(json_object_get(root, "revision"));
    json_decref(root); free(base);
    return result;
}

/* 1.1 derives unset priorities from the number of all resources. Conversion
 * stores them where other members of the group have explicit ones, because
 * their order could change otherwise. */
static void keep_priorities(lcs_config_t *cfg)
{
    for (size_t i = 0; i < cfg->resource_count; i++)
        for (size_t j = 0; j < cfg->resource_count; j++)
            if (cfg->resources[i].group_idx >= 0 && cfg->resources[i].group_idx == cfg->resources[j].group_idx &&
                cfg->resources[j].priority_set)
                cfg->resources[i].priority_set = true;
}

/* Compare full definition intent using the same canonical encoding as agreement,
 * while deliberately excluding the identity metadata being allocated here. */
static int activation_definitions_equal(const lcs_config_t *base,
                                         const lcs_config_t *candidate,
                                         char *err, size_t err_len)
{
    lcs_config_t *plain = malloc(sizeof(*plain));
    char *a = NULL, *b = NULL;
    size_t a_len = 0, b_len = 0;
    if (!plain)
        return fail(err, err_len, "out of memory checking activation definitions");
    *plain = *base;
    keep_priorities(plain);
    plain->resource_schema_version = LCS_RESOURCE_SCHEMA_VERSION;
    for (size_t i = 0; i < plain->resource_count; i++)
        plain->resources[i].birth_revision = 0;
    int result = lcs_resource_config_encode(plain, 0, &a, &a_len, err, err_len);
    *plain = *candidate;
    plain->resource_schema_version = LCS_RESOURCE_SCHEMA_VERSION;
    for (size_t i = 0; i < plain->resource_count; i++)
        plain->resources[i].birth_revision = 0;
    if (!result)
        result = lcs_resource_config_encode(plain, 0, &b, &b_len, err, err_len);
    if (!result && (a_len != b_len || memcmp(a, b, a_len)))
        result = fail(err, err_len, "activation must preserve complete resource/group definitions");
    free(a);
    free(b);
    free(plain);
    return result;
}

int lcs_resource_config_assign_identities(const lcs_config_t *base,
                                          uint64_t current_revision,
                                          const lcs_config_t *proposed,
                                          lcs_config_t *candidate,
                                          char *err, size_t err_len)
{
    if (current_revision >= LCS_RESOURCE_REVISION_MAX ||
        base->resource_schema_version > LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION)
        return fail(err, err_len, "invalid base schema or exhausted configuration revision");
    lcs_config_t *next = malloc(sizeof(*next));
    if (!next)
        return fail(err, err_len, "out of memory allocating resource incarnations");
    int result = lcs_config_candidate_prepare(base, proposed, next, err, err_len);
    bool active = base->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION;
    if (!result && !active)
    {
        keep_priorities(next);
        result = activation_definitions_equal(base, next, err, err_len);
    }
    /* The identity is born with dynamic authority and never changes afterwards.
     * Imported documents do not carry it over from another cluster. */
    if (!result && active)
        memcpy(next->cluster_uuid, base->cluster_uuid, sizeof(next->cluster_uuid));
    else if (!result && !*next->cluster_uuid && lcs_random_uuid(next->cluster_uuid, sizeof(next->cluster_uuid)))
        result = fail(err, err_len, "cannot obtain random data for the cluster UUID");
    if (!result)
    {
        next->resource_schema_version = LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION;
        /* Conversion numbers the INI hosts in their existing, sorted order. */
        if (!active) number_hosts(next);
        for (size_t i = 0; i < next->resource_count; i++)
        {
            int old = lcs_config_resource_index(base, next->resources[i].name);
            if (active && (old < 0 || base->resources[old].configured_disabled != next->resources[i].configured_disabled))
                next->resources[i].policy_revision = current_revision + 1;
            next->resources[i].birth_revision = !active ? 0 :
                old >= 0 && lcs_config_backend_equal(&base->resources[old], &next->resources[i]) ?
                base->resources[old].birth_revision : current_revision + 1;
        }
        /* Unset priorities follow other rules in schema 1. */
        result = lcs_config_finalize(next, err, err_len);
        if (!result)
            result = lcs_resource_config_validate_successor(base, current_revision, next,
                                                            current_revision + 1, err, err_len);
        if (!result)
            *candidate = *next;
    }
    free(next);
    return result;
}

int lcs_resource_config_validate_successor(const lcs_config_t *base,
                                           uint64_t current_revision,
                                           const lcs_config_t *candidate,
                                           uint64_t revision,
                                           char *err, size_t err_len)
{
    if (base->resource_count > LCS_MAX_RESOURCES || candidate->resource_count > LCS_MAX_RESOURCES ||
        current_revision >= LCS_RESOURCE_REVISION_MAX || revision != current_revision + 1 ||
        base->resource_schema_version > LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION ||
        candidate->resource_schema_version > LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION)
        return fail(err, err_len, "invalid resource successor revision/schema");
    bool active = base->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION;
    bool dynamic = candidate->resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION;
    if (active && !dynamic)
        return fail(err, err_len, "dynamic resource schema cannot revert to legacy authority");
    if (lcs_config_candidate_validate(base, candidate, err, err_len))
        return -1;
    if (dynamic && (!lcs_valid_uuid(candidate->cluster_uuid) ||
                    (active && strcmp(base->cluster_uuid, candidate->cluster_uuid))))
        return fail(err, err_len, "cluster UUID is missing or differs from the committed cluster");
    if (active && !hosts_follow(base, candidate))
        return fail(err, err_len, "host numbers, slots or properties contradict the committed host list");
    if (!active && dynamic)
    {
        bool same = candidate->dynamic_hosts && candidate->node_count == base->node_count && candidate->lease_ms == base->lease_ms &&
            candidate->renew_ms == base->renew_ms && candidate->peer_timeout_ms == base->peer_timeout_ms &&
            candidate->next_host_id == base->node_count + 1;
        for (size_t i = 0; same && i < base->node_count; i++)
            same = candidate->nodes[i].id == i + 1 && candidate->nodes[i].role == base->nodes[i].role &&
                !strcmp(candidate->nodes[i].name, base->nodes[i].name);
        if (!same) return fail(err, err_len, "conversion must keep the timing and every configured host in its position");
    }
    for (size_t i = 0; i < base->resource_count; i++)
        if (base->resources[i].birth_revision > current_revision ||
            (!active && base->resources[i].birth_revision))
            return fail(err, err_len, "invalid predecessor resource incarnation");
    if (!active && dynamic && activation_definitions_equal(base, candidate, err, err_len))
        return -1;
    for (size_t i = 0; i < candidate->resource_count; i++)
    {
        int old = lcs_config_resource_index(base, candidate->resources[i].name);
        uint64_t expected = !active ? 0 :
            old >= 0 && lcs_config_backend_equal(&base->resources[old], &candidate->resources[i]) ?
            base->resources[old].birth_revision : revision;
        uint64_t old_policy = old >= 0 ? base->resources[old].policy_revision : 0;
        if (candidate->resources[i].policy_revision != old_policy && candidate->resources[i].policy_revision != revision)
            return fail(err, err_len, "policy revision does not match predecessor or successor");
        if (old >= 0 && base->resources[old].configured_disabled != candidate->resources[i].configured_disabled &&
            candidate->resources[i].policy_revision != revision)
            return fail(err, err_len, "changed enabled policy needs a fresh policy revision");
        if (candidate->resources[i].birth_revision != expected)
            return fail(err, err_len, "resource incarnation does not match committed predecessor");
    }
    return 0;
}

int lcs_resource_config_decode(const char *document, size_t length,
                               const lcs_config_t *base, lcs_config_t *candidate,
                               uint64_t *revision, char *err, size_t err_len)
{ return lcs_resource_config_decode_diagnostic(document, length, base, candidate, revision, err, err_len, NULL); }

int lcs_resource_config_edit(const lcs_config_t *base, uint64_t current_revision,
                             uint64_t expected_revision, int argc,
                             const char *const *argv, lcs_config_t *candidate,
                             char *err, size_t err_len)
{ return lcs_resource_config_edit_diagnostic(base, current_revision, expected_revision, argc, argv, candidate, err, err_len, NULL); }

int lcs_resource_config_import(const lcs_config_t *base, uint64_t current_revision,
                                 uint64_t expected_revision, const char *document, size_t length,
                                 lcs_config_t *candidate, char *err, size_t err_len)
{ return lcs_resource_config_import_diagnostic(base, current_revision, expected_revision, document, length, candidate, err, err_len, NULL); }
