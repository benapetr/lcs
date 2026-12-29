// SPDX-License-Identifier: GPL-3.0-or-later
#include "membership.h"
#include "cluster_record.h"
#include "pairing.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <jansson.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define MARKER "waiting.json"
#define PAIR_KEY "installation.id"

static int fail(char *err, size_t len, const char *message)
{
    if (err && len) snprintf(err, len, "%s", message);
    return -1;
}

static int fail_errno(char *err, size_t len, const char *operation)
{
    if (err && len) snprintf(err, len, "cannot %s: %s", operation, strerror(errno));
    return -1;
}

int lcs_membership_waiting(lcs_config_store_t *store, char *err, size_t err_len)
{
    struct stat st;
    if (!fstatat(store->directory_fd, MARKER, &st, AT_SYMLINK_NOFOLLOW)) return 1;
    return errno == ENOENT ? 0 : fail_errno(err, err_len, "inspect the state directory");
}

static int finish(lcs_config_store_t *store, char *err, size_t err_len)
{
    if ((unlinkat(store->directory_fd, MARKER, 0) && errno != ENOENT) || fsync(store->directory_fd))
        return fail_errno(err, err_len, "complete the state directory");
    return 0;
}

int lcs_membership_discard(lcs_config_bootstrap_t *bootstrap, char *err, size_t err_len)
{
    static const char *const files[] = {"cluster.json", "activation.json", "barrier.json", "agreement.json",
        "application.json", "requests.json"};
    int directory = bootstrap->state.directory_fd;
    if (lcs_config_store_write(&bootstrap->state, MARKER, "{}\n", 3, err, err_len)) return -1;
    if (mkdirat(directory, "removed", 0700) && errno != EEXIST) return fail_errno(err, err_len, "create state/removed");
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
    {
        char target[64];
        snprintf(target, sizeof(target), "removed/%s", files[i]);
        if (renameat(directory, files[i], directory, target) && errno != ENOENT)
            return fail_errno(err, err_len, "set old cluster state aside");
    }
    if (fsync(directory)) return fail_errno(err, err_len, "sync the state directory");
    return 0;
}

int lcs_membership_host_name(const lcs_config_t *cfg, char name[LCS_NAME_MAX + 1], char *err, size_t err_len)
{
    char host[256] = "";
    if (cfg->self_named) snprintf(host, sizeof(host), "%s", cfg->self_name);
    else
    {
        if (gethostname(host, sizeof(host) - 1)) return fail_errno(err, err_len, "read the host name");
        struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_CANONNAME}, *found = NULL;
        if (!strchr(host, '.') && !getaddrinfo(host, NULL, &hints, &found) && found && found->ai_canonname &&
            strchr(found->ai_canonname, '.') && strncmp(found->ai_canonname, "localhost", 9))
            snprintf(host, sizeof(host), "%s", found->ai_canonname);
        if (found) freeaddrinfo(found);
    }
    if (strlen(host) > LCS_NAME_MAX || !lcs_valid_name(host) || !strncmp(host, "localhost", 9))
    {
        if (err && err_len) snprintf(err, err_len, "host name '%.80s' cannot be used; set 'node = NAME' in the configuration", host);
        return -1;
    }
    memcpy(name, host, strlen(host) + 1);
    return 0;
}

int lcs_membership_pair_key(lcs_config_store_t *store, char key[LCS_UUID_SIZE], char *err, size_t err_len)
{
    char *text = NULL; size_t length;
    int result = lcs_config_store_read(store, PAIR_KEY, &text, &length, LCS_UUID_SIZE, err, err_len);
    if (!result)
    {
        bool valid = length == LCS_UUID_SIZE - 1;
        if (valid) { memcpy(key, text, length); key[length] = 0; valid = lcs_valid_uuid(key); }
        free(text);
        return valid ? 0 : fail(err, err_len, "installation.id in the state directory is damaged; delete it");
    }
    if (result < 0) return -1;
    if (lcs_random_uuid(key, LCS_UUID_SIZE)) return fail(err, err_len, "cannot obtain random data");
    return lcs_config_store_write(store, PAIR_KEY, key, strlen(key), err, err_len);
}

int lcs_membership_create(lcs_config_bootstrap_t *bootstrap, const lcs_config_t *cfg, const char *address,
                          char *err, size_t err_len)
{
    if (cfg->node_count) return fail(err, err_len, "remove the [node] sections from the configuration first");
    if (!cfg->renew_ms) return fail(err, err_len, "renew_ms cannot be zero");
    lcs_config_t *next = malloc(sizeof(*next));
    if (!next) return fail(err, err_len, "out of memory");
    *next = *cfg;
    lcs_node_config_t *self = &next->nodes[0];
    int result = lcs_membership_host_name(cfg, next->self_name, err, err_len);
    if (!result)
    {
        snprintf(self->name, sizeof(self->name), "%s", next->self_name);
        if (address && *address) { snprintf(self->address, sizeof(self->address), "%s", address); self->address_set = true; }
        self->role = LCS_NODE_FULL; self->port = cfg->port; next->node_count = 1; next->self_id = 1;
        result = lcs_config_finalize(next, err, err_len);
    }
    if (!result && lcs_config_agreement_bind_genesis(next)) result = fail(err, err_len, "cannot create the cluster identity");
    if (!result) result = lcs_membership_discard(bootstrap, err, err_len);
    if (!result) result = lcs_cluster_record_save(&bootstrap->state, next, err, err_len);
    if (!result) result = finish(&bootstrap->state, err, err_len);
    free(next);
    return result;
}

char *lcs_membership_package(const lcs_config_runtime_t *runtime, const lcs_config_t *cfg)
{
    const lcs_config_agreement_t *agreement = &runtime->agreement;
    const lcs_config_value_t *baseline = &runtime->activation.baseline, *committed = &agreement->committed;
    if (!runtime->base || !runtime->base->dynamic_hosts || !committed->revision || !baseline->document) return NULL;
    lcs_config_t *identity = malloc(sizeof(*identity));
    if (!identity) return NULL;
    *identity = *cfg; identity->genesis = runtime->base->genesis;
    char *record = lcs_cluster_record_encode(identity, cfg->self_name, 1);
    free(identity);
    char secret[LCS_PAIRING_SECRET_SIZE];
    lcs_pairing_secret(cfg->secret, secret);
    json_t *root = record ? json_pack("{s:i,s:s,s:s,s:s,s:s,s:s#,s:s,s:s#,s:s,s:s,s:I,s:I}", "format", 1,
        "cluster", cfg->cluster_name, "secret", secret, "uuid", cfg->cluster_uuid, "record", record,
        "baseline", baseline->document, (int)baseline->length, "baseline_digest", baseline->digest,
        "snapshot", committed->document, (int)committed->length, "request_id", committed->request_id,
        "parent", agreement->parent_digest, "ballot", (json_int_t)agreement->committed_ballot,
        "voters", (json_int_t)agreement->committed_voters) : NULL;
    free(record);
    char *text = root ? json_dumps(root, JSON_COMPACT) : NULL;
    json_decref(root);
    return text;
}

/* Storage order matches ordinary initialization; the marker covers a crash. */
static int write_journals(lcs_config_store_t *store, const lcs_config_t *cfg, const char *baseline_digest,
                          const lcs_config_value_t *snapshot, const char *parent, uint64_t ballot, uint32_t voters,
                          char *err, size_t err_len)
{
    lcs_config_activation_t activation = {0}; lcs_config_agreement_t agreement = {0}; lcs_config_application_t application = {0};
    lcs_config_barrier_t barrier = {0}; lcs_config_barrier_round_t round = {0};
    lcs_config_t *frozen = malloc(sizeof(*frozen));
    int result = frozen ? lcs_config_activation_open_requests(&activation, store, cfg, frozen, true, err, err_len) :
        fail(err, err_len, "out of memory");
    if (!result && strcmp(activation.baseline.digest, baseline_digest)) result = fail(err, err_len, "the definitions received are damaged");
    if (!result) result = lcs_config_activation_resume(&activation, &agreement, &application, err, err_len);
    if (!result) result = lcs_config_barrier_begin(&round, &activation, &agreement, &application, err, err_len);
    if (!result)
    {
        /* The original members proved this when the cluster became dynamic. */
        round.ready = round.required;
        result = lcs_config_barrier_seal(&round, err, err_len);
    }
    if (!result) result = lcs_config_barrier_open(&barrier, &activation, &agreement, &application, &round, err, err_len);
    if (!result) result = lcs_config_agreement_checkpoint(&agreement, parent, ballot, voters, snapshot, err, err_len);
    lcs_config_barrier_close(&barrier); lcs_config_application_close(&application);
    lcs_config_agreement_close(&agreement); lcs_config_activation_close(&activation);
    free(frozen);
    return result;
}

/* Find this installation in the host list. Its host name does not tell, since it
 * may have changed after the cluster asked for it. */
static bool added_as(const char *snapshot, const char *pair_key, char name[LCS_NAME_MAX + 1])
{
    json_error_t error; const char *other; json_t *root = json_loads(snapshot, 0, &error), *host;
    bool found = false;
    json_object_foreach(json_object_get(root, "hosts"), other, host)
    {
        const char *key = json_string_value(json_object_get(host, "pair_key"));
        if (found || !key || strcmp(key, pair_key) || !json_object_get(host, "joining") || strlen(other) > LCS_NAME_MAX) continue;
        strcpy(name, other); found = true;
    }
    json_decref(root);
    return found;
}

int lcs_membership_join(lcs_config_bootstrap_t *bootstrap, const lcs_config_t *cfg, const char *package, size_t length,
                        char *err, size_t err_len)
{
    json_error_t parse;
    json_t *root = json_loadb(package, length, JSON_REJECT_DUPLICATES, &parse);
    const char *cluster, *secret, *uuid, *record, *baseline, *digest, *snapshot, *request, *parent;
    json_int_t ballot, voters; int format;
    lcs_config_t *configs = calloc(3, sizeof(*configs));
    lcs_config_value_t value = {0}; uint64_t revision;
    char member[LCS_NAME_MAX + 1], key[LCS_UUID_SIZE];
    int result = -1;
    if (!configs || !root || json_unpack(root, "{s:i,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:I,s:I}", "format", &format,
            "cluster", &cluster, "secret", &secret, "uuid", &uuid, "record", &record, "baseline", &baseline,
            "baseline_digest", &digest, "snapshot", &snapshot, "request_id", &request, "parent", &parent,
            "ballot", &ballot, "voters", &voters) || format != 1 || voters < 1 || voters > UINT32_MAX || ballot < 1)
    { fail(err, err_len, "invalid join data"); goto out; }
    char own[LCS_PAIRING_SECRET_SIZE];
    lcs_pairing_secret(cfg->secret, own);
    if (strcmp(cluster, cfg->cluster_name) || strcmp(secret, own))
    { fail(err, err_len, "cluster name or secret differs"); goto out; }
    lcs_config_t *base = &configs[0], *agreed = &configs[1], *original = &configs[2];
    *base = *cfg;
    /* Its own [node] sections, if any, describe another cluster. */
    memset(base->nodes, 0, sizeof(base->nodes)); base->node_count = base->group_count = base->resource_count = 0;
    if (lcs_membership_pair_key(&bootstrap->state, key, err, err_len)) goto out;
    if (!added_as(snapshot, key, base->self_name))
    { fail(err, err_len, "the cluster did not add this host"); goto out; }
    if (cfg->self_named && strcmp(cfg->self_name, base->self_name))
    {
        if (err && err_len) snprintf(err, err_len, "it was first added as %s, but its configuration says node = %s; run lcs host remove %s",
            base->self_name, cfg->self_name, base->self_name);
        goto out;
    }
    if (lcs_cluster_record_decode(record, strlen(record), base, member, err, err_len) ||
        lcs_resource_config_decode(snapshot, strlen(snapshot), base, agreed, &revision, err, err_len)) goto out;
    int self = lcs_config_node_index(agreed, base->self_name);
    if (self < 0 || strcmp(agreed->cluster_uuid, uuid)) { fail(err, err_len, "the cluster did not add this host"); goto out; }
    lcs_resource_config_adopt_cluster(base, agreed, revision);
    base->self_id = agreed->nodes[self].id;
    if (lcs_resource_config_decode(baseline, strlen(baseline), base, original, &revision, err, err_len) ||
        lcs_config_value_init(&value, base, request, snapshot, strlen(snapshot), err, err_len) ||
        lcs_membership_discard(bootstrap, err, err_len) ||
        write_journals(&bootstrap->state, original, digest, &value, parent, (uint64_t)ballot, (uint32_t)voters, err, err_len)) goto out;
    result = finish(&bootstrap->state, err, err_len);
out:
    lcs_config_value_clear(&value); free(configs); json_decref(root);
    return result;
}
