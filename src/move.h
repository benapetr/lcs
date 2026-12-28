// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#ifndef LCS_MOVE_H
#define LCS_MOVE_H

#include "daemon_state.h"

#include <stdint.h>

// This handles the VIP move operation (usually initiated by lcs resource move via CLI)

int move_start_cli_server(int epoll_fd, int cli_server_slot, uint32_t cli_server_seq, const void *payload, uint32_t len);
int move_start_peer_request(int epoll_fd, int source_node_idx, uint32_t peer_seq, const void *payload, uint32_t len);
int move_start_internal(int epoll_fd, int resource_idx, int target_idx, const char *reason);
bool move_any_active(void);
bool move_active_for_resource(int resource_idx);
/* Whether a move is about to start the resource on this host. */
bool move_brings_here(int resource_idx);
void move_process(int epoll_fd);
void move_cancel_cli_server(int cli_server_slot, uint64_t cli_server_id);
void move_cancel_all(int epoll_fd, const char *reason);

#endif
