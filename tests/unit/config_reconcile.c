// SPDX-License-Identifier: GPL-3.0-or-later
#include "config_reconcile.h"
#include "peer.h"
#include "config_live.h"
#include "config_stops.h"
#include "util.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>

daemon_state_t g_state;
static unsigned generation_cancellations;
static bool generation_reload, expanded_fixture, all_full_fixture, live_mode, project_ready, owners_ready, invalid_owner_result;
static unsigned released[16], released_count, projected, dropped;
static bool freeze_mode;
static unsigned freeze_cancellations;
void resources_drop_local(int resource_idx, int epoll_fd)
{ (void)epoll_fd; assert(resource_idx == 0); dropped++; }

bool cluster_local_voting_ready(void) { return g_state.voting_ready; }
int cluster_has_quorum(void) { return g_state.votes_seen >= 2; }
void lease_cancel_operations(int resource_idx) { assert(resource_config_is_fenced(resource_idx)); }
void resources_release_local(int resource_idx, int epoll_fd)
{
    (void)epoll_fd;
    assert(released_count < 16 && resource_config_is_fenced(resource_idx));
    assert(!strcmp(g_state.cfg.resources[resource_idx].post_stop, resource_idx == 0 ? "/old-parent-stop" : "/old-child-stop"));
    released[released_count++] = (unsigned)resource_idx;
    g_state.resources[resource_idx].state = LCS_RES_STOPPING;
}

bool config_reload_in_progress(void) { return generation_reload; }
static bool claims_announced;
bool config_peer_claims_announced(void) { return claims_announced; }
void move_cancel_all(int epoll_fd, const char *message)
{
    (void)epoll_fd;
    if (!strcmp(message, "resource definitions are being frozen"))
    { assert(freeze_mode && g_state.config_application_fenced && g_state.config_application_remapping && !g_state.voting_ready); freeze_cancellations++; return; }
    if (!strcmp(message, "resource definitions are being reconciled"))
    { assert(g_state.config_application_fenced); return; }
    assert(!g_state.resource_generation_admitted && !g_state.voting_ready);
    assert(generation_cancellations % 3 == 0); generation_cancellations++;
}
void lease_cancel_all_operations(void)
{
    if (freeze_mode) { freeze_cancellations++; return; }
    assert(generation_cancellations % 3 == 1); generation_cancellations++;
}
void peer_adopt_hosts(int epoll_fd, const lcs_config_t *previous)
{ (void)epoll_fd; (void)previous; }

void peer_close_all_for_config_reload(int epoll_fd)
{
    (void)epoll_fd;
    assert(generation_cancellations % 3 == 2); generation_cancellations++;
}

static lcs_config_store_t store;
static lcs_config_runtime_t runtime;
static lcs_config_readiness_t readiness;
static lcs_config_coordinator_t coordinator;
static lcs_config_reconcile_t reconcile;
static char directory[80], error[256];
static pid_t parent;
static bool forbid_io, fail_drain, fail_admit, wait_owners, wait_admit;
static int stop_sync, fail_sync;
static unsigned steps[128], count;
static uint64_t installed, admitted;

int __real_fsync(int fd);
int __wrap_fsync(int fd)
{
    assert(!forbid_io || getpid() != parent);
    if (stop_sync && !--stop_sync)
        raise(SIGSTOP);
    if (fail_sync && !--fail_sync)
    { errno = EIO; return -1; }
    return __real_fsync(fd);
}

static int step(void *context, const lcs_config_reconcile_view_t *view, char *err, size_t err_len)
{
    assert(context == &count && view->attempt && view->old_config && view->target && view->plan);
    assert(coordinator.application_owner == &reconcile && !lcs_config_coordinator_can_vote(&coordinator));
    assert(view->value->revision == reconcile.value.revision && !strcmp(view->value->digest, reconcile.value.digest));
    if (reconcile.phase == LCS_CONFIG_RECONCILE_ADMIT)
    {
        assert(!runtime.application.pending.document && installed == runtime.application.applied.revision);
        assert(lcs_config_value_equal(&runtime.application.applied, &runtime.agreement.committed));
        if (fail_admit)
        {
            snprintf(err, err_len, "resource generation context is not established");
            return -1;
        }
        if (wait_admit)
            return 0;
        admitted = view->value->revision;
    }
    else
    {
        /* The switch is recorded before it is made, never the other way round. */
        bool recorded = reconcile.phase == LCS_CONFIG_RECONCILE_INSTALL;
        assert(lcs_config_value_equal(recorded ? &runtime.application.applied : &runtime.application.pending, view->value));
        assert(recorded ? !runtime.application.pending.document : runtime.application.applied.revision < view->value->revision);
        if (reconcile.phase == LCS_CONFIG_RECONCILE_DRAIN && fail_drain)
        {
            snprintf(err, err_len, "backend stop failed; confirmed cleanup/fencing required");
            return -1;
        }
        if (reconcile.phase == LCS_CONFIG_RECONCILE_OWNERS && wait_owners)
            return 0;
        if (reconcile.phase == LCS_CONFIG_RECONCILE_INSTALL)
            installed = view->value->revision;
    }
    assert(count < sizeof(steps) / sizeof(steps[0]));
    steps[count++] = (unsigned)reconcile.phase;
    return 1;
}

static const lcs_config_reconcile_ops_t ops = {step, step, step, step, step, NULL, NULL};

static void setup(bool quorum_only)
{
    memset(&runtime, 0, sizeof(runtime));
    memset(&readiness, 0, sizeof(readiness));
    count = 0; installed = admitted = 0;
    fail_drain = fail_admit = wait_owners = wait_admit = forbid_io = false;
    stop_sync = fail_sync = 0;
    lcs_config_t *base = malloc(sizeof(*base));
    assert(base);
    lcs_config_init_defaults(base);
    strcpy(base->cluster_name, "reconcile"); strcpy(base->self_name, quorum_only ? "node2" : "node0");
    base->node_count = 3;
    for (size_t i = 0; i < 3; i++)
    {
        snprintf(base->nodes[i].name, sizeof(base->nodes[i].name), "node%zu", i);
        strcpy(base->nodes[i].address, "127.0.0.1"); base->nodes[i].port = 3322;
        base->nodes[i].role = i == 2 && !all_full_fixture ? LCS_NODE_QUORUM_ONLY : LCS_NODE_FULL;
    }
    base->resource_count = 1;
    strcpy(base->resources[0].name, "vip"); base->resources[0].type = LCS_RESOURCE_VIP;
    strcpy(base->resources[0].address, "192.0.2.1/32"); strcpy(base->resources[0].interface, "eth0");
    if (expanded_fixture)
    {
        base->resource_count = 3;
        strcpy(base->resources[0].name, "a_parent");
        strcpy(base->resources[0].post_stop, "/old-parent-stop");
        base->resources[1] = base->resources[0];
        strcpy(base->resources[1].name, "b_child");
        strcpy(base->resources[1].address, "192.0.2.2/32");
        strcpy(base->resources[1].post_stop, "/old-child-stop");
        base->resources[1].depends_on_count = 1;
        strcpy(base->resources[1].depends_on_names[0], "a_parent");
        base->resources[2] = base->resources[0];
        strcpy(base->resources[2].name, "z_keep");
        strcpy(base->resources[2].address, "192.0.2.3/32");
    }
    if (lcs_config_finalize(base, error, sizeof(error)))
    { fprintf(stderr, "fixture config: %s\n", error); abort(); }
    strcpy(directory, "/tmp/lcs-reconcile.XXXXXX"); assert(mkdtemp(directory));
    assert(!lcs_config_store_open(&store, directory, error, sizeof(error)));
    runtime.base = malloc(sizeof(*runtime.base)); assert(runtime.base);
    assert(!lcs_config_activation_open(&runtime.activation, &store, base, runtime.base, true, error, sizeof(error)));
    free(base);
    assert(!lcs_config_activation_resume(&runtime.activation, &runtime.agreement, &runtime.application, error, sizeof(error)));
    lcs_config_barrier_round_t round;
    assert(!lcs_config_barrier_begin(&round, &runtime.activation, &runtime.agreement, &runtime.application, error, sizeof(error)));
    for (size_t i = 0; i < 3; i++)
        assert(!lcs_config_barrier_ready(&round, i, round.membership, round.baseline, error, sizeof(error)));
    assert(!lcs_config_barrier_seal(&round, error, sizeof(error)));
    assert(!lcs_config_barrier_open(&runtime.barrier, &runtime.activation, &runtime.agreement,
                                    &runtime.application, &round, error, sizeof(error)));
    lcs_config_coordinator_init(&coordinator, &runtime, &readiness);
    assert(!lcs_config_coordinator_recover(&coordinator));
    lcs_config_reconcile_init(&reconcile, &coordinator, &ops, &count);
}

static lcs_config_value_t successor(const lcs_config_value_t *previous, bool remove)
{
    lcs_config_t *configs = malloc(3 * sizeof(*configs)); assert(configs);
    uint64_t revision;
    assert(!lcs_resource_config_decode(previous->document, previous->length, runtime.base, &configs[0], &revision, error, sizeof(error)));
    configs[1] = configs[0];
    if (remove)
        configs[1].resource_count = 0;
    assert(!lcs_resource_config_assign_identities(&configs[0], revision, &configs[1], &configs[2], error, sizeof(error)));
    char *document; size_t length;
    assert(!lcs_resource_config_encode(&configs[2], revision + 1, &document, &length, error, sizeof(error)));
    lcs_config_value_t value = {0}; char request[32];
    snprintf(request, sizeof(request), "revision-%llu", (unsigned long long)(revision + 1));
    assert(!lcs_config_value_init(&value, runtime.base, request, document, length, error, sizeof(error)));
    free(document); free(configs);
    return value;
}

static void learn(const lcs_config_value_t *value)
{
    assert(!lcs_config_agreement_learn(&runtime.agreement, runtime.agreement.committed.digest,
        value->revision * 32, 3, value, error, sizeof(error)));
}

static int tick(void)
{
    (void)lcs_config_coordinator_process(&coordinator, 1000);
    if (live_mode)
    {
        g_state.config_runtime = runtime;
        g_state.config_coordinator = coordinator;
    }
    int result = lcs_config_reconcile_process(&reconcile);
    usleep(1000);
    return result;
}

static void until(lcs_config_reconcile_phase_t phase)
{
    for (unsigned i = 0; i < 5000; i++)
    {
        if (reconcile.phase == phase)
            return;
        assert(tick() >= 0 || reconcile.phase == phase);
    }
    assert(!"reconciliation did not reach expected phase");
}

static void cleanup(void)
{
    forbid_io = false; stop_sync = fail_sync = 0;
    lcs_config_reconcile_stop(&reconcile);
    for (unsigned i = 0; i < 5000 && !lcs_config_coordinator_can_close(&coordinator); i++)
    { (void)lcs_config_coordinator_process(&coordinator, 1000); usleep(1000); }
    assert(lcs_config_coordinator_can_close(&coordinator));
    assert(!lcs_config_reconcile_close(&reconcile));
    lcs_config_runtime_close(&runtime);
    const char *names[] = {"cluster.json", "activation.json", "agreement.json", "application.json", "barrier.json", "lock", ".application.json.tmp"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        assert(!unlinkat(store.directory_fd, names[i], 0) || errno == ENOENT);
    lcs_config_store_close(&store); assert(!rmdir(directory));
}

static void test_order_and_blocked_barriers(void)
{
    setup(false);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    forbid_io = true;
    assert(!lcs_config_reconcile_start(&reconcile));
    assert(!count && coordinator.application_owner == &reconcile);
    assert(lcs_config_reconcile_close(&reconcile) < 0);
    assert(lcs_config_reconcile_start(&reconcile) < 0);
    fail_drain = true;
    until(LCS_CONFIG_RECONCILE_BLOCKED);
    assert(runtime.application.pending.document && runtime.application.applied.revision == 0);
    assert(count == 1 && steps[0] == LCS_CONFIG_RECONCILE_QUIESCE);
    for (unsigned i = 0; i < 30; i++)
        assert(tick() < 0);
    assert(strstr(reconcile.error, "stop failed") && reconcile.blocked_phase == LCS_CONFIG_RECONCILE_DRAIN);
    fail_drain = false; wait_owners = true;
    assert(!lcs_config_reconcile_retry(&reconcile));
    until(LCS_CONFIG_RECONCILE_OWNERS);
    for (unsigned i = 0; i < 30; i++)
        assert(!tick());
    assert(!installed && !lcs_config_coordinator_can_vote(&coordinator));
    wait_owners = false; wait_admit = true;
    until(LCS_CONFIG_RECONCILE_ADMIT);
    assert(installed == 1 && runtime.application.applied.revision == 1 && !runtime.application.pending.document);
    lcs_config_request_admission_t receipt;
    assert(lcs_config_reconcile_admission_receipt(&reconcile, &receipt) < 0);
    assert(coordinator.completed_votes == 0 && coordinator.completed_applications == 2);
    assert(!lcs_config_coordinator_can_vote(&coordinator));
    assert(!tick() && !admitted);
    wait_admit = false; fail_admit = true;
    assert(tick() < 0 && reconcile.phase == LCS_CONFIG_RECONCILE_BLOCKED);
    assert(runtime.application.applied.revision == 1 && !lcs_config_coordinator_can_vote(&coordinator));
    fail_admit = false;
    assert(!lcs_config_reconcile_retry(&reconcile));
    until(LCS_CONFIG_RECONCILE_DONE);
    assert(admitted == 1 && lcs_config_coordinator_can_vote(&coordinator));
    assert(!lcs_config_reconcile_admission_receipt(&reconcile, &receipt));
    assert(receipt.attempt == reconcile.attempt && !strcmp(receipt.digest, first.digest));
    assert(count == 5);
    const unsigned expected[] = {LCS_CONFIG_RECONCILE_QUIESCE, LCS_CONFIG_RECONCILE_DRAIN,
        LCS_CONFIG_RECONCILE_OWNERS, LCS_CONFIG_RECONCILE_INSTALL, LCS_CONFIG_RECONCILE_ADMIT};
    for (unsigned i = 0; i < count; i++)
        assert(steps[i] == expected[i]);
    assert(!lcs_config_reconcile_start(&reconcile)); /* Already current: no storage/backend work. */
    assert(reconcile.phase == LCS_CONFIG_RECONCILE_DONE && count == 5);
    assert(lcs_config_reconcile_admission_receipt(&reconcile, &receipt) < 0);
    lcs_config_value_clear(&first); cleanup();
}

static void test_pending_target_and_newer_checkpoint(void)
{
    setup(false);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    assert(!lcs_config_application_begin(&runtime.application, &runtime.agreement, error, sizeof(error)));
    lcs_config_value_t second = successor(&first, true);
    forbid_io = true;
    assert(!lcs_config_reconcile_start(&reconcile));
    until(LCS_CONFIG_RECONCILE_DRAIN);
    assert(reconcile.value.revision == 1 && reconcile.attempt == 1 && runtime.application.pending.revision == 1);
    lcs_config_agreement_job_t checkpoint = { .action = LCS_CONFIG_CHECKPOINT, .ballot = 64,
        .voters = 3, .value = &second };
    strcpy(checkpoint.parent_digest, first.digest);
    assert(!lcs_config_coordinator_start_checkpoint(&coordinator, &checkpoint, error, sizeof(error)));
    while (!coordinator.completed_votes)
        assert(tick() >= 0);
    assert(runtime.agreement.committed.revision == 2 && reconcile.value.revision == 1);
    until(LCS_CONFIG_RECONCILE_ADMIT);
    assert(runtime.application.applied.revision == 1 && !admitted);
    assert(!tick());
    assert(reconcile.phase == LCS_CONFIG_RECONCILE_BEGIN && coordinator.application_owner == &reconcile);
    until(LCS_CONFIG_RECONCILE_DRAIN);
    assert(reconcile.value.revision == 2 && reconcile.attempt == 2 && reconcile.plan.cleanup == 1);
    until(LCS_CONFIG_RECONCILE_DONE);
    assert(installed == 2 && admitted == 2 && runtime.application.applied.revision == 2);
    assert(count == 9 && lcs_config_coordinator_can_vote(&coordinator));
    lcs_config_value_clear(&first); lcs_config_value_clear(&second); cleanup();
}

static void test_checkpoint_during_admission(void)
{
    setup(false);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    lcs_config_value_t second = successor(&first, true);
    forbid_io = true; wait_admit = true;
    assert(!lcs_config_reconcile_start(&reconcile));
    until(LCS_CONFIG_RECONCILE_ADMIT);
    lcs_config_agreement_job_t checkpoint = { .action = LCS_CONFIG_CHECKPOINT, .ballot = 64,
        .voters = 3, .value = &second };
    strcpy(checkpoint.parent_digest, first.digest);
    assert(!lcs_config_coordinator_start_checkpoint(&coordinator, &checkpoint, error, sizeof(error)));
    unsigned previous = count;
    assert(!lcs_config_reconcile_process(&reconcile));
    assert(reconcile.phase == LCS_CONFIG_RECONCILE_ADMIT && count == previous && !admitted);
    until(LCS_CONFIG_RECONCILE_BEGIN);
    wait_admit = false;
    until(LCS_CONFIG_RECONCILE_DONE);
    assert(admitted == 2 && installed == 2 && lcs_config_coordinator_can_vote(&coordinator));
    lcs_config_value_clear(&first); lcs_config_value_clear(&second); cleanup();
}

static void test_quorum_only_and_missing_adapters(void)
{
    setup(true);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    reconcile.ops.quiesce = reconcile.ops.drain = reconcile.ops.owners = NULL;
    reconcile.ops.complete_admission = lcs_config_live_ops()->complete_admission;
    assert(lcs_config_reconcile_start(&reconcile) < 0); /* Two-stage callbacks must be paired. */
    reconcile.ops.complete_admission = NULL;
    forbid_io = true;
    assert(!lcs_config_reconcile_start(&reconcile));
    until(LCS_CONFIG_RECONCILE_DONE);
    assert(count == 2 && steps[0] == LCS_CONFIG_RECONCILE_INSTALL && steps[1] == LCS_CONFIG_RECONCILE_ADMIT);
    assert(admitted == 1 && runtime.application.applied.revision == 1);
    lcs_config_value_clear(&first); cleanup();
    setup(false);
    reconcile.ops.owners = NULL;
    assert(lcs_config_reconcile_start(&reconcile) < 0 && !coordinator.application_owner);
    cleanup();
}

static void test_uncertain_writes_and_shutdown(void)
{
    setup(false);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    forbid_io = true; fail_sync = 2;
    assert(!lcs_config_reconcile_start(&reconcile));
    assert(!tick()); fail_sync = 0;
    for (unsigned i = 0; i < 5000 && reconcile.phase != LCS_CONFIG_RECONCILE_RECOVERY; i++)
        tick();
    assert(reconcile.phase == LCS_CONFIG_RECONCILE_RECOVERY && coordinator.failed && !count);
    assert(lcs_config_reconcile_retry(&reconcile) < 0 && !lcs_config_coordinator_can_vote(&coordinator));
    lcs_config_value_clear(&first); cleanup();

    setup(false);
    first = successor(&runtime.agreement.committed, false); learn(&first);
    forbid_io = true;
    assert(!lcs_config_reconcile_start(&reconcile));
    until(LCS_CONFIG_RECONCILE_FINISH);
    assert(!installed && !admitted);
    fail_sync = 2;
    assert(!tick()); fail_sync = 0;
    for (unsigned i = 0; i < 5000 && reconcile.phase != LCS_CONFIG_RECONCILE_RECOVERY; i++)
        tick();
    assert(reconcile.phase == LCS_CONFIG_RECONCILE_RECOVERY && coordinator.failed);
    assert(runtime.application.applied.revision == 0 && runtime.application.pending.revision == 1 && !installed && !admitted);
    assert(lcs_config_reconcile_retry(&reconcile) < 0);
    lcs_config_value_clear(&first); cleanup();

    setup(false);
    first = successor(&runtime.agreement.committed, false); learn(&first);
    forbid_io = true; stop_sync = 1;
    assert(!lcs_config_reconcile_start(&reconcile));
    assert(!tick()); stop_sync = 0;
    assert(coordinator.storage.pid > 0 && !count && !runtime.application.pending.document);
    pid_t writer = coordinator.storage.pid;
    bool stopped = false;
    for (unsigned i = 0; i < 5000; i++)
    {
        int status;
        pid_t result = waitpid(writer, &status, WNOHANG | WUNTRACED);
        if (result > 0)
        { assert(WIFSTOPPED(status)); stopped = true; break; }
        usleep(1000);
    }
    assert(stopped);
    lcs_config_reconcile_stop(&reconcile);
    assert(coordinator.storage.pid == writer && lcs_config_reconcile_close(&reconcile) < 0);
    assert(tick() < 0 && !count);
    lcs_config_value_clear(&first); cleanup();
}

static void test_generation_installation_and_admission(void)
{
    setup(false);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    assert(!lcs_config_application_begin(&runtime.application, &runtime.agreement, error, sizeof(error)));
    memset(&g_state, 0, sizeof(g_state));
    g_state.cfg = *runtime.base; g_state.self_index = 0; g_state.instance_id = 100;
    g_state.config_runtime = runtime;
    g_state.config_coordinator = coordinator;
    g_state.config_bootstrap.initialization_locked = true;
    generation_cancellations = 0; generation_reload = true;
    assert(peer_install_resource_generation(-1, &first) < 0);
    generation_reload = false;
    g_state.resources[LCS_MAX_RESOURCES - 1].vip.pid = 999;
    assert(peer_install_resource_generation(-1, &first) == 1 && !generation_cancellations);
    g_state.resources[LCS_MAX_RESOURCES - 1].vip.pid = 0;
    g_state.resources[0].hook.next_type = LCS_HOOK_POST_STOP;
    assert(peer_install_resource_generation(-1, &first) == 1 && !generation_cancellations);
    g_state.resources[0].hook.next_type = LCS_HOOK_NONE;
    g_state.voting_ready = true; g_state.votes_seen = 3;
    assert(!peer_install_resource_generation(-1, &first));
    assert(generation_cancellations == 3 && g_state.resource_generation_enabled && !g_state.resource_generation_admitted);
    assert(!g_state.voting_ready && !g_state.votes_seen && g_state.cfg.resource_schema_version == LCS_RESOURCE_SCHEMA_VERSION);
    assert(peer_admit_resource_generation() < 0); /* Marker is not durable. */
    assert(!peer_install_resource_generation(-1, &first) && generation_cancellations == 3);
    uint64_t revision;
    assert(!lcs_resource_config_decode(first.document, first.length, runtime.base, &g_state.cfg, &revision, error, sizeof(error)));
    assert(!lcs_config_application_finish(&runtime.application, first.digest, error, sizeof(error)));
    g_state.config_runtime = runtime;
    g_state.config_coordinator.phase = LCS_CONFIG_COORD_VOTING;
    assert(peer_admit_resource_generation() < 0); /* A checkpoint is still in flight. */
    g_state.config_coordinator.phase = LCS_CONFIG_COORD_READY;
    strcpy(g_state.cfg.resources[0].address, "192.0.2.2/32");
    assert(peer_admit_resource_generation() < 0); /* Runtime table must match full snapshot. */
    assert(!lcs_resource_config_decode(first.document, first.length, runtime.base, &g_state.cfg, &revision, error, sizeof(error)));
    assert(!peer_admit_resource_generation() && g_state.resource_generation_admitted && !g_state.voting_ready);
    g_state.peers[1].state_sync_pending = false;
    assert(!peer_admit_resource_generation() && !g_state.peers[1].state_sync_pending);
    lcs_config_value_t second = successor(&first, true); learn(&second);
    assert(!lcs_config_application_begin(&runtime.application, &runtime.agreement, error, sizeof(error)));
    g_state.config_runtime = runtime;
    assert(!peer_install_resource_generation(-1, &second) && generation_cancellations == 6);
    assert(g_state.cfg.resource_count == 1 && !g_state.resource_generation_admitted); /* Remap happens AFTER cancellation. */
    assert(peer_install_resource_generation(-1, &first) < 0);
    assert(!lcs_resource_config_decode(second.document, second.length, runtime.base, &g_state.cfg, &revision, error, sizeof(error)));
    assert(!lcs_config_application_finish(&runtime.application, second.digest, error, sizeof(error)));
    g_state.config_runtime = runtime;
    assert(!peer_admit_resource_generation() && g_state.resource_generation.revision == 2);
    memset(&g_state, 0, sizeof(g_state));
    lcs_config_value_clear(&first); lcs_config_value_clear(&second); cleanup();
}

static int project_live(void *context, const lcs_config_value_t *committed, char *err, size_t length)
{
    (void)context; (void)err; (void)length;
    assert(lcs_config_value_equal(committed, &runtime.agreement.committed));
    projected++;
    return project_ready ? 1 : 0;
}

static int owner_live(void *context, const lcs_config_reconcile_view_t *view, char *err, size_t length)
{
    (void)context; (void)view; (void)err; (void)length;
    assert(!released_count || released_count == 2);
    return invalid_owner_result ? 2 : owners_ready ? 1 : 0;
}

static void complete_stopped(size_t index)
{
    g_state.resources[index].state = LCS_RES_STOPPED;
    g_state.resources[index].owner_node = -1;
    g_state.resources[index].owner_instance_id = 0;
    g_state.resources[index].lease_id = g_state.resources[index].lease_deadline_ms = 0;
    g_state.lease_grants[index].active = false;
    g_state.lease_grants[index].owner_node = -1;
}

static void live_synchronized(void)
{
    g_state.voting_ready = true; g_state.votes_seen = 2;
    size_t remote = g_state.self_index == 0 ? 1 : 0;
    peer_runtime_t *peer = &g_state.peers[remote];
    memset(peer, 0, sizeof(*peer));
    peer->fd = 17; peer->conn_state = LCS_PEER_ESTABLISHED; peer->instance_id = 101;
    peer->online = peer->voting_ready = peer->initial_sync_complete = true;
    peer->protocol_version = LCS_PROTO_FEATURE_RESOURCE_GENERATION;
    peer->last_seen_ms = lcs_now_ms();
    peer->resource_generation_known = peer->resource_generation_matches = true;
    peer->resource_generation = g_state.resource_generation;
}

static void observe_live_completion(void *context)
{
    assert(!coordinator.application_owner && reconcile.phase == LCS_CONFIG_RECONCILE_DONE);
    assert(g_state.config_application_fenced && g_state.config_application_drain_mask == UINT32_MAX);
    lcs_config_live_ops()->complete_admission(context);
}

static void test_live_drain_and_incarnation_remap(void)
{
    expanded_fixture = true; setup(false); expanded_fixture = false;
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    assert(!lcs_config_application_begin(&runtime.application, &runtime.agreement, error, sizeof(error)));
    assert(!lcs_config_application_finish(&runtime.application, first.digest, error, sizeof(error)));
    lcs_config_t *configs = malloc(3 * sizeof(*configs)); assert(configs);
    uint64_t revision;
    assert(!lcs_resource_config_decode(first.document, first.length, runtime.base, &configs[0], &revision, error, sizeof(error)));
    configs[1] = configs[0];
    strcpy(configs[1].resources[0].address, "192.0.2.9/32");
    strcpy(configs[1].resources[0].post_stop, "/new-parent-stop");
    configs[1].resources[3] = configs[1].resources[2];
    strcpy(configs[1].resources[3].name, "a_new"); strcpy(configs[1].resources[3].address, "192.0.2.4/32");
    configs[1].resource_count = 4;
    assert(!lcs_config_finalize(&configs[1], error, sizeof(error)));
    assert(!lcs_resource_config_assign_identities(&configs[0], 1, &configs[1], &configs[2], error, sizeof(error)));
    char *document; size_t length;
    assert(!lcs_resource_config_encode(&configs[2], 2, &document, &length, error, sizeof(error)));
    lcs_config_value_t second = {0};
    assert(!lcs_config_value_init(&second, runtime.base, "live-remap", document, length, error, sizeof(error)));
    free(document); learn(&second);
    memset(&g_state, 0, sizeof(g_state));
    g_state.cfg = configs[0]; g_state.self_index = 0; g_state.instance_id = 100;
    g_state.voting_ready = true; g_state.votes_seen = 3;
    generation_cancellations = 0; generation_reload = false; released_count = projected = 0;
    for (size_t i = 0; i < 3; i++)
    {
        g_state.resources[i].owner_node = 0; g_state.resources[i].owner_instance_id = 100;
        g_state.resources[i].state = LCS_RES_ACTIVE; g_state.resources[i].epoch = 10 + i;
        g_state.resources[i].lease_id = 1000 + i; g_state.resources[i].lease_deadline_ms = lcs_now_ms() + 10000;
        g_state.lease_grants[i].active = true; g_state.lease_grants[i].owner_node = 0;
        g_state.lease_grants[i].promised_epoch = 50 + i;
    }
    resource_runtime_t kept = g_state.resources[2]; lease_grant_t grant = g_state.lease_grants[2];
    lcs_config_live_t live;
    assert(lcs_config_live_init(&live, -1, project_live, NULL, NULL) < 0);
    assert(!lcs_config_live_init(&live, -1, project_live, owner_live, NULL));
    lcs_config_reconcile_init(&reconcile, &coordinator, lcs_config_live_ops(), &live);
    reconcile.ops.complete_admission = observe_live_completion;
    live_mode = true; project_ready = owners_ready = invalid_owner_result = false; forbid_io = true;
    assert(!lcs_config_reconcile_start(&reconcile));
    until(LCS_CONFIG_RECONCILE_QUIESCE);
    assert(!tick());
    assert(g_state.config_application_fenced && g_state.config_application_drain_mask == 3 && !released_count);
    assert(projected && resource_config_is_fenced(0) && resource_config_is_fenced(1) && !resource_config_is_fenced(2));
    project_ready = true;
    until(LCS_CONFIG_RECONCILE_DRAIN);
    assert(!tick() && released_count == 1 && released[0] == 1);
    complete_stopped(1); g_state.resources[1].hook.pid = 999;
    assert(!tick() && released_count == 1); /* Child post-stop work blocks parent cleanup. */
    g_state.resources[1].hook.pid = 0;
    assert(!tick() && released_count == 2 && released[1] == 0);
    g_state.resources[0].state = LCS_RES_STOP_FAILED;
    assert(tick() < 0 && reconcile.phase == LCS_CONFIG_RECONCILE_BLOCKED && !live.installed);
    complete_stopped(0);
    assert(!lcs_config_reconcile_retry(&reconcile));
    until(LCS_CONFIG_RECONCILE_OWNERS);
    for (unsigned i = 0; i < 5; i++) assert(!tick());
    assert(!live.installed && g_state.cfg.resource_count == 3);
    invalid_owner_result = true;
    assert(tick() < 0 && reconcile.phase == LCS_CONFIG_RECONCILE_BLOCKED && !live.installed);
    invalid_owner_result = false; owners_ready = true;
    assert(!lcs_config_reconcile_retry(&reconcile));
    until(LCS_CONFIG_RECONCILE_FINISH);
    /* However long this write takes, unaffected resources stay in operation. */
    assert(!live.installed && !generation_cancellations && !g_state.config_application_remapping && !resource_config_is_fenced(2));
    until(LCS_CONFIG_RECONCILE_ADMIT);
    assert(live.installed && generation_cancellations == 3 && g_state.cfg.resource_count == 4);
    assert(!memcmp(&kept, &g_state.resources[3], sizeof(kept)) && !memcmp(&grant, &g_state.lease_grants[3], sizeof(grant)));
    assert(g_state.resources[0].owner_node == -1 && !g_state.resources[0].epoch && !g_state.lease_grants[0].promised_epoch);
    assert(g_state.resources[1].owner_node == -1 && !g_state.resources[1].epoch && !g_state.lease_grants[1].promised_epoch);
    assert(g_state.resources[2].epoch == 11 && g_state.lease_grants[2].promised_epoch == 51);
    assert(g_state.config_application_drain_mask == 7 && g_state.config_application_remapping);
    live_synchronized(); /* Even apparently fresh cached flags must be discarded first. */
    assert(!tick() && g_state.resource_generation_admitted && !g_state.config_application_remapping);
    assert(!g_state.peers[1].initial_sync_complete && !g_state.voting_ready);
    assert(g_state.config_application_fenced && coordinator.application_owner == &reconcile && resource_config_is_fenced(3));
    for (unsigned fault = 0; fault < 12; fault++)
    {
        live_synchronized(); peer_runtime_t *peer = &g_state.peers[1];
        switch (fault)
        {
            case 0: peer->fd = -1; break;
            case 1: peer->conn_state = LCS_PEER_HELLO_SENT; break;
            case 2: peer->instance_id = 0; break;
            case 3: peer->online = false; break;
            case 4: peer->protocol_version = 5; break;
            case 5: peer->last_seen_ms = lcs_now_ms() - g_state.cfg.peer_timeout_ms - 1; break;
            case 6: peer->initial_sync_complete = false; break;
            case 7: peer->resource_generation_known = false; break;
            case 8: peer->resource_generation_matches = false; break;
            case 9: peer->resource_generation.revision++; break;
            case 10: peer->resource_generation.digest[0] ^= 1; break;
            case 11: peer->voting_ready = false; break;
        }
        assert(!tick() && reconcile.phase == LCS_CONFIG_RECONCILE_ADMIT);
        assert(g_state.config_application_drain_mask == UINT32_MAX && coordinator.application_owner == &reconcile);
        assert(g_state.lease_grants[3].promised_epoch == grant.promised_epoch);
    }
    live_synchronized(); g_state.voting_not_before_ms = lcs_now_ms() + 1000;
    assert(!tick()); g_state.voting_not_before_ms = 0;
    until(LCS_CONFIG_RECONCILE_DONE);
    assert(!g_state.config_application_fenced && !g_state.config_application_drain_mask);
    live_mode = false; memset(&g_state, 0, sizeof(g_state));
    free(configs); lcs_config_value_clear(&first); lcs_config_value_clear(&second); cleanup();
}

static void test_valid_lease_retention_during_remap(void)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.self_index = 0; g_state.instance_id = 100; g_state.cfg.resource_count = 1;
    g_state.config_application_fenced = g_state.config_application_remapping = true;
    g_state.resources[0].owner_node = 0; g_state.resources[0].owner_instance_id = 100;
    g_state.resources[0].state = LCS_RES_ACTIVE; g_state.resources[0].epoch = 7;
    g_state.resources[0].lease_deadline_ms = lcs_now_ms() + 10000;
    g_state.lease_grants[0].promised_epoch = 9; dropped = 0;
    resource_runtime_t before = g_state.resources[0]; lease_grant_t grant = g_state.lease_grants[0];
    assert(lcs_config_live_maintain_leases(-1) && !dropped);
    assert(!memcmp(&before, &g_state.resources[0], sizeof(before)) && !memcmp(&grant, &g_state.lease_grants[0], sizeof(grant)));
    g_state.resources[0].lease_deadline_ms = lcs_now_ms() - 1;
    assert(lcs_config_live_maintain_leases(-1) && dropped == 1);
    g_state.resources[0].state = LCS_RES_STOP_FAILED;
    assert(lcs_config_live_maintain_leases(-1) && dropped == 1);
    g_state.config_application_remapping = false; g_state.voting_ready = true; g_state.votes_seen = 2;
    assert(!lcs_config_live_maintain_leases(-1));
    memset(&g_state, 0, sizeof(g_state));
}


/* The projection directory is deliberately separate from the authoritative state. */
static void projection_open(lcs_config_bootstrap_t *bootstrap)
{
    memset(bootstrap, 0, sizeof(*bootstrap));
    bootstrap->state = store; /* Borrowed; cleanup() owns these descriptors. */
    bootstrap->initialization_locked = true;
    assert(!mkdirat(store.directory_fd, "snapshots", 0700));
    char path[128]; snprintf(path, sizeof(path), "%s/snapshots", directory);
    assert(!lcs_config_store_open(&bootstrap->snapshots, path, error, sizeof(error)));
    /* Production snapshot directories borrow the state lock. */
    assert(!unlinkat(bootstrap->snapshots.directory_fd, "lock", 0));
    close(bootstrap->snapshots.lock_fd); bootstrap->snapshots.lock_fd = -1;
    strcpy(bootstrap->snapshot_name, "resources.json");
}

static void projection_close(lcs_config_bootstrap_t *bootstrap)
{
    assert(coordinator.storage.pid <= 0);
    const char *names[] = {"resources.json", ".resources.json.tmp"};
    for (size_t i = 0; i < 2; i++)
        assert(!unlinkat(bootstrap->snapshots.directory_fd, names[i], 0) || errno == ENOENT);
    lcs_config_store_close(&bootstrap->snapshots);
    assert(!unlinkat(store.directory_fd, "snapshots", AT_REMOVEDIR));
}

static void projection_matches(lcs_config_bootstrap_t *bootstrap, const lcs_config_value_t *value)
{
    char *data = NULL; size_t length = 0;
    assert(!lcs_config_store_read(&bootstrap->snapshots, bootstrap->snapshot_name,
        &data, &length, value->length + 1, error, sizeof(error)));
    assert(length == value->length && !memcmp(data, value->document, length));
    free(data);
    struct stat st;
    assert(!fstatat(bootstrap->snapshots.directory_fd, bootstrap->snapshot_name, &st, AT_SYMLINK_NOFOLLOW));
    assert(S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600);
}

static void projection_wait(void)
{
    for (unsigned i = 0; i < 5000 && coordinator.storage.pid > 0; i++)
    { (void)lcs_config_coordinator_process(&coordinator, 1000); usleep(1000); }
    assert(coordinator.storage.pid <= 0);
}

static void projection_stopped(pid_t writer)
{
    for (unsigned i = 0; i < 5000; i++)
    {
        int status;
        if (waitpid(writer, &status, WNOHANG | WUNTRACED) > 0)
        { assert(WIFSTOPPED(status)); return; }
        usleep(1000);
    }
    assert(!"projection writer did not reach fsync");
}

static void test_durable_projection(void)
{
    setup(false);
    lcs_config_bootstrap_t bootstrap; projection_open(&bootstrap);
    lcs_config_projection_t publisher;
    lcs_config_projection_init(&publisher, &coordinator, &bootstrap);
    assert(lcs_config_projection_step(&publisher, &runtime.agreement.committed, error, sizeof(error)) < 0);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    bootstrap.initialization_locked = false;
    assert(lcs_config_projection_step(&publisher, &first, error, sizeof(error)) < 0);
    bootstrap.initialization_locked = true;
    bootstrap.worker_pid = 123;
    assert(lcs_config_projection_step(&publisher, &first, error, sizeof(error)) < 0);
    bootstrap.worker_pid = 0;
    forbid_io = true; stop_sync = 1;
    assert(!lcs_config_projection_step(&publisher, &first, error, sizeof(error)));
    stop_sync = 0;
    pid_t writer = coordinator.storage.pid; assert(writer > 0);
    projection_stopped(writer);
    assert(!lcs_config_projection_step(&publisher, &first, error, sizeof(error)));
    assert(lcs_config_coordinator_start_application(&coordinator, NULL, NULL, error, sizeof(error)) == 1);
    struct stat st;
    assert(fstatat(bootstrap.snapshots.directory_fd, "resources.json", &st, 0) < 0 && errno == ENOENT);
    assert(!coordinator.completed_projections && !coordinator.completed_applications && !coordinator.completed_votes);
    assert(!kill(writer, SIGCONT)); projection_wait();
    assert(lcs_config_projection_step(&publisher, &first, error, sizeof(error)) == 1);
    projection_matches(&bootstrap, &first);
    assert(coordinator.completed_projections == 1 && coordinator.projected_revision == 1);
    assert(lcs_config_projection_step(&publisher, &first, error, sizeof(error)) == 1 && coordinator.storage.pid <= 0);
    assert(runtime.application.applied.revision == 0 && !runtime.application.pending.document);

    /* Complete a publication, then learn a newer revision before observing it. */
    coordinator.projected_revision = 0;
    assert(!lcs_config_projection_step(&publisher, &first, error, sizeof(error)));
    projection_wait();
    forbid_io = false;
    lcs_config_value_t second = successor(&first, true); learn(&second);
    forbid_io = true;
    assert(lcs_config_projection_step(&publisher, &first, error, sizeof(error)) < 0);
    assert(!lcs_config_projection_step(&publisher, &second, error, sizeof(error)));
    assert(coordinator.storage.pid > 0 && coordinator.projected_revision == 1);
    projection_wait();
    assert(lcs_config_projection_step(&publisher, &second, error, sizeof(error)) == 1);
    projection_matches(&bootstrap, &second);

    /* Retain cleanup obligations even if publication fails after rename. */
    forbid_io = false;
    assert(!lcs_config_application_begin(&runtime.application, &runtime.agreement, error, sizeof(error)));
    forbid_io = true;
    /* A directory fsync error after rename is retryable for this derived file. */
    coordinator.projected_revision = 0; fail_sync = 2;
    assert(!lcs_config_projection_step(&publisher, &second, error, sizeof(error)));
    fail_sync = 0; projection_wait();
    assert(lcs_config_projection_step(&publisher, &second, error, sizeof(error)) < 0);
    assert(!coordinator.failed && !runtime.agreement.poisoned && !runtime.application.poisoned);
    assert(!coordinator.projected_revision && !coordinator.completed_applications && !coordinator.completed_votes);
    assert(lcs_config_value_equal(&runtime.agreement.committed, &second));
    assert(lcs_config_value_equal(&runtime.application.pending, &second) && runtime.application.applied.revision == 0);
    assert(!lcs_config_projection_step(&publisher, &second, error, sizeof(error)));
    projection_wait();
    assert(lcs_config_projection_step(&publisher, &second, error, sizeof(error)) == 1);
    projection_matches(&bootstrap, &second);

    /* Unsafe destination rejection must not touch the authoritative journal. */
    assert(!unlinkat(bootstrap.snapshots.directory_fd, "resources.json", 0));
    assert(!symlinkat("../agreement.json", bootstrap.snapshots.directory_fd, "resources.json"));
    coordinator.projected_revision = 0;
    assert(!lcs_config_projection_step(&publisher, &second, error, sizeof(error)));
    projection_wait();
    assert(lcs_config_projection_step(&publisher, &second, error, sizeof(error)) < 0 && !coordinator.failed);
    assert(!unlinkat(bootstrap.snapshots.directory_fd, "resources.json", 0));
    assert(!lcs_config_projection_step(&publisher, &second, error, sizeof(error)));
    projection_wait();
    assert(lcs_config_projection_step(&publisher, &second, error, sizeof(error)) == 1);
    projection_matches(&bootstrap, &second);
    projection_close(&bootstrap);
    lcs_config_value_clear(&first); lcs_config_value_clear(&second); cleanup();
}

static void test_projection_cancellation(void)
{
    setup(false);
    lcs_config_bootstrap_t bootstrap; projection_open(&bootstrap);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    lcs_config_projection_t publisher;
    lcs_config_projection_init(&publisher, &coordinator, &bootstrap);
    forbid_io = true; stop_sync = 1;
    assert(!lcs_config_projection_step(&publisher, &first, error, sizeof(error)));
    stop_sync = 0;
    pid_t writer = coordinator.storage.pid; projection_stopped(writer);
    lcs_config_coordinator_stop(&coordinator);
    assert(coordinator.storage.pid == writer && !lcs_config_coordinator_can_close(&coordinator));
    assert(lcs_config_projection_step(&publisher, &first, error, sizeof(error)) < 0);
    projection_wait();
    assert(!coordinator.completed_projections && runtime.agreement.poisoned);
    projection_close(&bootstrap);
    lcs_config_value_clear(&first); cleanup();
}

static void test_live_managed_projection(bool quorum_only)
{
    setup(quorum_only);
    lcs_config_bootstrap_t bootstrap; projection_open(&bootstrap);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    memset(&g_state, 0, sizeof(g_state)); g_state.cfg = *runtime.base;
    g_state.self_index = 0; g_state.instance_id = 100;
    g_state.self_index = quorum_only ? 2 : 0;
    g_state.resources[0].owner_node = -1;
    generation_cancellations = 0; generation_reload = false; released_count = 0;
    owners_ready = true; invalid_owner_result = false;
    lcs_config_live_t live;
    assert(!lcs_config_live_init_with_projection(&live, -1, &coordinator, &bootstrap, owner_live, NULL));
    lcs_config_reconcile_init(&reconcile, &coordinator, lcs_config_live_ops(), &live);
    live_mode = true; forbid_io = true;
    assert(!lcs_config_reconcile_start(&reconcile));
    until(LCS_CONFIG_RECONCILE_ADMIT);
    assert(coordinator.completed_projections == 1 && coordinator.completed_applications == 2);
    projection_matches(&bootstrap, &first);
    assert(!tick()); live_synchronized();
    until(LCS_CONFIG_RECONCILE_DONE);
    live_mode = false; memset(&g_state, 0, sizeof(g_state));
    projection_close(&bootstrap);
    lcs_config_value_clear(&first); cleanup();
}


/* Member 0 is the observer, 1 a full member and 2 the quorum-only voter. */
static void test_stop_claims(void)
{
    static lcs_config_t cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.node_count = 4; cfg.peer_timeout_ms = 500;
    const lcs_node_role_t roles[] = {LCS_NODE_FULL, LCS_NODE_FULL, LCS_NODE_QUORUM_ONLY, LCS_NODE_FULL};
    for (size_t i = 0; i < 4; i++) { cfg.nodes[i].role = roles[i]; snprintf(cfg.nodes[i].name, sizeof(cfg.nodes[i].name), "n%zu", i); }
    lcs_config_stops_t s = {0}; bool verified = true;
#define CHECK(self, revision, now) lcs_config_stops_check(&s, &cfg, NULL, self, revision, now, &verified, error, sizeof(error))
    lcs_config_stops_process(&s, &cfg, 14, 1000);
    assert(!CHECK(0, 5, 1000) && !verified); /* No local claim. */
    lcs_config_stops_claim(&s, 5);
    lcs_config_claims_t claim = {.stopped = 4};
    lcs_config_stops_observe(&s, 1, &claim); lcs_config_stops_observe(&s, 3, &claim);
    assert(!CHECK(0, 5, 99999) && !*error); /* A reachable member never times out. */
    claim.failed = 1; lcs_config_stops_observe(&s, 1, &claim);
    assert(!CHECK(0, 5, 99999) && strstr(error, "n1"));
    claim = (lcs_config_claims_t){.stopped = 7}; lcs_config_stops_observe(&s, 1, &claim);
    assert(!CHECK(0, 5, 1000) && !*error); /* Newer claims cover older revisions. */
    lcs_config_stops_observe(&s, 3, &claim);
    assert(CHECK(0, 5, 1000) == 1 && verified);
    /* Claims outlive the session and are never lowered by delayed metadata. */
    lcs_config_stops_process(&s, &cfg, 0, 2000);
    claim.stopped = 1; lcs_config_stops_observe(&s, 1, &claim);
    assert(CHECK(0, 5, 2000) == 1 && verified);
    /* An unreachable member without a claim is excused only after its timeout,
     * and only unverified. The quorum-only voter is irrelevant as an owner. */
    lcs_config_stops_claim(&s, 8);
    claim.stopped = 8; lcs_config_stops_observe(&s, 1, &claim);
    assert(!CHECK(0, 8, 2499));
    assert(CHECK(0, 8, 2500) == 1 && !verified);
    lcs_config_stops_process(&s, &cfg, 8, 2600); assert(!CHECK(0, 8, 9000)); /* It returned: wait for it. */
    lcs_config_stops_process(&s, &cfg, 0, 9000); assert(!CHECK(0, 8, 9499) && CHECK(0, 8, 9500) == 1);
    /* Another full member's verification covers every full member. */
    claim = (lcs_config_claims_t){.stopped = 8, .cleared = 8}; lcs_config_stops_observe(&s, 1, &claim);
    assert(!CHECK(0, 8, 9100));
    claim.cleared_verified = 1; lcs_config_stops_observe(&s, 1, &claim);
    assert(CHECK(0, 8, 9100) == 1 && verified && !CHECK(0, 9, 9100));
    /* A quorum-only member follows a full member, regardless of absences. */
    memset(&s, 0, sizeof(s)); lcs_config_stops_process(&s, &cfg, 0, 1);
    assert(!CHECK(2, 3, 99999));
    claim = (lcs_config_claims_t){.stopped = 3, .cleared = 2}; lcs_config_stops_observe(&s, 0, &claim);
    assert(!CHECK(2, 3, 99999));
    claim.cleared = 3; lcs_config_stops_observe(&s, 0, &claim); assert(CHECK(2, 3, 1) == 1 && !verified);
    claim.cleared_verified = 1; lcs_config_stops_observe(&s, 0, &claim); assert(CHECK(2, 3, 1) == 1 && verified);
#undef CHECK
    memset(&s, 0, sizeof(s)); s.failed = true;
    assert(lcs_config_stops_claims(&s).failed); lcs_config_stops_claim(&s, 2); assert(!lcs_config_stops_claims(&s).failed);
    lcs_config_stops_clear(&s, 2, false); claim = lcs_config_stops_claims(&s);
    assert(claim.stopped == 2 && claim.cleared == 2 && !claim.cleared_verified && lcs_config_claims_valid(&claim));
    lcs_config_stops_clear(&s, 2, true); assert(lcs_config_stops_claims(&s).cleared_verified);
    lcs_config_stops_clear(&s, 3, false); assert(!lcs_config_stops_claims(&s).cleared_verified);
    assert(!lcs_config_claims_valid(&(lcs_config_claims_t){.cleared_verified = 1}));
    assert(!lcs_config_claims_valid(&(lcs_config_claims_t){.stopped = UINT64_MAX}));
}

static void test_unverified_grant_hold(void)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.cfg.lease_ms = 60000; g_state.cfg.peer_timeout_ms = 1000; g_state.cfg.resource_count = 3;
    for (size_t i = 0; i < 3; i++) g_state.cfg.resources[i].birth_revision = 3 + i;
    assert(!resource_grant_held(2));
    peer_hold_new_resources(3, 0, false); assert(!resource_grant_held(2)); /* Nothing was replaced. */
    peer_hold_new_resources(4, 1, false);
    assert(!resource_grant_held(0) && !resource_grant_held(1) && resource_grant_held(2));
    assert(g_state.config_hold_until_ms >= lcs_now_ms() + 60000);
    peer_hold_new_resources(5, 1, false); assert(resource_grant_held(2)); /* An active hold cannot shrink. */
    peer_hold_new_resources(3, 1, false); assert(resource_grant_held(1) && !resource_grant_held(0));
    g_state.config_hold_until_ms = lcs_now_ms(); assert(!resource_grant_held(2));
    peer_hold_new_resources(4, 1, false); assert(resource_grant_held(2) && !resource_grant_held(1));
    peer_hold_new_resources(5, 1, true); assert(!resource_grant_held(2)); /* Everyone confirmed. */
    memset(&g_state, 0, sizeof(g_state));
}

static void test_live_projection_at_install(bool quorum_only)
{
    setup(quorum_only);
    lcs_config_bootstrap_t bootstrap; projection_open(&bootstrap);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    lcs_config_value_t second = successor(&first, true);
    memset(&g_state, 0, sizeof(g_state)); g_state.cfg = *runtime.base;
    g_state.self_index = quorum_only ? 2 : 0; g_state.instance_id = 100; g_state.resources[0].owner_node = -1;
    generation_cancellations = released_count = 0; generation_reload = false;
    owners_ready = true; invalid_owner_result = false;
    lcs_config_live_t live;
    assert(!lcs_config_live_init_with_projection(&live, -1, &coordinator, &bootstrap, owner_live, NULL));
    lcs_config_reconcile_init(&reconcile, &coordinator, lcs_config_live_ops(), &live);
    live_mode = true; forbid_io = true;
    assert(!lcs_config_reconcile_start(&reconcile)); until(LCS_CONFIG_RECONCILE_INSTALL);
    /* Seed the old projection even on a quorum-only member, whose INSTALL is
     * its first projection callback. Then learn a successor before installing 1. */
    (void)lcs_config_projection_step(&live.projection, &first, error, sizeof(error));
    projection_wait();
    assert(lcs_config_projection_step(&live.projection, &first, error, sizeof(error)) == 1);
    lcs_config_agreement_job_t checkpoint = {.action = LCS_CONFIG_CHECKPOINT, .ballot = 64, .voters = 3, .value = &second};
    strcpy(checkpoint.parent_digest, first.digest);
    assert(!lcs_config_coordinator_start_checkpoint(&coordinator, &checkpoint, error, sizeof(error)));
    projection_wait();
    assert(runtime.agreement.committed.revision == 2 && runtime.application.applied.revision == 1);
    assert(!unlinkat(bootstrap.snapshots.directory_fd, "resources.json", 0));
    assert(!symlinkat("../agreement.json", bootstrap.snapshots.directory_fd, "resources.json"));
    assert(!tick() && !live.installed && coordinator.storage.pid > 0);
    projection_wait();
    assert(tick() < 0 && reconcile.phase == LCS_CONFIG_RECONCILE_BLOCKED && !live.installed);
    assert(!generation_cancellations && !g_state.config_application_remapping && !coordinator.failed);
    assert(!unlinkat(bootstrap.snapshots.directory_fd, "resources.json", 0));
    assert(!lcs_config_reconcile_retry(&reconcile)); until(LCS_CONFIG_RECONCILE_ADMIT);
    projection_matches(&bootstrap, &second);
    assert(live.installed && generation_cancellations == 3 && runtime.application.applied.revision == 1);
    /* An exact install retry rechecks publication but does not close/remap twice. */
    lcs_config_reconcile_view_t view = {.old_config = &reconcile.configs[0], .target = &reconcile.configs[1],
        .plan = &reconcile.plan, .value = &reconcile.value, .attempt = reconcile.attempt};
    assert(lcs_config_live_ops()->install(&live, &view, error, sizeof(error)) == 1 && generation_cancellations == 3);
    until(LCS_CONFIG_RECONCILE_BEGIN);
    until(LCS_CONFIG_RECONCILE_ADMIT); assert(!tick()); live_synchronized(); until(LCS_CONFIG_RECONCILE_DONE);
    assert(runtime.application.applied.revision == 2 && generation_cancellations == 6);
    live_mode = false; memset(&g_state, 0, sizeof(g_state));
    projection_close(&bootstrap); lcs_config_value_clear(&first); lcs_config_value_clear(&second); cleanup();
}

static void test_live_admission_cancellation(unsigned fault)
{
    setup(false);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    memset(&g_state, 0, sizeof(g_state)); g_state.cfg = *runtime.base;
    g_state.self_index = 0; g_state.instance_id = 100; g_state.resources[0].owner_node = -1;
    generation_cancellations = released_count = 0; generation_reload = false;
    project_ready = owners_ready = true; invalid_owner_result = false;
    lcs_config_live_t live;
    assert(!lcs_config_live_init(&live, -1, project_live, owner_live, NULL));
    lcs_config_reconcile_init(&reconcile, &coordinator, lcs_config_live_ops(), &live);
    live_mode = true; forbid_io = true;
    assert(!lcs_config_reconcile_start(&reconcile)); until(LCS_CONFIG_RECONCILE_ADMIT);
    assert(!tick() && live.synchronizing && g_state.resource_generation_admitted);
    live_synchronized();
    lcs_config_value_t second = {0};
    if (!fault)
    {
        second = successor(&first, true);
        lcs_config_agreement_job_t checkpoint = {.action = LCS_CONFIG_CHECKPOINT, .ballot = 64, .voters = 3, .value = &second};
        strcpy(checkpoint.parent_digest, first.digest);
        assert(!lcs_config_coordinator_start_checkpoint(&coordinator, &checkpoint, error, sizeof(error)));
        until(LCS_CONFIG_RECONCILE_BEGIN);
    }
    else if (fault == 1) lcs_config_reconcile_stop(&reconcile);
    else if (fault == 2)
    {
        coordinator.failed = true;
        assert(tick() < 0 && reconcile.phase == LCS_CONFIG_RECONCILE_RECOVERY);
    }
    else
    {
        g_state.resource_generation.digest[0] ^= 1;
        assert(tick() < 0 && reconcile.phase == LCS_CONFIG_RECONCILE_BLOCKED);
    }
    assert(!live.synchronizing && !g_state.resource_generation_admitted && !g_state.voting_ready && !g_state.votes_seen);
    assert(g_state.config_application_fenced && g_state.config_application_remapping &&
        g_state.config_application_drain_mask == UINT32_MAX && !g_state.peers[1].initial_sync_complete);
    if (!fault || fault == 3)
    {
        if (fault == 3)
        { g_state.resource_generation.digest[0] ^= 1; assert(!lcs_config_reconcile_retry(&reconcile)); }
        until(LCS_CONFIG_RECONCILE_ADMIT);
        assert(!tick() && live.synchronizing && !g_state.voting_ready);
        live_synchronized(); until(LCS_CONFIG_RECONCILE_DONE);
        assert(!live.synchronizing && !g_state.config_application_fenced && !coordinator.application_owner);
        assert(runtime.application.applied.revision == (fault ? 1 : 2));
    }
    live_mode = false; memset(&g_state, 0, sizeof(g_state));
    lcs_config_value_clear(&first); lcs_config_value_clear(&second); cleanup();
}

/* mode 0: peer confirms; 1: peer reports failed cleanup, then repairs it;
 * 2: peer is unreachable; 3: local cleanup fails at the final check. */
static void test_live_stop_claims(unsigned mode)
{
    setup(false);
    lcs_config_bootstrap_t bootstrap; projection_open(&bootstrap);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    assert(!lcs_config_application_begin(&runtime.application, &runtime.agreement, error, sizeof(error)));
    assert(!lcs_config_application_finish(&runtime.application, first.digest, error, sizeof(error)));
    lcs_config_value_t second = successor(&first, true); learn(&second);
    memset(&g_state, 0, sizeof(g_state));
    uint64_t revision;
    assert(!lcs_resource_config_decode(first.document, first.length, runtime.base, &g_state.cfg, &revision, error, sizeof(error)));
    g_state.self_index = 0; g_state.instance_id = 100; g_state.resources[0].owner_node = -1;
    generation_cancellations = 0; generation_reload = false; released_count = 0;
    lcs_config_live_t live;
    assert(!lcs_config_live_init_with_stops(&live, -1, &coordinator, &bootstrap, &g_state.config_stops));
    lcs_config_reconcile_init(&reconcile, &coordinator, lcs_config_live_ops(), &live);
    live_mode = true; forbid_io = true; claims_announced = false;
    lcs_config_stops_process(&g_state.config_stops, &g_state.cfg, mode == 2 ? 0 : 2, lcs_now_ms());
    assert(!lcs_config_reconcile_start(&reconcile));
    until(LCS_CONFIG_RECONCILE_OWNERS);
    assert(!tick() && !live.installed && lcs_config_stops_claims(&g_state.config_stops).stopped == 2);
    assert(!g_state.config_application_remapping); /* Unrelated resources keep running while waiting. */
    lcs_config_claims_t claim = {.stopped = 1, .failed = mode == 1};
    if (mode == 1)
    {
        lcs_config_stops_observe(&g_state.config_stops, 1, &claim);
        /* Named for the operator, without a retry delay after its repair. */
        for (unsigned i = 0; i < 30; i++) assert(!tick());
        assert(reconcile.phase == LCS_CONFIG_RECONCILE_OWNERS && strstr(reconcile.error, "could not stop"));
    }
    if (mode == 2) g_state.config_stops.absent_since[1] = 1;
    else { claim = (lcs_config_claims_t){.stopped = 2}; lcs_config_stops_observe(&g_state.config_stops, 1, &claim); }
    until(LCS_CONFIG_RECONCILE_INSTALL);
    if (mode == 3)
    {
        /* A copy of another member's failed stop is not ours to judge. */
        g_state.resources[0].state = LCS_RES_STOP_FAILED; g_state.resources[0].owner_node = 1;
        assert(!tick() && reconcile.phase == LCS_CONFIG_RECONCILE_INSTALL);
        g_state.resources[0].owner_node = 0; g_state.resources[0].owner_instance_id = 100;
        assert(tick() < 0 && reconcile.phase == LCS_CONFIG_RECONCILE_BLOCKED && !live.installed && !generation_cancellations);
        assert(lcs_config_stops_claims(&g_state.config_stops).failed);
    }
    else
    {
        /* Peers must have been told before their sessions are closed. */
        for (unsigned i = 0; i < 30; i++) assert(!tick());
        assert(!live.installed && !generation_cancellations && g_state.config_stops.cleared == 2);
        assert(lcs_config_stops_claims(&g_state.config_stops).cleared_verified == (mode != 2));
        claims_announced = true;
        until(LCS_CONFIG_RECONCILE_ADMIT);
        assert(live.installed && generation_cancellations == 3);
        assert((g_state.config_hold_until_ms > lcs_now_ms()) == (mode == 2) && (mode != 2 || g_state.config_hold_after_revision == 1));
        assert(!tick()); live_synchronized(); until(LCS_CONFIG_RECONCILE_DONE);
    }
    live_mode = false; memset(&g_state, 0, sizeof(g_state));
    projection_close(&bootstrap);
    lcs_config_value_clear(&first); lcs_config_value_clear(&second); cleanup();
}

static void test_live_quorum_only_follows(void)
{
    setup(true);
    lcs_config_bootstrap_t bootstrap; projection_open(&bootstrap);
    lcs_config_value_t first = successor(&runtime.agreement.committed, false); learn(&first);
    memset(&g_state, 0, sizeof(g_state)); g_state.cfg = *runtime.base;
    g_state.self_index = 2; g_state.instance_id = 100; g_state.resources[0].owner_node = -1;
    generation_cancellations = 0; generation_reload = false; claims_announced = true;
    lcs_config_live_t live;
    assert(!lcs_config_live_init_with_stops(&live, -1, &coordinator, &bootstrap, &g_state.config_stops));
    lcs_config_reconcile_init(&reconcile, &coordinator, lcs_config_live_ops(), &live);
    live_mode = true; forbid_io = true;
    assert(!lcs_config_reconcile_start(&reconcile)); until(LCS_CONFIG_RECONCILE_OWNERS);
    for (unsigned i = 0; i < 100; i++) assert(!tick());
    assert(!live.installed && !generation_cancellations && !g_state.config_application_remapping);
    lcs_config_claims_t claim = {.stopped = 1, .cleared = 1};
    lcs_config_stops_observe(&g_state.config_stops, 0, &claim);
    until(LCS_CONFIG_RECONCILE_ADMIT); assert(live.installed && generation_cancellations == 3);
    live_mode = false; memset(&g_state, 0, sizeof(g_state));
    projection_close(&bootstrap); lcs_config_value_clear(&first); cleanup();
}

static void test_frozen_ini_drain(void)
{
    for (unsigned q = 0; q < 2; q++)
    {
        expanded_fixture = true; setup(q != 0); expanded_fixture = false;
        memset(&g_state, 0, sizeof(g_state)); g_state.cfg = *runtime.base;
        g_state.self_index = q ? 2 : 0; g_state.instance_id = 100;
        /* Supply the already durable freeze boundary, not initialization/vote
         * evidence. This test performs no disk writes while draining. */
        g_state.config_runtime.base = runtime.base;
        g_state.config_runtime.requires_recovery = true;
        g_state.config_runtime.activation = runtime.activation;
        g_state.config_runtime.activation.phase = LCS_CONFIG_ACTIVATION_FROZEN;
        g_state.config_runtime.activation.requests_required = true;
        g_state.config_bootstrap.initialization_locked = true;
        g_state.voting_ready = true; g_state.votes_seen = 3;
        freeze_mode = true; freeze_cancellations = released_count = 0; generation_reload = false;
        for (size_t i = 0; i < LCS_MAX_RESOURCES; i++)
        { g_state.resources[i].owner_node = -1; g_state.lease_grants[i].owner_node = -1; }
        for (size_t i = 0; i < 2; i++)
        {
            g_state.resources[i].epoch = 10 + i; g_state.lease_grants[i].promised_epoch = 40 + i;
            if (!q)
            {
                g_state.resources[i].owner_node = 0; g_state.resources[i].owner_instance_id = 100;
                g_state.resources[i].state = LCS_RES_ACTIVE; g_state.resources[i].lease_id = 500 + i;
                g_state.resources[i].lease_deadline_ms = 20000;
            }
        }
        g_state.resources[0].disabled = true; g_state.resources[0].disabled_generation = 9;
        strcpy(g_state.cfg.resources[0].address, "192.0.2.99/32");
        assert(lcs_config_live_freeze_drain(-1, error, sizeof(error)) < 0 && !freeze_cancellations && !released_count);
        g_state.cfg = *runtime.base;
        assert(!lcs_config_live_freeze_drain(-1, error, sizeof(error)) && !freeze_cancellations && !released_count);
        g_state.config_freeze_locks_confirmed = true;
        int result = lcs_config_live_freeze_drain(-1, error, sizeof(error));
        assert(g_state.config_application_fenced && g_state.config_application_remapping && !g_state.voting_ready && freeze_cancellations == 2);
        if (!q)
        {
            assert(!result && released_count == 1 && released[0] == 1); /* Dependent before parent. */
            g_state.resources[1].owner_node = -1; g_state.resources[1].owner_instance_id = 0;
            g_state.resources[1].state = LCS_RES_STOPPED; g_state.resources[1].lease_id = 0; g_state.resources[1].lease_deadline_ms = 0;
            g_state.resources[1].hook.type = LCS_HOOK_POST_STOP;
            assert(!lcs_config_live_freeze_drain(-1, error, sizeof(error)) && released_count == 1);
            g_state.resources[1].hook.type = LCS_HOOK_NONE;
            assert(!lcs_config_live_freeze_drain(-1, error, sizeof(error)) && released_count == 2 && released[1] == 0);
            g_state.resources[0].state = LCS_RES_STOP_FAILED;
            assert(lcs_config_live_freeze_drain(-1, error, sizeof(error)) < 0 && strstr(error, "cleanup failed") && !g_state.config_freeze_drained);
            g_state.resources[0].state = LCS_RES_STOPPED; g_state.resources[0].owner_node = -1;
            g_state.resources[0].owner_instance_id = 0; g_state.resources[0].lease_id = 0; g_state.resources[0].lease_deadline_ms = 0;
        }
        else assert(result == 1 && !released_count);
        g_state.resources[0].state = LCS_RES_CONFLICT;
        assert(lcs_config_live_freeze_drain(-1, error, sizeof(error)) < 0 && strstr(error, "conflict"));
        g_state.resources[0].state = LCS_RES_STOPPED;
        g_state.lease_grants[0].active = true;
        assert(!lcs_config_live_freeze_drain(-1, error, sizeof(error)) && !g_state.config_freeze_drained);
        g_state.lease_grants[0].active = false; g_state.lease_ops[0].active = true;
        assert(!lcs_config_live_freeze_drain(-1, error, sizeof(error)));
        g_state.lease_ops[0].active = false; g_state.resources[LCS_MAX_RESOURCES - 1].vip.pid = 555;
        assert(!lcs_config_live_freeze_drain(-1, error, sizeof(error)));
        g_state.resources[LCS_MAX_RESOURCES - 1].vip.pid = 0;
        assert(lcs_config_live_freeze_drain(-1, error, sizeof(error)) == 1 && g_state.config_freeze_drained && !*error);
        assert(freeze_cancellations == 2 && g_state.resources[0].epoch == 10 && g_state.lease_grants[0].promised_epoch == 40 &&
            g_state.resources[0].disabled && g_state.resources[0].disabled_generation == 9);
        assert(!g_state.resource_generation_enabled && !g_state.resource_generation_admitted);
        freeze_mode = false; memset(&g_state, 0, sizeof(g_state)); cleanup();
    }
}

int main(void)
{
    parent = getpid();
    test_frozen_ini_drain();
    test_order_and_blocked_barriers();
    test_pending_target_and_newer_checkpoint();
    test_checkpoint_during_admission();
    test_quorum_only_and_missing_adapters();
    test_uncertain_writes_and_shutdown();
    test_generation_installation_and_admission();
    test_live_drain_and_incarnation_remap();
    test_valid_lease_retention_during_remap();
    test_durable_projection();
    test_projection_cancellation();
    test_live_managed_projection(false);
    test_live_managed_projection(true);
    test_stop_claims();
    test_unverified_grant_hold();
    for (unsigned mode = 0; mode < 4; mode++) test_live_stop_claims(mode);
    test_live_quorum_only_follows();
    test_live_projection_at_install(false);
    test_live_projection_at_install(true);
    for (unsigned fault = 0; fault < 4; fault++) test_live_admission_cancellation(fault);
    puts("durable configuration reconciliation ordering and safety barriers unit tests passed");
    return 0;
}
