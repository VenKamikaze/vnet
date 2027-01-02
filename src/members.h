// SPDX-License-Identifier: MIT
// Who is in the room (doco/19-member-notices.md): the asking, the lists the
// relay sends, and the notices made from them. This part is plain C: it says
// when a query is due and takes list frames; relay_client.c adds the token and
// does the sending. See "Members" in doco/relay-protocol.md.
#ifndef VNET_MEMBERS_H
#define VNET_MEMBERS_H

#include "relay_proto.h"

// Until the first list: MEMBERS_SENDS queries a second apart, then ENOTSUP and
// one every 30 s. Once there is a list one every 30 s as well: the relay repeats
// a change only so often, and a query with an old revision brings it after that.
#define MEMBERS_SENDS 5
#define MEMBERS_RETRY_MS 1000u
#define MEMBERS_QUIET_RETRY_MS 30000u

// One per session, which has one room: all zeros to begin with, but for `on`.
typedef struct vnet_members_state {
    int on;              // ask for the lists: `api`, or direct paths are on
    int api;             // vnet_config.members: the game may see them
    uint16_t rev;        // of the newest list; 0 = none yet
    int sends;           // queries without a list
    int quiet;           // MEMBERS_SENDS of them: asking slowly
    int ack_due;         // a list has come that wants its acknowledgement
    uint64_t next_send;  // of the next query
    uint32_t timed;      // queries sent when due, acknowledgements left out
    uint32_t old_at;     // `timed` when a list older than `rev` last came; 0 = none since
    uint8_t self;        // this context's address, from the lists' checks

    // Ids by address; 0 = nobody.
    uint16_t here[256];   // in the newest list
    uint16_t told[256];   // what the game has been told is here
    uint16_t first[256];  // in the first list
    // The departures of the newest list: entries as on the wire.
    uint16_t ngone;
    uint8_t gone[RELAY_MEMBERS_MAX * RELAY_MEMBER_ENTRY_LEN];
    // By address, of the list that vnet__members_frame() has just taken: 1 = it
    // names a member as removed that no list before it did.
    uint8_t removed_now[256];
    uint16_t removed_id[256];  // the id last named so
} vnet_members_state;

// The query to send now, if one is due: its length (type byte first, no token)
// or 0. `out` holds RELAY_MEMBERS_QUERY_LEN bytes. Only while in a room.
size_t vnet__members_poll(vnet_members_state *ms, uint64_t now, uint8_t *out);
// A MEMBERS frame, for the member at 10.0.0.<self>. Returns 1 if it is a list
// (taken, or an old one that is ignored), 0 if it is no list at all: nothing
// has changed then.
int vnet__members_frame(vnet_members_state *ms, uint8_t self, const uint8_t *p, size_t n);
// When vnet__members_poll() next has something to do. 0 if never.
int vnet__members_next_due(const vnet_members_state *ms, uint64_t *due);
// vnet_members() and vnet_next_member_event() for a context in a room.
int vnet__members_list(const vnet_members_state *ms, vnet_member *out, int cap);
int vnet__members_event(vnet_members_state *ms, vnet_member_event *out);

#endif
