// SPDX-License-Identifier: MIT
// The room list (doco/17-room-list.md): what a room's creator has asked to
// have shown on the relay's page, and the sending of it. This part is plain C:
// it makes frame bodies and takes the answers; relay_client.c adds the token and
// does the sending. See "Room listing" in doco/relay-protocol.md.
#ifndef VNET_LISTING_H
#define VNET_LISTING_H

#include "relay_proto.h"

// Until the relay has answered once: LISTING_SENDS tries a second apart, then
// UNSUPPORTED and one every 30 s. No answer does not prove that the relay is
// old (its answers may have been lost, with the room on its page), so it is
// never given up for good. Only result 2 is final.
#define LISTING_SENDS 5
#define LISTING_FIRST_RETRY_MS 1000u
#define LISTING_QUIET_RETRY_MS 30000u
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

// One per session, which has one room: all zeros to begin with.
typedef struct vnet_listing_state {
    listing_content want;  // the newest the application asked for
    listing_content sent;  // the content of `rev`
    int have_sent;         // a rev has been made in this session
    uint16_t rev;
    uint8_t part;          // the frame type awaiting an answer; 0 = none
    int sends;             // of that frame
    uint64_t next_send, next_change;
    int answered;          // this relay has answered: it knows the frames
    int quiet;             // no answer to LISTING_SENDS tries: asking slowly
    int rejected;          // it answered the LISTING of `rev` with a refusal
    int final;             // result 2: the page is off; nothing more is sent
    int refused;           // VNET_LISTING_NO_*
} vnet_listing_state;

// 0, or VNET_EINVAL. NULL and `listed` 0 are always fine.
int vnet__listing_check(const vnet_listing *l);
// Take `l`, which has passed the check, as what is wanted now.
void vnet__listing_set(vnet_listing_state *ls, const vnet_listing *l);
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
