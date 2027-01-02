// SPDX-License-Identifier: MIT

package relay

import (
	"encoding/binary"
	"net/netip"
	"time"
)

// Who is in the room (doco/19-member-notices.md). A member that asks with
// MEMBERS_QUERY is sent the list of its room from then on: the whole list with
// a revision, never the change, so that a lost frame is made good by any later
// one. See "Members" in doco/relay-protocol.md.
//
// Everything in here that belongs to a room or a session is guarded by the
// hub's lock, and the lists are sent after it has been released. Two of them
// can then overtake each other, which the revision makes harmless.

// How a member went, as it is in a MEMBERS entry (0 there: it is here).
const (
	memberHere     = 0
	leftByLeave    = 1 // it sent LEAVE
	leftByClose    = 2 // its connection closed
	leftByTimeout  = 3 // the relay heard nothing from it
	leftByHost     = 4 // the host removed it, or closed the room
	maxDepartures  = 8
	memberEntryLen = 4 // octet how id[2]
)

const (
	// membersRoundGap: a change is sent at once if the room's last round was at
	// least this long ago, else with the next sweep.
	membersRoundGap = time.Second
	// membersRepeats: how often the sweep sends one revision again to a member
	// that has not acknowledged it.
	membersRepeats = 5
	// membersRepeatGap keeps the sweep from repeating what has only just been
	// sent. (Below the sweep's one second, which is not exact.)
	membersRepeatGap = 500 * time.Millisecond
)

type departure struct {
	octet, how byte
	id         uint16
	keys       []netip.Addr // what a ban of it takes (banKeys); in no frame, log or page
}

// roomMembers is what a room keeps for the lists.
type roomMembers struct {
	rev    uint16                   // of the list; never 0 once somebody is in
	lastID uint16                   // the id given last
	gone   [maxDepartures]departure // newest first
	ngone  int
	due    bool      // somebody came or went and the round has not gone out
	last   time.Time // of the last round
}

// memberSub is what a session keeps: its place in the list, and what it has
// been sent.
type memberSub struct {
	id      uint16
	wants   bool // it has asked: it is sent the room's list from then on
	acked   uint16
	sent    uint16
	sentAt  time.Time
	repeats int // of `sent`
}

// memberList is one list to one member, to be sent once the lock is released.
type memberList struct {
	s     *session
	frame []byte
}

// next16 counts up, leaving out 0: 0 is "none" for a revision and for an id.
func next16(x uint16) uint16 {
	if x++; x == 0 {
		x = 1
	}
	return x
}

// joinedLocked gives a new member its id and notes that the list has changed.
// The caller holds h.mu for writing.
func (rm *room) joinedLocked(s *session) {
	rm.list.lastID = next16(rm.list.lastID)
	s.list.id = rm.list.lastID
	rm.changedLocked()
}

// departedLocked records that s has gone. The caller holds h.mu for writing
// and has taken it out of rm.members.
func (rm *room) departedLocked(s *session, how byte) {
	l := &rm.list
	copy(l.gone[1:], l.gone[:])
	l.gone[0] = departure{octet: s.octet, how: how, id: s.list.id, keys: banKeys(s)}
	if l.ngone < maxDepartures {
		l.ngone++
	}
	rm.changedLocked()
}

func (rm *room) changedLocked() {
	rm.list.rev = next16(rm.list.rev)
	rm.list.due = true
}

// membersFrame builds MEMBERS: 85 rev[2] n[2] (octet how id[2])*n, the members
// that are here by address, then the departures, newest first.
func (rm *room) membersFrame() []byte {
	l := &rm.list
	n := rm.n + l.ngone
	b := make([]byte, 5, 5+memberEntryLen*n)
	b[0] = TypeMembers
	binary.BigEndian.PutUint16(b[1:], l.rev)
	for o, m := range rm.members {
		if m != nil {
			b = append(b, byte(o), memberHere, byte(m.list.id>>8), byte(m.list.id))
		}
	}
	for _, d := range l.gone[:l.ngone] {
		b = append(b, d.octet, d.how, byte(d.id>>8), byte(d.id))
	}
	binary.BigEndian.PutUint16(b[3:], uint16((len(b)-5)/memberEntryLen))
	return b
}

// listToLocked notes that s is about to be sent frame, the list of its room.
func (s *session) listToLocked(frame []byte, now time.Time) memberList {
	if rev := s.room.list.rev; s.list.sent != rev {
		s.list.sent, s.list.repeats = rev, 0
	}
	s.list.sentAt = now
	return memberList{s, frame}
}

// roundLocked appends the list to every member of rm that wants it.
func (rm *room) roundLocked(out []memberList, now time.Time) []memberList {
	rm.list.due = false
	var frame []byte
	for _, m := range rm.members {
		if m == nil || !m.list.wants {
			continue
		}
		if frame == nil {
			frame = rm.membersFrame()
			rm.list.last = now
		}
		out = append(out, m.listToLocked(frame, now))
	}
	return out
}

// sweepMembersLocked is the sweep's part: the rounds that were put off, and the
// repeats to members that have not acknowledged the current revision.
func (rm *room) sweepMembersLocked(out []memberList, now time.Time) []memberList {
	if rm.list.due {
		return rm.roundLocked(out, now)
	}
	var frame []byte
	for _, m := range rm.members {
		if m == nil || !m.list.wants || m.list.acked == rm.list.rev || m.list.repeats >= membersRepeats ||
			now.Sub(m.list.sentAt) < membersRepeatGap {
			continue
		}
		if frame == nil {
			frame = rm.membersFrame()
		}
		m.list.repeats++
		out = append(out, m.listToLocked(frame, now))
	}
	return out
}

// membersRound is called after a member has come or gone, without the hub's
// lock: it sends the room's round at once if the last one is long enough ago.
// Otherwise the sweep does.
func (h *Hub) membersRound(rm *room) {
	var out []memberList
	func() {
		h.mu.Lock()
		defer h.mu.Unlock()
		now := h.now()
		if rm.list.due && now.Sub(rm.list.last) >= membersRoundGap {
			out = rm.roundLocked(out, now)
		}
	}()
	h.sendMembers(out)
}

// sendMembers sends the collected lists. The hub's lock is not held. A member
// that has left in the meantime gets a frame nobody reads.
func (h *Hub) sendMembers(out []memberList) {
	for _, l := range out {
		h.stats.membersSent.Add(1)
		if l.s.conn != nil {
			l.s.conn.enqueue(l.frame) // queued as it is: nothing writes to it again
		} else {
			h.deliver(l.s, l.frame)
		}
	}
}

// membersQuery handles MEMBERS_QUERY: rev[2] is the newest revision the client
// has, 0 for none. It asks, and it acknowledges. A query with any other
// revision than the current one is answered with the list, to the address or
// connection of the session.
func (h *Hub) membersQuery(s *session, body []byte, frameLen int, now time.Time) {
	if !h.allowClient(s, frameLen, now) {
		h.stats.rateLimited.Add(1)
		return
	}
	if len(body) < 2 {
		h.stats.malformed.Add(1)
		return
	}
	rev := binary.BigEndian.Uint16(body)
	var out []memberList
	func() {
		h.mu.Lock()
		defer h.mu.Unlock()
		rm := s.room
		if rm.members[s.octet] != s {
			return
		}
		s.list.wants = true
		s.list.acked = rev
		if rev != rm.list.rev {
			out = append(out, s.listToLocked(rm.membersFrame(), now))
		}
	}()
	h.sendMembers(out)
}
