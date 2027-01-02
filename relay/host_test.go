// SPDX-License-Identifier: MIT

package relay

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

// The host's controls (doco/21-host-controls.md).

func hostBody(seq uint16, op byte, args ...byte) []byte {
	return append([]byte{byte(seq >> 8), byte(seq), op}, args...)
}

func removeArgs(octet byte, id uint16, ban bool) []byte {
	var flags byte
	if ban {
		flags = hostRemoveAndBan
	}
	return []byte{octet, byte(id >> 8), byte(id), flags}
}

func (th *testHub) idOf(code string, octet byte) uint16 {
	th.h.mu.RLock()
	defer th.h.mu.RUnlock()
	for _, rm := range th.h.rooms {
		if rm.code == code && rm.members[octet] != nil {
			return rm.members[octet].list.id
		}
	}
	return 0
}

// ack returns the result of the one HOST_ACK for seq among sent, or -1.
func ackFor(t testing.TB, sent []sentPacket, c *vclient, seq uint16) int {
	t.Helper()
	res := -1
	for _, p := range sent {
		if p.to != c.addr || p.b[0] != TypeHostAck {
			continue
		}
		if len(p.b) != 4 || binary.BigEndian.Uint16(p.b[1:]) != seq || res != -1 {
			t.Fatalf("HOST_ACK % x (want one for %d)", p.b, seq)
		}
		res = int(p.b[3])
	}
	return res
}

// host sends a HOST frame and returns the result and everything sent.
func (c *vclient) host(seq uint16, op byte, args ...byte) (int, []sentPacket) {
	c.th.t.Helper()
	c.th.drain()
	c.th.feed(c.addr, c.udpFrame(TypeHost, hostBody(seq, op, args...)))
	sent := c.th.drain()
	return ackFor(c.th.t, sent, c, seq), sent
}

func (c *vclient) remove(seq uint16, m *vclient, ban bool) (int, []sentPacket) {
	c.th.t.Helper()
	return c.host(seq, hostRemove, removeArgs(m.room.octet, c.th.idOf(c.room.code, m.room.octet), ban)...)
}

// errorsTo returns the reasons of the ERROR frames among sent that went to c.
func errorsTo(t testing.TB, sent []sentPacket, c *vclient) []byte {
	t.Helper()
	var out []byte
	for _, p := range sent {
		if p.to == c.addr && p.b[0] == TypeError {
			out = append(out, errReason(t, p.b))
		}
	}
	return out
}

// tryJoin returns 0 and the client on success, else the ERROR's reason.
func (th *testHub) tryJoin(addr netip.AddrPort, code string) (byte, *vclient) {
	th.t.Helper()
	th.drain()
	th.hsFeed(addr, handshakeFrame(nonceCounter.Add(1)+1<<50, code, MinUDPHandshake))
	pk := th.take(addr)
	if len(pk) != 1 {
		th.t.Fatalf("JOIN: %d replies", len(pk))
	}
	if pk[0][0] == TypeError {
		return errReason(th.t, pk[0]), nil
	}
	return 0, &vclient{th: th, addr: addr, room: parseRoom(th.t, pk[0])}
}

func hostHub(t *testing.T, mod func(*Config)) (*testHub, *vclient) {
	th := newTestHub(t, func(c *Config) {
		c.HandshakePerSec, c.HandshakeBurst = 1e6, 1e6
		c.ReplyBurst, c.GlobalReplyBurst = 1e6, 1e6
		if mod != nil {
			mod(c)
		}
	})
	return th, th.mustCreate(ap("192.0.2.1", 1), 1)
}

func TestHostRemovesAMember(t *testing.T) {
	th, host, a, b := room3(t)
	idA := th.idOf(host.room.code, 2)
	res, sent := host.remove(1, a, false)
	if res != hostDone {
		t.Fatalf("result %d", res)
	}
	if got := errorsTo(t, sent, a); len(got) != 1 || got[0] != ErrRemoved {
		t.Fatalf("the removed member got % x", got)
	}
	for _, p := range sent {
		if p.to == a.addr && p.b[0] == TypeError && string(p.b[2:2+NonceLen]) != string(a.room.nonce[:]) {
			t.Fatal("the ERROR does not carry the member's nonce")
		}
	}
	if _, s := one(t, sent, host); s != fmt.Sprintf("1#1 3#3 | 2#%d:removed", idA) {
		t.Fatalf("list: %s", s)
	}
	// Nothing of the removed member's is forwarded any more.
	a.send(3, 1, 1, []byte("late"))
	for _, p := range th.drain() {
		if p.to == b.addr && p.b[0] == TypeData {
			t.Fatal("DATA of a removed member was forwarded")
		}
	}
	// It may come back, and does not get its old address while another is free.
	reason, again := th.tryJoin(a.addr, host.room.code)
	if reason != 0 || again.room.octet != 4 {
		t.Fatalf("rejoin: reason %d, %+v", reason, again)
	}
	if st := th.h.snapshot(); st.MembersRemoved != 1 || st.BansMade != 0 {
		t.Fatalf("stats %+v", st)
	}
}

func TestARemovedAddressIsTakenWhenThereIsNoOther(t *testing.T) {
	th, host := hostHub(t, func(c *Config) { c.MaxMembers = 3 })
	a := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
	b := th.mustJoin(ap("192.0.2.3", 1), 3, host.room.code)
	host.remove(1, a, false)
	reason, c := th.tryJoin(ap("192.0.2.4", 1), host.room.code)
	if reason != 0 || c.room.octet != 2 {
		t.Fatalf("reason %d, %+v", reason, c)
	}
	_ = b
}

func TestALostErrorIsToldAgain(t *testing.T) {
	th, host, a, _ := room3(t)
	host.remove(1, a, false)
	th.drain()
	// A quiet member sends nothing for 5 s, and hears the reason all the same.
	th.clock.Advance(6 * time.Second)
	th.h.Sweep()
	th.drain()
	a.keepalive()
	if got := errorsTo(t, th.drain(), a); len(got) != 1 || got[0] != ErrRemoved {
		t.Fatalf("got % x", got)
	}
	// Only to the session's own address.
	stranger := &vclient{th: th, addr: ap("192.0.2.9", 9), room: a.room}
	stranger.keepalive()
	if got := errorsTo(t, th.drain(), stranger); len(got) != 1 || got[0] != ErrNoSession {
		t.Fatalf("stranger got % x", got)
	}
	// For three seconds from then on. Then NO_SESSION, which a vnet before 0.10.0, that
	// ignores the other reason, takes as the end.
	th.clock.Advance(3*time.Second - time.Millisecond)
	a.keepalive()
	if got := errorsTo(t, th.drain(), a); len(got) != 1 || got[0] != ErrRemoved {
		t.Fatalf("just before: % x", got)
	}
	th.clock.Advance(2 * time.Millisecond)
	a.keepalive()
	if got := errorsTo(t, th.drain(), a); len(got) != 1 || got[0] != ErrNoSession {
		t.Fatalf("just after: % x", got)
	}
	th.clock.Advance(goneTTL)
	th.h.Sweep()
	th.drain()
	a.keepalive()
	if got := errorsTo(t, th.drain(), a); len(got) != 1 || got[0] != ErrNoSession {
		t.Fatalf("after a while: % x", got)
	}
	if len(th.h.gone) != 0 {
		t.Fatal("not forgotten")
	}
}

func TestOnlyTheHostDecides(t *testing.T) {
	th, host, a, b := room3(t)
	idB := th.idOf(host.room.code, 3)
	for seq, op := range [][]byte{append([]byte{hostRemove}, removeArgs(3, idB, true)...), {hostClose}, {hostClearBans}} {
		if res, sent := a.host(uint16(seq+1), op[0], op[1:]...); res != hostNotHost || len(sent) != 1 {
			t.Fatalf("a joiner: result %d, %d frames", res, len(sent))
		}
	}
	// A token that no session has, and the host's token from another address.
	stranger := &vclient{th: th, addr: ap("192.0.2.9", 9), room: host.room}
	stranger.room.token[0] ^= 1
	if res, _ := stranger.host(1, hostClose); res != -1 {
		t.Fatal("no session")
	}
	stranger.room = host.room
	res, sent := stranger.host(1, hostClose)
	if res != -1 || len(ofType(sent, TypePathChallenge)) != 1 {
		t.Fatalf("another address: result %d, %v", res, sent)
	}
	// The host goes; nobody takes over.
	host.leave()
	if res, _ := b.host(9, hostClose); res != hostNotHost {
		t.Fatalf("after the host: %d", res)
	}
	if st := th.h.snapshot(); st.MembersRemoved != 0 || st.Sessions != 2 {
		t.Fatalf("stats %+v", st)
	}
}

func ofType(sent []sentPacket, typ byte) (out []sentPacket) {
	for _, p := range sent {
		if p.b[0] == typ {
			out = append(out, p)
		}
	}
	return
}

func TestHostFrameNumbers(t *testing.T) {
	th, host, a, b := room3(t)
	if res, _ := host.remove(5, a, false); res != hostDone {
		t.Fatal(res)
	}
	// The same number again: answered the same, done once. (What it says now
	// does not matter.)
	if res, sent := host.host(5, hostClose); res != hostDone || len(ofType(sent, TypeError)) != 0 {
		t.Fatalf("a repeat: %d %v", res, sent)
	}
	// An older one is not looked at.
	if res, sent := host.host(4, hostClose); res != -1 || len(sent) != 0 {
		t.Fatalf("an old one: %d %v", res, sent)
	}
	if th.h.snapshot().Sessions != 2 {
		t.Fatal("b has gone")
	}
	// The numbers wrap.
	host.host(0x7000, hostClearBans)
	host.host(0xe000, hostClearBans)
	if res, _ := host.remove(0x0002, b, false); res != hostDone || th.h.snapshot().Sessions != 1 {
		t.Fatalf("after the wrap: %d", res)
	}
}

func TestHostFramesThatRemoveNobody(t *testing.T) {
	th, host, a, _ := room3(t)
	idA := th.idOf(host.room.code, 2)
	seq := uint16(0)
	for _, c := range []struct {
		what string
		op   byte
		args []byte
		want int
	}{
		{"another id", hostRemove, removeArgs(2, idA+1, false), hostDone},
		{"another id, ban", hostRemove, removeArgs(2, idA+1, true), hostBanGone},
		{"nobody there", hostRemove, removeArgs(77, idA, false), hostDone},
		{"nobody there, ban", hostRemove, removeArgs(77, idA, true), hostBanGone},
		{"octet 0", hostRemove, removeArgs(0, 0, false), hostDone},
		{"oneself", hostRemove, removeArgs(1, 1, true), hostBad},
		{"cut short", hostRemove, removeArgs(2, idA, true)[:3], hostBad},
		{"too long", hostRemove, append(removeArgs(2, idA, true), 0), hostBad},
		{"lock, no such value", hostLock, []byte{2}, hostBad},
		{"lock, no value", hostLock, nil, hostBad},
		{"password, cut short", hostPassword, []byte{2, 'a'}, hostBad},
		{"password, too much", hostPassword, []byte{1, 'a', 'b'}, hostBad},
		{"password, too long", hostPassword, append([]byte{25}, make([]byte, 25)...), hostBad},
		{"password, nothing", hostPassword, nil, hostBad},
		{"close with arguments", hostClose, []byte{1}, hostBad},
		{"clear with arguments", hostClearBans, []byte{1}, hostBad},
		{"op 0", 0, nil, hostBad},
	} {
		seq++
		if res, sent := host.host(seq, c.op, c.args...); res != c.want || len(ofType(sent, TypeError)) != 0 {
			t.Errorf("%s: result %d %v", c.what, res, sent)
		}
	}
	if st := th.h.snapshot(); st.Sessions != 3 || st.BansMade != 0 {
		t.Fatalf("stats %+v", st)
	}
	// No operation at all.
	th.drain()
	th.feed(host.addr, host.udpFrame(TypeHost, []byte{0, 200}))
	if res := ackFor(t, th.drain(), host, 200); res != hostBad {
		t.Fatal(res)
	}
	_ = a
}

// Leaving ahead of a ban does not escape it: the room remembers where the latest
// eight to leave were.
func TestABanOfSomebodyWhoHasLeft(t *testing.T) {
	th, host := hostHub(t, nil)
	code := host.room.code
	nonce := uint64(1)
	join := func(from string) *vclient {
		nonce++
		return th.mustJoin(ap(from, uint16(nonce+100)), nonce, code)
	}
	seq := uint16(0)
	remove := func(m departure, ban bool) int {
		seq++
		res, _ := host.host(seq, hostRemove, removeArgs(m.octet, m.id, ban)...)
		return res
	}
	leave := func(c *vclient) departure {
		m := departure{octet: c.room.octet, id: th.idOf(code, c.room.octet)}
		th.drain()
		th.feed(c.addr, c.udpFrame(TypeLeave, nil))
		return m
	}

	gone := leave(join("192.0.2.2"))
	if res := remove(gone, false); res != hostDone {
		t.Fatal("a plain remove of somebody who has gone:", res)
	}
	r, back := th.tryJoin(ap("192.0.2.2", 2), code)
	if r != 0 {
		t.Fatal("a plain remove banned:", r)
	}
	leave(back)
	if res := remove(gone, true); res != hostDone {
		t.Fatal(res)
	}
	if r, _ = th.tryJoin(ap("192.0.2.2", 3), code); r != ErrBanned {
		t.Fatal("left ahead of the ban:", r)
	}

	// The usual results: shared with another member, and the host's own.
	first := leave(join("192.0.2.3"))
	join("192.0.2.3")
	if res := remove(first, true); res != hostBanShared {
		t.Fatal("shared:", res)
	}
	mine := leave(join(host.addr.Addr().String()))
	if res := remove(mine, true); res != hostBanOwn {
		t.Fatal("the host's own:", res)
	}

	// An address moved to before leaving is banned too.
	c := join("192.0.2.4")
	m := departure{octet: c.room.octet, id: th.idOf(code, c.room.octet)}
	c.addr = ap("198.51.100.4", 9)
	th.drain()
	c.keepalive()
	ch := ofType(th.drain(), TypePathChallenge)
	if len(ch) != 1 {
		t.Fatal("no challenge")
	}
	th.feed(c.addr, append(append([]byte{TypePathResponse}, c.room.token[:]...), ch[0].b[1:]...))
	leave(c)
	if res := remove(m, true); res != hostDone {
		t.Fatal(res)
	}
	for _, from := range []string{"192.0.2.4", "198.51.100.4"} {
		if r, _ := th.tryJoin(ap(from, 2), code); r != ErrBanned {
			t.Fatal(from, r)
		}
	}

	// Nine have left since: the room has forgotten, and says so.
	old := leave(join("192.0.2.5"))
	for i := range maxDepartures {
		th.clock.Advance(time.Second)
		leave(join(fmt.Sprintf("192.0.2.%d", 100+i)))
	}
	if res := remove(old, true); res != hostBanGone {
		t.Fatal("forgotten:", res)
	}
	if res := remove(old, false); res != hostDone {
		t.Fatal(res)
	}
	if r, _ := th.tryJoin(ap("192.0.2.5", 2), code); r != 0 {
		t.Fatal(r)
	}
}

func TestBans(t *testing.T) {
	th, host := hostHub(t, nil)
	code := host.room.code
	a := th.mustJoin(ap("192.0.2.2", 1), 2, code)
	if res, _ := host.remove(1, a, true); res != hostDone {
		t.Fatal(res)
	}
	if r, _ := th.tryJoin(ap("192.0.2.2", 7777), code); r != ErrBanned {
		t.Fatalf("the banned address, any port: %d", r)
	}
	if r, _ := th.tryJoin(ap("192.0.2.3", 1), code); r != 0 {
		t.Fatalf("another address: %d", r)
	}
	// IPv6: the /64.
	v6 := th.mustJoin(ap("2001:db8:1:2::1", 1), 5, code)
	host.remove(2, v6, true)
	if r, _ := th.tryJoin(ap("2001:db8:1:2:ffff::9", 1), code); r != ErrBanned {
		t.Fatalf("same /64: %d", r)
	}
	if r, _ := th.tryJoin(ap("2001:db8:1:3::1", 1), code); r != 0 {
		t.Fatalf("the next /64: %d", r)
	}
	// Another room of the relay's does not care.
	other := th.mustCreate(ap("192.0.2.40", 1), 40)
	if r, _ := th.tryJoin(ap("192.0.2.2", 8), other.room.code); r != 0 {
		t.Fatalf("another room: %d", r)
	}
	if res, _ := host.host(3, hostClearBans); res != hostDone {
		t.Fatal(res)
	}
	if r, _ := th.tryJoin(ap("192.0.2.2", 9), code); r != 0 {
		t.Fatalf("after clearing: %d", r)
	}
	if st := th.h.snapshot(); st.BansMade != 2 || st.JoinsRefusedBanned != 2 || st.MembersRemoved != 2 {
		t.Fatalf("stats %+v", st)
	}
}

func TestABanCoversTheAddressMovedFromAndTo(t *testing.T) {
	th, host := hostHub(t, nil)
	a := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
	// a moves, and proves the new address.
	a.addr = ap("198.51.100.7", 1)
	th.drain()
	a.keepalive()
	ch := ofType(th.drain(), TypePathChallenge)
	if len(ch) != 1 {
		t.Fatal("no challenge")
	}
	th.feed(a.addr, append(append([]byte{TypePathResponse}, a.room.token[:]...), ch[0].b[1:]...))
	if res, sent := host.remove(1, a, true); res != hostDone || len(errorsTo(t, sent, a)) != 1 {
		t.Fatalf("result %d %v", res, sent)
	}
	for _, from := range []string{"192.0.2.2", "198.51.100.7"} {
		if r, _ := th.tryJoin(ap(from, 5), host.room.code); r != ErrBanned {
			t.Errorf("%s: %d", from, r)
		}
	}
}

func TestNoBanOfTheHostsOwnAddress(t *testing.T) {
	th, host := hostHub(t, nil)
	a := th.mustJoin(ap("192.0.2.1", 2), 2, host.room.code)
	res, sent := host.remove(1, a, true)
	if res != hostBanOwn || len(errorsTo(t, sent, a)) != 1 {
		t.Fatalf("result %d %v", res, sent)
	}
	if r, _ := th.tryJoin(ap("192.0.2.1", 3), host.room.code); r != 0 {
		t.Fatalf("banned after all: %d", r)
	}
	if st := th.h.snapshot(); st.BansMade != 0 || st.BansRefused != 1 {
		t.Fatalf("stats %+v", st)
	}
}

func TestABanOfASharedAddress(t *testing.T) {
	th, host := hostHub(t, nil)
	a := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
	b := th.mustJoin(ap("192.0.2.2", 2), 3, host.room.code)
	res, sent := host.remove(1, a, true)
	if res != hostBanShared || len(errorsTo(t, sent, b)) != 0 {
		t.Fatalf("result %d %v", res, sent)
	}
	b.send(1, 1, 1, []byte("still here"))
	if len(ofType(th.drain(), TypeData)) != 1 {
		t.Fatal("the other one does not get through")
	}
	b.leave()
	if r, _ := th.tryJoin(ap("192.0.2.2", 3), host.room.code); r != ErrBanned {
		t.Fatalf("it came back: %d", r)
	}
}

// moveTo has a UDP member send from another address and prove it.
func (th *testHub) moveTo(c *vclient, to netip.AddrPort) {
	th.t.Helper()
	c.addr = to
	th.drain()
	c.keepalive()
	ch := ofType(th.drain(), TypePathChallenge)
	if len(ch) != 1 {
		th.t.Fatal("no challenge")
	}
	th.feed(to, append(append([]byte{TypePathResponse}, c.room.token[:]...), ch[0].b[1:]...))
	th.drain()
}

func TestTheHostsMovedAddressIsItsOwn(t *testing.T) {
	th, host := hostHub(t, nil)
	code := host.room.code
	th.moveTo(host, ap("198.51.100.1", 1))
	for seq, from := range []string{"198.51.100.1", "192.0.2.1"} {
		a := th.mustJoin(ap(from, 2), uint64(seq+2), code)
		if res, _ := host.remove(uint16(seq+1), a, true); res != hostBanOwn {
			t.Errorf("%s: %d", from, res)
		}
	}
}

func TestABanOfAMovedAddressCoversItsNetwork(t *testing.T) {
	th, host := hostHub(t, nil)
	code := host.room.code
	a := th.mustJoin(ap("192.0.2.2", 1), 2, code)
	th.moveTo(a, ap("2001:db8:1:2::7", 1))
	if res, _ := host.remove(1, a, true); res != hostDone {
		t.Fatal(res)
	}
	if r, _ := th.tryJoin(ap("2001:db8:1:2:aaaa::9", 5), code); r != ErrBanned {
		t.Fatalf("its neighbour in the /64: %d", r)
	}
}

// A member with two addresses needs two places on the list, or gets none; one
// whose address is there already needs none.
func TestTheLimitCountsAddressesNotBans(t *testing.T) {
	th, host := hostHub(t, nil)
	code := host.room.code
	seq, nonce := uint16(0), uint64(1)
	join := func(from string) *vclient {
		nonce++
		return th.mustJoin(ap(from, uint16(nonce)), nonce, code)
	}
	ban := func(m *vclient) int {
		th.clock.Advance(time.Second)
		host.keepalive()
		seq++
		res, _ := host.remove(seq, m, true)
		return res
	}
	first, second := join("10.9.0.1"), join("10.9.0.1")
	if res := ban(first); res != hostBanShared {
		t.Fatal(res)
	}
	for i := range maxBans - 2 {
		if res := ban(join(fmt.Sprintf("10.1.%d.1", i))); res != hostDone {
			t.Fatal(i, res)
		}
	}
	two := join("10.2.0.1")
	th.moveTo(two, ap("10.3.0.1", 1))
	if res := ban(two); res != hostBanFull {
		t.Fatal("two where there is room for one:", res)
	}
	if r, _ := th.tryJoin(ap("10.2.0.1", 2), code); r != 0 {
		t.Fatal("half a ban:", r)
	}
	if res := ban(join("10.4.0.1")); res != hostDone {
		t.Fatal("the last place:", res)
	}
	if res := ban(second); res != hostDone {
		t.Fatal("already on a full list:", res)
	}
}

// HOST frames are the member's frames like any other.
func TestHostFramesCountAgainstTheMembersLimits(t *testing.T) {
	_, host := hostHub(t, func(c *Config) { c.ClientPPS, c.ClientPPSBurst = 1, 5 })
	answered := 0
	for seq := 1; seq <= 12; seq++ {
		if res, _ := host.host(uint16(seq), hostClearBans); res == hostDone {
			answered++
		}
	}
	if answered != 5 {
		t.Fatalf("%d answered", answered)
	}
}

func TestSixtyFourBans(t *testing.T) {
	th, host := hostHub(t, nil)
	for i := 0; i <= maxBans; i++ {
		th.clock.Advance(time.Second)
		host.keepalive()
		m := th.mustJoin(ap(fmt.Sprintf("10.1.%d.1", i), 1), uint64(100+i), host.room.code)
		res, sent := host.remove(uint16(i+1), m, true)
		want := hostDone
		if i == maxBans {
			want = hostBanFull
		}
		if res != want || len(errorsTo(t, sent, m)) != 1 {
			t.Fatalf("ban %d: result %d", i, res)
		}
	}
	// The first is still banned, the refused one is not.
	if r, _ := th.tryJoin(ap("10.1.0.1", 2), host.room.code); r != ErrBanned {
		t.Fatalf("the first: %d", r)
	}
	if r, _ := th.tryJoin(ap(fmt.Sprintf("10.1.%d.1", maxBans), 2), host.room.code); r != 0 {
		t.Fatalf("the one over: %d", r)
	}
}

func TestClosingTheRoom(t *testing.T) {
	th, host := hostHub(t, func(c *Config) { c.Rooms = true })
	code := host.room.code
	a := th.mustJoin(ap("192.0.2.2", 1), 2, code)
	b := th.mustJoin(ap("192.0.2.3", 1), 3, code)
	th.feed(host.addr, host.udpFrame(TypeListing, listingBody(1, listListed, 4, "g")))
	if got := th.listed(""); len(got) != 1 {
		t.Fatalf("not listed: %v", got)
	}
	res, sent := host.host(1, hostClose)
	if res != hostDone {
		t.Fatal(res)
	}
	for _, m := range []*vclient{a, b} {
		if got := errorsTo(t, sent, m); len(got) != 1 || got[0] != ErrClosed {
			t.Fatalf("got % x", got)
		}
	}
	if got := th.listed(""); len(got) != 0 {
		t.Fatalf("still listed: %v", got)
	}
	// Also when the client, which knows nothing of it, lists again.
	th.feed(host.addr, host.udpFrame(TypeListing, listingBody(2, listListed, 4, "g")))
	if got := th.listed(""); len(got) != 0 || th.h.snapshot().RoomsListed != 0 {
		t.Fatalf("listed again: %v", got)
	}
	if r, _ := th.tryJoin(ap("192.0.2.4", 1), code); r != ErrLocked {
		t.Fatalf("a joiner: %d", r)
	}
	if st := th.h.snapshot(); st.Sessions != 1 || st.Rooms != 1 || st.MembersRemoved != 2 || st.JoinsRefusedLocked != 1 {
		t.Fatalf("stats %+v", st)
	}
}

// Banned comes before locked, locked before full; a join that had succeeded is
// answered again.
func TestOrderOfChecks(t *testing.T) {
	th, host := hostHub(t, func(c *Config) { c.MaxMembers = 2 })
	code := host.room.code
	a := th.mustJoin(ap("192.0.2.2", 1), 2, code)
	host.remove(1, a, true)
	b := th.mustJoin(ap("192.0.2.3", 1), 3, code)
	if r, _ := th.tryJoin(ap("192.0.2.2", 2), code); r != ErrBanned {
		t.Fatalf("banned and full: %d", r)
	}
	if r, _ := th.tryJoin(ap("192.0.2.4", 1), code); r != ErrRoomFull {
		t.Fatalf("full: %d", r)
	}
	host.host(2, hostLock, 1)
	if r, _ := th.tryJoin(ap("192.0.2.4", 1), code); r != ErrLocked {
		t.Fatalf("locked and full: %d", r)
	}
	if r, _ := th.tryJoin(ap("192.0.2.2", 2), code); r != ErrBanned {
		t.Fatalf("banned, locked and full: %d", r)
	}
	th.drain()
	th.hsFeed(b.addr, handshakeFrame(3, code, MinUDPHandshake))
	pk := th.take(b.addr)
	if len(pk) != 1 || parseRoom(t, pk[0]).token != b.room.token {
		t.Fatalf("a repeat of a join that had succeeded: % x", pk)
	}
}

func TestHostFramesAreLimited(t *testing.T) {
	th, host, _, _ := room3(t)
	answered := 0
	for seq := 1; seq <= 40; seq++ {
		if res, _ := host.host(uint16(seq), hostClearBans); res == hostDone {
			answered++
		}
	}
	if answered != hostBurst {
		t.Fatalf("%d answered at once", answered)
	}
	th.clock.Advance(time.Second)
	answered = 0
	for seq := 41; seq <= 80; seq++ {
		if res, _ := host.host(uint16(seq), hostClearBans); res == hostDone {
			answered++
		}
	}
	if answered != hostPerSec {
		t.Fatalf("%d answered a second later", answered)
	}
}

// ---- over real connections

type anyClient interface {
	member
	framer
}

type conn struct {
	anyClient
	code  string
	nonce [NonceLen]byte
	token []byte // UDP
}

func (e *env) connect(t *testing.T, kind, code string) conn {
	t.Helper()
	switch kind {
	case "udp":
		c := dialUDP(t, e.udp)
		c.handshake(code)
		return conn{c, c.room.code, c.room.nonce, c.room.token[:]}
	case "ws":
		c := dialWS(t, e.wsURL)
		c.handshake(code)
		return conn{c, c.room.code, c.room.nonce, nil}
	default:
		c := dialWT(t, e.wt, e.certHash)
		c.handshake(code)
		return conn{c, c.room.code, c.room.nonce, nil}
	}
}

func (c conn) hostFrame(seq uint16, op byte, args ...byte) {
	b := append([]byte{TypeHost}, c.token...)
	c.write(append(b, hostBody(seq, op, args...)...))
}

// next returns the next frame of type typ, skipping others; nil if none comes.
func (c conn) next(typ byte) []byte {
	deadline := time.Now().Add(waitLimit)
	for time.Now().Before(deadline) {
		b := c.read(time.Until(deadline))
		if b == nil {
			return nil
		}
		if b[0] == typ {
			return b
		}
	}
	return nil
}

var kinds = []string{"udp", "ws", "wt"}

func TestHostOpsOverEveryTransport(t *testing.T) {
	e := newEnvWT(t, nil)
	id := func(code string, octet byte) uint16 { return (&testHub{h: e.srv.hub}).idOf(code, octet) }
	for _, hk := range kinds {
		for _, vk := range kinds {
			t.Run(hk+"_removes_"+vk, func(t *testing.T) {
				host := e.connect(t, hk, "")
				victim := e.connect(t, vk, host.code)
				other := e.connect(t, vk, host.code)
				host.hostFrame(1, hostRemove, removeArgs(victim.octet(), id(host.code, victim.octet()), false)...)
				if b := host.next(TypeHostAck); len(b) != 4 || b[3] != hostDone {
					t.Fatalf("ack % x", b)
				}
				b := victim.next(TypeError)
				if b == nil || errReason(t, b) != ErrRemoved || string(b[2:2+NonceLen]) != string(victim.nonce[:]) {
					t.Fatalf("the removed member got % x", b)
				}
				send(other, host, 1, 1, "on we go")
				expectData(t, host, other, 1, 1, "on we go")
				host.hostFrame(2, hostClearBans)
				if b := host.next(TypeHostAck); len(b) != 4 || b[3] != hostDone {
					t.Fatalf("ack % x", b)
				}
				host.hostFrame(3, hostClose)
				if b := other.next(TypeError); b == nil || errReason(t, b) != ErrClosed {
					t.Fatalf("closed out: % x", b)
				}
				if b := host.next(TypeHostAck); len(b) != 4 || b[3] != hostDone {
					t.Fatalf("ack % x", b)
				}
			})
		}
	}
}

// A removed client that is behind with its reading, with a queue full of data,
// still gets the reason; then its connection ends.
func TestTheReasonArrivesBeforeTheEnd(t *testing.T) {
	e := newEnvWT(t, nil)
	id := func(code string, octet byte) uint16 { return (&testHub{h: e.srv.hub}).idOf(code, octet) }
	for _, vk := range []string{"ws", "wt"} {
		t.Run(vk, func(t *testing.T) {
			host := e.connect(t, "ws", "")
			victim := e.connect(t, vk, host.code)
			for range 100 {
				send(host, victim, 1, 1, string(make([]byte, 1000)))
			}
			host.hostFrame(1, hostRemove, removeArgs(victim.octet(), id(host.code, victim.octet()), false)...)
			if b := host.next(TypeHostAck); b == nil {
				t.Fatal("no ack")
			}
			time.Sleep(300 * time.Millisecond) // a page that polls slowly
			if b := victim.next(TypeError); b == nil || errReason(t, b) != ErrRemoved {
				t.Fatalf("got % x", b)
			}
		})
	}
}

// Whatever is queued when a member is expelled, the ERROR is what is written
// next. (With a plain select it would be the next one half the time.)
func TestTheReasonGoesAheadOfWhatIsQueued(t *testing.T) {
	th := newTestHub(t, nil)
	reason := encodeError(ErrRemoved, [NonceLen]byte{})
	data := []byte{TypeData, 0}
	t.Run("ws", func(t *testing.T) {
		conns := make(chan *websocket.Conn, 1)
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if c, err := (&websocket.Upgrader{}).Upgrade(w, r, nil); err == nil {
				conns <- c
			}
		}))
		defer srv.Close()
		for range 30 {
			client, _, err := websocket.DefaultDialer.Dial("ws"+strings.TrimPrefix(srv.URL, "http"), nil)
			if err != nil {
				t.Fatal(err)
			}
			c := &wsConn{hub: th.h, c: <-conns, out: make(chan []byte, 8), last: make(chan []byte, 1), done: make(chan struct{})}
			for range 8 {
				c.out <- data
			}
			c.last <- reason
			go c.writeLoop()
			_ = client.SetReadDeadline(time.Now().Add(waitLimit))
			_, got, err := client.ReadMessage()
			c.close()
			_ = client.Close()
			if err != nil || !bytes.Equal(got, reason) {
				t.Fatalf("first: % x %v", got, err)
			}
		}
	})
	t.Run("wt", func(t *testing.T) {
		for range 30 {
			st := &recordingStream{wrote: make(chan []byte, 16)}
			c := &wtConn{hub: th.h, stream: st, ctl: make(chan []byte, 8), last: make(chan []byte, 1), done: make(chan struct{})}
			for range 8 {
				c.ctl <- data
			}
			c.last <- reason
			go c.controlWriter()
			got := <-st.wrote
			close(c.done)
			if !bytes.Equal(got[2:], reason) { // after the length
				t.Fatalf("first: % x", got)
			}
		}
	})
}

type recordingStream struct {
	wtStream // (nothing else is called)
	wrote    chan []byte
}

func (s *recordingStream) Write(b []byte) (int, error) {
	s.wrote <- bytes.Clone(b)
	return len(b), nil
}
func (s *recordingStream) SetWriteDeadline(time.Time) error { return nil }

// A client that takes no notice of the ERROR is cut off.
func TestARemovedClientIsCutOff(t *testing.T) {
	e := newEnvWT(t, nil)
	id := func(code string, octet byte) uint16 { return (&testHub{h: e.srv.hub}).idOf(code, octet) }
	conns := func() int {
		e.srv.hub.mu.RLock()
		defer e.srv.hub.mu.RUnlock()
		return len(e.srv.hub.conns)
	}
	for _, vk := range []string{"ws", "wt"} {
		t.Run(vk, func(t *testing.T) {
			host := e.connect(t, "ws", "")
			before := conns()
			victim := e.connect(t, vk, host.code)
			start := time.Now()
			host.hostFrame(1, hostRemove, removeArgs(victim.octet(), id(host.code, victim.octet()), false)...)
			waitFor(t, "the connection to end", func() bool { return conns() == before })
			if d := time.Since(start); d < removeLinger/2 || d > 3*removeLinger {
				t.Fatalf("after %v", d)
			}
		})
	}
}

// Shutting the relay down with removals on their way leaves no timer behind.
func TestCutOffEndsWithTheConnection(t *testing.T) {
	done, closed := make(chan struct{}), make(chan struct{}, 1)
	returned := make(chan struct{})
	go func() {
		cutOff(newHub(Config{Now: time.Now}), done, func() { closed <- struct{}{} })
		close(returned)
	}()
	close(done)
	select {
	case <-returned:
	case <-time.After(removeLinger / 2):
		t.Fatal("still waiting")
	}
	if len(closed) != 0 {
		t.Fatal("closed a closed connection")
	}
}

// Removals, joins and data at once (for the race detector).
func TestRemovalsJoinsAndDataAtOnce(t *testing.T) {
	th, host := hostHub(t, func(c *Config) { c.MaxMembers = 8 })
	code := host.room.code
	var members [6]*vclient
	for i := range members {
		members[i] = th.mustJoin(ap(fmt.Sprintf("192.0.2.%d", i+2), 1), uint64(i+2), code)
	}
	var wg sync.WaitGroup
	stop := make(chan struct{})
	for _, m := range members {
		wg.Add(1)
		go func(m *vclient) {
			defer wg.Done()
			var scratch []byte
			for i := 0; ; i++ {
				select {
				case <-stop:
					return
				default:
				}
				th.h.HandleUDP(m.dataFrame(1, 1, 1, []byte("x")), m.addr, &scratch)
				if i%100 == 0 {
					th.h.HandleUDP(handshakeFrame(uint64(i)<<8|uint64(m.addr.Addr().As4()[3]), code, MinUDPHandshake), m.addr, &scratch)
				}
			}
		}(m)
	}
	var scratch []byte
	for seq := 1; seq <= 300; seq++ {
		th.clock.Advance(200 * time.Millisecond)
		octet := byte(2 + seq%6)
		op := hostBody(uint16(seq), hostRemove, removeArgs(octet, th.idOf(code, octet), seq%7 == 0)...)
		if seq%50 == 0 {
			op = hostBody(uint16(seq), hostClearBans)
		}
		th.h.HandleUDP(host.udpFrame(TypeHost, op), host.addr, &scratch)
		th.drain()
	}
	close(stop)
	wg.Wait()
	if st := th.h.snapshot(); st.Panics != 0 || st.MembersRemoved == 0 {
		t.Fatalf("stats %+v", st)
	}
}
