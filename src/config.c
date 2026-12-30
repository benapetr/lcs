// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "config.h"
#include "diagnostic.h"

#include "util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <net/if.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/un.h>

typedef enum
{
    SEC_NONE,
    SEC_IGNORED,
    SEC_CLUSTER,
    SEC_NODE,
    SEC_GROUP,
    SEC_VIP,
    SEC_SERVICE,
} section_type_t;

typedef struct
{
    section_type_t type;
    int index;
} section_t;

static void set_err(char *err, size_t err_len, unsigned line, const char *msg)
{
    if (err && err_len)
    {
        if (line)
            snprintf(err, err_len, "line %u: %s", line, msg);
        else
            snprintf(err, err_len, "%s", msg);
    }
}

void lcs_config_init_defaults(lcs_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->port = LCS_DEFAULT_PORT;
    cfg->metrics_port = LCS_DEFAULT_METRICS_PORT;
    cfg->lease_ms = LCS_DEFAULT_LEASE_MS;
    cfg->renew_ms = LCS_DEFAULT_RENEW_MS;
    cfg->peer_timeout_ms = LCS_DEFAULT_PEER_TIMEOUT_MS;
    cfg->probe_count = LCS_DEFAULT_PROBE_COUNT;
    cfg->probe_timeout_ms = LCS_DEFAULT_PROBE_TIMEOUT_MS;
    cfg->hook_timeout_ms = LCS_DEFAULT_HOOK_TIMEOUT_MS;
    cfg->syslog_enabled = true;
    cfg->metrics_enabled = true;
    cfg->vip_backend = LCS_VIP_BACKEND_NETLINK;
    snprintf(cfg->allow_from, sizeof(cfg->allow_from), "%s", LCS_DEFAULT_ALLOW_FROM);
    (void)lcs_source_allowlist_parse(&cfg->source_allowlist, cfg->allow_from);
    snprintf(cfg->metrics_bind_address, sizeof(cfg->metrics_bind_address), "%s", LCS_DEFAULT_METRICS_BIND);
    snprintf(cfg->socket_path, sizeof(cfg->socket_path), "%s", LCS_DEFAULT_SOCKET_PATH);
    snprintf(cfg->pidfile_path, sizeof(cfg->pidfile_path), "%s", LCS_DEFAULT_PIDFILE_PATH);
}

static int set_string(char *dst, size_t dst_len, const char *value)
{
    if (strlen(value) >= dst_len)
        return -1;

    snprintf(dst, dst_len, "%s", value);
    return 0;
}

static int set_vip_interface(lcs_resource_config_t *resource, const char *value)
{
    const char *at = strchr(value, '@');
    size_t len = at ? (size_t)(at - value) : strlen(value);
    if (len == 0 || len >= sizeof(resource->interface))
        return -1;

    memcpy(resource->interface, value, len);
    resource->interface[len] = '\0';
    if (at)
    {
        if (strlen(value) >= sizeof(resource->interface_original))
            return -1;
        snprintf(resource->interface_original, sizeof(resource->interface_original), "%s", value);
        resource->interface_normalized = true;
    }
    return 0;
}

static int parse_role(const char *value, lcs_node_role_t *role)
{
    if (strcmp(value, "full-member") == 0)
    {
        *role = LCS_NODE_FULL;
        return 0;
    }
    if (strcmp(value, "quorum-only") == 0)
    {
        *role = LCS_NODE_QUORUM_ONLY;
        return 0;
    }
    return -1;
}

static int parse_bool(const char *value, bool *out)
{
    if (strcmp(value, "true") == 0 || strcmp(value, "yes") == 0 || strcmp(value, "on") == 0 || strcmp(value, "1") == 0)
    {
        *out = true;
        return 0;
    }

    if (strcmp(value, "false") == 0 || strcmp(value, "no") == 0 || strcmp(value, "off") == 0 || strcmp(value, "0") == 0)
    {
        *out = false;
        return 0;
    }
    return -1;
}

static int parse_vip_backend(const char *value, lcs_vip_backend_t *backend)
{
    if (strcmp(value, "ip") == 0)
    {
        *backend = LCS_VIP_BACKEND_IP;
        return 0;
    }

    if (strcmp(value, "netlink") == 0)
    {
        *backend = LCS_VIP_BACKEND_NETLINK;
        return 0;
    }
    return -1;
}

static int parse_group_type(const char *value, lcs_group_type_t *type)
{
    if (strcmp(value, "keep-together") == 0)
    {
        *type = LCS_GROUP_KEEP_TOGETHER;
        return 0;
    }
    if (strcmp(value, "anti-affinity") == 0)
    {
        *type = LCS_GROUP_ANTI_AFFINITY;
        return 0;
    }
    return -1;
}

static int parse_group_mode(const char *value, lcs_group_mode_t *mode)
{
    if (strcmp(value, "strict") == 0)
    {
        *mode = LCS_GROUP_MODE_STRICT;
        return 0;
    }
    if (strcmp(value, "best-effort") == 0)
    {
        *mode = LCS_GROUP_MODE_BEST_EFFORT;
        return 0;
    }
    return -1;
}

static int parse_section(lcs_config_t *cfg, char *name, section_t *sec, char *err, size_t err_len, unsigned line)
{
    char *end = strchr(name, ']');
    if (!end || end[1] != '\0')
    {
        set_err(err, err_len, line, "malformed section header");
        return -1;
    }

    *end = '\0';
    char *body = lcs_trim(name + 1);
    if (strcmp(body, "cluster") == 0)
    {
        sec->type = SEC_CLUSTER;
        sec->index = -1;
        return 0;
    }

    if (strncmp(body, "node ", 5) == 0)
    {
        char *node_name = lcs_trim(body + 5);
        if (!lcs_valid_name(node_name) || strlen(node_name) > LCS_NAME_MAX)
        {
            set_err(err, err_len, line, "invalid or too long node name");
            return -1;
        }
        if (cfg->node_count >= LCS_MAX_NODES)
        {
            set_err(err, err_len, line, "too many nodes");
            return -1;
        }
        if (lcs_config_node_index(cfg, node_name) >= 0)
        {
            set_err(err, err_len, line, "duplicate node section");
            return -1;
        }
        int idx = (int)cfg->node_count++;
        cfg->nodes[idx].port = 0; /* Until the whole file was read. */
        set_string(cfg->nodes[idx].name, sizeof(cfg->nodes[idx].name), node_name);
        cfg->nodes[idx].local = true;
        sec->type = SEC_NODE;
        sec->index = idx;
        return 0;
    }

    if (strncmp(body, "group ", 6) == 0)
    {
        char *group_name = lcs_trim(body + 6);
        if (!lcs_valid_name(group_name) || strlen(group_name) > LCS_NAME_MAX)
        {
            set_err(err, err_len, line, "invalid or too long group name");
            return -1;
        }
        if (cfg->group_count >= LCS_MAX_GROUPS)
        {
            set_err(err, err_len, line, "too many groups");
            return -1;
        }
        if (lcs_config_group_index(cfg, group_name) >= 0)
        {
            set_err(err, err_len, line, "duplicate group section");
            return -1;
        }
        int idx = (int)cfg->group_count++;
        set_string(cfg->groups[idx].name, sizeof(cfg->groups[idx].name), group_name);
        sec->type = SEC_GROUP;
        sec->index = idx;
        return 0;
    }

    if (strncmp(body, "vip ", 4) == 0 || strncmp(body, "service ", 8) == 0)
    {
        bool is_service = strncmp(body, "service ", 8) == 0;
        char *vip_name = lcs_trim(body + (is_service ? 8 : 4));
        if (!lcs_valid_name(vip_name) || strlen(vip_name) > LCS_NAME_MAX)
        {
            set_err(err, err_len, line, is_service ? "invalid or too long service name" : "invalid or too long vip name");
            return -1;
        }
        if (cfg->resource_count >= LCS_MAX_RESOURCES)
        {
            set_err(err, err_len, line, "too many resources");
            return -1;
        }
        if (lcs_config_resource_index(cfg, vip_name) >= 0)
        {
            set_err(err, err_len, line, "duplicate resource section");
            return -1;
        }
        int idx = (int)cfg->resource_count++;
        cfg->resources[idx].type = is_service ? LCS_RESOURCE_SERVICE : LCS_RESOURCE_VIP;
        set_string(cfg->resources[idx].name, sizeof(cfg->resources[idx].name), vip_name);
        cfg->resources[idx].group_idx = -1;
        cfg->resources[idx].home_node_idx = -1;
        for (size_t i = 0; i < LCS_MAX_RESOURCE_DEPS; i++)
            cfg->resources[idx].depends_on_idx[i] = -1;
        sec->type = is_service ? SEC_SERVICE : SEC_VIP;
        sec->index = idx;
        return 0;
    }

    set_err(err, err_len, line, "unknown section");
    return -1;
}

static int valid_ip_or_host(const char *value)
{
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, value, &a4) == 1 || inet_pton(AF_INET6, value, &a6) == 1)
        return 1;

    return lcs_valid_name(value);
}

static int valid_vip_cidr(const char *value, int *family, struct in6_addr *address)
{
    char buf[LCS_ADDR_MAX + 1];
    if (set_string(buf, sizeof(buf), value) != 0)
        return 0;

    char *slash = strrchr(buf, '/');
    if (!slash)
        return 0;

    *slash++ = '\0';
    uint32_t prefix = 0;
    if (lcs_parse_u32(slash, &prefix) != 0)
        return 0;

    memset(address, 0, sizeof(*address));
    *family = AF_INET;
    if (inet_pton(AF_INET, buf, address) == 1)
        return prefix <= 32;

    *family = AF_INET6;
    if (inet_pton(AF_INET6, buf, address) == 1)
        return prefix <= 128;

    return 0;
}

bool lcs_config_same_backend(const lcs_resource_config_t *a, const lcs_resource_config_t *b)
{
    if (a->type != b->type) return false;
    if (a->type != LCS_RESOURCE_VIP) return !strcmp(a->systemd_unit, b->systemd_unit);
    int family_a, family_b;
    struct in6_addr address_a, address_b;
    return valid_vip_cidr(a->address, &family_a, &address_a) && valid_vip_cidr(b->address, &family_b, &address_b) &&
        family_a == family_b && !memcmp(&address_a, &address_b, sizeof(address_a)) &&
        /* A link-local address belongs to its interface. */
        (family_a != AF_INET6 || !IN6_IS_ADDR_LINKLOCAL(&address_a) || !strcmp(a->interface, b->interface));
}

bool lcs_config_backend_usable(const lcs_resource_config_t *resource)
{
    if (resource->type != LCS_RESOURCE_VIP)
    {
        /* NAME.service, or NAME@INSTANCE.service. */
        const char *unit = resource->systemd_unit, *at = strchr(unit, '@');
        size_t length = strlen(unit), suffix = strlen(".service");
        if (length <= suffix || strcmp(unit + length - suffix, ".service") != 0)
            return false;
        return !at || (at > unit && at + 1 < unit + length - suffix);
    }
    int family;
    struct in6_addr address;
    if (!valid_vip_cidr(resource->address, &family, &address))
        return false;
    const char *prefix = strrchr(resource->address, '/') + 1;
    if (strspn(prefix, "0123456789") != strlen(prefix) || strtoul(prefix, NULL, 10) == 0)
        return false;
    if (family == AF_INET6)
        return !IN6_IS_ADDR_UNSPECIFIED(&address) && !IN6_IS_ADDR_MULTICAST(&address);
    unsigned first = address.s6_addr[0];
    return first > 0 && first < 224; /* Multicast, reserved and broadcast. */
}

static int valid_socket_path(const char *value)
{
    struct sockaddr_un addr;
    return value && value[0] == '/' && strlen(value) < sizeof(addr.sun_path);
}

static int valid_pidfile_path(const char *value)
{
    return !*value || (value[0] == '/' && strlen(value) <= LCS_PATH_MAX);
}

static int valid_interface_name(const char *value)
{
    if (!value || !*value || strlen(value) >= IFNAMSIZ)
        return 0;

    for (const unsigned char *p = (const unsigned char *)value; *p; p++)
    {
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.' || *p == ':'))
            return 0;
    }
    return 1;
}

static int valid_systemd_unit_name(const char *value)
{
    if (!value || !*value || strlen(value) > LCS_NAME_MAX)
        return 0;

    for (const unsigned char *p = (const unsigned char *)value; *p; p++)
    {
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.' || *p == '@' || *p == ':'))
            return 0;
    }
    return strstr(value, ".service") != NULL;
}

static int parse_depends_on(lcs_resource_config_t *resource, char *value)
{
    resource->depends_on_count = 0;
    char *save = NULL;
    for (char *tok = strtok_r(value, ",", &save); tok; tok = strtok_r(NULL, ",", &save))
    {
        char *name = lcs_trim(tok);
        if (!lcs_valid_name(name))
            return -1;
        if (resource->depends_on_count >= LCS_MAX_RESOURCE_DEPS)
            return -1;
        for (size_t i = 0; i < resource->depends_on_count; i++)
        {
            if (strcmp(resource->depends_on_names[i], name) == 0)
                return -1;
        }
        if (set_string(resource->depends_on_names[resource->depends_on_count], sizeof(resource->depends_on_names[resource->depends_on_count]), name) != 0)
            return -1;
        resource->depends_on_count++;
    }
    return resource->depends_on_count > 0 ? 0 : -1;
}

static int apply_key(lcs_config_t *cfg, section_t sec, char *key, char *value, char *err, size_t err_len, unsigned line)
{
    if (sec.type == SEC_NONE)
    {
        set_err(err, err_len, line, "key outside section");
        return -1;
    }
    if (sec.type == SEC_CLUSTER)
    {
        if (strcmp(key, "name") == 0)
            return set_string(cfg->cluster_name, sizeof(cfg->cluster_name), value);

        if (strcmp(key, "node") == 0)
            return set_string(cfg->self_name, sizeof(cfg->self_name), value);

        if (strcmp(key, "bind") == 0)
            return set_string(cfg->bind_address, sizeof(cfg->bind_address), value);

        if (strcmp(key, "socket") == 0)
            return set_string(cfg->socket_path, sizeof(cfg->socket_path), value);

        if (strcmp(key, "pidfile") == 0)
            return set_string(cfg->pidfile_path, sizeof(cfg->pidfile_path), value);

        if (strcmp(key, "secret") == 0)
            return set_string(cfg->secret, sizeof(cfg->secret), value);

        if (strcmp(key, "allow_from") == 0)
            return set_string(cfg->allow_from, sizeof(cfg->allow_from), value);

        if (strcmp(key, "peers_only") == 0)
            return parse_bool(value, &cfg->peers_only);

        if (strcmp(key, "port") == 0)
            return lcs_parse_u16(value, &cfg->port);

        if (strcmp(key, "metrics") == 0)
            return parse_bool(value, &cfg->metrics_enabled);

        if (strcmp(key, "metrics_bind") == 0)
            return set_string(cfg->metrics_bind_address, sizeof(cfg->metrics_bind_address), value);

        if (strcmp(key, "metrics_port") == 0)
            return lcs_parse_u16(value, &cfg->metrics_port);

        if (strcmp(key, "lease_ms") == 0)
            return lcs_parse_u32(value, &cfg->lease_ms);

        if (strcmp(key, "renew_ms") == 0)
            return lcs_parse_u32(value, &cfg->renew_ms);

        if (strcmp(key, "peer_timeout_ms") == 0)
            return lcs_parse_u32(value, &cfg->peer_timeout_ms);

        if (strcmp(key, "probe_count") == 0)
            return lcs_parse_u32(value, &cfg->probe_count);

        if (strcmp(key, "probe_timeout_ms") == 0)
            return lcs_parse_u32(value, &cfg->probe_timeout_ms);

        if (strcmp(key, "hook_timeout_ms") == 0)
            return lcs_parse_u32(value, &cfg->hook_timeout_ms);

        if (strcmp(key, "syslog") == 0)
            return parse_bool(value, &cfg->syslog_enabled);

        if (strcmp(key, "vip_backend") == 0)
            return parse_vip_backend(value, &cfg->vip_backend);

    } else if (sec.type == SEC_NODE)
    {
        lcs_node_config_t *node = &cfg->nodes[sec.index];
        if (strcmp(key, "role") == 0)
            return parse_role(value, &node->role);

        if (strcmp(key, "address") == 0)
        {
            if (set_string(node->address, sizeof(node->address), value) != 0)
                return -1;
            node->address_set = true;
            return 0;
        }

        if (strcmp(key, "port") == 0)
            return lcs_parse_u16(value, &node->port) || !node->port ? -1 : 0;
    } else if (sec.type == SEC_GROUP)
    {
        lcs_group_config_t *group = &cfg->groups[sec.index];
        if (strcmp(key, "type") == 0)
            return parse_group_type(value, &group->type);

        if (strcmp(key, "mode") == 0)
            return parse_group_mode(value, &group->mode);
    } else if (sec.type == SEC_VIP || sec.type == SEC_SERVICE)
    {
        lcs_resource_config_t *resource = &cfg->resources[sec.index];
        if (strcmp(key, "group") == 0)
            return set_string(resource->group_name, sizeof(resource->group_name), value);

        if (strcmp(key, "home_node") == 0)
            return set_string(resource->home_node_name, sizeof(resource->home_node_name), value);

        if (strcmp(key, "priority") == 0)
        {
            if (lcs_parse_u32(value, &resource->priority) != 0 || resource->priority == 0)
                return -1;
            resource->priority_set = true;
            return 0;
        }

        if (strcmp(key, "depends_on") == 0 || strcmp(key, "depends-on") == 0)
            return parse_depends_on(resource, value);

        if (strcmp(key, "address") == 0)
            return set_string(resource->address, sizeof(resource->address), value);

        if (strcmp(key, "interface") == 0)
            return set_vip_interface(resource, value);

        if (strcmp(key, "pre_start") == 0)
            return set_string(resource->pre_start, sizeof(resource->pre_start), value);

        if (strcmp(key, "post_start") == 0)
            return set_string(resource->post_start, sizeof(resource->post_start), value);

        if (strcmp(key, "pre_stop") == 0)
            return set_string(resource->pre_stop, sizeof(resource->pre_stop), value);

        if (strcmp(key, "post_stop") == 0)
            return set_string(resource->post_stop, sizeof(resource->post_stop), value);

        if (sec.type == SEC_SERVICE)
        {
            if (strcmp(key, "systemd_unit") == 0 || strcmp(key, "unit") == 0)
                return set_string(resource->systemd_unit, sizeof(resource->systemd_unit), value);
            if (strcmp(key, "force_kill") == 0)
                return parse_bool(value, &resource->force_kill);
        }
    }
    set_err(err, err_len, line, "unknown key");
    return -1;
}

static int compare_node_config(const void *a, const void *b)
{
    const lcs_node_config_t *na = a;
    const lcs_node_config_t *nb = b;
    return strcmp(na->name, nb->name);
}

static int compare_group_config(const void *a, const void *b)
{
    const lcs_group_config_t *ga = a;
    const lcs_group_config_t *gb = b;
    return strcmp(ga->name, gb->name);
}

static int compare_vip_config(const void *a, const void *b)
{
    const lcs_resource_config_t *va = a;
    const lcs_resource_config_t *vb = b;
    return strcmp(va->name, vb->name);
}

static void sort_config(lcs_config_t *cfg)
{
    if (!cfg->dynamic_hosts) /* Agreed slots never move. */
        qsort(cfg->nodes, cfg->node_count, sizeof(cfg->nodes[0]), compare_node_config);
    qsort(cfg->groups, cfg->group_count, sizeof(cfg->groups[0]), compare_group_config);
    qsort(cfg->resources, cfg->resource_count, sizeof(cfg->resources[0]), compare_vip_config);
}

static void strip_inline_comment(char *line)
{
    for (char *p = line; *p; p++)
    {
        if (*p == '#' || *p == ';')
        {
            *p = '\0';
            return;
        }
    }
}

static int parse_line(lcs_config_t *cfg, char *line_buf, bool cluster_only, section_t *sec, char *err, size_t err_len, unsigned line_no)
{
    strip_inline_comment(line_buf);
    char *line = lcs_trim(line_buf);
    if (*line == '\0')
        return 0;
    char *eq = strchr(line, '=');
    if (*line == '[')
    {
        if (!cluster_only || !strchr(line, ']'))
            return parse_section(cfg, line, sec, err, err_len, line_no);
        if (parse_section(cfg, line, sec, NULL, 0, line_no) != 0 || (sec->type != SEC_CLUSTER && sec->type != SEC_NODE))
        {
            *sec = (section_t){ SEC_IGNORED, -1 };
            cfg->ignored_sections++;
        }
        return 0;
    }
    if (sec->type == SEC_IGNORED)
        return 0;
    if (sec->type == SEC_NODE && cluster_only)
    {
        char *node_value = eq ? lcs_trim(eq + 1) : line;
        if (eq)
            *eq = '\0';
        if (eq && *node_value)
            (void)apply_key(cfg, *sec, lcs_trim(line), node_value, NULL, 0, line_no);
        return 0;
    }
    if (!eq)
    {
        set_err(err, err_len, line_no, "expected key = value");
        return -1;
    }
    *eq = '\0';
    char *key = lcs_trim(line);
    char *value = lcs_trim(eq + 1);
    if (*key == '\0' || *value == '\0')
    {
        set_err(err, err_len, line_no, "empty key or value");
        return -1;
    }
    if (apply_key(cfg, *sec, key, value, err, err_len, line_no) != 0)
    {
        if (err && !*err)
            set_err(err, err_len, line_no, "invalid value");
        return -1;
    }
    return 0;
}

/* Without cluster_only every line counts. With it, the state directory describes
 * the cluster, and only [cluster] and usable [node] addresses matter. */
static int load(const char *path, lcs_config_t *cfg, bool cluster_only, char *err, size_t err_len)
{
    lcs_config_init_defaults(cfg);
    FILE *f = fopen(path, "r");
    if (!f)
    {
        if (err && err_len)
            snprintf(err, err_len, "failed to open config %s: %s", path ? path : "-", strerror(errno));
        return -1;
    }
    char *line = NULL;
    size_t capacity = 0;
    unsigned line_no = 0;
    int result = 0;
    section_t sec = { SEC_NONE, -1 };
    while (!result && getline(&line, &capacity, f) >= 0)
        result = parse_line(cfg, line, cluster_only, &sec, err, err_len, ++line_no);
    if (!result && ferror(f))
    {
        if (err && err_len)
            snprintf(err, err_len, "failed to read config %s: %s", path, strerror(errno));
        result = -1;
    }
    free(line);
    fclose(f);
    if (result)
        return -1;
    for (size_t i = 0; i < cfg->node_count; i++)
        if (!cfg->nodes[i].port)
            cfg->nodes[i].port = cfg->port;
    cfg->self_named = *cfg->self_name != 0;
    if (!cluster_only)
        return lcs_config_finalize(cfg, err, err_len);
    /* Judge the cluster section alone, then keep what is usable of the rest. */
    size_t listed = cfg->node_count;
    cfg->node_count = cfg->group_count = cfg->resource_count = 0;
    memset(cfg->groups, 0, sizeof(cfg->groups));
    memset(cfg->resources, 0, sizeof(cfg->resources));
    if (lcs_config_finalize(cfg, err, err_len) != 0)
        return -1;
    for (size_t i = 0; i < listed; i++)
    {
        lcs_node_config_t node = cfg->nodes[i];
        if ((node.address_set && !valid_ip_or_host(node.address)) || !node.port)
            continue;
        cfg->nodes[cfg->node_count++] = node;
    }
    memset(&cfg->nodes[cfg->node_count], 0, (LCS_MAX_NODES - cfg->node_count) * sizeof(cfg->nodes[0]));
    return 0;
}

int lcs_config_load(const char *path, lcs_config_t *cfg, char *err, size_t err_len)
{ return load(path, cfg, false, err, err_len); }

int lcs_config_load_cluster(const char *path, lcs_config_t *cfg, char *err, size_t err_len)
{ return load(path, cfg, true, err, err_len); }

int lcs_config_finalize(lcs_config_t *cfg, char *err, size_t err_len)
{ return lcs_config_finalize_diagnostic(cfg, err, err_len, NULL); }

int lcs_config_finalize_diagnostic(lcs_config_t *cfg, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_DEFINITION, NULL, NULL, NULL);
    if (cfg->node_count > LCS_MAX_NODES || cfg->group_count > LCS_MAX_GROUPS ||
        cfg->resource_count > LCS_MAX_RESOURCES)
    {
        set_err(err, err_len, 0, "configuration exceeds compiled collection limits");
        return -1;
    }
    sort_config(cfg);
    return lcs_config_validate_diagnostic(cfg, err, err_len, diagnostic);
}

int lcs_config_self_index(const lcs_config_t *cfg)
{
    /* Another host may have been added under this name after this one was removed. */
    if (cfg->dynamic_hosts && cfg->self_id) return lcs_config_host_by_id(cfg, cfg->self_id);
    return lcs_config_node_index(cfg, cfg->self_name);
}

int lcs_config_node_index(const lcs_config_t *cfg, const char *name)
{
    if (!*name) return -1;
    for (size_t i = 0; i < cfg->node_count; i++)
    {
        if (strcmp(cfg->nodes[i].name, name) == 0)
            return (int)i;
    }
    return -1;
}

bool lcs_config_source_is_peer(const lcs_config_t *cfg, const struct sockaddr *source)
{
    for (size_t i = 0; i < cfg->node_count; i++)
    {
        const lcs_node_config_t *node = &cfg->nodes[i];
        if (*node->name && strcmp(node->name, cfg->self_name) != 0 &&
            lcs_source_same_ip(source, (const struct sockaddr *)&node->numeric_address))
            return true;
    }
    return false;
}

int lcs_config_group_index(const lcs_config_t *cfg, const char *name)
{
    for (size_t i = 0; i < cfg->group_count; i++)
    {
        if (strcmp(cfg->groups[i].name, name) == 0)
            return (int)i;
    }
    return -1;
}

int lcs_config_resource_index(const lcs_config_t *cfg, const char *name)
{
    for (size_t i = 0; i < cfg->resource_count; i++)
    {
        if (strcmp(cfg->resources[i].name, name) == 0)
            return (int)i;
    }
    return -1;
}

static int validate_dependency_dfs(const lcs_config_t *cfg, int resource_idx, uint8_t *visiting, uint8_t *visited, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    if (visited[resource_idx])
        return 0;
    if (visiting[resource_idx])
    {
        lcs_diagnostic_set(diagnostic, LCS_DIAG_DEPENDENCY_CYCLE, cfg->resources[resource_idx].name, "depends_on", NULL);
        set_err(err, err_len, 0, "resource dependency cycle detected");
        return -1;
    }

    visiting[resource_idx] = 1;
    const lcs_resource_config_t *resource = &cfg->resources[resource_idx];
    for (size_t i = 0; i < resource->depends_on_count; i++)
    {
        int dep_idx = resource->depends_on_idx[i];
        if (dep_idx < 0 || (size_t)dep_idx >= cfg->resource_count)
        {
            lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_DEPENDENCY, resource->name, "depends_on", resource->depends_on_names[i]);
            set_err(err, err_len, 0, "resource references unknown dependency");
            return -1;
        }
        if (validate_dependency_dfs(cfg, dep_idx, visiting, visited, err, err_len, diagnostic) != 0)
            return -1;
    }
    visiting[resource_idx] = 0;
    visited[resource_idx] = 1;
    return 0;
}

static int validate_resource_dependencies(lcs_config_t *cfg, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    for (size_t i = 0; i < cfg->resource_count; i++)
    {
        lcs_resource_config_t *resource = &cfg->resources[i];
        for (size_t j = 0; j < resource->depends_on_count; j++)
        {
            int dep_idx = lcs_config_resource_index(cfg, resource->depends_on_names[j]);
            if (dep_idx < 0)
            {
                lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_DEPENDENCY, resource->name, "depends_on", resource->depends_on_names[j]);
                set_err(err, err_len, 0, "resource references unknown dependency");
                return -1;
            }
            if (dep_idx == (int)i)
            {
                lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_DEPENDENCY, resource->name, "depends_on", resource->name);
                set_err(err, err_len, 0, "resource cannot depend on itself");
                return -1;
            }
            resource->depends_on_idx[j] = dep_idx;
        }
    }

    uint8_t visiting[LCS_MAX_RESOURCES] = {0};
    uint8_t visited[LCS_MAX_RESOURCES] = {0};
    for (size_t i = 0; i < cfg->resource_count; i++)
    {
        if (validate_dependency_dfs(cfg, (int)i, visiting, visited, err, err_len, diagnostic) != 0)
            return -1;
    }
    return 0;
}

/* The lowest free numbers of the group, higher for earlier names. Resources
 * outside the group have no influence. */
static void assign_group_priorities(lcs_config_t *cfg)
{
    for (size_t i = cfg->resource_count; i-- > 0; )
    {
        lcs_resource_config_t *resource = &cfg->resources[i];
        if (resource->priority_set || resource->group_idx < 0)
            continue;
        resource->priority = 1;
        for (size_t j = 0; j < cfg->resource_count; )
        {
            const lcs_resource_config_t *other = &cfg->resources[j++];
            if (other->group_idx != resource->group_idx || other->priority != resource->priority ||
                (!other->priority_set && other <= resource))
                continue;
            resource->priority++;
            j = 0;
        }
    }
}

static int validate_groups_and_assign_resources(lcs_config_t *cfg, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    for (size_t i = 0; i < cfg->group_count; i++)
    {
        const lcs_group_config_t *group = &cfg->groups[i];
        if (group->type != LCS_GROUP_KEEP_TOGETHER && group->type != LCS_GROUP_ANTI_AFFINITY)
        {
            lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_GROUP_POLICY, group->name, "type", NULL);
            set_err(err, err_len, 0, "group type is required");
            return -1;
        }
        if (group->mode != LCS_GROUP_MODE_STRICT &&
            group->mode != LCS_GROUP_MODE_BEST_EFFORT)
        {
            lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_GROUP_POLICY, group->name, "mode", NULL);
            set_err(err, err_len, 0, "group mode is required");
            return -1;
        }
    }

    for (size_t i = 0; i < cfg->resource_count; i++)
    {
        lcs_resource_config_t *resource = &cfg->resources[i];
        if (!resource->priority_set) /* Hosts with 1.1 must arrive at the same numbers. */
            resource->priority = (uint32_t)(cfg->resource_count - i);
        if (*resource->group_name)
        {
            int group_idx = lcs_config_group_index(cfg, resource->group_name);
            if (group_idx < 0)
            {
                lcs_diagnostic_set(diagnostic, LCS_DIAG_UNKNOWN_GROUP, resource->name, "group", resource->group_name);
                set_err(err, err_len, 0, "resource references unknown group");
                return -1;
            }
            resource->group_idx = group_idx;
        } else
	{
            resource->group_idx = -1;
        }
        if (*resource->home_node_name)
        {
            int node_idx = lcs_config_node_index(cfg, resource->home_node_name);
            if (node_idx < 0 && cfg->dynamic_hosts && cfg->resource_schema_version != 2)
            {
                /* The frozen baseline may name a host which was removed later. */
                resource->home_node_idx = -1;
                continue;
            }
            if (node_idx < 0)
            {
                lcs_diagnostic_set(diagnostic, LCS_DIAG_UNKNOWN_NODE, resource->name, "home_node", resource->home_node_name);
                set_err(err, err_len, 0, "resource references unknown home node");
                return -1;
            }
            if (cfg->nodes[node_idx].role != LCS_NODE_FULL)
            {
                lcs_diagnostic_set(diagnostic, LCS_DIAG_FULL_MEMBER_REQUIRED, resource->name, "home_node", resource->home_node_name);
                set_err(err, err_len, 0, "resource home node must be a full-member");
                return -1;
            }
            resource->home_node_idx = node_idx;
        } else
	{
            resource->home_node_idx = -1;
        }
    }
    if (cfg->resource_schema_version == 2)
        assign_group_priorities(cfg);

    for (size_t i = 0; i < cfg->resource_count; i++)
    {
        const lcs_resource_config_t *a = &cfg->resources[i];
        if (a->group_idx < 0)
            continue;
        for (size_t j = i + 1; j < cfg->resource_count; j++)
        {
            const lcs_resource_config_t *b = &cfg->resources[j];
            if (a->group_idx == b->group_idx && a->priority == b->priority)
            {
                lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_PRIORITY, a->name, "priority", NULL);
                set_err(err, err_len, 0, "duplicate resource priority in group");
                return -1;
            }
        }
    }
    if (validate_resource_dependencies(cfg, err, err_len, diagnostic) != 0)
        return -1;
    return 0;
}

int lcs_config_validate(lcs_config_t *cfg, char *err, size_t err_len)
{ return lcs_config_validate_diagnostic(cfg, err, err_len, NULL); }

int lcs_config_validate_diagnostic(lcs_config_t *cfg, char *err, size_t err_len, lcs_diagnostic_t *diagnostic)
{
    lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_DEFINITION, NULL, NULL, NULL);
    if (lcs_source_allowlist_parse(&cfg->source_allowlist, cfg->allow_from) != 0)
    {
        set_err(err, err_len, 0, "allow_from must contain 1 to 16 comma-separated IPv4/IPv6 CIDRs (maximum 255 characters)");
        return -1;
    }
    if (!lcs_valid_name(cfg->cluster_name))
    {
        set_err(err, err_len, 0, "cluster name is required and must be a valid name");
        return -1;
    }
    /* Without any members or definitions the node learns them from its state
     * directory, or waits for a cluster. */
    bool bare = !cfg->node_count && !cfg->group_count && !cfg->resource_count;
    if (!*cfg->self_name && !bare)
    {
        set_err(err, err_len, 0, "cluster node is required");
        return -1;
    }
    if (cfg->node_count == 0 && !bare)
    {
        set_err(err, err_len, 0, "at least one node is required");
        return -1;
    }
    /* An agreed list may no longer, or not yet, contain this node. */
    if (lcs_config_self_index(cfg) < 0 && !cfg->dynamic_hosts && !bare)
    {
        set_err(err, err_len, 0, "cluster node does not match any node section");
        return -1;
    }
    if (!valid_socket_path(cfg->socket_path))
    {
        set_err(err, err_len, 0, "cluster socket path must be absolute and fit sockaddr_un");
        return -1;
    }
    if (!valid_pidfile_path(cfg->pidfile_path))
    {
        set_err(err, err_len, 0, "cluster pidfile path must be empty or absolute");
        return -1;
    }
    if (cfg->metrics_enabled)
    {
        if (!valid_ip_or_host(cfg->metrics_bind_address))
        {
            set_err(err, err_len, 0, "metrics bind address is invalid");
            return -1;
        }
        if (cfg->metrics_port == 0)
        {
            set_err(err, err_len, 0, "metrics port cannot be zero");
            return -1;
        }
    }
    for (size_t i = 0; i < cfg->node_count; i++)
    {
        lcs_node_config_t *node = &cfg->nodes[i];
        if (cfg->dynamic_hosts && !*node->name) continue;
        if (node->role != LCS_NODE_FULL && node->role != LCS_NODE_QUORUM_ONLY &&
            !(cfg->dynamic_hosts && node->role == LCS_NODE_JOINING))
        {
            set_err(err, err_len, 0, "node role is required");
            return -1;
        }
        int numeric = lcs_source_parse_ip(node->address, &node->numeric_address);
        if (cfg->peers_only && !cfg->dynamic_hosts && (!node->address_set || numeric != 0))
        {
            if (err && err_len)
                snprintf(err, err_len, "peers_only requires an explicit numeric IPv4/IPv6 address for every node; check node %s", node->name);
            return -1;
        }
        if (!*node->address &&
            set_string(node->address, sizeof(node->address), node->name) != 0)
        {
            set_err(err, err_len, 0, "node name is too long to use as its default address");
            return -1;
        }
        if (!valid_ip_or_host(node->address))
        {
            set_err(err, err_len, 0, "node address is invalid");
            return -1;
        }
        if (node->port == 0)
        {
            set_err(err, err_len, 0, "node port cannot be zero");
            return -1;
        }
    }
    if (validate_groups_and_assign_resources(cfg, err, err_len, diagnostic) != 0)
        return -1;

    for (size_t i = 0; i < cfg->resource_count; i++)
    {
        int family;
        struct in6_addr address;
        const lcs_resource_config_t *resource = &cfg->resources[i];
        if (!valid_pidfile_path(resource->pre_start) ||
            !valid_pidfile_path(resource->post_start) ||
            !valid_pidfile_path(resource->pre_stop) ||
            !valid_pidfile_path(resource->post_stop))
        {
            lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_HOOK, resource->name, "hooks", NULL);
            set_err(err, err_len, 0, "resource hook paths must be empty or absolute");
            return -1;
        }
        switch (resource->type)
        {
            case LCS_RESOURCE_SERVICE:
                if (!valid_systemd_unit_name(resource->systemd_unit))
                {
                    lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_SERVICE_UNIT, resource->name, "systemd_unit", resource->systemd_unit);
                    set_err(err, err_len, 0, "service systemd_unit must be a valid .service unit name");
                    return -1;
                }
                if (*resource->address || *resource->interface)
                {
                    lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_OPTION, resource->name, "address/interface", NULL);
                    set_err(err, err_len, 0, "service resources cannot set address or interface");
                    return -1;
                }
                break;
            case LCS_RESOURCE_VIP:
                if (!valid_vip_cidr(resource->address, &family, &address))
                {
                    lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_ADDRESS, resource->name, "address", resource->address);
                    set_err(err, err_len, 0, "vip address must be IPv4/IPv6 CIDR");
                    return -1;
                }
                if (!valid_interface_name(resource->interface))
                {
                    lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_INTERFACE, resource->name, "interface", resource->interface);
                    set_err(err, err_len, 0, "vip interface is invalid or too long");
                    return -1;
                }
                break;
            default:
                lcs_diagnostic_set(diagnostic, LCS_DIAG_INVALID_RESOURCE_TYPE, resource->name, "type", NULL);
                set_err(err, err_len, 0, "resource type is invalid");
                return -1;
        }
    }
    if (cfg->hook_timeout_ms == 0)
    {
        set_err(err, err_len, 0, "hook_timeout_ms cannot be zero");
        return -1;
    }
    if (cfg->peer_timeout_ms == 0)
    {
        set_err(err, err_len, 0, "peer_timeout_ms cannot be zero");
        return -1;
    }
    if (cfg->renew_ms >= cfg->lease_ms)
    {
        set_err(err, err_len, 0, "renew_ms must be lower than lease_ms");
        return -1;
    }
    return 0;
}

size_t lcs_config_host_count(const lcs_config_t *cfg)
{
    size_t count = 0;
    for (size_t i = 0; i < cfg->node_count; i++)
        if (cfg->nodes[i].name[0]) count++;
    return count;
}

uint32_t lcs_config_quorum(const lcs_config_t *cfg)
{
    size_t voters = 0;
    for (size_t i = 0; i < cfg->node_count; i++)
        if (lcs_config_host_votes(cfg, i)) voters++;
    return (uint32_t)(voters / 2u) + 1u;
}

int lcs_config_host_by_id(const lcs_config_t *cfg, uint32_t id)
{
    for (size_t i = 0; id && i < cfg->node_count; i++)
        if (cfg->nodes[i].name[0] && cfg->nodes[i].id == id) return (int)i;
    return -1;
}

/*
 * These fingerprints identify configuration semantics, not configuration
 * files. In particular, node-local routing, bind, socket, logging, metrics,
 * authentication, probe tuning, interfaces, and hook paths are intentionally
 * not included here. Authentication is checked separately by the handshake.
 */
typedef struct
{
    uint64_t value;
} config_hash_t;

static void config_hash_bytes(config_hash_t *hash, const void *data, size_t len)
{
    const unsigned char *bytes = data;
    for (size_t i = 0; i < len; i++)
    {
        hash->value ^= bytes[i];
        hash->value *= UINT64_C(1099511628211);
    }
}

static void config_hash_u64(config_hash_t *hash, uint64_t value)
{
    unsigned char bytes[8];
    for (size_t i = 0; i < sizeof(bytes); i++)
        bytes[i] = (unsigned char)(value >> (i * 8u));
    config_hash_bytes(hash, bytes, sizeof(bytes));
}

static void config_hash_string(config_hash_t *hash, const char *value)
{
    size_t len = strlen(value);
    config_hash_u64(hash, len);
    config_hash_bytes(hash, value, len);
}

static config_hash_t config_hash_init(const char *domain)
{
    config_hash_t hash = { UINT64_C(14695981039346656037) };
    config_hash_string(&hash, domain);
    return hash;
}

uint64_t lcs_config_voting_fingerprint(const lcs_config_t *cfg)
{
    config_hash_t hash = config_hash_init("lcs-voting-config-v1");
    config_hash_u64(&hash, cfg->lease_ms);
    config_hash_u64(&hash, cfg->renew_ms);
    config_hash_u64(&hash, cfg->peer_timeout_ms);

    config_hash_u64(&hash, cfg->node_count);
    for (size_t i = 0; i < cfg->node_count; i++)
    {
        config_hash_string(&hash, cfg->nodes[i].name);
        config_hash_u64(&hash, (uint64_t)cfg->nodes[i].role);
    }

    /* Resource names are wire-level IDs after sorting; their types must agree. */
    config_hash_u64(&hash, cfg->resource_count);
    for (size_t i = 0; i < cfg->resource_count; i++)
    {
        config_hash_string(&hash, cfg->resources[i].name);
        config_hash_u64(&hash, (uint64_t)cfg->resources[i].type);
    }
    return hash.value;
}

uint64_t lcs_config_full_fingerprint(const lcs_config_t *cfg)
{
    config_hash_t hash = config_hash_init("lcs-full-config-v1");
    config_hash_u64(&hash, lcs_config_voting_fingerprint(cfg));

    config_hash_u64(&hash, cfg->group_count);
    for (size_t i = 0; i < cfg->group_count; i++)
    {
        config_hash_string(&hash, cfg->groups[i].name);
        config_hash_u64(&hash, (uint64_t)cfg->groups[i].type);
        config_hash_u64(&hash, (uint64_t)cfg->groups[i].mode);
    }

    for (size_t i = 0; i < cfg->resource_count; i++)
    {
        const lcs_resource_config_t *resource = &cfg->resources[i];
        config_hash_string(&hash, resource->name);
        config_hash_u64(&hash, (uint64_t)resource->type);
        config_hash_string(&hash, resource->group_name);
        config_hash_string(&hash, resource->home_node_name);
        config_hash_string(&hash, resource->systemd_unit);
        config_hash_string(&hash, resource->address);
        config_hash_u64(&hash, resource->priority);
        if (resource->force_kill) /* Unset, it must match 1.1, which does not know it. */
            config_hash_string(&hash, "force_kill");

        /* Dependencies are a set. Hash them in canonical resource-name order. */
        config_hash_u64(&hash, resource->depends_on_count);
        for (size_t candidate = 0; candidate < cfg->resource_count; candidate++)
        {
            bool is_dependency = false;
            for (size_t dep = 0; dep < resource->depends_on_count; dep++)
            {
                if (resource->depends_on_idx[dep] == (int)candidate)
                {
                    is_dependency = true;
                    break;
                }
            }
            if (is_dependency)
                config_hash_string(&hash, cfg->resources[candidate].name);
        }
    }
    return hash.value;
}
