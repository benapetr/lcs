// SPDX-License-Identifier: GPL-3.0-or-later
/* Preloaded into lcsd: fsync hangs while $LCS_BAD_STORAGE.hang exists and fails
 * while $LCS_BAD_STORAGE.fail exists. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int requested(const char *kind)
{
    const char *prefix = getenv("LCS_BAD_STORAGE");
    char path[4096];
    return prefix && snprintf(path, sizeof(path), "%s.%s", prefix, kind) < (int)sizeof(path) && !access(path, F_OK);
}

int fsync(int fd)
{
    static int (*real)(int);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "fsync");
    while (requested("hang")) usleep(20000);
    if (requested("fail")) { errno = EIO; return -1; }
    return real(fd);
}
