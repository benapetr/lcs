// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "util.h"
#include "common.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

char *lcs_trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    if (*s == '\0')
        return s;
    char *end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end))
        *end-- = '\0';
    return s;
}

int lcs_parse_u32(const char *s, uint32_t *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || end == s || *lcs_trim(end) != '\0' || v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

int lcs_parse_u16(const char *s, uint16_t *out)
{
    uint32_t v = 0;
    if (lcs_parse_u32(s, &v) != 0 || v > UINT16_MAX)
        return -1;
    *out = (uint16_t)v;
    return 0;
}

/* The bytes of the UTF-8 character at p, or 0 if there is none. */
size_t lcs_utf8_length(const unsigned char *p)
{
    if (*p < 0x80) return 1;
    size_t length = *p >= 0xc2 && *p <= 0xdf ? 2 : (*p & 0xf0) == 0xe0 ? 3 : *p >= 0xf0 && *p <= 0xf4 ? 4 : 0;
    for (size_t i = 1; i < length; i++)
        if ((p[i] & 0xc0) != 0x80) return 0;
    /* Overlong forms, surrogates, and values above U+10FFFF. */
    if ((*p == 0xe0 && p[1] < 0xa0) || (*p == 0xed && p[1] > 0x9f) || (*p == 0xf0 && p[1] < 0x90) || (*p == 0xf4 && p[1] > 0x8f)) return 0;
    return length;
}

int lcs_valid_name(const char *s)
{
    if (!s || !*s)
        return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
    {
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.'))
            return 0;
    }
    return 1;
}

int lcs_mkdir_parent(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp)
        return 0;
    *slash = '\0';
    if (mkdir(tmp, mode) == 0 || errno == EEXIST)
        return 0;
    return -1;
}

uint64_t lcs_random_u64(void)
{
    uint64_t value = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0)
    {
        ssize_t n = read(fd, &value, sizeof(value));
        close(fd);
        if (n == (ssize_t)sizeof(value) && value != 0)
            return value;
    }
    return ((uint64_t)getpid() << 32) ^ (uint64_t)time(NULL);
}

int lcs_random_uuid(char *uuid, size_t len)
{
    unsigned char b[16];
    ssize_t n;
    do { n = getrandom(b, sizeof(b), GRND_NONBLOCK); } while (n < 0 && errno == EINTR);
    if (len < LCS_UUID_SIZE || n != (ssize_t)sizeof(b))
        return -1;
    b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
    snprintf(uuid, len, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return 0;
}

bool lcs_valid_uuid(const char *uuid)
{
    if (!uuid || strnlen(uuid, LCS_UUID_SIZE) != LCS_UUID_SIZE - 1)
        return false;
    for (size_t i = 0; i < LCS_UUID_SIZE - 1; i++)
    {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? uuid[i] != '-' : !((uuid[i] >= '0' && uuid[i] <= '9') || (uuid[i] >= 'a' && uuid[i] <= 'f')))
            return false;
    }
    return uuid[14] == '4' && strchr("89ab", uuid[19]);
}

uint64_t lcs_jittered_delay_ms(uint32_t base_ms)
{
    if (!base_ms)
        return 0;

    uint64_t jitter_max = base_ms / 2u;
    if (!jitter_max)
        jitter_max = 1;
    if (jitter_max > 1000u)
        jitter_max = 1000u;
    return (uint64_t)base_ms + (lcs_random_u64() % (jitter_max + 1u));
}

/* Unlike the monotonic clock, this one goes on while the system is suspended:
 * the leases of this host ended meanwhile, and others may run its resources. */
uint64_t lcs_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0)
        return 0;
    return ((uint64_t)ts.tv_sec * 1000ull) + ((uint64_t)ts.tv_nsec / 1000000ull);
}

void lcs_format_duration(uint64_t seconds, char *buf, size_t len)
{
    uint64_t days = seconds / 86400u;
    seconds %= 86400u;
    uint64_t hours = seconds / 3600u;
    seconds %= 3600u;
    uint64_t minutes = seconds / 60u;
    seconds %= 60u;

    if (len == 0)
        return;

    if (days)
    {
        snprintf(buf, len, "%llud %02lluh %02llum %02llus",
                 (unsigned long long)days, (unsigned long long)hours,
                 (unsigned long long)minutes, (unsigned long long)seconds);
    } else if (hours)
    {
        snprintf(buf, len, "%lluh %02llum %02llus",
                 (unsigned long long)hours, (unsigned long long)minutes,
                 (unsigned long long)seconds);
    } else if (minutes)
    {
        snprintf(buf, len, "%llum %02llus", (unsigned long long)minutes, (unsigned long long)seconds);
    } else
    {
        snprintf(buf, len, "%llus", (unsigned long long)seconds);
    }
}
