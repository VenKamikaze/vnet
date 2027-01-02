// SPDX-License-Identifier: MIT

package relay

import (
	"encoding/binary"
	"fmt"
	"net/netip"
	"slices"
	"sync/atomic"
	"time"
)

// The host's controls (doco/21-host-controls.md): the room's creator removes a
// member, bans its address, or closes the room. See "The host's controls" in
// doco/relay-protocol.md.

const (
	// maxBans is the most addresses a room bans; no old one is ever dropped.
	maxBans = 64
	// goneTTL is how long a removed UDP member is remembered, and goneReasonFor
	// how long it is answered with the reason, from its first frame after the
	// removal on (a quiet one may not say anything for 5 s). Then it is
	// NO_SESSION, which also a vnet before 0.10.0 understands: it ignores the
	// reasons it does not know.
	goneTTL       = time.Minute
	goneReasonFor = 3 * time.Second
	// HOST frames a room takes, after the member's own limits.
	hostPerSec = 10
	hostBurst  = 20

	// Lines of the log about hosts' bans, for the whole relay.
	banLogBurst  = 100
	banLogPerSec = 0.1
)

// goneSession is what is remembered of a removed UDP member: its token is no
// longer a session, and the ERROR that told it why may have been lost.
type goneSession struct {
	addr   netip.AddrPort
	reason byte
	nonce  [NonceLen]byte
	until  time.Time
	asked  atomic.Int64 // when its first frame came (Unix ns); 0 none yet
}

// tell reports whether a frame of the removed member is still answered with
// the reason.
func (g *goneSession) tell(now time.Time) bool {
	t := now.UnixNano()
	return g.asked.CompareAndSwap(0, t) || t-g.asked.Load() < int64(goneReasonFor)
}

// expelled is a removed member that is still to be told.
type expelled struct {
	s      *session
	reason byte
}

// banKeys are the addresses a member is known by: the one it joined from and,
// over UDP, the one it is at now.
func banKeys(s *session) []netip.Addr {
	keys := []netip.Addr{s.ip}
	if a := s.udpAddr.Load(); a != nil {
		if k := ipKey(a.Addr()); k != s.ip {
			keys = append(keys, k)
		}
	}
	return keys
}

// banLocked bans the keys of a member (t; nil if it has left), unless the host
// has one of them, or the list is full. The caller holds h.mu for writing.
func (h *Hub) banLocked(rm *room, host, t *session, keys []netip.Addr) (result byte) {
	mine := banKeys(host)
	banned := func(k netip.Addr) bool { return slices.Contains(keys, k) }
	if slices.ContainsFunc(mine, banned) {
		h.stats.bansRefused.Add(1)
		return hostBanOwn
	}
	more := 0
	for _, k := range keys {
		if _, there := rm.bans[k]; !there {
			more++
		}
	}
	if len(rm.bans)+more > maxBans {
		h.stats.bansRefused.Add(1)
		return hostBanFull
	}
	if rm.bans == nil {
		rm.bans = make(map[netip.Addr]struct{})
	}
	for _, k := range keys {
		// Only what the room did not have yet: a host can ban one again and
		// again.
		if _, there := rm.bans[k]; !there {
			rm.bans[k] = struct{}{}
			h.logBanLocked(k)
		}
	}
	h.stats.bansMade.Add(1)
	for _, m := range rm.members {
		if m != nil && m != host && m != t && slices.ContainsFunc(banKeys(m), banned) {
			return hostBanShared
		}
	}
	return hostDone
}

// expelLocked takes t out of its room for its host. From here on nothing of t's
// is forwarded. The caller holds h.mu for writing and tells t once it has let
// go.
func (h *Hub) expelLocked(out []expelled, t *session, reason byte, now time.Time) []expelled {
	rm := t.room
	if !h.removeLocked(t, now, leftByHost) {
		return out
	}
	rm.removed[t.octet] = true
	h.stats.membersRemoved.Add(1)
	if t.conn == nil {
		if a := t.udpAddr.Load(); a != nil {
			h.gone[t.token] = &goneSession{addr: *a, reason: reason, nonce: t.nonce, until: now.Add(goneTTL)}
		}
	}
	return append(out, expelled{t, reason})
}

// hostOpLocked does what a HOST frame asks (p: op args). s is the host. The
// caller holds h.mu for writing.
func (h *Hub) hostOpLocked(s *session, p []byte, now time.Time) (result byte, out []expelled) {
	rm := s.room
	if len(p) == 0 {
		return hostBad, nil
	}
	op, args := p[0], p[1:]
	switch {
	case op == hostRemove && len(args) == 4:
		octet, id, flags := args[0], binary.BigEndian.Uint16(args[1:]), args[3]
		t := rm.members[octet]
		if octet == s.octet && id == s.list.id {
			return hostBad, nil // the host does not remove itself
		}
		ban := flags&hostRemoveAndBan != 0
		if t == nil || t == s || t.list.id != id {
			// It has gone; whoever has the address now stays.
			if !ban {
				return hostDone, nil
			}
			// Leaving ahead of a ban does not escape it.
			for _, d := range rm.list.gone[:rm.list.ngone] {
				if d.octet == octet && d.id == id {
					return h.banLocked(rm, s, nil, d.keys), nil
				}
			}
			return hostBanGone, nil
		}
		result = hostDone
		if ban {
			result = h.banLocked(rm, s, t, banKeys(t)) // before t goes: both lists see it
		}
		return result, h.expelLocked(nil, t, ErrRemoved, now)
	case op == hostLock && len(args) == 1 && args[0] <= 1:
		if args[0] == 0 && rm.closed {
			return hostBad, nil // a closed room stays so
		}
		rm.locked = args[0] == 1
		return hostDone, nil
	case op == hostPassword && len(args) >= 1 && args[0] <= maxPassword && len(args) == 1+int(args[0]):
		rm.password = parsePassword(args)
		clear(args)
		return hostDone, nil
	case op == hostClearBans && len(args) == 0:
		rm.bans = nil
		return hostDone, nil
	case op == hostClose && len(args) == 0:
		rm.closed = true
		rm.listing = nil
		for _, t := range rm.members {
			if t != nil && t != s {
				out = h.expelLocked(out, t, ErrClosed, now)
			}
		}
		return hostDone, out
	}
	return hostBad, nil
}

// hostFrame handles HOST from member s. body is what follows the type (and, over
// UDP, the token): seq[2] op args.
func (h *Hub) hostFrame(s *session, body []byte, frameLen int, now time.Time) {
	if !h.allowClient(s, frameLen, now) {
		h.stats.rateLimited.Add(1)
		return
	}
	if len(body) < 2 {
		h.stats.malformed.Add(1)
		return
	}
	seq := binary.BigEndian.Uint16(body)
	rm := s.room
	var result byte
	var answer bool
	var out []expelled
	var bans []string // to be logged
	func() {          // the lock is released even if something in here panics and is recovered
		h.mu.Lock()
		defer h.mu.Unlock()
		if rm.members[s.octet] != s {
			return
		}
		if s.octet != 1 {
			result, answer = hostNotHost, true
			return
		}
		if !rm.hostRate.allow(now, hostPerSec, hostBurst, 1) {
			h.stats.rateLimited.Add(1) // no answer: the client asks again
			return
		}
		if s.hostSeen {
			if seq == s.hostSeq { // a repeat: answered again, does nothing again
				result, answer = s.hostResult, true
				return
			}
			if !newerRev(seq, s.hostSeq) {
				return // a late copy of an old one
			}
		}
		result, out = h.hostOpLocked(s, body[2:], now)
		bans, h.newBans = h.newBans, nil
		s.hostSeen, s.hostSeq, s.hostResult = true, seq, result
		answer = true
	}()
	if len(out) > 0 {
		h.membersRound(rm)
	}
	if answer {
		h.deliver(s, []byte{TypeHostAck, byte(seq >> 8), byte(seq), result})
	}
	for _, line := range bans {
		h.cfg.Notef("a host has banned %s", line)
	}
	h.tellExpelled(out)
}

// logBanLocked notes a host's ban for the operator, if there is a ban file:
// only then is an address ever logged. Hosts can make bans without end, so the
// whole relay has one allowance of lines for them. The caller holds h.mu for
// writing.
func (h *Hub) logBanLocked(k netip.Addr) {
	if h.cfg.BanFile == "" {
		return
	}
	if !h.banLog.allow(h.now(), banLogPerSec, banLogBurst, 1) {
		h.bansUnlogged++
		return
	}
	line := k.String() // as the ban file takes it
	if k.Is6() {
		line = netip.PrefixFrom(k, 64).String()
	}
	if h.bansUnlogged > 0 {
		line += fmt.Sprintf(" # bans not logged before this one: %d", h.bansUnlogged)
		h.bansUnlogged = 0
	}
	h.newBans = append(h.newBans, line)
}

// tellExpelled tells removed members why. Nothing here waits for a client.
func (h *Hub) tellExpelled(out []expelled) {
	for _, e := range out {
		frame := encodeError(e.reason, e.s.nonce)
		if e.s.conn != nil {
			e.s.conn.expel(frame)
		} else {
			h.deliver(e.s, frame)
		}
	}
}
