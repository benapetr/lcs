// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_WAITING_H
#define LCS_WAITING_H
#include "config_bootstrap.h"
#include <signal.h>

/* Serve a host which belongs to no cluster: it neither votes nor hosts, answers
 * pairing requests, and becomes a member through "cluster init" or a join.
 * Requests are handled one at a time. Returns 1 to restart as a member, 0 when
 * stopped, -1 on error. */
int lcs_waiting_run(lcs_config_bootstrap_t *bootstrap, const lcs_config_t *cfg, int cli_fd, int tcp_fd,
                    const volatile sig_atomic_t *stop);
#endif
