// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_CONFIG_STARTUP_H
#define LCS_CONFIG_STARTUP_H
#include "config_reconcile.h"
#include <sys/types.h>

typedef enum
{
    LCS_CONFIG_STARTUP_IDLE = 0,
    LCS_CONFIG_STARTUP_NEXT,
    LCS_CONFIG_STARTUP_PRE_STOP,
    LCS_CONFIG_STARTUP_BACKEND,
    LCS_CONFIG_STARTUP_POST_STOP,
    LCS_CONFIG_STARTUP_DONE,
    LCS_CONFIG_STARTUP_BLOCKED,
    LCS_CONFIG_STARTUP_RECOVERY,
    LCS_CONFIG_STARTUP_STOPPED,
} lcs_config_startup_phase_t;

/* The pending target, whose resources may already have run here, and the
 * recorded predecessors of the applied definitions. */
#define LCS_CONFIG_STARTUP_OTHERS (LCS_CONFIG_APPLICATION_HISTORY + 1)

typedef struct
{
    const lcs_config_runtime_t *runtime;
    lcs_config_t *config; /* Owned current applied definitions, never INI/pending. */
    lcs_config_t *other_configs;
    lcs_config_value_t applied, others[LCS_CONFIG_STARTUP_OTHERS]; /* Without gaps. */
    uint64_t instance, deadline_ms;
    uint32_t completed, other_completed[LCS_CONFIG_STARTUP_OTHERS];
    size_t index, snapshot;
    int backend_result, pre_result;
    pid_t pid;
    lcs_config_startup_phase_t phase;
    bool service_worker, hook_worker, killed, closing, invalid, pre_failed, quorum_only;
    char error[256];
} lcs_config_startup_t;

/* Explicit recovery runner only, before normal backend/lease work is allowed.
 * Zero-initialize a fresh object, or reuse only after close. Caller keeps all backend activity and voting fenced and
 * retains runtime/store until close succeeds. Requires a recovered frozen base,
 * valid activation barrier and catalog. No file I/O, ownership/epoch fabrication,
 * journal/catalog writes, generation admission or automatic daemon wiring here. */
int lcs_config_startup_begin(lcs_config_startup_t *startup, const lcs_config_runtime_t *runtime,
                               uint64_t instance, char *err, size_t err_len);
/* Nonblocking cleanup of ALL applied, pending and saved predecessor backends,
 * dependents first within each snapshot. Uses old pre/post-
 * stop hooks and existing VIP/systemd workers. Pre-stop failure still
 * attempts backend removal, but blocks final success. Failed cleanup requires
 * explicit retry; cancellation/changed catalog cannot count as success. */
int lcs_config_startup_process(lcs_config_startup_t *startup, uint64_t now_ms);
int lcs_config_startup_retry(lcs_config_startup_t *startup);
bool lcs_config_startup_verified(const lcs_config_startup_t *startup,
                                   const lcs_config_runtime_t *runtime, uint64_t instance);
/* Terminal: request cancellation but retain pid/snapshots until process reaps.
 * close returns -1 while a worker exists or before DONE/STOPPED/RECOVERY/BLOCKED. */
void lcs_config_startup_stop(lcs_config_startup_t *startup);
int lcs_config_startup_close(lcs_config_startup_t *startup);
#endif
