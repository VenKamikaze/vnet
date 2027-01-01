// SPDX-License-Identifier: MIT

package main

import (
	"bufio"
	"context"
	"os"
	"os/exec"
	"regexp"
	"strings"
	"testing"
	"time"
)

// The test binary runs the relay itself when this is set.
const runRelay = "VNET_TEST_RUN_RELAY"

func TestMain(m *testing.M) {
	if os.Getenv(runRelay) == "1" {
		main()
		return
	}
	os.Exit(m.Run())
}

// relayCmd is the relay with args, on loopback and without an HTTP listener.
func relayCmd(t *testing.T, env []string, args ...string) *exec.Cmd {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	t.Cleanup(cancel)
	c := exec.CommandContext(ctx, os.Args[0], append([]string{"-udp", "127.0.0.1:0", "-http", ""}, args...)...)
	c.Env = append([]string{runRelay + "=1"}, env...)
	return c
}

func TestStunFlagsThatStopTheRelay(t *testing.T) {
	for _, c := range []struct {
		args []string
		say  string
	}{
		{[]string{"-stun-lan", "192.168.1.10"}, "-stun-lan needs -stun"},
		{[]string{"-stun", "127.0.0.1:0", "-direct=off"}, "-direct=off"},
		{[]string{"-stun", "127.0.0.1:0", "-stun-lan", "home.example.org"}, "stun-lan"},
		{[]string{"-stun", "127.0.0.1:0", "-stun-lan", "10.0.0.1,10.0.0.2,10.0.0.3"}, "at most 2"},
		{[]string{"-stun", "127.0.0.1:0", "-stun-lan", "10.0.0.1", "-stun-lan-for", "nobody"}, `stun-lan-for "nobody"`},
		{[]string{"-stun", "127.0.0.1:0", "-stun-lan-for", "all"}, "-stun-lan-for needs -stun-lan"},
		{[]string{"-stun", "nonsense"}, "stun:"},
	} {
		out, err := relayCmd(t, nil, c.args...).CombinedOutput()
		if err == nil || !strings.Contains(string(out), c.say) || strings.Contains(string(out), "LISTEN ") {
			t.Errorf("%v: %v\n%s", c.args, err, out)
		}
	}
}

func TestListenLineNamesTheStunServer(t *testing.T) {
	for _, c := range []struct {
		env, args []string
		want      string
	}{
		{nil, nil, ` wt_cert_sha256= stun=$`},
		{nil, []string{"-stun", "127.0.0.1:0", "-stun-lan", "192.168.1.10, [fd00::10]:3478"}, ` stun=127\.0\.0\.1:\d+$`},
		{[]string{"VNET_RELAY_STUN=127.0.0.1:0", "VNET_RELAY_STUN_LAN=192.168.1.10", "VNET_RELAY_STUN_LAN_FOR=all"}, nil,
			` stun=127\.0\.0\.1:\d+$`},
	} {
		cmd := relayCmd(t, c.env, c.args...)
		out, err := cmd.StdoutPipe()
		if err != nil {
			t.Fatal(err)
		}
		if err := cmd.Start(); err != nil {
			t.Fatal(err)
		}
		line, _ := bufio.NewReader(out).ReadString('\n')
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		if !regexp.MustCompile(c.want).MatchString(strings.TrimRight(line, "\n")) {
			t.Errorf("%v %v: %q", c.env, c.args, line)
		}
	}
}
