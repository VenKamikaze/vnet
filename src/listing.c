// SPDX-License-Identifier: MIT
#include "listing.h"

#include <string.h>

// ------------------------------------------------------------- validation
// The same rules as the relay's (relay/listing.go): what passes here is not
// refused there, the operator's own choices aside.

// The length of s, looking at no more than max + 1 bytes.
static size_t bounded_len(const char *s, size_t max) {
    size_t n = 0;
    while (n <= max && s[n]) n++;
    return n;
}

static int check_game(const char *s) {
    if (!s) return VNET_EINVAL;
    size_t n = bounded_len(s, VNET_MAX_GAME_NAME), spaces = 0;
    if (n == 0 || n > VNET_MAX_GAME_NAME) return VNET_EINVAL;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c > 0x7e) return VNET_EINVAL;
        if (c == ' ') spaces++;
    }
    return spaces < n ? VNET_OK : VNET_EINVAL;
}

// Controls, line breaks, and what changes the direction of the text around it.
static int forbidden_point(uint32_t r) {
    return r < 0x20 || (r >= 0x7f && r <= 0x9f) || r == 0x061c || r == 0x200e || r == 0x200f ||
           (r >= 0x2028 && r <= 0x202e) || (r >= 0x2066 && r <= 0x2069);
}

// Strict UTF-8 (no overlong forms, no surrogates) of at most VNET_MAX_ROOM_INFO
// code points, none of them forbidden.
static int check_info(const char *s) {
    size_t n = bounded_len(s, VNET_MAX_ROOM_INFO * 4);
    if (n > VNET_MAX_ROOM_INFO * 4) return VNET_EINVAL;
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0, points = 0;
    while (i < n) {
        uint32_t r = p[i], min;
        size_t more;
        if (r < 0x80) more = 0, min = 0;
        else if ((r & 0xe0) == 0xc0) more = 1, min = 0x80, r &= 0x1f;
        else if ((r & 0xf0) == 0xe0) more = 2, min = 0x800, r &= 0x0f;
        else if ((r & 0xf8) == 0xf0) more = 3, min = 0x10000, r &= 0x07;
        else return VNET_EINVAL;
        if (more >= n - i) return VNET_EINVAL;
        for (size_t k = 1; k <= more; k++) {
            if ((p[i + k] & 0xc0) != 0x80) return VNET_EINVAL;
            r = (r << 6) | (p[i + k] & 0x3fu);
        }
        if (r < min || r > 0x10ffff || (r >= 0xd800 && r <= 0xdfff) || forbidden_point(r)) return VNET_EINVAL;
        i += more + 1;
        if (++points > VNET_MAX_ROOM_INFO) return VNET_EINVAL;
    }
    return VNET_OK;
}

static int starts_with_nocase(const char *s, const char *lower) {
    for (; *lower; s++, lower++) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != *lower) return 0;
    }
    return 1;
}

// A join link's template: printable ASCII without what a browser might read as
// something else, http(s), a host and port without '@', and "{code}" once, after
// them.
static int check_url(const char *s) {
    size_t n = bounded_len(s, VNET_MAX_JOIN_URL);
    if (n > VNET_MAX_JOIN_URL) return VNET_EINVAL;
    size_t codes = 0, code_at = 0;
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c >= 0x7f || memchr("\"<>\\^`|}", c, 8)) return VNET_EINVAL;
        if (c != '{') {
            i++;
            continue;
        }
        if (n - i < 6 || memcmp(s + i, "{code}", 6) != 0) return VNET_EINVAL;
        codes++;
        code_at = i;
        i += 6;
    }
    if (codes != 1) return VNET_EINVAL;
    size_t at;
    if (starts_with_nocase(s, "http://")) at = 7;
    else if (starts_with_nocase(s, "https://")) at = 8;
    else return VNET_EINVAL;
    size_t end = at;
    while (end < n && s[end] != '/' && s[end] != '?' && s[end] != '#') {
        if (s[end] == '@') return VNET_EINVAL;
        end++;
    }
    return end > at && code_at >= end ? VNET_OK : VNET_EINVAL;
}

int vnet__listing_check(const vnet_listing *l) {
    if (!l || !l->listed) return VNET_OK;
    if (check_game(l->game) != VNET_OK || l->max_players < 0 || l->max_players > 255) return VNET_EINVAL;
    if (l->info && l->info[0] && check_info(l->info) != VNET_OK) return VNET_EINVAL;
    if (l->join_url && l->join_url[0] && check_url(l->join_url) != VNET_OK) return VNET_EINVAL;
    return VNET_OK;
}

// ------------------------------------------------------------------ state

void vnet__listing_set(vnet_listing_state *ls, const vnet_listing *l) {
    listing_content *c = &ls->want;
    memset(c, 0, sizeof *c);
    if (!l || !l->listed) return;
    c->flags = RELAY_LIST_LISTED;
    if (l->host_not_playing) c->flags |= RELAY_LIST_HOST_AWAY;
    c->max_players = (uint8_t)l->max_players;
    c->game_len = (uint8_t)bounded_len(l->game, VNET_MAX_GAME_NAME);
    memcpy(c->game, l->game, c->game_len);
    if (l->info && l->info[0]) {
        c->flags |= RELAY_LIST_INFO;
        c->info_len = (uint16_t)bounded_len(l->info, sizeof c->info);
        memcpy(c->info, l->info, c->info_len);
    }
    if (l->join_url && l->join_url[0]) {
        c->flags |= RELAY_LIST_LINK;
        c->url_len = (uint16_t)bounded_len(l->join_url, sizeof c->url);
        memcpy(c->url, l->join_url, c->url_len);
    }
}

// What is wanted is not what the relay was last told. (A room that was never
// listed has nothing to take back.)
static int changed(const vnet_listing_state *ls) {
    if (!ls->have_sent) return ls->want.flags != 0;
    return memcmp(&ls->want, &ls->sent, sizeof ls->want) != 0;
}

// The room is to come off the page, and the revision in hand does not say so.
// This waits for nothing.
static int taking_off(const vnet_listing_state *ls) {
    return ls->have_sent && !ls->want.flags && ls->sent.flags;
}

// Any other change waits until every part of the one before has been answered:
// a text that changes all the time must not keep the link from being sent. But
// a part that a relay we know does not answer after LISTING_SENDS tries (a path
// that loses large packets) holds up nothing.
static int change_waiting(const vnet_listing_state *ls) {
    int lost = ls->answered && ls->part != RELAY_T_LISTING && ls->sends >= LISTING_SENDS;
    return (!ls->part || lost) && changed(ls);
}

static void new_rev(vnet_listing_state *ls, uint64_t now) {
    // Taking off gets its five quick tries afresh; a listing that nobody
    // answers goes on being asked slowly, whatever it says.
    if (taking_off(ls)) ls->quiet = 0;
    if (!ls->quiet) ls->sends = 0;
    memcpy(&ls->sent, &ls->want, sizeof ls->sent);
    ls->have_sent = 1;
    ls->rev++;
    ls->part = RELAY_T_LISTING;
    ls->rejected = 0;
    ls->next_send = now;
    ls->next_change = now + LISTING_CHANGE_MS;
    // What is no longer announced can no longer be refused.
    if (!(ls->sent.flags & RELAY_LIST_INFO)) ls->refused &= ~VNET_LISTING_NO_INFO;
    if (!(ls->sent.flags & RELAY_LIST_LINK)) ls->refused &= ~VNET_LISTING_NO_LINK;
}

static void put16(uint8_t *p, uint16_t x) {
    p[0] = (uint8_t)(x >> 8);
    p[1] = (uint8_t)x;
}

size_t vnet__listing_poll(vnet_listing_state *ls, uint64_t now, uint8_t *out) {
    if (ls->final) return 0;
    // (A part still out, the last try included, is given its time first.)
    if (taking_off(ls) || (change_waiting(ls) && now >= ls->next_change && (!ls->part || now >= ls->next_send)))
        new_rev(ls, now);
    if (!ls->part || now < ls->next_send) return 0;
    if (!ls->answered && !ls->quiet && ls->sends >= LISTING_SENDS) {
        ls->quiet = 1;
        ls->next_send = now + LISTING_QUIET_RETRY_MS;
        return 0;
    }
    // Asking slowly, newer content goes out in place of the old.
    if (ls->quiet && changed(ls)) new_rev(ls, now);
    // Counted per send, so that a suspended page does not use them up.
    if (ls->sends < LISTING_SENDS) ls->sends++;
    ls->next_send = now + (ls->answered ? LISTING_RETRY_MS
                           : ls->quiet  ? LISTING_QUIET_RETRY_MS
                                        : LISTING_FIRST_RETRY_MS);

    const listing_content *c = &ls->sent;
    size_t n = 0;
    out[n++] = ls->part;
    put16(out + n, ls->rev);
    n += 2;
    if (ls->part == RELAY_T_LISTING) {
        out[n++] = c->flags;
        out[n++] = c->max_players;
        out[n++] = c->game_len;
        memcpy(out + n, c->game, c->game_len);
        n += c->game_len;
    } else {
        int info = ls->part == RELAY_T_ROOM_INFO;
        uint16_t len = info ? c->info_len : c->url_len;
        put16(out + n, len);
        n += 2;
        memcpy(out + n, info ? c->info : c->url, len);
        n += len;
    }
    return n;
}

void vnet__listing_ack(vnet_listing_state *ls, uint16_t rev, uint8_t which, uint8_t result, uint64_t now) {
    // Only the one we wait for, however late it comes.
    if (ls->final || !ls->part || which != ls->part || rev != ls->rev) return;
    uint8_t next = 0;
    if (which == RELAY_T_LISTING) {
        if (result == RELAY_LIST_OFF) {  // the page is off: nothing is stored
            ls->final = 1;
            ls->part = 0;
            ls->quiet = ls->refused = 0;
            return;
        }
        ls->answered = 1;
        ls->quiet = 0;
        if (result != RELAY_LIST_DONE) {  // refused (so is a result we do not know): nothing changed there
            ls->rejected = 1;
            ls->refused = 0;
        } else if (ls->sent.flags & RELAY_LIST_INFO) {
            next = RELAY_T_ROOM_INFO;
        } else if (ls->sent.flags & RELAY_LIST_LINK) {
            next = RELAY_T_ROOM_LINK;
        }
    } else {
        int bit = which == RELAY_T_ROOM_INFO ? VNET_LISTING_NO_INFO : VNET_LISTING_NO_LINK;
        if (result == RELAY_LIST_DONE) ls->refused &= ~bit;
        else ls->refused |= bit;
        if (which == RELAY_T_ROOM_INFO && (ls->sent.flags & RELAY_LIST_LINK)) next = RELAY_T_ROOM_LINK;
    }
    ls->part = next;
    ls->sends = 0;
    ls->next_send = now;
}

int vnet__listing_next_due(const vnet_listing_state *ls, uint64_t *due) {
    if (ls->final) return 0;
    if (taking_off(ls)) {
        *due = 0;  // at once
        return 1;
    }
    if (ls->part) {
        *due = ls->next_send;
        return 1;
    }
    if (change_waiting(ls)) {
        *due = ls->next_change;
        return 1;
    }
    return 0;
}

int vnet__listing_status(const vnet_listing_state *ls) {
    int listed = ls->want.flags != 0;
    if (ls->final) return listed ? VNET_LISTING_UNSUPPORTED : VNET_LISTING_NONE;
    if (taking_off(ls)) return VNET_LISTING_PENDING;
    // NONE only once the relay has confirmed it, or if nothing was ever sent.
    if (ls->quiet) return VNET_LISTING_UNSUPPORTED;
    if (ls->part || changed(ls)) return VNET_LISTING_PENDING;
    if (ls->rejected) return VNET_LISTING_UNSUPPORTED;
    return listed ? VNET_LISTING_LISTED : VNET_LISTING_NONE;
}
