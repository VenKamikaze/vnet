// SPDX-License-Identifier: MIT

package relay

// Lock and password (doco/21-host-controls.md).

import (
	"bytes"
	"encoding/json"
	"fmt"
	"net/netip"
	"strings"
	"testing"
	"time"
)

func pwBytes(pw string) []byte { return append([]byte{byte(len(pw))}, pw...) }

// joinFrame is JOIN_ROOM with a password: after the cookie over UDP, after the
// code on a connection.
func joinFrame(nonce uint64, code, pw string, udp bool) []byte {
	if udp {
		b := handshakeFrame(nonce, code, MinUDPHandshake)
		if pw != "" {
			copy(b[joinLen+CookieLen:], pwBytes(pw))
		}
		return b
	}
	b := handshakeFrame(nonce, code, 0)
	if pw != "" {
		b = append(b, pwBytes(pw)...)
	}
	return b
}

// joinPw is tryJoin with a nonce and a password.
func (th *testHub) joinPw(addr netip.AddrPort, nonce uint64, code, pw string) (byte, *vclient) {
	th.t.Helper()
	th.drain()
	th.hsFeed(addr, joinFrame(nonce, code, pw, true))
	pk := th.take(addr)
	if len(pk) != 1 {
		th.t.Fatalf("JOIN: %d replies", len(pk))
	}
	if pk[0][0] == TypeError {
		return errReason(th.t, pk[0]), nil
	}
	return 0, &vclient{th: th, addr: addr, room: parseRoom(th.t, pk[0])}
}

// door is a room with a host who gives its operations numbers, and joiners from
// wherever they are asked to come.
type door struct {
	th    *testHub
	host  *vclient
	code  string
	seq   uint16
	nonce uint64
}

func newDoor(t *testing.T, mod func(*Config)) *door {
	t.Helper()
	th, host := hostHub(t, mod)
	return &door{th: th, host: host, code: host.room.code, nonce: 100}
}

func (d *door) op(op byte, args ...byte) int {
	d.th.t.Helper()
	d.th.clock.Advance(100 * time.Millisecond)
	d.seq++
	res, _ := d.host.host(d.seq, op, args...)
	return res
}

func (d *door) set(pw string) {
	d.th.t.Helper()
	if res := d.op(hostPassword, pwBytes(pw)...); res != hostDone {
		d.th.t.Fatal("password:", res)
	}
}

func (d *door) try(from, pw string) byte {
	d.th.t.Helper()
	d.nonce++
	r, c := d.th.joinPw(ap(from, uint16(d.nonce)), d.nonce, d.code, pw)
	if c != nil { // out again: the room is not to fill up
		d.th.feed(c.addr, c.udpFrame(TypeLeave, nil))
	}
	return r
}

func TestLockingARoom(t *testing.T) {
	d := newDoor(t, func(c *Config) { c.Rooms = true })
	a := d.th.mustJoin(ap("192.0.2.2", 1), 2, d.code)
	gone := d.th.mustJoin(ap("192.0.2.3", 1), 3, d.code)
	d.host.remove(50, gone, false)
	d.seq = 50
	if res := d.op(hostLock, 1); res != hostDone {
		t.Fatal(res)
	}
	if r := d.try("192.0.2.4", ""); r != ErrLocked {
		t.Fatal("locked:", r)
	}
	// Nobody is put out, and a join that had succeeded is answered again.
	send := a.dataFrame(1, 5, 5, []byte("still here"))
	d.th.drain()
	d.th.feed(a.addr, send)
	if got := d.th.take(d.host.addr); len(got) != 1 {
		t.Fatal("the member was put out")
	}
	d.th.hsFeed(a.addr, handshakeFrame(2, d.code, MinUDPHandshake))
	if pk := d.th.take(a.addr); len(pk) != 1 || parseRoom(t, pk[0]).token != a.room.token {
		t.Fatalf("a repeat of a join that had succeeded: % x", pk)
	}
	if res := d.op(hostLock, 0); res != hostDone {
		t.Fatal(res)
	}
	if r := d.try("192.0.2.3", ""); r != 0 {
		t.Fatal("removed, not banned, and the room is open:", r)
	}
	if st := d.th.h.snapshot(); st.JoinsRefusedLocked != 1 {
		t.Fatalf("stats %+v", st)
	}
}

func TestAClosedRoomIsNotUnlocked(t *testing.T) {
	d := newDoor(t, func(c *Config) { c.Rooms = true })
	d.th.feed(d.host.addr, d.host.udpFrame(TypeListing, listingBody(1, listListed, 4, "g")))
	if res := d.op(hostClose); res != hostDone {
		t.Fatal(res)
	}
	if res := d.op(hostLock, 0); res != hostBad {
		t.Fatal("unlock:", res)
	}
	if res := d.op(hostLock, 1); res != hostDone {
		t.Fatal("lock:", res)
	}
	if res := d.op(hostLock, 0); res != hostBad {
		t.Fatal("unlock:", res)
	}
	if r := d.try("192.0.2.4", ""); r != ErrLocked {
		t.Fatal("open after all:", r)
	}
	d.th.feed(d.host.addr, d.host.udpFrame(TypeListing, listingBody(2, listListed, 4, "g")))
	if got := d.th.listed(""); len(got) != 0 || d.th.h.snapshot().RoomsListed != 0 {
		t.Fatalf("back on the page: %v", got)
	}
}

func TestARoomPassword(t *testing.T) {
	d := newDoor(t, nil)
	d.set("open sesame")
	for _, pw := range []string{"", "open sesam", "open sesame!", "Open sesame", "x"} {
		if r := d.try("192.0.2.2", pw); r != ErrPassword {
			t.Errorf("%q: %d", pw, r)
		}
	}
	if r := d.try("192.0.2.2", "open sesame"); r != 0 {
		t.Fatal("the right one:", r)
	}
	long := strings.Repeat("\xc3\xa4", 12) // 24 bytes: bytes, not letters
	d.set(long)
	if r := d.try("192.0.2.3", "open sesame"); r != ErrPassword {
		t.Fatal("the former one:", r)
	}
	if r := d.try("192.0.2.3", long[:23]); r != ErrPassword {
		t.Fatal("23 of 24:", r)
	}
	if r := d.try("192.0.2.3", long); r != 0 {
		t.Fatal("24 bytes:", r)
	}
	d.set("")
	for _, pw := range []string{"", "anything"} {
		if r := d.try("192.0.2.4", pw); r != 0 {
			t.Errorf("no password any more, %q: %d", pw, r)
		}
	}
	if st := d.th.h.snapshot(); st.JoinsRefusedPassword != 7 || st.JoinsRefusedLocked != 0 {
		t.Fatalf("stats %+v", st)
	}
}

// Banned and locked come first: neither learns anything of the password, and a
// guess at a locked door is not counted. A full room comes after it.
func TestTheOrderOfLockAndPassword(t *testing.T) {
	d := newDoor(t, func(c *Config) { c.MaxMembers = 2 })
	out := d.th.mustJoin(ap("192.0.2.2", 1), 2, d.code)
	d.host.remove(1, out, true)
	d.seq = 1
	d.set("pw")
	for _, pw := range []string{"", "no", "pw"} {
		if r := d.try("192.0.2.2", pw); r != ErrBanned {
			t.Errorf("banned, %q: %d", pw, r)
		}
	}
	d.op(hostLock, 1)
	for i := range 20 {
		if r := d.try("192.0.2.3", fmt.Sprint(i)); r != ErrLocked {
			t.Fatal("locked:", r)
		}
	}
	d.op(hostLock, 0)
	if r := d.try("192.0.2.3", "pw"); r != 0 {
		t.Fatal("the guesses at a locked door counted:", r)
	}
	if _, c := d.th.joinPw(ap("192.0.2.4", 1), 900, d.code, "pw"); c == nil {
		t.Fatal("no way in")
	}
	if r := d.try("192.0.2.5", "no"); r != ErrPassword {
		t.Fatal("full, wrong password:", r)
	}
	if r := d.try("192.0.2.5", "pw"); r != ErrRoomFull {
		t.Fatal("full:", r)
	}
}

func TestWrongPasswordsAreLimited(t *testing.T) {
	d := newDoor(t, func(c *Config) { c.HandshakeBurst, c.HandshakePerSec = 1e9, 1e9 })
	d.set("right")
	// One that gives none is to be asked for it, not counted.
	for range 30 {
		if r := d.try("192.0.2.2", ""); r != ErrPassword {
			t.Fatal(r)
		}
	}
	for i := range 10 { // ten, as the design says
		if r := d.try("192.0.2.2", fmt.Sprint("wrong", i)); r != ErrPassword {
			t.Fatal(i, r)
		}
	}
	if r := d.try("192.0.2.2", "another"); r != ErrRate {
		t.Fatal("the eleventh:", r)
	}
	if r := d.try("192.0.2.2", "right"); r != ErrRate {
		t.Fatal("the right one, too late:", r)
	}
	if r := d.try("192.0.2.3", "right"); r != 0 {
		t.Fatal("another address is held up:", r)
	}
	d.th.clock.Advance(9 * time.Second)
	if r := d.try("192.0.2.2", "another"); r != ErrRate {
		t.Fatal("after 9 s:", r)
	}
	d.th.clock.Advance(1500 * time.Millisecond)
	if r := d.try("192.0.2.2", "another"); r != ErrPassword {
		t.Fatal("after 10 s:", r)
	}
	if r := d.try("192.0.2.2", "one more"); r != ErrRate {
		t.Fatal("only one:", r)
	}
	before := d.th.h.snapshot().JoinsRefusedPassword
	if r := d.try("192.0.2.2", "counted"); r != ErrRate || d.th.h.snapshot().JoinsRefusedPassword != before+1 {
		t.Fatal("RATE is a refusal for the password too:", r)
	}
	// Per room.
	other := newDoor(t, nil)
	other.set("right")
	d.th.clock.Advance(10 * time.Second)
	if r := d.try("192.0.2.2", "right"); r != 0 {
		t.Fatal(r)
	}
	// An IPv6 address counts with its /64.
	for i := range guessBurst {
		d.try(fmt.Sprintf("2001:db8:1:1::%x", i+1), fmt.Sprint("wrong", i))
	}
	if r := d.try("2001:db8:1:1::ff", "right"); r != ErrRate {
		t.Fatal("its neighbour:", r)
	}
	if r := d.try("2001:db8:1:2::1", "right"); r != 0 {
		t.Fatal("the next /64:", r)
	}
}

// The /64s of one /48 are one subscriber's: together they get four times what
// one address gets, however many there are.
func TestWrongPasswordsOfOnePrefix(t *testing.T) {
	d := newDoor(t, func(c *Config) { c.HandshakeBurst, c.HandshakePerSec = 1e9, 1e9 })
	d.set("right")
	// 1024 /64s, a guess every 58 ms for a minute.
	judged := 0
	for i := range 1024 {
		switch r := d.try(fmt.Sprintf("2001:db8:1:%x::1", i), fmt.Sprint("wrong", i)); r {
		case ErrPassword:
			judged++
		case ErrRate:
		default:
			t.Fatal(r)
		}
		d.th.clock.Advance(58 * time.Millisecond)
	}
	if judged < 40+22 || judged > 40+25 { // 40, then 0.4 a second
		t.Fatal("judged:", judged)
	}
	if r := d.try("2001:db8:1:9999::1", "right"); r != ErrRate {
		t.Fatal("the right one from the used up /48:", r)
	}
	// Another /48 and an IPv4 address are not held up.
	for _, from := range []string{"2001:db8:2::1", "192.0.2.9"} {
		if r := d.try(from, "right"); r != 0 {
			t.Fatal(from, r)
		}
	}
	d.th.h.mu.RLock()
	rm := d.th.h.rooms[d.code]
	addrs, nets := len(rm.guessers[0]), len(rm.guessers[1])
	d.th.h.mu.RUnlock()
	if addrs > judged || nets != 1 {
		t.Fatal("kept:", addrs, nets)
	}
}

// The factor is the relay's, and the /48s have a table of their own: however
// many addresses there are, they do not push a /48 out.
func TestTheTableOfPrefixes(t *testing.T) {
	d := newDoor(t, func(c *Config) {
		c.HandshakeBurst, c.HandshakePerSec = 1e9, 1e9
		c.PrefixFactor = 2
	})
	d.set("right")
	for i := range 20 {
		if r := d.try(fmt.Sprintf("2001:db8:1:%x::1", i), fmt.Sprint("wrong", i)); r != ErrPassword {
			t.Fatal(i, r)
		}
	}
	for i := range 2 * maxGuessers {
		d.try(fmt.Sprintf("10.1.%d.%d", i/250, i%250+1), "wrong")
	}
	if r := d.try("2001:db8:1:ff::1", "right"); r != ErrRate {
		t.Fatal("the /48 is forgotten:", r)
	}
	// The /48s are bounded too.
	for i := range 2 * maxGuessers {
		d.try(fmt.Sprintf("2001:%x::1", i+0x1000), "wrong")
	}
	d.th.h.mu.RLock()
	defer d.th.h.mu.RUnlock()
	rm := d.th.h.rooms[d.code]
	if a, n := len(rm.guessers[0]), len(rm.guessers[1]); a != maxGuessers || n != maxGuessers {
		t.Fatal("kept:", a, n)
	}
}

// The same guess again is the same try: a UDP client repeats its request when
// the answer is lost, and one with a fallback tries again over it.
func TestARepeatedGuessCountsOnce(t *testing.T) {
	d := newDoor(t, nil)
	d.set("right")
	for i := range 30 {
		nonce := uint64(7)
		if i%2 == 1 {
			nonce = uint64(100 + i) // another request, as after a fallback
		}
		if r, _ := d.th.joinPw(ap("192.0.2.2", 5), nonce, d.code, "wrong"); r != ErrPassword {
			t.Fatal(i, r)
		}
		d.th.clock.Advance(time.Second)
	}
	if r := d.try("192.0.2.2", "right"); r != 0 {
		t.Fatal(r)
	}
	// Unless it has become right.
	d.set("wrong")
	if r := d.try("192.0.2.2", "wrong"); r != 0 {
		t.Fatal("the password now:", r)
	}
}

func TestTheGuessersOfARoomAreBounded(t *testing.T) {
	d := newDoor(t, func(c *Config) { c.HandshakeBurst, c.HandshakePerSec = 1e9, 1e9 })
	d.set("right")
	for i := range guessBurst + 1 {
		d.try("10.9.9.9", fmt.Sprint("wrong", i))
	}
	for i := range 3 * maxGuessers {
		d.try(fmt.Sprintf("10.1.%d.%d", i/250, i%250+1), "wrong")
	}
	d.th.h.mu.RLock()
	n := len(d.th.h.rooms[d.code].guessers[0])
	d.th.h.mu.RUnlock()
	if n != maxGuessers {
		t.Fatalf("%d kept", n)
	}
	// The one that tried most is not the one that is forgotten.
	if r := d.try("10.9.9.9", "right"); r != ErrRate {
		t.Fatal("forgotten:", r)
	}
	if r := d.try("10.8.8.8", "right"); r != 0 {
		t.Fatal("a newcomer with the right one:", r)
	}
}

func TestThePasswordOverEveryTransport(t *testing.T) {
	const long = "swordfish swordfish 24ch"
	e := newEnvWT(t, nil)
	for _, hk := range kinds {
		t.Run(hk, func(t *testing.T) {
			host := e.connect(t, hk, "")
			ask := func(seq uint16, op byte, args ...byte) {
				host.hostFrame(seq, op, args...)
				if b := host.next(TypeHostAck); len(b) != 4 || b[3] != hostDone {
					t.Fatalf("ack % x", b)
				}
			}
			ask(1, hostPassword, pwBytes(long)...)
			for _, vk := range []string{"ws", "wt"} {
				for i, c := range []struct {
					pw     string
					reason byte
				}{{"", ErrPassword}, {long[:23] + "!", ErrPassword}, {long, 0}} {
					var cl member
					if vk == "ws" {
						cl = dialWS(t, e.wsURL)
					} else {
						cl = dialWT(t, e.wt, e.certHash)
					}
					cl.write(joinFrame(uint64(i+1)<<32+nonceCounter.Add(1), host.code, c.pw, false))
					b := cl.read(waitLimit)
					if c.reason == 0 && (len(b) != roomLen || b[0] != TypeRoom) ||
						c.reason != 0 && (len(b) != errorLen || errReason(t, b) != c.reason) {
						t.Fatalf("%s %q: % x", vk, c.pw, b)
					}
				}
			}
			ask(2, hostLock, 1)
			cl := dialWS(t, e.wsURL)
			cl.write(joinFrame(nonceCounter.Add(1), host.code, long, false))
			if b := cl.read(waitLimit); errReason(t, b) != ErrLocked {
				t.Fatalf("% x", b)
			}
		})
	}
}

// The password is read from where each transport puts it, and from nowhere else.
func TestThePasswordField(t *testing.T) {
	for _, c := range []struct {
		field []byte
		want  string
	}{
		{nil, ""}, {[]byte{0}, ""}, {[]byte{2, 'a', 'b'}, "ab"}, {[]byte{2, 'a', 'b', 'c'}, "ab"},
		{[]byte{2, 'a'}, ""}, {append([]byte{25}, make([]byte, 25)...), ""},
	} {
		p := parsePassword(c.field)
		if got := string(p[1 : 1+int(p[0])]); got != c.want {
			t.Errorf("% x: %q", c.field, got)
		}
	}
	// What arrived is wiped once it has been read.
	d := newDoor(t, nil)
	d.set("topsecret")
	from := ap("192.0.2.2", 1)
	frame := joinFrame(5, d.code, "topsecret", true)
	d.th.drain()
	d.th.feed(from, frame)
	retry := d.th.take(from)
	copy(frame[joinLen:], retry[0][2+NonceLen:])
	d.th.feed(from, frame)
	if pk := d.th.take(from); len(pk) != 1 || pk[0][0] != TypeRoom {
		t.Fatalf("% x", pk)
	}
	if bytes.Contains(frame, []byte("topsecret")) {
		t.Fatal("left in the buffer")
	}
	// The same on a stream transport's message.
	msg := joinFrame(6, d.code, "topsecret", false)
	c := &noConn{}
	if !d.th.h.connHandshake(c, msg, d.th.clock.Now()) || len(c.out) != 1 || c.out[0][0] != TypeRoom {
		t.Fatalf("% x", c.out)
	}
	if bytes.Contains(msg, []byte("topsecret")) {
		t.Fatal("left in the message")
	}
	op := d.host.udpFrame(TypeHost, hostBody(40, hostPassword, pwBytes("anothersecret")...))
	d.th.feed(d.host.addr, op)
	if bytes.Contains(op, []byte("anothersecret")) {
		t.Fatal("left in the buffer")
	}
}

// noConn is a stream client that only keeps what it is sent.
type noConn struct {
	connState
	sess *session
	out  [][]byte
}

func (c *noConn) kind() connKind        { return kindWS }
func (c *noConn) clientIP() netip.Addr  { return netip.MustParseAddr("192.0.2.77") }
func (c *noConn) acceptedAt() time.Time { return time.Time{} }
func (c *noConn) getSession() *session  { return c.sess }
func (c *noConn) enqueue(b []byte)      { c.out = append(c.out, b) }
func (c *noConn) reject(byte)           {}
func (c *noConn) expel([]byte)          {}
func (c *noConn) close()                {}
func (c *noConn) transportLive() bool   { return false }
func (c *noConn) swapSession(s *session) *session {
	old := c.sess
	c.sess = s
	return old
}

func TestThePageSaysLockedAndPassword(t *testing.T) {
	var log strings.Builder
	d := newDoor(t, func(c *Config) {
		withRooms("https://a.example")(c)
		c.Logf = func(f string, a ...any) { fmt.Fprintf(&log, f+"\n", a...) }
	})
	const secret = "hunter2hunter2"
	d.th.feed(d.host.addr, d.host.udpFrame(TypeListing, listingBody(1, listListed|listHasLink, 4, "g")))
	d.th.feed(d.host.addr, d.host.udpFrame(TypeRoomLink, partBody(1, "https://a.example/?j={code}")))
	shows := func(locked, password bool) {
		t.Helper()
		got := d.th.listed("")
		_, raw := d.th.page("/rooms.json")
		_, page := d.th.page("/rooms")
		if len(got) != 1 || got[0].Locked != locked || got[0].Password != password {
			t.Fatalf("%v %v: %+v", locked, password, got)
		}
		// Both are always there, as booleans.
		var v struct{ Rooms []map[string]any }
		if err := json.Unmarshal([]byte(raw), &v); err != nil || v.Rooms[0]["locked"] != locked || v.Rooms[0]["password"] != password {
			t.Fatalf("%s", raw)
		}
		if (got[0].JoinURL != "") == locked || strings.Contains(page, ">Join</a>") == locked {
			t.Fatalf("locked %v, link %q: %s", locked, got[0].JoinURL, page)
		}
		if strings.Contains(page, ">Locked<") != locked || strings.Contains(page, ">Password<") != password {
			t.Fatalf("locked %v, password %v: %s", locked, password, page)
		}
		if d.th.h.snapshot().RoomsListed != 1 {
			t.Fatal("not counted as listed")
		}
		if strings.Contains(raw+page+log.String(), secret) {
			t.Fatal("the password shows")
		}
	}
	shows(false, false)
	d.set(secret)
	shows(false, true)
	d.try("192.0.2.2", "wrong")
	d.try("192.0.2.2", secret)
	d.op(hostLock, 1)
	shows(true, true)
	d.set("")
	shows(true, false)
	d.op(hostLock, 0)
	shows(false, false)
	stats, err := json.Marshal(d.th.h.snapshot())
	if err != nil || strings.Contains(string(stats), secret) {
		t.Fatalf("%s %v", stats, err)
	}
	if !strings.Contains(string(stats), `"joins_refused_password":1`) {
		t.Fatalf("%s", stats)
	}
}
