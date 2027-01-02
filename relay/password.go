// SPDX-License-Identifier: MIT

package relay

// A room's password (doco/21-host-controls.md). It is kept in memory only, and
// is in no log, answer, page or counter.

import (
	"crypto/subtle"
	"net/netip"
	"time"
)

const (
	// maxPassword is the longest password, in bytes.
	maxPassword = 24
	// One address (IPv6: one /64) may try this many wrong passwords on a room,
	// and then one more each 10 s; an IPv6 /48 PrefixFactor times as much, as
	// with the relay's other caps.
	guessBurst  = 10
	guessPerSec = 0.1
	// maxGuessers is how many addresses a room keeps count of, and how many
	// /48s, each in a table of its own.
	maxGuessers = 256
)

// roomPassword is a password as it is kept and compared: its length, then its
// bytes, then zeros. All zeros is none. Two compare in the same time whatever
// their lengths are.
type roomPassword [1 + maxPassword]byte

// parsePassword reads `len bytes[len]`. Anything else is none.
func parsePassword(b []byte) (p roomPassword) {
	if len(b) > 0 && int(b[0]) <= maxPassword && len(b) > int(b[0]) {
		copy(p[:], b[:1+int(b[0])])
	}
	return p
}

func (p *roomPassword) none() bool { return p[0] == 0 }

func samePassword(a, b *roomPassword) bool { return subtle.ConstantTimeCompare(a[:], b[:]) == 1 }

// guesser is an address that has given a room a wrong password.
type guesser struct {
	tries bucket
	last  roomPassword // the latest wrong one: the same again is no new try
}

// passwordLocked is the check of a JOIN from ip (a limiter key) that gave
// `try`: 0 to let it in, else the reason of the ERROR. factor is what a /48 may
// do beside one address. The caller holds h.mu for writing.
func (rm *room) passwordLocked(ip netip.Addr, try *roomPassword, factor int, now time.Time) byte {
	if rm.password.none() {
		return 0
	}
	if try.none() {
		return ErrPassword // to be asked for: not a guess
	}
	right := samePassword(try, &rm.password)
	keys := keysFor(ip) // the address; over IPv6 its /48 too
	// A repeat of a request whose answer was lost, or the same tried over
	// another transport: it tells nothing new.
	if g := rm.guessers[0][keys[0].addr]; g != nil && !right && samePassword(try, &g.last) {
		return ErrPassword
	}
	for i, k := range keys {
		if g := rm.guessers[i][k.addr]; g != nil {
			rate, burst := allowance(i, factor)
			g.tries.allow(now, rate, burst, 0) // (fills it up)
			if g.tries.tokens < 1 {
				return ErrRate // the right one neither, or guessing would go on
			}
		}
	}
	if right {
		return 0
	}
	for i, k := range keys {
		rate, burst := allowance(i, factor)
		g := rm.guessers[i][k.addr]
		if g == nil {
			g = rm.newGuesserLocked(i, k.addr, rate, burst, now)
		}
		g.tries.allow(now, rate, burst, 1)
		g.last = *try
	}
	return ErrPassword
}

// allowance is that of table i of a room's guessers: 0 the addresses, 1 the
// /48s.
func allowance(i, factor int) (rate, burst float64) {
	if i == 0 {
		factor = 1
	}
	return guessPerSec * float64(factor), guessBurst * float64(factor)
}

// newGuesserLocked keeps count of one more in table i. With no place left, the
// one that has the most tries left is forgotten: that loses the least.
func (rm *room) newGuesserLocked(i int, key netip.Addr, rate, burst float64, now time.Time) *guesser {
	if rm.guessers[i] == nil {
		rm.guessers[i] = make(map[netip.Addr]*guesser)
	}
	table := rm.guessers[i]
	if len(table) >= maxGuessers {
		var least netip.Addr
		most := -1.0
		for a, g := range table {
			g.tries.allow(now, rate, burst, 0)
			if g.tries.tokens > most {
				least, most = a, g.tries.tokens
			}
		}
		delete(table, least)
	}
	g := &guesser{}
	table[key] = g
	return g
}
