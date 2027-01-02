// SPDX-License-Identifier: MIT

package relay

import (
	"context"
	"crypto/tls"
	"encoding/binary"
	"fmt"
	"net"
	"net/http/httptest"
	"slices"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/webtransport-go"
)

// Who is in the room (doco/19-member-notices.md).

// entry is one entry of a MEMBERS list.
type entry struct {
	octet, how byte
	id         uint16
}

// parseMembers checks a MEMBERS frame's shape and returns its revision and
// entries.
func parseMembers(t testing.TB, b []byte) (uint16, []entry) {
	t.Helper()
	if len(b) < 5 || b[0] != TypeMembers {
		t.Fatalf("not a MEMBERS frame: % x", b)
	}
	n := int(binary.BigEndian.Uint16(b[3:]))
	if len(b) != 5+4*n {
		t.Fatalf("MEMBERS of %d bytes with n = %d", len(b), n)
	}
	var out []entry
	for p := b[5:]; len(p) > 0; p = p[4:] {
		out = append(out, entry{p[0], p[1], binary.BigEndian.Uint16(p[2:])})
	}
	return binary.BigEndian.Uint16(b[1:]), out
}

// entries formats a list as "1#1 2#2 | 3#3:closed": octet#id, then departures.
func entries(es []entry) string {
	var here, gone []string
	for _, e := range es {
		s := fmt.Sprintf("%d#%d", e.octet, e.id)
		if e.how == memberHere {
			here = append(here, s)
		} else {
			gone = append(gone, s+":"+[]string{"", "bye", "closed", "timeout", "removed"}[e.how])
		}
	}
	s := strings.Join(here, " ")
	if len(gone) > 0 {
		s += " | " + strings.Join(gone, " ")
	}
	return s
}

func queryBody(rev uint16) []byte { return []byte{byte(rev >> 8), byte(rev)} }

func (c *vclient) ask(rev uint16) {
	c.th.feed(c.addr, c.udpFrame(TypeMembersQuery, queryBody(rev)))
}

// lists returns the MEMBERS frames among what has been sent to c since the
// last call, and drops the rest of what was sent.
func lists(t testing.TB, sent []sentPacket, c *vclient) [][]byte {
	t.Helper()
	var out [][]byte
	for _, p := range sent {
		if p.to == c.addr && p.b[0] == TypeMembers {
			out = append(out, p.b)
		}
	}
	return out
}

// one asserts that exactly one list went to c and returns it.
func one(t testing.TB, sent []sentPacket, c *vclient) (uint16, string) {
	t.Helper()
	l := lists(t, sent, c)
	if len(l) != 1 {
		t.Fatalf("want one list, got %d", len(l))
	}
	rev, es := parseMembers(t, l[0])
	return rev, entries(es)
}

// joinRoundDone waits until the round for the last join has been dealt with. It
// comes after the ROOM reply, on the connection's own goroutine, so a WebSocket
// or WebTransport member can be in the room before it.
func (th *testHub) joinRoundDone(code string) {
	th.t.Helper()
	waitFor(th.t, "the round after a join", func() bool {
		th.h.mu.Lock()
		defer th.h.mu.Unlock()
		for _, rm := range th.h.rooms {
			if rm.code == code {
				return !rm.list.due
			}
		}
		return false
	})
}

// subscribe sends c's first query and acknowledges the answer.
func (c *vclient) subscribe() (uint16, string) {
	c.th.t.Helper()
	c.th.drain()
	c.ask(0)
	rev, s := one(c.th.t, c.th.drain(), c)
	c.ask(rev)
	if n := len(lists(c.th.t, c.th.drain(), c)); n != 0 {
		c.th.t.Fatalf("an acknowledgement was answered with %d lists", n)
	}
	return rev, s
}

// room3 is a host and two guests, the host subscribed, the clock past the
// round of the guests' joins.
func room3(t *testing.T) (*testHub, *vclient, *vclient, *vclient) {
	t.Helper()
	th := newTestHub(t, nil)
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	a := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
	b := th.mustJoin(ap("192.0.2.3", 1), 3, host.room.code)
	if _, s := host.subscribe(); s != "1#1 2#2 3#3" {
		t.Fatalf("list: %s", s)
	}
	th.clock.Advance(time.Second)
	return th, host, a, b
}

func TestMembersListAndHowSomebodyWent(t *testing.T) {
	th, host, a, _ := room3(t)
	a.leave()
	if _, s := one(t, th.drain(), host); s != "1#1 3#3 | 2#2:bye" {
		t.Fatalf("after LEAVE: %s", s)
	}
	// b goes silent; the host does not.
	for i := 0; i < 16; i++ {
		th.clock.Advance(time.Second)
		host.keepalive()
		th.drain()
		th.h.Sweep()
		if l := lists(t, th.drain(), host); len(l) > 0 {
			if _, es := parseMembers(t, l[0]); entries(es) == "1#1 | 3#3:timeout 2#2:bye" {
				return
			}
		}
	}
	t.Fatal("no list with the member that timed out")
}

func TestMembersIdOfAReusedAddress(t *testing.T) {
	th, host, a, _ := room3(t)
	a.leave()
	th.clock.Advance(time.Second)
	th.drain()
	c := th.mustJoin(ap("192.0.2.4", 1), 4, host.room.code)
	if c.room.octet != 2 {
		t.Fatalf("the new member got .%d", c.room.octet)
	}
	th.drain()
	th.clock.Advance(time.Second)
	th.h.Sweep() // (the join's round was sent by hsFeed and dropped)
	if _, s := one(t, th.drain(), host); s != "1#1 2#4 3#3 | 2#2:bye" {
		t.Fatalf("%s", s)
	}
}

func TestMembersOnlyToThoseWhoAsked(t *testing.T) {
	th, _, a, b := room3(t)
	a.leave()
	for i := 0; i < 10; i++ {
		th.clock.Advance(time.Second)
		b.keepalive()
		th.h.Sweep()
		if n := len(lists(t, th.drain(), b)); n != 0 {
			t.Fatalf("%d lists to a member that did not ask", n)
		}
	}
}

func TestMembersOldRevisionInAQueryIsAnswered(t *testing.T) {
	th, host, _, _ := room3(t)
	th.drain()
	host.ask(0)
	rev, _ := one(t, th.drain(), host)
	host.ask(rev - 1)
	one(t, th.drain(), host)
	host.ask(rev)
	if n := len(th.drain()); n != 0 {
		t.Fatalf("an acknowledgement drew %d frames", n)
	}
}

// Only the latest eight departures are kept, newest first.
func TestMembersEightDeparturesNewestFirst(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.MaxMembers = 16 })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	var guests []*vclient
	for i := 0; i < 11; i++ {
		guests = append(guests, th.mustJoin(ap("192.0.2.2", uint16(10+i)), uint64(2+i), host.room.code))
	}
	for _, g := range guests[:10] {
		g.leave()
	}
	th.drain()
	host.ask(0)
	_, s := one(t, th.drain(), host)
	want := "1#1 12#12 | 11#11:bye 10#10:bye 9#9:bye 8#8:bye 7#7:bye 6#6:bye 5#5:bye 4#4:bye"
	if s != want {
		t.Fatalf("got  %s\nwant %s", s, want)
	}
}

func TestMembersOneRoundASecondUnderAStormOfJoins(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.MaxMembers = 100 })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	rev, _ := host.subscribe()
	th.clock.Advance(time.Second)
	var at []int // lists per 100 ms step
	total := 0
	for i := 0; i < 40; i++ { // 4 s, a join every 100 ms
		th.clock.Advance(100 * time.Millisecond)
		src := ap("192.0.2.2", uint16(100+i))
		th.drain()
		th.hsFeed(src, handshakeFrame(uint64(100+i), host.room.code, MinUDPHandshake))
		if i%10 == 9 {
			th.h.Sweep()
		}
		l := lists(t, th.drain(), host)
		at = append(at, len(l))
		total += len(l)
		if len(l) > 0 {
			r, _ := parseMembers(t, l[len(l)-1])
			host.ask(r)
			rev = r
		}
	}
	// One at once, then one with each of the four sweeps.
	if total != 5 || at[0] != 1 {
		t.Fatalf("%d rounds in 4 s: %v", total, at)
	}
	th.clock.Advance(time.Second)
	th.drain()
	th.h.Sweep()
	if n := len(lists(t, th.drain(), host)); n != 0 {
		t.Fatalf("a list when nothing was left to tell (rev %d)", rev)
	}
}

// The sweep repeats an unacknowledged list, five times at most per revision.
func TestMembersRepeatsUntilAcknowledged(t *testing.T) {
	th, host, a, b := room3(t)
	count := func(seconds int) (n int) {
		for i := 0; i < seconds; i++ {
			th.clock.Advance(time.Second)
			host.keepalive()
			b.keepalive()
			th.h.Sweep()
			n += len(lists(t, th.drain(), host))
		}
		return
	}
	a.leave()
	if n := len(lists(t, th.drain(), host)); n != 1 {
		t.Fatalf("the round: %d lists", n)
	}
	if n := count(12); n != membersRepeats || membersRepeats != 5 {
		t.Fatalf("%d repeats", n)
	}
	// After that only a query brings it: still, as often as it is asked.
	for i := 0; i < 2; i++ {
		host.ask(1)
		one(t, th.drain(), host)
	}
	if n := count(3); n != 0 {
		t.Fatalf("%d more repeats after a query", n)
	}
	// A new revision is repeated afresh, until it is acknowledged.
	b.leave()
	rev, _ := one(t, th.drain(), host)
	th.clock.Advance(time.Second)
	th.h.Sweep()
	one(t, th.drain(), host)
	host.ask(rev)
	if n := count(6); n != 0 {
		t.Fatalf("%d lists after the acknowledgement", n)
	}
}

// A sweep just after a round does not send it again.
func TestMembersNoRepeatRightAfterASend(t *testing.T) {
	th, host, a, _ := room3(t)
	a.leave()
	th.clock.Advance(100 * time.Millisecond)
	th.drain()
	th.h.Sweep()
	if n := len(lists(t, th.drain(), host)); n != 0 {
		t.Fatalf("%d lists 100 ms after the round", n)
	}
}

// The revision and the ids leave out 0 when they wrap.
func TestMembersRevisionAndIDSkipZero(t *testing.T) {
	th := newTestHub(t, nil)
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	rm := th.h.rooms[host.room.code]
	rm.list.rev, rm.list.lastID = 0xfffe, 0xfffe
	th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code) // rev ffff, id ffff
	c := th.mustJoin(ap("192.0.2.3", 1), 3, host.room.code)
	th.drain()
	host.ask(7)
	rev, s := one(t, th.drain(), host)
	if rev != 1 || s != "1#1 2#65535 3#1" {
		t.Fatalf("rev %d, %s", rev, s)
	}
	c.leave()
	th.clock.Advance(time.Second)
	th.drain()
	th.h.Sweep()
	if rev, _ := one(t, th.drain(), host); rev != 2 {
		t.Fatalf("rev %d", rev)
	}
}

func TestMembersOfAFullRoomFit(t *testing.T) {
	th := newTestHub(t, func(c *Config) {
		c.MaxMembers = 253
		c.HandshakePerSec, c.HandshakeBurst = 1e9, 1e9
		c.ReplyBurst, c.GlobalReplyBurst = 1e9, 1e9
	})
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	var last []*vclient
	for i := 0; i < 252; i++ {
		last = append(last, th.mustJoin(ap("192.0.2.2", uint16(100+i)), uint64(2+i), host.room.code))
	}
	for _, g := range last[244:] { // eight go, eight come
		g.leave()
	}
	for i := 0; i < 8; i++ {
		th.mustJoin(ap("192.0.2.3", uint16(100+i)), uint64(1000+i), host.room.code)
	}
	th.drain()
	host.ask(0)
	l := lists(t, th.drain(), host)
	if len(l) != 1 || len(l[0]) != 1049 || len(l[0]) > udpDataHdr+MaxPayload {
		t.Fatalf("%d lists, %d bytes", len(l), len(l[0]))
	}
	_, es := parseMembers(t, l[0])
	if len(es) != 261 || es[0].octet != 1 || es[252].octet != 253 || es[253].how != leftByLeave {
		t.Fatalf("%d entries", len(es))
	}
}

func TestMembersQueryWithoutASessionGetsNoList(t *testing.T) {
	th, host, a, _ := room3(t)
	// An unknown token.
	stranger := ap("203.0.113.9", 9)
	frame := host.udpFrame(TypeMembersQuery, queryBody(0))
	frame[1] ^= 0xff
	th.feed(stranger, frame)
	for _, p := range th.drain() {
		if p.to != stranger || p.b[0] != TypeError || len(p.b) > len(frame) {
			t.Fatalf("to %v: % x", p.to, p.b)
		}
	}
	// A member's token from another address: the list goes only to the
	// member's own, and the stranger gets no more than a challenge.
	th.clock.Advance(time.Minute)
	th.feed(stranger, host.udpFrame(TypeMembersQuery, queryBody(0)))
	sent := th.drain()
	one(t, sent, host)
	for _, p := range sent {
		if p.to == stranger && (p.b[0] != TypePathChallenge || len(p.b) != challengeLen) {
			t.Fatalf("to the stranger: % x", p.b)
		}
	}
	// Too short to hold a revision: nothing, and no subscription.
	th.feed(a.addr, a.udpFrame(TypeMembersQuery, []byte{0}))
	th.feed(a.addr, a.tokenFrame(TypeMembersQuery))
	if n := len(th.drain()); n != 0 || th.h.snapshot().Malformed != 2 {
		t.Fatalf("%d frames, %d malformed", n, th.h.snapshot().Malformed)
	}
	// A member that has left.
	a.leave()
	th.drain()
	a.ask(0)
	if n := len(lists(t, th.drain(), a)); n != 0 {
		t.Fatal("a list to a member that has left")
	}
}

func TestMembersQueriesCountAgainstTheMembersLimits(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.ClientPPS, c.ClientPPSBurst = 1, 3 })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	th.drain()
	for i := 0; i < 10; i++ {
		host.ask(0)
	}
	if n := len(lists(t, th.drain(), host)); n != 3 {
		t.Fatalf("%d answers", n)
	}
	st := th.h.snapshot()
	if st.RateLimited != 7 || st.MembersSent != 3 {
		t.Fatalf("rate_limited %d, members_sent %d", st.RateLimited, st.MembersSent)
	}
}

// ---------------------------------------------------- over real sockets

// listOf reads from m until a list that is want arrives; other frames pass.
func listOf(t *testing.T, m member, want string) uint16 {
	t.Helper()
	deadline := time.Now().Add(waitLimit)
	var seen []string
	for time.Now().Before(deadline) {
		b := m.read(time.Until(deadline))
		if b == nil {
			break
		}
		if b[0] != TypeMembers {
			continue
		}
		rev, es := parseMembers(t, b)
		if s := entries(es); s == want {
			return rev
		} else {
			seen = append(seen, s)
		}
	}
	t.Fatalf("no list %q; got %q", want, seen)
	return 0
}

func (c *udpC) queryFrame(rev uint16) []byte {
	return append(append([]byte{TypeMembersQuery}, c.room.token[:]...), queryBody(rev)...)
}

func plainQuery(rev uint16) []byte { return append([]byte{TypeMembersQuery}, queryBody(rev)...) }

// Every transport asks and is told, and every way of going has its reason.
func TestMembersOverEveryTransport(t *testing.T) {
	e := newEnvWT(t, nil)
	host := dialUDP(t, e.udp).create()
	code := host.room.code
	ws := dialWS(t, e.wsURL).join(code)
	wt := dialWT(t, e.wt, e.certHash).join(code)
	host.write(host.queryFrame(0))
	listOf(t, host, "1#1 2#2 3#3")
	ws.write(plainQuery(0))
	listOf(t, ws, "1#1 2#2 3#3")
	wt.write(plainQuery(0))
	listOf(t, wt, "1#1 2#2 3#3")

	// The clock is the test's: a second between the rounds, so that each
	// goes at once.
	step := func() { e.clock.Advance(time.Second) }

	step()
	a := dialWS(t, e.wsURL).join(code)
	listOf(t, host, "1#1 2#2 3#3 4#4")
	listOf(t, ws, "1#1 2#2 3#3 4#4")
	listOf(t, wt, "1#1 2#2 3#3 4#4")
	step()
	a.conn.Close() // a WebSocket that closes
	listOf(t, wt, "1#1 2#2 3#3 | 4#4:closed")

	step()
	b := dialWS(t, e.wsURL).join(code)
	listOf(t, wt, "1#1 2#2 3#3 4#5 | 4#4:closed")
	step()
	b.write([]byte{TypeLeave}) // LEAVE on a WebSocket
	listOf(t, wt, "1#1 2#2 3#3 | 4#5:bye 4#4:closed")

	step()
	c := dialWT(t, e.wt, e.certHash).join(code)
	listOf(t, wt, "1#1 2#2 3#3 4#6 | 4#5:bye 4#4:closed")
	step()
	_ = c.sess.CloseWithError(0, "") // a WebTransport session that closes
	listOf(t, wt, "1#1 2#2 3#3 | 4#6:closed 4#5:bye 4#4:closed")

	step()
	d := dialWT(t, e.wt, e.certHash).join(code)
	listOf(t, wt, "1#1 2#2 3#3 4#7 | 4#6:closed 4#5:bye 4#4:closed")
	step()
	d.write([]byte{TypeLeave}) // LEAVE on a WebTransport control stream
	listOf(t, ws, "1#1 2#2 3#3 | 4#7:bye 4#6:closed 4#5:bye 4#4:closed")

	step()
	u := dialUDP(t, e.udp).join(code)
	listOf(t, ws, "1#1 2#2 3#3 4#8 | 4#7:bye 4#6:closed 4#5:bye 4#4:closed")
	step()
	u.write(append([]byte{TypeLeave}, u.room.token[:]...))
	listOf(t, ws, "1#1 2#2 3#3 | 4#8:bye 4#7:bye 4#6:closed 4#5:bye 4#4:closed")

	// A WebSocket member whose frames and pongs stop: the sweeper's timeout.
	// (No pings in this environment, so the WebSocket times out by frames.)
	step()
	e.clock.Advance(16 * time.Second)
	host.write(append([]byte{TypeKeepalive}, host.room.token[:]...))
	if b := host.read(waitLimit); b == nil {
		t.Fatal("the host got nothing")
	}
	waitFor2(t, waitLimit, "the keepalive to count", func() bool {
		e.srv.hub.mu.RLock()
		defer e.srv.hub.mu.RUnlock()
		return e.srv.hub.byToken[host.room.token].seen().Equal(e.clock.Now())
	})
	e.srv.Sweep()
	listOf(t, host, "1#1 3#3 | 2#2:timeout 4#8:bye 4#7:bye 4#6:closed 4#5:bye 4#4:closed")
	if n := e.srv.Stats().MembersSent; n < 10 {
		t.Fatalf("members_sent %d", n)
	}
}

// A WebTransport member whose connection QUIC gives up on timed out: it did not
// close anything.
func TestMembersDeadWebTransportConnectionIsATimeout(t *testing.T) {
	e := newEnvWT(t, func(c *Config) {
		c.SessionTimeout = 3 * time.Second
		c.KeepaliveInterval = time.Second
		c.PingInterval = time.Second
	})
	host := dialUDP(t, e.udp).create()
	raw, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	bh := &blackholeConn{PacketConn: raw}
	tr := &quic.Transport{Conn: bh}
	t.Cleanup(func() { _ = tr.Close(); _ = raw.Close() })
	d := &webtransport.Dialer{TLSClientConfig: pinnedTLS(e.certHash), QUICConfig: quicClientConfig(),
		DialAddr: func(ctx context.Context, addr string, tc *tls.Config, qc *quic.Config) (*quic.Conn, error) {
			ua, err := net.ResolveUDPAddr("udp", addr)
			if err != nil {
				return nil, err
			}
			return tr.DialEarly(ctx, ua, tc, qc)
		}}
	ctx, cancel := context.WithTimeout(context.Background(), waitLimit)
	defer cancel()
	_, sess, err := d.Dial(ctx, "https://"+e.wt.String()+wtPath, nil)
	if err != nil {
		t.Fatal(err)
	}
	newWTC(t, sess).join(host.room.code)
	host.write(host.queryFrame(0))
	listOf(t, host, "1#1 2#2")
	e.clock.Advance(time.Second)
	bh.cut.Store(true)
	deadline := time.Now().Add(20 * time.Second)
	for e.srv.Stats().Sessions != 1 {
		if time.Now().After(deadline) {
			t.Fatal("never dropped")
		}
		time.Sleep(10 * time.Millisecond)
	}
	listOf(t, host, "1#1 | 2#2:timeout")
}

// Joins, leaves, queries, sweeps and closes at once, for the race detector.
func TestMembersConcurrently(t *testing.T) {
	e := newEnvWT(t, func(c *Config) {
		c.MaxMembers = 64
		c.Now = time.Now
		c.HandshakePerSec, c.HandshakeBurst = 1e9, 1e9
	})
	host := dialWS(t, e.wsURL).create()
	host.write(plainQuery(0))
	stop := make(chan struct{})
	var bg sync.WaitGroup
	bg.Add(1)
	go func() {
		defer bg.Done()
		for {
			select {
			case <-stop:
				return
			case <-time.After(5 * time.Millisecond):
				e.srv.Sweep()
			}
		}
	}()
	var wg sync.WaitGroup
	for w := 0; w < 12; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < 5; i++ {
				switch w % 3 {
				case 0:
					c := dialWS(t, e.wsURL).join(host.room.code)
					c.write(plainQuery(0))
					c.write(plainQuery(uint16(i)))
					if i%2 == 0 {
						c.write([]byte{TypeLeave})
					}
					c.conn.Close()
				case 1:
					c := dialUDP(t, e.udp).join(host.room.code)
					c.write(c.queryFrame(0))
					c.write(c.queryFrame(uint16(i)))
					c.write(append([]byte{TypeLeave}, c.room.token[:]...))
				case 2:
					c := dialWT(t, e.wt, e.certHash).join(host.room.code)
					c.write(plainQuery(0))
					_ = c.sess.CloseWithError(0, "")
				}
			}
		}(w)
	}
	// The host reads what it is sent, and acknowledges.
	var newest []entry
	var rev uint16
	done := make(chan struct{})
	go func() { wg.Wait(); close(done) }()
	finished := false
	for {
		b := host.read(2 * time.Second)
		if b == nil {
			break
		}
		if b[0] == TypeMembers {
			r, es := parseMembers(t, b)
			if rev == 0 || int16(r-rev) >= 0 {
				rev, newest = r, es
			}
			host.write(plainQuery(r))
		}
		select {
		case <-done:
			finished = true
		default:
		}
		if finished && slices.IndexFunc(newest, func(e entry) bool { return e.how == memberHere && e.octet != 1 }) < 0 {
			break
		}
	}
	wg.Wait()
	close(stop)
	bg.Wait()
	if !strings.HasPrefix(entries(newest), "1#1 | ") {
		t.Fatalf("the last list: %s", entries(newest))
	}
	if st := e.srv.Stats(); st.Panics != 0 {
		t.Fatalf("%+v", st)
	}
}

// When the relay itself cuts off a client that stopped taking what was sent to
// it (its network died while the room went on sending), the others hear that it
// timed out: it closed nothing.
func TestMembersWebSocketThatStopsTakingFramesTimedOut(t *testing.T) {
	srv, err := New(Config{PingInterval: time.Hour, WSWriteTimeout: 300 * time.Millisecond,
		MaxSessionsPerIP: 1e6, MaxRoomsPerIP: 1e6, MaxWSPerIP: 1e6, MaxPendingWSPerIP: 1e6})
	if err != nil {
		t.Fatal(err)
	}
	udp, err := srv.ListenUDP("127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	ts := httptest.NewUnstartedServer(srv.Handler())
	gl := &gatedListener{Listener: ts.Listener}
	ts.Listener = gl
	ts.Start()
	t.Cleanup(func() { gl.setBlocked(false); ts.Close(); srv.Close() })

	host := dialUDP(t, udp.(*net.UDPAddr)).create()
	ws := dialWS(t, "ws"+strings.TrimPrefix(ts.URL, "http")+"/vnet").join(host.room.code)
	host.write(host.queryFrame(0))
	listOf(t, host, "1#1 2#2")
	gl.setBlocked(true)
	host.write(host.dataFrame(ws.vaddr(), 1, 2, []byte("are you there")))
	listOf(t, host, "1#1 | 2#2:timeout")
}

// The same for a WebTransport control stream that takes no more: a write that
// passes its deadline, and a queue that overflows.
func TestMembersWebTransportControlStreamThatStopsTimedOut(t *testing.T) {
	for _, tc := range []struct {
		name    string
		timeout time.Duration
		frames  int
	}{
		{"a write that takes too long", 300 * time.Millisecond, 1},
		{"more frames than the queue holds", 30 * time.Second, wtCtlQueue + 10},
	} {
		t.Run(tc.name, func(t *testing.T) {
			th := newTestHub(t, func(c *Config) { c.WTWriteTimeout = tc.timeout })
			host := th.mustCreate(ap("192.0.2.1", 1), 1)
			c := th.wtClient("192.0.2.2").join(host.room.code)
			th.joinRoundDone(host.room.code)
			if _, s := host.subscribe(); s != "1#1 2#2" {
				t.Fatalf("list: %s", s)
			}
			th.clock.Advance(time.Second)
			gate := make(chan struct{})
			defer close(gate)
			c.ctl.gate.Store(&gate)
			for i := 0; i < tc.frames; i++ {
				c.ctlSend([]byte{TypeKeepalive}) // each draws an answer
			}
			c.waitEnded()
			if _, s := one(t, th.drain(), host); s != "1#1 | 2#2:timeout" {
				t.Fatalf("list: %s", s)
			}
		})
	}
}
