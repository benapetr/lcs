// SPDX-License-Identifier: GPL-3.0-or-later
/* Numbered hosts in the agreed definitions, and the saved cluster identity. */
#include "../../src/cluster_record.h"
#include "../../src/config_agreement.h"
#include "../../src/config_stops.h"
#include "../../src/resource_config.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static char error[256];
static lcs_diagnostic_t diagnostic;

static void edit(const lcs_config_t *base, uint64_t revision, lcs_config_t *next, int code, int argc, const char *const *argv)
{
    int result = lcs_resource_config_edit_diagnostic(base, revision, revision, argc, argv, next, error, sizeof(error), &diagnostic);
    if (code) assert(result && diagnostic.code == code);
    else assert(!result);
}
#define EDIT(base, revision, next, code, ...) do { const char *const a[] = {__VA_ARGS__}; \
    edit(base, revision, next, code, (int)(sizeof(a) / sizeof(a[0])), a); } while (0)

/* What every member does with a decision. */
static void reload(lcs_config_t *cfg, uint64_t revision, const lcs_config_t *base)
{
    char *document; size_t length; uint64_t decoded;
    assert(!lcs_resource_config_encode(cfg, revision, &document, &length, error, sizeof(error)));
    assert(!lcs_resource_config_decode(document, length, base, cfg, &decoded, error, sizeof(error)) && decoded == revision);
    free(document);
}

static void ini(lcs_config_t *cfg)
{
    lcs_config_init_defaults(cfg);
    strcpy(cfg->cluster_name, "demo"); strcpy(cfg->self_name, "b");
    const char *names[] = {"c", "a", "b"};
    for (size_t i = 0; i < 3; i++)
    {
        lcs_node_config_t *node = &cfg->nodes[cfg->node_count++];
        strcpy(node->name, names[i]); node->role = LCS_NODE_FULL; node->port = 3322; node->local = true;
    }
    strcpy(cfg->nodes[0].address, "192.0.2.3"); cfg->nodes[0].address_set = true;
    strcpy(cfg->resources[0].name, "vip"); cfg->resources[0].type = LCS_RESOURCE_VIP;
    strcpy(cfg->resources[0].address, "198.51.100.1/24"); strcpy(cfg->resources[0].interface, "eth0");
    strcpy(cfg->resources[0].home_node_name, "c"); cfg->resource_count = 1;
    assert(!lcs_config_finalize(cfg, error, sizeof(error)));
}

static void test_changes(void)
{
    static lcs_config_t base, one, two, three, four, bad;
    ini(&base);
    assert(!lcs_config_agreement_bind_genesis(&base) && base.genesis.members == 7);
    char identity[65], again[65];
    assert(!lcs_config_agreement_membership(&base, identity));
    EDIT(&base, 0, &bad, LCS_DIAG_NOT_ACTIVATED, "host", "remove", "a");
    assert(!lcs_resource_config_assign_identities(&base, 0, &base, &one, error, sizeof(error)));
    assert(one.nodes[0].id == 1 && !strcmp(one.nodes[2].name, "c") && one.nodes[2].id == 3 && one.next_host_id == 4);
    assert(!strcmp(one.nodes[2].shared_address, "192.0.2.3") && !*one.nodes[0].shared_address);

    EDIT(&one, 1, &two, 0, "host", "add", "d", "address=d.example", "port=4000");
    reload(&two, 2, &one);
    assert(two.node_count == 4 && two.nodes[3].id == 4 && two.nodes[3].port == 4000 && two.next_host_id == 5);
    assert(two.nodes[3].role == LCS_NODE_JOINING && lcs_config_member_role(&two.nodes[3]) == LCS_NODE_FULL);
    assert(lcs_config_host_count(&two) == 4 && lcs_config_quorum(&two) == 2 && !lcs_config_host_votes(&two, 3));
    assert(!lcs_resource_config_voter_changes(&one, &two));
    EDIT(&two, 2, &bad, LCS_DIAG_HOST_EXISTS, "host", "add", "d");
    EDIT(&two, 2, &bad, LCS_DIAG_INVALID_OPTION, "host", "add", "e", "port=0");
    EDIT(&two, 2, &bad, LCS_DIAG_INVALID_OPTION, "host", "add", "e", "id=9");
    EDIT(&two, 2, &bad, LCS_DIAG_UNKNOWN_NODE, "host", "remove", "e");
    EDIT(&two, 2, &bad, LCS_DIAG_HOST_EXISTS, "host", "ready", "a");
    EDIT(&two, 2, &bad, LCS_DIAG_FULL_MEMBER_REQUIRED, "resource", "update", "vip", "home_node=d");

    EDIT(&two, 2, &three, 0, "host", "ready", "d");
    reload(&three, 3, &two);
    assert(three.nodes[3].role == LCS_NODE_FULL && lcs_config_quorum(&three) == 3);
    assert(lcs_resource_config_voter_changes(&two, &three) == 1);

    /* Removal frees the slot, not the number, and drops references. */
    EDIT(&three, 3, &four, 0, "host", "remove", "c");
    reload(&four, 4, &three);
    assert(four.node_count == 4 && !lcs_config_host_present(&four, 2) && lcs_config_host_by_id(&four, 3) < 0);
    assert(four.resources[0].home_node_idx == -1 && lcs_config_host_count(&four) == 3 && lcs_config_quorum(&four) == 2);
    EDIT(&four, 4, &bad, 0, "host", "add", "c");
    assert(bad.nodes[4].id == 5 && !strcmp(bad.nodes[4].name, "c"));
    EDIT(&four, 4, &bad, LCS_DIAG_ONE_HOST, "host", "remove", "a", "b");
    EDIT(&four, 4, &bad, 0, "host", "force-remove", "a", "b");
    assert(lcs_resource_config_voter_changes(&four, &bad) == 2 && lcs_config_quorum(&bad) == 1);
    EDIT(&four, 4, &bad, LCS_DIAG_LAST_HOST, "host", "force-remove", "a", "b", "d");

    /* The frozen baseline still names the removed host. */
    static lcs_config_t old; old = base; old.nodes[0].local = false;
    lcs_resource_config_adopt_cluster(&base, &four, 4);
    char *document; size_t length; uint64_t revision;
    assert(!lcs_resource_config_encode(&old, 0, &document, &length, error, sizeof(error)));
    assert(!lcs_resource_config_decode(document, length, &base, &bad, &revision, error, sizeof(error)));
    assert(bad.resources[0].home_node_idx == -1);
    free(document);
    /* The identity stays, whatever the list is. */
    assert(!lcs_config_agreement_membership(&base, again) && !strcmp(identity, again));
    /* Position follows the number, not the name. */
    base.self_id = 2; assert(lcs_config_self_index(&base) == 1);
    base.self_id = 3; assert(lcs_config_self_index(&base) < 0);

    /* Import cannot change hosts. */
    assert(!lcs_resource_config_encode(&one, 1, &document, &length, error, sizeof(error)));
    assert(!lcs_resource_config_import_diagnostic(&three, 3, 3, document, length, &bad, error, sizeof(error), &diagnostic));
    assert(bad.node_count == 4 && bad.nodes[3].id == 4 && bad.resources[0].home_node_idx == 2);
    free(document);
}

static void test_successor_rules(void)
{
    static lcs_config_t base, one, two, forged;
    ini(&base);
    assert(!lcs_resource_config_assign_identities(&base, 0, &base, &one, error, sizeof(error)));
    EDIT(&one, 1, &two, 0, "host", "add", "d");
    assert(!lcs_resource_config_validate_successor(&one, 1, &two, 2, error, sizeof(error)));
#define REJECTED(change) do { forged = two; change; assert(lcs_resource_config_validate_successor(&one, 1, &forged, 2, error, sizeof(error))); } while (0)
    REJECTED(forged.nodes[3].role = LCS_NODE_FULL);
    REJECTED(forged.nodes[3].id = 3);
    REJECTED(forged.next_host_id = 3);
    REJECTED(strcpy(forged.nodes[0].name, "x"));
    REJECTED(forged.nodes[0].role = LCS_NODE_QUORUM_ONLY);
    REJECTED((forged.nodes[0].role = LCS_NODE_JOINING, forged.nodes[0].joining_role = LCS_NODE_FULL));
    REJECTED(strcpy(forged.nodes[0].shared_address, "192.0.2.99"));
    REJECTED((forged.nodes[4] = forged.nodes[0], memset(&forged.nodes[0], 0, sizeof(forged.nodes[0])), forged.node_count = 5));
}

static void test_limit(void)
{
    static lcs_config_t base, current, next;
    ini(&base);
    assert(!lcs_resource_config_assign_identities(&base, 0, &base, &current, error, sizeof(error)));
    uint64_t revision = 1;
    for (unsigned i = 4; i <= LCS_MAX_NODES; i++, revision++)
    {
        char name[16]; snprintf(name, sizeof(name), "h%u", i);
        EDIT(&current, revision, &next, 0, "host", "add", name); current = next;
    }
    EDIT(&current, revision, &next, LCS_DIAG_HOST_LIMIT, "host", "add", "more");
    EDIT(&current, revision, &next, 0, "host", "remove", "h9"); current = next; revision++;
    EDIT(&current, revision, &next, 0, "host", "add", "more");
    assert(next.nodes[8].id == 33 && !strcmp(next.nodes[8].name, "more") && next.node_count == 32);
}

static void test_promotion_waits(void)
{
    static lcs_config_t base, one, two, three; bool verified;
    ini(&base);
    assert(!lcs_resource_config_assign_identities(&base, 0, &base, &one, error, sizeof(error)));
    EDIT(&one, 1, &two, 0, "host", "add", "d");
    EDIT(&two, 2, &three, 0, "host", "ready", "d");
    lcs_config_stops_t stops = {0};
    lcs_config_stops_claim(&stops, 3);
    lcs_config_claims_t claim = {.stopped = 3};
    lcs_config_stops_observe(&stops, 1, &claim); lcs_config_stops_observe(&stops, 2, &claim);
    lcs_config_stops_process(&stops, &two, 0xe, 1000);
    assert(lcs_config_stops_check(&stops, &two, NULL, 0, 3, 1000, &verified, error, sizeof(error)));
    assert(!lcs_config_stops_check(&stops, &two, &three, 0, 3, 1000, &verified, error, sizeof(error)));
    lcs_config_stops_observe(&stops, 3, &claim);
    assert(lcs_config_stops_check(&stops, &two, &three, 0, 3, 1000, &verified, error, sizeof(error)) && verified);
    lcs_config_stops_forget(&stops, 3);
    assert(!lcs_config_stops_check(&stops, &two, &three, 0, 3, 1000, &verified, error, sizeof(error)));
    lcs_config_stops_process(&stops, &two, 0x6, 1000); /* An absent one cannot hold up the others. */
    assert(lcs_config_stops_check(&stops, &two, &three, 0, 3, 1000, &verified, error, sizeof(error)));
}

static void test_record(void)
{
    static lcs_config_t base, bare, loaded; char member[LCS_NAME_MAX + 1];
    ini(&base); base.lease_ms = 7000;
    assert(!lcs_config_agreement_bind_genesis(&base));
    char *text = lcs_cluster_record_encode(&base, "b", 2); assert(text);
    lcs_config_init_defaults(&bare); strcpy(bare.cluster_name, "demo");
    loaded = bare;
    assert(!lcs_cluster_record_decode(text, strlen(text), &loaded, member, error, sizeof(error)));
    assert(!strcmp(member, "b") && loaded.self_id == 2 && loaded.lease_ms == 7000 && loaded.node_count == 3);
    assert(!memcmp(&loaded.genesis, &base.genesis, sizeof(base.genesis)) && !strcmp(loaded.nodes[2].address, "192.0.2.3"));
    /* This node's own file may reach an original member at another address. */
    loaded = base; strcpy(loaded.nodes[2].address, "203.0.113.3");
    assert(!lcs_cluster_record_decode(text, strlen(text), &loaded, member, error, sizeof(error)));
    assert(!strcmp(loaded.nodes[2].address, "203.0.113.3"));
    for (size_t i = 0; i < strlen(text); i += 7)
    {
        loaded = bare;
        assert(lcs_cluster_record_decode(text, i, &loaded, member, error, sizeof(error)));
        assert(!loaded.node_count && !loaded.self_id);
    }
    char *digit = strstr(text, "\"lease_ms\": 7000"); assert(digit); digit[12] = '8';
    assert(lcs_cluster_record_decode(text, strlen(text), &loaded, member, error, sizeof(error)));
    digit[12] = '7'; strcpy(bare.cluster_name, "other"); loaded = bare;
    assert(lcs_cluster_record_decode(text, strlen(text), &loaded, member, error, sizeof(error)) && strstr(error, "belongs to cluster 'demo'"));
    free(text);
    /* A cluster of 1.1 may have renew_ms = 0. */
    ini(&base); base.renew_ms = 0;
    assert(!lcs_config_agreement_bind_genesis(&base));
    text = lcs_cluster_record_encode(&base, "b", 2); assert(text);
    lcs_config_init_defaults(&loaded); strcpy(loaded.cluster_name, "demo");
    assert(!lcs_cluster_record_decode(text, strlen(text), &loaded, member, error, sizeof(error)) && !loaded.renew_ms);
    free(text);
}

int main(void)
{
    test_changes();
    test_successor_rules();
    test_limit();
    test_promotion_waits();
    test_record();
    puts("ok hosts");
    return 0;
}
