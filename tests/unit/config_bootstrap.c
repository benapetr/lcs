// SPDX-License-Identifier: GPL-3.0-or-later

#include "config_bootstrap.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    char directory[] = "/tmp/lcs-config-bootstrap.XXXXXX";
    assert(mkdtemp(directory));
    char path[512], state[512], err[256];
    snprintf(path, sizeof(path), "%s/node.conf", directory);
    snprintf(state, sizeof(state), "%s/node.conf.state", directory);
    FILE *file = fopen(path, "w");
    assert(file);
    assert(fputs("[cluster]\nname = test\nnode = node1\n"
                 "[node node1]\nrole = full-member\naddress = 127.0.0.1\n"
                 "[vip vip]\naddress = 192.0.2.10/24\ninterface = eth0\n", file) >= 0);
    assert(fclose(file) == 0);
    lcs_config_t cfg;
    assert(lcs_config_load(path, &cfg, err, sizeof(err)) == 0);
    lcs_config_bootstrap_t bootstrap, other;
    assert(lcs_config_bootstrap_open_storage(&bootstrap, path, err, sizeof(err)) == 0 && !bootstrap.prepared);
    assert(lcs_config_bootstrap_open_storage(&other, path, err, sizeof(err)) == -1); /* Locked. */
    assert(lcs_config_bootstrap_prepare(&bootstrap, &cfg, err, sizeof(err)) == 0 && bootstrap.prepared);
    /* INI definitions cannot replace those which the conversion froze. */
    const char *markers[] = {"activation.json", "barrier.json"};
    for (size_t i = 0; i < 2; i++)
    {
        assert(!lcs_config_store_write(&bootstrap.state, markers[i], "{pending}", 9, err, sizeof(err)));
        assert(lcs_config_bootstrap_prepare(&bootstrap, &cfg, err, sizeof(err)) == -1 && !bootstrap.prepared);
        assert(strstr(err, "froze the definitions"));
        assert(!unlinkat(bootstrap.state.directory_fd, markers[i], 0));
    }
    bootstrap.initialization_locked = true;
    assert(lcs_config_bootstrap_prepare(&bootstrap, &cfg, err, sizeof(err)) == -1 && !bootstrap.prepared);
    bootstrap.initialization_locked = false;
    assert(lcs_config_bootstrap_prepare(&bootstrap, &cfg, err, sizeof(err)) == 0 && bootstrap.prepared);
    assert(unlinkat(bootstrap.state.directory_fd, "lock", 0) == 0);
    lcs_config_bootstrap_close(&bootstrap);
    assert(unlink(path) == 0);
    assert(rmdir(state) == 0); /* Nothing else was written. */
    assert(rmdir(directory) == 0);
    puts("configuration conversion preparation unit tests passed");
    return 0;
}
