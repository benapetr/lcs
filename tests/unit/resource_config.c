// SPDX-License-Identifier: GPL-3.0-or-later

#include "resource_config.h"
#include "util.h"

#include <assert.h>
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int try_edit(const lcs_config_t *base, uint64_t current, uint64_t expected, int argc, const char *const *argv,
                lcs_config_t *candidate, char *err, size_t err_len)
{ return lcs_resource_config_edit_diagnostic(base, current, expected, argc, argv, candidate, err, err_len, NULL); }

static int import(const lcs_config_t *base, uint64_t current, uint64_t expected, const char *document, size_t length,
                  lcs_config_t *candidate, char *err, size_t err_len)
{ return lcs_resource_config_import_diagnostic(base, current, expected, document, length, candidate, err, err_len, NULL); }

static lcs_config_t base;
static void edit(bool success, int argc, const char *const *argv)
{
    lcs_config_t *next = malloc(sizeof(*next));
    lcs_config_t *before = malloc(sizeof(*before));
    assert(next && before);
    memset(next, 0x3b, sizeof(*next));
    *before = *next;
    char err[256] = "";
    int result = try_edit(&base, 42, 42, argc, argv, next, err, sizeof(err));
    if (success)
    {
        assert(result == 0);
        base = *next;
    }
    else
    {
        assert(result == -1 && *err);
        assert(memcmp(next, before, sizeof(*next)) == 0);
    }
    free(next);
    free(before);
}

#define EDIT(ok, ...) edit(ok, (int)(sizeof((const char *const[]){__VA_ARGS__}) / sizeof(char *)), \
                           (const char *const[]){__VA_ARGS__})

static void load_base(void)
{
    char path[] = "/tmp/lcs-resource-config.XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    FILE *f = fdopen(fd, "w");
    assert(f);
    assert(fputs("[cluster]\nname = test\nnode = node1\n"
        "[node node1]\nrole = full-member\naddress = 127.0.0.1\n"
        "[group web]\ntype = keep-together\nmode = best-effort\n"
        "[vip public]\naddress = 192.0.2.10/24\ninterface = eth0\n"
        "group = web\npriority = 2\nhome_node = node1\n"
        "pre_start = /bin/true\npost_start = /bin/echo\n"
        "pre_stop = /usr/bin/true\npost_stop = /usr/bin/echo\n"
        "[service app]\nsystemd_unit = app.service\ngroup = web\nforce_kill = no\n"
        "priority = 1\ndepends_on = public\n", f) >= 0);
    assert(fclose(f) == 0);
    char err[256];
    assert(lcs_config_load(path, &base, err, sizeof(err)) == 0);
    assert(unlink(path) == 0);
}

static json_t *snapshot(void)
{
    char *text = NULL, err[256];
    size_t len;
    assert(lcs_resource_config_encode(&base, 42, &text, &len, err, sizeof(err)) == 0);
    json_error_t error;
    json_t *root = json_loadb(text, len, JSON_REJECT_DUPLICATES, &error);
    free(text);
    assert(root);
    return root;
}

static void rejected_text(const char *text, size_t len)
{
    lcs_config_t output;
    memset(&output, 0x7a, sizeof(output));
    lcs_config_t *before = malloc(sizeof(*before));
    assert(before);
    *before = output;
    uint64_t revision = 123;
    char err[256] = "";
    assert(lcs_resource_config_decode(text, len, &base, &output,
                                      &revision, err, sizeof(err)) == -1);
    assert(*err);
    assert(revision == 123);
    assert(memcmp(&output, before, sizeof(output)) == 0);
    free(before);
}

static void rejected(json_t *root)
{
    char *text = json_dumps(root, JSON_COMPACT);
    assert(text);
    rejected_text(text, strlen(text));
    free(text);
    json_decref(root);
}

static void test_incarnations(void)
{
    static lcs_config_t active, next, forged, returning;
    char err[256], *document = NULL;
    size_t length;
    uint64_t revision;
    load_base();
    forged = base;
    strcpy(forged.resources[0].post_start, "/bin/false");
    assert(lcs_resource_config_assign_identities(&base, 0, &forged, &next, err, sizeof(err)) == -1);
    assert(strstr(err, "preserve complete"));
    forged = base;
    forged.resources[0].priority_set = false;
    assert(lcs_resource_config_assign_identities(&base, 0, &forged, &next, err, sizeof(err)) == -1);
    assert(lcs_resource_config_assign_identities(&base, 0, &base, &active, err, sizeof(err)) == 0);
    assert(active.resource_schema_version == LCS_RESOURCE_DYNAMIC_SCHEMA_VERSION);
    assert(!active.resources[0].birth_revision && !active.resources[1].birth_revision);
    assert(lcs_resource_config_encode(&active, 0, &document, &length, err, sizeof(err)) == -1);
    assert(lcs_resource_config_encode(&active, 1, &document, &length, err, sizeof(err)) == 0);
    assert(lcs_resource_config_decode(document, length, &base, &returning, &revision, err, sizeof(err)) == 0);
    assert(revision == 1 && returning.resource_schema_version == 2);
    json_error_t parse_error;
    json_t *root = json_loads(document, 0, &parse_error);
    free(document);
    json_t *resource = json_object_get(json_object_get(root, "resources"), "public");
    json_object_del(resource, "birth_revision");
    rejected(root); /* Dynamic identity cannot be omitted or guessed. */
    root = snapshot();
    resource = json_object_get(json_object_get(root, "resources"), "public");
    json_object_set_new(resource, "birth_revision", json_integer(0));
    rejected(root); /* Schema 1 never silently accepts identity metadata. */

#define DYNAMIC_EDIT(rev, ...) do { \
    const char *args[] = {__VA_ARGS__}; \
    assert(try_edit(&active, rev, rev, (int)(sizeof(args) / sizeof(*args)), \
                                    args, &next, err, sizeof(err)) == 0); \
    assert(lcs_resource_config_validate_successor(&active, rev, &next, (rev) + 1, err, sizeof(err)) == 0); \
    active = next; \
} while (0)
    DYNAMIC_EDIT(1, "resource", "create", "aaa", "vip", "address=192.0.2.22/24", "interface=eth0");
    assert(active.resources[0].birth_revision == 2); /* Sorted before existing resources. */
    assert(active.resources[1].depends_on_idx[0] == 2);
    returning = active; /* Node goes offline before deletion and recreation. */
    DYNAMIC_EDIT(2, "resource", "delete", "aaa");
    DYNAMIC_EDIT(3, "resource", "create", "aaa", "vip", "address=192.0.2.22/24", "interface=eth0");
    assert(active.resources[0].birth_revision == 4);
    assert(returning.resources[0].birth_revision == 2);
    forged = active;
    forged.resources[0].birth_revision = 2;
    assert(lcs_resource_config_validate_successor(&next, 4, &forged, 5, err, sizeof(err)) == -1);
    DYNAMIC_EDIT(4, "resource", "update", "aaa", "address=192.0.2.23/24");
    assert(active.resources[0].birth_revision == 5);
    DYNAMIC_EDIT(5, "resource", "update", "aaa", "post_stop=/bin/true", "priority=9");
    assert(active.resources[0].birth_revision == 5); /* Policies/hooks do not replace backend. */
    DYNAMIC_EDIT(6, "resource", "update", "app", "systemd_unit=other.service", "force_kill=true");
    assert(active.resources[1].force_kill && !active.resources[0].force_kill);
    assert(active.resources[1].birth_revision == 7);
    assert(!active.resources[2].birth_revision); /* Untouched bootstrap VIP. */
    DYNAMIC_EDIT(7, "resource", "group", "update", "web", "mode=strict");
    assert(active.resources[0].birth_revision == 5 && active.resources[1].birth_revision == 7);
#undef DYNAMIC_EDIT
    assert(lcs_resource_config_encode(&active, 8, &document, &length, err, sizeof(err)) == 0);
    assert(lcs_resource_config_decode(document, length, &base, &returning, &revision, err, sizeof(err)) == 0);
    assert(revision == 8 && returning.resources[0].birth_revision == 5);
    assert(returning.resources[1].birth_revision == 7);
    root = json_loads(document, 0, &parse_error);
    free(document);
    resource = json_object_get(json_object_get(root, "resources"), "aaa");
    json_object_set_new(resource, "birth_revision", json_integer(9));
    rejected(root); /* A birth cannot be ahead of the snapshot revision. */
    forged = active;
    forged.resource_schema_version = 1;
    assert(lcs_resource_config_validate_successor(&active, 8, &forged, 9, err, sizeof(err)) == -1);
    assert(strstr(err, "revert"));
    next = active;
    assert(lcs_resource_config_assign_identities(&active, LCS_RESOURCE_REVISION_MAX,
                                                 &active, &next, err, sizeof(err)) == -1);
    assert(memcmp(&active, &next, sizeof(active)) == 0);
}

static void test_cluster_uuid(void)
{
    static lcs_config_t active, other, next, proposed;
    char err[256], uuid[LCS_UUID_SIZE], *document; size_t length; uint64_t revision;
    load_base();
    assert(!*base.cluster_uuid);
    assert(!lcs_random_uuid(uuid, sizeof(uuid)) && lcs_valid_uuid(uuid) && lcs_random_uuid(uuid, sizeof(uuid) - 1) < 0);
    const char *const invalid[] = {"", "3f2b8c1e-5d47-4a90-9c6e-0b1d2e3f4a5", "3f2b8c1e-5d47-4a90-9c6e-0b1d2e3f4a5b0",
        "3F2b8c1e-5d47-4a90-9c6e-0b1d2e3f4a5b", "3f2b8c1e-5d47-1a90-9c6e-0b1d2e3f4a5b", "3f2b8c1e-5d47-4a90-7c6e-0b1d2e3f4a5b",
        "3f2b8c1e05d47-4a90-9c6e-0b1d2e3f4a5b", "3f2b8c1e-5d47-4a90-9c6e-0b1d2e3f4a5g"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) assert(!lcs_valid_uuid(invalid[i]));
    assert(!lcs_valid_uuid(NULL));

    /* Every conversion proposal creates its own identity; agreement picks one. */
    assert(!lcs_resource_config_assign_identities(&base, 0, &base, &active, err, sizeof(err)));
    assert(!lcs_resource_config_assign_identities(&base, 0, &base, &other, err, sizeof(err)));
    assert(lcs_valid_uuid(active.cluster_uuid) && lcs_valid_uuid(other.cluster_uuid) && strcmp(active.cluster_uuid, other.cluster_uuid));
    proposed = base; strcpy(proposed.cluster_uuid, uuid);
    assert(!lcs_resource_config_assign_identities(&base, 0, &proposed, &next, err, sizeof(err)) && !strcmp(next.cluster_uuid, uuid));
    strcpy(proposed.cluster_uuid, "invalid");
    assert(lcs_resource_config_assign_identities(&base, 0, &proposed, &next, err, sizeof(err)) < 0);

    /* It survives the document, edits and imports, and no successor may change it. */
    assert(!lcs_resource_config_encode(&active, 1, &document, &length, err, sizeof(err)));
    assert(!lcs_resource_config_decode(document, length, &base, &next, &revision, err, sizeof(err)));
    assert(!strcmp(next.cluster_uuid, active.cluster_uuid)); free(document);
    const char *edit[] = {"resource", "update", "public", "priority=77"};
    assert(!try_edit(&active, 1, 1, 4, edit, &next, err, sizeof(err)) && !strcmp(next.cluster_uuid, active.cluster_uuid));
    assert(!lcs_resource_config_validate_successor(&active, 1, &next, 2, err, sizeof(err)));
    strcpy(next.cluster_uuid, other.cluster_uuid);
    assert(lcs_resource_config_validate_successor(&active, 1, &next, 2, err, sizeof(err)) < 0 && strstr(err, "UUID"));
    next.cluster_uuid[0] = 0;
    assert(lcs_resource_config_validate_successor(&active, 1, &next, 2, err, sizeof(err)) < 0);
    assert(lcs_resource_config_encode(&next, 2, &document, &length, err, sizeof(err)) < 0);
    assert(!lcs_resource_config_encode(&other, 1, &document, &length, err, sizeof(err)));
    assert(!import(&active, 1, 1, document, length, &next, err, sizeof(err)));
    assert(!strcmp(next.cluster_uuid, active.cluster_uuid)); free(document);

    /* Required in dynamic documents, forbidden in bootstrap ones. */
    json_error_t parse; assert(!lcs_resource_config_encode(&active, 1, &document, &length, err, sizeof(err)));
    json_t *root = json_loads(document, 0, &parse); free(document);
    json_object_del(root, "cluster_uuid"); rejected(root);
    root = snapshot(); assert(!json_object_get(root, "cluster_uuid"));
    json_object_set_new(root, "cluster_uuid", json_string(uuid)); rejected(root);
}

static void test_import(void)
{
    static lcs_config_t active, proposed, imported, unchanged;
    char err[256], *document; size_t length;
    load_base();
    assert(!lcs_resource_config_assign_identities(&base, 0, &base, &active, err, sizeof(err)));
    for (size_t i = 0; i < active.resource_count; i++) active.resources[i].birth_revision = 3;
    proposed = active;
    int public = lcs_config_resource_index(&proposed, "public"), app = lcs_config_resource_index(&proposed, "app");
    strcpy(proposed.resources[public].address, "192.0.2.99/24");
    proposed.resources[app].priority = 42; proposed.resources[app].priority_set = true;
    proposed.resources[proposed.resource_count] = proposed.resources[app];
    strcpy(proposed.resources[proposed.resource_count].name, "extra");
    proposed.resources[proposed.resource_count].priority = 41;
    strcpy(proposed.resources[proposed.resource_count++].systemd_unit, "extra.service");
    for (size_t i = 0; i < proposed.resource_count; i++) proposed.resources[i].birth_revision = 100;
    assert(!lcs_resource_config_encode(&proposed, 400, &document, &length, err, sizeof(err)));
    assert(!import(&active, 7, 7, document, length, &imported, err, sizeof(err)));
    assert(imported.resources[lcs_config_resource_index(&imported, "public")].birth_revision == 8);
    assert(imported.resources[lcs_config_resource_index(&imported, "extra")].birth_revision == 8);
    assert(imported.resources[lcs_config_resource_index(&imported, "app")].birth_revision == 3);
    assert(imported.resources[lcs_config_resource_index(&imported, "app")].priority == 42);
    assert(imported.node_count == active.node_count && imported.port == active.port);
    memset(&unchanged, 0x5b, sizeof(unchanged)); imported = unchanged;
    assert(import(&active, 7, 6, document, length, &imported, err, sizeof(err)) < 0);
    assert(!memcmp(&imported, &unchanged, sizeof(imported)));
    assert(import(&base, 0, 0, document, length, &imported, err, sizeof(err)) < 0);
    assert(!memcmp(&imported, &unchanged, sizeof(imported))); free(document);
    /* Schema-1 source metadata is accepted as definition input, not authority. */
    assert(!lcs_resource_config_encode(&base, 0, &document, &length, err, sizeof(err)));
    assert(!import(&active, 7, 7, document, length, &imported, err, sizeof(err)));
    for (size_t i = 0; i < imported.resource_count; i++) assert(imported.resources[i].birth_revision == 3);
    free(document);
    /* A host which the cluster does not have cannot be a home. */
    lcs_diagnostic_t diagnostic;
    const char typo[] = "{\"schema_version\":1,\"cluster\":\"test\",\"revision\":0,\"groups\":{},\"resources\":"
        "{\"a\":{\"type\":\"service\",\"systemd_unit\":\"a.service\",\"home_node\":\"typo\"}}}";
    assert(lcs_resource_config_import_diagnostic(&active, 7, 7, typo, strlen(typo), &imported, err, sizeof(err), &diagnostic) < 0);
    assert(diagnostic.code == LCS_DIAG_UNKNOWN_NODE && !strcmp(diagnostic.subject, "a") && !strcmp(diagnostic.value, "typo"));
    const char invalid[] = "{\"schema_version\":1,\"schema_version\":2}";
    imported = unchanged;
    assert(import(&active, 7, 7, invalid, strlen(invalid), &imported, err, sizeof(err)) < 0);
    assert(!memcmp(&imported, &unchanged, sizeof(imported)));
    proposed = base; proposed.resource_count = proposed.group_count = 0;
    assert(!lcs_resource_config_encode(&proposed, 0, &document, &length, err, sizeof(err)));
    assert(!import(&active, 7, 7, document, length, &imported, err, sizeof(err)));
    assert(!imported.resource_count && !imported.group_count && imported.resource_schema_version == 2);
    free(document);
}

static void test_cluster_timing(void)
{
    load_base();
    lcs_config_t *c = malloc(4 * sizeof(*c)); assert(c);
    uint32_t lease = base.lease_ms, timeout = base.peer_timeout_ms; char err[256], *document; size_t length; uint64_t revision;
    lcs_diagnostic_t diagnostic;
    const char *legacy[] = {"cluster", "set", "lease_ms=8000"};
    assert(lcs_resource_config_edit_diagnostic(&base, 0, 0, 3, legacy, &c[1], err, sizeof(err), &diagnostic) < 0 && diagnostic.code == LCS_DIAG_NOT_ACTIVATED);
    assert(!lcs_resource_config_assign_identities(&base, 0, &base, &c[0], err, sizeof(err)));
    assert(c[0].lease_ms == lease && c[0].peer_timeout_ms == timeout);
    const char *set[] = {"cluster", "set", "lease_ms=8000", "renew_ms=2000", "peer_timeout_ms=9000"};
    assert(!try_edit(&c[0], 1, 1, 5, set, &c[1], err, sizeof(err)));
    assert(c[1].lease_ms == 8000 && c[1].renew_ms == 2000 && c[1].peer_timeout_ms == 9000);
    assert(!lcs_resource_config_validate_successor(&c[0], 1, &c[1], 2, err, sizeof(err)));
    assert(c[1].resources[0].birth_revision == c[0].resources[0].birth_revision); /* Nothing restarts. */
    /* It comes from the document, whatever a host began with. */
    assert(!lcs_resource_config_encode(&c[1], 2, &document, &length, err, sizeof(err)));
    assert(!lcs_resource_config_decode(document, length, &base, &c[2], &revision, err, sizeof(err)) && c[2].lease_ms == 8000);
    uint32_t longest[] = {5000, 20000};
    lcs_resource_config_longest_timing(document, length, &longest[0], &longest[1]);
    assert(longest[0] == 8000 && longest[1] == 20000);
    lcs_resource_config_longest_timing(NULL, 0, &longest[0], &longest[1]); assert(longest[0] == 8000);
    /* An import, perhaps of an old backup, does not change it. */
    const char *back[] = {"cluster", "set", "lease_ms=700", "renew_ms=100"};
    assert(!try_edit(&c[1], 2, 2, 4, back, &c[2], err, sizeof(err)) && c[2].lease_ms == 700 && c[2].peer_timeout_ms == 9000);
    assert(!import(&c[2], 3, 3, document, length, &c[3], err, sizeof(err)) && c[3].lease_ms == 700);
    free(document);
    const struct { const char *option; uint16_t code; } bad[] = {{"lease_ms=499", LCS_DIAG_INVALID_TIMING}, {"lease_ms=300001", LCS_DIAG_INVALID_TIMING},
        {"lease_ms=", LCS_DIAG_INVALID_TIMING}, {"lease_ms=1000x", LCS_DIAG_INVALID_TIMING}, {"lease_ms=-1", LCS_DIAG_INVALID_TIMING},
        {"renew_ms=700", LCS_DIAG_INVALID_TIMING}, {"renew_ms=99", LCS_DIAG_INVALID_TIMING}, {"peer_timeout_ms=0", LCS_DIAG_INVALID_TIMING},
        {"lease=1000", LCS_DIAG_INVALID_OPTION}, {"lease_ms", LCS_DIAG_INVALID_OPTION}, {"=5", LCS_DIAG_INVALID_OPTION}};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        const char *argv[] = {"cluster", "set", bad[i].option};
        assert(lcs_resource_config_edit_diagnostic(&c[2], 3, 3, 3, argv, &c[3], err, sizeof(err), &diagnostic) < 0 && diagnostic.code == bad[i].code);
    }
    c[1] = c[0]; c[1].lease_ms++; /* The conversion must not change it. */
    assert(lcs_resource_config_validate_successor(&base, 0, &c[1], 1, err, sizeof(err)) < 0);
    free(c);
}

static void test_typed_validation(void)
{
    load_base();
    lcs_config_t *candidate = malloc(sizeof(*candidate)), *before = malloc(sizeof(*before));
    assert(candidate && before);
    memset(candidate, 0x3b, sizeof(*candidate)); *before = *candidate;
    struct { const char *args[6]; int argc; uint16_t code; const char *field; } cases[] = {
        {{"resource", "create", "new", "vip"}, 4, LCS_DIAG_INVALID_ADDRESS, "address"},
        {{"resource", "create", "new", "vip", "address=192.0.2.1"}, 5, LCS_DIAG_INVALID_ADDRESS, "address"},
        {{"resource", "create", "new", "vip", "address=192.0.2.1/32"}, 5, LCS_DIAG_INVALID_INTERFACE, "interface"},
        {{"resource", "create", "new", "service", "systemd_unit=bad"}, 5, LCS_DIAG_INVALID_SERVICE_UNIT, "systemd_unit"},
        {{"resource", "create", "public", "vip"}, 4, LCS_DIAG_RESOURCE_EXISTS, "type"},
        {{"resource", "update", "public", "depends_on=app"}, 4, LCS_DIAG_DEPENDENCY_CYCLE, "depends_on"},
        {{"resource", "update", "public", "priority=0"}, 4, LCS_DIAG_INVALID_PRIORITY, "priority"},
        {{"resource", "update", "public", "priority=3", "priority=4"}, 5, LCS_DIAG_DUPLICATE_OPTION, "priority"},
        {{"resource", "update", "app", "force_kill=maybe"}, 4, LCS_DIAG_INVALID_OPTION, "force_kill"},
        {{"resource", "update", "public", "force_kill=true"}, 4, LCS_DIAG_INVALID_OPTION, "force_kill"},
        {{"resource", "update", "public", "group=missing"}, 4, LCS_DIAG_UNKNOWN_GROUP, "group"},
        {{"resource", "group", "update", "missing", "mode=strict"}, 5, LCS_DIAG_UNKNOWN_GROUP, ""},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++)
    {
        char error[256]; lcs_diagnostic_t diagnostic = {0};
        assert(lcs_resource_config_edit_diagnostic(&base, 42, 42, cases[i].argc, cases[i].args,
            candidate, error, sizeof(error), &diagnostic) < 0);
        assert(diagnostic.code == cases[i].code && !strcmp(diagnostic.field, cases[i].field));
        assert(!memcmp(candidate, before, sizeof(*candidate)));
        assert(*error); /* Internal logging still has its diagnostic text. */
    }
    char error[256]; lcs_diagnostic_t diagnostic; uint64_t revision;
    assert(lcs_resource_config_decode_diagnostic("{\n", 2, &base, candidate, &revision,
        error, sizeof(error), &diagnostic) < 0);
    assert(diagnostic.code == LCS_DIAG_INVALID_JSON && diagnostic.line);
    free(candidate); free(before);
}

static void test_enable_policy(void)
{
    load_base(); char error[256]; lcs_config_t active, disabled, enabled, restarted;
    const char *off[] = {"resource","disable","public"}, *on[] = {"resource","enable","public"};
    assert(try_edit(&base, 0, 0, 3, off, &disabled, error, sizeof(error)) < 0);
    assert(!lcs_resource_config_assign_identities(&base, 0, &base, &active, error, sizeof(error)));
    assert(!try_edit(&active, 1, 1, 3, off, &disabled, error, sizeof(error)));
    int index = lcs_config_resource_index(&disabled, "public");
    assert(disabled.resources[index].configured_disabled && disabled.resources[index].policy_revision == 2);
    assert(disabled.resources[index].birth_revision == active.resources[index].birth_revision);
    char *document = NULL; size_t length; uint64_t revision;
    assert(!lcs_resource_config_encode(&disabled, 2, &document, &length, error, sizeof(error)));
    assert(strstr(document, "\"enabled\": false"));
    assert(!lcs_resource_config_decode(document, length, &base, &restarted, &revision, error, sizeof(error)));
    assert(revision == 2 && restarted.resources[index].configured_disabled); free(document);
    assert(!try_edit(&disabled, 2, 2, 3, on, &enabled, error, sizeof(error)));
    assert(!enabled.resources[index].configured_disabled && enabled.resources[index].policy_revision == 3);
    assert(enabled.resources[index].birth_revision == active.resources[index].birth_revision);
    assert(!try_edit(&enabled, 3, 3, 3, on, &restarted, error, sizeof(error)));
    assert(restarted.resources[index].policy_revision == 3); /* Repeating policy preserves its identity. */
    assert(!lcs_resource_config_encode(&enabled, 3, &document, &length, error, sizeof(error)));
    assert(!lcs_resource_config_import_diagnostic(&enabled, 3, 3, document, length, &restarted, error, sizeof(error), NULL));
    assert(restarted.resources[index].policy_revision == 3); /* Export/import is not a repeated enable. */
    free(document);
    assert(!lcs_resource_config_encode(&disabled, 2, &document, &length, error, sizeof(error)));
    assert(!lcs_resource_config_import_diagnostic(&enabled, 3, 3, document, length, &restarted, error, sizeof(error), NULL));
    assert(restarted.resources[index].configured_disabled && restarted.resources[index].policy_revision == 4);
    free(document);
    restarted.resources[index].policy_revision = 2;
    assert(lcs_resource_config_validate_successor(&enabled, 3, &restarted, 4, error, sizeof(error)) < 0);
}

static uint32_t priority_of(const lcs_config_t *cfg, const char *name)
{ return cfg->resources[lcs_config_resource_index(cfg, name)].priority; }

static void test_priorities(void)
{
    static lcs_config_t ini, active, next; char err[256]; lcs_diagnostic_t diagnostic; uint64_t revision = 1;
    load_base(); ini = base;
    const char *names[] = {"b", "m", "z"};
    ini.resource_count = 0;
    for (size_t i = 0; i < 3; i++)
    {
        lcs_resource_config_t *r = &ini.resources[ini.resource_count++];
        memset(r, 0, sizeof(*r));
        r->type = LCS_RESOURCE_SERVICE; strcpy(r->name, names[i]); strcpy(r->group_name, "web");
        snprintf(r->systemd_unit, sizeof(r->systemd_unit), "%s.service", names[i]);
    }
    /* Mixed with an explicit priority, conversion keeps the order of 1.1: b=3, m=2, z=1 becomes 3, 2, 9. */
    ini.resources[2].priority_set = true; ini.resources[2].priority = 9;
    assert(!lcs_config_finalize(&ini, err, sizeof(err)));
    assert(!lcs_resource_config_assign_identities(&ini, 0, &ini, &active, err, sizeof(err)));
    assert(priority_of(&active, "b") == 3 && priority_of(&active, "m") == 2 && priority_of(&active, "z") == 9);
    assert(!lcs_resource_config_validate_successor(&ini, 0, &active, 1, err, sizeof(err)));
    /* Without explicit ones, nothing is stored. */
    ini.resources[2].priority_set = false;
    assert(!lcs_config_finalize(&ini, err, sizeof(err)));
    assert(!lcs_resource_config_assign_identities(&ini, 0, &ini, &active, err, sizeof(err)));
    assert(priority_of(&active, "b") == 3 && priority_of(&active, "z") == 1 && !active.resources[0].priority_set);
#define CHANGE(result, ...) do { const char *argv[] = {__VA_ARGS__}; \
    err[0] = 0; int rc = lcs_resource_config_edit_diagnostic(&active, revision, revision, sizeof(argv) / sizeof(*argv), argv, &next, err, sizeof(err), &diagnostic); \
    if (rc != (result)) { fprintf(stderr, "%s %s: %s\n", argv[1], argv[2], err); abort(); } \
    if (!(result)) { active = next; revision++; } } while (0)
    CHANGE(0, "resource", "update", "m", "priority=4");
    CHANGE(0, "resource", "create", "a", "service", "systemd_unit=a.service"); /* Not in the group. */
    CHANGE(0, "resource", "create", "c", "service", "systemd_unit=c.service");
    assert(priority_of(&active, "b") == 2 && priority_of(&active, "z") == 1 && priority_of(&active, "m") == 4);
    CHANGE(0, "resource", "update", "m", "priority=2"); /* The number of b. */
    assert(priority_of(&active, "b") == 3 && priority_of(&active, "z") == 1 && priority_of(&active, "m") == 2);

    /* One address or unit cannot belong to two resources. */
    CHANGE(-1, "resource", "create", "d", "service", "systemd_unit=c.service");
    assert(diagnostic.code == LCS_DIAG_BACKEND_USED && !strcmp(diagnostic.subject, "d") && !strcmp(diagnostic.field, "systemd_unit"));
    CHANGE(0, "resource", "create", "v1", "vip", "address=2001:db8::1/64", "interface=eth0");
    CHANGE(-1, "resource", "create", "v2", "vip", "address=2001:0db8:0::1/128", "interface=eth1");
    assert(diagnostic.code == LCS_DIAG_BACKEND_USED && !strcmp(diagnostic.subject, "v2") && !strcmp(diagnostic.field, "address"));
    CHANGE(0, "resource", "create", "v3", "vip", "address=fe80::1/64", "interface=eth0");
    CHANGE(0, "resource", "create", "v4", "vip", "address=fe80::1/64", "interface=eth1");
    CHANGE(-1, "resource", "update", "v4", "interface=eth0");
    /* A pair which exists already does not prevent other changes. */
    strcpy(active.resources[lcs_config_resource_index(&active, "c")].systemd_unit, "a.service");
    CHANGE(0, "resource", "create", "e", "service", "systemd_unit=e.service");
    CHANGE(-1, "resource", "create", "f", "service", "systemd_unit=a.service");
    CHANGE(0, "resource", "delete", "c");

    /* 1.1 accepted addresses and units which cannot work. New ones are refused. */
    static const char *const addresses[] = {"0.0.0.0/0", "0.0.0.0/32", "10.0.0.1/0", "224.0.0.1/24", "255.255.255.255/32", "10.0.0.1/+24",
        "10.0.0.1/ 24", "10.0.0.1/", "::/0", "::/128", "ff02::1/64", "2001:db8::9/0"};
    for (size_t i = 0; i < sizeof(addresses) / sizeof(*addresses); i++)
    {
        char option[80]; snprintf(option, sizeof(option), "address=%s", addresses[i]);
        CHANGE(-1, "resource", "create", "w", "vip", option, "interface=eth0");
        assert(diagnostic.code == LCS_DIAG_INVALID_ADDRESS && !strcmp(diagnostic.subject, "w") && !strcmp(diagnostic.value, addresses[i]));
    }
    static const char *const units[] = {"x.service.timer", "x@.service", "@.service", "@a.service", ".service", "x.serviceable"};
    for (size_t i = 0; i < sizeof(units) / sizeof(*units); i++)
    {
        char option[80]; snprintf(option, sizeof(option), "systemd_unit=%s", units[i]);
        CHANGE(-1, "resource", "create", "w", "service", option);
        assert(diagnostic.code == LCS_DIAG_INVALID_SERVICE_UNIT && !strcmp(diagnostic.value, units[i]));
    }
    CHANGE(0, "resource", "create", "w", "service", "systemd_unit=x@a.b.service");
    CHANGE(0, "resource", "create", "x", "vip", "address=127.0.0.9/8", "interface=lo");
    /* Existing ones stay, and can be changed otherwise or repaired. */
    strcpy(active.resources[lcs_config_resource_index(&active, "w")].systemd_unit, "x@.service");
    strcpy(active.resources[lcs_config_resource_index(&active, "x")].address, "224.0.0.1/24");
    CHANGE(0, "resource", "update", "w", "pre_start=/bin/true");
    CHANGE(0, "resource", "update", "x", "priority=7");
    CHANGE(-1, "resource", "update", "x", "address=224.0.0.2/24");
    CHANGE(0, "resource", "update", "x", "address=10.0.0.9/24");
#undef CHANGE
}

/* A path may hold any bytes, JSON only valid UTF-8. */
static void test_path_bytes(void)
{
    char err[256], *document, *again; size_t length, again_length; uint64_t revision;
    lcs_config_t *next = malloc(sizeof(*next));
    assert(next);
    load_base();
    EDIT(true, "resource", "update", "public", "pre_start=/opt/caf\xe9/start", "post_stop=/opt/caf\xc3\xa9");
    const lcs_resource_config_t *public = &base.resources[lcs_config_resource_index(&base, "public")];
    assert(!strcmp(public->pre_start, "/opt/caf\xe9/start") && !strcmp(public->post_stop, "/opt/caf\xc3\xa9"));
    /* An unrelated change keeps them. */
    EDIT(true, "resource", "update", "public", "priority=7");
    assert(!lcs_resource_config_encode(&base, 42, &document, &length, err, sizeof(err)));
    assert(strstr(document, "\"hex\": \"2f6f70742f636166e92f7374617274\"") && strstr(document, "\"/opt/caf\\u00E9\""));
    assert(!lcs_resource_config_decode(document, length, &base, next, &revision, err, sizeof(err)));
    assert(!strcmp(next->resources[lcs_config_resource_index(next, "public")].pre_start, "/opt/caf\xe9/start"));
    assert(!lcs_resource_config_encode(next, 42, &again, &again_length, err, sizeof(err)));
    assert(again_length == length && !memcmp(document, again, length));
    free(again);
    json_error_t error; json_t *root = json_loadb(document, length, 0, &error);
    json_t *resource = json_object_get(json_object_get(root, "resources"), "public");
    char longest[2 * LCS_PATH_MAX + 3];
    memset(longest, 'a', sizeof(longest)); memcpy(longest, "2f", 2); longest[sizeof(longest) - 1] = 0;
    const char *const bad[] = {"", "2", "2f0", "2f00", "2fzz", "2f +1", "61", longest};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]) + 3; i++)
    {
        size_t count = sizeof(bad) / sizeof(bad[0]);
        const char *key = i == count + 2 ? "interface" : "pre_start";
        json_t *value = i < count ? json_pack("{s:s}", "hex", bad[i]) : i == count ? json_object() :
            i == count + 1 ? json_pack("{s:s,s:i}", "hex", "2f61", "more", 1) : json_pack("{s:s}", "hex", "6c6f");
        json_t *kept = json_incref(json_object_get(resource, key));
        assert(!json_object_set_new(resource, key, value));
        char *text = json_dumps(root, 0);
        assert(text && lcs_resource_config_decode(text, strlen(text), &base, next, &revision, err, sizeof(err)) == -1);
        free(text); json_object_set_new(resource, key, kept);
    }
    EDIT(false, "resource", "update", "public", "pre_start=caf\xe9");
    EDIT(false, "resource", "update", "public", "interface=caf\xe9");
    json_decref(root); free(document);
    free(next);
}

int main(void)
{
    test_priorities();
    load_base();
    char *text = NULL, *again = NULL, err[256];
    size_t len = 0, again_len = 0;
    assert(lcs_resource_config_encode(&base, 42, &text, &len, err, sizeof(err)) == 0);
    lcs_config_t candidate;
    uint64_t revision = 0;
    assert(lcs_resource_config_decode(text, len, &base, &candidate,
                                      &revision, err, sizeof(err)) == 0);
    assert(revision == 42);
    assert(lcs_config_voting_fingerprint(&base) == lcs_config_voting_fingerprint(&candidate));
    assert(lcs_config_full_fingerprint(&base) == lcs_config_full_fingerprint(&candidate));
    assert(strcmp(candidate.resources[1].pre_start, "/bin/true") == 0);
    assert(strcmp(candidate.resources[1].post_stop, "/usr/bin/echo") == 0);
    assert(lcs_resource_config_encode(&candidate, revision, &again,
                                      &again_len, err, sizeof(err)) == 0);
    assert(len == again_len && memcmp(text, again, len) == 0);
    free(again);
    /* Sorted definitions and dependency names must not depend on input order. */
    json_t *root = snapshot();
    json_t *resources = json_object_get(root, "resources");
    assert(json_object_set_new(resources, "another", json_pack("{s:s,s:s}",
        "type", "vip", "address", "192.0.2.11/24")) == 0);
    assert(json_object_set_new(json_object_get(resources, "another"),
                               "interface", json_string("eth0")) == 0);
    json_t *app = json_object_get(resources, "app");
    assert(json_object_set_new(app, "depends_on", json_pack("[s,s]", "public", "another")) == 0);
    char *first = json_dumps(root, JSON_COMPACT);
    assert(lcs_resource_config_decode(first, strlen(first), &base, &candidate,
                                      &revision, err, sizeof(err)) == 0);
    assert(lcs_resource_config_encode(&candidate, revision, &again,
                                      &again_len, err, sizeof(err)) == 0);
    assert(json_object_set_new(app, "depends_on", json_pack("[s,s]", "another", "public")) == 0);
    char *second = json_dumps(root, JSON_COMPACT), *canonical = NULL;
    size_t canonical_len;
    assert(lcs_resource_config_decode(second, strlen(second), &base, &candidate,
                                      &revision, err, sizeof(err)) == 0);
    assert(lcs_resource_config_encode(&candidate, revision, &canonical,
                                      &canonical_len, err, sizeof(err)) == 0);
    assert(canonical_len == again_len && strcmp(canonical, again) == 0);
    free(first); free(second); free(again); free(canonical); json_decref(root);

    const char *bad[] = { "", "null", "[]", "{}", "{}{}",
        "{\"revision\":1,\"revision\":2}", "{\"schema_version\":1.0}", "{]" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        rejected_text(bad[i], strlen(bad[i]));
    rejected_text(text, LCS_RESOURCE_DOCUMENT_MAX + 1); /* Reject before reading. */
    free(text);
    const char *top_fields[] = {"schema_version", "revision", "cluster", "groups", "resources"};
    for (size_t i = 0; i < sizeof(top_fields) / sizeof(top_fields[0]); i++)
    {
        root = snapshot();
        assert(json_object_del(root, top_fields[i]) == 0);
        rejected(root);
    }
    root = snapshot(); json_object_set_new(root, "cluster", json_string("other")); rejected(root);
    root = snapshot(); json_object_set_new(root, "schema_version", json_integer(2)); rejected(root);
    root = snapshot(); json_object_set_new(root, "revision", json_integer(-1)); rejected(root);
    root = snapshot(); json_object_set_new(root, "future", json_true()); rejected(root);
    root = snapshot(); json_object_set_new(root, "cluster", json_stringn("test\0x", 6)); rejected(root);

    const char *fields[] = {"unknown", "priority", "depends_on", "systemd_unit", "pre_start"};
    json_t *values[] = {json_string("x"), json_integer(0), json_pack("[s,s]", "public", "public"),
                        json_string("bad.timer"), json_string("relative/path")};
    for (size_t i = 0; i < 5; i++)
    {
        root = snapshot();
        app = json_object_get(json_object_get(root, "resources"), "app");
        assert(json_object_set_new(app, fields[i], values[i]) == 0);
        rejected(root);
    }
    root = snapshot();
    app = json_object_get(json_object_get(root, "resources"), "app");
    json_object_set_new(app, "depends_on", json_pack("[s]", "app")); rejected(root);
    root = snapshot();
    app = json_object_get(json_object_get(root, "resources"), "app");
    json_object_set_new(app, "depends_on", json_pack("[s]", "missing")); rejected(root);
    root = snapshot();
    json_object_set_new(json_object_get(root, "groups"), "web",
                        json_pack("{s:s,s:s}", "type", "spread", "mode", "strict")); rejected(root);

    /* Empty snapshots are valid; base daemon settings never come from JSON. */
    root = snapshot();
    json_object_set_new(root, "resources", json_object());
    json_object_set_new(root, "groups", json_object());
    first = json_dumps(root, JSON_COMPACT);
    assert(lcs_resource_config_decode(first, strlen(first), &base, &candidate,
                                      &revision, err, sizeof(err)) == 0);
    assert(!candidate.resource_count && !candidate.group_count);
    assert(candidate.port == base.port && candidate.node_count == base.node_count);
    free(first); json_decref(root);
    EDIT(true, "resource", "create", "extra", "vip", "address=192.0.2.30/24", "interface=eth0");
    assert(lcs_config_resource_index(&base, "extra") >= 0);
    EDIT(false, "resource", "create", "extra", "vip", "address=192.0.2.30/24", "interface=eth0");
    EDIT(false, "resource", "create", "bad", "service", "systemd_unit=bad.timer");
    EDIT(false, "resource", "update", "public", "interface=");
    EDIT(false, "resource", "update", "public", "type=service");
    EDIT(false, "resource", "update", "public", "priority=4294967296");
    EDIT(false, "resource", "update", "public", "priority=18446744073709551616");
    EDIT(false, "resource", "update", "public", "priority=1.0");
    EDIT(false, "resource", "update", "public", "priority=1", "priority=2");
    EDIT(false, "resource", "update", "app", "depends_on=public,public");
    EDIT(false, "resource", "update", "app", "depends_on=public,");
    EDIT(false, "resource", "delete", "public"); /* Still a dependency. */
    EDIT(true, "resource", "update", "public", "home_node=", "pre_start=/usr/bin/true");
    assert(!*base.resources[lcs_config_resource_index(&base, "public")].home_node_name);
    EDIT(true, "resource", "group", "add", "spread", "public");
    EDIT(true, "resource", "group", "update", "spread", "type=anti-affinity", "mode=strict");
    int group_index = lcs_config_group_index(&base, "spread");
    assert(base.groups[group_index].type == LCS_GROUP_ANTI_AFFINITY);
    assert(base.groups[group_index].mode == LCS_GROUP_MODE_STRICT);
    EDIT(false, "resource", "group", "update", "spread", "mode=unknown");
    EDIT(false, "resource", "group", "add", "spread", "missing");
    EDIT(false, "resource", "group", "remove", "spread", "app");
    EDIT(true, "resource", "group", "remove", "spread", "public");
    assert(lcs_config_group_index(&base, "spread") == -1);
    EDIT(true, "resource", "group", "create", "empty", "type=anti-affinity");
    EDIT(true, "resource", "group", "delete", "empty");
    EDIT(true, "resource", "group", "remove", "web");
    assert(lcs_config_resource_index(&base, "app") >= 0);
    assert(!*base.resources[lcs_config_resource_index(&base, "app")].group_name);
    EDIT(true, "resource", "update", "app", "depends_on=");
    EDIT(true, "resource", "delete", "public");
    EDIT(true, "resource", "remove", "app");
    assert(lcs_config_resource_index(&base, "app") == -1);
    const char *const remove_extra[] = {"resource", "delete", "extra"};
    assert(try_edit(&base, 42, 41, 3, remove_extra, &candidate, err, sizeof(err)) == -1);
    assert(strstr(err, "revision conflict"));
    assert(try_edit(&base, LCS_RESOURCE_REVISION_MAX,
        LCS_RESOURCE_REVISION_MAX, 3, remove_extra, &candidate, err, sizeof(err)) == -1);
    assert(strstr(err, "exhausted"));
    test_path_bytes();
    test_enable_policy();
    test_cluster_timing();
    test_typed_validation();
    test_incarnations();
    test_cluster_uuid();
    test_import();
    puts("resource JSON unit tests passed");
    return 0;
}
