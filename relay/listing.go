// SPDX-License-Identifier: MIT

package relay

// The room list (doco/17-room-list.md, and "Room listing" in
// doco/relay-protocol.md): the creator of a room may ask for it to be shown on
// the relay's page, and describe it. Nothing is listed unless the relay has the
// page on (Config.Rooms) and the creator asks.

import (
	"encoding/binary"
	"fmt"
	"net/netip"
	"strings"
	"time"
	"unicode/utf8"
)

const (
	// Bits of LISTING's flags. The relay ignores the others.
	listListed   = 0x01
	listHostAway = 0x02 // the creator is a dedicated server: not a player
	listHasInfo  = 0x04 // a ROOM_INFO follows
	listHasLink  = 0x08 // a ROOM_LINK follows

	// Results in LISTING_ACK.
	listDone    = 0
	listRefused = 1 // the content breaks a rule
	listOff     = 2 // turned off by the operator

	maxGameName = 32   // bytes of printable ASCII
	maxRoomInfo = 100  // code points
	maxJoinURL  = 1024 // bytes, {code} as written

	listingAckLen = 1 + 2 + 1 + 1 // type rev which result

	// One change (a new rev) per room per changeEvery, with a burst.
	changeEvery = 2 * time.Second
	changeBurst = 5

	codeMark = "{code}"
)

// roomListing is what a room's creator has said about it. It is guarded by the
// hub's mu; a room that was never described has none.
type roomListing struct {
	rev     uint16 // of the LISTING in force
	changes bucket // new revs

	listed     bool
	hostAway   bool
	maxPlayers byte
	game       string
	info       string // shown; "" for none
	link       string // the template in canonical form, {code} still in it; "" for none

	// What the LISTING in force announced, and what became of each part.
	wantInfo, wantLink     bool
	infoDone, linkDone     bool
	infoResult, linkResult byte
}

// newerRev reports whether rev comes after old, as serial numbers (the client
// counts up and may wrap).
func newerRev(rev, old uint16) bool { return int16(rev-old) > 0 }

func validGameName(b []byte) bool {
	if len(b) == 0 || len(b) > maxGameName {
		return false
	}
	spaces := 0
	for _, c := range b {
		if c < 0x20 || c > 0x7e {
			return false
		}
		if c == ' ' {
			spaces++
		}
	}
	return spaces < len(b)
}

// forbiddenRune reports characters a room's text must not have: controls, line
// breaks, and those that change the direction of the text around them.
func forbiddenRune(r rune) bool {
	switch {
	case r < 0x20, r >= 0x7f && r <= 0x9f: // C0, DEL, C1
		return true
	case r == 0x061c, r == 0x200e, r == 0x200f:
		return true
	case r >= 0x2028 && r <= 0x202e: // line and paragraph separator, embeddings and overrides
		return true
	case r >= 0x2066 && r <= 0x2069: // isolates
		return true
	}
	return false
}

func validRoomInfo(b []byte) bool {
	if len(b) == 0 || len(b) > maxRoomInfo*utf8.UTFMax || !utf8.Valid(b) || utf8.RuneCount(b) > maxRoomInfo {
		return false
	}
	for _, r := range string(b) {
		if forbiddenRune(r) {
			return false
		}
	}
	return true
}

// The check of a join link is on its text, so that there is no gap between what
// the relay reads and what a browser does with it: nothing here parses a URL.

// linkChar reports a byte that may appear in a link: printable ASCII without
// the space and what a browser might read as something else. The apostrophe is
// allowed, as encodeURIComponent leaves it as it is; the page escapes it.
// Braces are only allowed as {code}, which the caller checks. Parameters are
// the game's business: nothing here interprets, reorders or decodes them.
func linkChar(c byte) bool {
	if c <= 0x20 || c >= 0x7f {
		return false
	}
	switch c {
	case '"', '<', '>', '\\', '^', '`', '|':
		return false
	}
	return true
}

// splitLink cuts "http(s)://authority rest". The scheme is returned in lower
// case; the authority ends at the first '/', '?' or '#'.
func splitLink(s string) (scheme, authority, rest string, ok bool) {
	for _, p := range [2]string{"http", "https"} {
		n := len(p) + len("://")
		if len(s) >= n && strings.EqualFold(s[:n], p+"://") {
			scheme, rest = p, s[n:]
			if i := strings.IndexAny(rest, "/?#"); i >= 0 {
				return scheme, rest[:i], rest[i:], true
			}
			return scheme, rest, "", true
		}
	}
	return "", "", "", false
}

// ipv6 parses the text between the brackets of a URL's host.
func ipv6(s string) (netip.Addr, bool) {
	ip, err := netip.ParseAddr(s)
	return ip, err == nil && ip.Is6() && ip.Zone() == ""
}

// canonicalOrigin is "scheme://authority" lower-cased, without the scheme's
// default port, an IPv6 address in its short form. authority is ASCII.
func canonicalOrigin(scheme, authority string) string {
	a := strings.ToLower(authority)
	if end := strings.IndexByte(a, ']'); strings.HasPrefix(a, "[") && end > 0 {
		if ip, ok := ipv6(a[1:end]); ok {
			a = "[" + ip.String() + "]" + a[end+1:]
		}
	}
	if scheme == "http" {
		a = strings.TrimSuffix(a, ":80")
	} else {
		a = strings.TrimSuffix(a, ":443")
	}
	return scheme + "://" + a
}

// maxCtlFrameFor is the longest WebTransport control frame of a type, from a
// member of a room: longer than maxCtlFrame only for a room's text and link.
func maxCtlFrameFor(typ byte) int {
	switch typ {
	case TypeRoomInfo:
		return maxInfoCtlFrame
	case TypeRoomLink:
		return maxLongCtlFrame
	}
	return maxCtlFrame
}

// checkLink checks a ROOM_LINK's template against the rules and the operator's
// sites (canonical origins). With listDone, canon is the template to keep.
func checkLink(b []byte, sites map[string]bool) (canon string, result byte) {
	if len(b) == 0 || len(b) > maxJoinURL {
		return "", listRefused
	}
	for _, c := range b {
		if !linkChar(c) {
			return "", listRefused
		}
	}
	s := string(b)
	if strings.Count(s, codeMark) != 1 {
		return "", listRefused
	}
	if other := strings.Replace(s, codeMark, "", 1); strings.ContainsAny(other, "{}") {
		return "", listRefused
	}
	scheme, authority, rest, ok := splitLink(s)
	// {code} has to come after the host and port.
	if !ok || authority == "" || strings.ContainsAny(authority, "@{}") {
		return "", listRefused
	}
	origin := canonicalOrigin(scheme, authority)
	if !sites[origin] {
		return "", listOff
	}
	return origin + rest, listDone
}

// parseLinkSite checks one entry of Config.RoomLinkSites, "scheme://host[:port]"
// and nothing more, and returns it in canonical form.
func parseLinkSite(s string) (string, error) {
	bad := func(why string) (string, error) {
		return "", fmt.Errorf("room link site %q: %s (want http://host[:port] or https://host[:port])", s, why)
	}
	for i := 0; i < len(s); i++ {
		if !linkChar(s[i]) || s[i] == '{' || s[i] == '}' {
			return bad("a character that no site name has")
		}
	}
	scheme, authority, rest, ok := splitLink(s)
	if !ok {
		return bad("not an http or https URL")
	}
	if rest != "" {
		return bad("a path, query or fragment")
	}
	host, port, hasPort := authority, "", false
	if strings.HasPrefix(authority, "[") { // an IPv6 address
		end := strings.IndexByte(authority, ']')
		if end < 0 {
			return bad("no closing ]")
		}
		host, port = authority[1:end], authority[end+1:]
		if port != "" {
			if port[0] != ':' {
				return bad("something after ]")
			}
			port, hasPort = port[1:], true
		}
		if _, ok := ipv6(host); !ok {
			return bad("not an IPv6 address")
		}
	} else {
		if i := strings.IndexByte(authority, ':'); i >= 0 {
			host, port, hasPort = authority[:i], authority[i+1:], true
		}
		if host == "" {
			return bad("no host")
		}
		if strings.Trim(host, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-_") != "" {
			return bad("not a host name (no wildcards; an international name goes in its xn-- form)")
		}
		// Every label has something in it; a full stop may end the name.
		for _, label := range strings.Split(strings.TrimSuffix(host, "."), ".") {
			if label == "" {
				return bad("an empty part in the host name")
			}
		}
	}
	if hasPort {
		n := 0
		for _, c := range []byte(port) {
			if c < '0' || c > '9' {
				n = -1
				break
			}
			if n = n*10 + int(c-'0'); n > 65535 {
				break
			}
		}
		if port == "" || port[0] == '0' || n < 1 || n > 65535 {
			return bad("not a port")
		}
	}
	return canonicalOrigin(scheme, authority), nil
}

// isListingFrame reports the frame types of the room list that a client sends.
func isListingFrame(typ byte) bool {
	return typ == TypeListing || typ == TypeRoomInfo || typ == TypeRoomLink
}

func listingAck(rev uint16, which, result byte) []byte {
	return []byte{TypeListingAck, byte(rev >> 8), byte(rev), which, result}
}

// listingFrame handles LISTING, ROOM_INFO or ROOM_LINK from member s. body is
// what follows the type (and, over UDP, the token); frameLen is the whole
// frame, for the member's rate limits.
func (h *Hub) listingFrame(s *session, typ byte, body []byte, frameLen int, now time.Time) {
	if !h.allowClient(s, frameLen, now) {
		h.stats.rateLimited.Add(1)
		return
	}
	if len(body) < 2 {
		h.stats.malformed.Add(1)
		return
	}
	rev := binary.BigEndian.Uint16(body)
	var result byte
	var answer bool
	func() { // the lock is released even if something in here panics and is recovered
		h.mu.Lock()
		defer h.mu.Unlock()
		rm := s.room
		if rm.members[s.octet] != s {
			return
		}
		if s.octet != 1 { // only the creator describes the room
			h.stats.listingRefused.Add(1)
			return
		}
		if typ == TypeListing {
			result, answer = h.setListing(rm, rev, body[2:], now)
		} else {
			result, answer = h.setRoomPart(rm, typ, rev, body[2:])
		}
	}()
	if answer {
		h.deliver(s, listingAck(rev, typ, result))
	}
}

// setListing applies a LISTING (p: flags max_players game_len game). answer is
// false for one that is not to be answered. The caller holds h.mu for writing.
func (h *Hub) setListing(rm *room, rev uint16, p []byte, now time.Time) (result byte, answer bool) {
	if len(p) < 3 || len(p) != 3+int(p[2]) {
		h.stats.malformed.Add(1)
		return 0, false
	}
	if !h.cfg.Rooms { // nothing is stored
		h.stats.listingRefused.Add(1)
		return listOff, true
	}
	l := rm.listing
	if l != nil {
		if rev == l.rev {
			return listDone, true // a repeat: answered again, changes nothing
		}
		if !newerRev(rev, l.rev) {
			return 0, false // a late copy of an old one
		}
	}
	flags, maxPlayers, game := p[0], p[1], p[3:]
	listed := flags&listListed != 0
	if listed && !validGameName(game) ||
		!listed && (flags&(listHostAway|listHasInfo|listHasLink) != 0 || maxPlayers != 0 || len(game) != 0) {
		h.stats.listingRefused.Add(1)
		return listRefused, true
	}
	if l == nil {
		l = &roomListing{}
	}
	// Charged by change, not by frame. One too many is not answered, so the
	// client asks again.
	if !l.changes.allow(now, 1/changeEvery.Seconds(), changeBurst, 1) {
		h.stats.listingRateLimited.Add(1)
		return 0, false
	}
	rm.listing = l
	l.rev = rev
	l.listed = listed
	l.hostAway = flags&listHostAway != 0
	l.maxPlayers = maxPlayers
	l.game = string(game)
	l.wantInfo, l.wantLink = flags&listHasInfo != 0, flags&listHasLink != 0
	l.infoDone, l.linkDone = false, false
	// A part that is announced anew keeps its old value until the new one is
	// there, so that the page does not flicker; one that is not goes at once.
	if !l.wantInfo {
		l.info = ""
	}
	if !l.wantLink {
		l.link = ""
	}
	h.stats.listingChanges.Add(1)
	return listDone, true
}

// setRoomPart applies a ROOM_INFO or ROOM_LINK (p: len[2] bytes). The caller
// holds h.mu for writing.
func (h *Hub) setRoomPart(rm *room, typ byte, rev uint16, p []byte) (result byte, answer bool) {
	if len(p) < 2 || len(p) != 2+int(binary.BigEndian.Uint16(p)) {
		h.stats.malformed.Add(1)
		return 0, false
	}
	if !h.cfg.Rooms {
		h.stats.listingRefused.Add(1)
		return listOff, true
	}
	p = p[2:]
	// It counts only with the rev of the LISTING that announced it.
	l := rm.listing
	if l == nil || rev != l.rev || typ == TypeRoomInfo && !l.wantInfo || typ == TypeRoomLink && !l.wantLink {
		return 0, false
	}
	if typ == TypeRoomInfo {
		if l.infoDone {
			return l.infoResult, true
		}
		switch {
		case h.cfg.HideRoomInfo:
			l.info, l.infoResult = "", listOff
		case !validRoomInfo(p):
			l.infoResult = listRefused // a bad frame changes nothing
		default:
			l.info, l.infoResult = string(p), listDone
		}
		l.infoDone = true
		result = l.infoResult
	} else {
		if l.linkDone {
			return l.linkResult, true
		}
		// A refused link leaves the room listed without one, the old one too.
		l.link, l.linkResult = checkLink(p, h.cfg.linkSites)
		l.linkDone = true
		result = l.linkResult
	}
	if result != listDone {
		h.stats.listingRefused.Add(1)
	}
	return result, true
}
