package service

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/antiartificial/aurora/bus/client"
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/bus/server"
	"github.com/antiartificial/aurora/controller/internal/capbus"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/invoke"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

const exportWinManifest = `[app]
id = "org.example.exporter"
name = "Exporter"
version = "1.0.0"
image_hash = "sha256:0000000000000000000000000000000000000000000000000000000000000000"
windowed = true
exec = "bin/exporter"
`

func TestExportRegistryVerbStagesRecordsProvenanceAndRefusesDomains(t *testing.T) {
	t.Setenv("XDG_RUNTIME_DIR", t.TempDir())
	domRoot := t.TempDir()
	t.Setenv("AURORA_DOMAINS_DIR", domRoot)

	appRoot := t.TempDir()
	appDir := filepath.Join(appRoot, "exporter")
	os.MkdirAll(filepath.Join(appDir, "bin"), 0o755)
	os.WriteFile(filepath.Join(appDir, "manifest.toml"), []byte(exportWinManifest), 0o644)
	os.WriteFile(filepath.Join(appDir, "bin", "exporter"), []byte("#!/bin/sh\n"), 0o755)

	fk := &domain.Fake{}
	var proc *domain.FakeProc
	var mu sync.Mutex
	fk.StartHook = func(p *domain.FakeProc) *domain.FakeProc { mu.Lock(); proc = p; mu.Unlock(); return p }

	e := start(t, fk, appRoot)
	e.inv.LaunchGrace = 50 * time.Millisecond
	cb := &capbus.Client{C: e.dial()}
	e.inv.Caps = cb
	defer func() {
		mu.Lock()
		if proc != nil {
			proc.Exit(0)
		}
		mu.Unlock()
		e.inv.Close()
	}()

	// Launch window via registry.launch@v1.
	rawLaunch, err := e.call(t, "registry.launch@v1", map[string]any{"app": "org.example.exporter"})
	if err != nil {
		t.Fatalf("launch: %v", err)
	}
	var lr invoke.LaunchResult
	if err := json.Unmarshal(rawLaunch, &lr); err != nil || !lr.OK || lr.Domain == "" {
		t.Fatalf("launch result: %s", rawLaunch)
	}

	// Place a regular file inside the window's domain data directory.
	dataDir := filepath.Join(domRoot, lr.Domain, "data")
	os.MkdirAll(dataDir, 0o700)
	os.WriteFile(filepath.Join(dataDir, "report.txt"), []byte("hello export"), 0o600)

	// Subscribe to provenance.exported.
	evSub := e.dial()
	if err := evSub.Subscribe(context.Background(), prov.TopicExported); err != nil {
		t.Fatal(err)
	}

	// Call registry.export@v1 from the session socket.
	rawExp, err := e.call(t, "registry.export@v1", map[string]any{
		"domain": lr.Domain,
		"path":   "/domain/data/report.txt",
		"mode":   "ro",
	})
	if err != nil {
		t.Fatalf("registry.export@v1 failed: %v", err)
	}
	var er invoke.ExportResult
	if err := json.Unmarshal(rawExp, &er); err != nil {
		t.Fatal(err)
	}
	if !er.OK || er.Verb != "registry.export@v1" || er.Effect != "external" || er.DerivedRights != "read" || er.Access != prov.AccessStaged || er.Cap == "" {
		t.Fatalf("export result = %+v", er)
	}
	gotBytes, err := os.ReadFile(er.StagedPath)
	if err != nil || string(gotBytes) != "hello export" {
		t.Fatalf("staged bytes = %q err=%v", gotBytes, err)
	}

	// Check bus.inspect@v1 reports access=staged, lease=false, rights=read.
	rawIns, err := e.cli.Control(context.Background(), "bus.inspect@v1", nil)
	if err != nil {
		t.Fatal(err)
	}
	var ins server.InspectReply
	json.Unmarshal(rawIns, &ins)
	foundCap := false
	for _, h := range ins.Handles {
		if h.ID == er.Cap {
			foundCap = true
			if h.Access != "staged" || h.Lease || h.Rights != "read" {
				t.Fatalf("inspect handle = %+v, want access=staged lease=false rights=read", h)
			}
		}
	}
	if !foundCap {
		t.Fatalf("staged cap %s missing from bus.inspect@v1", er.Cap)
	}

	// Check provenance.exported event arrived.
	select {
	case ev := <-evSub.Events():
		var rec prov.ExportRecord
		json.Unmarshal(ev.Payload, &rec)
		if rec.App != "org.example.exporter" || rec.Verb != "registry.export@v1" || rec.Effect != "external" ||
			rec.SourceObject != "file:/domain/data/report.txt" || rec.DerivedRights != "read" || rec.ExportID != er.ExportID || rec.Cap != er.Cap {
			t.Fatalf("provenance.exported = %+v", rec)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for provenance.exported")
	}

	// Loud refusals over the bus: write mode, multi-file, directory.
	for name, payload := range map[string]map[string]any{
		"write mode": {"domain": lr.Domain, "path": "/domain/data/report.txt", "mode": "rw"},
		"multi-file": {"domain": lr.Domain, "paths": []string{"/domain/data/report.txt", "/domain/data/other.txt"}},
		"directory":  {"domain": lr.Domain, "path": "/domain/data"},
	} {
		_, err := e.call(t, "registry.export@v1", payload)
		if err == nil {
			t.Errorf("%s: expected refusal, got success", name)
		}
	}

	// A confined domain cannot call registry.export@v1 directly.
	svc := &Service{Reg: e.inv.Reg, Inv: e.inv}
	_, domErr := svc.dispatch(proto.Envelope{
		From:    "domain:" + lr.Domain + ":00112233aabbccdd",
		Verb:    "registry.export@v1",
		Payload: []byte(`{"domain":"` + lr.Domain + `","path":"/domain/data/report.txt"}`),
	})
	if domErr == nil || domErr.Code != "not_permitted" || !strings.Contains(domErr.Msg, "session socket") {
		t.Fatalf("domain caller to registry.export@v1: got %+v, want not_permitted", domErr)
	}
	_ = client.ErrClosed
}
