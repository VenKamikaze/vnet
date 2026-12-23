// SPDX-License-Identifier: MIT

package relay

import (
	"bytes"
	"testing"
	"time"
)

// The signalling for direct paths is DATA with both ports 0 between two
// members (doco/relay-protocol.md, "Peer control messages").
var peerControl = append([]byte{'V', 'D', 1, 1, 0, 0, 0, 7, 0, 0, 0, 1, 1}, bytes.Repeat([]byte{0xa5}, 40)...)

func TestPortZeroBetweenMembersIsForwardedUnchanged(t *testing.T) {
	th := newTestHub(t, nil)
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	guest := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
	th.drain()
	guest.send(1, 0, 0, peerControl)
	got := th.take(host.addr)
	if len(got) != 1 {
		t.Fatalf("%d frames", len(got))
	}
	f := parseFwd(t, got[0])
	if f.srcOctet != 2 || f.dport != 0 || f.sport != 0 || !bytes.Equal(f.payload, peerControl) {
		t.Fatalf("%+v", f)
	}
	if st := th.h.snapshot(); st.DirectBlocked != 0 || st.DataForwarded != 1 {
		t.Fatalf("%+v", st)
	}
}

func TestBlockDirectDropsOnlyPortZeroToOthers(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.BlockDirect = true })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	guest := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
	th.drain()

	guest.send(1, 0, 0, peerControl)
	guest.send(1, 0, 5000, []byte("x"))
	host.send(2, 0, 0, nil)
	if p := th.drain(); len(p) != 0 {
		t.Fatalf("forwarded %d frames", len(p))
	}
	if st := th.h.snapshot(); st.DirectBlocked != 3 || st.DataForwarded != 0 || st.Unroutable != 0 {
		t.Fatalf("%+v", st)
	}

	// The member's own port-0 frames (the size probe, the room-idle frame)...
	guest.send(2, 0, 0, nil)
	got := th.take(guest.addr)
	if len(got) != 1 {
		t.Fatalf("own frame: %d", len(got))
	}
	if f := parseFwd(t, got[0]); f.srcOctet != 2 || f.dport != 0 || len(f.payload) != 0 {
		t.Fatalf("%+v", f)
	}
	// ...and all game traffic still pass, also from port 0's neighbours.
	guest.send(1, 5000, 0, []byte("a"))
	guest.send(1, 1, 1, []byte("b"))
	if got := th.take(host.addr); len(got) != 2 {
		t.Fatalf("game traffic: %d", len(got))
	}
	if st := th.h.snapshot(); st.DirectBlocked != 3 || st.DataForwarded != 3 {
		t.Fatalf("%+v", st)
	}
}

func TestBlockedSignallingDoesNotKeepARoomOpen(t *testing.T) {
	for _, block := range []bool{false, true} {
		th := newTestHub(t, func(c *Config) { c.BlockDirect = block; c.RoomIdleTimeout = time.Minute })
		host := th.mustCreate(ap("192.0.2.1", 1), 1)
		guest := th.mustJoin(ap("192.0.2.2", 1), 2, host.room.code)
		for i := 0; i < 8; i++ {
			th.clock.Advance(10 * time.Second)
			host.keepalive()
			guest.keepalive()
			host.send(2, 0, 0, peerControl)
			th.h.Sweep()
		}
		if open := th.h.snapshot().Rooms == 1; open == block {
			t.Fatalf("block %v: room open %v", block, open)
		}
	}
}

// The frame a client sends to itself when all its traffic goes direct.
func TestAnEmptyFrameToOneselfKeepsTheRoomOpen(t *testing.T) {
	th := newTestHub(t, func(c *Config) { c.BlockDirect = true; c.RoomIdleTimeout = 90 * time.Second })
	host := th.mustCreate(ap("192.0.2.1", 1), 1)
	for i := 0; i < 40; i++ {
		th.clock.Advance(10 * time.Second)
		host.keepalive()
		if i%6 == 5 {
			host.send(1, 0, 0, nil)
		}
		th.h.Sweep()
	}
	if th.h.snapshot().Rooms != 1 {
		t.Fatal("room closed")
	}
}
