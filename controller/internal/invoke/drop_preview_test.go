package invoke

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/domain"
)

type previewFixture struct {
	iv     *Invoker
	fk     *domain.Fake
	win    string
	proc   *domain.FakeProc
	path   string
	guest  string
	dropID string
}

func newPreviewFixture(t *testing.T, onRun func([]byte)) *previewFixture {
	t.Helper()
	root := t.TempDir()
	atlasDir := filepath.Join(root, "atlas")
	binDir := filepath.Join(atlasDir, "bin")
	if err := os.MkdirAll(binDir, 0o755); err != nil {
		t.Fatal(err)
	}
	declared := t.TempDir()
	manifest := strings.Replace(winManifest, "org.example.win", atlasPreviewApp, 1)
	manifest = strings.Replace(manifest, "Win", "Atlas", 1)
	manifest = strings.Replace(manifest, "id = \"org.example.win\"", "id = \""+atlasPreviewApp+"\"", 1)
	if err := os.WriteFile(filepath.Join(atlasDir, "manifest.toml"),
		[]byte(strings.Replace(manifest, "%s", declared, 1)), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(binDir, "win"), []byte("#!/bin/sh\n"), 0o755); err != nil {
		t.Fatal(err)
	}

	home := filepath.Join(root, "home")
	videos := filepath.Join(home, "Videos")
	if err := os.MkdirAll(videos, 0o755); err != nil {
		t.Fatal(err)
	}
	clip := filepath.Join(videos, "clip.mp4")
	if err := os.WriteFile(clip, []byte("synthetic test video"), 0o600); err != nil {
		t.Fatal(err)
	}
	decoderDir := filepath.Join(root, "ffmpeg")
	if err := os.MkdirAll(filepath.Join(decoderDir, "bin"), 0o755); err != nil {
		t.Fatal(err)
	}
	decoderManifest := `[app]
id = "org.aurora.ffmpeg"
name = "FFmpeg"
version = "0.1.0"
image_hash = "sha256:0000000000000000000000000000000000000000000000000000000000000000"

[capabilities]
paths = [{ path = "~/Videos", access = "read" }]

[types]
opens = ["video/mp4"]

[[verb]]
name = "frame.thumbnail@v1"
effect = "read"
require_isolation = true
accepts = ["video/mp4"]
capabilities = ["path:~/Videos"]
input = { at = "float?" }
`
	if err := os.WriteFile(filepath.Join(decoderDir, "manifest.toml"), []byte(decoderManifest), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(decoderDir, "run"), []byte("#!/bin/sh\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	reg, skipped := apps.Load(atlasDir, root)
	if len(skipped) != 0 {
		t.Fatalf("fixture manifests skipped: %+v", skipped)
	}
	fk := &domain.Fake{}
	var proc *domain.FakeProc
	var procMu sync.Mutex
	fk.StartHook = func(p *domain.FakeProc) *domain.FakeProc {
		procMu.Lock()
		proc = p
		procMu.Unlock()
		return p
	}
	if onRun != nil {
		fk.OnRun = func(_ []string, stdin []byte) domain.Result {
			onRun(append([]byte(nil), stdin...))
			return domain.Result{Stdout: []byte(`{"ok":true,"format":"rgba8","width":1,"height":1,"duration":2,"frame_seconds":1.2,"rgba":"AQIDBA=="}`)}
		}
	}
	iv := &Invoker{
		Reg: reg, Runner: fk, Home: home,
		Tickets:     &Tickets{Key: []byte(strings.Repeat("k", 32))},
		LaunchGrace: 100 * time.Millisecond, Logf: t.Logf,
	}
	launch, launchErr := iv.Launch(t.Context(), LaunchRequest{App: atlasPreviewApp})
	if launchErr != nil {
		t.Fatalf("launch Atlas: %v", launchErr)
	}
	// Every test uses the same exact regular-file drop, so the ordinary file drop
	// itself does not require approval; preview parsing is the separate decision.
	drop, dropErr := iv.Drop(t.Context(), DropRequest{Domain: launch.Domain, Paths: []string{clip}})
	if dropErr != nil {
		t.Fatalf("drop clip: %v", dropErr)
	}
	if len(drop.Grants) != 1 {
		t.Fatalf("drop grants: %+v", drop.Grants)
	}
	t.Cleanup(func() {
		procMu.Lock()
		p := proc
		procMu.Unlock()
		if p != nil {
			p.Exit(0)
		}
		iv.Close()
	})
	return &previewFixture{iv: iv, fk: fk, win: launch.Domain, proc: proc,
		path: clip, guest: drop.Grants[0].Guest, dropID: drop.Grants[0].ID}
}

func TestPreviewDroppedApprovesExactFileForDecoderAndForwardsTimestamp(t *testing.T) {
	var got struct {
		Input string `json:"input"`
		Args  struct {
			At float64 `json:"at"`
		} `json:"args"`
	}
	f := newPreviewFixture(t, func(stdin []byte) {
		if err := json.Unmarshal(stdin, &got); err != nil {
			t.Errorf("decode decoder request: %v", err)
		}
	})
	f.iv.Approvals = &Approver{AutoApprove: true}
	at := 1.2
	result, err := f.iv.PreviewDropped(t.Context(), f.win, atlasPreviewApp,
		DroppedPreviewRequest{GuestPath: f.guest, Kind: "video", AtSeconds: &at})
	if err != nil {
		t.Fatalf("preview: %v (%s)", err, err.Detail)
	}
	if result == nil || !result.OK || !result.Isolated {
		t.Fatalf("preview result: %+v", result)
	}
	if got.Input != f.path || got.Args.At != at {
		t.Fatalf("decoder got input=%q at=%v, want exact dropped file %q at %v", got.Input, got.Args.At, f.path, at)
	}
	if strings.Contains(string(result.Result), f.path) || strings.Contains(result.Log, f.path) {
		t.Fatalf("host path leaked in preview reply: %+v", result)
	}

	// Approval is remembered only for this live drop, while each decode gets a
	// fresh ticket. A second call should run without another prompt.
	result, err = f.iv.PreviewDropped(t.Context(), f.win, atlasPreviewApp,
		DroppedPreviewRequest{GuestPath: f.guest, Kind: "video", AtSeconds: &at})
	if err != nil || result == nil || !result.OK {
		t.Fatalf("second preview with live approval: result=%+v err=%v", result, err)
	}
	if err := f.iv.ReleaseDrop(f.win, "1"); err != nil {
		t.Fatalf("release drop: %v", err)
	}
	if _, err := f.iv.PreviewDropped(t.Context(), f.win, atlasPreviewApp,
		DroppedPreviewRequest{GuestPath: f.guest, Kind: "video", AtSeconds: &at}); err == nil || err.Code != "no_such_drop" {
		t.Fatalf("preview after release: %v, want no_such_drop", err)
	}
}

func TestPreviewOfOneDropDoesNotBlockReleaseOfAnother(t *testing.T) {
	started := make(chan struct{})
	finish := make(chan struct{})
	f := newPreviewFixture(t, func([]byte) {
		close(started)
		<-finish
	})
	f.iv.Approvals = &Approver{AutoApprove: true}

	other, e := f.iv.Drop(t.Context(), DropRequest{Domain: f.win, Paths: []string{photo(t)}})
	if e != nil || len(other.Grants) != 1 {
		t.Fatalf("drop second file: %+v %v", other, e)
	}

	previewDone := make(chan *Error, 1)
	go func() {
		_, err := f.iv.PreviewDropped(t.Context(), f.win, atlasPreviewApp,
			DroppedPreviewRequest{GuestPath: f.guest, Kind: "video"})
		previewDone <- err
	}()
	select {
	case <-started:
	case <-time.After(2 * time.Second):
		close(finish)
		t.Fatal("decoder did not start")
	}

	releaseDone := make(chan *Error, 1)
	go func() { releaseDone <- f.iv.ReleaseDrop(f.win, other.Grants[0].ID) }()
	select {
	case err := <-releaseDone:
		if err != nil {
			close(finish)
			t.Fatalf("release unrelated drop: %v", err)
		}
	case <-time.After(500 * time.Millisecond):
		close(finish)
		<-previewDone
		select {
		case <-releaseDone:
		case <-time.After(2 * time.Second):
		}
		t.Fatal("a decoder holding one drop blocked release of another")
	}

	sameReleaseDone := make(chan *Error, 1)
	go func() { sameReleaseDone <- f.iv.ReleaseDrop(f.win, f.dropID) }()
	select {
	case err := <-sameReleaseDone:
		t.Fatalf("release of the file being decoded returned too early: %v", err)
	case <-time.After(50 * time.Millisecond):
	}
	close(finish)
	if err := <-previewDone; err != nil {
		t.Fatalf("preview: %v", err)
	}
	if err := <-sameReleaseDone; err != nil {
		t.Fatalf("release decoded drop: %v", err)
	}
}

func TestPreviewDroppedDenialDoesNotRunDecoderOrLeakHostPath(t *testing.T) {
	f := newPreviewFixture(t, nil)
	reqs := make(chan ApprovalRequest, 1)
	f.iv.Publish = func(topic string, payload []byte) error {
		if topic == TopicRequested {
			var req ApprovalRequest
			if err := json.Unmarshal(payload, &req); err != nil {
				return err
			}
			reqs <- req
		}
		return nil
	}
	f.iv.Approvals = &Approver{Timeout: 2 * time.Second}
	type outcome struct {
		result *Result
		err    *Error
	}
	done := make(chan outcome, 1)
	go func() {
		result, err := f.iv.PreviewDropped(context.Background(), f.win, atlasPreviewApp,
			DroppedPreviewRequest{GuestPath: f.guest, Kind: "video"})
		done <- outcome{result, err}
	}()
	var req ApprovalRequest
	select {
	case req = <-reqs:
	case <-time.After(2 * time.Second):
		t.Fatal("preview did not ask for decoder approval")
	}
	if req.App != "org.aurora.ffmpeg" || req.DomainName != f.win || req.Verb != "frame.thumbnail@v1" ||
		req.Effect != "external" || len(req.Grants) != 1 || req.Grants[0].Path != f.path ||
		req.Grants[0].Mode != "ro" || req.Grants[0].Source != "powerbox" {
		t.Fatalf("approval did not identify exact read-only decoder access: %+v", req)
	}
	if err := f.iv.Approvals.Decide(req.RequestID, Deny, "operator"); err != nil {
		t.Fatal(err)
	}
	got := <-done
	if got.result != nil || got.err == nil || got.err.Code != "approval_denied" {
		t.Fatalf("denied preview: result=%+v err=%v", got.result, got.err)
	}
	if strings.Contains(got.err.Error()+got.err.Detail, f.path) {
		t.Fatalf("host path leaked in denial: %+v", got.err)
	}
	for _, call := range f.fk.Log() {
		if strings.HasPrefix(call, "run ") && strings.Contains(call, "org-aurora-ffmpeg") {
			t.Fatalf("decoder ran despite denial: %s", call)
		}
	}
}
