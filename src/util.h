// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#ifndef LCS_UTIL_H
#define LCS_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

char *lcs_trim(char *s);
int lcs_parse_u32(const char *s, uint32_t *out);
int lcs_parse_u16(const char *s, uint16_t *out);
int lcs_valid_name(const char *s);
size_t lcs_utf8_length(const unsigned char *p);
int lcs_mkdir_parent(const char *path, mode_t mode);
uint64_t lcs_random_u64(void);
/* Random (version 4) identity from the kernel; fails rather than degrading. */
int lcs_random_uuid(char *uuid, size_t len);
/* Only the canonical lowercase version 4 text form is accepted. */
bool lcs_valid_uuid(const char *uuid);
/* A SHA-256 digest as text. */
static inline bool lcs_valid_digest(const char *digest)
{
    size_t i = 0;
    while (digest && i < 64 && ((digest[i] >= '0' && digest[i] <= '9') || (digest[i] >= 'a' && digest[i] <= 'f')))
        i++;
    return i == 64 && !digest[64];
}
uint64_t lcs_jittered_delay_ms(uint32_t base_ms);
uint64_t lcs_now_ms(void);
void lcs_format_duration(uint64_t seconds, char *buf, size_t len);

#endif
