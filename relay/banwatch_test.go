// SPDX-License-Identifier: MIT

package relay

import (
	"context"
	"net/netip"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

// Run watches the ban file, and a read that hangs with its file system stops
// neither the sweep nor Close.
func TestAHungBanFile(t *testing.T) {
	path := filepath.Join(t.TempDir(), "banned")
	writeBan(t, path, "", settled)
	said := &notes{}
	e := newEnv(t, func(c *Config) { c.BanFile, c.Notef = path, said.add })
	var hang atomic.Bool
	entered, release := make(chan struct{}, 1), make(chan struct{})
	read := e.srv.ban.read
	e.srv.ban.read = func(p string) ([]byte, time.Duration, error) {
		if !hang.Load() {
			return read(p)
		}
		entered <- struct{}{}
		<-release
		return []byte("192.0.2.99\n"), time.Minute, nil
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	ran := make(chan struct{})
	go func() { e.srv.Run(ctx); close(ran) }()
	until := func(what string, done func() bool) {
		t.Helper()
		for end := time.Now().Add(waitLimit); !done(); time.Sleep(10 * time.Millisecond) {
			if time.Now().After(end) {
				t.Fatal(what)
			}
		}
	}
	e.connect(t, "ws", "")
	writeBan(t, path, "192.0.2.1\n", settled)
	e.clock.Advance(banLook)
	var log string
	until("the file is not looked at", func() bool {
		log += said.take()
		return strings.Contains(log, "1 entries")
	})
	hang.Store(true)
	e.clock.Advance(banLook)
	select {
	case <-entered:
	case <-time.After(waitLimit):
		t.Fatal("not read")
	}
	e.clock.Advance(time.Minute)
	until("the sweep waits for the file", func() bool { return e.srv.Stats().Sessions == 0 })
	closed := make(chan struct{})
	go func() { cancel(); <-ran; e.srv.Close(); close(closed) }()
	select {
	case <-closed:
	case <-time.After(waitLimit):
		t.Fatal("Close waits for the file")
	}
	// It comes back after all, to no effect.
	close(release)
	e.srv.ban.mu.Lock() // held while a look lasts
	defer e.srv.ban.mu.Unlock()
	e.srv.hub.mu.RLock()
	defer e.srv.hub.mu.RUnlock()
	if e.srv.hub.banned.has(netip.MustParseAddr("192.0.2.99")) {
		t.Fatal("a list applied after Close")
	}
}
