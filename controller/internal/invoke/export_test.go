package invoke

import (
	"bufio"
	"context"
	"encoding/json"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/bus/server"
	"github.com/antiartificial/aurora/contracts/object"
	"github.com/antiartificial/aurora/controller/internal/capbus"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

func exportEnv(t *testing.T, withBus bool) (iv *Invoker, fk *domain.Fake, win string, dataDir string, d *capDaemon, end func()) {
	t.Helper()
	t.Setenv("XDG_RUNTIME_DIR", t.TempDir())
	domRoot := t.TempDir()
	t.Setenv("AURORA_DOMAINS_DIR", domRoot)

	iv, fk, _ = winInvoker(t, true)
	iv.Tickets = &Tickets{Key: []byte(strings.Repeat("k", 32))}
	if withBus {
		d = startDaemon(t)
		iv.Caps = &capbus.Client{C: d.dial()}
	}
	var proc *domain.FakeProc
	var mu sync.Mutex
	fk.StartHook = func(p *domain.FakeProc) *domain.FakeProc { mu.Lock(); proc = p; mu.Unlock(); return p }
	res, e := iv.Launch(t.Context(), LaunchRequest{App: "org.example.win"})
	if e != nil {
		t.Fatal(e, e.Detail)
	}
	dataDir = filepath.Join(domRoot, res.Domain, "data")
	if err := os.MkdirAll(dataDir, 0o700); err != nil {
		t.Fatal(err)
	}
	return iv, fk, res.Domain, dataDir, d, func() {
		mu.Lock()
		proc.Exit(0)
		mu.Unlock()
		iv.Close()
	}
}

func TestExportSingleFileStagesDerivesStagedCapAndLogsProvenance(t *testing.T) {
	iv, _, win, dataDir, d, end := exportEnv(t, true)
	defer end()

	note := filepath.Join(dataDir, "note.txt")
	if err := os.WriteFile(note, []byte("exported bytes\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	sub := d.dial()
	if err := sub.Subscribe(context.Background(), prov.TopicExported); err != nil {
		t.Fatal(err)
	}

	res, e := iv.Export(t.Context(), ExportRequest{Domain: win, Path: "/domain/data/note.txt"})
	if e != nil {
		t.Fatalf("export failed: %v (%s)", e, e.Detail)
	}
	if !res.OK || res.App != "org.example.win" || res.Domain != win || res.Verb != ExportVerb || res.Effect != "external" {
		t.Fatalf("unexpected export result: %+v", res)
	}
	if res.SourceObject != "file:/domain/data/note.txt" || res.DerivedRights != "read" || res.Access != prov.AccessStaged || res.Cap == "" || res.TTLSeconds <= 0 {
		t.Fatalf("unexpected authority fields: %+v", res)
	}
	wantPrefix := filepath.Join(os.Getenv("XDG_RUNTIME_DIR"), "aurora", "exports", res.ExportID) + string(filepath.Separator)
	if !strings.HasPrefix(res.StagedPath, wantPrefix) || filepath.Base(res.StagedPath) != "note.txt" {
		t.Fatalf("staged path = %q, want prefix %q", res.StagedPath, wantPrefix)
	}
	if strings.Contains(res.StagedPath, dataDir) {
		t.Fatalf("staged path leaked domain storage path: %q", res.StagedPath)
	}
	// Check permissions (dir 0700, file 0400) and exact bytes.
	if st, err := os.Stat(filepath.Dir(res.StagedPath)); err != nil || st.Mode().Perm() != 0o700 {
		t.Fatalf("staging dir mode = %v err=%v, want 0700", st, err)
	}
	if st, err := os.Stat(res.StagedPath); err != nil || st.Mode().Perm() != 0o400 {
		t.Fatalf("staged file mode = %v err=%v, want 0400", st, err)
	}
	gotBytes, err := os.ReadFile(res.StagedPath)
	if err != nil || string(gotBytes) != "exported bytes\n" {
		t.Fatalf("staged bytes = %q err=%v", gotBytes, err)
	}

	// Verify daemon capability table: derived handle is staged, read-only, never a lease, parent is file:/domain/data.
	probe := d.dial()
	handles := d.handles(probe)
	var dataRow, stagedRow *server.InspectHandle
	for i := range handles {
		h := handles[i]
		if h.Resource == "file:/domain/data" && h.Parent == "" {
			dataRow = &h
		}
		if h.ID == res.Cap {
			stagedRow = &h
		}
	}
	if dataRow == nil || dataRow.Rights != "grant,read,write" || dataRow.Access != "mounted" {
		t.Fatalf("domain data root handle = %+v, want grant,read,write mounted", dataRow)
	}
	if stagedRow == nil || stagedRow.Rights != "read" || stagedRow.Access != "staged" || stagedRow.Lease || stagedRow.Parent != dataRow.ID {
		t.Fatalf("staged derived handle = %+v, want read staged lease=false parent=%s", stagedRow, dataRow.ID)
	}

	// Verify non-ephemeral provenance.exported event delivered AND stored in bus log.
	select {
	case ev := <-sub.Events():
		var rec prov.ExportRecord
		if err := json.Unmarshal(ev.Payload, &rec); err != nil {
			t.Fatal(err)
		}
		if rec.App != "org.example.win" || rec.Verb != ExportVerb || rec.Effect != "external" ||
			rec.SourceObject != "file:/domain/data/note.txt" || rec.DerivedRights != "read" ||
			rec.ExportID != res.ExportID || rec.Cap != res.Cap || rec.TTLSeconds != res.TTLSeconds || rec.Access != prov.AccessStaged {
			t.Fatalf("provenance.exported event = %+v", rec)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("no provenance.exported event received")
	}

	rawLog, err := probe.Control(context.Background(), "bus.log@v1", map[string]any{"topic": prov.TopicExported, "limit": 10})
	if err != nil {
		t.Fatal(err)
	}
	var logReply struct{ Messages []proto.Envelope }
	if err := json.Unmarshal(rawLog, &logReply); err != nil || len(logReply.Messages) == 0 {
		t.Fatalf("provenance.exported not recorded in non-ephemeral bus log: %s", rawLog)
	}
}

func TestExportFromActiveDropCopiesNeverMapsHostPath(t *testing.T) {
	iv, _, win, _, d, end := exportEnv(t, true)
	defer end()

	hostFile := photo(t)
	if err := os.WriteFile(hostFile, []byte("dropped-image"), 0o600); err != nil {
		t.Fatal(err)
	}
	dr, de := iv.Drop(t.Context(), DropRequest{Domain: win, Paths: []string{hostFile}})
	if de != nil || len(dr.Grants) != 1 {
		t.Fatalf("drop: %v %+v", de, dr)
	}
	res, e := iv.Export(t.Context(), ExportRequest{Domain: win, Path: dr.Grants[0].Guest})
	if e != nil {
		t.Fatalf("re-export of dropped file failed: %v (%s)", e, e.Detail)
	}
	if res.StagedPath == hostFile || !strings.HasPrefix(res.StagedPath, filepath.Join(os.Getenv("XDG_RUNTIME_DIR"), "aurora", "exports")) {
		t.Fatalf("re-export must stage a copy, not map back to host path %q: got %q", hostFile, res.StagedPath)
	}
	got, err := os.ReadFile(res.StagedPath)
	if err != nil || string(got) != "dropped-image" {
		t.Fatalf("staged drop content = %q err=%v", got, err)
	}
	probe := d.dial()
	found := false
	for _, h := range d.handles(probe) {
		if h.ID == res.Cap {
			found = true
			if h.Access != "staged" || h.Rights != "read" || h.Lease || h.Parent != dr.Grants[0].Cap {
				t.Fatalf("derived handle from drop = %+v, want parent=%s read staged", h, dr.Grants[0].Cap)
			}
		}
	}
	if !found {
		t.Fatalf("staged handle %s not found in daemon", res.Cap)
	}
}

func TestExportRefusesInvalidInputsLoudly(t *testing.T) {
	iv, _, win, dataDir, _, end := exportEnv(t, false)
	defer end()

	realFile := filepath.Join(dataDir, "ok.txt")
	os.WriteFile(realFile, []byte("ok"), 0o600)
	subDir := filepath.Join(dataDir, "subdir")
	os.MkdirAll(subDir, 0o700)
	os.WriteFile(filepath.Join(subDir, "inside.txt"), []byte("in"), 0o600)
	symLeaf := filepath.Join(dataDir, "link.txt")
	os.Symlink(realFile, symLeaf)
	symDir := filepath.Join(dataDir, "symdir")
	os.Symlink(subDir, symDir)
	fifo := filepath.Join(dataDir, "pipe")
	if err := syscall.Mkfifo(fifo, 0o600); err != nil {
		t.Fatal(err)
	}

	cases := []struct {
		name string
		req  ExportRequest
		code string
	}{
		{"write mode rw", ExportRequest{Domain: win, Path: "/domain/data/ok.txt", Mode: "rw"}, "write_export_refused"},
		{"write mode write", ExportRequest{Domain: win, Path: "/domain/data/ok.txt", Mode: "write"}, "write_export_refused"},
		{"multi-file paths", ExportRequest{Domain: win, Paths: []string{"/domain/data/ok.txt", "/domain/data/subdir/inside.txt"}}, "multi_file_refused"},
		{"path and paths together", ExportRequest{Domain: win, Path: "/domain/data/ok.txt", Paths: []string{"/domain/data/ok.txt"}}, "multi_file_refused"},
		{"empty path", ExportRequest{Domain: win}, "bad_request"},
		{"domain data root directory", ExportRequest{Domain: win, Path: "/domain/data"}, "directory_refused"},
		{"subdirectory", ExportRequest{Domain: win, Path: "/domain/data/subdir"}, "directory_refused"},
		{"leaf symlink", ExportRequest{Domain: win, Path: "/domain/data/link.txt"}, "symlink_refused"},
		{"symlinked parent directory", ExportRequest{Domain: win, Path: "/domain/data/symdir/inside.txt"}, "symlink_refused"},
		{"fifo non-regular file", ExportRequest{Domain: win, Path: "/domain/data/pipe"}, "not_regular_file"},
		{"path traversal dotdot", ExportRequest{Domain: win, Path: "/domain/data/../etc/passwd"}, "path_traversal"},
		{"relative path", ExportRequest{Domain: win, Path: "domain/data/ok.txt"}, "path_traversal"},
		{"unclean slash", ExportRequest{Domain: win, Path: "/domain/data//ok.txt"}, "path_traversal"},
		{"newline in path", ExportRequest{Domain: win, Path: "/domain/data/ok.txt\nfile:///etc/passwd"}, "path_traversal"},
		{"outside domain data", ExportRequest{Domain: win, Path: "/etc/passwd"}, "not_permitted"},
		{"unknown window", ExportRequest{Domain: "win-unknown", Path: "/domain/data/ok.txt"}, "no_such_window"},
		{"missing file", ExportRequest{Domain: win, Path: "/domain/data/does-not-exist.txt"}, "not_found"},
	}
	for _, tc := range cases {
		res, e := iv.Export(t.Context(), tc.req)
		if e == nil || e.Code != tc.code {
			t.Errorf("%s: got res=%+v err=%v, want code %q", tc.name, res, e, tc.code)
		}
	}
}

func TestExportEnforcesGrantRightLocallyAndOnBus(t *testing.T) {
	iv, _, win, dataDir, d, end := exportEnv(t, true)
	defer end()

	os.WriteFile(filepath.Join(dataDir, "secret.txt"), []byte("secret"), 0o600)

	// 1. Strip object.Grant locally -> refused before staging anything.
	ls := iv.launches()
	ls.mu.Lock()
	orig := ls.running[win].dataCap
	ls.running[win].dataCap.rights = object.Read | object.Write
	ls.mu.Unlock()

	if _, e := iv.Export(t.Context(), ExportRequest{Domain: win, Path: "/domain/data/secret.txt"}); e == nil || e.Code != "cap_no_grant" {
		t.Fatalf("missing local grant right: got %v, want cap_no_grant", e)
	}

	// 2. Restore local Grant bit, but swap bus handle to one minted WITHOUT grant -> bus refuses cap_no_grant.
	noGrantHandle, err := iv.Caps.Mint("file:/domain/data", object.Read|object.Write, 0, prov.AccessMounted)
	if err != nil {
		t.Fatal(err)
	}
	ls.mu.Lock()
	ls.running[win].dataCap = sourceCap{resource: "file:/domain/data", rights: orig.rights, handle: noGrantHandle}
	ls.mu.Unlock()

	if _, e := iv.Export(t.Context(), ExportRequest{Domain: win, Path: "/domain/data/secret.txt"}); e == nil || e.Code != "cap_no_grant" {
		t.Fatalf("missing bus grant right: got %v, want cap_no_grant", e)
	}
	// Verify nothing was staged on disk.
	entries, _ := os.ReadDir(filepath.Join(os.Getenv("XDG_RUNTIME_DIR"), "aurora", "exports"))
	if len(entries) != 0 {
		t.Fatalf("refused exports left files in staging area: %v", entries)
	}
	_ = d
}

func TestExportBoundedLifetimeUnreadCleanupAndTTLReaper(t *testing.T) {
	iv, _, win, dataDir, d, end := exportEnv(t, true)
	defer end()

	os.WriteFile(filepath.Join(dataDir, "a.txt"), []byte("alpha"), 0o600)
	os.WriteFile(filepath.Join(dataDir, "b.txt"), []byte("beta"), 0o600)

	// Case 1: unread export is removed immediately on ReleaseExport(id, unreadOnly=true) and cap revoked.
	r1, e := iv.Export(t.Context(), ExportRequest{Domain: win, Path: "/domain/data/a.txt"})
	if e != nil {
		t.Fatal(e)
	}
	removed, e := iv.ReleaseExport(r1.ExportID, true)
	if e != nil || !removed {
		t.Fatalf("ReleaseExport unread: removed=%v err=%v", removed, e)
	}
	if _, err := os.Stat(r1.StagedPath); !os.IsNotExist(err) {
		t.Fatalf("unread staged file still exists: err=%v", err)
	}
	probe := d.dial()
	for _, h := range d.handles(probe) {
		if h.ID == r1.Cap {
			t.Fatalf("revoked staged cap %s still listed", r1.Cap)
		}
	}

	// Case 2: TTL reaper cleans up staged file and revokes cap even without ReleaseExport.
	iv.SetExportTTL(80 * time.Millisecond)
	r2, e := iv.Export(t.Context(), ExportRequest{Domain: win, Path: "/domain/data/b.txt"})
	if e != nil {
		t.Fatal(e)
	}
	// Read the staged file to verify TTL reaper cleans it up after read too.
	if b, err := os.ReadFile(r2.StagedPath); err != nil || string(b) != "beta" {
		t.Fatalf("read staged file: %q %v", b, err)
	}
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		if _, err := os.Stat(r2.StagedPath); os.IsNotExist(err) {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	if _, err := os.Stat(r2.StagedPath); !os.IsNotExist(err) {
		t.Fatalf("TTL reaper did not remove staged file %s", r2.StagedPath)
	}
	for _, h := range d.handles(probe) {
		if h.ID == r2.Cap {
			t.Fatalf("TTL reaper did not revoke staged cap %s", r2.Cap)
		}
	}
}

func TestDropServerExportWireProtocolAndFixture(t *testing.T) {
	// Verify export-wire.json round-trips cleanly against our Go types.
	rawFix, err := os.ReadFile(filepath.Join("..", "..", "testdata", "export-wire.json"))
	if err != nil {
		t.Fatal(err)
	}
	var fix struct {
		Request     json.RawMessage `json:"request"`
		Reply       json.RawMessage `json:"reply"`
		DoneRequest json.RawMessage `json:"done_request"`
		DoneReply   json.RawMessage `json:"done_reply"`
	}
	if err := json.Unmarshal(rawFix, &fix); err != nil {
		t.Fatal(err)
	}
	var ereq ExportRequest
	if err := json.Unmarshal(fix.Request, &ereq); err != nil || ereq.Domain == "" || ereq.Path != "/domain/data/note.txt" || ereq.Mode != "ro" {
		t.Fatalf("fixture request decode: %+v err=%v", ereq, err)
	}
	var eres ExportResult
	if err := json.Unmarshal(fix.Reply, &eres); err != nil || !eres.OK || eres.Verb != ExportVerb || eres.Effect != "external" || eres.DerivedRights != "read" || eres.Access != prov.AccessStaged {
		t.Fatalf("fixture reply decode: %+v err=%v", eres, err)
	}
	var dreq ExportDoneRequest
	if err := json.Unmarshal(fix.DoneRequest, &dreq); err != nil || dreq.ExportID == "" || !dreq.UnreadOnly {
		t.Fatalf("fixture done_request decode: %+v err=%v", dreq, err)
	}

	// End-to-end over DropServer Unix socket.
	iv, _, win, dataDir, _, end := exportEnv(t, true)
	defer end()
	os.WriteFile(filepath.Join(dataDir, "wire.txt"), []byte("over-socket"), 0o600)

	sock := filepath.Join(t.TempDir(), "drop.sock")
	srv := &DropServer{Inv: iv, Socket: sock, DenyCgroupComponents: []string{"zz-never-matches"}, Logf: t.Logf}
	if err := srv.Listen(); err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go srv.Serve(ctx)
	defer srv.Close()

	send := func(req any) map[string]any {
		t.Helper()
		c, err := net.Dial("unix", sock)
		if err != nil {
			t.Fatal(err)
		}
		defer c.Close()
		b, _ := json.Marshal(req)
		c.Write(append(b, '\n'))
		line, err := bufio.NewReader(c).ReadBytes('\n')
		if err != nil {
			t.Fatal(err)
		}
		var out map[string]any
		if err := json.Unmarshal(line, &out); err != nil {
			t.Fatal(err)
		}
		return out
	}

	rep := send(map[string]any{"v": 1, "op": "export", "domain": win, "path": "/domain/data/wire.txt", "mode": "ro"})
	if rep["ok"] != true || rep["verb"] != ExportVerb || rep["effect"] != "external" || rep["derived_rights"] != "read" || rep["access"] != "staged" {
		t.Fatalf("export reply = %+v", rep)
	}
	stagedPath := rep["staged_path"].(string)
	exportID := rep["export_id"].(string)
	if _, err := os.Stat(stagedPath); err != nil {
		t.Fatalf("staged file missing: %v", err)
	}

	doneRep := send(map[string]any{"v": 1, "op": "export_done", "export_id": exportID, "unread_only": true})
	if doneRep["ok"] != true || doneRep["removed"] != true {
		t.Fatalf("export_done reply = %+v", doneRep)
	}
	if _, err := os.Stat(stagedPath); !os.IsNotExist(err) {
		t.Fatalf("export_done did not remove unread staged file: %v", err)
	}
}

func TestMintSendsRealRightsOnInvoke(t *testing.T) {
	iv, fk, dir, d, _ := capSetup(t)
	probe := d.dial()
	var during []server.InspectHandle
	fk.OnRun = func(a []string, in []byte) domain.Result {
		during = d.handles(probe)
		return writeOut(a, in)
	}
	if _, e := invokeDemo(t, iv, dir); e != nil {
		t.Fatal(e, e.Detail)
	}
	if len(during) != 2 {
		t.Fatalf("expected 2 live handles, got %+v", during)
	}
	for _, h := range during {
		if strings.HasSuffix(h.Resource, ":ro") && h.Rights != "read" {
			t.Errorf("ro handle %s has rights %q, want read", h.Resource, h.Rights)
		}
		if strings.HasSuffix(h.Resource, ":rw") && h.Rights != "read,write" {
			t.Errorf("rw handle %s has rights %q, want read,write", h.Resource, h.Rights)
		}
	}
}
