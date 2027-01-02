// SPDX-License-Identifier: MIT
// Direct peer paths: see direct.h and doco/16-direct-peer-paths.md.
//
// Everything that arrives here was written by another player. The relay vouches
// for the sender's room address and for nothing else, so every length, count,
// fragment number, session and state is checked, and what one member can make us
// hold is bounded: one attempt (and one peer connection) per address,
// DIRECT_MAX_PROBING attempts in all, DIRECT_MAX_FRAGS fragments of one
// description and DIRECT_MAX_SEQ messages per attempt.
//
// Consent: an offer contains our IP address, and making one asks a STUN server.
// So a peer connection is made in exactly two places, both reached only after
// both members have said HELLO for the same session: on_hello() of the lower
// member (it offers) and on_description() of the higher one (it answers).
//
// Answers: whatever we send counts against our own rate limit at the relay, so
// nobody may make us send much. What a peer can repeat at will is answered
// through may_answer(); the messages of a session it has with us through ack_new()
// and ack_again(); new sessions are limited by start_for_peer(); and echoes have
// a budget of their own (may_echo()).
//
// Two things are only watched, for vnet_get_peer_info()
// (doco/20-peer-info.md): why a path is not direct (whynot.c reads the
// candidates, and `why` records how the latest attempt ended), and the round
// trip to each player's game, measured with echoes (see "the round trip").
#include "direct.h"
#include "relay_proto.h"
#include "whynot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FIRST_OCTET 1
#define LAST_OCTET 253  // .254 and .255 are reserved and never a player
#define MAX_EVENTS_PER_POLL 4096

enum { D_RELAY, D_PROBING, D_DIRECT, D_FAILED, D_REFUSED };

typedef struct out_msg {
    int pending;  // sent (or to be sent) and not acknowledged
    uint8_t type;
    uint8_t sends;
    uint16_t seq;
    size_t len;
    uint64_t next;
} out_msg;

typedef struct out_candidate {
    out_msg m;
    uint8_t line[DIRECT_CANDIDATE_MAX];
} out_candidate;

// The buffers of an attempt in progress. Allocated when it starts, freed when
// it ends (an attempt is set-up, not steady state).
typedef struct attempt {
    out_msg desc;
    uint8_t desc_buf[DIRECT_SDP_MAX];
    int ncand;
    out_candidate cand[DIRECT_MAX_OUT_CANDIDATES];
    // The other side's description, as its fragments come in.
    uint16_t in_seq;  // 0: none yet
    uint8_t in_nfrags;
    uint8_t in_have;  // bit per fragment
    uint16_t in_len[DIRECT_MAX_FRAGS];
    uint8_t in_buf[DIRECT_SDP_MAX];
    // For the reason, if the attempt fails (whynot.h).
    cand_side ours, theirs;
    uint8_t have_ours, have_theirs;  // the description is made, and in
    uint64_t ours_at, theirs_at;     // since when
    uint8_t had_servers;             // the connection was given a STUN server
} attempt;

typedef struct path {
    uint8_t state;  // D_*
    uint8_t fails;  // attempts that failed in a row
    uint8_t owed;   // this peer asked when we could not start: ask it ourselves when we can
    uint8_t has_traffic;

    // The attempt or the path (PROBING, DIRECT).
    uint8_t agreed;      // both have said HELLO for `session`
    uint8_t open;        // the channel is open
    uint8_t remote_set;  // the other side's description has been given to the connection
    uint8_t desc_made;   // our own description exists
    uint8_t hellos;      // sends of our HELLO
    int pc;              // 0: none
    uint32_t session;    // 0: we asked the lower member for an attempt and wait for its HELLO
    uint16_t next_seq;
    uint64_t rx_done;    // bit per seq taken from the other side
    uint64_t started, deadline, hello_next, proof_next;
    attempt *att;        // PROBING only

    // The path (DIRECT); see "a path that goes silent".
    uint8_t routed;      // datagrams go this way
    uint8_t hearing;     // we hear the peer
    uint8_t peer_hears;  // it hears us: what it said last
    uint8_t silences;    // how often we stopped hearing it, lately
    uint8_t tails;       // how often we switched to the path, up to DIRECT_TAILS
    uint8_t relay_seen;  // a datagram came through the relay
    uint8_t heard;       // how often the peer used the channel again after that
    uint64_t up_since;
    uint64_t last_in, last_out;  // the last message on the channel
    uint64_t good_since;     // not `hearing`: heard again since (0: not yet)
    uint64_t hearing_since;
    uint64_t paused_at;      // not `routed` since
    uint64_t tail_until, count_next;  // relay_seen is not set before these
    uint64_t doubt_until;    // peer_hears is not set before this

    uint32_t ended;      // the last session that ended, so that a late message does not revive it

    // A DOWN on its way (whatever the state is by now).
    uint8_t down_why;       // DIRECT_NO_OFF, or 0: nothing to say
    uint32_t down_session;  // 0: none
    uint16_t down_seq;
    uint8_t down_sends;
    uint64_t down_next;

    uint64_t retry_at;       // FAILED: not before this
    uint64_t hello_start_ok; // a HELLO of the peer may start an attempt from here on
    uint64_t asking_until;   // the peer counts as asking for answers (may_answer)
    uint64_t answer_from;    // the last answer to it, plus DIRECT_ANSWER_MS
    uint64_t last_traffic;   // the last game datagram to or from the peer (has_traffic)

    uint8_t why;  // VNET_WHY_*: how the latest attempt or path ended
    // The latest list says that nobody is at the address (vnet__direct_gone). What
    // there is, or is begun while it says so, may be with a newcomer that the
    // next list names, and is closed if none does in DIRECT_LATE_LIST_MS. So
    // this is not reset with the connection: one who leaves, or is removed, can
    // have sent us a whole attempt just before, which we look at after the list
    // (the relay's frames go first), and as a modified client it needs no answer.
    uint8_t orphan;

    // The round trip.
    uint8_t echo_out;  // an echo is out and may still be answered
    uint8_t echo_chan;  // it went on the channel
    uint8_t rtt_known;  // rtt16 is a measure, of the way datagrams go now
    uint16_t echo_seq;
    uint32_t rtt16;  // 16 times the milliseconds
    uint64_t echo_at, echo_next, rtt_at;  // sent; not before; the last answer
    uint64_t answer_echo_from;            // no answer to this peer before this
} path;

struct vnet_direct {
    vnet *v;
    direct_host host;
    int on;
    uint8_t made_one;  // a peer connection has been made here: a later failure is no lack of WebRTC
    const direct_rtc_ops *ops;  // NULL: no path type in this build or page
    void *rtc;
    int own_rtc_tried;
    char *ice;       // ICE server URLs, one per line: the game's, then the relay's
    size_t ice_game;  // the length of the game's part
    uint8_t stun_sent;  // STUN_QUERY frames so far
    uint8_t stun_done;  // answered
    uint64_t stun_next;
    uint8_t self;  // 0: not in a room
    int probing;   // how many entries are PROBING
    int scan;      // where the next search for a peer to try begins, so that all get their turn
    uint64_t starts, acks, first_acks;  // take(): attempts begun for peers; ACKs
    uint64_t last_poll;
    int idle_activity;    // direct datagrams since the last room-idle frame
    uint64_t idle_last;   // when that was sent (or the room entered)
    int peer_rtt;         // vnet_config.peer_rtt
    uint64_t echo_gate;   // take(): our echoes,
    uint64_t echo_answers;  // and our answers to others'
    path paths[256];
    uint8_t ev[DIRECT_SDP_MAX];
};

// ---------------------------------------------------------------- helpers

static void put16(uint8_t *p, uint16_t x) {
    p[0] = (uint8_t)(x >> 8);
    p[1] = (uint8_t)x;
}

static void put32(uint8_t *p, uint32_t x) {
    put16(p, (uint16_t)(x >> 16));
    put16(p + 2, (uint16_t)x);
}

static uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

static uint32_t get32(const uint8_t *p) { return ((uint32_t)get16(p) << 16) | get16(p + 2); }

static uint64_t bit(uint16_t seq) { return (uint64_t)1 << seq; }

static uint8_t our_caps(const vnet_direct *d) { return d->on && d->ops ? DIRECT_CAP_RTC : 0; }

// 1 if `octet` can be another player of our room.
static int is_peer(const vnet_direct *d, uint8_t octet) {
    return d->self != 0 && octet >= FIRST_OCTET && octet <= LAST_OCTET && octet != d->self;
}

// The lower address chooses the session and makes the offer.
static int we_offer(const vnet_direct *d, uint8_t octet) { return d->self < octet; }

static void send_ctl(vnet_direct *d, uint8_t octet, uint8_t type, uint32_t session, uint16_t seq, const uint8_t *body,
                     size_t len) {
    uint8_t m[VNET_MAX_DATAGRAM];
    size_t nfrags = len ? (len + DIRECT_BODY_MAX - 1) / DIRECT_BODY_MAX : 1;
    m[0] = 'V';
    m[1] = 'D';
    m[2] = DIRECT_VER;
    m[3] = type;
    put32(m + 4, session);
    put16(m + 8, seq);
    m[11] = (uint8_t)nfrags;
    for (size_t i = 0; i < nfrags; i++) {
        size_t off = i * DIRECT_BODY_MAX;
        size_t n = len - off < DIRECT_BODY_MAX ? len - off : DIRECT_BODY_MAX;
        m[10] = (uint8_t)i;
        if (n) memcpy(m + DIRECT_HDR, body + off, n);
        d->host.send_ctl(d->host.user, octet, m, DIRECT_HDR + n);  // a failure is a loss: it is resent
    }
}

static void send_hello(vnet_direct *d, uint8_t octet, uint32_t session) {
    uint8_t caps = our_caps(d);
    send_ctl(d, octet, DIRECT_T_HELLO, session, 0, &caps, 1);
}

// The byte says why, as far as that is anybody's business. (Members up to 0.8.0
// do not look at it.)
static void send_nope_why(vnet_direct *d, uint8_t octet, uint32_t session, uint8_t why) {
    send_ctl(d, octet, DIRECT_T_NOPE, session, 0, &why, 1);
}

// For a refusal that says no more than how we stand.
static void send_nope(vnet_direct *d, uint8_t octet, uint32_t session) {
    send_nope_why(d, octet, session, !d->on ? DIRECT_NO_OFF : !d->ops ? DIRECT_NO_WEBRTC : DIRECT_NO_NOT_NOW);
}

// A budget of `burst`, refilled by one every `every` ms. *t is the time at which
// it is full again.
static int budget_left(uint64_t t, int burst, uint64_t every, uint64_t now) {
    return t <= now + (uint64_t)(burst - 1) * every;
}

static int take(uint64_t *t, int burst, uint64_t every, uint64_t now) {
    if (!budget_left(*t, burst, every, now)) return 0;
    *t = (*t > now ? *t : now) + every;
    return 1;
}

// May we answer this peer now? At most every DIRECT_ANSWER_MS, and when many are
// asking, each has an equal share of one answer per DIRECT_ANSWER_SHARE_MS. So
// the total is bounded, and those who ask all the time cannot use up the share of
// one who asks now and then: its last answer was long enough ago.
static int may_answer(vnet_direct *d, path *p, uint64_t now) {
    p->asking_until = now + DIRECT_ASKING_MS;
    if (now < p->answer_from) return 0;
    uint64_t asking = 0;
    for (int o = FIRST_OCTET; o <= LAST_OCTET; o++) asking += d->paths[o].asking_until > now;
    uint64_t share = asking * DIRECT_ANSWER_SHARE_MS;
    if (p->answer_from && share > DIRECT_ANSWER_MS && now < p->answer_from + share - DIRECT_ANSWER_MS) return 0;
    p->answer_from = now + DIRECT_ANSWER_MS;
    return 1;
}

static void answer_hello(vnet_direct *d, uint8_t octet, path *p, uint64_t now) {
    if (may_answer(d, p, now)) send_hello(d, octet, p->session);
}

static void answer_nope(vnet_direct *d, uint8_t octet, path *p, uint32_t session, uint64_t now) {
    if (may_answer(d, p, now)) send_nope(d, octet, session);
}

static void send_ack(vnet_direct *d, uint8_t octet, uint32_t session, uint16_t seq) {
    send_ctl(d, octet, DIRECT_T_ACK, session, seq, NULL, 0);
}

// The other side repeats a message, so our ACK was lost. On a bad line that can be
// several at once.
static void ack_again(vnet_direct *d, uint8_t octet, path *p, uint32_t session, uint16_t seq, uint64_t now) {
    if (may_answer(d, p, now) || take(&d->acks, DIRECT_ACKS, DIRECT_ACK_EVERY_MS, now)) send_ack(d, octet, session, seq);
}

// The first ACK of a message. When there are too many, the peer has to ask again.
static void ack_new(vnet_direct *d, uint8_t octet, path *p, uint32_t session, uint16_t seq, uint64_t now) {
    if (take(&d->first_acks, DIRECT_FIRST_ACKS, DIRECT_ACK_EVERY_MS, now)) send_ack(d, octet, session, seq);
    else ack_again(d, octet, p, session, seq, now);
}

static void send_down(vnet_direct *d, uint8_t octet, path *p, uint64_t now) {
    send_ctl(d, octet, DIRECT_T_DOWN, p->down_session, p->down_seq, &p->down_why, p->down_why ? 1 : 0);
    p->down_sends++;
    p->down_next = now + DIRECT_RESEND_MS;
}

// ------------------------------------------------------------- state changes

static uint64_t backoff(unsigned fails) {
    uint64_t ms = DIRECT_BACKOFF_FIRST_MS;
    while (fails > 1 && ms < DIRECT_BACKOFF_MAX_MS) {
        ms *= 2;
        fails--;
    }
    return ms < DIRECT_BACKOFF_MAX_MS ? ms : DIRECT_BACKOFF_MAX_MS;
}

// The round trip was measured, or is being measured, on a way that datagrams no
// longer take: start afresh, and soon. (But a member can change its path at will:
// no more than one echo in DIRECT_ECHO_EARLY_MS for that.)
static void forget_rtt(path *p) {
    p->rtt_known = p->echo_out = 0;
    if (p->echo_next > p->echo_at + DIRECT_ECHO_EARLY_MS) p->echo_next = p->echo_at + DIRECT_ECHO_EARLY_MS;
}

// Take the attempt or the path apart. The caller sets the new state.
static void teardown(vnet_direct *d, path *p) {
    if (p->routed) forget_rtt(p);
    if (p->state == D_PROBING) d->probing--;
    if (p->pc) d->ops->close(d->rtc, p->pc);
    free(p->att);
    if (p->session) p->ended = p->session;
    p->pc = 0;
    p->att = NULL;
    p->session = 0;
    p->agreed = p->open = p->remote_set = p->desc_made = p->hellos = 0;
    p->routed = p->hearing = p->peer_hears = p->silences = p->tails = p->relay_seen = p->heard = 0;
    p->rx_done = 0;
}

static void failed_again(path *p, uint64_t now) {
    if (p->fails < DIRECT_MAX_FAILS) p->fails++;
    p->retry_at = now + backoff(p->fails);
}

// Tell the peer that we have stopped using this session's path.
static void start_down(vnet_direct *d, uint8_t octet, path *p, uint32_t session, uint16_t seq, uint64_t now) {
    p->down_why = d->on ? 0 : DIRECT_NO_OFF;  // (as it is now: the repeats say the same)
    p->down_session = session;
    p->down_seq = seq;
    p->down_sends = 0;
    send_down(d, octet, p, now);
}

// Close what there is to a member that has gone, a path or an attempt. `tell`
// the address to start again: what was closed may be a newcomer's.
static void close_gone(vnet_direct *d, uint8_t octet, path *p, int tell, int removed, int occupied, uint64_t now) {
    if (p->state == D_DIRECT) d->v->stats.direct_down++;
    uint32_t session = p->session;
    uint16_t seq = p->next_seq;
    teardown(d, p);
    // (The member that has gone cannot be told: the relay takes nothing to it.)
    if (tell) start_down(d, octet, p, session, seq, now);
    p->has_traffic = 0;  // (what was sent to the one that has gone is no reason to ask)
    vnet__logf(d->v, VNET_LOG_INFO, "10.0.0.%u %s: closing the direct path", (unsigned)octet,
               removed ? "was removed from the room" : "has left the room");
    // With somebody else there, ask afresh as soon as there is traffic; with
    // nobody, not for a while.
    p->state = occupied ? D_RELAY : D_FAILED;
    p->retry_at = now + DIRECT_HELLO_START_MS;
    p->why = VNET_WHY_NONE;
    p->fails = 0;
}

// The reason for an attempt that ran its course, or whose connection failed.
static uint8_t verdict(const path *p, uint64_t now) {
    const attempt *a = p->att;
    // Not both descriptions: nothing to judge. A channel that opened means the
    // network let us through, and something else is amiss.
    if (!a->have_ours || !a->have_theirs || p->open) return VNET_WHY_FAILED;
    return (uint8_t)vnet__why_verdict(&a->ours, now - a->ours_at >= WHY_STUN_WAIT_MS, &a->theirs,
                                      now - a->theirs_at >= WHY_STUN_WAIT_MS, a->had_servers);
}

// PROBING -> FAILED. `reason`: the VNET_WHY_* to report; `why`: words for the log.
static void fail_attempt(vnet_direct *d, uint8_t octet, path *p, uint8_t reason, const char *why, int tell,
                         uint64_t now) {
    uint32_t session = p->session;
    uint16_t seq = p->next_seq;
    int open = p->open;
    teardown(d, p);
    p->state = D_FAILED;
    p->why = reason;
    failed_again(p, now);
    d->v->stats.direct_failed++;
    vnet__logf(d->v, VNET_LOG_INFO, "no direct path to 10.0.0.%u (%s), attempt %u of %u in a row", (unsigned)octet, why,
               (unsigned)p->fails, (unsigned)DIRECT_MAX_FAILS);
    // Once the channel was open the peer may already be using it.
    if (tell && open) start_down(d, octet, p, session, seq, now);
}

// DIRECT -> FAILED: back to the relay.
static void drop_path(vnet_direct *d, uint8_t octet, path *p, const char *why, int tell, uint64_t now) {
    uint32_t session = p->session;
    uint16_t seq = p->next_seq;
    int stable = (p->routed ? now : p->paused_at) - p->up_since >= DIRECT_STABLE_MS;
    teardown(d, p);
    p->state = D_FAILED;
    p->why = VNET_WHY_LOST;
    if (stable) {
        p->fails = 0;
        p->retry_at = now + DIRECT_DROP_RETRY_MS;
    } else {
        failed_again(p, now);  // a flapping path goes on with the backoff it had
    }
    d->v->stats.direct_down++;
    vnet__logf(d->v, VNET_LOG_INFO, "direct path to 10.0.0.%u is down (%s): back to the relay", (unsigned)octet, why);
    if (tell) start_down(d, octet, p, session, seq, now);
}

// Whatever the peer had with us is over; it may start afresh.
static void end_current(vnet_direct *d, uint8_t octet, path *p, const char *why, uint64_t now) {
    if (p->state == D_PROBING) fail_attempt(d, octet, p, VNET_WHY_FAILED, why, 0, now);
    else if (p->state == D_DIRECT) drop_path(d, octet, p, why, 0, now);
}

// Begin an attempt. `session` is the lower member's choice when it has already
// told us, else 0. Returns 0, or -1 if we are out of resources.
static int start_attempt(vnet_direct *d, uint8_t octet, path *p, uint32_t session, uint64_t now) {
    if (d->probing >= DIRECT_MAX_PROBING) return -1;
    if (we_offer(d, octet)) {
        uint8_t r[4];
        do {
            if (vnet__random(r, sizeof r) != 0) return -1;
            session = get32(r);
        } while (session == 0 || session == p->ended);
    }
    attempt *att = calloc(1, sizeof *att);
    if (!att) return -1;
    p->att = att;
    p->state = D_PROBING;
    d->probing++;
    p->owed = 0;
    p->session = session;
    p->next_seq = 1;
    p->started = now;
    p->deadline = now + DIRECT_ATTEMPT_MS;
    p->agreed = !we_offer(d, octet) && session != 0;
    p->hellos = 1;
    p->hello_next = now + DIRECT_RESEND_MS;
    vnet__logf(d->v, VNET_LOG_DEBUG, "trying a direct path to 10.0.0.%u", (unsigned)octet);
    send_hello(d, octet, session);
    return 0;
}

// Is somebody waiting for an attempt that only the limit for all peers holds up?
static int others_wait(const vnet_direct *d, uint64_t now) {
    for (int o = FIRST_OCTET; o <= LAST_OCTET; o++)
        if (d->paths[o].owed && now >= d->paths[o].hello_start_ok) return 1;
    return 0;
}

// The peer's HELLO asks for an attempt that we have no part in yet.
static void start_for_peer(vnet_direct *d, uint8_t octet, path *p, uint32_t session, uint64_t now) {
    if (now >= p->hello_start_ok && !others_wait(d, now) && budget_left(d->starts, DIRECT_STARTS, DIRECT_START_EVERY_MS, now) &&
        start_attempt(d, octet, p, session, now) == 0) {
        take(&d->starts, DIRECT_STARTS, DIRECT_START_EVERY_MS, now);
        p->hello_start_ok = now + DIRECT_HELLO_START_MS;
        return;
    }
    // Not now. Say so, and ask the peer ourselves as soon as we can.
    p->owed = 1;
    if (p->state == D_REFUSED) p->state = D_RELAY;  // it does want one now
    if (session) p->ended = session;
    answer_nope(d, octet, p, session, now);
}

// ---- a path that goes silent
//
// A path can die without the browser noticing for seconds, in one direction or in
// both. So when nothing else goes out on it, a ping does, and every ping says
// whether its sender hears the other side (`hearing`: something arrived in the
// last DIRECT_SILENT_MS). A datagram says the same, because of this rule:
//
//   We send on the channel only while we hear the peer AND it says it hears us.
//
// Otherwise datagrams take the relay (`routed` is 0), but the channel stays open
// and the pings go on, so that both sides find out when it works again. Nothing
// answers a ping. What goes wrong at worst (loss, a peer that stands still) is
// a while on the relay.
//
// The other end of the channel may also be a former member whose address has a new
// owner. The one sign of that is a datagram from the address through the relay
// (`relay_seen`, set by vnet__direct_heard, except for a moment after each free
// return and each count, see below). An honest peer that falls back sends
// them too, so nothing on the channel can explain them away, and a former member
// must not get anything out of the path afterwards for free. Hence, after such a
// datagram:
//
//   (1) `routed` never goes from 0 to 1 without one of the few free returns
//       (`tails`) or a count (`heard`), whatever made it change.
//   (2) `routed` does not stay 1 over another "I hear you", and no datagram is
//       taken from the channel (but for the time of doubt, which begins only while
//       `routed`), without a count.
//
// Neither is ever given back while the path is up, and the last count ends it. (1)
// holds because `routed` is set nowhere but in update_route(), which sees to it; so
// everything that touches `hearing`, `peer_hears` or `up_since` calls that. (2) is
// the end of on_message().

static void send_ping(vnet_direct *d, path *p, uint64_t now) {
    uint8_t m[DIRECT_CHAN_HDR + 1] = {0, 0, 0, 0, p->hearing ? DIRECT_PING_HEARING : 0};
    p->last_out = now;
    d->ops->send(d->rtc, p->pc, m, sizeof m);  // if it is lost, the next one will do
}

// How long a peer must be heard again before we rely on it.
static uint64_t hold_ms(const path *p) {
    return (uint64_t)DIRECT_HOLD_MS << (p->silences > 0 ? p->silences - 1 : 0);
}

// The address was heard through the relay, and now the other end has got something
// out of the path: see above. May end the path.
static void count_relay_seen(vnet_direct *d, uint8_t octet, path *p, uint64_t now) {
    p->relay_seen = 0;
    p->count_next = now + DIRECT_RELAY_HEARD_MS;
    if (++p->heard >= DIRECT_RELAY_HEARD_MIN) drop_path(d, octet, p, "the address has a new owner", 1, now);
}

// Set `routed`, after any change to what it depends on. This may end the path (never
// a new one, whose first returns are free): look at p->state afterwards.
static void update_route(vnet_direct *d, uint8_t octet, path *p, uint64_t now) {
    // A path that has just come up works in our direction too as far as we know;
    // the peer has until then to say so.
    int direct = p->hearing && (p->peer_hears || now - p->up_since < DIRECT_SILENT_MS);
    if (direct == p->routed) return;
    p->routed = (uint8_t)direct;
    forget_rtt(p);
    if (!direct) {
        p->paused_at = now;
        vnet__logf(d->v, VNET_LOG_DEBUG, "direct path to 10.0.0.%u: %s, using the relay meanwhile", (unsigned)octet,
                   p->hearing ? "the peer does not hear us" : "silence");
        return;
    }
    // The peer switches at about the same time, and what it sent through the relay
    // before that is still to come (vnet__direct_heard).
    p->tail_until = now;
    if (p->tails < DIRECT_TAILS) {
        p->tails++;
        p->tail_until = now + DIRECT_TAIL_MS;
        p->relay_seen = 0;
    }
    vnet__logf(d->v, VNET_LOG_DEBUG, "direct path to 10.0.0.%u: in use", (unsigned)octet);
    if (p->relay_seen) count_relay_seen(d, octet, p, now);
}

// Every poll, after the messages that were waiting have been taken.
static void direct_timers(vnet_direct *d, uint8_t octet, path *p, uint64_t gap, uint64_t now) {
    if (gap > DIRECT_STALL_MS) {
        // We stood still (a level was loading, the page is in the background).
        // Messages may be on their way to us that the browser could not deliver.
        uint64_t stall = gap - DIRECT_STALL_MS;
        p->last_in = p->last_in + stall < now ? p->last_in + stall : now;
        if (p->good_since) p->good_since = p->good_since + stall < now ? p->good_since + stall : now;
    }
    uint64_t silent = now - p->last_in;
    if (silent >= DIRECT_SILENT_DROP_MS) {
        drop_path(d, octet, p, "nothing heard on it", 1, now);
        return;
    }
    if (p->hearing && silent >= DIRECT_SILENT_MS) {
        if (now - p->hearing_since >= DIRECT_STABLE_MS) p->silences = 0;
        if (p->silences <= DIRECT_HOLD_DOUBLINGS) p->silences++;
        p->hearing = 0;
        p->good_since = 0;
        send_ping(d, p, now);  // it may still hear us, and must not go on sending to nobody
    } else if (!p->hearing && p->good_since && silent < DIRECT_QUIET_MS && now - p->good_since >= hold_ms(p)) {
        p->hearing = 1;
        p->hearing_since = now;
        send_ping(d, p, now);
    }
    update_route(d, octet, p, now);
    if (p->state != D_DIRECT) return;
    if (now >= p->last_out + DIRECT_PING_MS) send_ping(d, p, now);
}

// PROBING -> DIRECT: the channel is open and something came through it.
static void promote(vnet_direct *d, uint8_t octet, path *p, uint64_t now) {
    d->probing--;
    p->state = D_DIRECT;
    p->up_since = p->last_in = p->hearing_since = now;
    p->hearing = 1;
    p->doubt_until = 0;  // (count_next would be over before tail_until in any case)
    update_route(d, octet, p, now);
    // This poll goes on with a ping: the peer may not have had a proof yet.
    free(p->att);  // the peer has our description: whatever is not acknowledged is not needed any more
    p->att = NULL;
    d->v->stats.direct_up++;
    vnet__logf(d->v, VNET_LOG_INFO, "direct path to 10.0.0.%u is up", (unsigned)octet);
}

// ------------------------------------------------------------ the round trip
//
// With peer_rtt, every DIRECT_ECHO_MS we ask each player we exchange datagrams
// with to send an echo back, by the way the datagrams take: on the channel in a
// ping, else in a control message through the relay. Whoever is asked answers by
// the way the question came, with or without peer_rtt or direct paths of its own,
// within limits: answers count against its rate limit at the relay, and anyone
// in the room can ask.

// Do datagrams to this peer go on the channel now?
static int on_channel(const path *p) { return p->state == D_DIRECT && p->routed; }

static int may_echo(vnet_direct *d, path *p, uint64_t now) {
    if (now < p->answer_echo_from) return 0;
    if (!take(&d->echo_answers, DIRECT_ECHO_ANSWERS, DIRECT_ECHO_ANSWER_EVERY_MS, now)) return 0;
    p->answer_echo_from = now + DIRECT_ECHO_ANSWER_MS;
    return 1;
}

// A ping with an echo or its reply (`what`) and the number.
static void send_echo_ping(vnet_direct *d, path *p, uint8_t what, uint16_t seq, uint64_t now) {
    uint8_t m[DIRECT_CHAN_HDR + 3] = {0, 0, 0, 0, 0, 0, 0};
    m[DIRECT_CHAN_HDR] = (uint8_t)((p->hearing ? DIRECT_PING_HEARING : 0) | what);
    put16(m + DIRECT_CHAN_HDR + 1, seq);
    p->last_out = now;
    d->ops->send(d->rtc, p->pc, m, sizeof m);  // if it is lost, the next one will do
}

static void on_echo(vnet_direct *d, uint8_t octet, path *p, uint16_t seq, uint64_t now) {
    if (may_echo(d, p, now)) send_ctl(d, octet, DIRECT_T_ECHO_REPLY, 0, seq, NULL, 0);
}

// An answer to the newest echo, by the way it went, once and in time. Anything
// else, and one that we were too slow to collect, says nothing.
static void on_echo_reply(vnet_direct *d, path *p, uint16_t seq, int chan, uint64_t now) {
    if (!p->echo_out || seq != p->echo_seq || chan != p->echo_chan) return;
    p->echo_out = 0;
    uint64_t ms = now - p->echo_at;
    // (A channel message is taken within vnet_poll(), after `last_poll` was set:
    // for those the stall has been seen to there.)
    if (ms > DIRECT_ECHO_LATEST_MS || now - d->last_poll > DIRECT_STALL_MS) return;
    uint32_t sample = (uint32_t)ms * 16;
    if (!p->rtt_known || now - p->rtt_at > DIRECT_RTT_STALE_MS)
        p->rtt16 = sample;
    else
        p->rtt16 = p->rtt16 - p->rtt16 / 4 + sample / 4;
    p->rtt_known = 1;
    p->rtt_at = now;
}

static void send_echo(vnet_direct *d, uint8_t octet, path *p, uint64_t now) {
    p->echo_seq++;
    p->echo_out = 1;
    p->echo_chan = (uint8_t)on_channel(p);
    p->echo_at = now;
    p->echo_next = now + DIRECT_ECHO_MS;
    if (p->echo_chan) send_echo_ping(d, p, DIRECT_PING_ECHO, p->echo_seq, now);
    else send_ctl(d, octet, DIRECT_T_ECHO, 0, p->echo_seq, NULL, 0);
}

static int fresh_traffic(const path *p, uint64_t at);

// Every poll: one echo, to the player who has waited longest for its turn.
static void echo_timers(vnet_direct *d, uint64_t now) {
    if (!d->peer_rtt) return;
    int next = 0;
    for (int o = FIRST_OCTET; o <= LAST_OCTET; o++) {
        path *p = &d->paths[o];
        if (now - p->echo_at > DIRECT_ECHO_LATEST_MS) p->echo_out = 0;
        if (o == d->self || !fresh_traffic(p, now) || now < p->echo_next) continue;
        if (!next || p->echo_at < d->paths[next].echo_at) next = o;
    }
    if (next && take(&d->echo_gate, 1, DIRECT_ECHO_GAP_MS, now)) send_echo(d, (uint8_t)next, &d->paths[next], now);
}

// ------------------------------------------------------- control messages in

// A new peer connection, 0 if there can be none. A browser may refuse the whole
// list of servers for one of them (Firefox does for a port it blocks), and the
// relay's are only an addition: without them, then. (A net for what
// blocked_port() does not know.)
static int make_pc(vnet_direct *d, path *p, int offerer) {
    p->att->had_servers = d->ice[0] != 0;
    int pc = d->ops->create(d->rtc, offerer, d->ice);
    char *relays = d->ice + d->ice_game, first = *relays;
    if (!pc && first) {
        *relays = 0;
        pc = d->ops->create(d->rtc, offerer, d->ice);
        if (pc) vnet__logf(d->v, VNET_LOG_WARN, "the browser refuses the relay's STUN servers (a blocked port?): not using them");
        else *relays = first;  // it was not them
    }
    if (pc) d->made_one = 1;
    return pc;
}

// No peer connection to be had: give the attempt up and say what can be said.
// A page that has never made one cannot (WebRTC turned off, or blocked by an
// extension); one that has is short of something for now.
static void no_pc(vnet_direct *d, uint8_t octet, path *p, uint64_t now) {
    send_nope_why(d, octet, p->session, d->made_one ? DIRECT_NO_FAILED : DIRECT_NO_WEBRTC);
    fail_attempt(d, octet, p, d->made_one ? VNET_WHY_FAILED : VNET_WHY_NO_WEBRTC_HERE, "no peer connection", 0, now);
}

static void on_hello(vnet_direct *d, uint8_t octet, path *p, uint32_t session, const uint8_t *body, size_t len,
                     uint64_t now) {
    int lower = we_offer(d, octet);
    // A member that offers to make one has them on and can: whatever said
    // otherwise is out of date. (Not a late copy of a session that is over.)
    if ((len ? body[0] : 0) & DIRECT_CAP_RTC && (session == 0 || session != p->ended) &&
        (p->why == VNET_WHY_OFF_THERE || p->why == VNET_WHY_NO_WEBRTC_THERE || p->why == VNET_WHY_REFUSED ||
         p->why == VNET_WHY_NO_ANSWER))
        p->why = VNET_WHY_NONE;
    if (!((len ? body[0] : 0) & our_caps(d))) {
        // Off here, or nothing in common. If it is off, remember that the peer
        // no longer refuses: our NOPE makes it wait for a HELLO of ours, so if we
        // went on waiting for one of its own, neither would ever ask again. (Not
        // when we are on: then both would go on asking and refusing.)
        if (!our_caps(d) && p->state == D_REFUSED) p->state = D_RELAY;
        answer_nope(d, octet, p, session, now);
        return;
    }
    if (lower && session != 0) {
        // The answer to our HELLO (only we choose sessions).
        if (p->state != D_PROBING || p->agreed || session != p->session) return;
        p->agreed = 1;
        p->pc = make_pc(d, p, 1);
        if (!p->pc) no_pc(d, octet, p, now);
        return;
    }
    if (!lower && session == 0) return;  // the lower member never asks
    if (!lower && session == p->session) {
        if (p->state == D_PROBING) answer_hello(d, octet, p, now);  // our answer was lost
        return;
    }
    if (!lower && session == p->ended) {
        if (p->owed) answer_nope(d, octet, p, session, now);
        return;  // a late copy
    }
    if (p->state == D_PROBING && !p->agreed) {
        // We have asked as well. Lower: say (again) what the session is.
        // Higher: this is the answer.
        if (lower) {
            answer_hello(d, octet, p, now);
            return;
        }
        p->session = session;
        p->agreed = 1;
        send_hello(d, octet, session);
        return;
    }
    if (p->state == D_PROBING || p->state == D_DIRECT) {
        // A HELLO(0) this young is a late copy of the one that began this
        // session. Otherwise the peer has given it up, or the address has a new
        // owner: the old connection is of no use.
        if (lower && now - p->started < DIRECT_HELLO_START_MS) return;
        end_current(d, octet, p, "the peer starts again", now);
    }
    start_for_peer(d, octet, p, session, now);
}

static void on_nope(vnet_direct *d, uint8_t octet, path *p, uint32_t session, const uint8_t *body, size_t len,
                    uint64_t now) {
    if ((p->state != D_PROBING && p->state != D_DIRECT) || session != p->session) return;
    if (p->state == D_DIRECT) drop_path(d, octet, p, "refused by the peer", 0, now);
    else teardown(d, p);
    p->state = D_REFUSED;
    switch (len ? body[0] : 0) {
        case DIRECT_NO_OFF: p->why = VNET_WHY_OFF_THERE; break;
        case DIRECT_NO_WEBRTC: p->why = VNET_WHY_NO_WEBRTC_THERE; break;
        case DIRECT_NO_NOT_NOW: break;  // what was found out before still stands
        case DIRECT_NO_FAILED: p->why = VNET_WHY_FAILED; break;
        default: p->why = VNET_WHY_REFUSED;
    }
    vnet__logf(d->v, VNET_LOG_DEBUG, "10.0.0.%u does not want a direct path", (unsigned)octet);
}

// Collect the fragments of a description. Returns its length once it is
// complete (it is then in in_buf without gaps), else 0.
static size_t reassemble(attempt *a, uint16_t seq, uint8_t frag, uint8_t nfrags, const uint8_t *body, size_t len) {
    if (a->in_seq == 0) {
        a->in_seq = seq;
        a->in_nfrags = nfrags;
    }
    if (seq != a->in_seq || nfrags != a->in_nfrags || (a->in_have & (1u << frag))) return 0;
    if (len) memcpy(a->in_buf + (size_t)frag * DIRECT_BODY_MAX, body, len);
    a->in_len[frag] = (uint16_t)len;
    a->in_have = (uint8_t)(a->in_have | (1u << frag));
    if (a->in_have != (1u << nfrags) - 1u) return 0;
    size_t total = 0;
    for (int i = 0; i < nfrags; i++) {
        memmove(a->in_buf + total, a->in_buf + (size_t)i * DIRECT_BODY_MAX, a->in_len[i]);
        total += a->in_len[i];
    }
    return total;
}

// Anything but a session description for one data channel is refused before the
// browser sees it: an offer of audio or video would make it set up media engines,
// and answer with a list of its codecs.
static int is_data_only(const uint8_t *sdp, size_t len) {
    static const char want[] = "m=application ";
    int lines = 0;
    for (size_t i = 0; i + 1 < len; i++) {
        if (sdp[i] != 'm' || sdp[i + 1] != '=' || (i > 0 && sdp[i - 1] != '\n' && sdp[i - 1] != '\r')) continue;
        if (len - i < sizeof want - 1 || memcmp(sdp + i, want, sizeof want - 1) != 0 || ++lines > 1) return 0;
    }
    return lines == 1;
}

// A description or candidate for a session we have no part in. If it is not a
// late one, its sender takes us for somebody else, who had this address before:
// tell it, so that it stops (these contain its IP address). A context with direct
// paths off answers only what the protocol says it must: HELLO and OFFER.
static void not_agreed(vnet_direct *d, uint8_t octet, path *p, uint8_t type, uint32_t session, uint64_t now) {
    if (!d->on && type != DIRECT_T_OFFER) return;
    if (session != 0 && session != p->session && session != p->ended) answer_nope(d, octet, p, session, now);
}

// OFFER (to the higher member) or ANSWER (to the lower one).
static void on_description(vnet_direct *d, uint8_t octet, path *p, uint8_t type, uint32_t session, uint16_t seq,
                           uint8_t frag, uint8_t nfrags, const uint8_t *body, size_t len, uint64_t now) {
    int lower = we_offer(d, octet);
    if ((type == DIRECT_T_ANSWER) != lower) {
        if (session != p->session) not_agreed(d, octet, p, type, session, now);
        return;  // the lower member offers, the higher one answers
    }
    if (session == 0 || session != p->session || !p->agreed) {
        // Not something we agreed to: nothing is made and nobody is contacted.
        not_agreed(d, octet, p, type, session, now);
        return;
    }
    if (seq == 0 || seq > DIRECT_MAX_SEQ) return;
    if (p->rx_done & bit(seq)) {
        ack_again(d, octet, p, session, seq, now);
        return;
    }
    if (p->state != D_PROBING || p->remote_set) return;
    if (lower && !p->desc_made) return;  // an answer to an offer we have not made
    size_t total = reassemble(p->att, seq, frag, nfrags, body, len);
    if (total == 0) return;
    if (!is_data_only(p->att->in_buf, total)) {
        send_nope_why(d, octet, session, DIRECT_NO_FAILED);
        fail_attempt(d, octet, p, VNET_WHY_FAILED, "not a description of a data channel", 0, now);
        return;
    }
    if (!lower) {
        p->pc = make_pc(d, p, 0);
        if (!p->pc) {
            no_pc(d, octet, p, now);
            return;
        }
    }
    p->rx_done |= bit(seq);
    p->remote_set = 1;
    p->att->have_theirs = 1;
    p->att->theirs_at = now;
    vnet__cand_sdp(&p->att->theirs, p->att->in_buf, total);
    ack_new(d, octet, p, session, seq, now);
    d->ops->remote(d->rtc, p->pc, (const char *)p->att->in_buf, total);
}

static void on_candidate(vnet_direct *d, uint8_t octet, path *p, uint8_t type, uint32_t session, uint16_t seq, const uint8_t *body,
                         size_t len, uint64_t now) {
    if (session == 0 || session != p->session || !p->agreed) {
        not_agreed(d, octet, p, type, session, now);
        return;
    }
    if (seq == 0 || seq > DIRECT_MAX_SEQ) return;
    // Before the description there is nothing to add it to. It is not
    // acknowledged, so it comes again.
    if (!p->remote_set) return;
    if (p->rx_done & bit(seq)) {
        ack_again(d, octet, p, session, seq, now);
        return;
    }
    p->rx_done |= bit(seq);
    ack_new(d, octet, p, session, seq, now);
    for (size_t i = 0; i < len; i++)
        if (body[i] < 0x20 || body[i] > 0x7e) return;
    if (p->att) {  // (PROBING only)
        if (len) vnet__cand_line(&p->att->theirs, (const char *)body, len);
        else p->att->theirs.flags |= CAND_ENDED;
    }
    d->ops->candidate(d->rtc, p->pc, (const char *)body, len);
}

static void on_ack(path *p, uint32_t session, uint16_t seq) {
    if (p->down_session && session == p->down_session && seq == p->down_seq) p->down_session = 0;
    if (!p->att || session == 0 || session != p->session) return;
    if (p->att->desc.pending && p->att->desc.seq == seq) p->att->desc.pending = 0;
    for (int i = 0; i < p->att->ncand; i++)
        if (p->att->cand[i].m.seq == seq) p->att->cand[i].m.pending = 0;
}

static void on_down(vnet_direct *d, uint8_t octet, path *p, uint32_t session, uint16_t seq, const uint8_t *body,
                    size_t len, uint64_t now) {
    if (session == 0 || (session != p->session && session != p->ended)) return;
    int off = len && body[0] == DIRECT_NO_OFF;
    if (session != p->session) {
        ack_again(d, octet, p, session, seq, now);
        // The browser may have seen the connection close before this arrived.
        if (off && p->state == D_FAILED && session == p->ended) p->why = VNET_WHY_OFF_THERE;
        return;
    }
    ack_new(d, octet, p, session, seq, now);
    end_current(d, octet, p, "the peer has stopped using it", now);
    if (off) p->why = VNET_WHY_OFF_THERE;
}

int vnet__direct_control(vnet_direct *d, uint8_t octet, const uint8_t *m, size_t n, uint64_t now) {
    if (n < DIRECT_HDR || n > VNET_MAX_DATAGRAM || m[0] != 'V' || m[1] != 'D') return 0;
    if (m[2] != DIRECT_VER || !is_peer(d, octet)) return 1;
    uint8_t type = m[3], frag = m[10], nfrags = m[11];
    uint32_t session = get32(m + 4);
    uint16_t seq = get16(m + 8);
    const uint8_t *body = m + DIRECT_HDR;
    size_t len = n - DIRECT_HDR;
    path *p = &d->paths[octet];
    if (nfrags == 0 || nfrags > DIRECT_MAX_FRAGS || frag >= nfrags) return 1;
    if (type == DIRECT_T_OFFER || type == DIRECT_T_ANSWER) {
        on_description(d, octet, p, type, session, seq, frag, nfrags, body, len, now);
        return 1;
    }
    if (nfrags != 1) return 1;  // nothing else is ever that long
    switch (type) {
        case DIRECT_T_HELLO: on_hello(d, octet, p, session, body, len, now); break;
        case DIRECT_T_CANDIDATE: on_candidate(d, octet, p, type, session, seq, body, len, now); break;
        case DIRECT_T_ACK: on_ack(p, session, seq); break;
        case DIRECT_T_NOPE: on_nope(d, octet, p, session, body, len, now); break;
        case DIRECT_T_ECHO: on_echo(d, octet, p, seq, now); break;
        case DIRECT_T_ECHO_REPLY: on_echo_reply(d, p, seq, 0, now); break;
        case DIRECT_T_DOWN: on_down(d, octet, p, session, seq, body, len, now); break;
        default: break;  // unknown types are ignored (forward compatibility)
    }
    return 1;
}

// -------------------------------------------------------- connection events

static void send_proof(vnet_direct *d, path *p, uint64_t now) {
    static const uint8_t empty[DIRECT_CHAN_HDR] = {0, 0, 0, 0};
    p->proof_next = now + DIRECT_RESEND_MS;
    d->ops->send(d->rtc, p->pc, empty, sizeof empty);  // unreliable: repeated by the timers
}

static void send_out(vnet_direct *d, uint8_t octet, const path *p, out_msg *m, const uint8_t *body, uint64_t now) {
    m->sends++;
    m->next = now + DIRECT_RESEND_MS;
    send_ctl(d, octet, m->type, p->session, m->seq, body, m->len);
}

static void note_traffic(path *p, uint64_t now) {
    p->has_traffic = 1;
    p->last_traffic = now;
}

static void on_message(vnet_direct *d, uint8_t octet, path *p, const uint8_t *m, size_t n, uint64_t now) {
    if (n < DIRECT_CHAN_HDR) return;
    if (p->state == D_PROBING) promote(d, octet, p, now);
    uint16_t dport = get16(m), sport = get16(m + 2);
    // A proof says nothing: its sender has not heard from us yet.
    p->peer_hears = now >= p->doubt_until &&
                    (dport != 0 || (n > DIRECT_CHAN_HDR && (m[DIRECT_CHAN_HDR] & DIRECT_PING_HEARING)));
    if (!p->hearing && (p->good_since == 0 || now - p->last_in >= DIRECT_SILENT_MS)) p->good_since = now;
    p->last_in = now;
    if (n > DIRECT_CHAN_MAX) {
        d->v->stats.rx_oversize++;
    } else if (dport != 0) {
        note_traffic(p, now);
        d->idle_activity = 1;
        d->v->stats.direct_rx_datagrams++;
        d->host.deliver(d->host.user, octet, dport, sport, m + DIRECT_CHAN_HDR, n - DIRECT_CHAN_HDR);
    }
    update_route(d, octet, p, now);
    // (In doubt: old datagrams, late. If the path is gone, there is nothing to count.)
    if (p->relay_seen && ((dport != 0 && now >= p->doubt_until) || (p->peer_hears && p->routed)))
        count_relay_seen(d, octet, p, now);
    // An echo or an answer in a ping (unless the path has just been given up).
    if (p->state == D_DIRECT && dport == 0 && n >= DIRECT_CHAN_HDR + 3 && n <= DIRECT_CHAN_MAX) {
        uint8_t flags = m[DIRECT_CHAN_HDR];
        uint16_t seq = get16(m + DIRECT_CHAN_HDR + 1);
        if (flags & DIRECT_PING_REPLY) on_echo_reply(d, p, seq, 1, now);
        if ((flags & DIRECT_PING_ECHO) && may_echo(d, p, now)) send_echo_ping(d, p, DIRECT_PING_REPLY, seq, now);
    }
}

static void network_changed(vnet_direct *d, uint64_t now) {
    for (int o = FIRST_OCTET; o <= LAST_OCTET; o++) {
        d->paths[o].fails = 0;
        d->paths[o].retry_at = now;
    }
}

static void on_event(vnet_direct *d, int pc, int type, int n, uint64_t now) {
    if (type == DIRECT_EV_NETWORK) {
        network_changed(d, now);
        return;
    }
    path *p = NULL;
    uint8_t octet = 0;
    for (int o = FIRST_OCTET; o <= LAST_OCTET && !p; o++)
        if (d->paths[o].pc == pc) {
            p = &d->paths[o];
            octet = (uint8_t)o;
        }
    if (!p || pc == 0) return;
    size_t len = n > 0 ? (size_t)n : 0;
    switch (type) {
        case DIRECT_EV_DESCRIPTION:
            if (p->state != D_PROBING || p->desc_made) break;
            if (n <= 0) {
                fail_attempt(d, octet, p, VNET_WHY_FAILED, "unusable session description", 0, now);
                break;
            }
            p->desc_made = 1;
            p->att->desc.pending = 1;
            p->att->desc.type = we_offer(d, octet) ? DIRECT_T_OFFER : DIRECT_T_ANSWER;
            p->att->desc.seq = p->next_seq++;
            p->att->desc.len = len;
            memcpy(p->att->desc_buf, d->ev, len);
            p->att->have_ours = 1;
            p->att->ours_at = now;
            vnet__cand_sdp(&p->att->ours, d->ev, len);
            send_out(d, octet, p, &p->att->desc, p->att->desc_buf, now);
            break;
        case DIRECT_EV_CANDIDATE:
            // (In DIRECT the pair that works has been found.)
            if (p->state == D_PROBING && n == 0) p->att->ours.flags |= CAND_ENDED;
            if (p->state == D_PROBING && n > 0) vnet__cand_line(&p->att->ours, (const char *)d->ev, len);
            if (p->state == D_PROBING && n >= 0 && len <= DIRECT_CANDIDATE_MAX &&
                p->att->ncand < DIRECT_MAX_OUT_CANDIDATES) {
                out_candidate *c = &p->att->cand[p->att->ncand++];
                c->m.pending = 1;
                c->m.type = DIRECT_T_CANDIDATE;
                c->m.seq = p->next_seq++;
                c->m.len = len;
                if (len) memcpy(c->line, d->ev, len);
                send_out(d, octet, p, &c->m, c->line, now);
            }
            break;
        case DIRECT_EV_OPEN:
            if (p->open) break;
            p->open = 1;
            send_proof(d, p, now);
            break;
        case DIRECT_EV_MESSAGE:
            if (n < 0) d->v->stats.rx_oversize++;
            else if (p->open) on_message(d, octet, p, d->ev, len, now);
            break;
        case DIRECT_EV_DOWN:
            if (p->state == D_DIRECT) drop_path(d, octet, p, "the connection was lost", 1, now);
            else fail_attempt(d, octet, p, verdict(p, now), "the connection failed", 1, now);
            break;
        default: break;
    }
}

// -------------------------------------------------------------------- timers

// Resend what is due. 0, or -1 if the peer has not answered DIRECT_MAX_SENDS of them.
static int resend(vnet_direct *d, uint8_t octet, path *p, out_msg *m, const uint8_t *body, uint64_t now) {
    if (!m->pending || now < m->next) return 0;
    if (m->sends >= DIRECT_MAX_SENDS) return -1;
    send_out(d, octet, p, m, body, now);
    return 0;
}

static void probing_timers(vnet_direct *d, uint8_t octet, path *p, uint64_t now) {
    if (now >= p->deadline) {
        fail_attempt(d, octet, p, p->agreed ? verdict(p, now) : VNET_WHY_NO_ANSWER, "timed out", 1, now);
        return;
    }
    if (!p->agreed) {
        if (now < p->hello_next) return;
        if (p->hellos >= DIRECT_MAX_SENDS) {
            fail_attempt(d, octet, p, VNET_WHY_NO_ANSWER, "no answer", 0, now);
            return;
        }
        p->hellos++;
        p->hello_next = now + DIRECT_RESEND_MS;
        send_hello(d, octet, p->session);
        return;
    }
    int lost = resend(d, octet, p, &p->att->desc, p->att->desc_buf, now);
    for (int i = 0; i < p->att->ncand && !lost; i++)
        lost = resend(d, octet, p, &p->att->cand[i].m, p->att->cand[i].line, now);
    if (lost) {
        fail_attempt(d, octet, p, VNET_WHY_FAILED, "the peer has gone quiet", 1, now);
        return;
    }
    if (p->open && now >= p->proof_next) send_proof(d, p, now);
}

// Traffic recent enough, at time `at`, to be worth a direct path.
static int fresh_traffic(const path *p, uint64_t at) {
    return p->has_traffic && at <= p->last_traffic + DIRECT_TRAFFIC_MS;
}

// Would we start an attempt with this peer at time `at`?
static int wants_attempt(const vnet_direct *d, const path *p, uint64_t at) {
    if (!our_caps(d) || d->probing >= DIRECT_MAX_PROBING) return 0;
    if (p->state == D_PROBING || p->state == D_DIRECT) return 0;
    if (p->owed)
        return at >= p->hello_start_ok && budget_left(d->starts, DIRECT_STARTS, DIRECT_START_EVERY_MS, at);
    if (p->state == D_REFUSED || p->fails >= DIRECT_MAX_FAILS || !fresh_traffic(p, at)) return 0;
    return p->state == D_RELAY || at >= p->retry_at;
}

void vnet__direct_poll(vnet_direct *d, uint64_t now) {
    if (!d->self) return;
    // The page was suspended (or polls very slowly): the time it could not have
    // answered in does not count against an attempt.
    uint64_t gap = now > d->last_poll ? now - d->last_poll : 0;
    d->last_poll = now;
    // We stood still: an echo that is out would measure that. (Before the
    // events: its answer may be among them.)
    if (gap > DIRECT_STALL_MS)
        for (int o = FIRST_OCTET; o <= LAST_OCTET; o++) d->paths[o].echo_out = 0;
    if (d->ops) {
        for (int i = 0; i < MAX_EVENTS_PER_POLL; i++) {
            int pc = 0, type = 0;
            int n = d->ops->event(d->rtc, &pc, &type, d->ev, sizeof d->ev);
            if (n == VNET_EAGAIN) break;
            on_event(d, pc, type, n, now);
        }
    }
    int first = d->scan;
    for (int i = 0; i <= LAST_OCTET - FIRST_OCTET; i++) {
        int o = FIRST_OCTET + (first + i) % (LAST_OCTET - FIRST_OCTET + 1);
        path *p = &d->paths[o];
        uint8_t octet = (uint8_t)o;
        if (p->down_session && now >= p->down_next) {
            if (p->down_sends >= DIRECT_MAX_SENDS) p->down_session = 0;
            else send_down(d, octet, p, now);
        }
        // (Lists are taken before this: one that is late has had its say.)
        if (p->orphan && (p->state == D_PROBING || p->state == D_DIRECT) && now > p->started + DIRECT_LATE_LIST_MS) close_gone(d, octet, p, 1, 0, 0, now);
        if (p->state == D_PROBING) {
            if (gap > 1000 && p->started + gap <= now) p->deadline += gap - 1000;
            probing_timers(d, octet, p, now);
        } else if (p->state == D_DIRECT) {
            direct_timers(d, octet, p, gap, now);
        } else if (wants_attempt(d, p, now)) {
            d->scan = o;  // the one after it is first next time
            if (p->owed) take(&d->starts, DIRECT_STARTS, DIRECT_START_EVERY_MS, now);
            if (start_attempt(d, octet, p, 0, now) != 0) {  // no memory or no random numbers
                p->owed = 0;
                p->state = D_FAILED;
                p->why = VNET_WHY_FAILED;
                p->retry_at = now + DIRECT_BACKOFF_FIRST_MS;
            }
        }
    }
    echo_timers(d, now);
    // The relay closes a room that carries no DATA. When everything goes
    // direct, an empty frame to ourselves shows it that the room is in use.
    if (d->idle_activity && now - d->idle_last >= DIRECT_IDLE_FRAME_MS) {
        if (d->host.send_ctl(d->host.user, d->self, NULL, 0) == VNET_OK) {
            d->idle_activity = 0;
            d->idle_last = now;
        } else {
            d->idle_last = now - DIRECT_IDLE_FRAME_MS + 1000;  // again in a second
        }
    }
}

int vnet__direct_next_due(const vnet_direct *d, uint64_t now, uint64_t *due) {
    if (!d->self) return 0;
    uint64_t t = UINT64_MAX;
#define DUE(x) do { uint64_t x_ = (x); if (x_ < t) t = x_; } while (0)
    for (int o = FIRST_OCTET; o <= LAST_OCTET; o++) {
        const path *p = &d->paths[o];
        if (p->down_session) DUE(p->down_next);
        if (p->state == D_PROBING) {
            DUE(p->deadline);
            if (!p->agreed) DUE(p->hello_next);
            if (p->att->desc.pending) DUE(p->att->desc.next);
            for (int i = 0; i < p->att->ncand; i++)
                if (p->att->cand[i].m.pending) DUE(p->att->cand[i].m.next);
            if (p->open) DUE(p->proof_next);
        } else if (p->state == D_DIRECT) {
            DUE(p->last_out + DIRECT_PING_MS);
            DUE(p->last_in + DIRECT_SILENT_DROP_MS);
            if (p->hearing) DUE(p->last_in + DIRECT_SILENT_MS);
            else if (p->good_since && p->good_since + hold_ms(p) < p->last_in + DIRECT_QUIET_MS &&
                     now < p->last_in + DIRECT_QUIET_MS)
                DUE(p->good_since + hold_ms(p));  // (if it is quiet by then, its next message comes first)
            if (p->routed && !p->peer_hears) DUE(p->up_since + DIRECT_SILENT_MS);
        } else {
            uint64_t at = p->state == D_FAILED ? p->retry_at : now;
            if (p->owed) {
                const uint64_t burst = (uint64_t)(DIRECT_STARTS - 1) * DIRECT_START_EVERY_MS;
                at = d->starts > burst ? d->starts - burst : 0;
                if (at < p->hello_start_ok) at = p->hello_start_ok;
            }
            if (at < now) at = now;
            if (wants_attempt(d, p, at)) DUE(at);
        }
    }
    for (int o = FIRST_OCTET; d->peer_rtt && o <= LAST_OCTET; o++) {
        const path *p = &d->paths[o];
        if (p->echo_out) DUE(d->last_poll + DIRECT_ECHO_LOOK_MS);
        uint64_t at = p->echo_next > d->echo_gate ? p->echo_next : d->echo_gate;
        if (at < now) at = now;
        if (o != d->self && fresh_traffic(p, at)) DUE(at);
    }
    if (d->idle_activity) DUE(d->idle_last + DIRECT_IDLE_FRAME_MS);
#undef DUE
    if (t == UINT64_MAX) return 0;
    *due = t;
    return 1;
}

// ------------------------------------------------------------------ datagrams

void vnet__direct_heard(vnet_direct *d, uint8_t octet, uint64_t now) {
    if (!is_peer(d, octet)) return;
    path *p = &d->paths[octet];
    note_traffic(p, now);
    // Either this is the peer, while one of us does not hear the other, or the address
    // has a new owner. What the channel says about that proves nothing: see "a path
    // that goes silent".
    if (p->state != D_DIRECT) return;
    if (now >= p->tail_until && now >= p->count_next) p->relay_seen = 1;
    if (!p->routed) return;
    // If the channel has gone quiet as well, there is no need to wait until we
    // call it silence. When only our direction is dead, the peer's messages stop
    // too, because SCTP gets no acknowledgements, and so does its "no". Later
    // they come in a heap: old ones, from when it still heard us.
    if (now - p->last_in >= DIRECT_QUIET_MS) {
        p->peer_hears = 0;
        p->doubt_until = now + DIRECT_DOUBT_MS;
        update_route(d, octet, p, now);
    }
}

int vnet__direct_send(vnet_direct *d, uint8_t octet, uint16_t dport, uint16_t sport, const void *buf, size_t len,
                      uint64_t now) {
    if (!is_peer(d, octet)) return 1;
    path *p = &d->paths[octet];
    note_traffic(p, now);
    if (p->state != D_DIRECT || !p->routed) return 1;
    uint8_t m[DIRECT_CHAN_MAX];
    put16(m, dport);
    put16(m + 2, sport);
    if (len) memcpy(m + DIRECT_CHAN_HDR, buf, len);
    int rc = d->ops->send(d->rtc, p->pc, m, DIRECT_CHAN_HDR + len);
    if (rc == VNET_EAGAIN) return rc;
    if (rc != VNET_OK) {
        drop_path(d, octet, p, "the channel is closed", 1, now);
        return 1;
    }
    p->last_out = now;
    d->idle_activity = 1;
    d->v->stats.direct_tx_datagrams++;
    return 0;
}

int vnet__direct_path(const vnet_direct *d, uint8_t octet) {
    if (!is_peer(d, octet)) return VNET_PATH_RELAY;
    switch (d->paths[octet].state) {
        case D_PROBING: return VNET_PATH_PROBING;
        case D_DIRECT: return d->paths[octet].routed ? VNET_PATH_DIRECT : VNET_PATH_PROBING;
        default: return VNET_PATH_RELAY;
    }
}

void vnet__direct_info(const vnet_direct *d, uint8_t octet, uint64_t now, vnet_peer_info *out) {
    if (!is_peer(d, octet)) return;
    const path *p = &d->paths[octet];
    if (p->rtt_known && now - p->rtt_at <= DIRECT_RTT_STALE_MS)
        out->rtt_ms = (int)((p->rtt16 + 8) / 16);
    // Attempts that failed in a row: none to speak of with a path.
    if (p->state != D_DIRECT) out->attempts = p->fails;
    if (on_channel(p)) return;
    // What is so of us comes before anything found out about them.
    if (!d->on) out->why = VNET_WHY_OFF_HERE;
    else if (!d->ops) out->why = VNET_WHY_NO_WEBRTC_HERE;
    else if (p->state == D_DIRECT) out->why = VNET_WHY_LOST;  // silent: on the relay meanwhile
    else out->why = p->why;
}

void vnet__direct_forget(vnet_direct *d, uint8_t octet) {
    path *p = &d->paths[octet];
    p->why = VNET_WHY_NONE;
    p->fails = 0;
    // No backoff of the former member's, but no more attempts for leaving and
    // coming back than one in DIRECT_HELLO_START_MS.
    p->retry_at = p->started ? p->started + DIRECT_HELLO_START_MS : 0;
    // Who refused has gone: ask again.
    if (p->state == D_REFUSED) p->state = D_FAILED;
    forget_rtt(p);
}

int vnet__direct_wants_list(const vnet_direct *d) { return our_caps(d) != 0; }

void vnet__direct_gone(vnet_direct *d, uint8_t octet, int removed, int occupied, uint64_t now) {
    if (!is_peer(d, octet)) return;
    path *p = &d->paths[octet];
    p->orphan = !occupied;
    if (p->state == D_PROBING || p->state == D_DIRECT) {
        // What was begun just now may be with the new member: the list can come
        // after its first messages (DIRECT_LATE_LIST_MS). The list is looked at
        // before vnet__direct_poll(), hence the poll before.
        int young = d->last_poll <= p->started + DIRECT_LATE_LIST_MS;
        if (young && !removed) return;  // (with nobody there, until it is not: orphan)
        close_gone(d, octet, p, young && occupied, removed, occupied, now);
    }
    p->owed = 0;
    p->hello_start_ok = 0;
}

// -------------------------------------------------- the relay's STUN servers
//
// The repeats of STUN_QUERY have no part in vnet__direct_next_due(): only
// browser builds ask, and their transports cannot be slept on (vnet_wait).

int vnet__direct_stun_query(vnet_direct *d, uint64_t now) {
    if (!d->self || !our_caps(d) || d->stun_done || d->stun_sent >= DIRECT_STUN_QUERIES || now < d->stun_next) return 0;
    d->stun_sent++;
    d->stun_next = now + DIRECT_STUN_AGAIN_MS;
    return 1;
}

// The host of a ws://, wss:// or https:// URL as it goes into a stun: URL (an
// IPv6 literal keeps its brackets). 0 if there is none that can.
static int url_host(const char *url, char *out, size_t cap) {
    const char *p = url ? strstr(url, "://") : NULL;
    if (!p) return 0;
    p += 3;
    const char *end = p + strcspn(p, "/?#");
    for (const char *c = p; c < end; c++)
        if (*c == '@') p = c + 1;
    int six = p < end && *p == '[';
    const char *q = p + six;
    static const char name[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._";
    static const char address[] = "0123456789abcdefABCDEF:.";
    while (q < end && *q && strchr(six ? address : name, *q)) q++;
    if (six) {
        if (q >= end || *q != ']' || q == p + 1) return 0;
        q++;
    }
    size_t n = (size_t)(q - p);
    if (n == 0 || n >= cap || (q < end && *q != ':')) return 0;
    memcpy(out, p, n);
    out[n] = 0;
    return 1;
}

// Add a URL to the list, unless it is there already. 1 if it was added.
static int add_ice(vnet_direct *d, const char *url) {
    size_t n = strlen(url), at = strlen(d->ice);
    for (const char *line = d->ice; *line;) {
        size_t len = strcspn(line, "\n");
        if (len == n && memcmp(line, url, n) == 0) return 0;
        line += len + (line[len] != 0);
    }
    if (at) d->ice[at++] = '\n';
    memcpy(d->ice + at, url, n + 1);
    return 1;
}

// The ports browsers block (the "bad ports" of the Fetch standard; also in
// relay/stun.go). One such server spoils the whole list: Firefox refuses to make
// the connection, and Chromium 153 makes one that never finds a path.
static int blocked_port(unsigned port) {
    static const uint16_t bad[] = {
        1, 7, 9, 11, 13, 15, 17, 19, 20, 21, 22, 23, 25, 37, 42, 43, 53, 69, 77, 79, 87, 95, 101, 102, 103, 104,
        109, 110, 111, 113, 115, 117, 119, 123, 135, 137, 139, 143, 161, 179, 389, 427, 465, 512, 513, 514, 515,
        526, 530, 531, 532, 540, 548, 554, 556, 563, 587, 601, 636, 989, 990, 993, 995, 1719, 1720, 1723, 2049,
        3659, 4045, 4190, 5060, 5061, 6000, 6566, 6665, 6666, 6667, 6668, 6669, 6679, 6697, 10080,
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        if (bad[i] == port) return 1;
    return 0;
}

void vnet__direct_stun_servers(vnet_direct *d, const char *relay_url, const uint8_t *p, size_t n, uint64_t now) {
    if (!d->self || !d->stun_sent || d->stun_done) return;
    if (n < 2 || p[0] != RELAY_T_STUN_SERVERS || p[1] > DIRECT_STUN_MAX) return;
    // The whole frame first: nothing is taken from one that is wrong anywhere.
    struct {
        uint8_t kind;
        uint16_t port;
        const uint8_t *addr;
    } e[DIRECT_STUN_MAX];
    size_t at = 2;
    for (int i = 0; i < p[1]; i++) {
        if (n - at < 3) return;
        e[i].kind = p[at];
        e[i].port = get16(p + at + 1);
        at += 3;
        size_t len;
        switch (e[i].kind) {
            case RELAY_STUN_HOST: len = 0; break;
            case RELAY_STUN_IPV4: len = 4; break;
            case RELAY_STUN_IPV6: len = 16; break;
            default: return;
        }
        if (e[i].port == 0 || n - at < len) return;
        e[i].addr = p + at;
        at += len;
    }
    if (at != n) return;
    d->stun_done = 1;
    // The URLs are written here from numbers (and our own relay URL): nothing
    // the relay sends is used as text.
    int added = 0;
    for (int i = 0; i < p[1]; i++) {
        char url[DIRECT_ICE_URL_MAX + 1], host[DIRECT_ICE_URL_MAX - 10];
        const uint8_t *a = e[i].addr;
        if (blocked_port(e[i].port)) {
            vnet__logf(d->v, VNET_LOG_WARN, "not using the relay's STUN server on port %u: browsers block it", (unsigned)e[i].port);
            continue;
        }
        if (e[i].kind == RELAY_STUN_HOST) {
            if (!url_host(relay_url, host, sizeof host)) continue;
        } else if (e[i].kind == RELAY_STUN_IPV4) {
            snprintf(host, sizeof host, "%u.%u.%u.%u", (unsigned)a[0], (unsigned)a[1], (unsigned)a[2], (unsigned)a[3]);
        } else {
            snprintf(host, sizeof host, "[%x:%x:%x:%x:%x:%x:%x:%x]", (unsigned)get16(a), (unsigned)get16(a + 2),
                     (unsigned)get16(a + 4), (unsigned)get16(a + 6), (unsigned)get16(a + 8), (unsigned)get16(a + 10),
                     (unsigned)get16(a + 12), (unsigned)get16(a + 14));
        }
        snprintf(url, sizeof url, "stun:%s:%u", host, (unsigned)e[i].port);
        added |= add_ice(d, url);
    }
    if (!added) return;
    // With another server to ask, earlier failures say less: try those again.
    // (An attempt under way is left alone.)
    for (int o = FIRST_OCTET; o <= LAST_OCTET; o++) {
        path *q = &d->paths[o];
        if (q->state != D_FAILED) continue;
        q->fails = 0;
        q->retry_at = now;
    }
}

// --------------------------------------------------------- on, off, lifetime

static void close_rtc(vnet_direct *d) {
    if (d->ops) d->ops->destroy(d->rtc);
    d->ops = NULL;
    d->rtc = NULL;
}

// Find out, once, whether this page can make peer connections.
static void open_rtc(vnet_direct *d) {
    if (d->ops || d->own_rtc_tried) return;
    d->own_rtc_tried = 1;
    if (vnet__direct_rtc_make(d->v, &d->ops, &d->rtc) != VNET_OK) {
        d->ops = NULL;
        d->rtc = NULL;
        vnet__logf(d->v, VNET_LOG_INFO, "direct paths are on, but this build or page has no way to make one");
    }
}

void vnet__direct_set_rtc(vnet_direct *d, const direct_rtc_ops *ops, void *rtc) {
    close_rtc(d);
    d->own_rtc_tried = 1;
    d->ops = ops;
    d->rtc = rtc;
}

void vnet__direct_set(vnet_direct *d, int direct, uint64_t now) {
    int on = direct == VNET_DIRECT_AUTO;
    if (on == d->on) return;
    d->on = on;
    if (on) open_rtc(d);
    for (int o = FIRST_OCTET; o <= LAST_OCTET; o++) {
        path *p = &d->paths[o];
        uint8_t octet = (uint8_t)o;
        p->owed = 0;
        p->fails = 0;
        p->retry_at = now;
        // A refusal still stands: nothing else would say so again.
        if (p->state != D_REFUSED) p->why = VNET_WHY_NONE;
        if (on || !d->self) continue;
        if (p->state == D_DIRECT) {
            drop_path(d, octet, p, "direct paths were turned off", 1, now);
            p->fails = 0;
        } else if (p->state == D_PROBING) {
            // Not an attempt that failed: we changed our mind.
            uint32_t session = p->session;
            uint16_t seq = p->next_seq;
            int open = p->open;
            teardown(d, p);
            if (open) start_down(d, octet, p, session, seq, now);
            else send_nope(d, octet, session);
        }
        if (p->state != D_REFUSED) p->state = D_RELAY;
    }
}

void vnet__direct_enter(vnet_direct *d, uint8_t self, uint64_t now) {
    d->self = self;
    d->idle_last = now;
    d->last_poll = now;
}

void vnet__direct_leave(vnet_direct *d) {
    for (int o = FIRST_OCTET; o <= LAST_OCTET; o++) {
        teardown(d, &d->paths[o]);
        memset(&d->paths[o], 0, sizeof d->paths[o]);
    }
    d->self = 0;
    d->idle_activity = 0;
    d->stun_sent = d->stun_done = 0;
    d->stun_next = 0;
    d->ice[d->ice_game] = 0;  // the relay's servers go with its session
}

static int bad_ice_url(const char *url) {
    if (!url || (strncmp(url, "stun:", 5) != 0 && strncmp(url, "stuns:", 6) != 0)) return 1;
    size_t n = strlen(url);
    if (n > DIRECT_ICE_URL_MAX) return 1;
    for (size_t i = 0; i < n; i++)
        if (url[i] <= 0x20 || url[i] > 0x7e) return 1;
    return 0;
}

int vnet__direct_check_config(const vnet_config *cfg) {
    if (cfg->direct != VNET_DIRECT_OFF && cfg->direct != VNET_DIRECT_AUTO) return VNET_EINVAL;
    if (!cfg->ice_servers) return VNET_OK;
    if (cfg->ice_server_count < 0 || cfg->ice_server_count > DIRECT_MAX_ICE_SERVERS) return VNET_EINVAL;
    for (int i = 0; i < cfg->ice_server_count; i++)
        if (bad_ice_url(cfg->ice_servers[i].url)) return VNET_EINVAL;
    return VNET_OK;
}

vnet_direct *vnet__direct_create(vnet *v, const vnet_config *cfg, const direct_host *host) {
    vnet_direct *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->v = v;
    d->host = *host;
    // One URL per line (none contains a line break: vnet__direct_check_config).
    static const vnet_ice_server def = {VNET_DEFAULT_STUN, NULL, NULL};
    const vnet_ice_server *ice = cfg->ice_servers ? cfg->ice_servers : &def;
    int count = cfg->ice_servers ? cfg->ice_server_count : 1;
    size_t total = 1;
    for (int i = 0; i < count; i++) total += strlen(ice[i].url) + 1;
    // Room for the relay's servers too, so that nothing is allocated later.
    d->ice = calloc(total + DIRECT_STUN_MAX * (DIRECT_ICE_URL_MAX + 1), 1);
    if (!d->ice) {
        free(d);
        return NULL;
    }
    size_t at = 0;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(ice[i].url);
        if (at) d->ice[at++] = '\n';
        memcpy(d->ice + at, ice[i].url, n);
        at += n;
    }
    d->ice_game = at;
    d->peer_rtt = cfg->peer_rtt != 0;
    d->on = cfg->direct == VNET_DIRECT_AUTO;
    if (d->on) open_rtc(d);
    return d;
}

void vnet__direct_destroy(vnet_direct *d) {
    if (!d) return;
    vnet__direct_leave(d);
    close_rtc(d);
    free(d->ice);
    free(d);
}
