// SPDX-License-Identifier: GPL-3.0-or-later
/* Preloaded into lcsd: fsync hangs while $LCS_BAD_STORAGE.hang exists and fails
 * while $LCS_BAD_STORAGE.fail exists. With hang-application it hangs only for the
 * record of the configuration in use, not for the agreement, and with hang-accept
 * only for accepting a change. With lag, records of the agreement take 0.5 s longer. */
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

static int writes(int fd, const char *file, const char *content)
{
    static char text[1 << 20];
    char link[64], path[4096];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t length = readlink(link, path, sizeof(path) - 1);
    path[length > 0 ? length : 0] = 0;
    if (!strstr(path, file)) return 0;
    if (!content) return 1;
    FILE *stream = fopen(path, "r");
    if (!stream) return 0;
    text[fread(text, 1, sizeof(text) - 1, stream)] = 0;
    fclose(stream);
    return strstr(text, content) != NULL;
}

int fsync(int fd)
{
    static int (*real)(int);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "fsync");
    while (requested("hang") || (requested("hang-application") && writes(fd, "application.json", NULL)) ||
           (requested("hang-accept") && writes(fd, "agreement.json", "\"accepted\": {"))) usleep(20000);
    if (requested("lag") && writes(fd, "agreement.json", NULL)) usleep(500000);
    if (requested("fail")) { errno = EIO; return -1; }
    return real(fd);
}
