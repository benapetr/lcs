// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#ifndef LCS_GROUP_H
#define LCS_GROUP_H

#include <stdbool.h>

int group_auto_place_target(int resource_idx);
int group_move_anchor_resource(int resource_idx);
/* Whether moving a running resource there makes sense. */
bool group_node_can_start(int resource_idx, int node);
/* Whether another member of its strict anti-affinity group runs there. */
bool group_keeps_away(int resource_idx, int node);
void group_log_strict_warnings(void);
void group_rebalance(int epoll_fd);

#endif
