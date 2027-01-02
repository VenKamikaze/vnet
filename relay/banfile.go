// SPDX-License-Identifier: MIT

package relay

// The operator's ban list (doco/21-host-controls.md, -ban-file): addresses and
// prefixes that may neither make nor join a room, read again when the file
// changes.

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"net/netip"
	"os"
	"slices"
	"strings"
	"sync"
	"time"
)

const (
	// maxBanFile is the most bytes the file may have (some 50000 lines).
	maxBanFile = 1 << 20
	// The file is read every banLook. One that was written to less than
	// banSettle ago may be half done: it is read again a second later, but one
	// that is written to all the time is taken as it is after banPatience.
	banLook     = 10 * time.Second
	banSettle   = 2 * time.Second
	banPatience = 30 * time.Second
)

// banList is what a file says. It is not changed once it has been made.
type banList struct {
	set          map[netip.Prefix]struct{}
	lens4, lens6 []int // the prefix lengths that occur
}

// has reports whether a is on the list (nil: there is none).
func (l *banList) has(a netip.Addr) bool {
	if l == nil || !a.IsValid() {
		return false
	}
	a = a.Unmap() // (a zone is dropped by Prefix)
	lens := l.lens4
	if a.Is6() {
		lens = l.lens6
	}
	for _, bits := range lens {
		p, err := a.Prefix(bits)
		if err != nil {
			continue
		}
		if _, ok := l.set[p]; ok {
			return true
		}
	}
	return false
}

// parseBanList reads one address or CIDR prefix per line, with # comments. An
// address is that address only, and a prefix with bits set behind its length is
// taken as the prefix. An IPv4-mapped IPv6 address is the IPv4 address.
func parseBanList(data []byte) (*banList, error) {
	data = bytes.TrimPrefix(data, []byte("\xef\xbb\xbf"))
	l := &banList{set: make(map[netip.Prefix]struct{})}
	for n, line := range strings.Split(string(data), "\n") {
		// (A file with CR alone as the line end would be one long comment.)
		line = strings.TrimSuffix(line, "\r")
		bad := func() (*banList, error) {
			return nil, fmt.Errorf("line %d: not an address or a prefix", n+1)
		}
		if strings.ContainsRune(line, '\r') {
			return bad()
		}
		line, _, _ = strings.Cut(line, "#")
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		var p netip.Prefix
		if strings.Contains(line, "/") {
			var err error
			if p, err = netip.ParsePrefix(line); err != nil {
				return bad()
			}
		} else {
			a, err := netip.ParseAddr(line)
			if err != nil || a.Zone() != "" {
				return bad()
			}
			p = netip.PrefixFrom(a, a.BitLen())
		}
		if p.Addr().Is4In6() {
			if p.Bits() < 96 {
				return bad() // neither IPv4 nor IPv6: write the one that is meant
			}
			p = netip.PrefixFrom(p.Addr().Unmap(), p.Bits()-96)
		}
		p = p.Masked()
		l.set[p] = struct{}{}
		lens := &l.lens4
		if p.Addr().Is6() {
			lens = &l.lens6
		}
		if !slices.Contains(*lens, p.Bits()) {
			*lens = append(*lens, p.Bits())
		}
	}
	return l, nil
}

// readBanFile returns the file and how long ago it was written to.
func readBanFile(path string) (data []byte, age time.Duration, err error) {
	// (Asked first: to open a pipe would wait for its writer.)
	st, err := os.Stat(path)
	if err != nil {
		return nil, 0, err
	}
	if !st.Mode().IsRegular() {
		return nil, 0, errors.New("not a file")
	}
	f, err := os.Open(path)
	if err != nil {
		return nil, 0, err
	}
	defer f.Close()
	data, err = io.ReadAll(io.LimitReader(f, maxBanFile+1))
	if err != nil {
		return nil, 0, err
	}
	if len(data) > maxBanFile {
		return nil, 0, fmt.Errorf("more than %d bytes", maxBanFile)
	}
	if st, err = f.Stat(); err != nil { // after reading: a write meanwhile shows
		return nil, 0, err
	}
	return data, time.Since(st.ModTime()), nil
}

// banFile is the file of a server and what has been made of it.
type banFile struct {
	path    string
	read    func(path string) ([]byte, time.Duration, error) // readBanFile, but for tests
	waiting time.Time                                        // since when a change is not yet taken (zero: none is)
	mu      sync.Mutex
	next    time.Time // when to read it again
	applied []byte    // the content in force
	bad     []byte    // the latest that could not be parsed
	problem string    // why it could not be read
}

// loadBanFile is the reading at the start: any fault is the caller's.
func loadBanFile(path string) (*banFile, *banList, error) {
	data, _, err := readBanFile(path)
	var l *banList
	if err == nil {
		l, err = parseBanList(data)
	}
	if err != nil {
		return nil, nil, fmt.Errorf("ban file %s: %w", path, err)
	}
	return &banFile{path: path, read: readBanFile, applied: data}, l, nil
}

// lookAtBanFile reads the ban file if that is due, and puts a changed list in
// force. A file that cannot be used leaves the old list, and is said once.
// Nothing of this holds the hub's lock but the removing of members.
func (s *Server) lookAtBanFile() {
	b := s.ban
	if b == nil {
		return
	}
	b.mu.Lock()
	defer b.mu.Unlock()
	now := s.cfg.Now()
	if now.Before(b.next) {
		return
	}
	b.next = now.Add(banLook)
	data, age, err := b.read(b.path)
	select {
	case <-s.stop: // a read that hung has come back after Close
		return
	default:
	}
	if err != nil {
		b.waiting = time.Time{}
		if err.Error() != b.problem {
			b.problem, b.bad = err.Error(), nil
			s.cfg.Notef("ban file %s: %v; the list in force stays", b.path, err)
		}
		return
	}
	b.problem = ""
	if bytes.Equal(data, b.applied) {
		b.bad, b.waiting = nil, time.Time{}
		return
	}
	if age >= 0 && age < banSettle {
		if b.waiting.IsZero() {
			b.waiting = now
		}
		if now.Sub(b.waiting) < banPatience {
			b.next = now.Add(time.Second)
			return
		}
	}
	b.waiting = time.Time{}
	if b.bad != nil && bytes.Equal(data, b.bad) {
		return
	}
	l, err := parseBanList(data)
	if err != nil {
		b.bad = data
		s.cfg.Notef("ban file %s: %v; the list in force stays", b.path, err)
		return
	}
	b.applied, b.bad = data, nil
	removed := s.hub.setBanList(l)
	s.cfg.Notef("ban file %s: %d entries, %d members removed", b.path, len(l.set), removed)
}

// setBanList puts l in force and removes the members that are on it, as a host
// removes one, with ERROR(BANNED). It returns how many.
func (h *Hub) setBanList(l *banList) int {
	var out []expelled
	var rooms []*room
	func() {
		h.mu.Lock()
		defer h.mu.Unlock()
		h.banned = l // under the lock: no handshake sees the old one after this
		now := h.now()
		var hit []*session
		for _, s := range h.byToken {
			a := s.udpAddr.Load() // where it is now, over UDP
			if l.has(s.addr) || a != nil && l.has(a.Addr()) {
				hit = append(hit, s)
			}
		}
		for _, s := range hit {
			if !slices.Contains(rooms, s.room) {
				rooms = append(rooms, s.room)
			}
			out = h.expelLocked(out, s, ErrBanned, now)
		}
	}()
	for _, rm := range rooms {
		h.membersRound(rm)
	}
	h.tellExpelled(out)
	return len(out)
}
