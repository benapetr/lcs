// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_BACKEND_RESULT_H
#define LCS_BACKEND_RESULT_H
#include <stdbool.h>
#include <stdint.h>
/* Failures carry two independent facts. Only cleanup success (0) proves the
 * stop operation completed. Never turn a permanent failure into stop proof.
 * Negative values survive worker collection; existing success checks stay exact. */
enum {
    LCS_BACKEND_RETRY = -1,
    LCS_BACKEND_PERMANENT = -2,
    LCS_BACKEND_PERMANENT_INACTIVE = -3,
    LCS_BACKEND_RETRY_INACTIVE = -4,
};
static inline bool lcs_backend_retryable(int result)
{ return result != LCS_BACKEND_PERMANENT && result != LCS_BACKEND_PERMANENT_INACTIVE; }
static inline bool lcs_backend_inactive(int result)
{ return result == LCS_BACKEND_PERMANENT_INACTIVE || result == LCS_BACKEND_RETRY_INACTIVE; }
static inline unsigned lcs_backend_exit(int result)
{ return result < 0 && result >= -4 ? (unsigned)-result : result == 0 ? 0u : 1u; }
static inline int lcs_backend_from_exit(unsigned code)
{ return code <= 4 ? -(int)code : LCS_BACKEND_RETRY; }
static inline uint64_t lcs_backend_backoff(unsigned *attempt)
{
    if (*attempt < 6) ++*attempt;
    uint64_t delay = UINT64_C(1000) << (*attempt ? *attempt - 1 : 0);
    return delay > 30000 ? 30000 : delay;
}
#endif
