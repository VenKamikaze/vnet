// SPDX-License-Identifier: MIT
// Why a path is not direct: see whynot.h and doco/20-peer-info.md. The lines
// read here come from another player (or from the browser): no length, number
// or character in them is trusted.
#include "whynot.h"

#include "vnet_internal.h"

#include <string.h>

// The next word of [*p, end): its start and length, 0 at the end.
static size_t word(const char **p, const char *end, const char **w) {
    const char *c = *p;
    while (c < end && *c == ' ') c++;
    *w = c;
    while (c < end && *c != ' ') c++;
    *p = c;
    return (size_t)(c - *w);
}

// Is the word `w` the lower-case `want`, in either case?
static int is(const char *w, size_t n, const char *want) {
    if (n != strlen(want)) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = w[i] >= 'A' && w[i] <= 'Z' ? (char)(w[i] - 'A' + 'a') : w[i];
        if (c != want[i]) return 0;
    }
    return 1;
}

enum { A_NONE, A_LOCAL_NAME, A_PRIVATE, A_PUBLIC };

// How an IPv4 address begins in 16 bytes.
static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};

// The class of an address, and the address itself in 16 bytes. A_NONE also for
// those that no other machine can use (loopback, link-local, unspecified): they
// say nothing about reaching anybody.
static int classify(const char *s, size_t n, uint8_t out[16]) {
    uint8_t v4[4];
    if (n > 6 && is(s + n - 6, 6, ".local")) return A_LOCAL_NAME;
    if (vnet__parse_ipv4(s, n, v4) == 0) {
        memset(out, 0, 10);
        out[10] = out[11] = 0xff;
        memcpy(out + 12, v4, 4);
    } else if (vnet__parse_ipv6(s, n, out) != 0) {
        return A_NONE;
    }
    if (memcmp(out, mapped, sizeof mapped) == 0) {
        const uint8_t *a = out + 12;
        if (a[0] == 0 || a[0] == 127 || (a[0] == 169 && a[1] == 254) || a[0] >= 224) return A_NONE;
        if (a[0] == 10 || (a[0] == 172 && (a[1] & 0xf0) == 16) || (a[0] == 192 && a[1] == 168)) return A_PRIVATE;
        return A_PUBLIC;
    }
    int zero = 1;
    for (int i = 0; i < 15; i++) zero &= out[i] == 0;
    if ((zero && out[15] <= 1) || out[0] == 0xff || (out[0] == 0xfe && (out[1] & 0xc0) == 0x80)) return A_NONE;
    if ((out[0] & 0xfe) == 0xfc) return A_PRIVATE;
    return A_PUBLIC;
}

static int among(const uint8_t list[][16], int n, const uint8_t *a) {
    for (int i = 0; i < n; i++)
        if (memcmp(list[i], a, 16) == 0) return 1;
    return 0;
}

static void keep(uint8_t list[][16], uint8_t *n, const uint8_t *a) {
    if (*n >= WHY_ADDRS || among((const uint8_t(*)[16])list, *n, a)) return;
    memcpy(list[(*n)++], a, 16);
}

void vnet__cand_line(cand_side *s, const char *line, size_t len) {
    const char *p = line, *end = line + len, *w;
    if (len >= 2 && memcmp(p, "a=", 2) == 0) p += 2;
    if (end - p < 10 || memcmp(p, "candidate:", 10) != 0) return;
    p += 10;
    // foundation component transport priority address port "typ" type
    if (!word(&p, end, &w) || !word(&p, end, &w)) return;
    size_t n = word(&p, end, &w);
    if (!is(w, n, "udp")) return;  // (TCP candidates, which only dial out, are of no use here)
    if (!word(&p, end, &w)) return;
    const char *addr;
    size_t alen = word(&p, end, &addr);
    if (!alen || !word(&p, end, &w)) return;
    n = word(&p, end, &w);
    if (!is(w, n, "typ")) return;
    n = word(&p, end, &w);
    int host = is(w, n, "host");
    if (!host && !is(w, n, "srflx") && !is(w, n, "prflx")) return;
    uint8_t a[16];
    int kind = classify(addr, alen, a);
    if (kind == A_NONE || kind == A_LOCAL_NAME) return;
    s->flags |= memcmp(a, mapped, sizeof mapped) == 0 ? CAND_V4 : CAND_V6;
    if (host) s->flags |= CAND_PLAIN;
    else s->flags |= CAND_SRFLX;
    if (kind == A_PRIVATE) keep(s->own, &s->nown, a);
    else if (!host) keep(s->public_seen, &s->npublic, a);
}

void vnet__cand_sdp(cand_side *s, const uint8_t *sdp, size_t len) {
    static const char ended[] = "a=end-of-candidates";
    for (size_t i = 0; i < len;) {
        size_t j = i;
        while (j < len && sdp[j] != '\r' && sdp[j] != '\n') j++;
        const char *line = (const char *)sdp + i;
        if (j - i >= 12 && memcmp(line, "a=candidate:", 12) == 0) vnet__cand_line(s, line, j - i);
        else if (j - i == sizeof ended - 1 && memcmp(line, ended, sizeof ended - 1) == 0) s->flags |= CAND_ENDED;
        i = j + 1;
    }
}

// An address another player could be reached at, as far as it says.
static int usable(const cand_side *s) { return (s->flags & (CAND_SRFLX | CAND_PLAIN)) != 0; }

// Has `a` an address that `b` has not: a private one, or a public one of its own
// (IPv6, or a carrier's 100.64/10)? A STUN server that sees the router's address
// for both says nothing about either.
static int has_its_own(const cand_side *a, const cand_side *b) {
    for (int i = 0; i < a->nown; i++)
        if (!among((const uint8_t(*)[16])b->own, b->nown, a->own[i])) return 1;
    for (int i = 0; i < a->npublic; i++)
        if (!among((const uint8_t(*)[16])b->public_seen, b->npublic, a->public_seen[i])) return 1;
    return 0;
}

int vnet__why_verdict(const cand_side *ours, int ours_waited, const cand_side *theirs, int theirs_waited,
                      int have_servers) {
    if (!usable(ours)) {
        // (Without a server to ask, there is nothing to hold against the line.)
        if (have_servers && (ours_waited || (ours->flags & CAND_ENDED))) return VNET_WHY_NO_STUN_HERE;
        return VNET_WHY_FAILED;
    }
    if (!usable(theirs))
        return theirs_waited || (theirs->flags & CAND_ENDED) ? VNET_WHY_NO_STUN_THERE : VNET_WHY_FAILED;
    // One side IPv4 only, the other IPv6 only: no firewall's doing.
    if (!(ours->flags & theirs->flags & (CAND_V4 | CAND_V6))) return VNET_WHY_FAILED;
    for (int i = 0; i < ours->npublic; i++)
        if (among((const uint8_t(*)[16])theirs->public_seen, theirs->npublic, ours->public_seen[i]))
            return has_its_own(ours, theirs) && has_its_own(theirs, ours) ? VNET_WHY_BLOCKED : VNET_WHY_SAME_SITE;
    return VNET_WHY_BLOCKED;
}
