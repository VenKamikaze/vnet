// SPDX-License-Identifier: MIT
#include "members.h"

#include <string.h>

static uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

size_t vnet__members_poll(vnet_members_state *ms, uint64_t now, uint8_t *out) {
    if (!ms->on) return 0;
    if (!ms->ack_due) {
        if (now < ms->next_send) return 0;
        if (!ms->rev && !ms->quiet) {
            if (ms->sends >= MEMBERS_SENDS) {
                ms->quiet = 1;
                ms->next_send = now + MEMBERS_QUIET_RETRY_MS;
                return 0;
            }
            ms->sends++;  // counted per send, so that a suspended page does not use them up
        }
        ms->timed++;
    }
    ms->ack_due = 0;
    ms->next_send = now + (ms->rev || ms->quiet ? MEMBERS_QUIET_RETRY_MS : MEMBERS_RETRY_MS);
    out[0] = RELAY_T_MEMBERS_QUERY;
    out[1] = (uint8_t)(ms->rev >> 8);
    out[2] = (uint8_t)ms->rev;
    return RELAY_MEMBERS_QUERY_LEN;
}

// The whole frame is looked at before any of it is taken. (A `how` we do not know
// is no fault: a newer relay has found another way to go.)
static int check(uint8_t self, const uint8_t *p, size_t n) {
    if (n < RELAY_MEMBERS_HDR || p[0] != RELAY_T_MEMBERS || !get16(p + 1)) return 0;
    size_t count = get16(p + 3);
    if (count > RELAY_MEMBERS_MAX || n != RELAY_MEMBERS_HDR + count * RELAY_MEMBER_ENTRY_LEN) return 0;
    uint8_t seen[256] = {0};
    for (const uint8_t *e = p + RELAY_MEMBERS_HDR; e < p + n; e += RELAY_MEMBER_ENTRY_LEN) {
        if (e[0] < 1 || e[0] > 253 || !get16(e + 2)) return 0;
        if (e[1] == 0) {
            if (seen[e[0]]) return 0;
            seen[e[0]] = 1;
        }
    }
    return seen[self];
}

int vnet__members_frame(vnet_members_state *ms, uint8_t self, const uint8_t *p, size_t n) {
    if (!ms->on || !check(self, p, n)) return 0;
    memset(ms->removed_now, 0, sizeof ms->removed_now);
    uint16_t rev = get16(p + 1);
    // An older list (16-bit serial numbers) was overtaken on the way. But one
    // also looks older when more than 32768 have passed us by, and then it is
    // what the relay answers with each time we ask. So: older lists on both
    // sides of one query of ours (30 s apart) mean that it is the current one.
    if (ms->rev && (int16_t)(uint16_t)(rev - ms->rev) < 0) {
        int again = ms->old_at && ms->timed - ms->old_at == 1;
        ms->old_at = ms->timed;
        if (!again) return 1;
    }
    ms->old_at = 0;
    // The acknowledgement: of a new revision, and again of the current one,
    // since the relay repeats it only if it has not had it.
    ms->ack_due = 1;
    if (rev == ms->rev) return 1;
    int first = !ms->rev;
    ms->rev = rev;
    ms->self = self;
    ms->quiet = 0;
    memset(ms->here, 0, sizeof ms->here);
    ms->ngone = 0;
    uint8_t named[256] = {0};  // removed, in this list
    for (const uint8_t *e = p + RELAY_MEMBERS_HDR; e < p + n; e += RELAY_MEMBER_ENTRY_LEN) {
        if (e[1] == 0) ms->here[e[0]] = get16(e + 2);
        else memcpy(ms->gone + RELAY_MEMBER_ENTRY_LEN * ms->ngone++, e, RELAY_MEMBER_ENTRY_LEN);
        // Departures come newest first: one address can be named twice, and only
        // the newer one says anything new.
        if (e[1] == VNET_LEFT_REMOVED && !named[e[0]]) {
            named[e[0]] = 1;
            if (ms->removed_id[e[0]] != get16(e + 2)) {
                ms->removed_id[e[0]] = get16(e + 2);
                ms->removed_now[e[0]] = 1;
            }
        }
    }
    if (first) memcpy(ms->first, ms->here, sizeof ms->first);
    return 1;
}

int vnet__members_next_due(const vnet_members_state *ms, uint64_t *due) {
    if (!ms->on) return 0;
    *due = ms->ack_due ? 0 : ms->next_send;
    return 1;
}

static void member(vnet_member *m, uint8_t octet, uint16_t id) {
    memset(m, 0, sizeof *m);
    m->addr.family = VNET_AF_IPV4;
    m->addr.bytes[0] = 10;
    m->addr.bytes[3] = octet;
    m->id = id;
}

int vnet__members_list(const vnet_members_state *ms, vnet_member *out, int cap) {
    if (!ms->api) return VNET_ENOTSUP;
    if (!ms->rev) return ms->quiet ? VNET_ENOTSUP : VNET_EAGAIN;
    int n = 0;
    for (int o = 1; o < 256; o++) {
        if (!ms->here[o]) continue;
        if (n < cap) member(&out[n], (uint8_t)o, ms->here[o]);
        n++;
    }
    return n;
}

// The next difference between the newest list and what the game has been told:
// every departure first, then every arrival, so that the game never counts more
// than are there. Nothing is queued, so nothing can overflow: a game that looks
// late hears only where things stand.
int vnet__members_event(vnet_members_state *ms, vnet_member_event *out) {
    if (!ms->api || !ms->rev) return 0;
    for (int o = 1; o < 256; o++) {
        uint16_t told = ms->told[o];
        if (!told || told == ms->here[o]) continue;
        memset(out, 0, sizeof *out);
        out->type = VNET_MEMBER_LEFT;
        member(&out->member, (uint8_t)o, told);
        out->why = VNET_LEFT_UNKNOWN;
        for (int i = 0; i < ms->ngone; i++) {
            const uint8_t *e = ms->gone + RELAY_MEMBER_ENTRY_LEN * i;
            if (e[0] == o && get16(e + 2) == told) {
                if (e[1] <= VNET_LEFT_REMOVED) out->why = e[1];
                break;
            }
        }
        ms->told[o] = 0;
        ms->first[o] = 0;  // an id that comes round again is another stay
        return 1;
    }
    for (int o = 1; o < 256; o++) {
        uint16_t here = ms->here[o];
        if (o == ms->self || !here || ms->told[o]) continue;
        memset(out, 0, sizeof *out);
        out->type = VNET_MEMBER_JOINED;
        member(&out->member, (uint8_t)o, here);
        out->before = ms->first[o] == here;
        ms->told[o] = here;
        return 1;
    }
    return 0;
}
