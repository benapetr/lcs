// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#ifndef LCS_METRICS_H
#define LCS_METRICS_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/epoll.h>

bool lcs_metrics_is_event(uint32_t event_id);
void lcs_metrics_event(int epoll_fd, int listen_fd, const struct epoll_event *event);
/* Close connections which did not send a request or read the answer in time. */
void lcs_metrics_expire(void);
void lcs_metrics_close_all(void);

#endif
