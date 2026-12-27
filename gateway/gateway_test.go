package gateway

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/surface"
)

type fakeCtl struct {
	mu      sync.Mutex
	verbs   []invoke.Verb
	desc    map[string]describeReply
	invoke  func(invoke.Request) (invoke.Result, error)
	appr    chan invoke.ApprovalRequest
	invoked []invoke.Request
}

type fakeSurfaceCtl struct {
	*fakeCtl
	surfaces []surface.Descriptor
	acts     []surfaceActCall
	reply    json.RawMessage
	actFn    func(app, publisher, action, input, gatewayCallID string) (json.RawMessage, error)
}

type surfaceActCall struct {
	app, publisher, action, input string
}

func (f *fakeSurfaceCtl) Surfaces(context.Context) ([]surface.Descriptor, error) {
	return f.surfaces, nil
}
func (f *fakeSurfaceCtl) Act(_ context.Context, app, publisher, action, input, gatewayCallID string, _ time.Duration) (json.RawMessage, error) {
	f.mu.Lock()
	f.acts = append(f.acts, surfaceActCall{app, publisher, action, input})
	fn := f.actFn
	reply := f.reply
	f.mu.Unlock()
	if fn != nil {
		return fn(app, publisher, action, input, gatewayCallID)
	}
	return reply, nil
}

type fakeCapCtl struct {
	*fakeCtl
	capMu   sync.Mutex
	handles []CapHandle
	capErr  error
}

func (f *fakeCapCtl) InspectCaps(context.Context) ([]CapHandle, error) {
	f.capMu.Lock()
	defer f.capMu.Unlock()
	if f.capErr != nil {
		return nil, f.capErr
	}
	out := make([]CapHandle, len(f.handles))
	copy(out, f.handles)
	return out, nil
}

func (f *fakeCapCtl) setHandles(hs []CapHandle) {
	f.capMu.Lock()
	f.handles = hs
	f.capMu.Unlock()
}

type uiCallRecord struct {
	service, verb string
	args          map[string]any
}

type fakeUICtl struct {
	*fakeCtl
	uiMu    sync.Mutex
	calls   []uiCallRecord
	replies map[string]json.RawMessage
	uiErr   error
}

func (f *fakeUICtl) CallUI(_ context.Context, service, verb string, args map[string]any) (json.RawMessage, error) {
	f.uiMu.Lock()
	defer f.uiMu.Unlock()
	f.calls = append(f.calls, uiCallRecord{service: service, verb: verb, args: args})
	if f.uiErr != nil {
		return nil, f.uiErr
	}
	if r, ok := f.replies[service+"/"+verb]; ok {
		return r, nil
	}
	return json.RawMessage(`{"schema":"aurora.ui.tree/1","windows":[]}`), nil
}

func (f *fakeCtl) Verbs(context.Context) ([]invoke.Verb, error) { return f.verbs, nil }
func (f *fakeCtl) Describe(_ context.Context, app, verb string) (describeReply, error) {
	return f.desc[app+"/"+verb], nil
}
func (f *fakeCtl) Invoke(_ context.Context, r invoke.Request) (invoke.Result, error) {
	f.mu.Lock()
	f.invoked = append(f.invoked, r)
	f.mu.Unlock()
	return f.invoke(r)
}
func (f *fakeCtl) WatchApprovals(context.Context) (<-chan invoke.ApprovalRequest, error) {
	return f.appr, nil
}
func (f *fakeCtl) count() int { f.mu.Lock(); defer f.mu.Unlock(); return len(f.invoked) }

type fakeAud struct {
	mu   sync.Mutex
	ev   []string
	fail bool
}

func (a *fakeAud) Publish(topic string, p []byte) error {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.fail {
		return errors.New("bus down")
	}
	a.ev = append(a.ev, topic+" "+string(p))
	return nil
}
func (a *fakeAud) all() string { a.mu.Lock(); defer a.mu.Unlock(); return strings.Join(a.ev, "\n") }

func isoTrue() *bool { b := true; return &b }

// rig: apps A (read identify, write resize, destructive redact with a declared
// path cap under home) and B (a verb the policy does not allow).
func rig(t *testing.T) (*Gateway, *fakeCtl, *fakeAud, string) {
	t.Helper()
	root, _ := filepath.EvalSymlinks(t.TempDir())
	declared := filepath.Join(root, "declared")
	os.MkdirAll(declared, 0o755)
	raw := func(s string) map[string]json.RawMessage {
		var m map[string]json.RawMessage
		json.Unmarshal([]byte(s), &m)
		return m
	}
	f := &fakeCtl{
		verbs: []invoke.Verb{
			{Name: "identify@v1", App: "app.a", Effect: "read", Accepts: []string{"image/png"}, Summary: "id"},
			{Name: "resize@v1", App: "app.a", Effect: "write", Accepts: []string{"image/png"}, Summary: "rs"},
			{Name: "redact@v1", App: "app.a", Effect: "destructive", Accepts: []string{"text/plain"}, Summary: "rd"},
			{Name: "share@v1", App: "app.a", Effect: "external", Summary: "sh"},
			{Name: "other@v1", App: "app.b", Effect: "read", Accepts: []string{"image/png"}, Summary: "no"},
		},
		desc: map[string]describeReply{
			"app.a/resize@v1": {Description: invoke.Description{Input: raw(`{"width":"int?","format":"string"}`)}},
			"app.a/redact@v1": {Description: invoke.Description{Input: raw(`{"word":"string"}`)}, Capabilities: []string{"path:" + declared}},
		},
		appr: make(chan invoke.ApprovalRequest, 4),
	}
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		return invoke.Result{OK: true, Output: r.Output, Isolated: isoTrue()}, nil
	}
	a := &fakeAud{}
	p := &Policy{Label: "t", Apps: []string{"app.a"}, Roots: []string{root}}
	if err := p.Validate(); err != nil {
		t.Fatal(err)
	}
	g := New(f, a, p)
	g.ApprovalWait = 2 * time.Second
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)
	if err := g.Start(ctx); err != nil {
		t.Fatal(err)
	}
	return g, f, a, root
}

func mk(t *testing.T, path, body string) string {
	t.Helper()
	if err := os.WriteFile(path, []byte(body), 0o644); err != nil {
		t.Fatal(err)
	}
	return path
}

func args(kv map[string]any) json.RawMessage { b, _ := json.Marshal(kv); return b }

func TestToolListIsAFunctionOfPolicy(t *testing.T) {
	g, _, _, _ := rig(t)
	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	var names []string
	for _, tl := range tools {
		names = append(names, tl.Name)
	}
	got := strings.Join(names, ",")
	want := "app.a.identify_v1,app.a.redact_v1,app.a.resize_v1,app.a.share_v1,aurora_result"
	if got != want {
		t.Fatalf("tools %s, want %s (app.b must be absent)", got, want)
	}
	g.Policy.Effects = []string{"read"}
	tools, _ = g.Tools(context.Background())
	if len(tools) != 2 || tools[0].Name != "app.a.identify_v1" {
		t.Fatalf("read-only policy should offer identify and aurora_result, got %+v", tools)
	}
}

func TestToolDefinitionShape(t *testing.T) {
	g, _, _, _ := rig(t)
	tools, _ := g.Tools(context.Background())
	var rs, rd Tool
	for _, tl := range tools {
		switch tl.Name {
		case "app.a.resize_v1":
			rs = tl
		case "app.a.redact_v1":
			rd = tl
		}
	}
	b, _ := json.Marshal(rs.InputSchema)
	var s struct {
		Type       string                    `json:"type"`
		Properties map[string]map[string]any `json:"properties"`
		Required   []string                  `json:"required"`
		Additional bool                      `json:"additionalProperties"`
	}
	json.Unmarshal(b, &s)
	if s.Type != "object" || s.Additional || strings.Join(s.Required, ",") != "format,input,output" {
		t.Fatalf("schema %s", b)
	}
	if s.Properties["width"]["type"] != "integer" || s.Properties["format"]["type"] != "string" {
		t.Fatalf("manifest arg types not mapped: %s", b)
	}
	if !strings.Contains(s.Properties["input"]["description"].(string), "image/png") {
		t.Fatalf("accepted MIME types missing from input description")
	}
	if rs.Meta["aurora/effect"] != "write" || rs.Annotations["readOnlyHint"] != false || rs.Annotations["destructiveHint"] != false {
		t.Fatalf("write annotations %+v %+v", rs.Meta, rs.Annotations)
	}
	if rd.Annotations["destructiveHint"] != true || !strings.Contains(rd.Description, "approval") {
		t.Fatalf("destructive tool not marked: %+v", rd)
	}
}

func TestReadAndWriteRunThroughTheController(t *testing.T) {
	g, f, a, root := rig(t)
	png := mk(t, filepath.Join(root, "a.png"), "x")
	r := g.Call(context.Background(), "agent-x", "app.a.identify_v1", args(map[string]any{"input": png}))
	if r.Status != StatusOK || f.count() != 1 || f.invoked[0].Verb != "identify@v1" || f.invoked[0].MayBlock {
		t.Fatalf("read: %+v %+v", r, f.invoked)
	}
	r = g.Call(context.Background(), "agent-x", "app.a.resize_v1", args(map[string]any{"input": png, "output": filepath.Join(root, "b.png"), "width": 10, "format": "png"}))
	if r.Status != StatusOK || r.Output != filepath.Join(root, "b.png") || f.count() != 2 {
		t.Fatalf("write: %+v", r)
	}
	if string(f.invoked[1].Args["format"]) != `"png"` || f.invoked[1].Args["input"] != nil {
		t.Fatalf("input/output must be lifted out of args: %+v", f.invoked[1].Args)
	}
	ev := a.all()
	if !strings.Contains(ev, `"claimed_by_client":"agent-x"`) || !strings.Contains(ev, `"authenticated":false`) ||
		strings.Count(ev, TopicCall) != 2 || strings.Count(ev, TopicResult) != 2 {
		t.Fatalf("audit events:\n%s", ev)
	}
}

func TestPublishedSurfaceActionKeepsControllerReceipt(t *testing.T) {
	g, f, audit, root := rig(t)
	input := mk(t, filepath.Join(root, "selected.txt"), "selected")
	const publisher = "domain:win-atlas-1234:abcd"
	const app = "app.a"
	const action = "open"
	ctl := &fakeSurfaceCtl{
		fakeCtl: f,
		surfaces: []surface.Descriptor{{
			App: app, Title: "Atlas", Publisher: publisher,
			Actions: []surface.Action{{ID: action, Label: "Open", Effect: surface.EffectRead}},
		}},
		reply: json.RawMessage(`{"ok":true,"receipt":{"action":"open","effect":"read"},"result":{"status":"accepted"}}`),
	}
	g.Ctl = ctl

	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	var chosen *Tool
	for i := range tools {
		if tools[i].Meta["aurora/surface"] == true {
			chosen = &tools[i]
			break
		}
	}
	if chosen == nil {
		t.Fatalf("published surface action was not exposed by the operator profile: %+v", tools)
	}
	result := g.Call(context.Background(), "agent-x", chosen.Name, args(map[string]any{"input": input}))
	if result.Status != StatusOK {
		t.Fatalf("published action failed: %+v", result)
	}
	var envelope struct {
		OK      bool `json:"ok"`
		Receipt struct {
			Action string `json:"action"`
			Effect string `json:"effect"`
		} `json:"receipt"`
		Result struct {
			Status string `json:"status"`
		} `json:"result"`
	}
	if err := json.Unmarshal(result.Result, &envelope); err != nil {
		t.Fatalf("gateway did not preserve controller response: %s (%v)", result.Result, err)
	}
	if !envelope.OK || envelope.Receipt.Action != action || envelope.Receipt.Effect != surface.EffectRead || envelope.Result.Status != "accepted" {
		t.Fatalf("gateway response lost receipt or app result: %+v", envelope)
	}
	if len(ctl.acts) != 1 || ctl.acts[0] != (surfaceActCall{app, publisher, action, input}) {
		t.Fatalf("gateway routed wrong window action: %+v", ctl.acts)
	}
	if !strings.Contains(audit.all(), `"surface_action":true`) || !strings.Contains(audit.all(), TopicResult) {
		t.Fatalf("surface action call/result were not audited:\n%s", audit.all())
	}
}

func TestPolicyRefusalsNeverReachTheController(t *testing.T) {
	g, f, _, root := rig(t)
	png := mk(t, filepath.Join(root, "a.png"), "x")
	outside := mk(t, filepath.Join(t.TempDir(), "secret.png"), "x")
	link := filepath.Join(root, "escape.png")
	os.Symlink(outside, link)
	cases := map[string]struct {
		tool string
		a    map[string]any
	}{
		"unlisted tool":      {"app.b.other_v1", map[string]any{"input": png}},
		"input outside root": {"app.a.identify_v1", map[string]any{"input": outside}},
		"symlink escape":     {"app.a.identify_v1", map[string]any{"input": link}},
		"relative path":      {"app.a.identify_v1", map[string]any{"input": "a.png"}},
		"dotdot":             {"app.a.identify_v1", map[string]any{"input": root + "/../" + filepath.Base(filepath.Dir(outside)) + "/secret.png"}},
		"output outside":     {"app.a.resize_v1", map[string]any{"input": png, "output": filepath.Join(filepath.Dir(outside), "o.png")}},
		"read with output":   {"app.a.identify_v1", map[string]any{"input": png, "output": filepath.Join(root, "o.png")}},
		"write w/o output":   {"app.a.resize_v1", map[string]any{"input": png}},
	}
	for name, c := range cases {
		r := g.Call(context.Background(), "x", c.tool, args(c.a))
		if r.Status != StatusRefused || !r.IsError() {
			t.Errorf("%s: %+v", name, r)
		}
	}
	if f.count() != 0 {
		t.Fatalf("a refused call reached the controller: %+v", f.invoked)
	}
}

func TestDestructiveStopsAtApprovalAndDenyLeavesNothing(t *testing.T) {
	g, f, a, root := rig(t)
	txt := mk(t, filepath.Join(root, "n.txt"), "secret")
	out := filepath.Join(root, "n.red.txt")
	release := make(chan struct{})
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		if !r.MayBlock {
			t.Error("a destructive invoke must be allowed to block on approval")
		}
		f.appr <- invoke.ApprovalRequest{RequestID: "req1", GatewayCallID: r.GatewayCallID, App: r.App, Verb: r.Verb, Effect: "destructive", Args: json.RawMessage(`{"word":"secret"}`), TimeoutSeconds: 60, Domain: "domain:x", DomainSource: "bus", DomainAttested: true}
		<-release
		return invoke.Result{}, &invoke.Error{Verb: r.Verb, Msg: "approval_denied: x was denied by uid1:y", Detail: "request req1; nothing was run"}
	}
	r := g.Call(context.Background(), "x", "app.a.redact_v1", args(map[string]any{"input": txt, "output": out, "word": "secret"}))
	if r.Status != StatusAwaiting || r.IsError() || !strings.Contains(string(r.Approval), `"request_id":"req1"`) || !strings.Contains(r.Message, "cannot approve") {
		t.Fatalf("want awaiting_approval, got %+v", r)
	}
	if got := g.Call(context.Background(), "x", ResultTool, args(map[string]any{"call_id": r.CallID})); got.Status != StatusAwaiting {
		t.Fatalf("poll while pending: %+v", got)
	}
	close(release)
	var final CallResult
	for i := 0; i < 100; i++ {
		final = g.Call(context.Background(), "x", ResultTool, args(map[string]any{"call_id": r.CallID}))
		if final.Status != StatusAwaiting {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	if final.Status != StatusDenied || !final.IsError() {
		t.Fatalf("want denied, got %+v", final)
	}
	if _, err := os.Stat(out); err == nil {
		t.Fatal("output exists after a denial")
	}
	if !strings.Contains(a.all(), `"status":"denied"`) {
		t.Fatalf("denial not audited:\n%s", a.all())
	}
}

func TestDestructiveThatWouldSkipApprovalIsRefused(t *testing.T) {
	g, f, _, root := rig(t)
	declared := filepath.Join(root, "declared")
	in := mk(t, filepath.Join(declared, "n.txt"), "x")
	// every path under the verb's declared capability: the controller would not ask
	r := g.Call(context.Background(), "x", "app.a.redact_v1", args(map[string]any{"input": in, "output": filepath.Join(declared, "o.txt"), "word": "x"}))
	if r.Status != StatusRefused || !strings.Contains(r.Message, "would not reach an approval") || f.count() != 0 {
		t.Fatalf("%+v invoked=%d", r, f.count())
	}
}

func TestGatedCallRefusedWhenApprovalsCannotBeWatched(t *testing.T) {
	g, f, _, root := rig(t)
	g.mu.Lock()
	g.watch = false
	g.mu.Unlock()
	txt := mk(t, filepath.Join(root, "n.txt"), "x")
	r := g.Call(context.Background(), "x", "app.a.redact_v1", args(map[string]any{"input": txt, "output": filepath.Join(root, "o.txt"), "word": "x"}))
	if r.Status != StatusRefused || f.count() != 0 {
		t.Fatalf("%+v", r)
	}
}

func TestAuditFailsClosed(t *testing.T) {
	g, f, a, root := rig(t)
	a.fail = true
	png := mk(t, filepath.Join(root, "a.png"), "x")
	r := g.Call(context.Background(), "x", "app.a.identify_v1", args(map[string]any{"input": png}))
	if r.Status != StatusError || f.count() != 0 {
		t.Fatalf("a call that cannot be audited must not run: %+v", r)
	}
}

func TestAutoApprovedGatedRunIsFlagged(t *testing.T) {
	g, f, _, root := rig(t)
	txt := mk(t, filepath.Join(root, "n.txt"), "x")
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		return invoke.Result{OK: true, Output: r.Output, Approval: json.RawMessage(`{"required":true,"route":"auto-approve","decision":"allow"}`)}, nil
	}
	r := g.Call(context.Background(), "x", "app.a.redact_v1", args(map[string]any{"input": txt, "output": filepath.Join(root, "o.txt"), "word": "x"}))
	if r.Status != StatusOK || r.Warning == "" {
		t.Fatalf("an auto-approved destructive run must carry a warning: %+v", r)
	}
}

func TestTerminalEscapesDoNotSurvive(t *testing.T) {
	g, f, a, root := rig(t)
	esc := "\x1b[2J\x1b]0;pwn\x07‮"
	r := g.Call(context.Background(), esc+"agent", esc+"tool", args(map[string]any{"input": esc}))
	b, _ := json.Marshal(r)
	for _, bad := range []string{"\x1b", "\x07", "‮"} {
		if strings.Contains(r.Message, bad) || strings.Contains(r.Tool, bad) {
			t.Fatalf("raw %q survived in %+v", bad, r)
		}
	}
	_ = b
	png := mk(t, filepath.Join(root, "a.png"), "x")
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		return invoke.Result{OK: true, Output: r.Output, Result: json.RawMessage(`{"format":"` + `\u001b[31mred"}`), Provenance: json.RawMessage(`{"app":"\u001b]0;x\u0007"}`)}, nil
	}
	res := g.Call(context.Background(), esc, "app.a.identify_v1", args(map[string]any{"input": png}))
	out := string(res.Result) + string(res.Provenance)
	if strings.ContainsAny(out, "\x1b\x07") || strings.Contains(out, `\u001b`) || strings.Contains(out, `\u0007`) {
		t.Fatalf("app-supplied escapes survived: %s", out)
	}
	if clean("a\x1b[31mb‮c\x7f") != "a?[31mb?c?" {
		t.Fatalf("clean: %q", clean("a\x1b[31mb‮c\x7f"))
	}
	_ = a
}

// ---- MCP, driven by a scripted client over pipes ----

type scripted struct {
	w  io.Writer
	rd *bufio.Reader
	id int
}

func (c *scripted) rpc(t *testing.T, method string, params any) map[string]any {
	t.Helper()
	c.id++
	b, _ := json.Marshal(map[string]any{"jsonrpc": "2.0", "id": c.id, "method": method, "params": params})
	c.w.Write(append(b, '\n'))
	line, err := c.rd.ReadString('\n')
	if err != nil {
		t.Fatal(err)
	}
	var m map[string]any
	if err := json.Unmarshal([]byte(line), &m); err != nil {
		t.Fatalf("not JSON: %q", line)
	}
	if m["jsonrpc"] != "2.0" || int(m["id"].(float64)) != c.id {
		t.Fatalf("bad envelope %v", m)
	}
	return m
}

func TestMCPProtocol(t *testing.T) {
	g, f, a, root := rig(t)
	png := mk(t, filepath.Join(root, "a.png"), "x")
	cr, sw := io.Pipe()
	sr, cw := io.Pipe()
	s := &Server{G: g}
	done := make(chan struct{})
	go func() { s.Serve(context.Background(), sr, sw); close(done) }()
	c := &scripted{w: cw, rd: bufio.NewReader(cr)}

	if m := c.rpc(t, "tools/list", nil); m["error"] == nil {
		t.Fatalf("tools/list before initialize must fail: %v", m)
	}
	m := c.rpc(t, "initialize", map[string]any{"protocolVersion": "2024-11-05", "capabilities": map[string]any{}, "clientInfo": map[string]any{"name": "scripted"}})
	res := m["result"].(map[string]any)
	if res["protocolVersion"] != "2024-11-05" || res["serverInfo"].(map[string]any)["name"] != "aurora-gateway" {
		t.Fatalf("initialize: %v", res)
	}
	if res["capabilities"].(map[string]any)["tools"] == nil {
		t.Fatal("no tools capability")
	}
	cw.Write([]byte(`{"jsonrpc":"2.0","method":"notifications/initialized"}` + "\n"))
	if m := c.rpc(t, "ping", nil); m["result"] == nil {
		t.Fatal("ping")
	}
	m = c.rpc(t, "tools/list", map[string]any{})
	tl := m["result"].(map[string]any)["tools"].([]any)
	if len(tl) != 5 {
		t.Fatalf("tools: %d", len(tl))
	}
	first := tl[0].(map[string]any)
	for _, k := range []string{"name", "description", "inputSchema", "annotations", "_meta"} {
		if first[k] == nil {
			t.Fatalf("tool lacks %s: %v", k, first)
		}
	}
	m = c.rpc(t, "tools/call", map[string]any{"name": "app.a.identify_v1", "arguments": map[string]any{"input": png}})
	r := m["result"].(map[string]any)
	if r["isError"] != false || r["structuredContent"].(map[string]any)["status"] != "ok" || r["content"].([]any)[0].(map[string]any)["type"] != "text" {
		t.Fatalf("call: %v", r)
	}
	if !strings.Contains(a.all(), `"claimed_by_client":"scripted"`) {
		t.Fatalf("agent name from initialize not audited: %s", a.all())
	}
	m = c.rpc(t, "tools/call", map[string]any{"name": "app.b.other_v1", "arguments": map[string]any{"input": png}})
	if m["result"].(map[string]any)["isError"] != true {
		t.Fatalf("unlisted tool must be an isError result: %v", m)
	}
	if m := c.rpc(t, "no/such", nil); m["error"].(map[string]any)["code"].(float64) != -32601 {
		t.Fatalf("unknown method: %v", m)
	}
	if m := c.rpc(t, "tools/call", map[string]any{"arguments": 1}); m["error"] == nil {
		t.Fatal("nameless call must be a protocol error")
	}
	if f.count() != 1 {
		t.Fatalf("exactly one call should have reached the controller, got %d", f.count())
	}
	cw.Close()
	<-done
}

func TestLiveCapabilityRevocationRemovesToolsAndRefusesCalls(t *testing.T) {
	g, f, _, root := rig(t)
	png := mk(t, filepath.Join(root, "a.png"), "x")
	holder := "domain:agent-live:1234"
	capCtl := &fakeCapCtl{
		fakeCtl: f,
		handles: []CapHandle{
			{ID: "c1", Resource: "file:" + root, Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
			{ID: "c2", Resource: "service:app.a", Rights: "use", Holder: holder, Minter: "uid1000:controllerd"},
			{ID: "c3", Resource: "ui:read:ui.kitchensink", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
		},
	}
	g.Ctl = capCtl
	g.CapHolder = holder
	g.BasePolicy = &Policy{
		Label:      "live-agent",
		Apps:       []string{"app.a"},
		Effects:    []string{"read", "write"},
		Roots:      []string{root},
		UIServices: []string{"ui.kitchensink"},
	}

	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatalf("Tools before revocation: %v", err)
	}
	has := func(ts []Tool, name string) bool {
		for _, tl := range ts {
			if tl.Name == name {
				return true
			}
		}
		return false
	}
	if !has(tools, "app.a.identify_v1") || !has(tools, "aurora.ui.kitchensink.tree_v1") {
		t.Fatalf("expected app.a.identify_v1 and ui tools before revocation, got %+v", tools)
	}
	if has(tools, "app.a.resize_v1") {
		t.Fatalf("write verb must not be exposed when file handle carries only read rights")
	}

	// Call succeeds while handle is held.
	res := g.Call(context.Background(), "agent-x", "app.a.identify_v1", args(map[string]any{"input": png}))
	if res.Status != StatusOK || f.count() != 1 {
		t.Fatalf("expected read call to succeed before revocation: %+v count=%d", res, f.count())
	}

	// Revoke all handles: tools must immediately disappear and calls must immediately fail closed (no TTL wait).
	capCtl.setHandles(nil)
	tools, err = g.Tools(context.Background())
	if err != nil {
		t.Fatalf("Tools after full revocation: %v", err)
	}
	if len(tools) != 1 || tools[0].Name != ResultTool {
		t.Fatalf("after revoking all handles only aurora_result may remain, got %+v", tools)
	}
	refused := g.Call(context.Background(), "agent-x", "app.a.identify_v1", args(map[string]any{"input": png}))
	if refused.Status != StatusRefused || !refused.IsError() || f.count() != 1 {
		t.Fatalf("revoked tool call must fail closed immediately without reaching controller: %+v count=%d", refused, f.count())
	}

	// InspectCaps transport failure must also fail closed.
	capCtl.capMu.Lock()
	capCtl.capErr = errors.New("bus inspect unavailable")
	capCtl.capMu.Unlock()
	if _, err := g.Tools(context.Background()); err == nil {
		t.Fatal("Tools must fail when InspectCaps fails")
	}
	errRes := g.Call(context.Background(), "agent-x", "app.a.identify_v1", args(map[string]any{"input": png}))
	if errRes.Status != StatusError || !errRes.IsError() || f.count() != 1 {
		t.Fatalf("Call must fail closed when InspectCaps fails: %+v count=%d", errRes, f.count())
	}
}

func TestOfferRejectsMismatchedEffect(t *testing.T) {
	g, f, _, root := rig(t)
	g.ApprovalWait = 120 * time.Millisecond
	txt := mk(t, filepath.Join(root, "n.txt"), "secret")
	out := filepath.Join(root, "n.red.txt")
	release := make(chan struct{})
	defer close(release)

	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		// Same GatewayCallID, App, Verb, Args — but wrong Effect ("external" instead of "destructive").
		f.appr <- invoke.ApprovalRequest{
			RequestID:      "req-wrong-effect",
			GatewayCallID:  r.GatewayCallID,
			App:            r.App,
			Verb:           r.Verb,
			Effect:         "external",
			Args:           json.RawMessage(`{"word":"secret"}`),
			TimeoutSeconds: 60,
		}
		<-release
		return invoke.Result{}, &invoke.Error{Verb: r.Verb, Msg: "approval_denied"}
	}

	r := g.Call(context.Background(), "x", "app.a.redact_v1", args(map[string]any{"input": txt, "output": out, "word": "secret"}))
	if r.Status == StatusAwaiting {
		t.Fatalf("offer() must reject approval.requested with mismatched effect, got awaiting: %+v", r)
	}
	if r.Status != StatusRunning {
		t.Fatalf("expected StatusRunning after mismatched effect was ignored, got %+v", r)
	}
	g.mu.Lock()
	cs := g.calls[r.CallID]
	req := cs.req
	g.mu.Unlock()
	if req != nil {
		t.Fatalf("mismatched approval request must not bind to callState, got %+v", req)
	}
}

func TestApprovalRequestIDRecordedInRunAndSurfaceAuditAndResult(t *testing.T) {
	t.Run("verb invoke records approval_request_id on denial and ok", func(t *testing.T) {
		g, f, a, root := rig(t)
		txt := mk(t, filepath.Join(root, "n.txt"), "secret")
		out := filepath.Join(root, "n.red.txt")
		release := make(chan struct{})
		f.invoke = func(r invoke.Request) (invoke.Result, error) {
			f.appr <- invoke.ApprovalRequest{
				RequestID:      "req-verb-42",
				GatewayCallID:  r.GatewayCallID,
				App:            r.App,
				Verb:           r.Verb,
				Effect:         "destructive",
				Args:           json.RawMessage(`{"word":"secret"}`),
				TimeoutSeconds: 60,
				Domain:         "domain:a",
				DomainSource:   "bus",
				DomainAttested: true,
			}
			<-release
			return invoke.Result{}, &invoke.Error{Verb: r.Verb, Msg: "approval_denied: denied"}
		}
		r := g.Call(context.Background(), "agent-x", "app.a.redact_v1", args(map[string]any{"input": txt, "output": out, "word": "secret"}))
		if r.Status != StatusAwaiting {
			t.Fatalf("want awaiting, got %+v", r)
		}
		close(release)
		var final CallResult
		for i := 0; i < 100; i++ {
			final = g.Call(context.Background(), "agent-x", ResultTool, args(map[string]any{"call_id": r.CallID}))
			if final.Status != StatusAwaiting {
				break
			}
			time.Sleep(10 * time.Millisecond)
		}
		if final.Status != StatusDenied {
			t.Fatalf("want denied, got %+v", final)
		}
		if !strings.Contains(string(final.Approval), `"request_id":"req-verb-42"`) {
			t.Fatalf("final CallResult.Approval missing request_id: %s", final.Approval)
		}
		if !strings.Contains(a.all(), `"approval_request_id":"req-verb-42"`) {
			t.Fatalf("TopicResult audit missing approval_request_id:\n%s", a.all())
		}
	})

	t.Run("surface action correlates approval_request_id and enforces receipt hygiene", func(t *testing.T) {
		g, f, a, root := rig(t)
		input := mk(t, filepath.Join(root, "target.txt"), "data")
		const publisher = "domain:win-atlas-1:abcd"
		const app = "app.a"
		const action = "delete"
		release := make(chan struct{})

		sctl := &fakeSurfaceCtl{
			fakeCtl: f,
			surfaces: []surface.Descriptor{{
				App: app, Title: "Atlas", Publisher: publisher,
				Actions: []surface.Action{{ID: action, Label: "Delete", Effect: surface.EffectWrite}},
			}},
			actFn: func(app, publisher, action, input, gatewayCallID string) (json.RawMessage, error) {
				f.appr <- invoke.ApprovalRequest{
					RequestID:      "req-surf-77",
					GatewayCallID:  gatewayCallID,
					App:            app,
					Verb:           action,
					Effect:         invoke.EffectDestructive,
					Args:           json.RawMessage(`{}`),
					TimeoutSeconds: 60,
					Domain:         publisher,
					DomainSource:   "bus",
					DomainAttested: true,
				}
				<-release
				return json.RawMessage(`{"ok":true,"receipt":{"action":"delete","effect":"write"}}`), nil
			},
		}
		g.Ctl = sctl
		tools, err := g.Tools(context.Background())
		if err != nil {
			t.Fatal(err)
		}
		var surfTool string
		for _, tl := range tools {
			if tl.Meta["aurora/surface"] == true {
				surfTool = tl.Name
			}
		}
		if surfTool == "" {
			t.Fatal("surface tool not found")
		}

		res := g.Call(context.Background(), "agent-x", surfTool, args(map[string]any{"input": input}))
		if res.Status != StatusAwaiting || !strings.Contains(string(res.Approval), `"request_id":"req-surf-77"`) {
			t.Fatalf("expected awaiting_approval for mutating surface action, got %+v", res)
		}
		close(release)
		var final CallResult
		for i := 0; i < 100; i++ {
			final = g.Call(context.Background(), "agent-x", ResultTool, args(map[string]any{"call_id": res.CallID}))
			if final.Status != StatusAwaiting {
				break
			}
			time.Sleep(10 * time.Millisecond)
		}
		if final.Status != StatusOK || final.Warning != "" {
			t.Fatalf("approved surface action should succeed without warning: %+v", final)
		}
		if !strings.Contains(string(final.Approval), `"request_id":"req-surf-77"`) {
			t.Fatalf("surface CallResult.Approval missing request_id: %s", final.Approval)
		}
		if !strings.Contains(a.all(), `"approval_request_id":"req-surf-77"`) {
			t.Fatalf("surface TopicResult audit missing approval_request_id:\n%s", a.all())
		}

		// Now complete a gated surface action WITHOUT any approval.requested event:
		// default mode flags a warning; strict mode fails closed.
		sctl.actFn = func(app, publisher, action, input, gatewayCallID string) (json.RawMessage, error) {
			return json.RawMessage(`{"ok":true}`), nil
		}
		unapproved := g.Call(context.Background(), "agent-x", surfTool, args(map[string]any{"input": input}))
		if unapproved.Status != StatusOK || unapproved.Warning == "" {
			t.Fatalf("unapproved mutating surface action must set Warning: %+v", unapproved)
		}
		if !strings.Contains(a.all(), `"warning":"this destructive surface action ran without a correlated approval request`) {
			t.Fatalf("unapproved surface warning not audited:\n%s", a.all())
		}

		g.StrictSurfaceApproval = true
		strictRes := g.Call(context.Background(), "agent-x", surfTool, args(map[string]any{"input": input}))
		if strictRes.Status != StatusError || strictRes.Code != "unapproved_surface_action" || !strictRes.IsError() || strictRes.Warning == "" {
			t.Fatalf("strict mode must fail closed when gated surface action lacks approval event: %+v", strictRes)
		}
	})
}

func TestUIToolsReturnCleanedTextAndAuditMetadataOnly(t *testing.T) {
	g, f, a, _ := rig(t)
	g.Policy.UIServices = []string{"ui.kitchensink"}
	const secretWindowText = "TOP-SECRET-PASS-998877"
	uiCtl := &fakeUICtl{
		fakeCtl: f,
		replies: map[string]json.RawMessage{
			"ui.kitchensink/tree@v1": json.RawMessage(`{"schema":"aurora.ui.tree/1","service":"ui.kitchensink","windows":[{"index":0,"title":"Vault","root":{"token":1,"text":[{"text":"` + secretWindowText + `\u001b[31m"}]}}]}`),
			"ui.kitchensink/node@v1": json.RawMessage(`{"schema":"aurora.ui.tree/1","window":0,"node":{"token":1,"name":"passField","text":[{"text":"` + secretWindowText + `"}]}}`),
			"ui.kitchensink/text@v1": json.RawMessage(`{"schema":"aurora.ui.tree/1","window":0,"token":1,"deep":true,"text":"` + secretWindowText + `"}`),
		},
	}
	g.Ctl = uiCtl

	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatalf("Tools: %v", err)
	}
	wantTools := map[string]bool{
		"aurora.ui.kitchensink.tree_v1": false,
		"aurora.ui.kitchensink.node_v1": false,
		"aurora.ui.kitchensink.text_v1": false,
	}
	for _, tl := range tools {
		if _, ok := wantTools[tl.Name]; ok {
			wantTools[tl.Name] = true
			if tl.Annotations["readOnlyHint"] != true || tl.Annotations["destructiveHint"] != false {
				t.Errorf("%s annotations = %+v, want readOnlyHint=true destructiveHint=false", tl.Name, tl.Annotations)
			}
			if tl.Meta["aurora/ephemeral"] != true {
				t.Errorf("%s missing aurora/ephemeral=true meta", tl.Name)
			}
		}
	}
	for name, seen := range wantTools {
		if !seen {
			t.Fatalf("missing expected UI tool %s", name)
		}
	}

	// Call tree_v1, node_v1, and text_v1.
	treeRes := g.Call(context.Background(), "agent-ui", "aurora.ui.kitchensink.tree_v1", args(map[string]any{"window": 0, "depth": 2, "text": true}))
	if treeRes.Status != StatusOK || !strings.Contains(string(treeRes.Result), secretWindowText) {
		t.Fatalf("tree_v1 failed: %+v", treeRes)
	}
	if strings.Contains(string(treeRes.Result), `\u001b`) || strings.Contains(string(treeRes.Result), "\x1b") {
		t.Fatalf("terminal escape survived cleanJSON in tree_v1: %s", treeRes.Result)
	}

	nodeRes := g.Call(context.Background(), "agent-ui", "aurora.ui.kitchensink.node_v1", args(map[string]any{"window": 0, "token": 1}))
	if nodeRes.Status != StatusOK || !strings.Contains(string(nodeRes.Result), "passField") {
		t.Fatalf("node_v1 failed: %+v", nodeRes)
	}

	textRes := g.Call(context.Background(), "agent-ui", "aurora.ui.kitchensink.text_v1", args(map[string]any{"window": 0, "token": 1, "deep": true}))
	if textRes.Status != StatusOK || !strings.Contains(string(textRes.Result), secretWindowText) {
		t.Fatalf("text_v1 failed: %+v", textRes)
	}

	// Bad arguments are refused before reaching UIController.
	badRes := g.Call(context.Background(), "agent-ui", "aurora.ui.kitchensink.node_v1", args(map[string]any{"window": 0}))
	if badRes.Status != StatusRefused || !badRes.IsError() {
		t.Fatalf("missing required token must be refused: %+v", badRes)
	}
	if len(uiCtl.calls) != 3 {
		t.Fatalf("expected 3 UI calls to reach controller, got %d", len(uiCtl.calls))
	}

	// Audit events must carry metadata only and NEVER contain drawn window text (ADR 0017).
	ev := a.all()
	if strings.Contains(ev, secretWindowText) {
		t.Fatalf("ADR 0017 violation: drawn window text leaked into audit log:\n%s", ev)
	}
	if !strings.Contains(ev, `"ui_service":"ui.kitchensink"`) || !strings.Contains(ev, `"ephemeral":true`) || !strings.Contains(ev, `"result_bytes":`) {
		t.Fatalf("expected metadata-only ui audit fields:\n%s", ev)
	}
	if strings.Contains(ev, `"result":`) {
		t.Fatalf("ui audit events must not include result field:\n%s", ev)
	}
}

func TestCallResultStatesAndCommitted(t *testing.T) {
	g, f, _, root := rig(t)
	g.Policy.Effects = []string{"read", "write", "destructive", "external"}
	f.verbs = append(f.verbs, invoke.Verb{
		Name: "send@v1", App: "app.a", Effect: "external", Accepts: []string{"text/plain"}, Summary: "send",
	})
	f.desc["app.a/send@v1"] = describeReply{Description: invoke.Description{App: "app.a", Verb: "send@v1", Effect: "external"}}
	if err := g.Start(context.Background()); err != nil {
		t.Fatal(err)
	}
	in := filepath.Join(root, "a.png")
	txt := filepath.Join(root, "doc.txt")
	os.WriteFile(in, []byte("png"), 0o644)
	os.WriteFile(txt, []byte("hi"), 0o644)

	// 1. Completed read.
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		return invoke.Result{OK: true, Result: json.RawMessage(`{"w":1}`), Isolated: isoTrue()}, nil
	}
	r := g.Call(context.Background(), "agent", "app.a.identify_v1", args(map[string]any{"input": in}))
	if r.Status != StatusOK || r.State != StateCompleted || r.Committed != "" {
		t.Fatalf("read result: %+v", r)
	}

	// 2. Cancelled write.
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		return invoke.Result{}, &invoke.Error{Verb: "registry.invoke@v1", Msg: "cancelled: copy@v1 was cancelled", Detail: "output file discarded"}
	}
	r = g.Call(context.Background(), "agent", "app.a.resize_v1", args(map[string]any{"input": in, "output": filepath.Join(root, "out.png"), "width": 10}))
	if r.Status != StatusCancelled || r.State != StateCancelled || !r.IsError() {
		t.Fatalf("cancelled result: %+v", r)
	}
	lu := g.Call(context.Background(), "agent", ResultTool, args(map[string]any{"call_id": r.CallID}))
	if lu.Status != StatusCancelled || lu.State != StateCancelled {
		t.Fatalf("aurora_result for cancelled: %+v", lu)
	}

	// 3. External: awaiting_approval -> committed_external.
	release := make(chan struct{})
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		f.appr <- invoke.ApprovalRequest{RequestID: "ext-1", GatewayCallID: r.GatewayCallID, App: "app.a", Verb: "send@v1", Effect: "external", TimeoutSeconds: 30}
		<-release
		return invoke.Result{OK: true, Output: r.Output, Committed: "external", Isolated: isoTrue(),
			Approval: json.RawMessage(`{"required":true,"route":"compositor","decision":"allow","request_id":"ext-1"}`)}, nil
	}
	r = g.Call(context.Background(), "agent", "app.a.send_v1", args(map[string]any{"input": txt, "output": filepath.Join(root, "sent.json")}))
	if r.Status != StatusAwaiting || r.State != StateAwaitingApproval {
		t.Fatalf("awaiting external result: %+v", r)
	}
	close(release)
	var final CallResult
	for i := 0; i < 100; i++ {
		final = g.Call(context.Background(), "agent", ResultTool, args(map[string]any{"call_id": r.CallID}))
		if final.Status != StatusAwaiting && final.Status != StatusRunning {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if final.Status != StatusOK || final.State != StateCommittedExternal || final.Committed != "external" {
		t.Fatalf("final external result: %+v", final)
	}

	// 4. Denied destructive -> state: denied.
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		return invoke.Result{}, &invoke.Error{Verb: "registry.invoke@v1", Msg: "approval_denied: denied", Detail: "request r2; nothing was run"}
	}
	r = g.Call(context.Background(), "agent", "app.a.redact_v1", args(map[string]any{"input": txt, "output": filepath.Join(root, "red.txt")}))
	if r.Status != StatusDenied || r.State != StateDenied {
		t.Fatalf("denied result: %+v", r)
	}
}

func TestBatchInputsSchemaAndRootConfinement(t *testing.T) {
	g, f, _, root := rig(t)
	f.verbs = append(f.verbs, invoke.Verb{
		Name: "pack@v1", App: "app.a", Effect: "write", Cardinality: "many",
		Accepts: []string{"image/png"}, Summary: "pack many",
	})
	f.desc["app.a/pack@v1"] = describeReply{Description: invoke.Description{
		App: "app.a", Verb: "pack@v1", Effect: "write", Cardinality: "many",
	}}
	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	var packTool, resizeTool *Tool
	for i := range tools {
		switch tools[i].Name {
		case "app.a.pack_v1":
			packTool = &tools[i]
		case "app.a.resize_v1":
			resizeTool = &tools[i]
		}
	}
	if packTool == nil || resizeTool == nil {
		t.Fatalf("missing tools: pack=%v resize=%v", packTool != nil, resizeTool != nil)
	}
	packProps := packTool.InputSchema["properties"].(map[string]any)
	if _, ok := packProps["inputs"]; !ok {
		t.Fatalf("batch tool missing inputs in schema: %+v", packTool.InputSchema)
	}
	if packTool.Meta["aurora/cardinality"] != "many" {
		t.Fatalf("batch tool missing aurora/cardinality meta: %+v", packTool.Meta)
	}
	resizeProps := resizeTool.InputSchema["properties"].(map[string]any)
	if _, ok := resizeProps["inputs"]; ok {
		t.Fatalf("single tool should not expose inputs: %+v", resizeTool.InputSchema)
	}

	in1 := filepath.Join(root, "1.png")
	in2 := filepath.Join(root, "2.png")
	out := filepath.Join(root, "out.png")
	os.WriteFile(in1, []byte("a"), 0o644)
	os.WriteFile(in2, []byte("b"), 0o644)

	outsideDir, _ := filepath.EvalSymlinks(t.TempDir())
	outside := filepath.Join(outsideDir, "secret.png")
	os.WriteFile(outside, []byte("s"), 0o644)

	// Single tool rejects inputs[].
	res := g.Call(context.Background(), "agent", "app.a.resize_v1", args(map[string]any{
		"inputs": []string{in1, in2}, "output": out, "width": 10,
	}))
	if res.Status != StatusRefused || res.State != StateFailed {
		t.Fatalf("single tool should refuse inputs: %+v", res)
	}

	// Batch tool confines every path in inputs[] against Policy.Roots.
	res = g.Call(context.Background(), "agent", "app.a.pack_v1", args(map[string]any{
		"inputs": []string{in1, outside}, "output": out,
	}))
	if res.Status != StatusRefused || f.count() != 0 {
		t.Fatalf("outside path in inputs[] must be refused before Invoke: res=%+v count=%d", res, f.count())
	}

	// Valid batch call forwards Inputs to Controller.Invoke.
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		return invoke.Result{OK: true, Output: r.Output, Committed: "local", Isolated: isoTrue()}, nil
	}
	res = g.Call(context.Background(), "agent", "app.a.pack_v1", args(map[string]any{
		"inputs": []string{in1, in2}, "output": out,
	}))
	if res.Status != StatusOK || res.State != StateCompleted || res.Committed != "local" {
		t.Fatalf("valid batch call failed: %+v", res)
	}
	if f.count() != 1 || len(f.invoked[0].Inputs) != 2 || f.invoked[0].Inputs[0] != in1 || f.invoked[0].Inputs[1] != in2 {
		t.Fatalf("invoked request missing batch inputs: %+v", f.invoked)
	}
}
