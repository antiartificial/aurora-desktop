package server_test

import (
	"errors"
	"path/filepath"
	"testing"

	"github.com/antiartificial/aurora/bus/client"
)

// surfacePeer registers one domain socket through the control verb the
// controller uses, with surface=true, and returns a client on it. The daemon
// is started with the zero AttestDomains (prefer): a domain with no cgroup is
// accepted unattested, which is what lets this test speak for a window without
// a sandbox.
func surfacePeer(t *testing.T, surface bool) (*client.Client, string) {
	t.Helper()
	sock, _, _ := start(t)
	admin := dial(t, sock)
	id := "domain:win-example-00112233:00112233aabbccdd"
	dsock := filepath.Join(filepath.Dir(sock), "win.sock")
	if _, err := admin.Control(ctx(t), "bus.domain.add@v1", map[string]any{
		"identity": id, "path": dsock, "surface": surface,
	}); err != nil {
		t.Fatalf("bus.domain.add@v1: %v", err)
	}
	return dial(t, dsock), id
}

// A window is a surface-only peer. The daemon's control surface is not the
// window's vocabulary: what a peer needs to be connected (ping, subscribe) is
// allowed, and everything else is refused by the daemon, whose knowledge comes
// from the registration and not from anything the window sends. A verb domain
// on the same daemon keeps every verb, so this is a restriction on the window,
// not on domains in general.
func TestWindowPeerCannotUseTheDaemonsControlSurface(t *testing.T) {
	win, _ := surfacePeer(t, true)

	for _, verb := range []string{"bus.log@v1", "bus.register@v1", "bus.inspect@v1", "bus.mint@v1"} {
		var payload any
		switch verb {
		case "bus.register@v1":
			payload = map[string]string{"name": "shadow"}
		case "bus.mint@v1":
			payload = map[string]string{"resource": "ui:read:domain:someone:00112233aabbccdd"}
		}
		if _, err := win.Control(ctx(t), verb, payload); err == nil {
			t.Fatalf("a window was allowed %s", verb)
		} else {
			var re *client.RemoteError
			if !errors.As(err, &re) || re.Code != "forbidden" {
				t.Fatalf("%s refusal = %v, want a forbidden RemoteError", verb, err)
			}
		}
	}
	// The verbs a window does need stay reachable: its own requests travel to
	// the registry, ping is the daemon's liveness answer, and subscribing to a
	// non-system topic is how a peer listens.
	if _, err := win.Control(ctx(t), "bus.ping@v1", nil); err != nil {
		t.Fatalf("a window cannot ping: %v", err)
	}
	if err := win.Subscribe(ctx(t), "ui.*"); err != nil {
		t.Fatalf("a window cannot subscribe: %v", err)
	}
}

// The flag is per registration: an ordinary (verb) domain on the same daemon
// still reads the log and registers, because gating every domain would be a
// functional regression, not a tightening.
func TestOrdinaryDomainKeepsTheControlVerbs(t *testing.T) {
	dom, _ := surfacePeer(t, false)

	if _, err := dom.Control(ctx(t), "bus.log@v1", map[string]any{"since": "1m"}); err != nil {
		t.Fatalf("a verb domain cannot read the log: %v", err)
	}
	if err := dom.Register(ctx(t), "worker"); err != nil {
		t.Fatalf("a verb domain cannot register: %v", err)
	}
}
