// SPDX-License-Identifier: MIT
// The room list (doco/17-room-list.md): what a room's creator has asked to
// have shown on the relay's page, and the sending of it. This part is plain C:
// it makes frame bodies and takes the answers; relay_client.c adds the token and
// does the sending. See "Room listing" in doco/relay-protocol.md.
#ifndef VNET_LISTING_H
#define VNET_LISTING_H

#include "relay_proto.h"

#define LISTING_SENDS 5              // of the first LISTING of a session, then UNSUPPORTED
#define LISTING_FIRST_RETRY_MS 1000u // between them
#define LISTING_RETRY_MS 2000u       // once the relay has answered: between repeats, without end
#define LISTING_CHANGE_MS 2000u      // between two changes (the relay allows that many)

// The largest body listing frames have: type rev[2] len[2] url.
#define LISTING_FRAME_MAX RELAY_ROOM_LINK_MAX

// What the application asked for, in the form it is sent. All zeros: not
// listed. Unused bytes are zero, so two of these can be compared.
typedef struct listing_content {
    uint8_t flags;  // RELAY_LIST_*
    uint8_t max_players;
    uint8_t game_len;
    char game[VNET_MAX_GAME_NAME];
    uint16_t info_len;
    uint8_t info[VNET_MAX_ROOM_INFO * 4];
    uint16_t url_len;
    uint8_t url[VNET_MAX_JOIN_URL];
} listing_content;

typedef struct vnet_listing_state {
    listing_content want;  // the newest the application asked for
    listing_content sent;  // the content of `rev`
    int have_sent;         // a rev has been made in this session
    uint16_t rev;
    uint8_t part;          // the frame type awaiting an answer; 0 = none
    int sends;             // of that frame
    uint64_t next_send, next_change;
    int answered;          // this relay has answered: it knows the frames
    int unsupported;       // it does not, or has the page off
    int refused;           // VNET_LISTING_NO_*
} vnet_listing_state;

// 0, or VNET_EINVAL. NULL and `listed` 0 are always fine.
int vnet__listing_check(const vnet_listing *l);
// Take `l`, which has passed the check, as what is wanted now.
void vnet__listing_set(vnet_listing_state *ls, const vnet_listing *l);
// A new session: a new room, which has nothing yet. What is wanted stays.
void vnet__listing_reset(vnet_listing_state *ls);
// The frame to send now, if there is one: its length (type byte first, no
// token) or 0. `out` holds LISTING_FRAME_MAX bytes.
size_t vnet__listing_poll(vnet_listing_state *ls, uint64_t now, uint8_t *out);
// A LISTING_ACK.
void vnet__listing_ack(vnet_listing_state *ls, uint16_t rev, uint8_t which, uint8_t result, uint64_t now);
// When vnet__listing_poll() next has something to do. 0 if never.
int vnet__listing_next_due(const vnet_listing_state *ls, uint64_t *due);
// VNET_LISTING_*
int vnet__listing_status(const vnet_listing_state *ls);

#endif
