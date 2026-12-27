package invoke

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/antiartificial/aurora/bus/client"
	"github.com/antiartificial/aurora/bus/server"
	contract "github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/capbus"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/prov"
	"github.com/antiartificial/aurora/controller/ticket"
)

// blockingRunner wraps domain.Fake so Run respects ctx cancellation and
// records Terminate calls.
type blockingRunner struct {
	*domain.Fake
	mu         sync.Mutex
	terminated []string
	onRunCtx   func(ctx context.Context, argv []string, stdin []byte) (domain.Result, error)
}

func (b *blockingRunner) Run(ctx context.Context, name string, argv []string, stdin []byte) (domain.Result, error) {
	if b.onRunCtx != nil {
		return b.onRunCtx(ctx, argv, stdin)
	}
	return b.Fake.Run(ctx, name, argv, stdin)
}

func (b *blockingRunner) Terminate(name string) error {
	b.mu.Lock()
	b.terminated = append(b.terminated, name)
	b.mu.Unlock()
	return nil
}

func (b *blockingRunner) wasTerminated(name string) bool {
	b.mu.Lock()
	defer b.mu.Unlock()
	for _, n := range b.terminated {
		if n == name {
			return true
		}
	}
	return false
}

// makeCustomApp writes a temporary app manifest + executable for batch/external tests.
func makeCustomApp(t *testing.T, tomlBody string) *apps.Registry {
	t.Helper()
	root := t.TempDir()
	appDir := filepath.Join(root, "app")
	if err := os.MkdirAll(appDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(appDir, "manifest.toml"), []byte(tomlBody), 0o644); err != nil {
		t.Fatal(err)
	}
	exe := filepath.Join(appDir, "run")
	if err := os.WriteFile(exe, []byte("#!/bin/sh\nexit 0\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	reg, skipped := apps.Load(root)
	if len(skipped) != 0 {
		t.Fatalf("skipped manifests: %v", skipped)
	}
	return reg
}

const batchAndExternalManifest = `[app]
id = "org.aurora.batch"
name = "Batch"
version = "1.0.0"
image_hash = "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

[capabilities]
network = ["api.example.com"]
[[capabilities.paths]]
path = "~/Pictures"
access = "write"

[[verb]]
name = "pack@v1"
summary = "Pack multiple images"
effect = "write"
cardinality = "many"
accepts = ["image/png"]

[[verb]]
name = "single@v1"
summary = "Single image"
effect = "write"
accepts = ["image/png"]

[[verb]]
name = "upload@v1"
summary = "Upload images externally"
effect = "external"
cardinality = "many"
accepts = ["image/png"]
capabilities = ["net:api.example.com"]

[[verb]]
name = "wipe@v1"
summary = "Destructively wipe"
effect = "destructive"
accepts = ["image/png"]
capabilities = ["path:~/Pictures"]
`

func TestCancelWriteSingleFileCleanDiscard(t *testing.T) {
	inv, fk, dir, _, _ := setup(t)
	startedCh := make(chan prov.InvokeStartedEvent, 1)
	cancelledCh := make(chan prov.InvokeCancelledEvent, 1)
	inv.Publish = func(topic string, p []byte) error {
		switch topic {
		case prov.TopicInvokeStarted:
			var ev prov.InvokeStartedEvent
			json.Unmarshal(p, &ev)
			startedCh <- ev
		case prov.TopicInvokeCancelled:
			var ev prov.InvokeCancelledEvent
			json.Unmarshal(p, &ev)
			cancelledCh <- ev
		}
		return nil
	}
	br := &blockingRunner{Fake: fk}
	br.onRunCtx = func(ctx context.Context, _ []string, stdin []byte) (domain.Result, error) {
		var rq struct{ Output string }
		json.Unmarshal(stdin, &rq)
		os.WriteFile(rq.Output, []byte("partial"), 0o644)
		<-ctx.Done()
		return domain.Result{}, ctx.Err()
	}
	inv.Runner = br

	in := putPNG(t, dir, "in.png")
	out := filepath.Join(dir, "out.png")
	done := make(chan *Error, 1)
	go func() {
		_, e := inv.InvokeWithID(context.Background(), "req-write-1", contract.Request{
			App: "org.aurora.demo", Verb: "copy@v1", Input: in, Output: out,
		})
		done <- e
	}()

	var st prov.InvokeStartedEvent
	select {
	case st = <-startedCh:
	case <-time.After(3 * time.Second):
		t.Fatal("no invoke.started published")
	}
	if st.RequestID != "req-write-1" || st.App != "org.aurora.demo" || st.Verb != "copy@v1" || st.Effect != "write" || st.State != prov.StateRunning || !reflect.DeepEqual(st.Inputs, []string{in}) {
		t.Fatalf("started event: %+v", st)
	}

	cres, cerr := inv.Cancel(context.Background(), "req-write-1")
	if cerr != nil {
		t.Fatalf("Cancel failed: %+v", cerr)
	}
	if !cres.OK || !cres.Clean || cres.CancelSemantics != "clean_discard" || cres.State != prov.StateCancelled || cres.Committed != "" {
		t.Fatalf("CancelResult: %+v", cres)
	}
	if !br.wasTerminated(DomainName("org.aurora.demo")) {
		t.Fatal("expected Terminate to be called on running domain")
	}
	if _, err := os.Stat(out); !os.IsNotExist(err) {
		t.Fatalf("partial output file was not discarded: err=%v", err)
	}

	select {
	case ev := <-cancelledCh:
		if ev.RequestID != "req-write-1" || !ev.Clean || ev.CancelSemantics != "clean_discard" || ev.State != prov.StateCancelled {
			t.Fatalf("cancelled event: %+v", ev)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("no invoke.cancelled published")
	}

	if invErr := <-done; invErr == nil || invErr.Code != "cancelled" {
		t.Fatalf("invoke error: %+v", invErr)
	}

	// Cancelling again returns not_running.
	if _, e := inv.Cancel(context.Background(), "req-write-1"); e == nil || e.Code != "not_running" {
		t.Fatalf("second cancel: %+v", e)
	}
	if _, e := inv.Cancel(context.Background(), ""); e == nil || e.Code != "bad_request" {
		t.Fatalf("empty cancel: %+v", e)
	}
}

func TestCancelSemanticsDirAndExternal(t *testing.T) {
	reg := makeCustomApp(t, batchAndExternalManifest)
	dir, _ := filepath.EvalSymlinks(t.TempDir())
	in1 := putPNG(t, dir, "a.png")
	in2 := putPNG(t, dir, "b.png")
	outDir := filepath.Join(dir, "out-dir")
	os.MkdirAll(outDir, 0o755)
	partialFile := filepath.Join(outDir, "a-out.png")

	t.Run("partial_dir leaves directory untouched", func(t *testing.T) {
		fk := &domain.Fake{}
		br := &blockingRunner{Fake: fk}
		br.onRunCtx = func(ctx context.Context, _ []string, _ []byte) (domain.Result, error) {
			os.WriteFile(partialFile, []byte("written"), 0o644)
			<-ctx.Done()
			return domain.Result{}, ctx.Err()
		}
		started := make(chan struct{}, 1)
		inv := &Invoker{
			Reg: reg, Runner: br, Logf: t.Logf,
			Publish: func(topic string, _ []byte) error {
				if topic == prov.TopicInvokeStarted {
					started <- struct{}{}
				}
				return nil
			},
			SetProvenance: func(string, prov.Record) error { return nil },
		}
		done := make(chan *Error, 1)
		go func() {
			_, e := inv.InvokeWithID(context.Background(), "req-dir", contract.Request{
				App: "org.aurora.batch", Verb: "pack@v1", Inputs: []string{in1, in2}, Output: outDir,
			})
			done <- e
		}()
		<-started
		cres, cerr := inv.Cancel(context.Background(), "req-dir")
		if cerr != nil {
			t.Fatal(cerr)
		}
		if cres.Clean || cres.CancelSemantics != "partial_dir" || !strings.Contains(cres.Note, "cancelling is not undoing") {
			t.Fatalf("dir cancel result: %+v", cres)
		}
		if _, err := os.Stat(partialFile); err != nil {
			t.Fatalf("output dir file should remain untouched: %v", err)
		}
		if e := <-done; e == nil || e.Code != "cancelled" {
			t.Fatalf("invoke err: %+v", e)
		}
	})

	t.Run("external cancel reports irreversible_external", func(t *testing.T) {
		fk := &domain.Fake{}
		br := &blockingRunner{Fake: fk}
		br.onRunCtx = func(ctx context.Context, _ []string, _ []byte) (domain.Result, error) {
			<-ctx.Done()
			return domain.Result{}, ctx.Err()
		}
		started := make(chan struct{}, 1)
		inv := &Invoker{
			Reg: reg, Runner: br, Logf: t.Logf,
			Approvals: &Approver{AutoApprove: true},
			Publish: func(topic string, _ []byte) error {
				if topic == prov.TopicInvokeStarted {
					started <- struct{}{}
				}
				return nil
			},
			SetProvenance: func(string, prov.Record) error { return nil },
		}
		done := make(chan *Error, 1)
		go func() {
			_, e := inv.InvokeWithID(context.Background(), "req-ext", contract.Request{
				App: "org.aurora.batch", Verb: "upload@v1", Inputs: []string{in1}, Output: filepath.Join(dir, "receipt.json"),
			})
			done <- e
		}()
		<-started
		cres, cerr := inv.Cancel(context.Background(), "req-ext")
		if cerr != nil {
			t.Fatal(cerr)
		}
		if cres.Clean || cres.CancelSemantics != "irreversible_external" || cres.Committed != "external" || !strings.Contains(cres.Note, "cancelling is not undoing") {
			t.Fatalf("external cancel result: %+v", cres)
		}
		<-done
	})
}

func TestExternalVerbSetsCommittedExternal(t *testing.T) {
	reg := makeCustomApp(t, batchAndExternalManifest)
	dir, _ := filepath.EvalSymlinks(t.TempDir())
	in1 := putPNG(t, dir, "a.png")
	out := filepath.Join(dir, "receipt.json")
	fk := &domain.Fake{OnRun: writeOut}
	var published prov.Record
	inv := &Invoker{
		Reg: reg, Runner: fk, Logf: t.Logf,
		Approvals: &Approver{AutoApprove: true},
		Publish: func(topic string, p []byte) error {
			if topic == prov.Topic {
				json.Unmarshal(p, &published)
			}
			return nil
		},
		SetProvenance: func(string, prov.Record) error { return nil },
	}
	res, e := inv.Invoke(context.Background(), contract.Request{
		App: "org.aurora.batch", Verb: "upload@v1", Input: in1, Output: out,
	})
	if e != nil {
		t.Fatal(e)
	}
	if res.Committed != "external" || res.Provenance == nil || res.Provenance.Committed != "external" || published.Committed != "external" {
		t.Fatalf("expected committed=external, got res=%q prov=%+v pub=%+v", res.Committed, res.Provenance, published)
	}
}

func TestBatchInputsCardinalityTicketsAndCapVerify(t *testing.T) {
	reg := makeCustomApp(t, batchAndExternalManifest)
	dir, _ := filepath.EvalSymlinks(t.TempDir())
	in1 := putPNG(t, dir, "1.png")
	in2 := putPNG(t, dir, "2.png")
	in3 := putPNG(t, dir, "3.png")
	out := filepath.Join(dir, "bundle.png")

	// Start a real in-process busd so capbus.Client.Verify verifies every input's ro handle!
	sockDir, err := os.MkdirTemp("", "capbatch")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(sockDir) })
	sock := filepath.Join(sockDir, "b.sock")
	srv, err := server.New(server.Config{SocketPath: sock, DataDir: filepath.Join(sockDir, "log")})
	if err != nil {
		t.Fatal(err)
	}
	go srv.Serve()
	t.Cleanup(func() { srv.Close() })
	var cli *client.Client
	for i := 0; i < 100; i++ {
		if cli, err = client.Dial(sock); err == nil {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if cli == nil {
		t.Fatalf("dial busd: %v", err)
	}
	t.Cleanup(func() { cli.Close() })
	cb := &capbus.Client{C: cli}

	var gotStdin []byte
	fk := &domain.Fake{OnRun: func(argv []string, stdin []byte) domain.Result {
		gotStdin = append([]byte(nil), stdin...)
		return writeOut(argv, stdin)
	}}
	now := time.Unix(2_000_000, 0)
	inv := &Invoker{
		Reg: reg, Runner: fk, Logf: t.Logf, Caps: cb,
		RequirePowerbox: true,
		Tickets:         &Tickets{Key: tkey, Now: func() time.Time { return now }},
		SetProvenance:   func(string, prov.Record) error { return nil },
	}

	// Single-cardinality verb refuses multiple inputs loudly.
	if _, e := inv.Invoke(context.Background(), contract.Request{
		App: "org.aurora.batch", Verb: "single@v1", Inputs: []string{in1, in2}, Output: out,
	}); e == nil || e.Code != "too_many_inputs" {
		t.Fatalf("expected too_many_inputs, got %+v", e)
	}
	if len(fk.Calls) != 0 {
		t.Fatalf("domain touched on rejected batch: %v", fk.Calls)
	}

	// Duplicate input path refused.
	if _, e := inv.Invoke(context.Background(), contract.Request{
		App: "org.aurora.batch", Verb: "pack@v1", Inputs: []string{in1, in1}, Output: out,
	}); e == nil || e.Code != "bad_request" {
		t.Fatalf("expected duplicate input refusal, got %+v", e)
	}

	mint := func(path, mode string) string {
		tok, err := ticket.Mint(tkey, ticket.Claims{Path: path, Mode: mode, App: "org.aurora.batch", Verb: "pack@v1"}, now, time.Minute)
		if err != nil {
			t.Fatal(err)
		}
		return tok
	}

	// Missing one ticket under RequirePowerbox is refused.
	if _, e := inv.Invoke(context.Background(), contract.Request{
		App: "org.aurora.batch", Verb: "pack@v1", Inputs: []string{in1, in2}, Output: out,
		InputTickets: []string{mint(in1, "ro")}, OutputTicket: mint(out, "rw"),
	}); e == nil || e.Code != "powerbox_required" {
		t.Fatalf("expected powerbox_required when second input unticketed, got %+v", e)
	}

	// Full batch with one ticket per input + output ticket succeeds.
	res, e := inv.Invoke(context.Background(), contract.Request{
		App: "org.aurora.batch", Verb: "pack@v1",
		Inputs:       []string{in1, in2, in3},
		InputTickets: []string{mint(in1, "ro"), mint(in2, "ro"), mint(in3, "ro")},
		Output:       out,
		OutputTicket: mint(out, "rw"),
	})
	if e != nil {
		t.Fatalf("batch invoke failed: %+v", e)
	}
	// Check stdin carries all inputs.
	var payload struct {
		Input  string   `json:"input"`
		Inputs []string `json:"inputs"`
		Output string   `json:"output"`
	}
	if err := json.Unmarshal(gotStdin, &payload); err != nil {
		t.Fatal(err)
	}
	if payload.Input != in1 || !reflect.DeepEqual(payload.Inputs, []string{in1, in2, in3}) || payload.Output != out {
		t.Fatalf("stdin payload: %+v", payload)
	}
	// Check all 3 ro grants + 1 rw grant were granted, classified powerbox, and minted caps.
	if len(res.Grants) != 4 {
		t.Fatalf("want 4 grants, got %+v", res.Grants)
	}
	for i, wantPath := range []string{in1, in2, in3} {
		g := res.Grants[i]
		if g.Path != wantPath || g.Mode != "ro" || g.Source != prov.SourcePowerbox || g.Cap == "" {
			t.Fatalf("grant[%d] = %+v, want ro/powerbox/cap for %s", i, g, wantPath)
		}
	}
	if !reflect.DeepEqual(res.Provenance.Inputs, []string{in1, in2, in3}) {
		t.Fatalf("provenance inputs: %v", res.Provenance.Inputs)
	}

	// VerifyCaps verifies every input grant handle.
	rep, err := inv.VerifyCaps(*res.Provenance)
	if err != nil {
		t.Fatal(err)
	}
	if rep.Status != prov.StatusVerified || len(rep.Caps) != 4 {
		t.Fatalf("cap verify report: %+v", rep)
	}
	// Tampering with any input's path fails verification.
	tampered := *res.Provenance
	tampered.Grants = append([]prov.Grant(nil), res.Provenance.Grants...)
	tampered.Grants[2].Path = filepath.Join(dir, "forged.png")
	rep2, err := inv.VerifyCaps(tampered)
	if err != nil {
		t.Fatal(err)
	}
	if rep2.Status != prov.StatusNotVerified {
		t.Fatalf("tampered 3rd input should fail verification, got %+v", rep2)
	}
}

func TestEffectPreviewFilesDirsAndApprovalAttachment(t *testing.T) {
	dir, _ := filepath.EvalSymlinks(t.TempDir())
	f1 := filepath.Join(dir, "a.bin")
	f2 := filepath.Join(dir, "b.bin")
	os.WriteFile(f1, make([]byte, 2048), 0o644)
	os.WriteFile(f2, make([]byte, 3072), 0o644)
	newOut := filepath.Join(dir, "out.bin")

	got := effectPreview([]prov.Grant{
		{Path: f1, Mode: "ro", Source: prov.SourceGesture},
		{Path: f2, Mode: "ro", Source: prov.SourceGesture},
		{Path: newOut, Mode: "rw", Source: prov.SourceGesture},
	})
	if !strings.Contains(got, "2 files") || !strings.Contains(got, "5.0 KiB") || !strings.Contains(got, "under ro grant") || !strings.Contains(got, "1 new output file under rw grant") {
		t.Fatalf("unexpected file preview: %q", got)
	}

	sub := filepath.Join(dir, "tree")
	os.MkdirAll(filepath.Join(sub, "nested"), 0o755)
	os.WriteFile(filepath.Join(sub, "x.txt"), []byte("hello"), 0o644)
	os.WriteFile(filepath.Join(sub, "nested", "y.txt"), []byte("world!"), 0o644)
	gotDir := effectPreview([]prov.Grant{{Path: sub, Mode: "ro", Source: prov.SourceGesture}})
	if !strings.Contains(gotDir, "directory grant covering 2 files") || !strings.Contains(gotDir, "11 B") {
		t.Fatalf("unexpected dir preview: %q", gotDir)
	}

	// Verify ApprovalRequest carries EffectPreview on the bus approval route.
	inv, adir, _, reqs, _ := withApprover(t)
	req := gesture(t, adir)
	done := invokeAsync(inv, req)
	ar := waitReq(t, reqs)
	if !strings.Contains(ar.EffectPreview, "1 file") || !strings.Contains(ar.EffectPreview, "under ro grant") {
		t.Fatalf("ApprovalRequest.EffectPreview = %q", ar.EffectPreview)
	}
	inv.Approvals.Decide(ar.RequestID, Deny, "uid1000:test")
	<-done
}
