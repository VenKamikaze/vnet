// SPDX-License-Identifier: MIT
// Direct peer paths (doco/16-direct-peer-paths.md): the path table of a relay
// context, the peer control messages that set a path up, and the state machine
// that switches a peer between the relay and a direct path. This part is plain
// C and knows nothing about browsers: the peer connections themselves are made
// through direct_rtc_ops (direct_rtc.c in a browser, a fake in the tests).
#ifndef VNET_DIRECT_H
#define VNET_DIRECT_H

#include "vnet_internal.h"

// ---- peer control messages: DATA to another member, both ports 0
// 'V' 'D' ver type session[4] seq[2] frag nfrags body
#define DIRECT_VER 1
#define DIRECT_HDR 12
#define DIRECT_BODY_MAX (VNET_MAX_DATAGRAM - DIRECT_HDR)
#define DIRECT_MAX_FRAGS 8
#define DIRECT_SDP_MAX (DIRECT_BODY_MAX * DIRECT_MAX_FRAGS)

#define DIRECT_T_HELLO 1
#define DIRECT_T_OFFER 2
#define DIRECT_T_ANSWER 3
#define DIRECT_T_CANDIDATE 4
#define DIRECT_T_ACK 5
#define DIRECT_T_NOPE 6
#define DIRECT_T_DOWN 7
#define DIRECT_T_ECHO 8        // "send this back" (session 0, seq: the echo's number)
#define DIRECT_T_ECHO_REPLY 9

#define DIRECT_CAP_RTC 0x01  // HELLO body, bit 0: WebRTC data channel

// NOPE body (vnet 0.9.0): why not. None, or 0: no reason given.
#define DIRECT_NO_OFF 1       // direct paths are off here
#define DIRECT_NO_WEBRTC 2    // no peer connections in this build or page
#define DIRECT_NO_NOT_NOW 3   // nothing to do with either: too early, no resources, not agreed
#define DIRECT_NO_FAILED 4    // an attempt broke down here: do not wait for us

// Sequence numbers of one attempt run from 1 to this; that also bounds the
// number of candidates either side can make the other take.
#define DIRECT_MAX_SEQ 63

// ---- timing (ms) and limits
#define DIRECT_RESEND_MS 250u
#define DIRECT_MAX_SENDS 8
#define DIRECT_ATTEMPT_MS 15000u        // PROBING for this long is a failure
#define DIRECT_BACKOFF_FIRST_MS 30000u
#define DIRECT_BACKOFF_MAX_MS 300000u
#define DIRECT_MAX_FAILS 5              // in a row; then only a HELLO or a network change
#define DIRECT_STABLE_MS 30000u         // a path that lasted this long forgets earlier failures
#define DIRECT_DROP_RETRY_MS 2000u      // and is retried this soon when it drops
#define DIRECT_HELLO_START_MS 10000u    // a peer's HELLOs start at most one attempt in this time
#define DIRECT_STARTS 16                // and those of all peers together this many,
#define DIRECT_START_EVERY_MS 1000u     // plus one in this time
#define DIRECT_TRAFFIC_MS 5000u         // "there is still traffic": a game datagram this recently
// While a path is up (see "a path that goes silent" in direct.c)
#define DIRECT_PING_MS 200u             // a ping when nothing else has gone out for this long
#define DIRECT_SILENT_MS 1100u          // five pings in a row are missing: send through the relay
#define DIRECT_QUIET_MS 450u            // two pings are missing, and the peer uses the relay: likewise, and
#define DIRECT_DOUBT_MS 500u            // for this long do not believe that it hears us
#define DIRECT_SILENT_DROP_MS 15000u    // give the path up
#define DIRECT_HOLD_MS 500u             // heard again for this long, and still: back to the direct path,
#define DIRECT_HOLD_DOUBLINGS 4         // twice as long after each further silence, up to 8 s
#define DIRECT_STALL_MS 250u            // time between two polls beyond this is our own silence
// Datagrams through the relay although the peer says that it hears us directly
#define DIRECT_RELAY_HEARD_MS 500u      // count at most one in this time;
#define DIRECT_RELAY_HEARD_MIN 3        // this many: the address has a new owner
#define DIRECT_TAIL_MS 1000u            // none this soon after switching to the path,
#define DIRECT_TAILS 4                  // but only the first few times
// The round trip to each player (doco/20-peer-info.md)
// The list of who is in the room can come after a new member's first messages
// (the relay may hold it back for a second): what began within this time of it
// is taken to be with whoever has the address now.
#define DIRECT_LATE_LIST_MS 3000u
#define DIRECT_ECHO_MS 2000u         // between two echoes to one player,
#define DIRECT_ECHO_EARLY_MS 1000u   // after a change of path: not sooner than this after the last
#define DIRECT_ECHO_GAP_MS 100u      // and between any two: with many players the turns are longer
#define DIRECT_ECHO_LATEST_MS 2000u  // an answer later than this does not count
#define DIRECT_ECHO_LOOK_MS 200u     // poll this often while one is out, so as not to be taken for stalled
#define DIRECT_RTT_STALE_MS 10000u   // this long without an answer: not known
#define DIRECT_ECHO_ANSWER_MS 250u   // answers: one per peer in this time,
#define DIRECT_ECHO_ANSWERS 32       // and for all peers together this many,
#define DIRECT_ECHO_ANSWER_EVERY_MS 50u  // plus one in this time
// Limits on what other members can make us send (it counts against our own rate
// limit at the relay). An honest peer repeats a message every DIRECT_RESEND_MS.
#define DIRECT_ANSWER_MS 125u           // between two answers to one peer,
#define DIRECT_ANSWER_SHARE_MS 25u      // or this times the peers that are asking, if that is more
#define DIRECT_ASKING_MS 2000u          // "asking": wanted an answer this recently
#define DIRECT_ACKS 32                  // repeated ACKs beyond that, for all peers together,
#define DIRECT_FIRST_ACKS 256           // and first ACKs (a session has at most 63 each way),
#define DIRECT_ACK_EVERY_MS 50u         // plus one of each in this time
#define DIRECT_IDLE_FRAME_MS 60000u     // keeps the relay from closing a room whose traffic is all direct
#define DIRECT_MAX_PROBING 16
#define DIRECT_MAX_OUT_CANDIDATES 32
#define DIRECT_CANDIDATE_MAX 400        // longer candidate lines are not sent
#define DIRECT_MAX_ICE_SERVERS 8
#define DIRECT_ICE_URL_MAX 255
// The relay's STUN servers (doco/18-lan-stun.md)
#define DIRECT_STUN_MAX 3          // entries of a STUN_SERVERS frame
#define DIRECT_STUN_QUERIES 3      // STUN_QUERY is sent this often without an answer,
#define DIRECT_STUN_AGAIN_MS 2000u // this long apart

// ---- channel messages: dst_port[2] src_port[2] payload
// Both ports 0: no datagram. Without payload: the proof, while PROBING. Else a
// ping, whose first byte is a set of flags (ignore other bits, further bytes).
#define DIRECT_CHAN_HDR 4
#define DIRECT_PING_HEARING 0x01  // "I hear you on this channel"
#define DIRECT_PING_ECHO 0x02     // "send this back": bytes 1 and 2 are its number
#define DIRECT_PING_REPLY 0x04    // the answer, with the number
#define DIRECT_CHAN_MAX (DIRECT_CHAN_HDR + VNET_MAX_DATAGRAM)

// What a peer connection reports. Events are queued by the implementation and
// collected by vnet_poll(), like the frames of the browser transports: nothing
// calls back into this file, so nothing can arrive after it is gone.
#define DIRECT_EV_DESCRIPTION 1  // the local offer or answer: the SDP
#define DIRECT_EV_CANDIDATE 2    // a local ICE candidate line; empty: no more
#define DIRECT_EV_OPEN 3         // the data channel is open
#define DIRECT_EV_MESSAGE 4      // a data channel message
#define DIRECT_EV_DOWN 5         // disconnected, failed or closed
#define DIRECT_EV_NETWORK 6      // the machine's network changed (no connection)

typedef struct direct_rtc_ops {
    // Make a peer connection with its data channel. `ice` is the list of ICE
    // server URLs, one per line (may be empty). The offerer starts making its
    // offer at once. Returns a handle > 0, or 0.
    int (*create)(void *rtc, int offerer, const char *ice);
    // The other side's description (the answer for the offerer, else the offer;
    // the answer to an offer is then made without being asked for).
    void (*remote)(void *rtc, int pc, const char *sdp, size_t len);
    // One of the other side's candidate lines; len 0: there are no more.
    void (*candidate)(void *rtc, int pc, const char *line, size_t len);
    // 0; VNET_EAGAIN: dropped, too much is buffered; else the channel is gone.
    int (*send)(void *rtc, int pc, const uint8_t *msg, size_t len);
    // The next event of any connection that is not closed: its length (>= 0),
    // VNET_EAGAIN if there is none, or VNET_EMSGSIZE if it did not fit in cap
    // (it is consumed; *pc and *type are set).
    int (*event)(void *rtc, int *pc, int *type, uint8_t *buf, size_t cap);
    void (*close)(void *rtc, int pc);
    void (*destroy)(void *rtc);  // closes every connection
} direct_rtc_ops;

// What direct.c needs from the relay client.
typedef struct direct_host {
    void *user;
    // DATA through the relay to 10.0.0.<octet>, both ports 0. 0 or VNET_E*.
    int (*send_ctl)(void *user, uint8_t octet, const uint8_t *p, size_t n);
    // A datagram that came over a direct path from 10.0.0.<octet>.
    void (*deliver)(void *user, uint8_t octet, uint16_t dport, uint16_t sport, const uint8_t *p, size_t n);
} direct_host;

typedef struct vnet_direct vnet_direct;

// The direct-path part of a vnet_config: 0 or VNET_EINVAL.
int vnet__direct_check_config(const vnet_config *cfg);
// NULL: out of memory. The configuration's strings are copied.
vnet_direct *vnet__direct_create(vnet *v, const vnet_config *cfg, const direct_host *host);
void vnet__direct_destroy(vnet_direct *d);
// The room has been entered as 10.0.0.<self>.
void vnet__direct_enter(vnet_direct *d, uint8_t self, uint64_t now);
// The room is gone: close every connection, without a word to the peers.
void vnet__direct_leave(vnet_direct *d);
// A DATA frame with both ports 0 from another member. 1 if it was a peer
// control message (whatever became of it), 0 if it was something else.
int vnet__direct_control(vnet_direct *d, uint8_t octet, const uint8_t *p, size_t n, uint64_t now);
// An ordinary datagram from another member came through the relay.
void vnet__direct_heard(vnet_direct *d, uint8_t octet, uint64_t now);
// Send a game datagram on the direct path, if there is one. 1: there is none,
// use the relay. 0: sent. VNET_EAGAIN: dropped.
int vnet__direct_send(vnet_direct *d, uint8_t octet, uint16_t dport, uint16_t sport, const void *buf, size_t len,
                      uint64_t now);
void vnet__direct_poll(vnet_direct *d, uint64_t now);
// When vnet__direct_poll() next has something to do by itself. 0 if never.
int vnet__direct_next_due(const vnet_direct *d, uint64_t now, uint64_t *due);
void vnet__direct_set(vnet_direct *d, int direct, uint64_t now);
int vnet__direct_path(const vnet_direct *d, uint8_t octet);  // VNET_PATH_*
// Fill in rtt_ms, why and attempts for 10.0.0.<octet> (which keeps rtt_ms -1
// and why NONE as given when it is no peer).
void vnet__direct_info(const vnet_direct *d, uint8_t octet, uint64_t now, vnet_peer_info *out);
// The member at 10.0.0.<octet> has gone, or a new one has come: forget what was
// found out about the address.
void vnet__direct_forget(vnet_direct *d, uint8_t octet);
// The room's list no longer has the member that was at 10.0.0.<octet>: close the
// path to it, unless it is so young that it can be with who comes next. With
// `removed` (by the host) its age does not count. `occupied`: somebody else is
// at the address.
void vnet__direct_gone(vnet_direct *d, uint8_t octet, int removed, int occupied, uint64_t now);
// 1 if this context can have direct paths now, and so needs the room's list.
int vnet__direct_wants_list(const vnet_direct *d);
// 1: send the relay a STUN_QUERY now (it is counted as sent).
int vnet__direct_stun_query(vnet_direct *d, uint64_t now);
// The relay's answer, a whole STUN_SERVERS frame; relay_url is the URL it was
// reached by, or NULL. A frame with anything wrong in it changes nothing.
void vnet__direct_stun_servers(vnet_direct *d, const char *relay_url, const uint8_t *p, size_t n, uint64_t now);
// Test seam: use these connections instead of the browser's. Takes ownership
// of `rtc` (ops->destroy). Call it before the room is entered.
void vnet__direct_set_rtc(vnet_direct *d, const direct_rtc_ops *ops, void *rtc);
vnet_direct *vnet__relay_direct(vnet *v);  // relay_client.c: the context's, NULL for other backends

// direct_rtc.c: WebRTC in this page. 0, or VNET_ENOTSUP where there is none
// (native builds, workers, old browsers). Makes no connection and contacts
// nobody.
int vnet__direct_rtc_make(vnet *v, const direct_rtc_ops **ops, void **rtc);

#endif
