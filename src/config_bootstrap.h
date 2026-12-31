// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef LCS_CONFIG_BOOTSTRAP_H
#define LCS_CONFIG_BOOTSTRAP_H

#include "config_store.h"
#include "resource_config.h"

typedef struct
{
    lcs_config_store_t state;
    bool prepared; /* The INI definitions are ready for the conversion. */
    bool initialization_locked; /* Permanent until close/recovery; INI no longer counts. */
} lcs_config_bootstrap_t;

/* What the state directory says, before the configuration file is read. */
typedef enum
{
    LCS_CONFIG_STATE_NONE = 0, /* The file describes the cluster, if any. */
    LCS_CONFIG_STATE_CREATED,  /* Identity only: "cluster init", or an interrupted conversion of listed nodes. */
    LCS_CONFIG_STATE_CLUSTER,  /* Definitions are saved, or the host waits for a cluster. */
} lcs_config_state_t;
lcs_config_state_t lcs_config_bootstrap_inspect(const char *config_path);
/* Opens and locks the state directory. Startup recovers agreed state from it
 * before it considers the definitions of the INI file. */
int lcs_config_bootstrap_open_storage(lcs_config_bootstrap_t *bootstrap,
                                      const char *config_path,
                                      char *err, size_t err_len);
/* Check that cfg can be converted; call again when an INI reload changed it.
 * INI remains authoritative until the conversion. */
int lcs_config_bootstrap_prepare(lcs_config_bootstrap_t *bootstrap, const lcs_config_t *cfg,
                                 char *err, size_t err_len);
void lcs_config_bootstrap_close(lcs_config_bootstrap_t *bootstrap);

#endif
