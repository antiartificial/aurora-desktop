package service

// This file is the end-to-end proof for decision 0027's surface-only bus peer:
// a REAL controller-launched, bubblewrapped window publishes its own surface
// over its own bus socket, the surface appears in surface.list@v1, a publish
// for another app is refused, and the publication disappears when the window
// dies.
//
// The window's payload is this test binary, copied into an app image and run
// by the controller like any other windowed app. TestMain recognises the copy
// by its file name ("surface-peer") and behaves as the app: it dials the socket
// the sandbox gave it (AURORA_BUS_SOCK, the toolkit's variable), publishes,
// tries the forbidden things, records what happened in /domain/data/peer.log,
// and stays up until the controller ends it.

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/antiartificial/aurora/bus/client"
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/bus/server"
	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/busreg"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/invoke"
)

const (
	peerApp      = "org.example.win"
	peerOtherApp = "org.example.other"
)

const peerManifest = `[app]
id = "org.example.win"
name = "Peer"
version = "1.0.0"
image_hash = "sha256:0000000000000000000000000000000000000000000000000000000000000000"
windowed = true
exec = "bin/surface-peer"
`

func TestMain(m *testing.M) {
	// The app copy of this binary runs inside the window's sandbox. Its name is
	// the only signal that survives --clearenv, so it is the one used.
	if filepath.Base(os.Args[0]) == "surface-peer" {
		os.Exit(surfacePeerMain())
	}
	os.Exit(m.Run())
}

// surfacePeerMain is the windowed app. Every result is written to
// /domain/data/peer.log, which the domain binds to <domain>/data on the host,
// so the test reads the app's own account of what the bus allowed.
func surfacePeerMain() int {
	f, err := os.Create("/domain/data/peer.log")
	if err != nil {
		return 2
	}
	defer f.Close()
	say := func(k, v string) { fmt.Fprintf(f, "%s=%s\n", k, v) }
	say("socket", os.Getenv("AURORA_BUS_SOCK"))
	say("socket_alias", os.Getenv("AURORA_BUS_SOCKET"))

	c, err := client.Dial(os.Getenv("AURORA_BUS_SOCK"))
	if err != nil {
		say("dial", err.Error())
		return 3
	}
	defer c.Close()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	var actionService string
	publish := func(app string) error {
		body, _ := json.Marshal(map[string]any{"surface": map[string]any{
			"app":   app,
			"title": "Peer",
			"actions": []map[string]any{
				{"id": "open@v1", "label": "Open", "effect": "read"},
			},
		}})
		r, err := c.Call(ctx, proto.Envelope{To: "registry", Verb: "surface.publish@v1", Payload: body})
		if err == nil && app == peerApp && actionService == "" {
			var reply struct {
				ActionService string `json:"action_service"`
			}
			err = json.Unmarshal(r.Payload, &reply)
			if err == nil {
				actionService = reply.ActionService
				err = c.Register(ctx, actionService)
				say("register_own", answer(err))
				_, callErr := c.Call(ctx, proto.Envelope{To: actionService, Verb: "ui.action@v1", Payload: json.RawMessage(`{}`)})
				say("call_surface", answer(callErr))
			}
		}
		return err
	}
	if err := publish(peerApp); err != nil {
		say("own", err.Error())
	} else {
		say("own", "ok")
	}
	go func() {
		for req := range c.Requests() {
			if req.Verb == "ui.action@v1" {
				say("action", "received")
				_ = c.Reply(req, json.RawMessage(`{"ok":true,"receipt":{"action":"open@v1","effect":"read","detail":"received"}}`))
			}
		}
	}()
	// The publisher's own way out, and back: withdraw, observe the set empty,
	// then announce again so the rest of the test has a surface to read.
	withdraw := func() error {
		body, _ := json.Marshal(map[string]string{"app": peerApp})
		_, err := c.Call(ctx, proto.Envelope{To: "registry", Verb: "surface.withdraw@v1", Payload: body})
		return err
	}
	if err := withdraw(); err != nil {
		say("withdraw", err.Error())
	} else {
		say("withdraw", "ok")
	}
	list := func() (string, error) {
		r, err := c.Call(ctx, proto.Envelope{To: "registry", Verb: "surface.list@v1", Payload: json.RawMessage(`{}`)})
		if err != nil {
			return "", err
		}
		var rep struct {
			Surfaces []json.RawMessage `json:"surfaces"`
		}
		if err := json.Unmarshal(r.Payload, &rep); err != nil {
			return "", err
		}
		return fmt.Sprint(len(rep.Surfaces)), nil
	}
	if n, err := list(); err != nil {
		say("afterwithdraw", err.Error())
	} else {
		say("afterwithdraw", n)
	}
	if err := publish(peerApp); err != nil {
		say("republish", err.Error())
	} else {
		say("republish", "ok")
	}
	if err := publish(peerOtherApp); err != nil {
		say("other", err.Error())
	} else {
		say("other", "ok")
	}
	_, err = c.Control(ctx, "bus.log@v1", nil)
	say("log", answer(err))
	err = c.Register(ctx, "shadow")
	say("register", answer(err))
	if _, err := c.Control(ctx, "bus.inspect@v1", nil); err != nil {
		say("inspect", answer(err))
	} else {
		say("inspect", "ok")
	}
	if _, err := c.Control(ctx, "bus.mint@v1", map[string]string{"resource": "ui:read:domain:someone:00112233aabbccdd"}); err != nil {
		say("mint", answer(err))
	} else {
		say("mint", "ok")
	}
	_ = f.Sync()
	// Stay up: the controller's end of the test decides when this window ends.
	time.Sleep(2 * time.Minute)
	return 0
}

func answer(err error) string {
	if err == nil {
		return "ok"
	}
	var re *client.RemoteError
	if errors.As(err, &re) {
		return re.Code + ": " + re.Message
	}
	return err.Error()
}

// buildDomain builds the adapter's CLI, which is the real tooling the
// controller shells out to. It is part of the test so the proof does not
// depend on a binary having been built beforehand.
func buildDomain(t *testing.T) string {
	t.Helper()
	if _, err := exec.LookPath("go"); err != nil {
		t.Skip("go not found")
	}
	for _, tool := range []string{"bwrap", "unshare", "newuidmap", "newgidmap", "setpriv"} {
		if _, err := exec.LookPath(tool); err != nil {
			t.Skipf("%s not found: the sandbox cannot run here", tool)
		}
	}
	bin := filepath.Join(t.TempDir(), "domain")
	cmd := exec.Command("go", "build", "-o", bin, "./cmd/domain")
	cmd.Dir = "../../../adapter/linux"
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Skipf("cannot build the domain CLI (%v): %s", err, out)
	}
	return bin
}

// waitFor polls until cond holds, and fails the test with what it saw.
func waitFor(t *testing.T, what string, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(15 * time.Second)
	for {
		if cond() {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("timed out waiting for %s", what)
		}
		time.Sleep(50 * time.Millisecond)
	}
}

func TestALaunchedWindowPublishesItsOwnSurfaceAndNothingElse(t *testing.T) {
	domBin := buildDomain(t)
	appSelf, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}

	d, err := os.MkdirTemp("", "winpeer")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(d) })
	// The sockets and the sandbox's bind source live under one short path, and
	// the domain CLI and the daemon must agree on it.
	t.Setenv("XDG_RUNTIME_DIR", d)
	t.Setenv("AURORA_DOMAINS_DIR", filepath.Join(d, "domains"))

	sock := filepath.Join(d, "bus.sock")
	srv, err := server.New(server.Config{SocketPath: sock, DataDir: filepath.Join(d, "log"), Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	go srv.Serve()
	t.Cleanup(func() { _ = srv.Close() })
	// controllerd runs with this variable set, and the domain CLI uses it to
	// register each run's namespaces with the daemon. Keeping it here makes the
	// test's wiring the same as controllerd's; attestation itself is the
	// cgroup the controller registers before the child starts.
	t.Setenv("AURORA_BUS_SOCK", sock)

	appRoot := filepath.Join(d, "apps")
	appDir := filepath.Join(appRoot, "peer")
	if err := os.MkdirAll(filepath.Join(appDir, "bin"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := copyExecutable(appSelf, filepath.Join(appDir, "bin", "surface-peer")); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(appDir, "manifest.toml"), []byte(peerManifest), 0o644); err != nil {
		t.Fatal(err)
	}
	reg, skipped := apps.Load(appRoot)
	if len(skipped) != 0 {
		t.Fatalf("skipped manifests: %v", skipped)
	}

	ctrl, err := client.Dial(sock)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { ctrl.Close() })
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	if err := ctrl.Register(ctx, "registry"); err != nil {
		t.Fatal(err)
	}

	iv := &invoke.Invoker{Reg: reg, Runner: domain.CLI{Bin: domBin},
		Bus: busreg.Client{C: ctrl}, Logf: t.Logf, LaunchGrace: 2 * time.Second}
	t.Cleanup(iv.Close)
	svc := &Service{Reg: reg, Inv: iv, Peers: BusPeers{C: ctrl}, Actions: ctrl, Logf: t.Logf}
	go svc.Serve(ctrl)

	res, e := iv.Launch(ctx, invoke.LaunchRequest{App: peerApp})
	if e != nil {
		t.Fatalf("launch: %+v %s", e, e.Detail)
	}
	if !res.Isolated || !strings.HasPrefix(res.Domain, "win-") {
		t.Fatalf("window is not a sandboxed launch: %+v", res)
	}

	listSurfaces := func() []json.RawMessage {
		r, err := ctrl.Call(ctx, proto.Envelope{To: "registry", Verb: "surface.list@v1", Payload: json.RawMessage(`{}`)})
		if err != nil {
			t.Fatalf("surface.list@v1: %v", err)
		}
		var rep struct {
			Surfaces []json.RawMessage `json:"surfaces"`
		}
		if err := json.Unmarshal(r.Payload, &rep); err != nil {
			t.Fatalf("surface.list@v1 reply: %v", err)
		}
		return rep.Surfaces
	}

	// 1+2: the window publishes over its own socket and surface.list@v1 shows it.
	waitFor(t, "the window's surface to appear in surface.list@v1", func() bool {
		return len(listSurfaces()) == 1
	})
	got := listSurfaces()
	var desc struct {
		App       string `json:"app"`
		Publisher string `json:"publisher"`
		Actions   []struct {
			ID string `json:"id"`
		} `json:"actions"`
	}
	if err := json.Unmarshal(got[0], &desc); err != nil {
		t.Fatal(err)
	}
	if desc.App != peerApp || len(desc.Actions) != 1 || desc.Actions[0].ID != "open@v1" {
		t.Fatalf("surface.list@v1 carries %s", got[0])
	}
	if desc.Publisher == "" {
		t.Fatalf("surface list omitted publisher identity: %s", got[0])
	}
	actBody, _ := json.Marshal(map[string]any{"app": peerApp, "action": "open@v1", "publisher": desc.Publisher})
	actReply, err := ctrl.Call(ctx, proto.Envelope{To: "registry", Verb: "ui.act@v1", Payload: actBody})
	if err != nil {
		t.Fatalf("ui.act@v1: %v", err)
	}
	var receipt struct {
		OK      bool `json:"ok"`
		Receipt struct {
			Action string `json:"action"`
			Effect string `json:"effect"`
		} `json:"receipt"`
		Result struct {
			Receipt struct {
				Detail string `json:"detail"`
			} `json:"receipt"`
		} `json:"result"`
	}
	if err := json.Unmarshal(actReply.Payload, &receipt); err != nil {
		t.Fatalf("ui.act@v1 returned an unreadable receipt: %s (%v)", actReply.Payload, err)
	}
	if !receipt.OK || receipt.Receipt.Action != "open@v1" || receipt.Receipt.Effect != "read" ||
		receipt.Result.Receipt.Detail != "received" {
		t.Fatalf("ui.act@v1 did not wrap the window result in a controller receipt: %s", actReply.Payload)
	}

	// The app's own account: it reached the socket, its own publish was
	// accepted, the foreign one was refused, and so were the general verbs.
	logPath := filepath.Join(d, "domains", res.Domain, "data", "peer.log")
	var body string
	waitFor(t, "the window to write peer.log", func() bool {
		b, err := os.ReadFile(logPath)
		if err != nil {
			return false
		}
		body = string(b)
		for _, k := range []string{"own=", "withdraw=", "afterwithdraw=", "republish=", "other=", "log=", "register=", "register_own=", "call_surface=", "inspect=", "mint=", "action="} {
			if !strings.Contains(body, k) {
				return false
			}
		}
		return true
	})
	for _, want := range []string{"socket=/run/aurora/bus.sock", "socket_alias=/run/aurora/bus.sock", "own=ok", "register_own=ok", "withdraw=ok", "afterwithdraw=0", "republish=ok", "other=not_permitted", "action=received"} {
		if !strings.Contains(body, want) {
			t.Fatalf("peer.log lacks %q:\n%s", want, body)
		}
	}
	// 3: the window cannot publish for a different app. Its own attempt was
	// refused, and the list it cannot widen stayed at one descriptor.
	if len(listSurfaces()) != 1 {
		t.Fatalf("a second surface reached the list: %v", listSurfaces())
	}
	// The window's own account of its first publish and its refusals, which is
	// the evidence for "it reached the socket" and "the foreign app was not
	// authorised" rather than the test asserting from the outside only.
	t.Logf("the window's peer.log:\n%s", body)
	for _, ban := range []string{"log=forbidden", "register=forbidden", "call_surface=forbidden", "inspect=forbidden", "mint=forbidden"} {
		if !strings.Contains(body, ban) {
			t.Fatalf("peer.log lacks %q:\n%s", ban, body)
		}
	}

	// 4: the publication ends with the window, not at a deadline of its own.
	if _, e := iv.Stop(invoke.StopRequest{Domain: res.Domain}); e != nil {
		t.Fatalf("stop: %+v", e)
	}
	waitFor(t, "the publication to disappear after the window exits", func() bool {
		return len(listSurfaces()) == 0
	})
}

// copyExecutable is copy-then-chmod, so the app image runs the exact binary
// the test was compiled as.
func copyExecutable(src, dst string) error {
	b, err := os.ReadFile(src)
	if err != nil {
		return err
	}
	return os.WriteFile(dst, b, 0o755)
}
