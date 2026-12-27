package main

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"

	"github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/surface"
	"github.com/antiartificial/aurora/gateway"
)

type fakeConn struct {
	gateway.Controller
	handles   []gateway.CapHandle
	surfaces  []surface.Descriptor
	uiCalls   []string
	uiReply   json.RawMessage
	actReply  json.RawMessage
	auditLogs []string
	approvals chan invoke.ApprovalRequest
}

func newFakeConn() *fakeConn {
	return &fakeConn{
		uiReply:   json.RawMessage(`{"schema":"aurora.ui.tree/1","windows":[]}`),
		actReply:  json.RawMessage(`{"ok":true}`),
		approvals: make(chan invoke.ApprovalRequest, 4),
	}
}

func (f *fakeConn) Verbs(context.Context) ([]invoke.Verb, error) { return nil, nil }

func (f *fakeConn) WatchApprovals(context.Context) (<-chan invoke.ApprovalRequest, error) {
	return f.approvals, nil
}

func (f *fakeConn) Publish(topic string, payload []byte) error {
	f.auditLogs = append(f.auditLogs, topic+":"+string(payload))
	return nil
}

func (f *fakeConn) InspectCaps(context.Context) ([]gateway.CapHandle, error) {
	return slices.Clone(f.handles), nil
}

func (f *fakeConn) CallUI(_ context.Context, service, verb string, _ map[string]any) (json.RawMessage, error) {
	f.uiCalls = append(f.uiCalls, service+"/"+verb)
	return f.uiReply, nil
}

func (f *fakeConn) Surfaces(context.Context) ([]surface.Descriptor, error) {
	return slices.Clone(f.surfaces), nil
}

func (f *fakeConn) Act(_ context.Context, _, _, _, _, _ string, _ time.Duration) (json.RawMessage, error) {
	return f.actReply, nil
}

func writePolicyFile(t *testing.T, body map[string]any) string {
	t.Helper()
	b, err := json.Marshal(body)
	if err != nil {
		t.Fatal(err)
	}
	p := filepath.Join(t.TempDir(), "policy.json")
	if err := os.WriteFile(p, b, 0o600); err != nil {
		t.Fatal(err)
	}
	return p
}

func toolNames(tools []gateway.Tool) []string {
	names := make([]string, len(tools))
	for i, tl := range tools {
		names[i] = tl.Name
	}
	return names
}

func TestParseConfigRejectsMissingPolicyAndCapHolder(t *testing.T) {
	cases := [][]string{
		nil,
		{"--socket", "/tmp/bus.sock"},
		{"--recipe-dir", "/tmp/recipes", "--strict-surface-approval"},
		{"--policy", "   ", "--cap-holder", "   "},
	}
	for _, args := range cases {
		if _, err := parseConfig(args); err == nil {
			t.Errorf("parseConfig(%v) succeeded, want error (no default allow-all)", args)
		}
	}

	if _, err := configureGateway(config{}, newFakeConn()); err == nil {
		t.Fatal("configureGateway with empty config succeeded, want error")
	}
}

func TestConfigureGatewayStaticPolicyOnly(t *testing.T) {
	root, _ := filepath.EvalSymlinks(t.TempDir())
	polPath := writePolicyFile(t, map[string]any{
		"label":       "static-agent",
		"apps":        []string{"org.aurora.magick"},
		"effects":     []string{"read"},
		"roots":       []string{root},
		"ui_services": []string{"ui.atlas"},
	})

	cfg, err := parseConfig([]string{"--policy", polPath, "--approval-wait", "5s"})
	if err != nil {
		t.Fatalf("parseConfig: %v", err)
	}
	conn := newFakeConn()
	g, err := configureGateway(cfg, conn)
	if err != nil {
		t.Fatalf("configureGateway: %v", err)
	}

	if g.Policy == nil || g.Policy.Label != "static-agent" {
		t.Fatalf("g.Policy = %+v, want static-agent", g.Policy)
	}
	if g.Caps != nil || g.CapHolder != "" || g.BasePolicy != nil {
		t.Fatalf("static mode must not enable live caps: Caps=%v CapHolder=%q BasePolicy=%+v", g.Caps, g.CapHolder, g.BasePolicy)
	}
	if g.UI != conn {
		t.Fatal("g.UI must always be wired to conn")
	}
	if g.ApprovalWait != 5*time.Second {
		t.Fatalf("g.ApprovalWait = %v, want 5s", g.ApprovalWait)
	}
	if g.RecipeDir != "" || g.StrictSurfaceApproval {
		t.Fatalf("unexpected defaults: RecipeDir=%q StrictSurfaceApproval=%v", g.RecipeDir, g.StrictSurfaceApproval)
	}

	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatalf("Tools: %v", err)
	}
	names := toolNames(tools)
	for _, want := range []string{"aurora.ui.atlas.tree_v1", "aurora.ui.atlas.node_v1", "aurora.ui.atlas.text_v1"} {
		if !slices.Contains(names, want) {
			t.Errorf("expected UI tool %q in %v", want, names)
		}
	}
	res := g.Call(context.Background(), "agent-1", "aurora.ui.atlas.tree_v1", json.RawMessage(`{}`))
	if res.Status != gateway.StatusOK {
		t.Fatalf("UI tool call failed: %+v", res)
	}
	if !slices.Equal(conn.uiCalls, []string{"ui.atlas/tree@v1"}) {
		t.Fatalf("uiCalls = %v, want [ui.atlas/tree@v1]", conn.uiCalls)
	}
	if !strings.Contains(startupSummary(g), `policy "static-agent"`) {
		t.Errorf("unexpected startupSummary: %s", startupSummary(g))
	}
}

func TestConfigureGatewayCapHolderOnly(t *testing.T) {
	const holder = "domain:agent-live:42"
	cfg, err := parseConfig([]string{"--cap-holder", holder})
	if err != nil {
		t.Fatalf("parseConfig: %v", err)
	}
	conn := newFakeConn()
	conn.handles = []gateway.CapHandle{
		{ID: "h1", Resource: "ui:read:ui.kitchensink", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
	}

	g, err := configureGateway(cfg, conn)
	if err != nil {
		t.Fatalf("configureGateway: %v", err)
	}
	if g.Policy != nil || g.BasePolicy != nil {
		t.Fatalf("cap-holder-only mode must leave Policy and BasePolicy nil: Policy=%+v BasePolicy=%+v", g.Policy, g.BasePolicy)
	}
	if g.Caps != conn || g.CapHolder != holder || g.UI != conn {
		t.Fatalf("live cap wiring wrong: Caps=%v CapHolder=%q UI=%v", g.Caps, g.CapHolder, g.UI)
	}

	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatalf("Tools: %v", err)
	}
	if !slices.Contains(toolNames(tools), "aurora.ui.kitchensink.tree_v1") {
		t.Fatalf("expected live UI tool in %v", toolNames(tools))
	}

	// Revoking live handles removes tools immediately (fail closed).
	conn.handles = nil
	tools, err = g.Tools(context.Background())
	if err != nil {
		t.Fatalf("Tools after revoke: %v", err)
	}
	if !slices.Equal(toolNames(tools), []string{gateway.ResultTool}) {
		t.Fatalf("after revoking caps want only [%s], got %v", gateway.ResultTool, toolNames(tools))
	}
	if !strings.Contains(startupSummary(g), `cap-holder "`+holder+`"`) {
		t.Errorf("unexpected startupSummary: %s", startupSummary(g))
	}
}

func TestConfigureGatewayPolicyNarrowsCapHolder(t *testing.T) {
	const holder = "domain:agent-narrow:77"
	polPath := writePolicyFile(t, map[string]any{
		"label":       "narrow-base",
		"ui_services": []string{"ui.atlas"},
	})

	cfg, err := parseConfig([]string{"--policy", polPath, "--cap-holder", holder})
	if err != nil {
		t.Fatalf("parseConfig: %v", err)
	}
	conn := newFakeConn()
	conn.handles = []gateway.CapHandle{
		{ID: "h1", Resource: "ui:read:ui.atlas", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "h2", Resource: "ui:read:ui.secret", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
	}

	g, err := configureGateway(cfg, conn)
	if err != nil {
		t.Fatalf("configureGateway: %v", err)
	}
	if g.Policy != nil {
		t.Fatalf("combined mode must keep Policy nil and store static policy in BasePolicy: Policy=%+v", g.Policy)
	}
	if g.BasePolicy == nil || g.BasePolicy.Label != "narrow-base" {
		t.Fatalf("BasePolicy = %+v, want narrow-base", g.BasePolicy)
	}
	if g.Caps != conn || g.CapHolder != holder || g.UI != conn {
		t.Fatalf("combined mode wiring wrong: Caps=%v CapHolder=%q UI=%v", g.Caps, g.CapHolder, g.UI)
	}

	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatalf("Tools: %v", err)
	}
	names := toolNames(tools)
	if !slices.Contains(names, "aurora.ui.atlas.tree_v1") {
		t.Fatalf("expected allowed intersection tool aurora.ui.atlas.tree_v1 in %v", names)
	}
	if slices.Contains(names, "aurora.ui.secret.tree_v1") {
		t.Fatalf("live handle outside static --policy must be narrowed out, got %v", names)
	}
	if !strings.Contains(startupSummary(g), `narrowed by policy "narrow-base"`) {
		t.Errorf("unexpected startupSummary: %s", startupSummary(g))
	}
}

func TestConfigureGatewayRecipeDir(t *testing.T) {
	root, _ := filepath.EvalSymlinks(t.TempDir())
	recipeDir := t.TempDir()
	polPath := writePolicyFile(t, map[string]any{
		"label":   "recipe-agent",
		"apps":    []string{"org.aurora.magick"},
		"effects": []string{"read", "write"},
		"roots":   []string{root},
	})

	cfg, err := parseConfig([]string{"--policy", polPath, "--recipe-dir", recipeDir})
	if err != nil {
		t.Fatalf("parseConfig: %v", err)
	}
	g, err := configureGateway(cfg, newFakeConn())
	if err != nil {
		t.Fatalf("configureGateway: %v", err)
	}
	if g.RecipeDir != recipeDir {
		t.Fatalf("g.RecipeDir = %q, want %q", g.RecipeDir, recipeDir)
	}

	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatalf("Tools: %v", err)
	}
	names := toolNames(tools)
	for _, want := range []string{gateway.RecipeListTool, gateway.RecipeProposeTool, gateway.RecipeRunTool} {
		if !slices.Contains(names, want) {
			t.Errorf("expected recipe tool %q in %v", want, names)
		}
	}
}

func TestConfigureGatewayStrictSurfaceApproval(t *testing.T) {
	root, _ := filepath.EvalSymlinks(t.TempDir())
	target := filepath.Join(root, "doc.txt")
	if err := os.WriteFile(target, []byte("hello"), 0o600); err != nil {
		t.Fatal(err)
	}
	polPath := writePolicyFile(t, map[string]any{
		"label":   "surface-agent",
		"apps":    []string{"org.aurora.atlas"},
		"effects": []string{"destructive"},
		"roots":   []string{root},
	})

	makeGW := func(extraArgs ...string) *gateway.Gateway {
		args := append([]string{"--policy", polPath}, extraArgs...)
		cfg, err := parseConfig(args)
		if err != nil {
			t.Fatalf("parseConfig(%v): %v", args, err)
		}
		conn := newFakeConn()
		conn.surfaces = []surface.Descriptor{
			{
				App:       "org.aurora.atlas",
				Publisher: "win-1",
				Actions: []surface.Action{
					{ID: "trash", Label: "Move to Trash", Effect: invoke.EffectDestructive},
				},
			},
		}
		g, err := configureGateway(cfg, conn)
		if err != nil {
			t.Fatalf("configureGateway: %v", err)
		}
		if err := g.Start(context.Background()); err != nil {
			t.Fatalf("Start: %v", err)
		}
		return g
	}

	rawArgs, _ := json.Marshal(map[string]any{"input": target})
	const toolName = "org.aurora.atlas.surface.win-1.trash"

	// Default mode: completes with StatusOK and a warning when no approval event arrived.
	nonStrict := makeGW()
	if nonStrict.StrictSurfaceApproval {
		t.Fatal("default StrictSurfaceApproval must be false")
	}
	warnRes := nonStrict.Call(context.Background(), "agent-1", toolName, rawArgs)
	if warnRes.Status != gateway.StatusOK || warnRes.Warning == "" {
		t.Fatalf("non-strict unapproved surface action: got %+v, want StatusOK with Warning", warnRes)
	}

	// Strict mode: fails closed with StatusError and unapproved_surface_action.
	strict := makeGW("--strict-surface-approval")
	if !strict.StrictSurfaceApproval {
		t.Fatal("expected StrictSurfaceApproval=true when flag is passed")
	}
	errRes := strict.Call(context.Background(), "agent-1", toolName, rawArgs)
	if errRes.Status != gateway.StatusError || errRes.Code != "unapproved_surface_action" || !errRes.IsError() {
		t.Fatalf("strict unapproved surface action: got %+v, want StatusError/unapproved_surface_action", errRes)
	}
}
