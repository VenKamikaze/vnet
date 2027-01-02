// SPDX-License-Identifier: MIT

package relay

// The operator's ban list (doco/21-host-controls.md, -ban-file).

import (
	"fmt"
	"log"
	"net/http"
	"net/netip"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

func TestTheBanFileFormat(t *testing.T) {
	l, err := parseBanList([]byte("\xef\xbb\xbf# a comment\r\n" +
		"\r\n" +
		"  192.0.2.7   # after an address\r\n" +
		"198.51.100.77/24\n" + // bits set behind the length: taken as the prefix
		"2001:db8:1:2::5\n" +
		"2001:db8:7::/48#no space\n" +
		"::ffff:203.0.113.5\n" +
		"::ffff:10.1.0.0/112\n" +
		"\t100.64.0.1/32"))
	if err != nil {
		t.Fatal(err)
	}
	if len(l.set) != 7 {
		t.Fatal(l.set)
	}
	for a, want := range map[string]bool{
		"192.0.2.7": true, "192.0.2.6": false, "192.0.2.8": false, "::ffff:192.0.2.7": true,
		"198.51.100.0": true, "198.51.100.255": true, "198.51.101.1": false,
		// An address is that address only; a prefix is a prefix.
		"2001:db8:1:2::5": true, "2001:db8:1:2::6": false, "2001:db8:1:2::": false,
		"2001:db8:7::1": true, "2001:db8:7:ffff:1:2:3:4": true, "2001:db8:8::1": false,
		"203.0.113.5": true, "10.1.200.3": true, "10.2.0.1": false, "100.64.0.1": true,
		"2001:db8:1:2::5%eth0": true,
	} {
		if got := l.has(netip.MustParseAddr(a)); got != want {
			t.Errorf("%s: %v", a, got)
		}
	}
	if l.has(netip.Addr{}) || (*banList)(nil).has(netip.MustParseAddr("192.0.2.7")) {
		t.Error("no address, no list")
	}
	all4, _ := parseBanList([]byte("0.0.0.0/0\n"))
	all6, _ := parseBanList([]byte("::/0\n"))
	v4, v6 := netip.MustParseAddr("192.0.2.1"), netip.MustParseAddr("2001:db8::1")
	if !all4.has(v4) || all4.has(v6) || !all6.has(v6) || all6.has(v4) {
		t.Error("the two families are apart")
	}
	for _, bad := range []string{
		"example.org", "192.0.2", "192.0.2.256", "192.0.2.1/33", "2001:db8::/129", "192.0.2.1:80",
		"192.0.2.1 192.0.2.2", "192.0.2.1,192.0.2.2", "010.0.0.1", "fe80::1%eth0", "fe80::%eth0/64",
		"::ffff:10.0.0.0/95", "[2001:db8::1]", "# old Mac\r192.0.2.1\r192.0.2.2",
	} {
		_, err := parseBanList([]byte("# first\n192.0.2.1\n" + bad + "\n192.0.2.3\n"))
		if err == nil || !strings.HasPrefix(err.Error(), "line 3:") {
			t.Errorf("%q: %v", bad, err)
		}
	}
}

func FuzzBanList(f *testing.F) {
	f.Add([]byte("192.0.2.1\n2001:db8::/48 # x\r\n::ffff:1.2.3.4\n"))
	f.Add([]byte("\xef\xbb\xbf0.0.0.0/0\n::/0\n::ffff:0:0/96"))
	f.Add([]byte("1.2.3.4/33\n\r#"))
	f.Fuzz(func(t *testing.T, data []byte) {
		l, err := parseBanList(data)
		if err != nil {
			return
		}
		// What is on the list is found, and written out again says the same.
		var again strings.Builder
		for p := range l.set {
			if !l.has(p.Addr()) || p != p.Masked() || p.Addr().Is4In6() {
				t.Fatalf("%v", p)
			}
			fmt.Fprintln(&again, p)
		}
		m, err := parseBanList([]byte(again.String()))
		if err != nil || len(m.set) != len(l.set) {
			t.Fatalf("%v: %q", err, again.String())
		}
	})
}

// notes collects what the relay says.
type notes struct {
	mu sync.Mutex
	b  strings.Builder
}

func (n *notes) add(f string, a ...any) {
	n.mu.Lock()
	defer n.mu.Unlock()
	fmt.Fprintf(&n.b, f+"\n", a...)
}

func (n *notes) Write(p []byte) (int, error) {
	n.add("%s", p)
	return len(p), nil
}

// take returns what has been said since the last call.
func (n *notes) take() string {
	n.mu.Lock()
	defer n.mu.Unlock()
	s := n.b.String()
	n.b.Reset()
	return s
}

// writeBan puts content at path as an editor does, by rename, with a time that
// is `age` ago.
func writeBan(t testing.TB, path, content string, age time.Duration) {
	t.Helper()
	tmp := path + ".new"
	if err := os.WriteFile(tmp, []byte(content), 0o600); err != nil {
		t.Fatal(err)
	}
	when := time.Now().Add(-age)
	if err := os.Chtimes(tmp, when, when); err != nil {
		t.Fatal(err)
	}
	if err := os.Rename(tmp, path); err != nil {
		t.Fatal(err)
	}
}

const settled = time.Minute

// banned is a hub whose server has a ban file.
type banned struct {
	*door
	srv  *Server
	path string
	said *notes
}

func newBanned(t *testing.T, content string) *banned {
	t.Helper()
	b := &banned{path: filepath.Join(t.TempDir(), "banned"), said: &notes{}}
	writeBan(t, b.path, content, settled)
	b.door = newDoor(t, func(c *Config) {
		c.Rooms, c.BanFile, c.Notef = true, b.path, b.said.add
		c.HandshakeBurst, c.HandshakePerSec = 1e9, 1e9
	})
	file, list, err := loadBanFile(b.path)
	if err != nil {
		t.Fatal(err)
	}
	b.srv = &Server{cfg: b.th.h.cfg, hub: b.th.h, ban: file}
	b.th.h.banned = list
	return b
}

// look lets the time to the next look pass, and looks.
func (b *banned) look() {
	b.th.clock.Advance(banLook)
	b.srv.lookAtBanFile()
}

func (b *banned) refused(from string) bool {
	b.th.t.Helper()
	r := b.try(from, "")
	if r != 0 && r != ErrBanned {
		b.th.t.Fatal(from, r)
	}
	return r == ErrBanned
}

func TestTheBanFileIsReadAgain(t *testing.T) {
	b := newBanned(t, "192.0.2.10\n")
	if !b.refused("192.0.2.10") || b.refused("192.0.2.11") {
		t.Fatal("the list of the start")
	}
	b.look() // (the first: nothing has changed)
	writeBan(t, b.path, "192.0.2.11\n", settled)
	b.th.clock.Advance(banLook - time.Second)
	b.srv.lookAtBanFile()
	if b.refused("192.0.2.11") {
		t.Fatal("looked at too soon")
	}
	b.th.clock.Advance(time.Second)
	b.srv.lookAtBanFile()
	if !b.refused("192.0.2.11") || b.refused("192.0.2.10") {
		t.Fatal("the new list")
	}
	if s := b.said.take(); !strings.Contains(s, "1 entries, 0 members removed") || strings.Contains(s, "192.0.2") {
		t.Fatal(s)
	}
	// The same size and the same time as before: noticed all the same.
	st, _ := os.Stat(b.path)
	writeBan(t, b.path, "192.0.2.12\n", settled)
	os.Chtimes(b.path, st.ModTime(), st.ModTime())
	b.look()
	if !b.refused("192.0.2.12") || b.refused("192.0.2.11") {
		t.Fatal("a change with the old time and size")
	}
	b.said.take()
	// Written to just now: it may be half done. A second later it is looked at.
	writeBan(t, b.path, "192.0.2.13\n", 0)
	b.look()
	if b.refused("192.0.2.13") || !b.refused("192.0.2.12") {
		t.Fatal("taken while being written")
	}
	os.Chtimes(b.path, time.Now().Add(-banSettle), time.Now().Add(-banSettle))
	b.th.clock.Advance(time.Second)
	b.srv.lookAtBanFile()
	if !b.refused("192.0.2.13") {
		t.Fatal("not taken a second later")
	}
	// A clock that is ahead does not keep a file out for ever.
	writeBan(t, b.path, "192.0.2.14\n", -time.Hour)
	b.look()
	if !b.refused("192.0.2.14") {
		t.Fatal("a file from the future")
	}
}

func TestABanFileThatCannotBeUsed(t *testing.T) {
	b := newBanned(t, "192.0.2.10\n")
	look := func(n int) string {
		for range n {
			b.look()
		}
		if !b.refused("192.0.2.10") {
			t.Fatal("the old list is gone")
		}
		return b.said.take()
	}
	once := func(s, what string) {
		if strings.Count(s, "\n") != 1 || !strings.Contains(s, what) {
			t.Fatalf("want %q once: %q", what, s)
		}
	}
	writeBan(t, b.path, "192.0.2.20\nnonsense\n", settled)
	once(look(4), "line 2")
	writeBan(t, b.path, "nonsense\n", settled)
	once(look(4), "line 1")
	os.Remove(b.path)
	once(look(4), "no such file")
	os.Mkdir(b.path, 0o700)
	once(look(4), "not a file")
	os.Remove(b.path)
	writeBan(t, b.path, strings.Repeat("#", maxBanFile+1), settled)
	once(look(4), "bytes")
	// Gone and back as it was: nothing to say, and said anew if it goes again.
	writeBan(t, b.path, "192.0.2.10\n", settled)
	if s := look(2); s != "" {
		t.Fatal(s)
	}
	os.Remove(b.path)
	once(look(2), "no such file")
	writeBan(t, b.path, "192.0.2.10\n", settled)
	look(1)
	os.Remove(b.path)
	once(look(2), "no such file")
	// The largest that is taken.
	writeBan(t, b.path, "192.0.2.10\n"+strings.Repeat("#", maxBanFile-11), settled)
	once(look(2), "1 entries")
	// And one that is right again.
	writeBan(t, b.path, "192.0.2.10\n192.0.2.20\n", settled)
	once(look(2), "2 entries")
	if !b.refused("192.0.2.20") {
		t.Fatal("not applied")
	}
}

func TestTheBanFileAtTheStart(t *testing.T) {
	dir := t.TempDir()
	good, bad, big := filepath.Join(dir, "good"), filepath.Join(dir, "bad"), filepath.Join(dir, "big")
	writeBan(t, good, "192.0.2.1\n", 0) // (just written: nothing waits at the start)
	writeBan(t, bad, "192.0.2.1\n\noops\n", settled)
	writeBan(t, big, strings.Repeat("\n", maxBanFile+1), settled)
	srv, err := New(Config{BanFile: good, Notef: func(string, ...any) {}})
	if err != nil || !srv.hub.banned.has(netip.MustParseAddr("192.0.2.1")) {
		t.Fatal(err)
	}
	srv.Close()
	for path, want := range map[string]string{bad: "line 3", big: "bytes", dir: "not a file",
		filepath.Join(dir, "absent"): "no such file"} {
		if _, err := New(Config{BanFile: path}); err == nil || !strings.Contains(err.Error(), want) {
			t.Errorf("%s: %v", path, err)
		}
	}
}

// An IPv6 entry is that address, at the door too.
func TestAnIPv6EntryAtTheDoor(t *testing.T) {
	b := newBanned(t, "2001:db8::5\n2001:db8:0:1::/64\n")
	if !b.refused("2001:db8::5") || b.refused("2001:db8::6") || !b.refused("2001:db8:0:1::6") {
		t.Fatal("not as written")
	}
}

// Making a room is refused as joining one is, and before anything else is said.
func TestTheOperatorsListOverEveryTransport(t *testing.T) {
	path := filepath.Join(t.TempDir(), "banned")
	writeBan(t, path, "# nobody yet\n", settled)
	said := &notes{}
	e := newEnvWT(t, func(c *Config) { c.BanFile, c.Notef, c.TrustForwardedFor = path, said.add, true })
	host := e.connect(t, "ws", "")
	kindsHere := []string{"udp", "ws", "wt"}
	write := func() {
		e.clock.Advance(banLook)
		e.srv.lookAtBanFile() // what Run has done every second
	}
	writeBan(t, path, "127.0.0.1\n::1\n", settled)
	write()
	// (The host is one of them.)
	if b := host.next(TypeError); b == nil || errReason(t, b) != ErrBanned {
		t.Fatalf("the host got % x", b)
	}
	before := e.srv.Stats().JoinsRefusedBanned
	for _, kind := range kindsHere {
		for _, code := range []string{"", "ABCDEF"} { // make one, join one that is not there
			var c member
			switch kind {
			case "udp":
				u := dialUDP(t, e.udp)
				c = u
				nonce := nonceCounter.Add(1)
				u.write(handshakeFrame(nonce, code, MinUDPHandshake))
				b := u.read(waitLimit)
				if len(b) != retryLen {
					t.Fatalf("% x", b)
				}
				u.write(handshakeFrameC(nonce, code, b[2+NonceLen:], MinUDPHandshake))
			case "ws":
				c = dialWS(t, e.wsURL)
				c.write(handshakeFrame(nonceCounter.Add(1), code, 0))
			default:
				c = dialWT(t, e.wt, e.certHash)
				c.write(handshakeFrame(nonceCounter.Add(1), code, 0))
			}
			b := c.read(waitLimit)
			if b == nil || errReason(t, b) != ErrBanned {
				t.Fatalf("%s %q: % x", kind, code, b)
			}
		}
	}
	if got := e.srv.Stats().JoinsRefusedBanned - before; got != 6 {
		t.Fatal("counted:", got)
	}
	// Behind a proxy that says who it is for, it is that address.
	for from, want := range map[string]byte{"192.0.2.50": TypeRoom, "127.0.0.1": TypeError} {
		conn, _, err := websocket.DefaultDialer.Dial(e.wsURL, http.Header{"X-Forwarded-For": {from}})
		if err != nil {
			t.Fatal(err)
		}
		defer conn.Close()
		conn.WriteMessage(websocket.BinaryMessage, handshakeFrame(nonceCounter.Add(1), "", 0))
		conn.SetReadDeadline(time.Now().Add(waitLimit))
		_, b, err := conn.ReadMessage()
		if err != nil || b[0] != want {
			t.Fatalf("%s: % x %v", from, b, err)
		}
	}
}

// Who is on a new list is removed, as a host removes somebody.
func TestMembersOnANewListAreRemoved(t *testing.T) {
	b := newBanned(t, "")
	th, code := b.th, b.code
	th.feed(b.host.addr, b.host.udpFrame(TypeListing, listingBody(1, listListed, 4, "g")))
	stays := th.mustJoin(ap("192.0.2.2", 1), 2, code)
	gone := th.mustJoin(ap("192.0.2.3", 1), 3, code)
	movedTo := th.mustJoin(ap("192.0.2.4", 1), 4, code)
	movedFrom := th.mustJoin(ap("192.0.2.5", 1), 5, code)
	th.moveTo(movedTo, ap("198.51.100.4", 1))
	th.moveTo(movedFrom, ap("192.0.2.55", 1))
	six := th.mustJoin(ap("2001:db8::5", 1), 6, code)
	neighbour := th.mustJoin(ap("2001:db8::6", 1), 7, code)
	th.drain()
	writeBan(t, b.path, "192.0.2.3\n198.51.100.4\n192.0.2.5\n2001:db8::5\n", settled)
	b.look()
	sent := th.drain()
	for name, m := range map[string]*vclient{"gone": gone, "moved to": movedTo, "moved from": movedFrom, "IPv6": six} {
		if got := errorsTo(t, sent, m); len(got) != 1 || got[0] != ErrBanned {
			t.Errorf("%s: % x", name, got)
		}
	}
	for name, m := range map[string]*vclient{"host": b.host, "stays": stays, "neighbour": neighbour} {
		if got := errorsTo(t, sent, m); len(got) != 0 {
			t.Errorf("%s: % x", name, got)
		}
	}
	if st := th.h.snapshot(); st.Sessions != 3 || st.MembersRemoved != 4 || st.RoomsListed != 1 {
		t.Fatalf("stats %+v", st)
	}
	if s := b.said.take(); !strings.Contains(s, "4 members removed") {
		t.Fatal(s)
	}
	// The others hear that it was a removal.
	th.h.mu.RLock()
	rm := th.h.rooms[code]
	for _, d := range rm.list.gone[:rm.list.ngone] {
		if d.how != leftByHost {
			t.Error("how:", d.how)
		}
	}
	th.h.mu.RUnlock()
	// It says so again to one whose ERROR was lost.
	th.drain()
	gone.keepalive()
	if got := errorsTo(t, th.drain(), gone); len(got) != 1 || got[0] != ErrBanned {
		t.Fatalf("again: % x", got)
	}
	// The host too: the room goes on without it, off the page.
	writeBan(t, b.path, "192.0.2.1\n", settled)
	b.look()
	if got := errorsTo(t, th.drain(), b.host); len(got) != 1 || got[0] != ErrBanned {
		t.Fatalf("the host: % x", got)
	}
	if st := th.h.snapshot(); st.Sessions != 2 || st.Rooms != 1 || st.RoomsListed != 0 {
		t.Fatalf("stats %+v", st)
	}
	if b.refused("192.0.2.200") {
		t.Fatal("the room is closed to others")
	}
	// And the last of them takes the room along.
	writeBan(t, b.path, "0.0.0.0/0\n::/0\n", settled)
	b.look()
	if st := th.h.snapshot(); st.Sessions != 0 || st.Rooms != 0 {
		t.Fatalf("stats %+v", st)
	}
}

// A host can ban again and again: only what a room did not have is logged, and
// the whole relay has one allowance of lines.
func TestHostsCannotFloodTheLog(t *testing.T) {
	said := &notes{}
	d := newDoor(t, func(c *Config) {
		c.BanFile, c.Notef = "set", said.add
		c.HandshakeBurst, c.HandshakePerSec = 1e9, 1e9
	})
	n := uint16(0)
	ban := func(from string) []byte {
		n++
		m := d.th.mustJoin(ap(from, n), uint64(n)+100, d.code)
		args := removeArgs(m.room.octet, d.th.idOf(d.code, m.room.octet), true)
		if res := d.op(hostRemove, args...); res != hostDone {
			t.Fatal(res)
		}
		return args
	}
	args := ban("10.0.0.1")
	for range 20 { // the same one, who has left: nothing new
		if res := d.op(hostRemove, args...); res != hostDone {
			t.Fatal(res)
		}
	}
	if s := said.take(); s != "a host has banned 10.0.0.1\n" {
		t.Fatalf("%q", s)
	}
	for i := range 119 {
		if i%60 == 0 && d.op(hostClearBans) != hostDone {
			t.Fatal("clear")
		}
		ban(fmt.Sprintf("10.1.0.%d", i+1))
	}
	lines := strings.Count(said.take(), "\n") + 1
	if lines < banLogBurst || lines > banLogBurst+2 {
		t.Fatal("lines:", lines)
	}
	d.th.clock.Advance(10 * time.Second)
	d.op(hostClearBans)
	ban("10.2.0.1")
	s := said.take()
	var missed int
	if _, err := fmt.Sscanf(s, "a host has banned 10.2.0.1 # bans not logged before this one: %d", &missed); err != nil || lines+missed != 120 {
		t.Fatalf("%d lines, %q", lines, s)
	}
	// Still a line for the file, and the note is said once.
	if _, err := parseBanList([]byte(strings.TrimPrefix(s, "a host has banned "))); err != nil {
		t.Fatal(err)
	}
	d.th.clock.Advance(10 * time.Second)
	ban("10.2.0.2")
	if s := said.take(); s != "a host has banned 10.2.0.2\n" {
		t.Fatalf("%q", s)
	}
}

// A file that is written to all the time is taken all the same, in the end.
func TestABanFileThatIsNeverAtRest(t *testing.T) {
	b := newBanned(t, "192.0.2.10\n")
	n := 0
	touch := func(content string, later time.Duration) {
		n++
		writeBan(t, b.path, fmt.Sprintf("%s# %d\n", content, n), 0)
		b.th.clock.Advance(later)
		b.srv.lookAtBanFile()
	}
	touch("192.0.2.20\n", banLook)
	for range 29 {
		touch("192.0.2.20\n", time.Second)
	}
	if b.refused("192.0.2.20") {
		t.Fatal("too soon")
	}
	touch("192.0.2.20\n", time.Second)
	if !b.refused("192.0.2.20") {
		t.Fatal("not taken after 30 s")
	}
	// The next change has its own time, counted from when it is seen: one that
	// was taken back does not count.
	touch("192.0.2.30\n", banLook)
	writeBan(t, b.path, fmt.Sprintf("192.0.2.20\n# %d\n", n-1), settled)
	b.look()
	b.th.clock.Advance(time.Minute)
	touch("192.0.2.30\n", 0)
	if b.refused("192.0.2.30") {
		t.Fatal("the wait of an earlier change counted")
	}
}

// A member is not followed to an address on the list.
func TestNoMoveToAListedAddress(t *testing.T) {
	b := newBanned(t, "198.51.100.4\n")
	th, code := b.th, b.code
	m := th.mustJoin(ap("192.0.2.4", 1), 2, code)
	where := func() netip.AddrPort {
		th.h.mu.RLock()
		defer th.h.mu.RUnlock()
		return *th.h.byToken[m.room.token].udpAddr.Load()
	}
	was := where()
	listed := ap("198.51.100.4", 1)
	m.addr = listed
	th.drain()
	m.keepalive()
	if sent := th.drain(); len(sent) != 0 {
		t.Fatalf("answered: % x", sent[0].b)
	}
	// It does not keep the member alive either.
	th.clock.Advance(10 * time.Second)
	b.host.keepalive()
	m.keepalive()
	th.clock.Advance(10 * time.Second)
	b.host.keepalive()
	th.h.Sweep()
	if st := th.h.snapshot(); st.Sessions != 1 || st.PathMigrations != 0 {
		t.Fatalf("%+v, %v", st, was)
	}
	// The list may come between the challenge and the answer.
	m = th.mustJoin(ap("192.0.2.5", 1), 3, code)
	was, listed = where(), ap("198.51.100.5", 1)
	m.addr = listed
	th.drain()
	m.keepalive()
	ch := ofType(th.drain(), TypePathChallenge)
	if len(ch) != 1 {
		t.Fatal("no challenge")
	}
	writeBan(t, b.path, "198.51.100.5\n", settled)
	b.look()
	th.h.mu.RLock()
	s := th.h.byToken[m.room.token]
	th.h.mu.RUnlock()
	th.h.pathResponse(s, append(append([]byte{TypePathResponse}, m.room.token[:]...), ch[0].b[1:]...), listed, th.h.now())
	if where() != was {
		t.Fatal("moved to", where())
	}
}

// With a ban file a host's ban is logged, as a line for that file. Without one
// no address is logged anywhere.
func TestAddressesInTheLog(t *testing.T) {
	for _, withFile := range []bool{true, false} {
		said := &notes{}
		log.SetOutput(said)
		path := ""
		if withFile {
			path = filepath.Join(t.TempDir(), "banned")
		}
		d := newDoor(t, func(c *Config) {
			c.BanFile, c.Logf, c.Notef = path, said.add, said.add
			c.HandshakeBurst, c.HandshakePerSec = 1e9, 1e9
		})
		four := d.th.mustJoin(ap("192.0.2.2", 1), 2, d.code)
		six := d.th.mustJoin(ap("2001:db8:1:2::77", 1), 3, d.code)
		own := d.th.mustJoin(ap("192.0.2.1", 9), 4, d.code)
		said.take()
		if res, _ := d.host.remove(1, four, true); res != hostDone {
			t.Fatal(res)
		}
		if res, _ := d.host.remove(2, six, true); res != hostDone {
			t.Fatal(res)
		}
		if res, _ := d.host.remove(3, own, true); res != hostBanOwn {
			t.Fatal(res)
		}
		d.seq = 3
		d.set("pw")
		d.try("192.0.2.2", "")
		d.try("192.0.2.3", "no")
		d.th.feed(d.host.addr, d.host.udpFrame(TypeLeave, nil))
		s := said.take()
		log.SetOutput(os.Stderr)
		if !withFile {
			for _, part := range []string{"192.0.2", "2001:", "db8"} {
				if strings.Contains(s, part) {
					t.Fatalf("an address in the log: %q", s)
				}
			}
			continue
		}
		var lines []string
		for _, line := range strings.Split(s, "\n") {
			if rest, ok := strings.CutPrefix(line, "a host has banned "); ok {
				lines = append(lines, rest)
			}
		}
		if strings.Join(lines, " ") != "192.0.2.2 2001:db8:1:2::/64" {
			t.Fatalf("%q", s)
		}
		if strings.Contains(s, "192.0.2.1") || strings.Contains(s, "192.0.2.3") {
			t.Fatalf("more than the bans: %q", s)
		}
		for _, line := range lines {
			if strings.Contains(line, d.code) {
				t.Fatal("the room is named")
			}
		}
		// As it stands it is what the file takes.
		l, err := parseBanList([]byte(strings.Join(lines, "\n")))
		if err != nil || !l.has(netip.MustParseAddr("2001:db8:1:2::1234")) || !l.has(netip.MustParseAddr("192.0.2.2")) {
			t.Fatal(err)
		}
	}
}
