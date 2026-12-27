package gateway

import (
	"context"
	"encoding/json"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/recipe"
)

func saveTestRecipe(t *testing.T, dir string, r *recipe.Recipe) {
	t.Helper()
	if _, err := recipe.NewStore(dir).Save(r, true); err != nil {
		t.Fatalf("save test recipe %s: %v", r.ID, err)
	}
}

func TestRecipeToolsExposureAndPolicyFiltering(t *testing.T) {
	g, _, _, _ := rig(t)
	rDir := t.TempDir()
	g.RecipeDir = rDir

	// Allowed read+write recipe (app.a)
	saveTestRecipe(t, rDir, &recipe.Recipe{
		Schema: 1, ID: "photo-prep", Name: "Photo Prep",
		Params: []recipe.Param{{Name: "width", Type: recipe.ParamInt, Default: int64(800)}},
		Steps: []recipe.Step{
			{App: "app.a", Verb: "identify@v1", Input: "$input"},
			{App: "app.a", Verb: "resize@v1", Input: "$input", Args: map[string]any{"width": "$param.width", "format": "png"}},
		},
	})
	// Disallowed recipe referencing app.b (outside policy.Apps)
	saveTestRecipe(t, rDir, &recipe.Recipe{
		Schema: 1, ID: "forbidden-app", Name: "Forbidden",
		Steps: []recipe.Step{
			{App: "app.b", Verb: "other@v1", Input: "$input"},
		},
	})
	// Destructive recipe (app.a redact@v1)
	saveTestRecipe(t, rDir, &recipe.Recipe{
		Schema: 1, ID: "redact-flow", Name: "Redact Flow",
		Steps: []recipe.Step{
			{App: "app.a", Verb: "redact@v1", Input: "$input", Args: map[string]any{"word": "secret"}},
		},
	})

	tools, err := g.Tools(context.Background())
	if err != nil {
		t.Fatalf("Tools: %v", err)
	}
	has := map[string]bool{}
	for _, tl := range tools {
		has[tl.Name] = true
	}
	for _, want := range []string{RecipeListTool, RecipeProposeTool, RecipeRunTool} {
		if !has[want] {
			t.Fatalf("expected recipe tool %s in %v", want, has)
		}
	}

	// Policy allows app.a read+write only: list must show photo-prep and hide forbidden-app & redact-flow.
	g.Policy.Effects = []string{invoke.EffectRead, invoke.EffectWrite}
	res := g.Call(context.Background(), "agent-r", RecipeListTool, args(map[string]any{}))
	if res.Status != StatusOK || res.State != StateCompleted {
		t.Fatalf("list failed: %+v", res)
	}
	var listed struct {
		Recipes []struct {
			ID     string `json:"id"`
			Effect string `json:"effect"`
			Steps  int    `json:"steps"`
		} `json:"recipes"`
	}
	if err := json.Unmarshal(res.Result, &listed); err != nil {
		t.Fatalf("unmarshal list: %v (%s)", err, res.Result)
	}
	if len(listed.Recipes) != 1 || listed.Recipes[0].ID != "photo-prep" || listed.Recipes[0].Effect != "write" || listed.Recipes[0].Steps != 2 {
		t.Fatalf("unexpected filtered recipe list: %+v", listed.Recipes)
	}
}

func TestRecipeProposeValidatesRollsUpAndNeverExecutes(t *testing.T) {
	g, f, _, _ := rig(t)
	g.RecipeDir = t.TempDir()

	validTOML := `schema = 1
id = "clean-resize"
name = "Clean Resize"

[[param]]
name = "width"
type = "int"
default = 640
min = 16
max = 4096

[[step]]
app = "app.a"
verb = "identify@v1"
input = "$input"

[[step]]
app = "app.a"
verb = "resize@v1"
input = "$input"
[step.args]
width = "$param.width"
format = "png"
`
	res := g.Call(context.Background(), "agent-p", RecipeProposeTool, args(map[string]any{"toml": validTOML}))
	if res.Status != StatusOK || res.State != StateProposed || res.Effect != invoke.EffectWrite {
		t.Fatalf("propose failed: %+v", res)
	}
	if f.count() != 0 {
		t.Fatalf("propose must NEVER invoke controller; count=%d", f.count())
	}
	var payload struct {
		RecipeID      string `json:"recipe_id"`
		Effect        string `json:"effect"`
		NeedsApproval bool   `json:"needs_approval"`
		TOML          string `json:"toml"`
		Steps         []struct {
			Verb   string `json:"verb"`
			Effect string `json:"effect"`
		} `json:"steps"`
	}
	if err := json.Unmarshal(res.Result, &payload); err != nil {
		t.Fatalf("unmarshal propose result: %v", err)
	}
	if payload.RecipeID != "clean-resize" || payload.Effect != "write" || payload.NeedsApproval || len(payload.Steps) != 2 {
		t.Fatalf("unexpected propose payload: %+v", payload)
	}
	if _, err := recipe.Parse([]byte(payload.TOML)); err != nil {
		t.Fatalf("returned TOML must parse cleanly: %v", err)
	}

	// Refuses unknown verb, disallowed app, or control-flow keys.
	badCases := map[string]string{
		"control flow": `schema = 1
id = "bad-branch"
name = "Bad Branch"
[[step]]
app = "app.a"
verb = "identify@v1"
input = "$input"
if = "true"
`,
		"disallowed app": `schema = 1
id = "bad-app"
name = "Bad"
[[step]]
app = "app.b"
verb = "other@v1"
input = "$input"
`,
		"unknown verb": `schema = 1
id = "bad-verb"
name = "Bad"
[[step]]
app = "app.a"
verb = "ghost@v1"
input = "$input"
`,
	}
	for name, src := range badCases {
		t.Run(name, func(t *testing.T) {
			r := g.Call(context.Background(), "agent-p", RecipeProposeTool, args(map[string]any{"toml": src}))
			if r.Status != StatusRefused || !r.IsError() {
				t.Fatalf("expected refusal for %s, got %+v", name, r)
			}
		})
	}
	if f.count() != 0 {
		t.Fatalf("no controller call allowed during proposals; count=%d", f.count())
	}
}

func TestRecipeRunEnforcesPolicyConfinementAndExecutesThroughController(t *testing.T) {
	g, f, a, root := rig(t)
	g.RecipeDir = t.TempDir()
	png := mk(t, filepath.Join(root, "in.png"), "img")
	out := filepath.Join(root, "final.png")

	saveTestRecipe(t, g.RecipeDir, &recipe.Recipe{
		Schema: 1, ID: "two-resize", Name: "Two Resize",
		Params: []recipe.Param{{Name: "width", Type: recipe.ParamInt, Default: int64(300)}},
		Steps: []recipe.Step{
			{ID: "s1", App: "app.a", Verb: "resize@v1", Input: "$input", Args: map[string]any{"width": "$param.width", "format": "png"}},
			{ID: "s2", App: "app.a", Verb: "resize@v1", Input: "$prev", Args: map[string]any{"width": 150, "format": "png"}},
		},
	})
	saveTestRecipe(t, g.RecipeDir, &recipe.Recipe{
		Schema: 1, ID: "disallowed-app", Name: "Disallowed",
		Steps: []recipe.Step{{App: "app.b", Verb: "other@v1", Input: "$input"}},
	})

	// Happy path through controller.
	res := g.Call(context.Background(), "agent-run", RecipeRunTool, args(map[string]any{
		"id":     "two-resize",
		"input":  png,
		"output": out,
		"params": map[string]any{"width": 500},
	}))
	if res.Status != StatusOK || res.State != StateCompleted || res.Output != out || res.Effect != invoke.EffectWrite {
		t.Fatalf("recipe run failed: %+v", res)
	}
	if f.count() != 2 {
		t.Fatalf("expected 2 controller invokes, got %d", f.count())
	}
	if f.invoked[0].Input != png || f.invoked[1].Input != f.invoked[0].Output || f.invoked[1].Output != out {
		t.Fatalf("chained paths mismatch: step0=(%s->%s) step1=(%s->%s)",
			f.invoked[0].Input, f.invoked[0].Output, f.invoked[1].Input, f.invoked[1].Output)
	}
	if !strings.Contains(a.all(), `"recipe_id":"two-resize"`) {
		t.Fatalf("expected recipe_id in audit log:\n%s", a.all())
	}

	// Input outside policy roots is refused before hitting controller.
	outside := mk(t, filepath.Join(t.TempDir(), "escape.png"), "x")
	ref := g.Call(context.Background(), "agent-run", RecipeRunTool, args(map[string]any{
		"id": "two-resize", "input": outside, "output": out,
	}))
	if ref.Status != StatusRefused || f.count() != 2 {
		t.Fatalf("outside root must be refused without controller invoke: %+v count=%d", ref, f.count())
	}

	// Recipe with disallowed app is refused.
	refApp := g.Call(context.Background(), "agent-run", RecipeRunTool, args(map[string]any{
		"id": "disallowed-app", "input": png,
	}))
	if refApp.Status != StatusRefused || f.count() != 2 {
		t.Fatalf("disallowed app recipe must be refused: %+v count=%d", refApp, f.count())
	}

	// Narrowing policy effects to read-only refuses write recipe.
	g.Policy.Effects = []string{invoke.EffectRead}
	refEff := g.Call(context.Background(), "agent-run", RecipeRunTool, args(map[string]any{
		"id": "two-resize", "input": png, "output": out,
	}))
	if refEff.Status != StatusRefused || f.count() != 2 {
		t.Fatalf("rolled-up write effect must be refused under read-only policy: %+v count=%d", refEff, f.count())
	}
}

func TestRecipeRunDestructiveStopsAtApprovalAndDenySkipsNextStep(t *testing.T) {
	g, f, _, root := rig(t)
	g.RecipeDir = t.TempDir()
	g.ApprovalWait = 500 * time.Millisecond
	txt := mk(t, filepath.Join(root, "doc.txt"), "secret")
	out := filepath.Join(root, "doc.out.txt")

	saveTestRecipe(t, g.RecipeDir, &recipe.Recipe{
		Schema: 1, ID: "redact-then-resize", Name: "Redact Then Resize",
		Steps: []recipe.Step{
			{ID: "redact", App: "app.a", Verb: "redact@v1", Input: "$input", Args: map[string]any{"word": "secret"}},
			{ID: "second", App: "app.a", Verb: "resize@v1", Input: "$prev", Args: map[string]any{"format": "txt"}},
		},
	})

	gate := make(chan struct{})
	f.invoke = func(r invoke.Request) (invoke.Result, error) {
		if r.Verb == "redact@v1" {
			f.appr <- invoke.ApprovalRequest{
				RequestID:      "req-recipe-1",
				App:            r.App,
				Verb:           r.Verb,
				Effect:         invoke.EffectDestructive,
				Args:           json.RawMessage(`{"word":"secret"}`),
				GatewayCallID:  r.GatewayCallID,
				TimeoutSeconds: 30,
			}
			<-gate
			return invoke.Result{}, &invoke.Error{Verb: r.Verb, Msg: "approval_denied", Detail: "operator denied"}
		}
		return invoke.Result{OK: true, Output: r.Output}, nil
	}

	res := g.Call(context.Background(), "agent-d", RecipeRunTool, args(map[string]any{
		"id":     "redact-then-resize",
		"input":  txt,
		"output": out,
	}))
	if res.Status != StatusAwaiting || res.State != StateAwaitingApproval || res.Effect != invoke.EffectDestructive {
		t.Fatalf("expected awaiting_approval for destructive recipe, got %+v", res)
	}
	close(gate)

	// Poll aurora_result until denied.
	deadline := time.Now().Add(2 * time.Second)
	var final CallResult
	for time.Now().Before(deadline) {
		final = g.Call(context.Background(), "agent-d", ResultTool, args(map[string]any{"call_id": res.CallID}))
		if final.Status != StatusAwaiting && final.Status != StatusRunning {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if final.Status != StatusDenied || final.State != StateDenied {
		t.Fatalf("expected denied after operator refusal, got %+v", final)
	}
	if f.count() != 1 {
		t.Fatalf("step 2 must never execute after step 1 denial; count=%d", f.count())
	}
}
