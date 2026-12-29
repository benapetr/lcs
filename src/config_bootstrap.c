// SPDX-License-Identifier: GPL-3.0-or-later

#include "config_bootstrap.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int fail(char *err, size_t err_len, const char *message)
{
    if (err && err_len)
        snprintf(err, err_len, "state: %s", message);
    return -1;
}

void lcs_config_bootstrap_close(lcs_config_bootstrap_t *bootstrap)
{
    lcs_config_store_close(&bootstrap->state);
}

int lcs_config_bootstrap_prepare(lcs_config_bootstrap_t *bootstrap, const lcs_config_t *cfg, char *err, size_t err_len)
{
    bootstrap->prepared = false;
    if (bootstrap->initialization_locked)
        return fail(err, err_len, "the cluster no longer uses the definitions of the INI file");
    const char *markers[] = {"activation.json", "barrier.json"};
    for (size_t i = 0; i < sizeof(markers) / sizeof(markers[0]); i++)
    {
        struct stat st;
        if (!fstatat(bootstrap->state.directory_fd, markers[i], &st, AT_SYMLINK_NOFOLLOW))
            return fail(err, err_len, "conversion already froze the definitions; recover the saved state instead");
        if (errno != ENOENT)
            return fail(err, err_len, "cannot inspect the state directory");
    }
    char *document = NULL;
    size_t length;
    if (lcs_resource_config_encode(cfg, 0, &document, &length, err, err_len))
        return -1;
    free(document);
    bootstrap->prepared = true;
    return 0;
}

/* Where the state directory of a configuration file is. */
static int state_path(const char *config_path, char directory[PATH_MAX], char *err, size_t err_len)
{
    /* Canonicalize the INI path so relative aliases use the same state lock.
     * Custom configurations have isolated sibling directories, including fixtures
     * running several nodes in the same directory. */
    char *absolute = realpath(config_path, NULL);
    if (!absolute)
        return fail(err, err_len, "cannot resolve static configuration path");
    int length = strcmp(absolute, LCS_DEFAULT_CONFIG_PATH) ? snprintf(directory, PATH_MAX, "%s.state", absolute) :
        snprintf(directory, PATH_MAX, "/var/lib/lcs");
    free(absolute);
    if (length >= (int)PATH_MAX)
        return fail(err, err_len, "storage path is too long");
    return 0;
}

lcs_config_state_t lcs_config_bootstrap_inspect(const char *config_path)
{
    char directory[PATH_MAX], path[PATH_MAX + 32];
    if (state_path(config_path, directory, NULL, 0)) return LCS_CONFIG_STATE_NONE;
    const struct { const char *file; lcs_config_state_t state; } evidence[] = {
        {"activation.json", LCS_CONFIG_STATE_CLUSTER}, {"waiting.json", LCS_CONFIG_STATE_CLUSTER}, {"cluster.json", LCS_CONFIG_STATE_CREATED}};
    for (size_t i = 0; i < sizeof(evidence) / sizeof(evidence[0]); i++)
    {
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", directory, evidence[i].file);
        if (!lstat(path, &st)) return evidence[i].state;
    }
    return LCS_CONFIG_STATE_NONE;
}

int lcs_config_bootstrap_open_storage(lcs_config_bootstrap_t *bootstrap,
                                      const char *config_path,
                                      char *err, size_t err_len)
{
    memset(bootstrap, 0, sizeof(*bootstrap));
    bootstrap->state.directory_fd = bootstrap->state.lock_fd = -1;
    char directory[PATH_MAX];
    if (state_path(config_path, directory, err, err_len))
        return -1;
    return lcs_config_store_open(&bootstrap->state, directory, err, err_len);
}
