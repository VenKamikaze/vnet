// SPDX-License-Identifier: MIT

package relay

import (
	"bufio"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"html"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"net/url"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"
)

// ---------------------------------------------------------------- helpers

func listingBody(rev uint16, flags, maxPlayers byte, game string) []byte {
	b := []byte{byte(rev >> 8), byte(rev), flags, maxPlayers, byte(len(game))}
	return append(b, game...)
}

func partBody(rev uint16, s string) []byte {
	b := []byte{byte(rev >> 8), byte(rev), byte(len(s) >> 8), byte(len(s))}
	return append(b, s...)
}

// udpFrame is a frame with the member's token, as it goes over UDP.
func (c *vclient) udpFrame(typ byte, body []byte) []byte {
	return append(c.tokenFrame(typ), body...)
}

// say sends a frame and returns the relay's answer to the member: {rev, which,
// result}, or nil if there was none.
func (c *vclient) say(typ byte, body []byte) []byte {
	c.th.t.Helper()
	c.th.drain()
	c.th.feed(c.addr, c.udpFrame(typ, body))
	pk := c.th.take(c.addr)
	if len(pk) == 0 {
		return nil
	}
	if len(pk) != 1 || len(pk[0]) != listingAckLen || pk[0][0] != TypeListingAck {
		c.th.t.Fatalf("want one LISTING_ACK, got % x", pk)
	}
	return pk[0][1:]
}

func ackOf(rev uint16, which, result byte) []byte {
	return []byte{byte(rev >> 8), byte(rev), which, result}
}

func (c *vclient) mustSay(typ byte, body []byte, result byte) {
	c.th.t.Helper()
	rev := uint16(body[0])<<8 | uint16(body[1])
	if got, want := c.say(typ, body), ackOf(rev, typ, result); string(got) != string(want) {
		c.th.t.Fatalf("frame %#x rev %d: answer % x, want % x", typ, rev, got, want)
	}
}

func (c *vclient) silent(typ byte, body []byte) {
	c.th.t.Helper()
	if got := c.say(typ, body); got != nil {
		c.th.t.Fatalf("frame %#x: answered % x, want no answer", typ, got)
	}
}

func withRooms(sites ...string) func(*Config) {
	return func(c *Config) {
		c.Rooms = true
		c.RoomLinkSites = sites
	}
}

// page asks the hub's public handler for path, from a fresh snapshot.
func (th *testHub) page(path string) (*httptest.ResponseRecorder, string) {
	th.t.Helper()
	th.clock.Advance(roomsSnapshotAge)
	return th.pageNow(path, "198.51.100.200:1", "GET")
}

func (th *testHub) pageNow(path, from, method string) (*httptest.ResponseRecorder, string) {
	th.t.Helper()
	s := &Server{cfg: th.h.cfg, hub: th.h}
	r := httptest.NewRequest(method, path, nil)
	r.RemoteAddr = from
	w := httptest.NewRecorder()
	s.Handler().ServeHTTP(w, r)
	b, _ := io.ReadAll(w.Result().Body)
	return w, string(b)
}

func (th *testHub) listed(query string) []listedRoom {
	th.t.Helper()
	w, body := th.page("/rooms.json" + query)
	if w.Code != 200 {
		th.t.Fatalf("/rooms.json: %d %s", w.Code, body)
	}
	var v struct {
		Rooms []listedRoom `json:"rooms"`
	}
	if err := json.Unmarshal([]byte(body), &v); err != nil {
		th.t.Fatalf("not JSON: %v\n%s", err, body)
	}
	if v.Rooms == nil {
		th.t.Fatalf("rooms is null: %s", body)
	}
	return v.Rooms
}

func (th *testHub) one() listedRoom {
	th.t.Helper()
	r := th.listed("")
	if len(r) != 1 {
		th.t.Fatalf("want one listed room, got %+v", r)
	}
	return r[0]
}

func (th *testHub) none() {
	th.t.Helper()
	if r := th.listed(""); len(r) != 0 {
		th.t.Fatalf("want no listed room, got %+v", r)
	}
}

// keep keeps members alive while the fake clock runs.
func (th *testHub) keep(cs ...*vclient) {
	for _, c := range cs {
		c.keepalive()
	}
	th.drain()
}

// ---------------------------------------------------------------- the frames

func TestRoomIsUnlistedByDefault(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	th.none()
	_, body := th.page("/rooms")
	if strings.Contains(body, host.room.code) || !strings.Contains(body, "No games are listed") {
		t.Fatalf("an unlisted room on the page:\n%s", body)
	}
	if st := th.h.snapshot(); st.RoomsListed != 0 {
		t.Fatalf("rooms_listed = %d", st.RoomsListed)
	}
}

func TestListingListsAndDelists(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed|listHasInfo, 16, "UT2004"), listDone)
	if r := th.one(); r.Code != host.room.code || r.Game != "UT2004" || r.Players != 1 || r.MaxPlayers != 16 || r.Info != "" {
		t.Fatalf("%+v", r)
	}
	host.mustSay(TypeRoomInfo, partBody(1, "instagib"), listDone)
	if r := th.one(); r.Info != "instagib" {
		t.Fatalf("%+v", r)
	}
	if st := th.h.snapshot(); st.RoomsListed != 1 || st.ListingChanges != 1 {
		t.Fatalf("%+v", st)
	}
	host.mustSay(TypeListing, listingBody(2, 0, 0, ""), listDone)
	th.none()
	if st := th.h.snapshot(); st.RoomsListed != 0 {
		t.Fatalf("%+v", st)
	}
}

func TestListingOnlyFromTheCreator(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	guest := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
	guest.silent(TypeListing, listingBody(1, listListed, 0, "Fake"))
	th.none()
	host.mustSay(TypeListing, listingBody(1, listListed|listHasInfo, 0, "Real"), listDone)
	guest.silent(TypeRoomInfo, partBody(1, "not the host's words"))
	guest.silent(TypeListing, listingBody(2, 0, 0, ""))
	if r := th.one(); r.Game != "Real" || r.Info != "" {
		t.Fatalf("a joiner changed the listing: %+v", r)
	}
	if n := th.h.snapshot().ListingRefused; n != 3 {
		t.Fatalf("listing_refused = %d", n)
	}
	// Not with a token the relay does not know either.
	th.drain()
	bad := host.udpFrame(TypeListing, listingBody(9, 0, 0, ""))
	bad[1] ^= 0xff
	th.feed(ap("192.0.2.1", 1), bad)
	if pk := th.take(host.addr); len(pk) != 1 || errReason(t, pk[0]) != ErrNoSession {
		t.Fatalf("% x", pk)
	}
	th.one()
}

func TestListingFromAnotherAddressIsChallenged(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	th.drain()
	stranger := ap("203.0.113.9", 9)
	th.feed(stranger, host.udpFrame(TypeListing, listingBody(1, listListed, 0, "G")))
	var challenged, answeredHome bool
	for _, p := range th.drain() {
		switch {
		case p.to == stranger && p.b[0] == TypePathChallenge:
			challenged = true
		case p.to == host.addr && p.b[0] == TypeListingAck:
			answeredHome = true
		default:
			t.Fatalf("sent % x to %v", p.b, p.to)
		}
	}
	if !challenged || !answeredHome {
		t.Fatalf("challenged %v, answered the session's address %v", challenged, answeredHome)
	}
}

func TestListingRevisions(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	// Any first rev is taken, and they wrap.
	host.mustSay(TypeListing, listingBody(0xfffe, listListed|listHasInfo, 0, "One"), listDone)
	host.mustSay(TypeRoomInfo, partBody(0xfffe, "first"), listDone)
	// A repeat is answered again and changes nothing, the text included.
	host.mustSay(TypeListing, listingBody(0xfffe, listListed, 3, "Other"), listDone)
	host.mustSay(TypeRoomInfo, partBody(0xfffe, "changed"), listDone)
	if r := th.one(); r.Game != "One" || r.Info != "first" || r.MaxPlayers != 0 {
		t.Fatalf("a repeat changed it: %+v", r)
	}
	if n := th.h.snapshot().ListingChanges; n != 1 {
		t.Fatalf("listing_changes = %d", n)
	}
	// A late copy of an old one is ignored.
	host.silent(TypeListing, listingBody(0xfffd, 0, 0, ""))
	host.silent(TypeRoomInfo, partBody(0xfffd, "late"))
	th.one()
	// 1 comes after 0xfffe.
	host.mustSay(TypeListing, listingBody(1, listListed|listHasInfo, 0, "Two"), listDone)
	// The old text stays until the new one is there...
	if r := th.one(); r.Game != "Two" || r.Info != "first" {
		t.Fatalf("%+v", r)
	}
	host.silent(TypeRoomInfo, partBody(0xfffe, "of the old rev"))
	host.silent(TypeRoomInfo, partBody(2, "of a rev not announced"))
	host.silent(TypeRoomLink, partBody(1, "https://a.example/{code}")) // no link announced
	host.mustSay(TypeRoomInfo, partBody(1, "second"), listDone)
	if r := th.one(); r.Info != "second" || r.JoinURL != "" {
		t.Fatalf("%+v", r)
	}
	// ...and goes at once when none is announced.
	host.mustSay(TypeListing, listingBody(2, listListed, 0, "Three"), listDone)
	if r := th.one(); r.Info != "" {
		t.Fatalf("%+v", r)
	}
}

func TestListingGameAndFlagRules(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed, 0, strings.Repeat("g", 32)), listDone)
	bad := map[string][]byte{
		"empty":            listingBody(2, listListed, 0, ""),
		"too long":         listingBody(2, listListed, 0, strings.Repeat("g", 33)),
		"only spaces":      listingBody(2, listListed, 0, "   "),
		"control":          listingBody(2, listListed, 0, "a\nb"),
		"nul":              listingBody(2, listListed, 0, "a\x00b"),
		"not ascii":        listingBody(2, listListed, 0, "Spiel ü"),
		"del":              listingBody(2, listListed, 0, "a\x7f"),
		"unlist with name": listingBody(2, 0, 0, "x"),
		"unlist with max":  listingBody(2, 0, 4, ""),
		"unlist with info": listingBody(2, listHasInfo, 0, ""),
	}
	for name, b := range bad {
		t.Run(name, func(t *testing.T) {
			if got := host.say(TypeListing, b); string(got) != string(ackOf(2, TypeListing, listRefused)) {
				t.Fatalf("answer % x", got)
			}
		})
	}
	if r := th.one(); r.Game != strings.Repeat("g", 32) {
		t.Fatalf("a bad frame changed it: %+v", r)
	}
	// Unknown bits are ignored, also when taking the room off.
	host.mustSay(TypeListing, listingBody(2, 0x80, 0, ""), listDone)
	th.none()
	host.mustSay(TypeListing, listingBody(3, listListed|0xf0, 0, "x"), listDone)
	th.one()
	// Frames whose lengths do not add up are not answered.
	before := th.h.snapshot().Malformed
	host.silent(TypeListing, []byte{0})
	host.silent(TypeListing, []byte{0, 4, listListed, 0})
	host.silent(TypeListing, append(listingBody(4, listListed, 0, "x"), 'y'))
	host.silent(TypeRoomInfo, []byte{0, 3, 0})
	host.silent(TypeRoomInfo, append(partBody(3, "x"), 'y'))
	if got := th.h.snapshot().Malformed - before; got != 5 {
		t.Fatalf("malformed went up by %d", got)
	}
}

func TestRoomInfoRules(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	rev := uint16(0)
	try := func(text string, want byte) {
		t.Helper()
		rev++
		th.clock.Advance(changeEvery)
		th.keep(host)
		host.mustSay(TypeListing, listingBody(rev, listListed|listHasInfo, 0, "G"), listDone)
		host.mustSay(TypeRoomInfo, partBody(rev, text), want)
	}
	good := []string{"x", strings.Repeat("a", 100), strings.Repeat("😀", 100), strings.Repeat("ü", 100),
		"a <b> & \"c\" 'd'", "\u00a0\u200b\u200d\u202f\u2027\u206a"}
	for _, s := range good {
		try(s, listDone)
		if r := th.one(); r.Info != s {
			t.Fatalf("%q shown as %q", s, r.Info)
		}
	}
	kept := good[len(good)-1]
	bad := []string{"", strings.Repeat("a", 101), strings.Repeat("😀", 101), strings.Repeat("a", 401),
		"\xff", "a\xc3", "\xc0\xaf" /* overlong */, "\xed\xa0\x80" /* surrogate */, "\xf4\x90\x80\x80"}
	for _, r := range []rune{0, '\t', '\n', '\r', 0x1b, 0x7f, 0x80, 0x85, 0x9f, 0x2028, 0x2029, 0x061c, 0x200e, 0x200f,
		0x202a, 0x202b, 0x202c, 0x202d, 0x202e, 0x2066, 0x2067, 0x2068, 0x2069} {
		bad = append(bad, "a"+string(r)+"b")
	}
	for _, s := range bad {
		try(s, listRefused)
		if r := th.one(); r.Info != kept {
			t.Fatalf("%q: a bad frame changed the text to %q", s, r.Info)
		}
	}
}

func TestListingCountsThePlayersItself(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.Rooms = true; c.MaxMembers = 4 })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed, 0, "G"), listDone)
	want := func(players int, full bool) {
		t.Helper()
		if r := th.one(); r.Players != players || r.Full != full {
			t.Fatalf("players %d full %v, want %d %v", r.Players, r.Full, players, full)
		}
		th.keep(host)
	}
	want(1, false)
	a := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
	b := th.mustJoin(ap("192.0.2.3", 1), 3, host.room.code)
	want(3, false)
	a.leave()
	want(2, false)
	// b goes quiet and times out.
	for i := 0; i < 4; i++ {
		th.clock.Advance(5 * time.Second)
		th.keep(host)
	}
	th.h.Sweep()
	th.drain()
	want(1, false)
	_ = b
	// A dedicated server is not a player.
	host.mustSay(TypeListing, listingBody(2, listListed|listHostAway, 0, "G"), listDone)
	want(0, false)
	th.mustJoin(ap("192.0.2.4", 1), 4, host.room.code)
	th.mustJoin(ap("192.0.2.5", 1), 5, host.room.code)
	want(2, false)
	// No address left: full, whatever the game's limit.
	th.mustJoin(ap("192.0.2.6", 1), 6, host.room.code)
	want(3, true)
}

func TestListingFullAtTheGamesLimit(t *testing.T) {
	th := newTestHub(t, withRooms("https://a.example"))
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed|listHasLink, 2, "G"), listDone)
	host.mustSay(TypeRoomLink, partBody(1, "https://a.example/{code}"), listDone)
	if r := th.one(); r.Full || r.JoinURL == "" {
		t.Fatalf("%+v", r)
	}
	th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
	if r := th.one(); !r.Full || r.JoinURL != "" {
		t.Fatalf("a full room keeps its link: %+v", r)
	}
	_, body := th.page("/rooms")
	if !strings.Contains(body, ">Full<") || strings.Contains(body, "href=\"https://a.example") {
		t.Fatalf("%s", body)
	}
}

func TestListingGoesWithTheCreator(t *testing.T) {
	for _, how := range []string{"leaves", "times out"} {
		t.Run(how, func(t *testing.T) {
			th := newTestHub(t, withRooms())
			host := th.mustCreate(ap("192.0.2.1", 1), 1)
			guest := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
			host.mustSay(TypeListing, listingBody(1, listListed, 0, "G"), listDone)
			th.one()
			if how == "leaves" {
				host.leave()
			} else {
				for i := 0; i < 4; i++ {
					th.clock.Advance(5 * time.Second)
					th.keep(guest)
				}
				th.h.Sweep()
			}
			th.none()
			if st := th.h.snapshot(); st.Rooms != 1 || st.RoomsListed != 0 {
				t.Fatalf("%+v", st)
			}
		})
	}
}

func TestListingChangesAreRateLimited(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	rev := uint16(1)
	for ; rev <= changeBurst; rev++ {
		host.mustSay(TypeListing, listingBody(rev, listListed, 0, "G"), listDone)
	}
	// Repeats of the current one are not changes.
	for i := 0; i < 20; i++ {
		host.mustSay(TypeListing, listingBody(rev-1, listListed, 0, "G"), listDone)
	}
	host.silent(TypeListing, listingBody(rev, listListed, 0, "Too much"))
	if r := th.listed(""); len(r) != 1 || r[0].Game != "G" { // 2 s have passed: one more is allowed
		t.Fatalf("%+v", r)
	}
	if n := th.h.snapshot().ListingRateLimited; n != 1 {
		t.Fatalf("listing_rate_limited = %d", n)
	}
	host.mustSay(TypeListing, listingBody(rev, listListed, 0, "Later"), listDone)
	host.silent(TypeListing, listingBody(rev+1, listListed, 0, "Again"))
}

func TestListingFramesCountAgainstTheMembersLimits(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.Rooms = true; c.ClientPPS, c.ClientPPSBurst = 1, 3 })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	for i := 0; i < 3; i++ {
		host.mustSay(TypeListing, listingBody(1, listListed, 0, "G"), listDone)
	}
	host.silent(TypeListing, listingBody(1, listListed, 0, "G"))
	if n := th.h.snapshot().RateLimited; n != 1 {
		t.Fatalf("rate_limited = %d", n)
	}
}

func TestListingDoesNotKeepARoomOpen(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.Rooms = true; c.RoomIdleTimeout = time.Minute })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	for i := 1; i <= 13; i++ {
		th.clock.Advance(5 * time.Second)
		host.say(TypeListing, listingBody(uint16(i), listListed, 0, "G"))
		th.h.Sweep()
	}
	if st := th.h.snapshot(); st.Rooms != 0 || st.RoomsIdleClosed != 1 {
		t.Fatalf("%+v", st)
	}
	th.none()
}

func TestPageOff(t *testing.T) {
	th := newTestHub(t, nil)
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed|listHasInfo, 0, "G"), listOff)
	host.mustSay(TypeRoomInfo, partBody(1, "x"), listOff)
	host.mustSay(TypeRoomLink, partBody(1, "https://a.example/{code}"), listOff)
	th.h.mu.RLock()
	stored := th.h.rooms[host.room.code].listing
	th.h.mu.RUnlock()
	if stored != nil {
		t.Fatalf("stored with the page off: %+v", stored)
	}
	for _, p := range []string{"/rooms", "/rooms.json"} {
		if w, _ := th.page(p); w.Code != 404 {
			t.Fatalf("%s: %d", p, w.Code)
		}
	}
}

func TestRoomInfoTurnedOff(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.Rooms = true; c.HideRoomInfo = true })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed|listHasInfo, 0, "G"), listDone)
	host.mustSay(TypeRoomInfo, partBody(1, "secret words"), listOff)
	if r := th.one(); r.Info != "" || r.Game != "G" || r.Players != 1 {
		t.Fatalf("%+v", r)
	}
	if _, body := th.page("/rooms"); strings.Contains(body, "secret words") {
		t.Fatal(body)
	}
}

// ---------------------------------------------------------------- join links

func TestJoinLinkCheck(t *testing.T) {
	sites := map[string]bool{}
	for _, s := range []string{"https://play.example.org", "HTTPS://Doom.Example.org:8443", "http://lan.example:80",
		"http://[2001:db8::1]:8080", "https://443.example:443"} {
		o, err := parseLinkSite(s)
		if err != nil {
			t.Fatal(err)
		}
		sites[o] = true
	}
	ok := map[string]string{
		"https://play.example.org/{code}":                               "https://play.example.org/{code}",
		"HttpS://PLAY.example.ORG:443/Doom/?Join={code}#A":              "https://play.example.org/Doom/?Join={code}#A",
		"https://play.example.org?join={code}":                          "https://play.example.org?join={code}",
		"https://play.example.org#{code}":                               "https://play.example.org#{code}",
		"https://doom.example.org:8443/?join={code}&a=(1)%":             "https://doom.example.org:8443/?join={code}&a=(1)%",
		"http://lan.example/{code}":                                     "http://lan.example/{code}",
		"http://lan.example:80/{code}":                                  "http://lan.example/{code}",
		"http://[2001:DB8::1]:8080/{code}":                              "http://[2001:db8::1]:8080/{code}",
		"https://443.example/{code}":                                    "https://443.example/{code}",
		"https://play.example.org/a@b?u=https://evil.example/&c={code}": "https://play.example.org/a@b?u=https://evil.example/&c={code}",
		"https://play.example.org/?f=Bob's.wad&j={code}":                "https://play.example.org/?f=Bob's.wad&j={code}",
	}
	for in, want := range ok {
		if got, res := checkLink([]byte(in), sites); res != listDone || got != want {
			t.Errorf("%q: %q, result %d; want %q", in, got, res, want)
		}
	}
	off := []string{
		"https://other.example/{code}",
		"https://play.example.org:444/{code}",
		"https://play.example.org:80/{code}",
		"https://doom.example.org/{code}",
		"http://play.example.org/{code}",
		"https://lan.example/{code}",
		"https://play.example.org.evil.example/{code}",
		"https://evil.play.example.org/{code}",
		"https://play.example.org./{code}",
		"https://play.example.org:/{code}",
		"https://play%2eexample.org/{code}",
		"https://play.example.org%40evil.example/{code}",
	}
	for _, in := range off {
		if got, res := checkLink([]byte(in), sites); res != listOff || got != "" {
			t.Errorf("%q: %q, result %d; want only the list to be in the way", in, got, res)
		}
		if _, res := checkLink([]byte(in), nil); res != listOff {
			t.Errorf("%q with no sites: result %d", in, res)
		}
	}
	if _, res := checkLink([]byte("https://play.example.org/{code}"), nil); res != listOff {
		t.Errorf("a link with no sites: result %d", res)
	}
	refused := []string{
		"", "https://play.example.org/", "https://play.example.org/{code}{code}", "https://play.example.org/{code}/{",
		"https://play.example.org/}{code}", "https://play.example.org/{CODE}", "https://{code}.example.org/",
		"https://play.example.org{code}", "https://play.example.org:{code}/",
		"https://play.example.org@evil.example/{code}", "https://user@play.example.org/{code}",
		"https://play.example.org\\@evil.example/{code}", "https://play.example.org\\.evil.example/{code}",
		"https://play.example.org/\\{code}", "https://play.example.org/ {code}", " https://play.example.org/{code}",
		"https://play.example.org/{code}\n", "https://play.example.org/\x00{code}", "https://play.example.org/\t{code}",
		"https://play.example.org/\x7f{code}", "https://play.example.org/ü{code}", "https://play.example.org/\"{code}",
		"https://play.example.org/<{code}", "https://play.example.org/>{code}",
		"https://play.example.org/^{code}", "https://play.example.org/`{code}", "https://play.example.org/|{code}",
		"javascript:alert(1)//{code}", "javascript://play.example.org/{code}", "data:text/html,{code}",
		"ftp://play.example.org/{code}", "//play.example.org/{code}", "https:/play.example.org/{code}",
		"https:play.example.org/{code}", "https:///{code}", "play.example.org/{code}",
		"https://play.example.org/{code}" + strings.Repeat("a", maxJoinURL),
	}
	for _, in := range refused {
		if got, res := checkLink([]byte(in), sites); res != listRefused || got != "" {
			t.Errorf("%q: %q, result %d; want refused", in, got, res)
		}
	}
	long := "https://play.example.org/{code}"
	long += strings.Repeat("a", maxJoinURL-len(long))
	if _, res := checkLink([]byte(long), sites); res != listDone {
		t.Errorf("a link of %d bytes: result %d", len(long), res)
	}
}

func TestLinkSiteEntries(t *testing.T) {
	for _, bad := range []string{"", "play.example.org", "ftp://a.example", "https://", "https://a.example/",
		"https://a.example/path", "https://a.example?x", "https://a.example#x", "https://*.example.org",
		"https://user@a.example", "https://a.example:0", "https://a.example:65536", "https://a.example:x",
		"https://a.example:", "https://a.example:0443", "https://a b.example", "https://ü.example",
		"https://a.example,https://b.example", "https://[::1", "https://[]", "https://[::1]x", "https://{code}",
		"https://:443", "http://[:]", "http://[1]", "http://[...]", "http://[1.2.3.4]", "http://[fe80::1%25eth0]",
		"https://.", "https://..", "https://.a.example", "https://a..b", "https://a.example..", "http://[::1]:"} {
		_, err := New(Config{Rooms: true, RoomLinkSites: []string{"https://fine.example", bad}})
		if err == nil || !strings.Contains(err.Error(), `"`+bad+`"`) && bad != "https://ü.example" {
			t.Errorf("%q: error %v, want one that names it", bad, err)
		}
	}
	for _, good := range []string{"https://a.example", "http://localhost:8080", "http://127.0.0.1", "https://[::1]:8443",
		"HTTP://A.EXAMPLE:65535", "https://xn--bcher-kva.example", "https://a.example.", "http://[::]",
		"http://[2001:DB8:0:0:0:0:0:1]:80"} {
		if _, err := New(Config{RoomLinkSites: []string{good}}); err != nil {
			t.Errorf("%q: %v", good, err)
		}
	}
}

var hrefRE = regexp.MustCompile(`<a href="([^"]*)" rel="noopener noreferrer nofollow ugc">Join</a>`)

func TestJoinLinkOnThePage(t *testing.T) {
	th := newTestHub(t, withRooms("https://play.example.org"))
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed|listHasLink, 0, "G"), listDone)
	template := "HTTPS://Play.Example.org:443/a(1)/?join={code}&amp;x=%2F&y=%&z=$!*+,;=:@[]~#frag"
	host.mustSay(TypeRoomLink, partBody(1, template), listDone)
	want := "https://play.example.org/a(1)/?join=" + host.room.code + "&amp;x=%2F&y=%&z=$!*+,;=:@[]~#frag"
	if r := th.one(); r.JoinURL != want {
		t.Fatalf("join_url %q, want %q", r.JoinURL, want)
	}
	_, body := th.page("/rooms")
	m := hrefRE.FindStringSubmatch(body)
	if m == nil {
		t.Fatalf("no link:\n%s", body)
	}
	if got := html.UnescapeString(m[1]); got != want {
		t.Fatalf("href %q, want %q", got, want)
	}
	// A link the operator does not allow takes the old one away.
	host.mustSay(TypeListing, listingBody(2, listListed|listHasLink, 0, "G"), listDone)
	if r := th.one(); r.JoinURL != want {
		t.Fatalf("the old link went before the new one came: %+v", r)
	}
	host.mustSay(TypeRoomLink, partBody(2, "https://evil.example/{code}"), listOff)
	host.mustSay(TypeRoomLink, partBody(2, "https://play.example.org/{code}"), listOff) // a repeat changes nothing
	if r := th.one(); r.JoinURL != "" {
		t.Fatalf("%+v", r)
	}
	if _, body := th.page("/rooms"); strings.Contains(body, "href=\"http") {
		t.Fatal(body)
	}
}

// ---------------------------------------------------------------- the page

func TestRoomsPageShowsStrangersTextAsText(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.77", 1), 1)
	game := `<script>x()</script>"'&{{.}}`
	info := `</bdi></td><script>alert("1&2")</script><a href='https://evil.example'>here</a>`
	host.mustSay(TypeListing, listingBody(1, listListed|listHasInfo, 0, game), listDone)
	host.mustSay(TypeRoomInfo, partBody(1, info), listDone)
	other := th.mustCreate(ap("192.0.2.78", 1), 2)
	other.mustSay(TypeListing, listingBody(1, 0, 0, ""), listDone)
	w, body := th.page("/rooms")
	if strings.Contains(body, "<script") || strings.Contains(body, "<a href='") || strings.Contains(body, `href="https://evil`) {
		t.Fatalf("markup from a room is on the page:\n%s", body)
	}
	cells := regexp.MustCompile(`<bdi(?: dir="auto")?>([^<]*)</bdi>`).FindAllStringSubmatch(body, -1)
	if len(cells) != 2 || html.UnescapeString(cells[0][1]) != game || html.UnescapeString(cells[1][1]) != info {
		t.Fatalf("the text is not there as text: %q", cells)
	}
	_, js := th.page("/rooms.json")
	if strings.Contains(js, "<script") {
		t.Fatal(js)
	}
	if r := th.one(); r.Game != game || r.Info != info {
		t.Fatalf("%+v", r)
	}
	// Nothing of the unlisted room, and no address of anyone.
	for _, s := range []string{body, js} {
		if strings.Contains(s, other.room.code) || strings.Contains(s, "192.0.2.") {
			t.Fatalf("shows too much:\n%s", s)
		}
	}
	// The headers.
	h := w.Header()
	for k, v := range map[string]string{"X-Content-Type-Options": "nosniff", "Referrer-Policy": "no-referrer",
		"Cache-Control": "public, max-age=1", "Content-Type": "text/html; charset=utf-8"} {
		if h.Get(k) != v {
			t.Errorf("%s: %q, want %q", k, h.Get(k), v)
		}
	}
	csp := h.Get("Content-Security-Policy")
	style := body[strings.Index(body, "<style>")+len("<style>") : strings.Index(body, "</style>")]
	sum := sha256.Sum256([]byte(style))
	if !strings.Contains(body, `<link rel="icon" href="data:,">`) {
		t.Error("no icon: the browser would ask for /favicon.ico against the policy")
	}
	for _, want := range []string{"img-src data:", "default-src 'none'", "style-src 'sha256-" + base64.StdEncoding.EncodeToString(sum[:]) + "'",
		"frame-ancestors 'none'", "base-uri 'none'", "form-action 'none'"} {
		if !strings.Contains(csp, want) {
			t.Errorf("policy %q lacks %q", csp, want)
		}
	}
	if strings.Contains(csp, "unsafe") || strings.Contains(body, "style=") {
		t.Errorf("inline styles or scripts: %q", csp)
	}
	if !strings.Contains(body, `<meta http-equiv="refresh" content="10">`) {
		t.Error("no refresh")
	}
}

func TestRoomsPageFilterOrderAndLimit(t *testing.T) {
	th := newTestHub(t, func(c *Config) {
		c.Rooms = true
		c.MaxRooms = 2000
		c.HandshakeBurst, c.ReplyBurst, c.GlobalReplyBurst = 1e9, 1e9, 1e9
	})
	list := func(n uint64, game string) *vclient {
		th.clock.Advance(time.Millisecond)
		c := th.mustCreate(ap("192.0.2.1", uint16(n)), n)
		c.mustSay(TypeListing, listingBody(1, listListed, 0, game), listDone)
		return c
	}
	old := list(1, "Doom")
	newer := list(2, "Quake")
	full := list(3, "doom")
	th.mustJoin(ap("192.0.2.2", 1), 1000, full.room.code)
	codes := func(rs []listedRoom) (s string) {
		for _, r := range rs {
			s += r.Code + " "
		}
		return
	}
	// The most players first, then the newest.
	want := full.room.code + " " + newer.room.code + " " + old.room.code + " "
	if got := codes(th.listed("")); got != want {
		t.Fatalf("order %s, want %s", got, want)
	}
	if got := codes(th.listed("?game=DOOM")); got != full.room.code+" "+old.room.code+" " {
		t.Fatalf("?game=DOOM: %s", got)
	}
	_, body := th.page("/rooms?game=quake")
	if !strings.Contains(body, "Only <bdi>Quake</bdi>.") || !strings.Contains(body, `<a href="rooms">All games</a>`) ||
		strings.Contains(body, old.room.code) || !strings.Contains(body, newer.room.code) {
		t.Fatalf("%s", body)
	}
	_, body = th.page("/rooms?game=Hexen")
	if !strings.Contains(body, "No games are listed under that name") {
		t.Fatal(body)
	}
	_, body = th.page("/rooms?game=%E2%80%AEtxt%3Cb%3E")
	if strings.Contains(body, "txt") || !strings.Contains(body, "No game has such a name") {
		t.Fatalf("a name no game can have is echoed:\n%s", body)
	}
	// At most 500, and the filter comes first.
	for n := uint64(10); n < 10+roomsPageMax; n++ {
		list(n, "Quake")
	}
	if n := len(th.listed("")); n != roomsPageMax {
		t.Fatalf("%d rooms", n)
	}
	if n := len(th.listed("?game=Doom")); n != 2 {
		t.Fatalf("%d Doom rooms: the limit was applied before the filter", n)
	}
	_, body = th.page("/rooms")
	if n := strings.Count(body, `class="code"`); n != roomsPageMax {
		t.Fatalf("%d rows", n)
	}
}

func TestRoomsSnapshotIsKeptForTwoSeconds(t *testing.T) {
	th := newTestHub(t, withRooms())
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	th.clock.Advance(100 * time.Second)
	get := func() string {
		_, b := th.pageNow("/rooms.json", "198.51.100.1:1", "GET")
		return b
	}
	empty := get()
	if empty != "{\"rooms\":[]}\n" {
		t.Fatalf("%q", empty)
	}
	host.mustSay(TypeListing, listingBody(1, listListed, 0, "G"), listDone)
	th.clock.Advance(roomsSnapshotAge - time.Millisecond)
	if get() != empty {
		t.Fatal("a new snapshot too soon")
	}
	th.clock.Advance(time.Millisecond)
	if b := get(); !strings.Contains(b, host.room.code) || !strings.Contains(b, `"age_s":102`) {
		t.Fatalf("%s", b)
	}
}

func TestRoomsPageRequests(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.Rooms = true; c.RoomsPerSec, c.RoomsBurst = 1, 3 })
	for _, p := range []string{"/rooms", "/rooms.json"} {
		for _, m := range []string{"POST", "PUT", "DELETE", "OPTIONS"} {
			if w, _ := th.pageNow(p, "198.51.100.9:1", m); w.Code != 405 || w.Header().Get("Allow") != "GET, HEAD" {
				t.Fatalf("%s %s: %d", m, p, w.Code)
			}
		}
	}
	if w, _ := th.pageNow("/rooms", "198.51.100.9:1", "HEAD"); w.Code != 200 {
		t.Fatal(w.Code)
	}
	for i := 0; i < 2; i++ {
		if w, _ := th.pageNow("/rooms.json", "198.51.100.9:1", "GET"); w.Code != 200 ||
			w.Header().Get("Access-Control-Allow-Origin") != "*" {
			t.Fatal(w.Code, w.Header())
		}
	}
	w, _ := th.pageNow("/rooms", "198.51.100.9:2", "GET")
	if w.Code != 429 || w.Header().Get("Retry-After") == "" {
		t.Fatal(w.Code, w.Header())
	}
	if w, _ := th.pageNow("/rooms", "198.51.100.10:1", "GET"); w.Code != 200 {
		t.Fatal("another address was limited")
	}
	th.clock.Advance(time.Second)
	if w, _ := th.pageNow("/rooms", "198.51.100.9:1", "GET"); w.Code != 200 {
		t.Fatal("no refill")
	}
	if n := th.h.snapshot().RoomsPageRefused; n != 1 {
		t.Fatalf("rooms_page_refused = %d", n)
	}
}

func TestRoomsPageLimitUsesTheForwardedAddress(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.Rooms, c.TrustForwardedFor = true, true; c.RoomsPerSec, c.RoomsBurst = 1, 1 })
	s := &Server{cfg: th.h.cfg, hub: th.h}
	get := func(xff string) int {
		r := httptest.NewRequest(http.MethodGet, "/rooms", nil)
		r.RemoteAddr = netip.MustParseAddrPort("127.0.0.1:1").String()
		r.Header.Set("X-Forwarded-For", xff)
		w := httptest.NewRecorder()
		s.Handler().ServeHTTP(w, r)
		return w.Code
	}
	if get("192.0.2.1") != 200 || get("192.0.2.2") != 200 || get("192.0.2.1") != 429 {
		t.Fatal("the proxy's clients are not told apart")
	}
}

// ---------------------------------------------------------------- transports

func TestListingOverWebSocket(t *testing.T) {
	e := newEnv(t, withRooms("https://a.example"))
	host := dialWS(t, e.wsURL).create()
	ask := func(typ byte, body []byte) {
		t.Helper()
		host.write(append([]byte{typ}, body...))
		want := append([]byte{TypeListingAck}, body[0], body[1], typ, listDone)
		if got := host.read(waitLimit); string(got) != string(want) {
			t.Fatalf("answer % x, want % x", got, want)
		}
	}
	ask(TypeListing, listingBody(1, listListed|listHasInfo|listHasLink, 4, "G"))
	ask(TypeRoomInfo, partBody(1, strings.Repeat("😀", 100)))
	ask(TypeRoomLink, partBody(1, "https://a.example/{code}"))
	res, err := http.Get(e.http.URL + "/rooms.json")
	if err != nil {
		t.Fatal(err)
	}
	b, _ := io.ReadAll(res.Body)
	res.Body.Close()
	if !strings.Contains(string(b), "https://a.example/"+host.room.code) || !strings.Contains(string(b), "😀") {
		t.Fatalf("%s", b)
	}
}

func TestListingOverWebTransportControlStream(t *testing.T) {
	th := newTestHub(t, withRooms("https://a.example"))
	w := th.wtClient("192.0.2.1").create()
	ask := func(typ byte, body []byte, result byte) {
		t.Helper()
		w.ctlSend(append([]byte{typ}, body...))
		want := append([]byte{TypeListingAck}, body[0], body[1], typ, result)
		if got := w.ctlRecv(); string(got) != string(want) {
			t.Fatalf("answer % x, want % x", got, want)
		}
	}
	ask(TypeListing, listingBody(1, listListed|listHasInfo|listHasLink, 0, strings.Repeat("g", 32)), listDone)
	text := strings.Repeat("😀", 100)
	ask(TypeRoomInfo, partBody(1, text), listDone) // 405 bytes
	long := "https://a.example/{code}"
	long += strings.Repeat("a", maxJoinURL-len(long))
	ask(TypeRoomLink, partBody(1, long), listDone) // 1029 bytes
	if r := th.one(); r.Info != text || len(r.JoinURL) != maxJoinURL-len(codeMark)+CodeLen {
		t.Fatalf("%+v", r)
	}
	// Exactly the longest frame there may be: refused for its content, read whole.
	ask(TypeListing, listingBody(2, listListed|listHasInfo, 0, "g"), listDone)
	ask(TypeRoomInfo, partBody(2, strings.Repeat("a", maxInfoCtlFrame-5)), listRefused)
	ask(TypeListing, listingBody(3, listListed|listHasLink, 0, "g"), listDone)
	ask(TypeRoomLink, partBody(3, strings.Repeat("a", maxLongCtlFrame-5)), listRefused)
	w.syncCtl()
}

func TestWTLongControlFramesOnlyForRoomTextAndLinkInARoom(t *testing.T) {
	frame := func(typ byte, n int) []byte { b := make([]byte, n); b[0] = typ; return b }
	type tc struct {
		typ    byte
		n      int
		inRoom bool
		ok     bool
	}
	cases := []tc{
		{TypeRoomInfo, 512, true, true}, {TypeRoomInfo, 513, true, false}, {TypeRoomInfo, 1029, true, false},
		{TypeRoomLink, 65, true, true}, {TypeRoomLink, 1029, true, true}, {TypeRoomLink, 1030, true, false},
		{TypeRoomInfo, 65, false, false}, {TypeRoomLink, 65, false, false}, {TypeCreate, 65, false, false},
	}
	// Every other type ends the session when it is long, as before.
	for _, typ := range []byte{TypeCreate, TypeJoin, TypeLeave, TypeKeepalive, TypeData, TypeListing, 0x55} {
		for _, n := range []int{65, 512, 1029} {
			cases = append(cases, tc{typ, n, true, false})
		}
	}
	for _, c := range cases {
		t.Run(fmt.Sprintf("type %#x of %d bytes, in a room %v", c.typ, c.n, c.inRoom), func(t *testing.T) {
			th := newTestHub(t, withRooms())
			w := th.wtClient("192.0.2.1")
			if c.inRoom {
				w.create()
			}
			w.ctlSend(frame(c.typ, c.n))
			if c.ok {
				w.syncCtl() // the stream is still in step
				return
			}
			b := w.ctlRecv()
			if b == nil || errReason(t, b) != ErrMalformed {
				t.Fatalf("% x", b)
			}
			w.waitEnded()
		})
	}
}

// A link of the longest length, with a game's own parameters in it, is listed
// as it was written over every transport; one byte more is refused.
func TestLongestJoinLinkOverEveryTransport(t *testing.T) {
	const params = "?file=doom2.wad&file=Bob's%20maps.wad&pak=a,b&x=(1)!*~;:@+=%2F&e=&join={code}"
	link := "https://a.example/play" + params + "&pad="
	link += strings.Repeat("p", maxJoinURL-len(link))
	if len(link) != 1024 {
		t.Fatalf("the test's link is %d bytes", len(link))
	}
	check := func(t *testing.T, got, code string) {
		t.Helper()
		if want := strings.Replace(link, codeMark, code, 1); got != want {
			t.Fatalf("join_url %q, want %q", got, want)
		}
	}
	announce := func(rev uint16) []byte { return listingBody(rev, listListed|listHasLink, 0, "G") }
	t.Run("UDP", func(t *testing.T) {
		th := newTestHub(t, withRooms("https://a.example"))
		host := th.mustCreate(ap("192.0.2.1", 1), 1)
		host.mustSay(TypeListing, announce(1), listDone)
		host.mustSay(TypeRoomLink, partBody(1, link+"p"), listRefused)
		if r := th.one(); r.JoinURL != "" {
			t.Fatalf("%+v", r)
		}
		host.mustSay(TypeListing, announce(2), listDone)
		host.mustSay(TypeRoomLink, partBody(2, link), listDone)
		check(t, th.one().JoinURL, host.room.code)
	})
	t.Run("WebSocket", func(t *testing.T) {
		e := newEnv(t, withRooms("https://a.example"))
		host := dialWS(t, e.wsURL).create()
		say := func(typ byte, body []byte, result byte) {
			t.Helper()
			host.write(append([]byte{typ}, body...))
			if got := host.read(waitLimit); len(got) != listingAckLen || got[4] != result {
				t.Fatalf("answer % x", got)
			}
		}
		say(TypeListing, announce(1), listDone)
		say(TypeRoomLink, partBody(1, link+"p"), listRefused)
		say(TypeListing, announce(2), listDone)
		say(TypeRoomLink, partBody(2, link), listDone)
		res, err := http.Get(e.http.URL + "/rooms.json")
		if err != nil {
			t.Fatal(err)
		}
		defer res.Body.Close()
		var v struct {
			Rooms []listedRoom `json:"rooms"`
		}
		if err := json.NewDecoder(res.Body).Decode(&v); err != nil || len(v.Rooms) != 1 {
			t.Fatal(err, v)
		}
		check(t, v.Rooms[0].JoinURL, host.room.code)
	})
	t.Run("WebTransport", func(t *testing.T) {
		th := newTestHub(t, withRooms("https://a.example"))
		w := th.wtClient("192.0.2.1").create()
		say := func(typ byte, body []byte, result byte) {
			t.Helper()
			w.ctlSend(append([]byte{typ}, body...))
			if got := w.ctlRecv(); len(got) != listingAckLen || got[4] != result {
				t.Fatalf("answer % x", got)
			}
		}
		say(TypeListing, announce(1), listDone)
		say(TypeRoomLink, partBody(1, link), listDone)
		check(t, th.one().JoinURL, w.room.code)
		// 1025 bytes are a frame of 1030: longer than any there is.
		w.ctlSend(append([]byte{TypeRoomLink}, partBody(1, link+"p")...))
		if b := w.ctlRecv(); b == nil || errReason(t, b) != ErrMalformed {
			t.Fatalf("% x", b)
		}
		w.waitEnded()
	})
}

// The parameters of a link reach the browser as the game wrote them: the same,
// in the same order and encoded as they were, from the page and from the JSON.
func TestJoinLinkKeepsTheGamesParameters(t *testing.T) {
	for _, tc := range []struct{ name, query, decoded string }{
		{"Doom", "file=doom2.wad&file=Bob's%20maps.wad&file=a,b.wad&mod=x%26y&file=last.wad&join={code}",
			"file=doom2.wad\nfile=Bob's maps.wad\nfile=a,b.wad\nmod=x&y\nfile=last.wad\njoin=CODE\n"},
		// The shape the Quake 2 page takes, made with encodeURIComponent.
		{"Quake 2", "data=%2Ffiles%2Fmymod.zip&data=%2Ffiles%2Fmaps.pak&join={code}",
			"data=/files/mymod.zip\ndata=/files/maps.pak\njoin=CODE\n"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			th := newTestHub(t, withRooms("https://a.example"))
			host := th.mustCreate(ap("192.0.2.1", 1), 1)
			host.mustSay(TypeListing, listingBody(1, listListed|listHasLink, 0, "G"), listDone)
			host.mustSay(TypeRoomLink, partBody(1, "https://a.example/q/?"+tc.query), listDone)
			want := "https://a.example/q/?" + strings.Replace(tc.query, codeMark, host.room.code, 1)
			decoded := func(link string) (s string) {
				t.Helper()
				_, q, _ := strings.Cut(link, "?")
				for _, kv := range strings.Split(q, "&") {
					k, v, _ := strings.Cut(kv, "=")
					v, err := url.QueryUnescape(v)
					if err != nil {
						t.Fatal(err)
					}
					s += k + "=" + v + "\n"
				}
				return
			}
			_, body := th.page("/rooms")
			m := hrefRE.FindStringSubmatch(body)
			if m == nil {
				t.Fatalf("no link:\n%s", body)
			}
			if strings.ContainsAny(m[1], "'\"<>") || strings.Contains(m[1], "&file") || strings.Contains(m[1], "&data") {
				t.Fatalf("the attribute is not escaped: %s", m[1])
			}
			// The HTML: the attribute, its character references undone, is the
			// link byte for byte ("%2F" stays "%2F").
			href := html.UnescapeString(m[1])
			// The JSON: likewise, after decoding.
			js := th.one().JoinURL
			for from, got := range map[string]string{"page": href, "JSON": js} {
				if got != want {
					t.Errorf("from the %s: %q, want %q", from, got, want)
				}
				if d, w := decoded(got), strings.Replace(tc.decoded, "CODE", host.room.code, 1); d != w {
					t.Errorf("from the %s:\n%s\nwant:\n%s", from, d, w)
				}
			}
		})
	}
}

// An IPv6 address is one site however it is written, by the operator or in the
// link; the page has its short form.
func TestJoinLinkIPv6SiteInAnyForm(t *testing.T) {
	th := newTestHub(t, withRooms("http://[2001:DB8:0:0:0:0:0:1]:80"))
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed|listHasLink, 0, "G"), listDone)
	host.mustSay(TypeRoomLink, partBody(1, "http://[2001:db8::0001]/?j={code}"), listDone)
	if got, want := th.one().JoinURL, "http://[2001:db8::1]/?j="+host.room.code; got != want {
		t.Fatalf("%q, want %q", got, want)
	}
}

func TestPartsNoLongerAnnouncedGoAtOnce(t *testing.T) {
	th := newTestHub(t, withRooms("https://a.example"))
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed|listHasInfo|listHasLink, 0, "G"), listDone)
	host.mustSay(TypeRoomInfo, partBody(1, "text"), listDone)
	host.mustSay(TypeRoomLink, partBody(1, "https://a.example/?j={code}"), listDone)
	if r := th.one(); r.Info == "" || r.JoinURL == "" {
		t.Fatalf("%+v", r)
	}
	host.mustSay(TypeListing, listingBody(2, listListed, 0, "G"), listDone)
	if r := th.one(); r.Info != "" || r.JoinURL != "" {
		t.Fatalf("still there: %+v", r)
	}
}

func TestGameFilterMatchesOnlyGameNames(t *testing.T) {
	th := newTestHub(t, withRooms())
	th.mustCreate(ap("192.0.2.1", 1), 1).mustSay(TypeListing, listingBody(1, listListed, 0, "kilo"), listDone)
	if r := th.listed("?game=KILO"); len(r) != 1 {
		t.Fatalf("%+v", r)
	}
	// The Kelvin sign folds to "k" in Unicode.
	if r := th.listed("?game=%E2%84%AAilo"); len(r) != 0 {
		t.Fatalf("matched: %+v", r)
	}
	if _, body := th.page("/rooms?game=%E2%84%AAilo"); strings.Contains(body, "<table>") {
		t.Fatal("the page matched it")
	}
}

func TestRoomsAnswersAreKeptAndMadeOnce(t *testing.T) {
	th := newTestHub(t, func(c *Config) { withRooms()(c); c.RoomsPerSec, c.RoomsBurst = 1e9, 1e9 })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	host.mustSay(TypeListing, listingBody(1, listListed, 0, "Doom"), listDone)
	th.clock.Advance(roomsSnapshotAge)
	get := func(path string) string {
		_, body := th.pageNow(path, "198.51.100.1:1", "GET")
		return body
	}
	made := func() uint64 { return th.h.list.renders.Load() }

	var wg sync.WaitGroup
	bodies := make([]string, 50)
	for i := range bodies {
		wg.Add(1)
		go func() { defer wg.Done(); bodies[i] = get("/rooms") }()
	}
	wg.Wait()
	if n := made(); n != 1 {
		t.Fatalf("50 askers at once, %d answers made", n)
	}
	for _, b := range bodies {
		if b != bodies[0] || !strings.Contains(b, "<bdi>Doom</bdi>") {
			t.Fatalf("answers differ, or the room is missing:\n%s", b)
		}
	}
	get("/rooms.json")
	get("/rooms.json")
	if n := made(); n != 2 {
		t.Fatalf("%d, want the JSON once", n)
	}
	// A game with a room: one answer for every way of writing it, with the
	// game's own spelling.
	a, b := get("/rooms?game=dOOM"), get("/rooms?game=DOOM")
	if made() != 3 || a != b || !strings.Contains(a, "Only <bdi>Doom</bdi>") {
		t.Fatalf("%d answers for two spellings:\n%s", made(), a)
	}
	// A HEAD uses the same bytes and says how long they are.
	w, _ := th.pageNow("/rooms?game=doom", "198.51.100.1:1", "HEAD")
	if made() != 3 || w.Header().Get("Content-Length") != strconv.Itoa(len(a)) {
		t.Fatalf("HEAD: %d made, Content-Length %q for %d", made(), w.Header().Get("Content-Length"), len(a))
	}
	// Names that match nothing are answered and not kept.
	kept := len(th.h.list.snap.pages)
	for i := range 20 {
		if body := get("/rooms?game=nothing" + strconv.Itoa(i)); !strings.Contains(body, "nothing"+strconv.Itoa(i)) {
			t.Fatal(body)
		}
	}
	get("/rooms.json?game=%E2%84%AA")
	if len(th.h.list.snap.pages) != kept {
		t.Fatalf("%d answers kept, had %d", len(th.h.list.snap.pages), kept)
	}
	// The same bytes until the snapshot is old, then new ones, and the old are let go.
	host.mustSay(TypeListing, listingBody(2, listListed, 7, "Doom"), listDone)
	th.clock.Advance(roomsSnapshotAge - time.Millisecond)
	if get("/rooms") != bodies[0] {
		t.Fatal("changed within 2 s")
	}
	old := th.h.list.snap
	th.clock.Advance(time.Millisecond)
	if get("/rooms") == bodies[0] || th.h.list.snap == old || len(th.h.list.snap.pages) != 1 {
		t.Fatal("not made afresh")
	}
}

// roomsServer is a relay with 500 listed rooms on a real HTTP server.
func roomsServer(t *testing.T, timeout time.Duration, ln net.Listener, state func(net.Conn, http.ConnState)) (*httptest.Server, *Server) {
	t.Helper()
	srv, err := New(Config{Rooms: true, RoomsPerSec: 1e9, RoomsBurst: 1e9})
	if err != nil {
		t.Fatal(err)
	}
	srv.roomsWriteTimeout = timeout
	ts := httptest.NewUnstartedServer(srv.Handler())
	if ln != nil {
		ts.Listener.Close()
		ts.Listener = ln
	}
	ts.Config.ConnState = state
	ts.Start()
	t.Cleanup(func() { ts.Close(); srv.Close() })
	return ts, srv
}

type pipeListener struct {
	conns chan net.Conn
	done  chan struct{}
	once  sync.Once
}

func (l *pipeListener) Accept() (net.Conn, error) {
	select {
	case c := <-l.conns:
		return c, nil
	case <-l.done:
		return nil, net.ErrClosed
	}
}
func (l *pipeListener) Close() error   { l.once.Do(func() { close(l.done) }); return nil }
func (l *pipeListener) Addr() net.Addr { return &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 1} }

// A visitor that asks for the page and does not read it is let go.
func TestRoomsWriteIsBounded(t *testing.T) {
	for _, path := range []string{"/rooms", "/rooms.json"} {
		// net.Pipe holds nothing: the write blocks until it is read.
		ln := &pipeListener{conns: make(chan net.Conn), done: make(chan struct{})}
		closed := make(chan struct{}, 1)
		roomsServer(t, 200*time.Millisecond, ln, func(_ net.Conn, s http.ConnState) {
			if s == http.StateClosed {
				closed <- struct{}{}
			}
		})
		client, server := net.Pipe()
		defer client.Close()
		ln.conns <- server
		if _, err := io.WriteString(client, "GET "+path+" HTTP/1.1\r\nHost: x\r\n\r\n"); err != nil {
			t.Fatal(err)
		}
		select {
		case <-closed:
		case <-time.After(5 * time.Second):
			t.Fatalf("%s: still writing to a reader that does not read", path)
		}
	}
}

// The deadline is the connection's: it must be gone when the next request, or a
// WebSocket, uses it.
func TestRoomsWriteDeadlineDoesNotOutliveTheRequest(t *testing.T) {
	for _, path := range []string{"/rooms", "/rooms.json"} {
		for _, next := range []string{"GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n",
			"GET /vnet HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n" +
				"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"} {
			ts, _ := roomsServer(t, 100*time.Millisecond, nil, nil)
			c, err := net.Dial("tcp", ts.Listener.Addr().String())
			if err != nil {
				t.Fatal(err)
			}
			defer c.Close()
			_ = c.SetDeadline(time.Now().Add(5 * time.Second))
			r := bufio.NewReader(c)
			ask := func(req string, want int) *http.Response {
				t.Helper()
				if _, err := io.WriteString(c, req); err != nil {
					t.Fatal(err)
				}
				res, err := http.ReadResponse(r, nil)
				if err != nil {
					t.Fatalf("after %s, %.20q: %v", path, req, err)
				}
				if res.StatusCode != want {
					t.Fatalf("%.20q: %d", req, res.StatusCode)
				}
				return res
			}
			res := ask("GET "+path+" HTTP/1.1\r\nHost: x\r\n\r\n", 200)
			_, _ = io.Copy(io.Discard, res.Body)
			time.Sleep(250 * time.Millisecond)
			if strings.Contains(next, "websocket") {
				ask(next, 101)
				// A CREATE_ROOM, masked with zeros, is answered with a ROOM.
				frame := append([]byte{0x82, 0x80 | 10, 0, 0, 0, 0}, TypeCreate, ProtocolVersion, 1, 2, 3, 4, 5, 6, 7, 8)
				if _, err := c.Write(frame); err != nil {
					t.Fatal(err)
				}
				var head [3]byte
				if _, err := io.ReadFull(r, head[:]); err != nil || head[2] != TypeRoom {
					t.Fatalf("after %s: no ROOM over the WebSocket: % x, %v", path, head, err)
				}
			} else {
				res = ask(next, 200)
				if b, err := io.ReadAll(res.Body); err != nil || string(b) != "ok\n" {
					t.Fatalf("%q %v", b, err)
				}
			}
		}
	}
}
