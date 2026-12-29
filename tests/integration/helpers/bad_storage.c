// SPDX-License-Identifier: GPL-3.0-or-later
/* Preloaded into lcsd: fsync hangs while $LCS_BAD_STORAGE.hang exists and fails
 * while $LCS_BAD_STORAGE.fail exists. With hang-application it hangs only for the
 * record of the configuration in use, not for the agreement. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int requested(const char *kind)
{
    const char *prefix = getenv("LCS_BAD_STORAGE");
    char path[4096];
    return prefix && snprintf(path, sizeof(path), "%s.%s", prefix, kind) < (int)sizeof(path) && !access(path, F_OK);
}

static int application(int fd)
{
    char link[64], path[4096];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t length = readlink(link, path, sizeof(path) - 1);
    path[length > 0 ? length : 0] = 0;
    return strstr(path, "application.json") != NULL;
}

int fsync(int fd)
{
    static int (*real)(int);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "fsync");
    while (requested("hang") || (application(fd) && requested("hang-application"))) usleep(20000);
    if (requested("fail")) { errno = EIO; return -1; }
    return real(fd);
}
