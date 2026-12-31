// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#ifndef LCS_PROTOCOL_H
#define LCS_PROTOCOL_H

#include "common.h"

#include <stddef.h>
#include <stdint.h>

#define LCS_PROTO_MAGIC 0x4c435331u
#define LCS_PEER_PROTO_MIN_VERSION 5
#define LCS_PEER_PROTO_VERSION 6
#define LCS_PROTO_FEATURE_CONFIG_STATUS 6
#define LCS_PROTO_FEATURE_CONFIG_READINESS 6
#define LCS_PROTO_FEATURE_CONFIG_FREEZE 6
#define LCS_PROTO_FEATURE_CONFIG_TRANSACTIONS 6
#define LCS_PROTO_FEATURE_RESOURCE_RELOAD 5
#define LCS_LOCAL_PROTO_VERSION 1005
#define LCS_PROTO_FEATURE_RESOURCE_GENERATION 6
#define LCS_PROTO_FEATURE_MOVE_RESULT 6 /* A move is answered when the resource runs. */
#define LCS_MAX_FRAME (64u * 1024u)

typedef enum
{
    LCS_MSG_STATUS_REQ = 1,
    LCS_MSG_STATUS_RESP = 2,
    LCS_MSG_MOVE_REQ = 3,
    LCS_MSG_MOVE_RESP = 4,
    LCS_MSG_ERROR = 5,
    LCS_MSG_CLEAR_CONFLICT_REQ = 6,
    LCS_MSG_CLEAR_CONFLICT_RESP = 7,
    LCS_MSG_RESOURCE_START_REQ = 8,
    LCS_MSG_RESOURCE_START_RESP = 9,
    LCS_MSG_RESOURCE_STOP_REQ = 10,
    LCS_MSG_RESOURCE_STOP_RESP = 11,
    LCS_MSG_RELOAD_REQ = 12,
    LCS_MSG_RELOAD_RESP = 13,
    LCS_MSG_CONFIG_STATUS_REQ = 14,
    LCS_MSG_CONFIG_STATUS_RESP = 15,
    LCS_MSG_HELLO = 16,
    LCS_MSG_HELLO_ACK = 17,
    LCS_MSG_STATE_SYNC_REQ = 18,
    LCS_MSG_STATE_SYNC_RESP = 19,
    LCS_MSG_LEASE_REQ = 20,
    LCS_MSG_LEASE_ACK = 21,
    LCS_MSG_LEASE_RENEW = 22,
    LCS_MSG_LEASE_RELEASE = 23,
    LCS_MSG_OWNER_RELEASE_REQ = 24,
    LCS_MSG_OWNER_RELEASE_RESP = 25,
    LCS_MSG_HEARTBEAT = 26,
    LCS_MSG_LEASE_COMMIT = 27,
    LCS_MSG_CONFIG_RELOAD = 28,
    LCS_MSG_CONFIG_RELOAD_COMMIT = 29,
    LCS_MSG_CONFIG_BOOTSTRAP_STATUS = 30,
    LCS_MSG_CONFIG_READINESS_QUERY = 31,
    LCS_MSG_CONFIG_READINESS_REPLY = 32,
    LCS_MSG_CONFIG_TX_CONTROL = 33,
    LCS_MSG_CONFIG_TX_BEGIN = 34,
    LCS_MSG_CONFIG_TX_CHUNK = 35,
    LCS_MSG_CONFIG_TX_END = 36,
    LCS_MSG_RESOURCE_FRAME = 37,
    LCS_MSG_CONFIG_EXPORT_REQ = 39, /* Local Unix socket only. */
    LCS_MSG_CONFIG_EXPORT_CHUNK = 40,
    LCS_MSG_CONFIG_REQUEST_STATUS_REQ = 41, /* Local Unix socket only. */
    LCS_MSG_CONFIG_REQUEST_STATUS_RESP = 42,
    LCS_MSG_CONFIG_MUTATION_REQ = 43, /* Local Unix socket only. */
    LCS_MSG_CONFIG_MUTATION_RESP = 44,
    LCS_MSG_CONFIG_IMPORT_BEGIN = 45, /* Local Unix socket only. */
    LCS_MSG_CONFIG_IMPORT_CHUNK = 46,
    LCS_MSG_CONFIG_FREEZE_QUERY = 47,
    LCS_MSG_CONFIG_FREEZE_REPLY = 48,
    LCS_MSG_HOST_REMOVED = 49,         /* Answer to the HELLO of a host which was removed. */
    LCS_MSG_PAIR_QUERY = 50,           /* From "lcs host add"; see pairing.h. */
    LCS_MSG_PAIR_INFO = 51,
    LCS_MSG_JOIN_CHUNK = 52,           /* Waiting hosts only. */
    LCS_MSG_JOIN_RESULT = 53,
    LCS_MSG_CLUSTER_INIT_REQ = 54,     /* Local Unix socket only. */
    LCS_MSG_CLUSTER_INIT_RESP = 55,
} lcs_msg_type_t;

typedef struct
{
    uint32_t magic;
    uint16_t type;
    uint16_t flags;
    uint32_t length;
    uint32_t seq;
} lcs_frame_header_t;

typedef struct
{
    unsigned char *data;
    size_t len;
    size_t cap;
} lcs_buf_writer_t;

typedef struct
{
    const unsigned char *data;
    size_t len;
    size_t off;
} lcs_buf_reader_t;

void lcs_buf_writer_init(lcs_buf_writer_t *w, void *data, size_t cap);
int lcs_buf_put_u8(lcs_buf_writer_t *w, uint8_t v);
int lcs_buf_put_u16(lcs_buf_writer_t *w, uint16_t v);
int lcs_buf_put_u32(lcs_buf_writer_t *w, uint32_t v);
int lcs_buf_put_u64(lcs_buf_writer_t *w, uint64_t v);
int lcs_buf_put_fixed_string(lcs_buf_writer_t *w, const char *s, size_t width);

void lcs_buf_reader_init(lcs_buf_reader_t *r, const void *data, size_t len);
int lcs_buf_get_u8(lcs_buf_reader_t *r, uint8_t *v);
int lcs_buf_get_u16(lcs_buf_reader_t *r, uint16_t *v);
int lcs_buf_get_u32(lcs_buf_reader_t *r, uint32_t *v);
int lcs_buf_get_u64(lcs_buf_reader_t *r, uint64_t *v);
int lcs_buf_get_fixed_string(lcs_buf_reader_t *r, char *dst, size_t dst_len, size_t width);
/* Only a terminated string padded with zeros is accepted. */
int lcs_buf_get_padded_string(lcs_buf_reader_t *r, char *dst, size_t width);

void lcs_encode_frame_header(void *encoded, uint16_t type, uint32_t seq, uint32_t length);
/* Reject a header which is invalid or announces more than payload_cap bytes. */
int lcs_decode_frame_header(const void *encoded, lcs_frame_header_t *hdr, size_t payload_cap);
int lcs_read_frame(int fd, lcs_frame_header_t *hdr, void *payload, size_t payload_cap);
int lcs_write_frame(int fd, uint16_t type, uint32_t seq, const void *payload, uint32_t length);
uint32_t lcs_next_seq(void);
const char *lcs_protocol_error(void);
int lcs_protocol_negotiate(uint16_t local_min, uint16_t local_max,
                           uint16_t remote_min, uint16_t remote_max,
                           uint16_t *effective);
const char *lcs_peer_protocol_release(uint16_t version);

int lcs_encode_move_req(void *payload, size_t cap, size_t *len,  const char *vip, const char *target_node);
int lcs_decode_move_req(const void *payload, size_t len, char *vip, size_t vip_len, char *target_node, size_t target_node_len);
int lcs_encode_clear_conflict_req(void *payload, size_t cap, size_t *len, const char *vip);
int lcs_decode_clear_conflict_req(const void *payload, size_t len, char *vip, size_t vip_len);
int lcs_encode_resource_req(void *payload, size_t cap, size_t *len, const char *resource);
int lcs_decode_resource_req(const void *payload, size_t len, char *resource, size_t resource_len);
int lcs_encode_simple_resp(void *payload, size_t cap, size_t *len, int32_t status, const char *message);
int lcs_decode_simple_resp(const void *payload, size_t len, int32_t *status, char *message, size_t message_len);

int lcs_encode_status_header(lcs_buf_writer_t *w, uint16_t node_count,
                             uint16_t resource_count, uint16_t self_node,
                             uint16_t quorum_needed, uint16_t votes_seen,
                             uint8_t has_quorum,
                             uint64_t membership_seconds,
                             uint16_t effective_protocol);
int lcs_decode_status_header(lcs_buf_reader_t *r, uint16_t *node_count,
                             uint16_t *resource_count, uint16_t *self_node,
                             uint16_t *quorum_needed, uint16_t *votes_seen,
                             uint8_t *has_quorum,
                             uint64_t *membership_seconds,
                             uint16_t *effective_protocol);
int lcs_encode_status_node(lcs_buf_writer_t *w, uint16_t id, uint16_t role,
                           uint8_t state, uint8_t self, const char *name);
int lcs_decode_status_node(lcs_buf_reader_t *r, uint16_t *id, uint16_t *role,
                           uint8_t *state, uint8_t *self,
                           char *name, size_t name_len);
int lcs_encode_status_resource(lcs_buf_writer_t *w, uint16_t id, uint16_t owner_node,
                          uint64_t epoch, uint64_t lease_id, uint8_t state,
                          const char *name, const char *address,
                          const char *interface, const char *group,
                          uint32_t priority, const char *home_node,
                          const char *resource_type,
                          const char *systemd_unit,
                          uint8_t home_blocked, uint8_t disabled,
                          const char *reason);
int lcs_decode_status_resource(lcs_buf_reader_t *r, uint16_t *id, uint16_t *owner_node,
                          uint64_t *epoch, uint64_t *lease_id, uint8_t *state,
                          char *name, size_t name_len,
                          char *address, size_t address_len,
                          char *interface, size_t interface_len,
                          char *group, size_t group_len,
                          uint32_t *priority,
                          char *home_node, size_t home_node_len,
                          char *resource_type, size_t resource_type_len,
                          char *systemd_unit, size_t systemd_unit_len,
                          uint8_t *home_blocked,
                          uint8_t *disabled,
                          char *reason, size_t reason_len);

#endif
