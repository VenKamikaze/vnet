// SPDX-License-Identifier: MIT
// Why a path is not direct (doco/20-peer-info.md): what the candidate lines of
// an attempt tell about each side, and the guess made from them when it fails.
// Plain C. Nothing here keeps or prints text, and no address leaves it.
#ifndef VNET_WHYNOT_H
#define VNET_WHYNOT_H

#include <stddef.h>
#include <stdint.h>

// A side's STUN server has had its chance this long after its description came:
// both browsers ask at least five times within it. Without that, and without
// its end of candidates, an address that is missing says nothing.
#define WHY_STUN_WAIT_MS 4000u

#define WHY_ADDRS 4  // different addresses of one kind that are remembered

#define CAND_SRFLX 0x01  // an address seen from outside (srflx or prflx): a STUN server answered
#define CAND_PLAIN 0x02  // a host address as it is (not a .local name), that works beyond its subnet
#define CAND_ENDED 0x04  // no more candidates will come
#define CAND_V4 0x08  // an address that can be used is IPv4
#define CAND_V6 0x10  // or IPv6

// One side of an attempt. All zeros to begin with. Addresses are 16 bytes
// (IPv4 as ::ffff:a.b.c.d).
typedef struct cand_side {
    uint8_t flags;  // CAND_*
    uint8_t npublic, nown;
    uint8_t public_seen[WHY_ADDRS][16];  // public srflx addresses
    uint8_t own[WHY_ADDRS][16];          // private addresses, srflx or host
} cand_side;

// A candidate line, with or without "a=" and "candidate:" as it stands in an
// offer or on its own. One that cannot be read counts as nothing. Reads
// `len` bytes and no more.
void vnet__cand_line(cand_side *s, const char *line, size_t len);
// The candidate lines (and the end of them) in a session description.
void vnet__cand_sdp(cand_side *s, const uint8_t *sdp, size_t len);
// The VNET_WHY_* for an attempt that failed although both descriptions were
// exchanged. *_waited: that side's description is WHY_STUN_WAIT_MS old.
int vnet__why_verdict(const cand_side *ours, int ours_waited, const cand_side *theirs, int theirs_waited,
                      int have_servers);

#endif
