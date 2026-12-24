// SPDX-License-Identifier: MIT

package main

import "testing"

func TestOnOffFlag(t *testing.T) {
	v := onOff(true)
	if v.String() != "on" {
		t.Fatal(v.String())
	}
	if err := v.Set("off"); err != nil || v || v.String() != "off" {
		t.Fatal(err, v)
	}
	if err := v.Set("on"); err != nil || !bool(v) {
		t.Fatal(err, v)
	}
	for _, bad := range []string{"", "true", "false", "OFF", "0"} {
		if v.Set(bad) == nil {
			t.Errorf("%q accepted", bad)
		}
	}
	if !v {
		t.Fatal("a bad value changed the flag")
	}
}
