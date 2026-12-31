// SPDX-License-Identifier: MIT

package relay

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"net"
	"net/http"
	"net/netip"
	"os"
	"slices"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

// ---------------------------------------------------------------- helpers

// binding is a STUN Binding request with the given attributes (already in
// whole 4-byte words).
func binding(txid string, attrs []byte) []byte {
	b := []byte{0x00, 0x01, byte(len(attrs) >> 8), byte(len(attrs)), 0x21, 0x12, 0xa4, 0x42}
	b = append(b, txid...)
	return append(b, attrs...)
}

const testTxID = "\xb7\xe7\xa7\x01\xbc\x34\xd6\x86\xfa\x87\xdf\xae" // RFC 5769

func unhex(t testing.TB, s string) []byte {
	t.Helper()
	b, err := hex.DecodeString(strings.ReplaceAll(s, " ", ""))
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func (th *testHub) stunAsk(p []byte, src netip.AddrPort) []byte {
	var out [stunMaxReply]byte
	return th.h.handleSTUN(&out, p, src, th.clock.Now())
}

// lanHub is a relay with a STUN server on port 3478 and the given LAN
// addresses.
func lanHub(t *testing.T, mod func(*Config), lan ...string) *testHub {
	t.Helper()
	th := newTestHub(t, func(c *Config) {
		c.STUNLAN = lan
		if mod != nil {
			mod(c)
		}
	})
	th.h.stunPort.Store(3478)
	return th
}

// stunEntry is one entry of a STUN_SERVERS frame as text, for comparing.
func stunEntries(t testing.TB, b []byte) []string {
	t.Helper()
	if len(b) < 2 || b[0] != TypeStunServers || len(b) > 64 {
		t.Fatalf("not a STUN_SERVERS frame of at most 64 bytes: % x", b)
	}
	n, b := int(b[1]), b[2:]
	var out []string
	for i := 0; i < n; i++ {
		kind, port := b[0], binary.BigEndian.Uint16(b[1:])
		b = b[3:]
		switch kind {
		case 0:
			out = append(out, fmt.Sprintf("host:%d", port))
		case 4:
			out = append(out, netip.AddrPortFrom(netip.AddrFrom4([4]byte(b)), port).String())
			b = b[4:]
		case 6:
			out = append(out, netip.AddrPortFrom(netip.AddrFrom16([16]byte(b)), port).String())
			b = b[16:]
		default:
			t.Fatalf("kind %d", kind)
		}
	}
	if len(b) != 0 {
		t.Fatalf("%d bytes left over", len(b))
	}
	return out
}

func wantEntries(t testing.TB, frame []byte, want ...string) {
	t.Helper()
	if got := stunEntries(t, frame); strings.Join(got, " ") != strings.Join(want, " ") {
		t.Fatalf("told %v, want %v", got, want)
	}
}

// query sends a STUN_QUERY over UDP and returns the answer.
func (c *vclient) query() []byte {
	c.th.t.Helper()
	c.th.drain()
	c.th.feed(c.addr, c.tokenFrame(TypeStunQuery))
	pk := c.th.take(c.addr)
	if len(pk) != 1 {
		c.th.t.Fatalf("want one answer to STUN_QUERY, got % x", pk)
	}
	return pk[0]
}

// ---------------------------------------------------------------- the server

// The XOR-MAPPED-ADDRESS of the sample responses of RFC 5769, sections 2.2 and
// 2.3.
func TestSTUNAnswerMatchesRFC5769(t *testing.T) {
	for _, c := range []struct{ src, attr string }{
		{"192.0.2.1:32853", "0020 0008 0001 a147 e112a643"},
		{"[2001:db8:1234:5678:11:2233:4455:6677]:32853",
			"0020 0014 0002 a147 0113a9fa a5d3f179 bc25f4b5 bed2b9d9"},
		{"[::ffff:192.0.2.1]:32853", "0020 0008 0001 a147 e112a643"},
	} {
		th := lanHub(t, nil)
		got := th.stunAsk(binding(testTxID, nil), netip.MustParseAddrPort(c.src))
		attr := unhex(t, c.attr)
		want := append([]byte{0x01, 0x01, 0, byte(len(attr)), 0x21, 0x12, 0xa4, 0x42}, testTxID...)
		if want = append(want, attr...); !bytes.Equal(got, want) {
			t.Errorf("%s: % x, want % x", c.src, got, want)
		}
	}
}

func TestSTUNAttributesInARequestAreNotEvaluated(t *testing.T) {
	th := lanHub(t, nil)
	src := ap("192.0.2.1", 4000)
	plain := append([]byte(nil), th.stunAsk(binding(testTxID, nil), src)...)
	// SOFTWARE, an unknown comprehension-required attribute, and a FINGERPRINT
	// that is wrong.
	attrs := unhex(t, "80220004 74657374 7fff0004 00000000 80280004 deadbeef")
	if got := th.stunAsk(binding(testTxID, attrs), src); len(plain) != 32 || !bytes.Equal(got, plain) {
		t.Fatalf("% x, want % x", got, plain)
	}
}

func TestSTUNDropsWhatIsNotABindingRequest(t *testing.T) {
	th := lanHub(t, nil)
	good := binding(testTxID, nil)
	with := func(i int, v byte) []byte {
		b := append([]byte(nil), good...)
		b[i] = v
		return b
	}
	src := ap("192.0.2.1", 4000)
	bad := map[string][]byte{
		"empty":                  {},
		"one byte":               {0},
		"19 bytes":               good[:19],
		"a response":             with(0, 0x01),
		"an indication":          with(1, 0x11),
		"another method":         with(1, 0x03),
		"top bits":               with(0, 0xc0),
		"cookie":                 with(4, 0x22),
		"length too long":        with(3, 4),
		"length too short":       append(append([]byte(nil), good...), 0, 0, 0, 0),
		"not in words":           binding(testTxID, []byte{1, 2}),
		"a game's CREATE_ROOM":   handshakeFrame(1, "", MinUDPHandshake),
		"longer than the buffer": make([]byte, stunReadBuffer),
	}
	for name, p := range bad {
		if got := th.stunAsk(p, src); got != nil {
			t.Errorf("%s: answered % x", name, got)
		}
	}
	if got := th.stunAsk(good, ap("192.0.2.1", 0)); got != nil {
		t.Error("answered to port 0")
	}
	st := th.h.snapshot()
	if st.STUNMalformed != uint64(len(bad)+1) || st.STUNRequests != 0 || st.Malformed != 0 {
		t.Fatalf("%+v", st)
	}
}

func TestSTUNLimitsPerSourceAndAreItsOwn(t *testing.T) {
	th := lanHub(t, nil)
	req := binding(testTxID, nil)
	answered := func(ip string, n int) (got int) {
		for i := 0; i < n; i++ {
			if th.stunAsk(req, ap(ip, uint16(1000+i%1000))) != nil {
				got++
			}
		}
		return
	}
	if n := answered("192.0.2.1", 500); n != 60 {
		t.Fatalf("burst of %d", n)
	}
	if n := answered("192.0.2.2", 1); n != 1 {
		t.Fatal("another address is limited with it")
	}
	th.clock.Advance(time.Second)
	if n := answered("192.0.2.1", 500); n != 20 {
		t.Fatalf("%d after a second", n)
	}
	// IPv6: one /64 is one source.
	n := answered("2001:db8:1:2::1", 40) + answered("2001:db8:1:2:ffff::9", 40)
	if n != 60 || answered("2001:db8:1:3::1", 1) != 1 {
		t.Fatalf("a /64 got %d", n)
	}
	st := th.h.snapshot()
	if st.STUNRefused != 440+480+20 || st.STUNRequests != st.STUNRefused+60+1+20+60+1 || st.RateLimited != 0 {
		t.Fatalf("%+v", st)
	}
	// The flood has not touched the budgets of the handshake.
	th.mustCreate(ap("192.0.2.1", 1), 1)
}

func TestSTUNLimitForAllSourcesTogether(t *testing.T) {
	th := lanHub(t, nil)
	req := binding(testTxID, nil)
	got := 0
	for i := 0; i < 8000; i++ {
		src := netip.AddrPortFrom(netip.AddrFrom4([4]byte{100, 64, byte(i >> 8), byte(i)}), 5000)
		if th.stunAsk(req, src) != nil {
			got++
		}
	}
	if got != 5000 {
		t.Fatalf("%d answered", got)
	}
	// Those that were refused take no room in the table.
	if n := len(th.h.stun.m); n != 5000 {
		t.Fatalf("%d sources tracked", n)
	}
	// Flooding used up nothing of the handshake's.
	th.mustCreate(ap("192.0.2.1", 1), 1)
}

func TestSTUNTableIsBoundedAndCleared(t *testing.T) {
	th := lanHub(t, func(c *Config) { c.MaxTrackedIPs = 3 })
	req := binding(testTxID, nil)
	for i, want := range []bool{true, true, true, false, false} {
		if got := th.stunAsk(req, ap(fmt.Sprintf("192.0.2.%d", i+1), 5000)) != nil; got != want {
			t.Fatalf("source %d answered: %v", i+1, got)
		}
	}
	if th.stunAsk(req, ap("192.0.2.1", 5000)) == nil || len(th.h.stun.m) != 3 {
		t.Fatal("a tracked source is not served")
	}
	th.clock.Advance(2 * time.Second)
	th.h.Sweep()
	if len(th.h.stun.m) != 3 {
		t.Fatal("dropped before its allowance was full again")
	}
	th.clock.Advance(time.Second)
	th.h.Sweep()
	if len(th.h.stun.m) != 0 || th.stunAsk(req, ap("192.0.2.9", 5000)) == nil {
		t.Fatalf("%d still tracked", len(th.h.stun.m))
	}
}

func TestSTUNAnswersWithoutAllocating(t *testing.T) {
	th := lanHub(t, func(c *Config) { c.STUNBurst = 1e9; c.GlobalSTUNBurst = 1e9 })
	req := binding(testTxID, nil)
	v4, v6 := ap("192.0.2.1", 5000), netip.MustParseAddrPort("[2001:db8::1]:5000")
	var out [stunMaxReply]byte
	now := th.clock.Now()
	th.h.handleSTUN(&out, req, v4, now)
	th.h.handleSTUN(&out, req, v6, now)
	if n := testing.AllocsPerRun(1000, func() {
		if th.h.handleSTUN(&out, req, v4, now) == nil || th.h.handleSTUN(&out, req, v6, now) == nil {
			t.Fatal("refused")
		}
	}); n != 0 {
		t.Fatalf("%v allocations", n)
	}
}

func TestSTUNOverASocket(t *testing.T) {
	e := newEnv(t, func(c *Config) { c.STUNLAN = []string{"192.168.1.10"} })
	boom := true
	e.srv.hub.panicHook = func(where string) {
		if where == "stun" && boom {
			boom = false
			panic("a bug")
		}
	}
	addr, err := e.srv.ListenSTUN("127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	conn, err := net.DialUDP("udp", nil, addr.(*net.UDPAddr))
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	ask := func(wait time.Duration) []byte {
		if _, err := conn.Write(binding(testTxID, nil)); err != nil {
			t.Fatal(err)
		}
		_ = conn.SetReadDeadline(time.Now().Add(wait))
		b := make([]byte, 100)
		n, err := conn.Read(b)
		if err != nil {
			return nil
		}
		return b[:n]
	}
	// A panic costs one datagram.
	if got := ask(200 * time.Millisecond); got != nil {
		t.Fatalf("answered % x", got)
	}
	got := ask(waitLimit)
	port := conn.LocalAddr().(*net.UDPAddr).Port
	if len(got) != 32 || binary.BigEndian.Uint16(got[26:])^0x2112 != uint16(port) {
		t.Fatalf("% x (port %d)", got, port)
	}
	waitFor(t, "the reply to be counted", func() bool { return e.srv.Stats().STUNReplies == 1 })
	if st := e.srv.Stats(); st.STUNRequests != 2 || st.Panics != 1 {
		t.Fatalf("%+v", st)
	}
	// Members are told the port it listens on, also for a LAN address without one.
	ws := dialWS(t, e.wsURL).create()
	ws.write([]byte{TypeStunQuery})
	wantEntries(t, ws.read(waitLimit), fmt.Sprintf("host:%d", addr.(*net.UDPAddr).Port),
		fmt.Sprintf("192.168.1.10:%d", addr.(*net.UDPAddr).Port))
}

func TestBlockedSTUNPorts(t *testing.T) {
	for _, c := range []struct {
		lan  []string
		port uint32
		want []uint16
	}{
		{nil, 3478, nil}, {nil, 443, nil}, {nil, 0, nil}, {nil, 5060, []uint16{5060}},
		{[]string{"192.168.1.10"}, 53, []uint16{53}},
		{[]string{"192.168.1.10:5060", "[fd00::10]:10080"}, 3478, []uint16{5060, 10080}},
	} {
		s, err := New(Config{STUNLAN: c.lan})
		if err != nil {
			t.Fatal(err)
		}
		s.hub.stunPort.Store(c.port)
		if got := s.BlockedSTUNPorts(); !slices.Equal(got, c.want) {
			t.Errorf("%v %d: %v, want %v", c.lan, c.port, got, c.want)
		}
	}
}

// The same list is in the client.
func TestBadPortsAreThoseOfTheClient(t *testing.T) {
	src, err := os.ReadFile("../src/direct.c")
	if err != nil {
		t.Skip("no client source beside the relay")
	}
	_, rest, ok := strings.Cut(string(src), "static const uint16_t bad[] = {")
	list, _, ok2 := strings.Cut(rest, "};")
	if !ok || !ok2 {
		t.Fatal("the list is not where it was")
	}
	var client []uint16
	for _, f := range strings.FieldsFunc(list, func(r rune) bool { return r < '0' || r > '9' }) {
		n, err := strconv.ParseUint(f, 10, 16)
		if err != nil {
			t.Fatal(err)
		}
		client = append(client, uint16(n))
	}
	if !slices.Equal(client, badPorts) {
		t.Fatalf("client %v\nrelay  %v", client, badPorts)
	}
}

// ---------------------------------------------------------------- the frames

func TestStunQueryWithoutAStunServer(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.STUNLAN = []string{"192.168.1.10"} })
	host := th.mustCreate(ap("192.168.1.20", 1), 1)
	if got := host.query(); !bytes.Equal(got, []byte{TypeStunServers, 0}) {
		t.Fatalf("% x", got)
	}
}

func TestStunServersWhoIsTold(t *testing.T) {
	all := []string{"host:3478", "192.168.1.10:3478", "[fd00::10]:5000"}
	for _, c := range []struct {
		audience, member string
		told             bool
	}{
		{"", "127.0.0.1", true}, {"", "::1", true}, {"private", "169.254.7.7", true}, {"private", "fe80::1", true},
		{"private", "10.9.9.9", true}, {"private", "172.31.0.1", true}, {"private", "192.168.200.1", true},
		{"private", "fc00::5", true}, {"private", "fdab::1", true}, {"private", "::ffff:192.168.1.20", true},
		{"private", "203.0.113.9", false}, {"private", "172.32.0.1", false}, {"private", "100.64.0.1", false},
		{"private", "2001:db8::1", false}, {"private", "::ffff:8.8.8.8", false},
		{"all", "203.0.113.9", true}, {"all", "2001:db8::1", true},
		{"203.0.113.0/24, 2001:db8:1::/48", "203.0.113.9", true},
		{"203.0.113.0/24,2001:db8:1::/48", "2001:db8:1:2::3", true},
		{"203.0.113.0/24,2001:db8:1::/48", "2001:db8:2::3", false},
		{"203.0.113.0/24", "::ffff:203.0.113.9", true},
		{"203.0.113.0/24", "192.168.1.20", false},
		{"private,203.0.113.1/32", "192.168.1.20", true}, {"203.0.113.1/32, private", "203.0.113.1", true},
		{"private,203.0.113.1/32", "203.0.113.9", false},
		// Narrower than a /64, which is what the limits count by.
		{"2001:db8:1:2::8/125", "2001:db8:1:2::9", true},
		{"2001:db8:1:2::8/125", "2001:db8:1:2::1", false},
	} {
		th := lanHub(t, func(cfg *Config) { cfg.STUNLANFor = c.audience }, "192.168.1.10", "[fd00::10]:5000")
		want := all
		if !c.told {
			want = all[:1]
		}
		t.Run(c.audience+" "+c.member, func(t *testing.T) {
			wantEntries(t, th.h.stunServers(netip.MustParseAddr(c.member)), want...)
		})
	}
	// Over UDP it is the address the answer goes to that counts.
	for member, told := range map[string]bool{"192.168.1.20": true, "203.0.113.9": false, "fdab::1": true} {
		th := lanHub(t, nil, "192.168.1.10", "[fd00::10]:5000")
		host := th.mustCreate(netip.AddrPortFrom(netip.MustParseAddr(member), 7), 1)
		want := all
		if !told {
			want = all[:1]
		}
		wantEntries(t, host.query(), want...)
	}
}

func TestStunQueryCountsAgainstTheMembersLimits(t *testing.T) {
	th := lanHub(t, func(c *Config) { c.ClientPPS = 1; c.ClientPPSBurst = 3 })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	th.drain()
	for i := 0; i < 10; i++ {
		th.feed(host.addr, host.tokenFrame(TypeStunQuery))
	}
	if n := len(th.take(host.addr)); n != 3 || th.h.snapshot().RateLimited != 7 {
		t.Fatalf("%d answers", n)
	}
	// And nothing for a token the relay does not know.
	bad := host.tokenFrame(TypeStunQuery)
	bad[1] ^= 0xff
	th.feed(host.addr, bad)
	for _, p := range th.drain() {
		if p.b[0] == TypeStunServers {
			t.Fatal("answered without a session")
		}
	}
}

// The longest answer fits what clients of every version take over
// WebTransport.
func TestStunServersOnEveryTransport(t *testing.T) {
	for _, audience := range []string{"private", "192.0.2.0/24"} {
		e := newEnvWT(t, func(c *Config) {
			c.STUNLAN = []string{"fd00::10", "fd00::11"}
			c.STUNLANFor = audience
		})
		e.srv.hub.stunPort.Store(3478)
		want := []string{"host:3478", "[fd00::10]:3478", "[fd00::11]:3478"}
		if audience != "private" {
			want = want[:1] // these clients come from loopback
		}
		wt := dialWT(t, e.wt, e.certHash).create()
		ws := dialWS(t, e.wsURL).create()
		udp := dialUDP(t, e.udp).create()
		for _, m := range []struct {
			m member
			q []byte
		}{{wt, []byte{TypeStunQuery}}, {ws, []byte{TypeStunQuery}}, {udp, append([]byte{TypeStunQuery}, udp.room.token[:]...)}} {
			m.m.write(m.q)
			wantEntries(t, m.m.read(waitLimit), want...)
		}
		e.srv.Close()
	}
}

// Behind a proxy it is the forwarded address that says where a member is.
func TestStunServersByTheForwardedAddress(t *testing.T) {
	for forwarded, told := range map[string]bool{"203.0.113.7": false, "192.168.5.5": true,
		"::ffff:192.168.5.5": true, "203.0.113.7, 10.1.2.3": true} {
		e := newEnv(t, func(c *Config) { c.TrustForwardedFor = true; c.STUNLAN = []string{"192.168.1.10"} })
		e.srv.hub.stunPort.Store(3478)
		conn, _, err := websocket.DefaultDialer.Dial(e.wsURL, http.Header{"X-Forwarded-For": {forwarded}})
		if err != nil {
			t.Fatal(err)
		}
		c := &wsC{t: t, conn: conn}
		c.create()
		c.write([]byte{TypeStunQuery})
		want := []string{"host:3478", "192.168.1.10:3478"}
		if !told {
			want = want[:1]
		}
		wantEntries(t, c.read(waitLimit), want...)
		conn.Close()
	}
}

func TestStunSettingsThatAreRefused(t *testing.T) {
	for _, c := range []Config{
		{STUNLAN: []string{"relay.example.org"}},
		{STUNLAN: []string{""}},
		{STUNLAN: []string{"192.168.1.10:0"}},
		{STUNLAN: []string{"192.168.1.10:99999"}},
		{STUNLAN: []string{"fd00::10:"}},
		{STUNLAN: []string{"[fd00::10]"}},
		{STUNLAN: []string{"fe80::1%eth0"}},
		{STUNLAN: []string{"0.0.0.0"}},
		{STUNLAN: []string{"::"}},
		{STUNLAN: []string{"224.0.0.1:3478"}},
		{STUNLAN: []string{"10.0.0.1", "10.0.0.2", "10.0.0.3"}},
		{STUNLANFor: "everyone"},
		{STUNLANFor: "192.168.0.1"},
		{STUNLANFor: "private,all"},
		{STUNLANFor: "192.168.0.0/16,"},
		{STUNLANFor: "::ffff:10.0.0.0/104"},
	} {
		if _, err := New(c); err == nil {
			t.Errorf("%q %q accepted", c.STUNLAN, c.STUNLANFor)
		}
	}
	for _, c := range []Config{
		{STUNLAN: []string{"192.168.1.10", "[fd00::10]:3478"}, STUNLANFor: "all"},
		{STUNLAN: []string{"fd00::10"}, STUNLANFor: "192.168.0.0/16,2001:db8:1::/48"},
	} {
		if _, err := New(c); err != nil {
			t.Error(err)
		}
	}
	s, err := New(Config{BlockDirect: true})
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	if _, err := s.ListenSTUN("127.0.0.1:0"); err == nil {
		t.Error("a STUN server with direct paths off")
	}
}

func FuzzSTUN(f *testing.F) {
	f.Add(binding(testTxID, nil), []byte{192, 0, 2, 1}, uint16(5000))
	f.Add(binding(testTxID, unhex(f, "80220004 74657374")), make([]byte, 16), uint16(1))
	f.Add([]byte{0, 1, 0xff, 0xfc, 0x21, 0x12, 0xa4, 0x42}, []byte{10, 0, 0, 1}, uint16(0))
	f.Fuzz(func(t *testing.T, p, ip []byte, port uint16) {
		a, ok := netip.AddrFromSlice(ip)
		if !ok {
			return
		}
		var out [stunMaxReply]byte
		r := stunReply(&out, p, netip.AddrPortFrom(a, port))
		if r == nil {
			return
		}
		want := 32
		if a.Unmap().Is6() {
			want = 44
		}
		if len(r) != want || r[0] != 1 || r[1] != 1 || !bytes.Equal(r[4:20], p[4:20]) || port == 0 {
			t.Fatalf("% x", r)
		}
	})
}
