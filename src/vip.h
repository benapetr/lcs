// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#ifndef LCS_VIP_H
#define LCS_VIP_H

#include "config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

void lcs_vip_set_backend(lcs_vip_backend_t backend);
bool lcs_vip_dry_run_enabled(void);
int lcs_vip_check_capabilities(char *error, size_t error_len);
int lcs_vip_add(const lcs_resource_config_t *vip);
int lcs_vip_del(const lcs_resource_config_t *vip);
int lcs_vip_announce(const lcs_config_t *cfg, const lcs_resource_config_t *vip);
typedef enum
{
    LCS_VIP_WORKER_ADD = 1,
    LCS_VIP_WORKER_DEL,
    LCS_VIP_WORKER_ANNOUNCE,
    LCS_VIP_WORKER_REPAIR,           /* Add it unless it is there. */
} lcs_vip_worker_action_t;
int lcs_vip_operation_async(const lcs_config_t *cfg,
                            const lcs_resource_config_t *vip,
                            lcs_vip_worker_action_t action, pid_t *pid);
/* Look which of up to 32 addresses are absent from this host. The result is
 * valid if the worker, collected like an operation, succeeded. */
int lcs_vip_check_async(const lcs_resource_config_t *const *vips, size_t count, uint32_t *shared_missing, pid_t *pid);
/* Returns 0 while pending, 1 when complete, and -1 on waitpid failure. */
int lcs_vip_operation_collect(pid_t pid, int *result);
/* Requests termination of the complete worker process group. */
void lcs_vip_operation_cancel(pid_t pid);
int lcs_vip_conflict_check_async(const lcs_config_t *cfg,
                                 const lcs_resource_config_t *vip,
                                 pid_t *pid);
/* Returns 0 while pending, 1 when complete, and -1 on waitpid failure. */
int lcs_vip_probe_collect(pid_t pid, int *result);
/* Requests termination; collection and reaping remain nonblocking. */
void lcs_vip_probe_cancel(pid_t pid);

#endif
