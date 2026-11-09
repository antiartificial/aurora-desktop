package service

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/invoke"
)

const windowManifest = `[app]
id = "org.example.win"
name = "Win"
version = "1.0.0"
image_hash = "sha256:0000000000000000000000000000000000000000000000000000000000000000"
windowed = true
exec = "bin/win"
`

// launchedWindow starts one real launch against the fake domain runner and
// returns the invoker and the minted domain name. The process is left running.
func launchedWindow(t *testing.T) (*invoke.Invoker, string) {
	t.Helper()
	root := t.TempDir()
	dir := filepath.Join(root, "win")
	if err := os.MkdirAll(filepath.Join(dir, "bin"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "manifest.toml"), []byte(windowManifest), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "bin", "win"), []byte("#!/bin/sh\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	reg, skipped := apps.Load(root)
	if len(skipped) != 0 {
		t.Fatalf("skipped: %v", skipped)
	}
	iv := &invoke.Invoker{Reg: reg, Runner: &domain.Fake{}, Logf: t.Logf, LaunchGrace: 20 * time.Millisecond}
	t.Cleanup(iv.Close)
	res, e := iv.Launch(t.Context(), invoke.LaunchRequest{App: "org.example.win"})
	if e != nil {
		t.Fatal(e, e.Detail)
	}
	return iv, res.Domain
}

// A launched window's own surface is readable and publishable by that window,
// through the launch table, and no other app's is. The same rule is what
// surface.publish@v1, surface.withdraw@v1, registry.describe@v1 and ui.act@v1
// use, so this pins the one mapping.
func TestSurfaceCallerOwnsALaunchedWindow(t *testing.T) {
	iv, name := launchedWindow(t)
	s := &Service{Reg: iv.Reg, Inv: iv}
	from := "domain:" + name + ":00112233aabbccdd"

	if e := s.surfaceCaller(from, "org.example.win"); e != nil {
		t.Fatalf("the window was refused its own surface: %+v", e)
	}
	if e := s.surfaceCaller(from, "org.example.other"); e == nil || e.Code != "not_permitted" {
		t.Fatalf("the window was given another app's surface: %+v", e)
	}
	// A domain name that is nobody's window is refused, which is the case a
	// forged win-shaped name falls into.
	if s.ownedBy("win-not-a-launch-000000", "org.example.win") {
		t.Fatal("an unlaunched win-name was treated as the app's domain")
	}
}

// And once the window is gone the name must authorise nothing.
func TestSurfaceCallerForgetsAStoppedWindow(t *testing.T) {
	iv, name := launchedWindow(t)
	s := &Service{Reg: iv.Reg, Inv: iv}
	if _, e := iv.Stop(invoke.StopRequest{Domain: name}); e != nil {
		t.Fatal(e)
	}
	if s.ownedBy(name, "org.example.win") {
		t.Fatal("a stopped window's domain still authorises its surface")
	}
	if !strings.HasPrefix(name, "win-") {
		t.Fatalf("unexpected domain name %q", name)
	}
}
