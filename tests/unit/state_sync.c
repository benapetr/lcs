// SPDX-License-Identifier: GPL-3.0-or-later

#include "cluster.h"
#include "resources.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

daemon_state_t g_state;
static uint64_t fake_now_ms = 1000;
static int stop_backend_result;
static int stop_failed_count;

typedef struct
{
    uint16_t id;
    uint16_t owner;
    uint64_t owner_instance_id;
    uint8_t state;
    uint64_t epoch;
    uint64_t lease_id;
    uint64_t remaining_ms;
    uint64_t failover_count;
    uint64_t home_generation;
    uint8_t home_blocked;
    uint64_t disabled_generation;
    uint8_t disabled;
    const char *reason;
} test_state_entry_t;

uint64_t lcs_now_ms(void)
{
    return fake_now_ms;
}

int resources_begin_state_replacement(int resource_idx, int owner_node,
                                      uint64_t owner_instance_id,
                                      lcs_resource_state_t state,
                                      uint64_t epoch, uint64_t lease_id,
                                      uint64_t deadline_ms,
                                      const char *reason, int epoll_fd)
{
    (void)owner_node;
    (void)owner_instance_id;
    (void)state;
    (void)lease_id;
    (void)deadline_ms;
    (void)reason;
    (void)epoll_fd;
    if (stop_backend_result != 0)
    {
        resources_enter_stop_failed_state(resource_idx, epoch + 1,
                                          "local resource stop failed while applying state sync",
                                          epoll_fd);
        return -1;
    }
    return 0;
}

bool resources_preserve_startup_cleanup_failure(int resource_idx,
                                                uint64_t incoming_epoch)
{
    (void)resource_idx;
    (void)incoming_epoch;
    return false;
}

void resources_enter_stop_failed_state(int resource_idx, uint64_t epoch,
                                       const char *reason, int epoll_fd)
{
    (void)epoll_fd;
    stop_failed_count++;
    g_state.resources[resource_idx].state = LCS_RES_STOP_FAILED;
    g_state.resources[resource_idx].epoch = epoch;
    snprintf(g_state.resources[resource_idx].conflict_reason,
             sizeof(g_state.resources[resource_idx].conflict_reason), "%s",
             reason);
}

void lcs_log_debug3(const char *fmt, ...)
{
    (void)fmt;
}

void lcs_log_warn(const char *fmt, ...)
{
    (void)fmt;
}

static test_state_entry_t active_entry(uint16_t id, uint16_t owner,
                                       uint64_t owner_instance_id,
                                       uint64_t epoch, uint64_t lease_id,
                                       uint64_t remaining_ms)
{
    test_state_entry_t entry;
    memset(&entry, 0, sizeof(entry));
    entry.id = id;
    entry.owner = owner;
    entry.owner_instance_id = owner_instance_id;
    entry.state = LCS_RES_ACTIVE;
    entry.epoch = epoch;
    entry.lease_id = lease_id;
    entry.remaining_ms = remaining_ms;
    entry.reason = "";
    return entry;
}

static void encode_entry(lcs_buf_writer_t *w, const test_state_entry_t *entry)
{
    assert(lcs_buf_put_u16(w, entry->id) == 0);
    assert(lcs_buf_put_u16(w, entry->owner) == 0);
    assert(lcs_buf_put_u64(w, entry->owner_instance_id) == 0);
    assert(lcs_buf_put_u8(w, entry->state) == 0);
    assert(lcs_buf_put_u64(w, entry->epoch) == 0);
    assert(lcs_buf_put_u64(w, entry->lease_id) == 0);
    assert(lcs_buf_put_u64(w, entry->remaining_ms) == 0);
    assert(lcs_buf_put_u64(w, entry->failover_count) == 0);
    assert(lcs_buf_put_u64(w, entry->home_generation) == 0);
    assert(lcs_buf_put_u8(w, entry->home_blocked) == 0);
    assert(lcs_buf_put_u64(w, entry->disabled_generation) == 0);
    assert(lcs_buf_put_u8(w, entry->disabled) == 0);
    assert(lcs_buf_put_fixed_string(w, entry->reason ? entry->reason : "",
                                    LCS_REASON_MAX + 1) == 0);
}

static size_t encode_state(unsigned char *payload,
                           const test_state_entry_t *entries, size_t count)
{
    lcs_buf_writer_t w;
    lcs_buf_writer_init(&w, payload, LCS_MAX_FRAME);
    assert(lcs_buf_put_u64(&w, 202) == 0);
    assert(lcs_buf_put_u16(&w, (uint16_t)count) == 0);
    for (size_t i = 0; i < count; i++)
        encode_entry(&w, &entries[i]);
    return w.len;
}

static void assert_rejected_unchanged(unsigned char *payload, size_t len)
{
    resource_runtime_t before[LCS_MAX_RESOURCES];
    memcpy(before, g_state.resources, sizeof(before));
    assert(cluster_apply_state(payload, len, 2) != 0);
    assert(memcmp(before, g_state.resources, sizeof(before)) == 0);
}

static void initialize_state(size_t resource_count)
{
    memset(&g_state, 0, sizeof(g_state));
    stop_backend_result = 0;
    stop_failed_count = 0;
    g_state.self_index = 0;
    g_state.instance_id = 100;
    g_state.cfg.node_count = 3;
    g_state.cfg.nodes[0].role = LCS_NODE_FULL;
    g_state.cfg.nodes[1].role = LCS_NODE_FULL;
    g_state.cfg.nodes[2].role = LCS_NODE_FULL;
    g_state.cfg.resource_count = resource_count;
    g_state.cfg.lease_ms = 5000;
    g_state.peers[2].instance_id = 202;
    for (size_t i = 0; i < resource_count; i++)
    {
        g_state.resources[i].owner_node = -1;
        g_state.resources[i].state = LCS_RES_STOPPED;
    }
}

static void test_valid_merge_rules(void)
{
    initialize_state(1);
    resource_runtime_t *res = &g_state.resources[0];
    res->owner_node = 1;
    res->owner_instance_id = 101;
    res->state = LCS_RES_ACTIVE;
    res->epoch = 5;
    res->lease_id = 55;
    res->lease_deadline_ms = fake_now_ms + 1000;

    unsigned char payload[LCS_MAX_FRAME];
    test_state_entry_t entry = active_entry(0, 1, 101, 5, 55, 5000);
    size_t len = encode_state(payload, &entry, 1);
    assert(cluster_apply_state(payload, len, 2) == 0);
    assert(res->lease_deadline_ms == 2000);

    entry = active_entry(0, 2, 202, 6, 66, 5000);
    len = encode_state(payload, &entry, 1);
    assert(cluster_apply_state(payload, len, 2) == 0);
    assert(res->lease_deadline_ms == fake_now_ms + g_state.cfg.lease_ms);
    uint64_t initialized_deadline = res->lease_deadline_ms;

    fake_now_ms += 100;
    len = encode_state(payload, &entry, 1);
    assert(cluster_apply_state(payload, len, 2) == 0);
    assert(res->lease_deadline_ms == initialized_deadline);

    res->owner_node = g_state.self_index;
    res->owner_instance_id = g_state.instance_id;
    res->epoch = 7;
    res->lease_id = 77;
    res->lease_deadline_ms = 9000;
    entry = active_entry(0, 2, 202, 8, 88, 5000);
    len = encode_state(payload, &entry, 1);
    assert(cluster_apply_state(payload, len, 2) == 0);
    assert(res->owner_node == g_state.self_index);
    assert(res->epoch == 7);
    assert(res->lease_deadline_ms == 9000);
}

static void test_repeated_sync_cannot_ratchet_deadline_or_grant(void)
{
    initialize_state(1);
    resource_runtime_t *res = &g_state.resources[0];
    res->owner_node = 1;
    res->owner_instance_id = 101;
    res->state = LCS_RES_ACTIVE;
    res->epoch = 5;
    res->lease_id = 55;
    res->lease_deadline_ms = fake_now_ms + 3000;

    lease_grant_t *grant = &g_state.lease_grants[0];
    grant->active = true;
    grant->owner_node = 1;
    grant->owner_instance_id = 101;
    grant->epoch = 5;
    grant->lease_id = 55;
    grant->deadline_ms = fake_now_ms + 2500;
    grant->promised_epoch = 5;
    lease_grant_t original_grant = *grant;
    uint64_t original_observed_deadline = res->lease_deadline_ms;

    unsigned char payload[LCS_MAX_FRAME];
    test_state_entry_t entry = active_entry(0, 1, 101, 5, 55, 5000);
    for (int round = 0; round < 20; round++)
    {
        fake_now_ms += 50;
        size_t len = encode_state(payload, &entry, 1);
        assert(cluster_apply_state(payload, len, 2) == 0);
        assert(res->lease_deadline_ms == original_observed_deadline);
        assert(memcmp(grant, &original_grant, sizeof(*grant)) == 0);
    }
}

static void test_echoed_starting_state_cannot_regress_local_owner(void)
{
    initialize_state(1);
    resource_runtime_t *res = &g_state.resources[0];
    res->owner_node = g_state.self_index;
    res->owner_instance_id = g_state.instance_id;
    res->state = LCS_RES_ACTIVE;
    res->epoch = 5;
    res->lease_id = 55;
    res->lease_deadline_ms = fake_now_ms + 3000;

    test_state_entry_t entry = active_entry(0, (uint16_t)g_state.self_index,
                                            g_state.instance_id, 5, 55, 1000);
    entry.state = LCS_RES_STARTING;
    unsigned char payload[LCS_MAX_FRAME];
    size_t len = encode_state(payload, &entry, 1);
    assert(cluster_apply_state(payload, len, 2) == 0);
    assert(res->state == LCS_RES_ACTIVE);
    assert(res->lease_deadline_ms == fake_now_ms + 3000);
}

static void test_state_apply_stop_failure_preserves_local_owner(void)
{
    initialize_state(1);
    resource_runtime_t *res = &g_state.resources[0];
    res->owner_node = g_state.self_index;
    res->owner_instance_id = g_state.instance_id;
    res->state = LCS_RES_ACTIVE;
    res->epoch = 5;
    res->lease_id = 55;
    res->lease_deadline_ms = fake_now_ms + 3000;

    test_state_entry_t entry = active_entry(0, UINT16_MAX, 0, 6, 0, 0);
    entry.state = LCS_RES_CONFLICT;
    entry.reason = "peer reports conflict";
    unsigned char payload[LCS_MAX_FRAME];
    size_t len = encode_state(payload, &entry, 1);
    stop_backend_result = -1;
    assert(cluster_apply_state(payload, len, 2) == 0);

    assert(stop_failed_count == 1);
    assert(res->state == LCS_RES_STOP_FAILED);
    assert(res->owner_node == g_state.self_index);
    assert(res->owner_instance_id == g_state.instance_id);
    assert(res->lease_id == 55);
    assert(strstr(res->conflict_reason, "stop failed") != NULL);
}

static void test_invalid_entries_are_atomic(void)
{
    initialize_state(1);
    resource_runtime_t *res = &g_state.resources[0];
    res->owner_node = 1;
    res->owner_instance_id = 101;
    res->state = LCS_RES_ACTIVE;
    res->epoch = 5;
    res->lease_id = 55;
    res->lease_deadline_ms = 2000;

    unsigned char payload[LCS_MAX_FRAME];
    test_state_entry_t entry = active_entry(0, 3, 303, 6, 66, 1000);
    size_t len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len);

    g_state.cfg.nodes[2].role = LCS_NODE_QUORUM_ONLY;
    entry = active_entry(0, 2, 202, 6, 66, 1000);
    len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len);
    g_state.cfg.nodes[2].role = LCS_NODE_FULL;

    entry = active_entry(0, 1, 101, 6, 66, 1000);
    entry.state = 99;
    len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len);

    entry = active_entry(0, 1, 101, 6, 66, 1000);
    entry.home_blocked = 2;
    len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len);

    entry = active_entry(0, 1, 101, 6, 66, 5001);
    len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len);

    entry = active_entry(0, UINT16_MAX, 0, 6, 66, 1000);
    len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len);

    entry = active_entry(1, 1, 101, 6, 66, 1000);
    len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len);

    entry = active_entry(0, 1, 101, 6, 66, 0);
    entry.state = LCS_RES_STOPPED;
    len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len);

    entry = active_entry(0, UINT16_MAX, 101, 6, 0, 0);
    entry.state = LCS_RES_STOP_FAILED;
    len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len);

    entry = active_entry(0, 1, 101, 6, 66, 1000);
    len = encode_state(payload, &entry, 1);
    payload[len++] = 0xaa;
    assert_rejected_unchanged(payload, len);

    assert_rejected_unchanged(payload, len - 10);
}

static void test_duplicate_id_does_not_partially_apply(void)
{
    initialize_state(2);
    g_state.resources[0].epoch = 5;
    g_state.resources[0].home_generation = 3;
    g_state.resources[1].epoch = 7;

    test_state_entry_t entries[2];
    entries[0] = active_entry(0, 1, 101, 9, 99, 1000);
    entries[0].home_generation = 20;
    entries[0].home_blocked = 1;
    entries[1] = active_entry(0, 2, 202, 10, 100, 1000);

    unsigned char payload[LCS_MAX_FRAME];
    size_t len = encode_state(payload, entries, 2);
    assert_rejected_unchanged(payload, len);
    assert(g_state.resources[0].epoch == 5);
    assert(g_state.resources[0].home_generation == 3);
}

static void test_per_node_start_failure(void)
{
    initialize_state(1);
    test_state_entry_t entry = active_entry(0, UINT16_MAX, 0, 5, 0, 0);
    entry.state = LCS_RES_START_FAILED;
    unsigned char payload[LCS_MAX_FRAME];
    size_t len = encode_state(payload, &entry, 1);
    assert_rejected_unchanged(payload, len); /* Released/INI state semantics unchanged. */
    g_state.resource_generation_enabled = true;
    assert(cluster_apply_state(payload, len, 2) == 0);
    assert(g_state.peers[2].start_failed_mask == 1);
    assert(!g_state.resources[0].start_failed); /* Never poison another node's latch. */
    assert(g_state.resources[0].owner_node < 0 && !g_state.resources[0].lease_id);
    entry.state = LCS_RES_STOPPED;
    len = encode_state(payload, &entry, 1);
    assert(cluster_apply_state(payload, len, 2) == 0);
    assert(!g_state.peers[2].start_failed_mask);
}

static void test_third_host_cannot_turn_state_back(void)
{
    initialize_state(1);
    g_state.peers[1].instance_id = 101;
    unsigned char payload[LCS_MAX_FRAME];
    test_state_entry_t entry = active_entry(0, 2, 202, 10, 100, 1000);
    /* The source of all these messages is host 2 or host 1; host 2 is the owner. */
#define APPLY(from, value, expected) do { entry.state = (value); \
    size_t len = encode_state(payload, &entry, 1); \
    if ((from) == 1) memcpy(payload, (unsigned char[]){0, 0, 0, 0, 0, 0, 0, 101}, 8); \
    assert(cluster_apply_state(payload, len, (from)) == 0); \
    assert(g_state.resources[0].state == (expected)); } while (0)
    APPLY(2, LCS_RES_STARTING, LCS_RES_STARTING);
    APPLY(2, LCS_RES_ACTIVE, LCS_RES_ACTIVE);
    APPLY(1, LCS_RES_STARTING, LCS_RES_ACTIVE); /* Late news. */
    APPLY(1, LCS_RES_STOPPING, LCS_RES_STOPPING); /* Host 1 heard more. */
    APPLY(1, LCS_RES_ACTIVE, LCS_RES_STOPPING);
    entry.epoch = 12; entry.lease_id = 102; /* Another lease starts anew. */
    APPLY(1, LCS_RES_STARTING, LCS_RES_STARTING);
#undef APPLY
}

/* Whatever a host accepts, it sends on in its own state. If others refused that,
 * wrong data of one host would separate the healthy ones. */
static void test_accepted_state_is_acceptable(void)
{
    static daemon_state_t kept;
    unsigned char payload[LCS_MAX_FRAME]; size_t length; unsigned seed = 1, accepted = 0;
    const uint8_t states[] = {LCS_RES_STOPPED, LCS_RES_STARTING, LCS_RES_ACTIVE, LCS_RES_STOPPING, LCS_RES_CONFLICT, LCS_RES_STOP_FAILED, LCS_RES_START_FAILED};
#define PICK(n) ((unsigned)(rand_r(&seed) >> 4) % (n))
    for (unsigned round = 0; round < 200000; round++)
    {
        if (round % 50 == 0) { initialize_state(1); g_state.resource_generation_enabled = round % 100 == 0; }
        test_state_entry_t entry = active_entry(0, PICK(3) ? (uint16_t)PICK(3) : UINT16_MAX, PICK(3) * 101, PICK(3) + 1, PICK(3) * 7, PICK(3) * 400);
        entry.state = (uint8_t)(states[PICK(7)] | (PICK(5) ? 0 : 0x40) | (PICK(5) ? 0 : 0x80));
        entry.home_blocked = PICK(2); entry.disabled = PICK(2);
        entry.home_generation = PICK(4); entry.disabled_generation = PICK(4); entry.reason = PICK(2) ? "text" : "";
        fake_now_ms += PICK(100);
        if (cluster_apply_state(payload, encode_state(payload, &entry, 1), 2)) continue;
        accepted++;
        assert(!cluster_encode_state(payload, sizeof(payload), &length));
        kept = g_state;
        assert(!cluster_apply_state(payload, length, -1));
        g_state = kept;
    }
#undef PICK
    assert(accepted > 10000);
}

int main(void)
{
    test_third_host_cannot_turn_state_back();
    test_per_node_start_failure();
    test_valid_merge_rules();
    test_repeated_sync_cannot_ratchet_deadline_or_grant();
    test_echoed_starting_state_cannot_regress_local_owner();
    test_state_apply_stop_failure_preserves_local_owner();
    test_invalid_entries_are_atomic();
    test_duplicate_id_does_not_partially_apply();
    test_accepted_state_is_acceptable();
    return 0;
}
