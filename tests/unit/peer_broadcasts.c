// SPDX-License-Identifier: GPL-3.0-or-later

#include "peer.h"

#include <arpa/inet.h>
#include <assert.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

daemon_state_t g_state;
static unsigned char output[4][LCS_PEER_OUTBUF_SIZE];
static int snapshot_count;

int cluster_encode_state(unsigned char *payload, size_t cap, size_t *len)
{
    assert(cap >= 1);
    payload[0] = 42;
    *len = 1;
    snapshot_count++;
    return 0;
}

void lcs_log_debug(const char *fmt, ...)
{
    (void)fmt;
}

void lcs_log_debug3(const char *fmt, ...)
{
    (void)fmt;
}

void lcs_log_info(const char *fmt, ...) { (void)fmt; }
uint64_t lcs_now_ms(void) { return 1000; }
void lcs_config_transactions_disconnect(lcs_config_transactions_t *transactions, size_t node) { (void)transactions; (void)node; }

static void test_broadcasts_wait_for_handshake(void)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.cfg.node_count = 4;
    g_state.self_index = 0;
    const peer_conn_state_t states[] = {
        LCS_PEER_DISCONNECTED, LCS_PEER_CONNECTING, LCS_PEER_HELLO_SENT,
    };
    unsigned char commit[] = { 1, 2, 3 };

    for (size_t state = 0; state < sizeof(states) / sizeof(states[0]); state++)
    {
        snapshot_count = 0;
        for (size_t i = 0; i < g_state.cfg.node_count; i++)
        {
            peer_runtime_t *peer = &g_state.peers[i];
            peer->fd = i == 3 ? -1 : (int)i;
            peer->conn_state = i == 2 ? LCS_PEER_ESTABLISHED : states[state];
            peer->outbuf = output[i];
            peer->out_len = peer->out_off = 0;
            peer->state_sync_pending = true;
        }

        /* A renewal on a healthy session must not leak onto a new socket,
         * either ahead of HELLO or while HELLO_ACK is still outstanding. */
        peer_broadcast_lease_commit(-1, commit, sizeof(commit));
        peer_broadcast_state_sync(-1);
        assert(g_state.peers[0].out_len == 0);
        assert(g_state.peers[1].out_len == 0);
        assert(g_state.peers[1].state_sync_pending);
        assert(g_state.peers[3].out_len == 0);
        assert(snapshot_count == 1);

        peer_runtime_t *established = &g_state.peers[2];
        lcs_frame_header_t wire;
        memcpy(&wire, established->outbuf, sizeof(wire));
        assert(ntohs(wire.type) == LCS_MSG_LEASE_COMMIT);
        assert(ntohl(wire.length) == sizeof(commit));
        assert(memcmp(established->outbuf + sizeof(wire), commit, sizeof(commit)) == 0);
        memcpy(&wire, established->outbuf + sizeof(wire) + sizeof(commit), sizeof(wire));
        assert(ntohs(wire.type) == LCS_MSG_STATE_SYNC_REQ);
        assert(!established->state_sync_pending);

        /* Once that same session finishes HELLO, broadcasts resume. */
        g_state.peers[1].conn_state = LCS_PEER_ESTABLISHED;
        peer_broadcast_lease_commit(-1, commit, sizeof(commit));
        assert(g_state.peers[1].out_len == sizeof(wire) + sizeof(commit));
    }
}

static void test_config_status_feature_gate(void)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.cfg.node_count = 2;
    peer_runtime_t *peer = &g_state.peers[1];
    peer->fd = 1;
    peer->outbuf = output[1];
    unsigned char payload[] = {1};
    const peer_conn_state_t states[] = {LCS_PEER_DISCONNECTED, LCS_PEER_CONNECTING, LCS_PEER_HELLO_SENT};
    peer->protocol_version = 6;
    for (size_t i = 0; i < sizeof(states) / sizeof(states[0]); i++)
    {
        peer->conn_state = states[i];
        assert(peer_queue_config_status(-1, 1, payload, sizeof(payload)) == 1);
        assert(peer_queue_config_readiness(-1, 1, LCS_MSG_CONFIG_READINESS_QUERY, payload, sizeof(payload)) == 1);
        assert(peer_queue_config_readiness(-1, 1, LCS_MSG_CONFIG_READINESS_REPLY, payload, sizeof(payload)) == 1);
        assert(peer_queue_config_freeze(-1, 1, LCS_MSG_CONFIG_FREEZE_QUERY, payload, sizeof(payload)) == 1);
        assert(peer_queue_config_freeze(-1, 1, LCS_MSG_CONFIG_FREEZE_REPLY, payload, sizeof(payload)) == 1);
        assert(peer_queue_config_transaction(-1, 1, LCS_MSG_CONFIG_TX_CONTROL, payload, sizeof(payload)) == 1);
        assert(!peer->out_len);
    }
    peer->conn_state = LCS_PEER_ESTABLISHED;
    peer->protocol_version = 5;
    assert(peer_queue_config_status(-1, 1, payload, sizeof(payload)) == 1);
    assert(peer_queue_config_readiness(-1, 1, LCS_MSG_CONFIG_READINESS_QUERY, payload, sizeof(payload)) == 1);
    assert(peer_queue_config_readiness(-1, 1, LCS_MSG_CONFIG_READINESS_REPLY, payload, sizeof(payload)) == 1);
    assert(peer_queue_config_freeze(-1, 1, LCS_MSG_CONFIG_FREEZE_QUERY, payload, sizeof(payload)) == 1);
    assert(peer_queue_config_transaction(-1, 1, LCS_MSG_CONFIG_TX_CONTROL, payload, sizeof(payload)) == 1);
    assert(!peer->out_len);
    peer->protocol_version = 6;
    peer->instance_id = 123;
    assert(!peer_queue_config_freeze(-1, 1, LCS_MSG_CONFIG_FREEZE_QUERY, payload, sizeof(payload)));
    lcs_frame_header_t freeze_header; memcpy(&freeze_header, peer->outbuf, sizeof(freeze_header));
    assert(ntohs(freeze_header.type) == LCS_MSG_CONFIG_FREEZE_QUERY); peer->out_len = 0;
    assert(peer_queue_config_status(-1, 1, payload, sizeof(payload)) == 0);
    lcs_frame_header_t header;
    memcpy(&header, peer->outbuf, sizeof(header));
    assert(ntohs(header.type) == LCS_MSG_CONFIG_BOOTSTRAP_STATUS);
    peer->out_len = 0;
    assert(!peer_queue_config_readiness(-1, 1, LCS_MSG_CONFIG_READINESS_QUERY, payload, sizeof(payload)));
    memcpy(&header, peer->outbuf, sizeof(header));
    assert(ntohs(header.type) == LCS_MSG_CONFIG_READINESS_QUERY);
    peer->out_len = 0;
    assert(!peer_queue_config_readiness(-1, 1, LCS_MSG_CONFIG_READINESS_REPLY, payload, sizeof(payload)));
    memcpy(&header, peer->outbuf, sizeof(header));
    assert(ntohs(header.type) == LCS_MSG_CONFIG_READINESS_REPLY);
    peer->out_len = 0;
    assert(!peer_queue_config_transaction(-1, 1, LCS_MSG_CONFIG_TX_CONTROL, payload, sizeof(payload)));
    memcpy(&header, peer->outbuf, sizeof(header));
    assert(ntohs(header.type) == LCS_MSG_CONFIG_TX_CONTROL);
}

/* A document for a slow host leaves room for messages which cannot wait. */
static void test_long_document_leaves_room(void)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.cfg.node_count = 2;
    peer_runtime_t *peer = &g_state.peers[1];
    peer->fd = 1; peer->outbuf = output[1]; peer->conn_state = LCS_PEER_ESTABLISHED; peer->protocol_version = 6;
    static unsigned char payload[LCS_MAX_FRAME];
    size_t chunks = 0;
    while (!peer_queue_config_transaction(-1, 1, LCS_MSG_CONFIG_TX_CHUNK, payload, 16u * 1024u)) assert(++chunks < 100);
    assert(chunks == 4);
    assert(!peer_queue_config_status(-1, 1, payload, sizeof(payload)));
    assert(!peer_queue_config_status(-1, 1, payload, sizeof(payload)));
    /* It continues once enough was sent. */
    peer->out_off = peer->out_len - 1000;
    assert(!peer_queue_config_transaction(-1, 1, LCS_MSG_CONFIG_TX_CHUNK, payload, 16u * 1024u));
}

static void test_resource_generation_admission(void)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.cfg.node_count = 2; g_state.self_index = 0; g_state.instance_id = 100;
    g_state.resource_generation_enabled = g_state.resource_generation_admitted = true;
    g_state.resource_generation.revision = 7;
    memset(g_state.resource_generation.membership, 'a', 64);
    memset(g_state.resource_generation.digest, 'b', 64);
    peer_runtime_t *peer = &g_state.peers[1];
    peer->fd = 1; peer->conn_state = LCS_PEER_ESTABLISHED; peer->protocol_version = 6;
    peer->instance_id = 101; peer->outbuf = output[1];
    unsigned char message[] = {1, 2, 3}, payload[256]; size_t length;
    /* Configuration traffic is independent of resource-generation matching. */
    assert(!peer_queue_config_transaction(-1, 1, LCS_MSG_CONFIG_TX_CONTROL, message, sizeof(message)));
    peer->out_len = 0;
    peer_broadcast_lease_commit(-1, message, sizeof(message));
    assert(!peer->out_len);
    lcs_frame_header_t wire = {.type = LCS_MSG_HEARTBEAT, .seq = 50, .length = 1}, inner;
    const void *body;
    peer->voting_ready = peer->initial_sync_complete = true;
    assert(peer_decode_resource_frame(1, &wire, message, &inner, &body) == 1);
    assert(!peer->voting_ready && !peer->initial_sync_complete);
    assert(!lcs_resource_frame_prefix(&g_state.resource_generation, 101, 100, LCS_MSG_HEARTBEAT,
                                        1, payload, sizeof(payload), &length));
    payload[length++] = 1;
    wire.type = LCS_MSG_RESOURCE_FRAME; wire.length = (uint32_t)length;
    assert(!peer_decode_resource_frame(1, &wire, payload, &inner, &body));
    assert(peer->resource_generation_matches && inner.type == LCS_MSG_HEARTBEAT && inner.seq == 50 && inner.length == 1);
    assert(*(const unsigned char *)body == 1);
    peer_broadcast_lease_commit(-1, message, sizeof(message));
    lcs_frame_header_t output_header;
    memcpy(&output_header, peer->outbuf, sizeof(output_header));
    assert(ntohs(output_header.type) == LCS_MSG_RESOURCE_FRAME);
    lcs_resource_generation_t decoded; uint16_t type; size_t count;
    assert(!lcs_resource_frame_decode(peer->outbuf + sizeof(output_header), ntohl(output_header.length),
        100, 101, &decoded, &type, &body, &count));
    assert(type == LCS_MSG_LEASE_COMMIT && count == sizeof(message) && !memcmp(body, message, count));
    /* Inner replies retain their original RPC type and sequence after validation. */
    assert(!lcs_resource_frame_prefix(&g_state.resource_generation, 101, 100, LCS_MSG_LEASE_ACK,
                                        0, payload, sizeof(payload), &length));
    wire.length = (uint32_t)length;
    assert(!peer_decode_resource_frame(1, &wire, payload, &inner, &body) && inner.type == LCS_MSG_LEASE_ACK);
    assert(inner.seq == wire.seq && !inner.length);
    /* A newer catalog keeps the transport, but requires fresh resource sync. */
    lcs_resource_generation_t older = g_state.resource_generation, newer = older; newer.revision++;
    peer->voting_ready = peer->initial_sync_complete = true;
    peer->start_failed_mask = 1;
    assert(!lcs_resource_frame_prefix(&newer, 101, 100, LCS_MSG_LEASE_ACK, 0, payload, sizeof(payload), &length));
    wire.length = (uint32_t)length;
    assert(peer_decode_resource_frame(1, &wire, payload, &inner, &body) == 1);
    assert(peer->fd == 1 && peer->conn_state == LCS_PEER_ESTABLISHED);
    assert(!peer->resource_generation_matches && !peer->voting_ready && !peer->initial_sync_complete && !peer->start_failed_mask);
    assert(peer->state_sync_pending && peer->resource_generation.revision == newer.revision);
    g_state.resource_generation = newer;
    assert(!peer_decode_resource_frame(1, &wire, payload, &inner, &body));
    peer->voting_ready = peer->initial_sync_complete = true;
    assert(!lcs_resource_frame_prefix(&older, 101, 100, LCS_MSG_LEASE_ACK, 0, payload, sizeof(payload), &length));
    wire.length = (uint32_t)length;
    assert(peer_decode_resource_frame(1, &wire, payload, &inner, &body) == 1);
    assert(peer->resource_generation_matches && peer->voting_ready && peer->initial_sync_complete);
    assert(peer->resource_generation.revision == newer.revision);
    lcs_resource_generation_t forged = newer; forged.digest[0] = 'c';
    assert(!lcs_resource_frame_prefix(&forged, 101, 100, LCS_MSG_LEASE_ACK, 0, payload, sizeof(payload), &length));
    wire.length = (uint32_t)length;
    assert(peer_decode_resource_frame(1, &wire, payload, &inner, &body) < 0);
    forged = newer; forged.membership[0] = 'c';
    assert(!lcs_resource_frame_prefix(&forged, 101, 100, LCS_MSG_LEASE_ACK, 0, payload, sizeof(payload), &length));
    wire.length = (uint32_t)length;
    assert(peer_decode_resource_frame(1, &wire, payload, &inner, &body) < 0);
    assert(!lcs_resource_frame_prefix(&newer, 101, 100, LCS_MSG_LEASE_ACK, 0, payload, sizeof(payload), &length));
    wire.type = LCS_MSG_CONFIG_TX_CONTROL; wire.length = sizeof(message);
    assert(!peer_decode_resource_frame(1, &wire, message, &inner, &body));
    /* Neither legacy local authority nor wire 5 may consume wrapped resource state. */
    peer->resource_generation_known = false; g_state.resource_generation_enabled = false;
    wire.type = LCS_MSG_RESOURCE_FRAME; wire.length = (uint32_t)length;
    assert(peer_decode_resource_frame(1, &wire, payload, &inner, &body) == 1);
    wire.type = LCS_MSG_HEARTBEAT; wire.length = 1;
    assert(peer_decode_resource_frame(1, &wire, message, &inner, &body) == 1);
    wire.type = LCS_MSG_RESOURCE_FRAME; wire.length = (uint32_t)length;
    peer->protocol_version = 5;
    assert(peer_decode_resource_frame(1, &wire, payload, &inner, &body) < 0);
    g_state.resource_generation_enabled = true; g_state.resource_generation_admitted = false;
    peer->protocol_version = 6; peer->out_len = 0;
    peer_broadcast_lease_commit(-1, message, sizeof(message));
    assert(!peer->out_len);
    g_state.resource_generation_admitted = true; g_state.config_application_remapping = true;
    peer->state_sync_pending = true;
    peer_broadcast_state_sync(-1);
    assert(!peer->out_len && peer->state_sync_pending);
}

static int answers;
static void count_answer(void *ctx, int status, const unsigned char *payload, uint32_t len)
{
    (void)ctx; (void)payload; (void)len;
    assert(status == -1);
    answers++;
}

static void test_generation_cancels_only_resource_rpcs(void)
{
    memset(&g_state, 0, sizeof(g_state)); g_state.cfg.node_count = 2;
    peer_runtime_t *peer = &g_state.peers[1];
    peer->fd = 77; peer->conn_state = LCS_PEER_ESTABLISHED;
    uint32_t length = 0; answers = 0;
    peer->in_flight[0] = (peer_rpc_runtime_t){.active = true, .req_type = LCS_MSG_LEASE_REQ, .callback = count_answer, .resp_len = &length};
    peer->in_flight[1] = (peer_rpc_runtime_t){.active = true, .req_type = LCS_MSG_CONFIG_TX_CONTROL, .callback = count_answer, .resp_len = &length};
    peer->out_len = 55; peer->out_off = 7; peer->in_len = 9;
    peer_invalidate_resource_rpcs();
    assert(answers == 1 && !peer->in_flight[0].active && peer->in_flight[1].active);
    assert(peer->fd == 77 && peer->conn_state == LCS_PEER_ESTABLISHED);
    assert(peer->out_len == 55 && peer->out_off == 7 && peer->in_len == 9);
}


/* Operations count the requests which they wait for. One which cannot be sent
 * is reported by the result alone; earlier ones fail through the callback. */
static void test_failed_request_is_reported_once(void)
{
    memset(&g_state, 0, sizeof(g_state)); answers = 0;
    g_state.cfg.node_count = 2;
    peer_runtime_t *peer = &g_state.peers[1];
    unsigned char answer[16]; uint32_t length; int pair[2], epoll_fd = epoll_create1(0);
    assert(epoll_fd >= 0 && !socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    peer->fd = pair[0]; peer->conn_state = LCS_PEER_ESTABLISHED; peer->outbuf = malloc(LCS_PEER_OUTBUF_SIZE); peer->online = true;
    struct epoll_event event = {.events = EPOLLIN};
    assert(peer->outbuf && !epoll_ctl(epoll_fd, EPOLL_CTL_ADD, pair[0], &event));
    assert(!peer_rpc_async(epoll_fd, 1, LCS_MSG_LEASE_REQ, "x", 1, LCS_MSG_LEASE_ACK, answer, sizeof(answer), &length, 1000, count_answer, &answers));
    assert(!answers);
    signal(SIGPIPE, SIG_IGN); close(pair[1]);
    assert(peer_rpc_async(epoll_fd, 1, LCS_MSG_LEASE_REQ, "x", 1, LCS_MSG_LEASE_ACK, answer, sizeof(answer), &length, 1000, count_answer, &length) == -1);
    assert(answers == 1 && peer->fd == -1 && !peer->online);
    close(epoll_fd);
}

int main(void)
{
    test_broadcasts_wait_for_handshake();
    test_config_status_feature_gate();
    test_long_document_leaves_room();
    test_resource_generation_admission();
    test_generation_cancels_only_resource_rpcs();
    test_failed_request_is_reported_once();
    return 0;
}
