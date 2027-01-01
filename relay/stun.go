// SPDX-License-Identifier: MIT

// The STUN server for direct paths (doco/18-lan-stun.md), and what members are
// told about it (STUN_QUERY, STUN_SERVERS). A browser that asks a STUN server
// on its own network learns its LAN address, and can offer that to the other
// player. It has a socket and a goroutine of its own, apart from the game's
// traffic, and limits of its own, so that a flood here costs the rooms nothing.

package relay

import (
	"encoding/binary"
	"errors"
	"fmt"
	"net"
	"net/netip"
	"slices"
	"strings"
	"sync"
	"time"
)

const (
	stunHeaderLen  = 20
	stunMagic      = 0x2112a442
	stunBindingReq = 0x0001
	stunBindingOK  = 0x0101
	stunXorAddr    = 0x0020
	stunMaxReply   = stunHeaderLen + 4 + 20 // an IPv6 address; 32 bytes for IPv4
	stunReadBuffer = 2048
	maxSTUNLAN     = 2
	stunKindHost   = 0 // "the host name in the URL you reached me by"
	stunKindIPv4   = 4
	stunKindIPv6   = 6
	stunServersMax = 2 + 3 + maxSTUNLAN*19 // the longest STUN_SERVERS frame
	stunForPrivate = "private"
	stunForAll     = "all"
)

// stunAudience says which members are told the relay's LAN addresses.
type stunAudience struct {
	all      bool
	private  bool
	prefixes []netip.Prefix
}

func (a stunAudience) includes(ip netip.Addr) bool {
	if a.all {
		return true
	}
	ip = ip.Unmap().WithZone("")
	if a.private && (ip.IsLoopback() || ip.IsLinkLocalUnicast() || ip.IsPrivate()) { // RFC 1918 and fc00::/7
		return true
	}
	for _, p := range a.prefixes {
		if p.Contains(ip) {
			return true
		}
	}
	return false
}

// parseSTUNFor reads "private" (also ""), "all", or a list of prefixes in which
// "private" may stand too.
func parseSTUNFor(s string) (stunAudience, error) {
	switch strings.TrimSpace(s) {
	case "":
		return stunAudience{private: true}, nil
	case stunForAll:
		return stunAudience{all: true}, nil
	}
	var a stunAudience
	for _, f := range strings.Split(s, ",") {
		f = strings.TrimSpace(f)
		if f == stunForPrivate {
			a.private = true
			continue
		}
		p, err := netip.ParsePrefix(f)
		if err != nil || p.Addr().Is4In6() {
			return a, fmt.Errorf("relay: stun-lan-for %q: want %q, %q or prefixes such as 192.168.0.0/16",
				s, stunForPrivate, stunForAll)
		}
		a.prefixes = append(a.prefixes, p)
	}
	return a, nil
}

// parseSTUNLAN reads one of the relay's LAN addresses: "192.168.1.10",
// "192.168.1.10:3478", "fd00::10" or "[fd00::10]:3478". A port of 0 in the
// result means: the port the STUN server listens on.
func parseSTUNLAN(s string) (netip.AddrPort, error) {
	bad := func() (netip.AddrPort, error) {
		return netip.AddrPort{}, fmt.Errorf("relay: stun-lan %q: want an IP address, with or without a port", s)
	}
	var ap netip.AddrPort
	if a, err := netip.ParseAddr(s); err == nil {
		ap = netip.AddrPortFrom(a, 0)
	} else if ap, err = netip.ParseAddrPort(s); err != nil || ap.Port() == 0 {
		return bad()
	}
	a := ap.Addr()
	if a.Zone() != "" || a.Unmap().IsUnspecified() || a.Unmap().IsMulticast() {
		return bad()
	}
	return netip.AddrPortFrom(a.Unmap(), ap.Port()), nil
}

// stunServers is the STUN_SERVERS frame for a member at ip.
func (h *Hub) stunServers(ip netip.Addr) []byte {
	b := append(make([]byte, 0, stunServersMax), TypeStunServers, 0)
	port := uint16(h.stunPort.Load())
	if port == 0 { // no STUN server here
		return b
	}
	b = append(b, stunKindHost, byte(port>>8), byte(port))
	b[1]++
	if !h.cfg.stunFor.includes(ip) {
		return b
	}
	for _, ap := range h.cfg.stunLAN {
		p := ap.Port()
		if p == 0 {
			p = port
		}
		kind := byte(stunKindIPv6)
		if ap.Addr().Is4() {
			kind = stunKindIPv4
		}
		b = append(b, kind, byte(p>>8), byte(p))
		b = append(b, ap.Addr().AsSlice()...)
		b[1]++
	}
	return b
}

// stunQuery answers a member's STUN_QUERY. Who the member is, is judged by the
// address the per-address limits see (so X-Forwarded-For counts, if trusted).
func (h *Hub) stunQuery(s *session, frameLen int, now time.Time) {
	if !h.allowClient(s, frameLen, now) {
		h.stats.rateLimited.Add(1)
		return
	}
	var ip netip.Addr
	if s.conn != nil {
		ip = s.conn.clientIP()
	} else if a := s.udpAddr.Load(); a != nil {
		ip = a.Addr()
	}
	h.deliver(s, h.stunServers(ip))
}

// ---------------------------------------------------------------- the server

// stunLimiter bounds the answers per source address (IPv6: per /64) and in
// all. An answer is a little longer than the shortest request, and the source
// of a datagram can be forged.
type stunLimiter struct {
	mu     sync.Mutex
	m      map[netip.Addr]bucket
	global bucket
}

func (l *stunLimiter) allow(cfg *Config, ip netip.Addr, now time.Time) bool {
	key := ipKey(ip)
	l.mu.Lock()
	defer l.mu.Unlock()
	b, known := l.m[key]
	if !known && len(l.m) >= cfg.MaxTrackedIPs {
		return false
	}
	ok := b.allow(now, cfg.STUNPerSec, cfg.STUNBurst, 1) &&
		l.global.allow(now, cfg.GlobalSTUNPerSec, cfg.GlobalSTUNBurst, 1)
	// A source is only remembered once it has been answered, so that the table
	// grows no faster than the limit for all sources.
	if ok || known {
		if l.m == nil {
			l.m = make(map[netip.Addr]bucket)
		}
		l.m[key] = b
	}
	return ok
}

// gc drops the sources whose allowance is full again.
func (l *stunLimiter) gc(cfg *Config, now time.Time) {
	full := time.Duration(cfg.STUNBurst / cfg.STUNPerSec * float64(time.Second))
	l.mu.Lock()
	defer l.mu.Unlock()
	for k, b := range l.m {
		if now.Sub(b.last) >= full {
			delete(l.m, k)
		}
	}
}

// stunReply writes the answer to the Binding request p from src into out: a
// Binding success with XOR-MAPPED-ADDRESS and nothing else. nil if p is not a
// Binding request. The request's attributes are not looked at.
func stunReply(out *[stunMaxReply]byte, p []byte, src netip.AddrPort) []byte {
	if len(p) < stunHeaderLen || len(p)%4 != 0 || src.Port() == 0 ||
		binary.BigEndian.Uint16(p) != stunBindingReq ||
		int(binary.BigEndian.Uint16(p[2:])) != len(p)-stunHeaderLen ||
		binary.BigEndian.Uint32(p[4:]) != stunMagic {
		return nil
	}
	ip := src.Addr().Unmap()
	n, family := 4, byte(1)
	if ip.Is6() {
		n, family = 16, 2
	} else if !ip.Is4() {
		return nil
	}
	b := out[:stunHeaderLen+8+n]
	binary.BigEndian.PutUint16(b, stunBindingOK)
	binary.BigEndian.PutUint16(b[2:], uint16(8+n))
	copy(b[4:stunHeaderLen], p[4:stunHeaderLen]) // the cookie and the transaction ID
	binary.BigEndian.PutUint16(b[20:], stunXorAddr)
	binary.BigEndian.PutUint16(b[22:], uint16(4+n))
	b[24], b[25] = 0, family
	binary.BigEndian.PutUint16(b[26:], src.Port()^(stunMagic>>16))
	if n == 4 {
		a := ip.As4()
		copy(b[28:], a[:])
	} else {
		a := ip.As16()
		copy(b[28:], a[:])
	}
	for i := 0; i < n; i++ {
		b[28+i] ^= b[4+i] // the cookie, then (IPv6) the transaction ID
	}
	return b
}

// handleSTUN is one datagram on the STUN socket: the answer to send, or nil.
func (h *Hub) handleSTUN(out *[stunMaxReply]byte, p []byte, src netip.AddrPort, now time.Time) []byte {
	reply := stunReply(out, p, src)
	if reply == nil {
		h.stats.stunMalformed.Add(1)
		return nil
	}
	h.stats.stunRequests.Add(1)
	if h.panicHook != nil {
		h.panicHook("stun")
	}
	if !h.stun.allow(&h.cfg, src.Addr(), now) {
		h.stats.stunRefused.Add(1)
		return nil
	}
	return reply
}

// badPorts are the ports browsers block (the "bad ports" of the Fetch standard;
// also in src/direct.c): players do not use a STUN server on one of them.
var badPorts = []uint16{
	1, 7, 9, 11, 13, 15, 17, 19, 20, 21, 22, 23, 25, 37, 42, 43, 53, 69, 77, 79, 87, 95, 101, 102, 103, 104,
	109, 110, 111, 113, 115, 117, 119, 123, 135, 137, 139, 143, 161, 179, 389, 427, 465, 512, 513, 514, 515,
	526, 530, 531, 532, 540, 548, 554, 556, 563, 587, 601, 636, 989, 990, 993, 995, 1719, 1720, 1723, 2049,
	3659, 4045, 4190, 5060, 5061, 6000, 6566, 6665, 6666, 6667, 6668, 6669, 6679, 6697, 10080,
}

// BlockedSTUNPorts are those of the ports members are told about that browsers
// block, for a warning to the operator. Call it after ListenSTUN.
func (s *Server) BlockedSTUNPorts() []uint16 {
	ports := []uint16{uint16(s.hub.stunPort.Load())}
	for _, ap := range s.cfg.stunLAN {
		ports = append(ports, ap.Port())
	}
	var bad []uint16
	for _, p := range ports {
		if slices.Contains(badPorts, p) && !slices.Contains(bad, p) {
			bad = append(bad, p)
		}
	}
	return bad
}

// ListenSTUN binds the STUN server's UDP socket and starts answering on it;
// from then on the members of rooms are told about it. A port of 0 picks a free
// one; the bound address is returned.
func (s *Server) ListenSTUN(addr string) (net.Addr, error) {
	if s.cfg.BlockDirect {
		return nil, errors.New("relay: a STUN server is for direct paths, and these are turned off")
	}
	ua, err := net.ResolveUDPAddr("udp", addr)
	if err != nil {
		return nil, err
	}
	conn, err := net.ListenUDP("udp", ua)
	if err != nil {
		return nil, err
	}
	s.mu.Lock()
	s.stunConn = conn
	s.mu.Unlock()
	s.hub.stunPort.Store(uint32(conn.LocalAddr().(*net.UDPAddr).Port))
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		buf := make([]byte, stunReadBuffer)
		var out [stunMaxReply]byte
		for {
			n, src, err := conn.ReadFromUDPAddrPort(buf)
			if err != nil {
				if errors.Is(err, net.ErrClosed) {
					return
				}
				continue
			}
			s.serveSTUN(conn, &out, buf[:n], src)
		}
	}()
	return conn.LocalAddr(), nil
}

// serveSTUN answers one datagram; a panic (a bug) costs that datagram, not the
// process.
func (s *Server) serveSTUN(conn *net.UDPConn, out *[stunMaxReply]byte, p []byte, src netip.AddrPort) {
	defer s.hub.recoverPanic("stun")
	if reply := s.hub.handleSTUN(out, p, src, s.hub.now()); reply != nil {
		if _, err := conn.WriteToUDPAddrPort(reply, src); err == nil {
			s.hub.stats.stunReplies.Add(1)
		}
	}
}
