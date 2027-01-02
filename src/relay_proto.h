// SPDX-License-Identifier: MIT
// Wire constants of the vnet relay protocol. Keep in step with
// relay/protocol.go and doco/relay-protocol.md.
#ifndef VNET_RELAY_PROTO_H
#define VNET_RELAY_PROTO_H

#include "vnet.h"

#define RELAY_PROTO_VERSION 1

#define RELAY_TOKEN_LEN 16
#define RELAY_NONCE_LEN 8
#define RELAY_CODE_LEN 6

// Every UDP datagram that carries CREATE_ROOM or JOIN_ROOM is at least this
// long (zero padded): replies to unauthenticated packets are always smaller.
#define RELAY_MIN_UDP_HANDSHAKE 64

#define RELAY_T_CREATE 0x01
#define RELAY_T_JOIN 0x02
#define RELAY_T_LEAVE 0x03
#define RELAY_T_KEEPALIVE 0x04
#define RELAY_T_PATH_CHALLENGE 0x05  /* relay to client: prove you receive at this address */
#define RELAY_T_PATH_RESPONSE 0x06   /* client to relay (UDP): type token cookie[8] */
#define RELAY_T_RETRY 0x07           /* relay to client (UDP): repeat the handshake with this cookie */
#define RELAY_T_DATA 0x10
#define RELAY_T_LISTING 0x08      /* the room list, from the room's creator */
#define RELAY_T_ROOM_INFO 0x09
#define RELAY_T_ROOM_LINK 0x0A
#define RELAY_T_STUN_QUERY 0x0B   /* which STUN servers does the relay have? (direct paths) */
#define RELAY_T_MEMBERS_QUERY 0x0C /* who is in the room? rev[2] */
#define RELAY_T_HOST 0x0D          /* the host's controls: seq[2] op args */
#define RELAY_T_ROOM 0x81
#define RELAY_T_ERROR 0x82
#define RELAY_T_LISTING_ACK 0x83  /* relay to client: rev[2] which result */
#define RELAY_T_STUN_SERVERS 0x84 /* relay to client: n (kind port[2] addr)*n */
#define RELAY_T_MEMBERS 0x85      /* relay to client: rev[2] n[2] (octet how id[2])*n */
#define RELAY_T_HOST_ACK 0x86     /* relay to client: seq[2] result */

// A room's password, in bytes. In JOIN_ROOM it follows the other fields (over
// UDP the cookie too): len bytes[len].
#define RELAY_PASSWORD_MAX 24
// HOST without the token is type seq[2] op args; the longest args are
// RELAY_HOST_PASSWORD's: len bytes[len].
#define RELAY_HOST_REMOVE 1
#define RELAY_HOST_LOCK 2
#define RELAY_HOST_PASSWORD 3
#define RELAY_HOST_CLEAR_BANS 4
#define RELAY_HOST_CLOSE 5
#define RELAY_HOST_BAN 0x01  /* a flag of REMOVE */
#define RELAY_HOST_LEN_MAX (1 + 2 + 1 + 1 + RELAY_PASSWORD_MAX)
#define RELAY_HOST_ACK_LEN (1 + 2 + 1)
// The results of a HOST_ACK.
#define RELAY_HOST_DONE 0
#define RELAY_HOST_NOT_HOST 1
#define RELAY_HOST_BAD 2
#define RELAY_HOST_BAN_SHARED 3
#define RELAY_HOST_BAN_OWN 4
#define RELAY_HOST_BAN_FULL 5
#define RELAY_HOST_BAN_GONE 6

// MEMBERS_QUERY is type rev[2]; MEMBERS has at most an entry for each of 253
// members and the latest 8 departures.
#define RELAY_MEMBERS_QUERY_LEN 3
#define RELAY_MEMBERS_HDR 5
#define RELAY_MEMBER_ENTRY_LEN 4
#define RELAY_MEMBERS_MAX (253 + 8)
#define RELAY_MEMBERS_LEN_MAX (RELAY_MEMBERS_HDR + RELAY_MEMBERS_MAX * RELAY_MEMBER_ENTRY_LEN)

// LISTING's flags, and the results of a LISTING_ACK (any but 0 is a refusal).
#define RELAY_LIST_LISTED 0x01
#define RELAY_LIST_HOST_AWAY 0x02
#define RELAY_LIST_INFO 0x04
#define RELAY_LIST_LINK 0x08
#define RELAY_LIST_DONE 0
#define RELAY_LIST_REFUSED 1
#define RELAY_LIST_OFF 2
// The kinds of a STUN_SERVERS entry. HOST has no address: it is the host in the
// URL the relay was reached by.
#define RELAY_STUN_HOST 0
#define RELAY_STUN_IPV4 4
#define RELAY_STUN_IPV6 6
#define RELAY_LISTING_ACK_LEN (1 + 2 + 1 + 1)
// ROOM_INFO and ROOM_LINK at their longest: type rev[2] len[2] bytes.
#define RELAY_ROOM_INFO_MAX (5 + VNET_MAX_ROOM_INFO * 4)
#define RELAY_ROOM_LINK_MAX (5 + VNET_MAX_JOIN_URL)

#define RELAY_E_BAD_VERSION 1
#define RELAY_E_ROOM_NOT_FOUND 2
#define RELAY_E_ROOM_FULL 3
#define RELAY_E_LIMIT 4
#define RELAY_E_RATE 5
#define RELAY_E_MALFORMED 6
#define RELAY_E_NO_SESSION 7
#define RELAY_E_CLOSED 8
#define RELAY_E_NONCE_REUSED 9
#define RELAY_E_TIMEOUT 10
#define RELAY_E_ALREADY_IN_ROOM 11
#define RELAY_E_LOCKED 12
#define RELAY_E_PASSWORD 13
#define RELAY_E_REMOVED 14
#define RELAY_E_BANNED 15

#define RELAY_COOKIE_LEN 8       /* PATH_CHALLENGE cookie */
#define RELAY_HS_COOKIE_LEN 16   /* handshake (RETRY) cookie */
#define RELAY_RETRY_LEN (1 + 1 + RELAY_NONCE_LEN + RELAY_HS_COOKIE_LEN)
#define RELAY_CHALLENGE_LEN (1 + RELAY_COOKIE_LEN)
#define RELAY_RESPONSE_LEN (1 + RELAY_TOKEN_LEN + RELAY_COOKIE_LEN)

// ROOM: type ver nonce[8] vaddr[4] token[16] code[6] max_members keepalive_s
#define RELAY_ROOM_LEN (1 + 1 + RELAY_NONCE_LEN + 4 + RELAY_TOKEN_LEN + RELAY_CODE_LEN + 1 + 1)
// ERROR: type ver nonce[8] reason
#define RELAY_ERROR_LEN (1 + 1 + RELAY_NONCE_LEN + 1)
// DATA header: type [token] addr[4] dst_port[2] src_port[2]
#define RELAY_DATA_HDR_WS (1 + 4 + 2 + 2)
#define RELAY_DATA_HDR_UDP (RELAY_DATA_HDR_WS + RELAY_TOKEN_LEN)
// The largest frame in either direction.
#define RELAY_MAX_FRAME (RELAY_DATA_HDR_UDP + VNET_MAX_DATAGRAM)

// WebTransport: control frames travel on one stream, each preceded by a 2-byte
// big-endian length of at most RELAY_WT_CTL_MAX; DATA is a datagram in the
// WebSocket layout (no token). The datagram has to hold a whole DATA frame.
// ROOM_INFO and ROOM_LINK, which a client only sends to a relay that has
// answered a LISTING, may be longer: up to 512 and RELAY_ROOM_LINK_MAX. Of
// what the relay sends only MEMBERS, which is asked for, is longer than
// RELAY_WT_CTL_MAX: up to RELAY_MEMBERS_LEN_MAX.
#define RELAY_WT_CTL_MAX 64
#define RELAY_WT_INFO_CTL_MAX 512
#define RELAY_WT_DATA_MAX (RELAY_DATA_HDR_WS + VNET_MAX_DATAGRAM)

// After entering a room over a transport that cannot promise to carry
// RELAY_WT_DATA_MAX bytes (a browser reports a conservative maxDatagramSize),
// the client checks what really fits by sending itself a full-size datagram
// (port 0, which no socket can have) and waiting for it to come back.
#define RELAY_PROBE_PORT 0
#define RELAY_PROBE_RETRY_MS 250u
#define RELAY_PROBE_TIMEOUT_MS 1500u

#endif
