package launcher

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/contracts/recipe"
)

func writeChronicleChainLog(t *testing.T) string {
	t.Helper()
	dir := t.TempDir()

	var b logBuilder
	// Step 1: resize /work/photo.png -> /work/photo.resize.png (width=600)
	p1, _ := json.Marshal(map[string]any{
		"app": "org.aurora.lumen", "verb": "resize@v1",
		"input": "/work/photo.png", "output": "/work/photo.resize.png",
		"args": map[string]any{"width": 600},
	})
	id1 := b.add(proto.Envelope{From: "uid1000:aurora", To: "registry", Kind: proto.KindRequest, Verb: verbInvoke}, string(p1))
	b.reply(id1, `{"ok":true,"output":"/work/photo.resize.png","committed":"local","provenance":{"file":"/work/photo.resize.png","app":"org.aurora.lumen","verb":"resize@v1","inputs":["/work/photo.png"],"ts":"T1"}}`)

	// Step 2: export /work/photo.resize.png -> /work/photo.web.jpg (format="jpg", quality=85)
	p2, _ := json.Marshal(map[string]any{
		"app": "org.aurora.lumen", "verb": "export@v1",
		"input": "/work/photo.resize.png", "output": "/work/photo.web.jpg",
		"args": map[string]any{"format": "jpg", "quality": 85},
	})
	id2 := b.add(proto.Envelope{From: "uid1000:aurora", To: "registry", Kind: proto.KindRequest, Verb: verbInvoke}, string(p2))
	b.reply(id2, `{"ok":true,"output":"/work/photo.web.jpg","committed":"local","provenance":{"file":"/work/photo.web.jpg","app":"org.aurora.lumen","verb":"export@v1","inputs":["/work/photo.resize.png"],"ts":"T2"}}`)

	var data []byte
	for _, e := range b.out {
		line, err := json.Marshal(e)
		if err != nil {
			t.Fatalf("Marshal envelope: %v", err)
		}
		data = append(data, append(line, '\n')...)
	}
	if err := os.WriteFile(filepath.Join(dir, "seg-000001.jsonl"), data, 0o600); err != nil {
		t.Fatalf("WriteFile: %v", err)
	}
	return dir
}

func TestRecipeSaveListShowAndRun(t *testing.T) {
	logDir := writeChronicleChainLog(t)
	recipeDir := t.TempDir()
	png, _, _ := writeImages(t)

	be := newFake()
	env, out, errb := harness(be, "")
	env.RecipeDir = recipeDir

	// 1. Save recipe from Chronicle log.
	if code := Run(env, []string{"recipe", "save", "web-photo", "--from-log", logDir, "--name", "Web Photo"}); code != 0 {
		t.Fatalf("recipe save failed (%d): out=%s err=%s", code, out.String(), errb.String())
	}
	mustContain(t, out.String(), "Saved recipe web-photo", "2 step(s)", "3 param(s)")

	// 2. List recipes.
	out.Reset()
	errb.Reset()
	if code := Run(env, []string{"recipe", "list"}); code != 0 {
		t.Fatalf("recipe list failed (%d): %s", code, errb.String())
	}
	mustContain(t, out.String(), "web-photo", "Web Photo", "2 step(s)")

	// 3. Show recipe.
	out.Reset()
	errb.Reset()
	if code := Run(env, []string{"recipe", "show", "web-photo"}); code != 0 {
		t.Fatalf("recipe show failed (%d): %s", code, errb.String())
	}
	mustContain(t, out.String(), "Recipe: web-photo", "resize@v1", "export@v1", "input=$prev")

	// 4. Run saved recipe with --input and --arg overrides.
	out.Reset()
	errb.Reset()
	finalOut := filepath.Join(filepath.Dir(png), "final.jpg")
	if code := Run(env, []string{"recipe", "run", "web-photo", "--input", png, "--arg", "width=320", "--arg", "format=webp", "--output", finalOut}); code != 0 {
		t.Fatalf("recipe run failed (%d): out=%s err=%s", code, out.String(), errb.String())
	}
	if len(be.invokes) != 2 {
		t.Fatalf("expected 2 invokes, got %d", len(be.invokes))
	}
	if be.invokes[0].Verb != "resize@v1" || be.invokes[0].Input != png {
		t.Errorf("step 0 invoke = %+v", be.invokes[0])
	}
	if string(be.invokes[0].Args["width"]) != "320" {
		t.Errorf("step 0 width = %s, want 320", be.invokes[0].Args["width"])
	}
	if be.invokes[1].Verb != "export@v1" || be.invokes[1].Input != be.invokes[0].Output || be.invokes[1].Output != finalOut {
		t.Errorf("step 1 invoke = %+v (step0 out=%s)", be.invokes[1], be.invokes[0].Output)
	}
	if string(be.invokes[1].Args["format"]) != `"webp"` || string(be.invokes[1].Args["quality"]) != "85" {
		t.Errorf("step 1 args = %v", be.invokes[1].Args)
	}
	mustContain(t, out.String(), "Recipe complete: state=completed", finalOut)
}

func TestRecipeRunFailsClosedOnUnknownVerbAndStopsOnError(t *testing.T) {
	recipeDir := t.TempDir()
	png, _, _ := writeImages(t)
	store := recipe.NewStore(recipeDir)

	// Recipe referencing an unregistered verb must fail closed before running step 0.
	bad := &recipe.Recipe{
		Schema: 1, ID: "unknown-verb", Name: "Unknown",
		Steps: []recipe.Step{
			{App: "org.aurora.lumen", Verb: "resize@v1", Input: "$input"},
			{App: "org.aurora.ghost", Verb: "nope@v1", Input: "$prev"},
		},
	}
	if _, err := store.Save(bad, false); err != nil {
		t.Fatal(err)
	}

	be := newFake()
	env, out, errb := harness(be, "")
	env.RecipeDir = recipeDir
	if code := Run(env, []string{"recipe", "run", "unknown-verb", "--input", png}); code == 0 {
		t.Fatalf("expected failure for unregistered verb; out=%s", out.String())
	}
	if len(be.invokes) != 0 {
		t.Fatalf("must fail closed before running any step; invoked=%d", len(be.invokes))
	}
	mustContain(t, errb.String(), "not registered")

	// Failing step stops the pipeline cleanly.
	two := &recipe.Recipe{
		Schema: 1, ID: "two-step", Name: "Two Step",
		Steps: []recipe.Step{
			{App: "org.aurora.lumen", Verb: "resize@v1", Input: "$input"},
			{App: "org.aurora.lumen", Verb: "export@v1", Input: "$prev"},
		},
	}
	if _, err := store.Save(two, false); err != nil {
		t.Fatal(err)
	}
	be.fail = "disk_full"
	out.Reset()
	errb.Reset()
	if code := Run(env, []string{"recipe", "run", "two-step", "--input", png}); code == 0 {
		t.Fatalf("expected non-zero exit when step fails")
	}
	if len(be.invokes) != 1 {
		t.Fatalf("step 2 must not execute after step 1 fails; invokes=%d", len(be.invokes))
	}
	if !strings.Contains(errb.String(), "disk_full") {
		t.Errorf("expected disk_full in stderr, got: %s", errb.String())
	}
}

func TestRecipeSaveTracesOutputChainAndHandlesEmptyDir(t *testing.T) {
	logDir := writeChronicleChainLog(t)
	recipeDir := t.TempDir()
	be := newFake()
	env, out, errb := harness(be, "")
	env.RecipeDir = recipeDir

	// Empty list exits 0.
	if code := Run(env, []string{"recipe", "list"}); code != 0 {
		t.Fatalf("empty list failed: %d %s", code, errb.String())
	}
	mustContain(t, out.String(), "no recipes")

	// Save tracing exact target output file.
	out.Reset()
	if code := Run(env, []string{"recipe", "save", "traced", "--from-log", logDir, "--output", "/work/photo.web.jpg"}); code != 0 {
		t.Fatalf("traced save failed: %d %s", code, errb.String())
	}
	b, err := os.ReadFile(filepath.Join(recipeDir, "traced.recipe.toml"))
	if err != nil {
		t.Fatal(err)
	}
	r, err := recipe.Parse(b)
	if err != nil || len(r.Steps) != 2 || r.Steps[1].Input != "$prev" {
		t.Fatalf("traced recipe unexpected: err=%v r=%+v", err, r)
	}

	// Usage error returns 2.
	if code := Run(env, []string{"recipe", "bogus"}); code != 2 {
		t.Fatalf("unknown subcommand code=%d, want 2", code)
	}
}
