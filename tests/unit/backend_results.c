// SPDX-License-Identifier: GPL-3.0-or-later
#include "backend_result.h"
#include "vip.h"
#include <assert.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
int main(void)
{
    const int codes[] = {0, LCS_BACKEND_RETRY, LCS_BACKEND_PERMANENT,
        LCS_BACKEND_PERMANENT_INACTIVE, LCS_BACKEND_RETRY_INACTIVE};
    for (size_t i = 0; i < sizeof(codes) / sizeof(*codes); i++)
        assert(lcs_backend_from_exit(lcs_backend_exit(codes[i])) == codes[i]);
    assert(!lcs_backend_retryable(LCS_BACKEND_PERMANENT));
    assert(!lcs_backend_inactive(LCS_BACKEND_PERMANENT));
    assert(lcs_backend_inactive(LCS_BACKEND_PERMANENT_INACTIVE));
    unsigned attempts = 0;
    const uint64_t expected[] = {1000,2000,4000,8000,16000,30000,30000};
    for (size_t i = 0; i < sizeof(expected) / sizeof(*expected); i++)
        assert(lcs_backend_backoff(&attempts) == expected[i]);
    unsetenv("LCS_VIP_DRY_RUN"); unsetenv("LCS_VIP_FAIL_DEL"); unsetenv("LCS_VIP_FAIL_DEL_FILE");
    assert(if_nametoindex("lo") && !if_nametoindex("lcs-no-if"));
    lcs_resource_config_t resource = {.type = LCS_RESOURCE_VIP};
    strcpy(resource.interface, "lcs-no-if"); strcpy(resource.address, "198.18.254.254/32");
    for (int backend = LCS_VIP_BACKEND_IP; backend <= LCS_VIP_BACKEND_NETLINK; backend++)
    {
        lcs_vip_set_backend((lcs_vip_backend_t)backend);
        assert(lcs_vip_del(&resource) == 0); /* Read-only absence proof, no privileges. */
        strcpy(resource.address, "2001:db8:ffff::123/128");
        assert(lcs_vip_del(&resource) == 0);
        strcpy(resource.address, "127.0.0.1/8");
        assert(lcs_vip_del(&resource) == LCS_BACKEND_PERMANENT); /* Present on lo: never guess absent. */
        strcpy(resource.address, "nonsense");
        assert(lcs_vip_del(&resource) == LCS_BACKEND_PERMANENT);
        strcpy(resource.address, "198.18.254.254/32");
    }
    /* A successful external command is not absence proof. A harmless fake ip
     * leaves loopback untouched; the real kernel post-check must reject it. */
    char tools[] = "/tmp/lcs-backend-tools.XXXXXX", program[256];
    assert(mkdtemp(tools)); snprintf(program, sizeof(program), "%s/ip", tools);
    FILE *fake = fopen(program, "w"); assert(fake);
    assert(fputs("#!/bin/sh\nexit 0\n", fake) >= 0 && !fclose(fake) && !chmod(program, 0700));
    const char *path = getenv("PATH"); char *saved = path ? strdup(path) : NULL;
    assert(!setenv("PATH", tools, 1));
    strcpy(resource.address, "127.0.0.1/8");
    struct if_nameindex *interfaces = if_nameindex(); assert(interfaces);
    for (struct if_nameindex *item = interfaces; item->if_index; item++)
        if (strcmp(item->if_name, "lo"))
        {
            snprintf(resource.interface, sizeof(resource.interface), "%s", item->if_name);
            assert(lcs_vip_del(&resource) == LCS_BACKEND_PERMANENT); /* Real but wrong interface. */
            break;
        }
    if_freenameindex(interfaces);
    strcpy(resource.interface, "lo");
    lcs_vip_set_backend(LCS_VIP_BACKEND_IP);
    assert(lcs_vip_del(&resource) == LCS_BACKEND_PERMANENT);
    strcpy(resource.address, "127.0.0.1/");
    assert(lcs_vip_del(&resource) == LCS_BACKEND_PERMANENT);
    strcpy(resource.address, "198.18.254.254/32");
    assert(!unlink(program)); /* Missing ip is permanent, with no network operation. */
    assert(lcs_vip_add(&resource) == LCS_BACKEND_PERMANENT);
    if (saved) { assert(!setenv("PATH", saved, 1)); free(saved); } else unsetenv("PATH");
    assert(!rmdir(tools));
    puts("typed backend facts, capped backoff and missing-interface cleanup tests passed");
    return 0;
}
