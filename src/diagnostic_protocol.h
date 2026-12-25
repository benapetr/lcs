// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_DIAGNOSTIC_PROTOCOL_H
#define LCS_DIAGNOSTIC_PROTOCOL_H
#include "diagnostic.h"
#include "protocol.h"
#define LCS_DIAGNOSTIC_SIZE (2u + 4u + 65u + 33u + 257u)
#define LCS_CLI_RESULT_FORMAT 2u
static inline int lcs_diagnostic_put(lcs_buf_writer_t *w, const lcs_diagnostic_t *d)
{
    if (!memchr(d->subject, 0, sizeof(d->subject)) || !memchr(d->field, 0, sizeof(d->field)) ||
        !memchr(d->value, 0, sizeof(d->value))) return -1;
    return lcs_buf_put_u16(w, d->code) || lcs_buf_put_u32(w, d->line) ||
        lcs_buf_put_fixed_string(w, d->subject, sizeof(d->subject)) ||
        lcs_buf_put_fixed_string(w, d->field, sizeof(d->field)) ||
        lcs_buf_put_fixed_string(w, d->value, sizeof(d->value)) ? -1 : 0;
}
static inline int lcs_diagnostic_string(lcs_buf_reader_t *r, char *out, size_t width)
{
    if (r->off > r->len || width > r->len - r->off) return -1;
    const unsigned char *p = r->data + r->off, *end = memchr(p, 0, width);
    if (!end) return -1;
    for (const unsigned char *q = end; q < p + width; q++) if (*q) return -1;
    memcpy(out, p, width); r->off += width; return 0;
}
static inline int lcs_diagnostic_get(lcs_buf_reader_t *r, lcs_diagnostic_t *d)
{
    lcs_diagnostic_t next = {0};
    if (lcs_buf_get_u16(r, &next.code) || lcs_buf_get_u32(r, &next.line) ||
        lcs_diagnostic_string(r, next.subject, sizeof(next.subject)) ||
        lcs_diagnostic_string(r, next.field, sizeof(next.field)) ||
        lcs_diagnostic_string(r, next.value, sizeof(next.value))) return -1;
    *d = next; return 0;
}
static inline int lcs_cli_result_encode(void *payload, size_t cap, size_t *length,
                                         int32_t status, const lcs_diagnostic_t *d)
{
    lcs_buf_writer_t w; lcs_buf_writer_init(&w, payload, cap);
    if (lcs_buf_put_u16(&w, LCS_CLI_RESULT_FORMAT) || lcs_buf_put_u32(&w, (uint32_t)status) ||
        lcs_diagnostic_put(&w, d)) return -1;
    *length = w.len; return 0;
}
static inline int lcs_cli_result_decode(const void *payload, size_t length,
                                         int32_t *status, lcs_diagnostic_t *d)
{
    lcs_buf_reader_t r; lcs_buf_reader_init(&r, payload, length);
    uint16_t format; uint32_t value; lcs_diagnostic_t next;
    if (lcs_buf_get_u16(&r, &format) || format != LCS_CLI_RESULT_FORMAT ||
        lcs_buf_get_u32(&r, &value) || lcs_diagnostic_get(&r, &next) || r.off != r.len) return -1;
    *status = (int32_t)value; *d = next; return 0;
}
#endif
