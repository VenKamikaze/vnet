// SPDX-License-Identifier: MIT
// The host's controls (doco/21-host-controls.md): what the game has asked for,
// one operation at a time on its way to the relay, and the results. This part is
// plain C: it says when a frame is due and takes the answers; relay_client.c adds
// the token and does the sending. See "The host's controls" in
// doco/relay-protocol.md.
#ifndef VNET_HOST_H
#define VNET_HOST_H

#include "relay_proto.h"

#define HOST_QUEUE 16          // waiting and not yet collected, together
#define HOST_SENDS 5           // tries before the relay is taken not to know them
#define HOST_RETRY_MS 1000u

typedef struct host_op {
    uint8_t what;    // VNET_HOST_REMOVE ...
    uint8_t on;      // REMOVE: and ban it. LOCK: locked
    uint8_t octet;   // REMOVE: whom
    uint8_t result;  // VNET_HOST_DONE ..., once answered
    uint16_t id;
    uint8_t sent;  // it was on its way, with
    uint16_t seq;  // this number
    // PASSWORD: its length and bytes, wiped once it is answered or given up.
    uint8_t pw[1 + RELAY_PASSWORD_MAX];
} host_op;

// A room that was made with a password (vnet_config.password) is not announced
// before the relay has it.
#define HOST_HOLD_NONE 0
#define HOST_HOLD_WAIT 1    // no answer yet
#define HOST_HOLD_FAILED 2  // it has none: refused, or a relay that cannot

// All zeros to begin with.
typedef struct vnet_host_state {
    host_op q[HOST_QUEUE];  // a ring: `done` answered ones, then the rest
    int head, n, done;
    uint16_t seq;           // of the operation on its way
    int out;                // one is on its way
    int sends;
    uint64_t next_send;
    int answered;           // the relay has answered one: it knows them
    int unsupported;        // it has not, five times
    int hold;               // HOST_HOLD_*
} vnet_host_state;

// Queue an operation (`who` for REMOVE only, `password` for PASSWORD only, both
// checked by the caller; `on` is to ban or to lock). 0 or VNET_EAGAIN.
int vnet__host_add(vnet_host_state *hs, int what, const vnet_member *who, int on, const char *password);
// Wipe every password that waits: the context has failed, and none goes out.
void vnet__host_forget(vnet_host_state *hs);
// Zero `n` bytes that held a password, in a way that is not optimised away.
void vnet__wipe(void *p, size_t n);
// The frame to send now, if one is due: its length (type byte first, no token)
// or 0. `out` holds RELAY_HOST_LEN_MAX bytes. Only while in a room.
size_t vnet__host_poll(vnet_host_state *hs, uint64_t now, uint8_t *out);
// A HOST_ACK. One that comes after the tries were given up still counts, for
// the result it belongs to if that has not been collected.
void vnet__host_ack(vnet_host_state *hs, uint16_t seq, uint8_t result);
// When vnet__host_poll() next has something to do. 0 if never.
int vnet__host_next_due(const vnet_host_state *hs, uint64_t *due);
// vnet_next_host_result().
int vnet__host_next(vnet_host_state *hs, vnet_host_result *out);

#endif
