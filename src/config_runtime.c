// SPDX-License-Identifier: GPL-3.0-or-later

#include "config_runtime.h"
#include <jansson.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool preparation_pristine(const lcs_config_runtime_t *runtime)
{
    return runtime && runtime->requires_recovery && runtime->base &&
        runtime->activation.base == runtime->base && runtime->activation.requests_required &&
        lcs_config_barrier_local_ready(&runtime->activation, &runtime->agreement, &runtime->application) &&
        !runtime->barrier.poisoned && !runtime->agreement.committed_ballot &&
        !runtime->agreement.committed_voters && !*runtime->agreement.parent_digest &&
        runtime->requests.store == runtime->activation.store && runtime->requests.base == runtime->base &&
        !runtime->requests.poisoned && !runtime->requests.count &&
        !strcmp(runtime->requests.member, runtime->activation.member) &&
        !strcmp(runtime->requests.membership, runtime->activation.membership);
}

bool lcs_config_runtime_initialization_prepared(const lcs_config_runtime_t *runtime)
{
    return preparation_pristine(runtime) && !runtime->barrier.store;
}

bool lcs_config_runtime_readiness_prepared(const lcs_config_runtime_t *runtime)
{
    return preparation_pristine(runtime) &&
        lcs_config_barrier_valid(&runtime->barrier, &runtime->activation, &runtime->agreement, &runtime->application);
}

/* runtime_open has already validated the journals and dynamic accepted value.
 * This narrower startup gate admits only the undecided activation slot. */
bool lcs_config_runtime_activation_pending(const lcs_config_runtime_t *runtime)
{
    if (!runtime || !runtime->requires_recovery || !runtime->base ||
        runtime->activation.base != runtime->base || !runtime->activation.requests_required ||
        !lcs_config_barrier_valid(&runtime->barrier, &runtime->activation, &runtime->agreement, &runtime->application) ||
        runtime->agreement.committed.revision || runtime->agreement.committed_ballot ||
        runtime->agreement.committed_voters || *runtime->agreement.parent_digest ||
        runtime->application.pending.document ||
        !lcs_config_value_equal(&runtime->activation.baseline, &runtime->agreement.committed) ||
        !lcs_config_value_equal(&runtime->activation.baseline, &runtime->application.applied) ||
        runtime->requests.store != runtime->activation.store || runtime->requests.base != runtime->base ||
        runtime->requests.poisoned || runtime->requests.count > LCS_CONFIG_REQUEST_HISTORY_MAX ||
        strcmp(runtime->requests.member, runtime->activation.member) ||
        strcmp(runtime->requests.membership, runtime->activation.membership)) return false;
    for (size_t i = 0; i < runtime->requests.count; i++)
    {
        const lcs_config_request_record_t *record = &runtime->requests.records[i];
        if (record->base_revision || record->committed || record->applied ||
            strcmp(record->base_digest, runtime->activation.baseline.digest)) return false;
    }
    if (runtime->agreement.accepted.document)
    {
        const lcs_config_request_record_t *record = lcs_config_requests_find(&runtime->requests,
            runtime->agreement.accepted.request_id);
        if (!record || runtime->agreement.accepted.revision != 1 ||
            strcmp(record->value_digest, runtime->agreement.accepted.digest)) return false;
    }
    return true;
}

bool lcs_config_runtime_activation_chosen(const lcs_config_runtime_t *runtime)
{
    return runtime && runtime->requires_recovery && runtime->base &&
        runtime->activation.base == runtime->base && runtime->activation.requests_required &&
        lcs_config_barrier_valid(&runtime->barrier, &runtime->activation, &runtime->agreement, &runtime->application) &&
        runtime->agreement.committed.revision && runtime->agreement.committed_ballot &&
        runtime->agreement.committed_voters &&
        /* A joining host, or one which missed the activation, starts later. */
        (runtime->agreement.committed.revision > 1 ||
         !strcmp(runtime->agreement.parent_digest, runtime->activation.baseline.digest)) &&
        lcs_config_value_equal(&runtime->application.applied, &runtime->activation.baseline) &&
        /* Another change may be agreed while the first one is still applied. */
        (!runtime->application.pending.document || lcs_config_value_equal(&runtime->application.pending, &runtime->agreement.committed) ||
         (runtime->application.pending.revision && runtime->application.pending.revision < runtime->agreement.committed.revision)) &&
        !runtime->application.history[0].document && !runtime->application.history[1].document &&
        runtime->requests.store == runtime->activation.store && runtime->requests.base == runtime->base &&
        !runtime->requests.poisoned &&
        !strcmp(runtime->requests.member, runtime->activation.member) &&
        !strcmp(runtime->requests.membership, runtime->activation.membership);
}

uint64_t lcs_config_runtime_recovery_ms(const lcs_config_runtime_t *runtime, const lcs_config_t *cfg)
{
    uint32_t lease = cfg->lease_ms, timeout = cfg->peer_timeout_ms;
    const lcs_config_application_t *application = &runtime->application;
    const lcs_config_value_t *values[] = {&runtime->agreement.committed, &application->applied, &application->pending,
        &application->history[0], &application->history[1]};
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
        lcs_resource_config_longest_timing(values[i]->document, values[i]->length, &lease, &timeout);
    return (uint64_t)lease + timeout;
}

void lcs_config_runtime_sync_hosts(lcs_config_runtime_t *runtime)
{
    const lcs_config_value_t *committed = &runtime->agreement.committed;
    if (!runtime->base || !committed->document || !committed->revision ||
        runtime->base->hosts_revision == committed->revision) return;
    lcs_config_t *snapshot = malloc(sizeof(*snapshot)); uint64_t revision; char error[256];
    if (snapshot && !lcs_resource_config_decode(committed->document, committed->length, runtime->base, snapshot,
        &revision, error, sizeof(error)))
        lcs_resource_config_adopt_cluster(runtime->base, snapshot, revision);
    free(snapshot);
}

/* The journals can only be validated as one of the current hosts, which are
 * recorded in the journal itself. Its checksum is verified right afterwards. */
static void adopt_recorded_hosts(lcs_config_store_t *store, lcs_config_t *cfg)
{
    char *text = NULL, error[256]; size_t length; json_error_t parse;
    if (lcs_config_store_read(store, "agreement.json", &text, &length, LCS_CONFIG_JOURNAL_MAX, error, sizeof(error))) return;
    json_t *root = json_loadb(text, length, JSON_REJECT_DUPLICATES, &parse);
    json_t *snapshot = json_object_get(json_object_get(root, "committed"), "snapshot");
    char *document = json_is_object(snapshot) ? json_dumps(snapshot, JSON_COMPACT) : NULL;
    lcs_config_t *decoded = malloc(sizeof(*decoded)); uint64_t revision;
    if (document && decoded && !lcs_resource_config_decode(document, strlen(document), cfg, decoded, &revision, error, sizeof(error)) &&
        revision) lcs_resource_config_adopt_cluster(cfg, decoded, revision);
    free(decoded); free(document); free(text); json_decref(root);
}

void lcs_config_runtime_close(lcs_config_runtime_t *runtime)
{
    lcs_config_requests_close(&runtime->requests);
    lcs_config_barrier_close(&runtime->barrier);
    lcs_config_application_close(&runtime->application);
    lcs_config_agreement_close(&runtime->agreement);
    lcs_config_activation_close(&runtime->activation);
    free(runtime->base);
    memset(runtime, 0, sizeof(*runtime));
}

int lcs_config_runtime_open(lcs_config_runtime_t *runtime,
                             lcs_config_store_t *store, const lcs_config_t *cfg,
                             char *err, size_t err_len)
{
    memset(runtime, 0, sizeof(*runtime));
    /* Use the same bounded, no-follow/ownership-checked reads as recovery. A
     * malformed or unsafe file is not evidence of a never-initialized node. */
    char *record = NULL;
    size_t length;
    int requests = lcs_config_store_read(store, "requests.json", &record, &length,
                                          LCS_CONFIG_REQUEST_RECORD_MAX, err, err_len);
    free(record);
    record = NULL;
    if (requests < 0)
        return -1;
    int barrier = lcs_config_store_read(store, "barrier.json", &record, &length,
                                        LCS_CONFIG_BARRIER_MAX, err, err_len);
    free(record);
    record = NULL;
    if (barrier < 0)
        return -1;
    int intent = lcs_config_store_read(store, "activation.json", &record, &length,
                                       LCS_CONFIG_ACTIVATION_MAX, err, err_len);
    free(record);
    record = NULL;
    if (intent < 0)
        return -1;
    if (!intent)
    {
        runtime->base = malloc(sizeof(*runtime->base));
        if (!runtime->base)
        {
            if (err && err_len)
                snprintf(err, err_len, "configuration recovery: out of memory retaining frozen base");
            return -1;
        }
        lcs_config_t *current = malloc(sizeof(*current));
        /* The original identity must be taken before the list becomes the current one. */
        if (current) { *current = *cfg; if (!lcs_config_agreement_bind_genesis(current)) adopt_recorded_hosts(store, current); }
        int result = lcs_config_activation_open(&runtime->activation, store, current ? current : cfg, runtime->base,
                                                 false, err, err_len);
        free(current);
        if (!result && runtime->activation.phase == LCS_CONFIG_ACTIVATION_FROZEN)
        {
            /* Freeze alone is not all-member initialization permission. Opening
             * it already verified there is no contradictory durable history. */
            runtime->requires_recovery = true;
            return 0;
        }
        if (!result && !barrier && runtime->activation.phase != LCS_CONFIG_ACTIVATION_PREPARED)
        {
            if (err && err_len)
                snprintf(err, err_len, "configuration recovery: barrier without prepared initialization");
            result = -1;
        }
        if (!result)
            result = lcs_config_activation_resume(&runtime->activation, &runtime->agreement,
                                                    &runtime->application, err, err_len);
        if (!result && !barrier)
            result = lcs_config_barrier_open(&runtime->barrier, &runtime->activation,
                &runtime->agreement, &runtime->application, NULL, err, err_len);
        if (!result)
            result = requests && !runtime->activation.requests_required ? 0 :
                lcs_config_requests_recover(&runtime->requests, &runtime->agreement, false, err, err_len);
        if (!result && runtime->requests.store)
            result = lcs_config_requests_check_application(&runtime->requests, &runtime->application, err, err_len);
        if (result)
        {
            lcs_config_runtime_close(runtime);
            return -1;
        }
        lcs_config_runtime_sync_hosts(runtime);
        runtime->requires_recovery = true;
        return 0;
    }
    if (!barrier)
    {
        if (err && err_len)
            snprintf(err, err_len, "configuration recovery: activation barrier exists without its frozen initialization; recovery required");
        return -1;
    }
    int journal = lcs_config_store_read(store, "agreement.json", &record, &length,
                                        LCS_CONFIG_JOURNAL_MAX, err, err_len);
    free(record);
    if (journal < 0)
        return -1;
    record = NULL;
    int catalog = lcs_config_store_read(store, "application.json", &record, &length,
                                        LCS_CONFIG_APPLICATION_MAX, err, err_len);
    free(record);
    if (catalog < 0)
        return -1;
    if (journal == 1 && catalog == 1)
    {
        if (!requests)
        {
            if (err && err_len)
                snprintf(err, err_len, "configuration recovery: orphan request history without agreement/application state; recovery required");
            return -1;
        }
        return 0;
    }
    runtime->base = malloc(sizeof(*runtime->base));
    if (!runtime->base)
    {
        if (err && err_len)
            snprintf(err, err_len, "configuration recovery: out of memory retaining static base");
        return -1;
    }
    *runtime->base = *cfg;
    if (lcs_config_agreement_open(&runtime->agreement, store, runtime->base,
                                  false, err, err_len) ||
        lcs_config_application_open(&runtime->application, &runtime->agreement,
                                    false, err, err_len) ||
        (!requests && (lcs_config_requests_recover(&runtime->requests, &runtime->agreement, false, err, err_len) ||
         lcs_config_requests_check_application(&runtime->requests, &runtime->application, err, err_len))))
    {
        lcs_config_runtime_close(runtime);
        return -1;
    }
    runtime->requires_recovery = true;
    return 0;
}
