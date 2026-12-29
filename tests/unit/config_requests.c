// SPDX-License-Identifier: GPL-3.0-or-later
#include "config_requests.h"
#include "config_agreement_worker.h"
#include <signal.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <jansson.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static lcs_config_t base;
static lcs_config_store_t store;
static lcs_config_agreement_t agreement;
static lcs_config_requests_t history;
static char directory[96], error[256];
static unsigned fail_sync;
static unsigned crash_sync;
static bool forbid_sync;
static pid_t forbid_parent;
int __real_fsync(int fd);
int __wrap_fsync(int fd)
{
    assert(!forbid_sync && getpid() != forbid_parent);
    if (crash_sync && !--crash_sync) _exit(__real_fsync(fd) ? 78 : 77);
    if (fail_sync && !--fail_sync) { errno = EIO; return -1; }
    return __real_fsync(fd);
}
static lcs_config_value_t proposal(const char *id)
{
    lcs_config_t *configs = calloc(2, sizeof(*configs)); assert(configs);
    uint64_t revision; char *document; size_t length;
    assert(!lcs_resource_config_decode(agreement.committed.document, agreement.committed.length,
        &base, &configs[0], &revision, error, sizeof(error)));
    assert(!lcs_resource_config_assign_identities(&configs[0], revision, &configs[0], &configs[1], error, sizeof(error)));
    assert(!lcs_resource_config_encode(&configs[1], revision + 1, &document, &length, error, sizeof(error)));
    lcs_config_value_t value = {0};
    assert(!lcs_config_value_init(&value, &base, id, document, length, error, sizeof(error)));
    free(document); free(configs); return value;
}
static void learn(const lcs_config_value_t *value)
{
    assert(!lcs_config_agreement_learn(&agreement, agreement.committed.digest,
        value->revision * 32, 3, value, error, sizeof(error)));
}
static int reserve(const lcs_config_value_t *value)
{
    return lcs_config_requests_reserve(&history, &agreement, agreement.committed.revision,
        agreement.committed.digest, value, error, sizeof(error));
}
static void reopen(void)
{
    lcs_config_requests_close(&history);
    assert(!lcs_config_requests_open(&history, &store, &base, false, error, sizeof(error)));
}
static void setup(void)
{
    strcpy(directory, "/tmp/lcs-request-history.XXXXXX"); assert(mkdtemp(directory));
    char path[128]; snprintf(path, sizeof(path), "%s/node.conf", directory);
    FILE *file = fopen(path, "w"); assert(file);
    assert(fputs("[cluster]\nname = requests\nnode = node1\n"
        "[node node1]\nrole = full-member\naddress = 127.0.0.1\n"
        "[node node2]\nrole = full-member\naddress = 127.0.0.1\n"
        "[node node3]\nrole = quorum-only\naddress = 127.0.0.1\n"
        "[vip public]\naddress = 192.0.2.10/32\ninterface = lo\n", file) >= 0);
    assert(!fclose(file)); assert(!lcs_config_load(path, &base, error, sizeof(error))); assert(!unlink(path));
    assert(!lcs_config_store_open(&store, directory, error, sizeof(error)));
    assert(!lcs_config_agreement_open(&agreement, &store, &base, true, error, sizeof(error)));
    assert(lcs_config_requests_open(&history, &store, &base, false, error, sizeof(error)) < 0);
    assert(faccessat(store.directory_fd, "requests.json", F_OK, 0) < 0 && errno == ENOENT);
    assert(!lcs_config_requests_open(&history, &store, &base, true, error, sizeof(error)));
    assert(!history.count && !lcs_config_requests_find(&history, "missing"));
    assert(lcs_config_requests_observe(&history, &agreement, error, sizeof(error)) < 0);
}
static void identities_and_decisions(void)
{
    lcs_config_value_t first = proposal("request-a");
    char parent[LCS_CONFIG_DIGEST_SIZE]; strcpy(parent, agreement.committed.digest);
    assert(reserve(&first) == LCS_CONFIG_REQUEST_RECORDED);
    char *reserved; size_t reserved_length;
    assert(!lcs_config_requests_export(&history, &reserved, &reserved_length, error, sizeof(error)));
    forbid_sync = true;
    assert(reserve(&first) == LCS_CONFIG_REQUEST_EXISTS && history.count == 1);
    char wrong[LCS_CONFIG_DIGEST_SIZE]; memset(wrong, 'f', 64); wrong[64] = 0;
    assert(lcs_config_requests_reserve(&history, &agreement, 0, wrong, &first, error, sizeof(error)) == LCS_CONFIG_REQUEST_CONFLICT);
    forbid_sync = false;
    assert(!lcs_config_agreement_prepare(&agreement, 1, parent, 32, error, sizeof(error)));
    assert(!lcs_config_agreement_accept(&agreement, parent, 32, &first, error, sizeof(error)));
    assert(lcs_config_requests_observe(&history, &agreement, error, sizeof(error)) < 0);
    assert(!lcs_config_requests_find(&history, "request-a")->committed); /* Acceptance is not a decision. */
    learn(&first);
    assert(lcs_config_requests_observe(&history, &agreement, error, sizeof(error)) == LCS_CONFIG_REQUEST_RECORDED);
    assert(lcs_config_requests_find(&history, "request-a")->committed);
    forbid_sync = true;
    assert(lcs_config_requests_reserve(&history, &agreement, 0, parent, &first, error, sizeof(error)) == LCS_CONFIG_REQUEST_EXISTS);
    assert(lcs_config_requests_observe(&history, &agreement, error, sizeof(error)) == LCS_CONFIG_REQUEST_EXISTS);
    forbid_sync = false;
    lcs_config_requests_t *mirror = malloc(sizeof(*mirror)); assert(mirror); *mirror = history;
    assert(lcs_config_requests_import(mirror, reserved, reserved_length, error, sizeof(error)) < 0 && mirror->poisoned);
    assert(mirror->count == 1 && mirror->records[0].committed);
    free(reserved);
    reopen(); assert(history.count == 1 && history.records[0].committed);
    lcs_config_value_t reused = proposal("request-a");
    forbid_sync = true; assert(reserve(&reused) == LCS_CONFIG_REQUEST_CONFLICT); forbid_sync = false;
    lcs_config_value_clear(&reused);
    lcs_config_value_t second = proposal("request-b"); learn(&second);
    assert(lcs_config_requests_observe(&history, &agreement, error, sizeof(error)) == LCS_CONFIG_REQUEST_RECORDED);
    assert(history.count == 2 && history.records[1].committed);
    char *document; size_t length;
    assert(!lcs_config_requests_export(&history, &document, &length, error, sizeof(error)));
    *mirror = history; mirror->count = 0;
    forbid_sync = true; assert(!lcs_config_requests_import(mirror, document, length, error, sizeof(error))); forbid_sync = false;
    assert(mirror->count == 2 && mirror->records[1].committed);
    for (size_t size = 0; size < 3; size++)
    { *mirror = history; assert(lcs_config_requests_import(mirror, document, size, error, sizeof(error)) < 0 && mirror->poisoned); }
    free(document); free(mirror); lcs_config_value_clear(&first); lcs_config_value_clear(&second);
}
static void rewrite(json_t *root)
{
    json_object_del(root, "checksum");
    char *canonical = json_dumps(root, JSON_SORT_KEYS | JSON_COMPACT | JSON_ENSURE_ASCII); assert(canonical);
    unsigned char hash[SHA256_DIGEST_LENGTH]; assert(SHA256((unsigned char *)canonical, strlen(canonical), hash)); free(canonical);
    char digest[65]; const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(hash); i++) { digest[2*i] = hex[hash[i] >> 4]; digest[2*i+1] = hex[hash[i] & 15]; }
    digest[64] = 0; assert(!json_object_set_new(root, "checksum", json_string(digest)));
}
static void invalid_records(void)
{
    char *original; size_t length;
    assert(!lcs_config_requests_export(&history, &original, &length, error, sizeof(error)));
    lcs_config_requests_t *scratch = calloc(1, sizeof(*scratch)); assert(scratch);
    for (unsigned mode = 0; mode < 2; mode++)
    {
        json_error_t parser; json_t *root = json_loadb(original, length, 0, &parser); assert(root);
        json_t *records = json_object_get(root, "requests");
        if (!mode)
        {
            json_t *a = json_deep_copy(json_array_get(records, 0)), *b = json_deep_copy(json_array_get(records, 1));
            assert(a && b && !json_array_set_new(records, 0, b) && !json_array_set_new(records, 1, a));
        }
        else json_object_set_new(json_array_get(records, 0), "value_digest",
            json_string("ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"));
        rewrite(root); char *document = json_dumps(root, JSON_SORT_KEYS | JSON_COMPACT); assert(document);
        *scratch = history;
        assert(lcs_config_requests_import(scratch, document, strlen(document), error, sizeof(error)) < 0 && scratch->poisoned);
        assert(!strcmp(scratch->records[0].value_digest, history.records[0].value_digest));
        free(document); json_decref(root);
    }
    for (unsigned mode = 0; mode < 20; mode++)
    {
        json_error_t parser; json_t *root = json_loadb(original, length, 0, &parser); assert(root);
        json_t *records = json_object_get(root, "requests"), *entry = json_array_get(records, 0);
        if (mode == 0) json_object_set_new(root, "record_version", json_integer(4));
        if (mode == 1) json_object_set_new(root, "unknown", json_true());
        if (mode == 2) json_array_append(records, entry);
        if (mode == 3) json_object_set_new(entry, "request_id", json_string("bad/id"));
        if (mode == 4) json_object_set_new(entry, "request_id", json_stringn("a\0b", 3));
        if (mode == 5) json_object_set_new(entry, "base_revision", json_integer(INT64_MAX));
        if (mode == 6) json_object_set_new(entry, "base_digest", json_string("not-a-digest"));
        if (mode == 7) json_object_set_new(entry, "committed", json_integer(1));
        if (mode == 8) json_object_set_new(root, "member", json_string("node2"));
        if (mode == 9) json_object_set_new(root, "membership", json_string("foreign"));
        if (mode == 10) for (size_t i = 0; i < LCS_CONFIG_REQUEST_HISTORY_MAX; i++) json_array_append(records, entry);
        if (mode == 11) json_object_del(entry, "value_digest");
        if (mode == 13) { json_object_set_new(entry, "committed", json_false()); json_object_set_new(entry, "applied", json_true()); }
        if (mode == 14) json_object_set_new(entry, "applied", json_integer(1));
        if (mode == 15) json_object_del(entry, "applied");
        if (mode == 16) json_object_del(entry, "client_digest");
        if (mode == 17) json_object_set_new(entry, "client_digest", json_string("bad"));
        if (mode == 18) json_object_set_new(entry, "client_digest", json_integer(0));
        if (mode == 19) json_object_set_new(entry, "client_digest", json_stringn("a\0b", 3));
        rewrite(root);
        if (mode == 12) json_object_set_new(root, "checksum", json_string("bad"));
        char *document = json_dumps(root, JSON_SORT_KEYS | JSON_COMPACT); assert(document); json_decref(root);
        assert(!lcs_config_store_write(&store, "requests.json", document, strlen(document), error, sizeof(error)));
        assert(lcs_config_requests_open(scratch, &store, &base, true, error, sizeof(error)) < 0);
        char *after; size_t after_length;
        assert(!lcs_config_store_read(&store, "requests.json", &after, &after_length, LCS_CONFIG_REQUEST_RECORD_MAX, error, sizeof(error)));
        assert(after_length == strlen(document) && !memcmp(after, document, after_length));
        free(after); free(document);
    }
    assert(!lcs_config_store_write(&store, "requests.json", original, length, error, sizeof(error))); free(original);
    assert(!renameat(store.directory_fd, "requests.json", store.directory_fd, "saved"));
    assert(!symlinkat("agreement.json", store.directory_fd, "requests.json"));
    assert(lcs_config_requests_open(scratch, &store, &base, true, error, sizeof(error)) < 0);
    assert(!unlinkat(store.directory_fd, "requests.json", 0));
    assert(!renameat(store.directory_fd, "saved", store.directory_fd, "requests.json"));
    free(scratch); reopen();
}
static void failures_and_capacity(void)
{
    lcs_config_value_t value = proposal("uncertain");
    pid_t child = fork(); assert(child >= 0);
    if (!child) { crash_sync = 1; (void)reserve(&value); _exit(1); }
    int child_status; assert(waitpid(child, &child_status, 0) == child && WIFEXITED(child_status) && WEXITSTATUS(child_status) == 77);
    reopen(); assert(history.count == 2 && !lcs_config_requests_find(&history, "uncertain"));
    fail_sync = 1; assert(reserve(&value) < 0 && history.poisoned && history.count == 2);
    assert(reserve(&value) < 0); reopen(); assert(history.count == 2);
    fail_sync = 2; assert(reserve(&value) < 0 && history.poisoned && history.count == 2);
    reopen(); assert(history.count == 3 && !history.records[2].committed);
    learn(&value); fail_sync = 2;
    assert(lcs_config_requests_observe(&history, &agreement, error, sizeof(error)) < 0 && history.poisoned);
    reopen(); assert(history.records[2].committed); lcs_config_value_clear(&value);
    value = proposal("worker-result"); child = fork(); assert(child >= 0);
    if (!child) _exit(reserve(&value) == LCS_CONFIG_REQUEST_RECORDED ? 0 : 1);
    assert(waitpid(child, &child_status, 0) == child && WIFEXITED(child_status) && !WEXITSTATUS(child_status));
    assert(history.count == 3); /* A child write alone does not publish parent state. */
    char *document; size_t length;
    assert(!lcs_config_store_read(&store, "requests.json", &document, &length, LCS_CONFIG_REQUEST_RECORD_MAX, error, sizeof(error)));
    forbid_sync = true; assert(!lcs_config_requests_import(&history, document, length, error, sizeof(error))); forbid_sync = false;
    assert(history.count == 4 && lcs_config_requests_find(&history, "worker-result")); free(document); lcs_config_value_clear(&value);
    value = proposal("crash-after"); child = fork(); assert(child >= 0);
    if (!child) { crash_sync = 2; (void)reserve(&value); _exit(1); }
    assert(waitpid(child, &child_status, 0) == child && WIFEXITED(child_status) && WEXITSTATUS(child_status) == 77);
    assert(history.count == 4); reopen(); assert(history.count == 5 && lcs_config_requests_find(&history, "crash-after"));
    lcs_config_value_clear(&value);
    while (history.count < LCS_CONFIG_REQUEST_HISTORY_MAX)
    {
        char id[32]; snprintf(id, sizeof(id), "reserved-%zu", history.count);
        value = proposal(id); assert(reserve(&value) == LCS_CONFIG_REQUEST_RECORDED); lcs_config_value_clear(&value);
    }
    value = proposal("reserved-127"); forbid_sync = true;
    assert(reserve(&value) == LCS_CONFIG_REQUEST_EXISTS); forbid_sync = false;
    learn(&value);
    assert(lcs_config_requests_observe(&history, &agreement, error, sizeof(error)) == LCS_CONFIG_REQUEST_RECORDED);
    lcs_config_value_clear(&value); reopen(); assert(history.count == LCS_CONFIG_REQUEST_HISTORY_MAX && history.records[127].committed);
    /* A full history forgets its oldest finished entry, one for each new one. A
     * worker's result which drops anything else is refused. */
    char oldest[LCS_CONFIG_REQUEST_MAX + 1], second[LCS_CONFIG_REQUEST_MAX + 1];
    strcpy(oldest, history.records[0].id); strcpy(second, history.records[1].id);
    lcs_config_requests_t before = history;
    value = proposal("overflow"); assert(reserve(&value) == LCS_CONFIG_REQUEST_RECORDED);
    assert(history.count == LCS_CONFIG_REQUEST_HISTORY_MAX && !lcs_config_requests_find(&history, oldest));
    assert(lcs_config_requests_find(&history, second) && lcs_config_requests_find(&history, "reserved-127")->committed);
    assert(!strcmp(history.records[127].id, "overflow")); lcs_config_value_clear(&value);
    lcs_config_requests_t after = history;
    assert(!lcs_config_requests_export(&after, &document, &length, error, sizeof(error)));
    history = before; assert(!lcs_config_requests_import(&history, document, length, error, sizeof(error))); free(document);
    memmove(&after.records[0], &after.records[1], 126 * sizeof(after.records[0]));
    strcpy(after.records[126].id, "invented-a"); strcpy(after.records[127].id, "invented-b");
    assert(!lcs_config_requests_export(&after, &document, &length, error, sizeof(error)));
    history = before; assert(lcs_config_requests_import(&history, document, length, error, sizeof(error)) && history.poisoned); free(document);
    reopen(); assert(!strcmp(history.records[127].id, "overflow"));
    /* Even when every entry is an unfinished attempt, the next one fits; the
     * current decision is never forgotten. */
    for (unsigned i = 0; i < 2 * LCS_CONFIG_REQUEST_HISTORY_MAX; i++)
    {
        char id[32]; snprintf(id, sizeof(id), "attempt-%u", i);
        value = proposal(id); assert(reserve(&value) == LCS_CONFIG_REQUEST_RECORDED); lcs_config_value_clear(&value);
    }
    assert(history.count == LCS_CONFIG_REQUEST_HISTORY_MAX && lcs_config_requests_find(&history, "reserved-127")->committed);
    assert(lcs_config_requests_find(&history, "attempt-255") && !lcs_config_requests_find(&history, "attempt-0"));
    reopen();
    struct stat status; assert(!fstatat(store.directory_fd, "requests.json", &status, 0) && (status.st_mode & 0777) == 0600);
}
static int finish_worker(lcs_config_agreement_worker_t *worker, int *operation)
{
    int result = 0;
    for (unsigned i = 0; i < 10000 && !result; i++)
    {
        result = lcs_config_agreement_worker_poll(worker, &agreement, operation, error, sizeof(error));
        if (!result) usleep(1000);
    }
    assert(result && !worker->pid);
    return result;
}
static void serialized_worker(void)
{
    lcs_config_agreement_worker_t worker;
    lcs_config_agreement_worker_init(&worker);
    lcs_config_value_t value = proposal("serialized-request");
    size_t before = history.count;
    lcs_config_agreement_job_t job = { .action = LCS_CONFIG_REQUEST_RESERVE,
        .revision = agreement.committed.revision, .value = &value };
    strcpy(job.parent_digest, agreement.committed.digest);
    assert(lcs_config_agreement_worker_start(&worker, &agreement, &job, error, sizeof(error)) < 0);
    forbid_parent = getpid();
    assert(!lcs_config_agreement_worker_start_requests(&worker, &agreement, &history, &job, error, sizeof(error)));
    assert(history.count == before); /* No publication before durable completion. */
    lcs_config_agreement_job_t prepare = { .action = LCS_CONFIG_PREPARE };
    assert(lcs_config_agreement_worker_start(&worker, &agreement, &prepare, error, sizeof(error)) == 1);
    assert(lcs_config_agreement_worker_start_requests(&worker, &agreement, &history, &job, error, sizeof(error)) == 1);
    int operation = -99;
    assert(finish_worker(&worker, &operation) == 1 && operation == LCS_CONFIG_REQUEST_RECORDED);
    assert(history.count == before + 1 && !history.records[before].committed);
    assert(!lcs_config_agreement_worker_start_requests(&worker, &agreement, &history, &job, error, sizeof(error)));
    assert(finish_worker(&worker, &operation) == 1 && operation == LCS_CONFIG_REQUEST_EXISTS);
    memset(job.parent_digest, 'f', 64); job.parent_digest[64] = 0;
    assert(!lcs_config_agreement_worker_start_requests(&worker, &agreement, &history, &job, error, sizeof(error)));
    assert(finish_worker(&worker, &operation) == 1 && operation == LCS_CONFIG_REQUEST_CONFLICT);
    assert(!history.poisoned && !agreement.poisoned);
    forbid_parent = 0;
    learn(&value);
    job.action = LCS_CONFIG_REQUEST_OBSERVE;
    forbid_parent = getpid();
    assert(!lcs_config_agreement_worker_start_requests(&worker, &agreement, &history, &job, error, sizeof(error)));
    assert(!history.records[before].committed);
    assert(finish_worker(&worker, &operation) == 1 && operation == LCS_CONFIG_REQUEST_RECORDED);
    assert(history.records[before].committed);
    forbid_parent = 0;
    lcs_config_value_clear(&value);
    value = proposal("crashed-worker"); job.action = LCS_CONFIG_REQUEST_RESERVE;
    job.revision = agreement.committed.revision; strcpy(job.parent_digest, agreement.committed.digest); job.value = &value;
    fail_sync = 1;
    assert(!lcs_config_agreement_worker_start_requests(&worker, &agreement, &history, &job, error, sizeof(error)));
    fail_sync = 0;
    assert(finish_worker(&worker, &operation) < 0 && history.poisoned && agreement.poisoned);
    assert(history.count == before + 1);
    lcs_config_agreement_close(&agreement);
    assert(!lcs_config_agreement_open(&agreement, &store, &base, false, error, sizeof(error)));
    reopen(); assert(!lcs_config_requests_find(&history, "crashed-worker"));
    crash_sync = 2; /* Durable rename may have happened, but no complete handoff. */
    assert(!lcs_config_agreement_worker_start_requests(&worker, &agreement, &history, &job, error, sizeof(error)));
    crash_sync = 0;
    assert(finish_worker(&worker, &operation) < 0 && history.poisoned && agreement.poisoned);
    assert(history.count == before + 1); /* Do not guess a crashed child's outcome. */
    lcs_config_agreement_close(&agreement);
    assert(!lcs_config_agreement_open(&agreement, &store, &base, false, error, sizeof(error)));
    reopen(); assert(lcs_config_requests_find(&history, "crashed-worker"));
    assert(!lcs_config_agreement_worker_start_requests(&worker, &agreement, &history, &job, error, sizeof(error)));
    lcs_config_agreement_worker_cancel(&worker, &agreement);
    if (worker.pid) assert(finish_worker(&worker, &operation) < 0);
    assert(history.poisoned && agreement.poisoned);
    lcs_config_agreement_close(&agreement);
    assert(!lcs_config_agreement_open(&agreement, &store, &base, false, error, sizeof(error)));
    reopen(); lcs_config_value_clear(&value);
}
static void runtime_recovery(void)
{
    lcs_config_application_t application = {0};
    lcs_config_runtime_t runtime = {0};
    assert(!lcs_config_application_open(&application, &agreement, true, error, sizeof(error)));
    lcs_config_value_t value = proposal("recovered-request");
    assert(!reserve(&value)); learn(&value);
    /* Crash after LEARN but before observation: do not invent a committed bit. */
    forbid_sync = true;
    assert(!lcs_config_runtime_open(&runtime, &store, &base, error, sizeof(error)));
    assert(runtime.requires_recovery && runtime.requests.count == 1 && !runtime.requests.records[0].committed);
    assert(runtime.requests.base == runtime.base && runtime.requests.store == &store);
    lcs_config_runtime_close(&runtime); forbid_sync = false;
    assert(!lcs_config_requests_observe(&history, &agreement, error, sizeof(error)));
    lcs_config_value_clear(&value); value = proposal("accepted-request");
    assert(!reserve(&value));
    assert(!lcs_config_agreement_accept(&agreement, agreement.committed.digest, 64, &value, error, sizeof(error)));
    char *original; size_t length;
    assert(!lcs_config_requests_export(&history, &original, &length, error, sizeof(error)));
    forbid_sync = true;
    assert(!lcs_config_runtime_open(&runtime, &store, &base, error, sizeof(error)));
    assert(runtime.requests.count == 2 && runtime.requests.records[0].committed && !runtime.requests.records[1].committed);
    lcs_config_runtime_close(&runtime); forbid_sync = false;
    for (unsigned mode = 0; mode < 6; mode++)
    {
        lcs_config_requests_t *bad = malloc(sizeof(*bad)); assert(bad); *bad = history;
        if (mode == 0) bad->records[1].base_revision++;
        if (mode == 1) memset(bad->records[1].base_digest, 'f', 64);
        if (mode == 2) memset(bad->records[1].value_digest, 'f', 64);
        if (mode == 3) memset(bad->records[0].value_digest, 'f', 64);
        if (mode == 4) bad->records[1].committed = true;
        if (mode == 5) { bad->records[0].committed = false; memset(bad->records[0].value_digest, 'f', 64); }
        char *document; size_t size;
        assert(!lcs_config_requests_export(bad, &document, &size, error, sizeof(error))); free(bad);
        assert(!lcs_config_store_write(&store, "requests.json", document, size, error, sizeof(error)));
        forbid_sync = true;
        if (mode == 2 || mode == 5)
        {
            /* Another use of the ID of the accepted or agreed change is only forgotten. */
            assert(!lcs_config_runtime_open(&runtime, &store, &base, error, sizeof(error)));
            assert(runtime.requests.count == 1);
            assert(!strcmp(runtime.requests.records[0].id, mode == 2 ? "recovered-request" : "accepted-request"));
            lcs_config_runtime_close(&runtime);
        }
        else
        {
            assert(lcs_config_runtime_open(&runtime, &store, &base, error, sizeof(error)) < 0);
            assert(strstr(error, "contradict") && !runtime.base && !runtime.requests.store);
        }
        forbid_sync = false;
        char *after; size_t after_size;
        assert(!lcs_config_store_read(&store, "requests.json", &after, &after_size, LCS_CONFIG_REQUEST_RECORD_MAX, error, sizeof(error)));
        assert(size == after_size && !memcmp(document, after, size)); free(document); free(after);
    }
    assert(!lcs_config_store_write(&store, "requests.json", "{}", 2, error, sizeof(error)));
    forbid_sync = true;
    assert(lcs_config_runtime_open(&runtime, &store, &base, error, sizeof(error)) < 0 && !runtime.base);
    forbid_sync = false;
    assert(!lcs_config_store_write(&store, "requests.json", original, length, error, sizeof(error))); free(original);
    assert(!renameat(store.directory_fd, "requests.json", store.directory_fd, "requests.saved"));
    forbid_sync = true;
    assert(!lcs_config_runtime_open(&runtime, &store, &base, error, sizeof(error)));
    assert(runtime.requires_recovery && !runtime.requests.store); lcs_config_runtime_close(&runtime);
    assert(faccessat(store.directory_fd, "requests.json", F_OK, 0) < 0 && errno == ENOENT);
    forbid_sync = false;
    assert(!symlinkat("requests.saved", store.directory_fd, "requests.json"));
    assert(lcs_config_runtime_open(&runtime, &store, &base, error, sizeof(error)) < 0);
    assert(!unlinkat(store.directory_fd, "requests.json", 0));
    assert(!renameat(store.directory_fd, "requests.saved", store.directory_fd, "requests.json"));
    assert(!renameat(store.directory_fd, "agreement.json", store.directory_fd, "agreement.saved"));
    assert(!renameat(store.directory_fd, "application.json", store.directory_fd, "application.saved"));
    forbid_sync = true;
    assert(lcs_config_runtime_open(&runtime, &store, &base, error, sizeof(error)) < 0 && strstr(error, "orphan"));
    forbid_sync = false;
    assert(!renameat(store.directory_fd, "agreement.saved", store.directory_fd, "agreement.json"));
    assert(!renameat(store.directory_fd, "application.saved", store.directory_fd, "application.json"));
    lcs_config_value_clear(&value); lcs_config_application_close(&application);
    assert(!unlinkat(store.directory_fd, "application.json", 0));
}
static void reopen_agreement(void)
{
    lcs_config_agreement_close(&agreement);
    assert(!lcs_config_agreement_open(&agreement, &store, &base, false, error, sizeof(error)));
}
static void request_open_worker(void)
{
    lcs_config_agreement_worker_t worker;
    lcs_config_agreement_worker_init(&worker);
    lcs_config_requests_close(&history);
    assert(!unlinkat(store.directory_fd, "requests.json", 0));
    int operation = -99;
    forbid_parent = getpid();
    assert(!lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, false, error, sizeof(error)));
    assert(!history.store && !history.poisoned);
    assert(finish_worker(&worker, &operation) < 0 && history.poisoned && agreement.poisoned);
    forbid_parent = 0; reopen_agreement(); lcs_config_requests_close(&history);
    assert(faccessat(store.directory_fd, "requests.json", F_OK, 0) < 0 && errno == ENOENT);
    forbid_parent = getpid();
    assert(!lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)));
    assert(!history.store);
    assert(lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)) == 1);
    lcs_config_agreement_job_t job = { .action = LCS_CONFIG_PREPARE };
    assert(lcs_config_agreement_worker_start(&worker, &agreement, &job, error, sizeof(error)) == 1);
    assert(finish_worker(&worker, &operation) == 1 && !operation && history.store == &store && !history.count);
    forbid_parent = 0;
    assert(lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)) < 0);
    lcs_config_value_t value = proposal("open-recovery");
    assert(!reserve(&value)); learn(&value);
    assert(!lcs_config_requests_observe(&history, &agreement, error, sizeof(error)));
    char *original; size_t length;
    assert(!lcs_config_requests_export(&history, &original, &length, error, sizeof(error)));
    lcs_config_requests_close(&history);
    forbid_sync = true;
    assert(!lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)));
    assert(finish_worker(&worker, &operation) == 1 && !operation);
    assert(history.count == 1 && history.records[0].committed);
    forbid_sync = false;
    /* A stale parent must not authorize opening against newer disk promises. */
    lcs_config_agreement_t disk = {0};
    assert(!lcs_config_agreement_open(&disk, &store, &base, false, error, sizeof(error)));
    assert(!lcs_config_agreement_prepare(&disk, 2, disk.committed.digest, 64, error, sizeof(error)));
    lcs_config_agreement_close(&disk); lcs_config_requests_close(&history);
    assert(!lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)));
    assert(finish_worker(&worker, &operation) < 0 && history.poisoned && agreement.poisoned);
    reopen_agreement(); lcs_config_requests_close(&history);
    assert(!unlinkat(store.directory_fd, "requests.json", 0));
    assert(!lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)));
    assert(finish_worker(&worker, &operation) < 0 && history.poisoned && agreement.poisoned);
    assert(faccessat(store.directory_fd, "requests.json", F_OK, 0) < 0 && errno == ENOENT);
    reopen_agreement(); lcs_config_requests_close(&history);
    assert(!lcs_config_store_write(&store, "requests.json", "{}", 2, error, sizeof(error)));
    assert(!lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)));
    assert(finish_worker(&worker, &operation) < 0 && history.poisoned && agreement.poisoned);
    reopen_agreement(); lcs_config_requests_close(&history);
    assert(!lcs_config_store_write(&store, "requests.json", original, length, error, sizeof(error)));
    assert(!lcs_config_requests_recover(&history, &agreement, false, error, sizeof(error)));
    free(original); lcs_config_value_clear(&value);
}
static void request_open_failure(unsigned mode)
{
    lcs_config_agreement_worker_t worker;
    lcs_config_agreement_worker_init(&worker);
    lcs_config_requests_close(&history);
    assert(!unlinkat(store.directory_fd, "requests.json", 0));
    if (mode < 2) fail_sync = mode + 1;
    else if (mode < 4) crash_sync = mode - 1;
    int operation = -99;
    forbid_parent = getpid();
    assert(!lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)));
    fail_sync = crash_sync = 0;
    if (mode == 4) lcs_config_agreement_worker_cancel(&worker, &agreement);
    if (worker.pid) assert(finish_worker(&worker, &operation) < 0);
    assert(history.poisoned && !history.store && agreement.poisoned);
    forbid_parent = 0; reopen_agreement(); lcs_config_requests_close(&history);
    assert(!lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)));
    assert(finish_worker(&worker, &operation) == 1 && !operation && !history.count);
}
static void request_open_refuses_promise(void)
{
    lcs_config_agreement_worker_t worker;
    lcs_config_agreement_worker_init(&worker);
    assert(!lcs_config_agreement_prepare(&agreement, 1, agreement.committed.digest, 32, error, sizeof(error)));
    lcs_config_requests_close(&history);
    assert(!unlinkat(store.directory_fd, "requests.json", 0));
    int operation;
    assert(!lcs_config_agreement_worker_open_requests(&worker, &agreement, &history, true, error, sizeof(error)));
    assert(finish_worker(&worker, &operation) < 0 && agreement.poisoned && history.poisoned);
    assert(faccessat(store.directory_fd, "requests.json", F_OK, 0) < 0 && errno == ENOENT);
    reopen_agreement(); lcs_config_requests_close(&history);
    /* Restore the known pre-promise empty fixture explicitly for cleanup. */
    assert(!lcs_config_requests_open(&history, &store, &base, true, error, sizeof(error)));
}
static void query_facts(void)
{
    lcs_config_request_view_t view;
    forbid_sync = true;
    assert(!lcs_config_requests_query(NULL, "missing", &view) && view.history == LCS_CONFIG_HISTORY_UNAVAILABLE);
    assert(lcs_config_requests_query(&history, "bad/id", &view) < 0);
    assert(!lcs_config_requests_query(&history, "missing", &view) && view.history == LCS_CONFIG_HISTORY_AVAILABLE && !view.state);
    forbid_sync = false;
    lcs_config_value_t value = proposal("query-fact"); assert(!reserve(&value));
    forbid_sync = true;
    assert(!lcs_config_requests_query(&history, value.request_id, &view) && view.state == LCS_CONFIG_REQUEST_RESERVED);
    assert(!strcmp(view.value_digest, value.digest) && view.base_revision == 0);
    forbid_sync = false; learn(&value); forbid_sync = true;
    /* A learned decision that has not reached this journal is not fabricated. */
    assert(!lcs_config_requests_query(&history, value.request_id, &view) && view.state == LCS_CONFIG_REQUEST_RESERVED);
    forbid_sync = false; assert(!lcs_config_requests_observe(&history, &agreement, error, sizeof(error))); forbid_sync = true;
    assert(!lcs_config_requests_query(&history, value.request_id, &view) && view.state == LCS_CONFIG_REQUEST_COMMITTED);
    history.poisoned = true;
    assert(!lcs_config_requests_query(&history, value.request_id, &view) && view.history == LCS_CONFIG_HISTORY_RECOVERY && !view.state);
    assert(!view.base_revision && !*view.base_digest && !*view.value_digest);
    history.poisoned = false; forbid_sync = false; reopen(); forbid_sync = true;
    assert(!lcs_config_requests_query(&history, value.request_id, &view) && view.state == LCS_CONFIG_REQUEST_COMMITTED);
    forbid_sync = false; lcs_config_value_clear(&value);
}
static void applied_outcomes(void)
{
    lcs_config_application_t application = {0};
    assert(!lcs_config_application_open(&application, &agreement, true, error, sizeof(error)));
    char *old_catalog; size_t old_length;
    assert(!lcs_config_application_export(&application, &old_catalog, &old_length, error, sizeof(error)));
    lcs_config_value_t value = proposal("admitted-request"); assert(!reserve(&value)); learn(&value);
    assert(!lcs_config_requests_observe(&history, &agreement, error, sizeof(error)));
    lcs_config_request_admission_t receipt = {.issuer = &application, .attempt = 1, .revision = 1};
    strcpy(receipt.digest, value.digest);
    assert(lcs_config_requests_apply(&history, &agreement, &application, &receipt, error, sizeof(error)) < 0);
    assert(!lcs_config_application_begin(&application, &agreement, error, sizeof(error)));
    assert(lcs_config_requests_apply(&history, &agreement, &application, &receipt, error, sizeof(error)) < 0);
    assert(!lcs_config_application_finish(&application, value.digest, error, sizeof(error)));
    receipt.attempt = 0;
    assert(lcs_config_requests_apply(&history, &agreement, &application, &receipt, error, sizeof(error)) < 0);
    receipt.attempt = 1;
    char *before; size_t before_length;
    assert(!lcs_config_requests_export(&history, &before, &before_length, error, sizeof(error)));
    lcs_config_agreement_worker_t worker; lcs_config_agreement_worker_init(&worker);
    lcs_config_agreement_job_t job = {.action = LCS_CONFIG_REQUEST_APPLY,
        .admission_catalog = &application, .admission = &receipt};
    forbid_parent = getpid();
    assert(!lcs_config_agreement_worker_start_requests(&worker, &agreement, &history, &job, error, sizeof(error)));
    assert(!history.records[0].applied); int operation;
    assert(finish_worker(&worker, &operation) == 1 && !operation && history.records[0].applied);
    forbid_parent = 0;
    lcs_config_requests_t *mirror = malloc(sizeof(*mirror)); assert(mirror); *mirror = history;
    assert(lcs_config_requests_import(mirror, before, before_length, error, sizeof(error)) < 0 && mirror->poisoned);
    free(mirror); free(before);
    forbid_sync = true;
    assert(lcs_config_requests_apply(&history, &agreement, &application, &receipt, error, sizeof(error)) == LCS_CONFIG_REQUEST_EXISTS);
    lcs_config_request_view_t view;
    assert(!lcs_config_requests_query(&history, value.request_id, &view) && view.state == LCS_CONFIG_REQUEST_APPLIED);
    forbid_sync = false; reopen(); assert(history.records[0].applied);
    char *current_catalog; size_t current_length;
    assert(!lcs_config_application_export(&application, &current_catalog, &current_length, error, sizeof(error)));
    assert(!lcs_config_store_write(&store, "application.json", old_catalog, old_length, error, sizeof(error)));
    lcs_config_runtime_t recovered = {0};
    assert(lcs_config_runtime_open(&recovered, &store, &base, error, sizeof(error)) < 0 && !recovered.base);
    assert(strstr(error, "applied catalog"));
    assert(!lcs_config_store_write(&store, "application.json", current_catalog, current_length, error, sizeof(error)));
    free(current_catalog); free(old_catalog);
    assert(!lcs_config_runtime_open(&recovered, &store, &base, error, sizeof(error)));
    assert(recovered.requests.records[0].applied); lcs_config_runtime_close(&recovered);
    /* Format-1 history remains readable, but catalog state cannot invent an
     * admission which that old history did not record. No read-time rewrite. */
    char *document; size_t length;
    assert(!lcs_config_requests_export(&history, &document, &length, error, sizeof(error)));
    json_error_t parse; json_t *root = json_loadb(document, length, 0, &parse); assert(root); free(document);
    json_object_set_new(root, "record_version", json_integer(1));
    json_object_del(json_array_get(json_object_get(root, "requests"), 0), "applied");
    json_object_del(json_array_get(json_object_get(root, "requests"), 0), "client_digest"); rewrite(root);
    document = json_dumps(root, JSON_SORT_KEYS | JSON_COMPACT); assert(document); json_decref(root);
    assert(!lcs_config_store_write(&store, "requests.json", document, strlen(document), error, sizeof(error)));
    free(document); reopen();
    assert(history.records[0].committed && !history.records[0].applied);
    assert(!lcs_config_requests_check_application(&history, &application, error, sizeof(error)));
    lcs_config_value_clear(&value); lcs_config_application_close(&application);
    assert(!unlinkat(store.directory_fd, "application.json", 0));
}
static void applied_sync_failure(unsigned boundary)
{
    lcs_config_application_t application = {0};
    assert(!lcs_config_application_open(&application, &agreement, true, error, sizeof(error)));
    lcs_config_value_t value = proposal("uncertain-admission"); learn(&value);
    assert(!lcs_config_requests_observe(&history, &agreement, error, sizeof(error)));
    assert(!lcs_config_application_begin(&application, &agreement, error, sizeof(error)));
    assert(!lcs_config_application_finish(&application, value.digest, error, sizeof(error)));
    lcs_config_request_admission_t receipt = {.issuer = &application, .attempt = 1, .revision = 1};
    strcpy(receipt.digest, value.digest); fail_sync = boundary;
    assert(lcs_config_requests_apply(&history, &agreement, &application, &receipt, error, sizeof(error)) < 0);
    assert(history.poisoned && !history.records[0].applied);
    fail_sync = 0; reopen(); assert(history.records[0].applied == (boundary == 2));
    lcs_config_value_clear(&value); lcs_config_application_close(&application);
    assert(!unlinkat(store.directory_fd, "application.json", 0));
}
static void client_descriptors(void)
{
    const char *args[] = {"resource", "update", "public", "address=192.0.2.11/32"};
    char first[65], again[65], changed[65], parent[65]; strcpy(parent, agreement.committed.digest);
    assert(!lcs_config_requests_client_digest(&base, "client-edit", 0, parent, 4, args, first, error, sizeof(error)));
    assert(!lcs_config_requests_client_digest(&base, "client-edit", 0, parent, 4, args, again, error, sizeof(error)));
    assert(!strcmp(first, again));
    args[3] = "address=192.0.2.12/32";
    assert(!lcs_config_requests_client_digest(&base, "client-edit", 0, parent, 4, args, changed, error, sizeof(error)));
    assert(strcmp(first, changed));
    assert(!lcs_config_requests_client_digest(&base, "different-id", 0, parent, 4, args, again, error, sizeof(error)));
    assert(strcmp(changed, again));
    assert(!lcs_config_requests_client_digest(&base, "client-edit", 1, parent, 4, args, again, error, sizeof(error)));
    assert(strcmp(changed, again));
    args[3] = "pre_start=/caf\xe9";
    assert(!lcs_config_requests_client_digest(&base, "client-edit", 0, parent, 4, args, first, error, sizeof(error)));
    args[3] = "pre_start=/caf\xe8";
    assert(!lcs_config_requests_client_digest(&base, "client-edit", 0, parent, 4, args, again, error, sizeof(error)));
    assert(strcmp(first, again));
    char huge[65537]; memset(huge, 'a', sizeof(huge)); huge[65536] = 0;
    const char *large[] = {huge}, *invalid[] = {NULL};
    assert(lcs_config_requests_client_digest(&base, "client-edit", 0, parent, 1, large, again, error, sizeof(error)) < 0);
    assert(lcs_config_requests_client_digest(&base, "client-edit", 0, parent, 1, invalid, again, error, sizeof(error)) < 0);
    assert(lcs_config_requests_client_digest(&base, "client-edit", 0, parent, 129, args, again, error, sizeof(error)) < 0);
    const char input[] = "{}", whitespace[] = "{}\n";
    char import_a[65], import_b[65];
    assert(!lcs_config_requests_import_client_digest(&base, "import-id", 0, parent, input, sizeof(input) - 1, import_a, error, sizeof(error)));
    assert(!lcs_config_requests_import_client_digest(&base, "import-id", 0, parent, input, sizeof(input) - 1, import_b, error, sizeof(error)));
    assert(!strcmp(import_a, import_b));
    assert(!lcs_config_requests_import_client_digest(&base, "import-id", 0, parent, whitespace, sizeof(whitespace) - 1, import_b, error, sizeof(error)));
    assert(strcmp(import_a, import_b));
    assert(lcs_config_requests_import_client_digest(&base, "import-id", 0, parent, input, 0, import_b, error, sizeof(error)) < 0);
    assert(lcs_config_requests_import_client_digest(&base, "import-id", 0, parent, input, LCS_RESOURCE_DOCUMENT_MAX + 1u, import_b, error, sizeof(error)) < 0);
    lcs_config_value_t value = proposal("client-edit");
    assert(!lcs_config_requests_reserve_client(&history, &agreement, 0, parent, &value, first, error, sizeof(error)));
    reopen(); assert(!strcmp(history.records[0].client_digest, first));
    forbid_sync = true;
    assert(lcs_config_requests_reserve_client(&history, &agreement, 0, parent, &value, first, error, sizeof(error)) == LCS_CONFIG_REQUEST_EXISTS);
    assert(lcs_config_requests_reserve_client(&history, &agreement, 0, parent, &value, changed, error, sizeof(error)) == LCS_CONFIG_REQUEST_CONFLICT);
    assert(lcs_config_requests_reserve_client(&history, &agreement, 0, parent, &value, "invalid", error, sizeof(error)) < 0);
    assert(reserve(&value) == LCS_CONFIG_REQUEST_EXISTS); forbid_sync = false;
    learn(&value); assert(!lcs_config_requests_observe(&history, &agreement, error, sizeof(error)));
    reopen(); assert(history.records[0].committed && !strcmp(history.records[0].client_digest, first));
    forbid_sync = true;
    assert(lcs_config_requests_reserve_client(&history, &agreement, 0, parent, &value, first, error, sizeof(error)) == LCS_CONFIG_REQUEST_EXISTS);
    forbid_sync = false;
    /* Existing peer/legacy intent cannot acquire invented client evidence. */
    lcs_config_value_t peer = proposal("peer-edit"); assert(!reserve(&peer));
    forbid_sync = true;
    assert(lcs_config_requests_reserve_client(&history, &agreement, 1, agreement.committed.digest, &peer, first, error, sizeof(error)) == LCS_CONFIG_REQUEST_CONFLICT);
    forbid_sync = false;
    char *document; size_t length;
    assert(!lcs_config_requests_export(&history, &document, &length, error, sizeof(error)));
    json_error_t parse; json_t *root = json_loadb(document, length, 0, &parse); assert(root); free(document);
    /* A checksummed worker handoff cannot replace or erase descriptor evidence. */
    for (unsigned mode = 0; mode < 3; mode++)
    {
        json_t *copy = json_deep_copy(root); assert(copy);
        json_t *entries = json_object_get(copy, "requests");
        json_object_set_new(json_array_get(entries, mode == 2 ? 1 : 0), "client_digest",
            json_string(mode == 0 ? "" : changed)); rewrite(copy);
        document = json_dumps(copy, JSON_SORT_KEYS | JSON_COMPACT); assert(document); json_decref(copy);
        lcs_config_requests_t *mirror = malloc(sizeof(*mirror)); assert(mirror); *mirror = history;
        assert(lcs_config_requests_import(mirror, document, strlen(document), error, sizeof(error)) < 0 && mirror->poisoned);
        assert(!strcmp(mirror->records[0].client_digest, first)); free(mirror); free(document);
    }
    json_decref(root); lcs_config_value_clear(&value); lcs_config_value_clear(&peer);
}
static void legacy_client_unknown(void)
{
    lcs_config_value_t value = proposal("legacy-client"); assert(!reserve(&value));
    for (unsigned version = 1; version <= 2; version++)
    {
        char *document; size_t length;
        assert(!lcs_config_requests_export(&history, &document, &length, error, sizeof(error)));
        json_error_t parse; json_t *root = json_loadb(document, length, 0, &parse); assert(root); free(document);
        json_object_set_new(root, "record_version", json_integer(version));
        json_t *entry = json_array_get(json_object_get(root, "requests"), 0);
        json_object_del(entry, "client_digest"); if (version == 1) json_object_del(entry, "applied");
        rewrite(root); document = json_dumps(root, JSON_SORT_KEYS | JSON_COMPACT); assert(document); json_decref(root);
        assert(!lcs_config_store_write(&store, "requests.json", document, strlen(document), error, sizeof(error)));
        forbid_sync = true; reopen(); assert(!history.records[0].client_digest[0]); forbid_sync = false;
        char *after; size_t after_length;
        assert(!lcs_config_store_read(&store, "requests.json", &after, &after_length, LCS_CONFIG_REQUEST_RECORD_MAX, error, sizeof(error)));
        assert(after_length == strlen(document) && !memcmp(after, document, after_length)); free(after); free(document);
    }
    lcs_config_value_clear(&value);
}
static void cleanup(void)
{
    lcs_config_requests_close(&history); lcs_config_agreement_close(&agreement);
    assert(!unlinkat(store.directory_fd, "requests.json", 0)); assert(!unlinkat(store.directory_fd, "agreement.json", 0));
    assert(!unlinkat(store.directory_fd, "lock", 0)); lcs_config_store_close(&store); assert(!rmdir(directory));
}
int main(void)
{
    setup(); identities_and_decisions(); invalid_records(); failures_and_capacity(); cleanup();
    setup(); serialized_worker(); cleanup();
    setup(); runtime_recovery(); cleanup();
    setup(); query_facts(); cleanup();
    setup(); client_descriptors(); cleanup();
    setup(); legacy_client_unknown(); cleanup();
    setup(); applied_outcomes(); cleanup();
    for (unsigned boundary = 1; boundary <= 2; boundary++) { setup(); applied_sync_failure(boundary); cleanup(); }
    setup(); request_open_worker(); cleanup();
    setup(); request_open_refuses_promise(); cleanup();
    for (unsigned mode = 0; mode < 5; mode++) { setup(); request_open_failure(mode); cleanup(); }
    puts("durable request identity, decision facts, serialized worker and sync-failure unit tests passed"); return 0;
}
