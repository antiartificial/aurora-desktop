package recipe

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"

	"github.com/antiartificial/aurora/contracts/invoke"
)

const sampleTOML = `schema = 1
id = "web-photo"
name = "Resize and export for web"
description = "Downscale an image and export as JPEG."
accepts = ["image/png", "image/jpeg"]

[[param]]
name = "width"
type = "int"
label = "Width"
default = 1200
min = 64
max = 8192

[[param]]
name = "quality"
type = "float"
default = 0.85
min = 0.1
max = 1.0

[[param]]
name = "strip"
type = "bool"
default = true

[[param]]
name = "format"
type = "enum"
default = "jpeg"
options = ["jpeg", "webp", "png"]

[[param]]
name = "watermark"
type = "path"
required = false

[[param]]
name = "tag"
type = "string"
default = "web"

[[step]]
id = "resize"
app = "org.aurora.lumen"
verb = "resize@v1"
input = "$input"
[step.args]
width = "$param.width"
strip = "$param.strip"

[[step]]
id = "export"
app = "org.aurora.lumen"
verb = "export@v1"
input = "$prev"
[step.args]
format = "$param.format"
quality = "$param.quality"
tag = "$param.tag"
`

func TestParseValidateAndRoundTrip(t *testing.T) {
	r, err := Parse([]byte(sampleTOML))
	if err != nil {
		t.Fatalf("Parse valid recipe: %v", err)
	}
	if r.ID != "web-photo" || len(r.Params) != 6 || len(r.Steps) != 2 {
		t.Fatalf("unexpected parsed recipe: %+v", r)
	}
	encoded, err := r.MarshalTOML()
	if err != nil {
		t.Fatalf("MarshalTOML: %v", err)
	}
	r2, err := Parse(encoded)
	if err != nil {
		t.Fatalf("re-parse marshaled TOML: %v\n%s", err, encoded)
	}
	if r2.ID != r.ID || r2.Name != r.Name || len(r2.Params) != len(r.Params) || len(r2.Steps) != len(r.Steps) {
		t.Fatalf("round-trip mismatch:\n got: %+v\nwant: %+v", r2, r)
	}

	// ParseFile round-trip
	p := filepath.Join(t.TempDir(), "web-photo.recipe.toml")
	if err := os.WriteFile(p, encoded, 0o644); err != nil {
		t.Fatal(err)
	}
	r3, err := ParseFile(p)
	if err != nil || r3.ID != "web-photo" {
		t.Fatalf("ParseFile: %v %+v", err, r3)
	}
}

func TestParseRejectsUnknownKeysAndControlFlow(t *testing.T) {
	cases := map[string]string{
		"unknown top-level key": `
schema = 1
id = "bad"
name = "Bad"
eval = "rm -rf /"
[[step]]
app = "org.aurora.lumen"
verb = "resize@v1"
`,
		"branching in step": `
schema = 1
id = "bad-branch"
name = "Bad Branch"
[[step]]
app = "org.aurora.lumen"
verb = "resize@v1"
if = "$param.x > 0"
`,
		"loop in step": `
schema = 1
id = "bad-loop"
name = "Bad Loop"
[[step]]
app = "org.aurora.lumen"
verb = "resize@v1"
while = "true"
`,
		"script key": `
schema = 1
id = "bad-script"
name = "Bad Script"
[[step]]
app = "org.aurora.lumen"
verb = "resize@v1"
script = "echo hi"
`,
	}
	for name, src := range cases {
		t.Run(name, func(t *testing.T) {
			if _, err := Parse([]byte(src)); err == nil {
				t.Fatalf("expected error for %s", name)
			}
		})
	}
}

func TestValidateRejectsInvalidIDParamsAndBindings(t *testing.T) {
	f := func(v float64) *float64 { return &v }
	validStep := Step{App: "org.aurora.lumen", Verb: "resize@v1", Input: "$input"}

	cases := map[string]*Recipe{
		"wrong schema": {
			Schema: 2, ID: "ok", Name: "Ok", Steps: []Step{validStep},
		},
		"path traversal id": {
			Schema: 1, ID: "../escape", Name: "Bad", Steps: []Step{validStep},
		},
		"dotdot inside id": {
			Schema: 1, ID: "a..b", Name: "Bad", Steps: []Step{validStep},
		},
		"uppercase id": {
			Schema: 1, ID: "BadID", Name: "Bad", Steps: []Step{validStep},
		},
		"empty steps": {
			Schema: 1, ID: "empty", Name: "Empty",
		},
		"unversioned verb": {
			Schema: 1, ID: "nover", Name: "NoVer",
			Steps: []Step{{App: "org.aurora.lumen", Verb: "resize"}},
		},
		"prev in step 0": {
			Schema: 1, ID: "prev0", Name: "Prev0",
			Steps: []Step{{App: "org.aurora.lumen", Verb: "resize@v1", Input: "$prev"}},
		},
		"unknown param ref": {
			Schema: 1, ID: "unkp", Name: "UnkP",
			Steps: []Step{{App: "org.aurora.lumen", Verb: "resize@v1", Input: "$input", Args: map[string]any{"w": "$param.missing"}}},
		},
		"unknown dollar binding": {
			Schema: 1, ID: "unkb", Name: "UnkB",
			Steps: []Step{{App: "org.aurora.lumen", Verb: "resize@v1", Input: "$step.2"}},
		},
		"inputs in scalar input": {
			Schema: 1, ID: "badin", Name: "BadIn",
			Steps: []Step{{App: "org.aurora.lumen", Verb: "resize@v1", Input: "$inputs"}},
		},
		"int param bound to input path": {
			Schema: 1, ID: "badpath", Name: "BadPath",
			Params: []Param{{Name: "n", Type: ParamInt, Default: int64(5)}},
			Steps:  []Step{{App: "org.aurora.lumen", Verb: "resize@v1", Input: "$param.n"}},
		},
		"min greater than max": {
			Schema: 1, ID: "bounds", Name: "Bounds",
			Params: []Param{{Name: "w", Type: ParamInt, Min: f(100), Max: f(50)}},
			Steps:  []Step{validStep},
		},
		"fractional min on int": {
			Schema: 1, ID: "fracint", Name: "FracInt",
			Params: []Param{{Name: "w", Type: ParamInt, Min: f(1.5)}},
			Steps:  []Step{validStep},
		},
		"default out of bounds": {
			Schema: 1, ID: "oob", Name: "OOB",
			Params: []Param{{Name: "w", Type: ParamInt, Min: f(10), Max: f(20), Default: int64(30)}},
			Steps:  []Step{validStep},
		},
		"enum without options": {
			Schema: 1, ID: "noopt", Name: "NoOpt",
			Params: []Param{{Name: "fmt", Type: ParamEnum}},
			Steps:  []Step{validStep},
		},
		"enum default not in options": {
			Schema: 1, ID: "badenum", Name: "BadEnum",
			Params: []Param{{Name: "fmt", Type: ParamEnum, Options: []string{"png", "jpg"}, Default: "gif"}},
			Steps:  []Step{validStep},
		},
		"options on non-enum": {
			Schema: 1, ID: "str-opt", Name: "StrOpt",
			Params: []Param{{Name: "s", Type: ParamString, Options: []string{"a"}}},
			Steps:  []Step{validStep},
		},
		"min on string": {
			Schema: 1, ID: "str-min", Name: "StrMin",
			Params: []Param{{Name: "s", Type: ParamString, Min: f(1)}},
			Steps:  []Step{validStep},
		},
		"duplicate param": {
			Schema: 1, ID: "dupp", Name: "DupP",
			Params: []Param{{Name: "w", Type: ParamInt}, {Name: "w", Type: ParamInt}},
			Steps:  []Step{validStep},
		},
		"duplicate step id": {
			Schema: 1, ID: "dups", Name: "DupS",
			Steps: []Step{
				{ID: "s1", App: "org.aurora.lumen", Verb: "resize@v1", Input: "$input"},
				{ID: "s1", App: "org.aurora.lumen", Verb: "export@v1", Input: "$prev"},
			},
		},
	}

	for name, r := range cases {
		t.Run(name, func(t *testing.T) {
			if err := r.Validate(); err == nil {
				t.Fatalf("expected validation error for %s", name)
			}
		})
	}
}

func TestRollupEffectOrderingAndFailClosed(t *testing.T) {
	effects := map[string]invoke.Effect{
		"org.aurora.lumen/identify@v1": invoke.EffectRead,
		"org.aurora.lumen/resize@v1":   invoke.EffectWrite,
		"org.aurora.shred/wipe@v1":     invoke.EffectDestructive,
		"org.aurora.net/upload@v1":     invoke.EffectExternal,
		"org.aurora.bad/mystery@v1":    invoke.Effect("bogus"),
	}
	lookup := func(app, verb string) (invoke.Effect, error) {
		e, ok := effects[app+"/"+verb]
		if !ok {
			return "", errors.New("verb not found")
		}
		return e, nil
	}

	mkRecipe := func(pairs ...[2]string) *Recipe {
		r := &Recipe{Schema: 1, ID: "r", Name: "R"}
		for _, p := range pairs {
			r.Steps = append(r.Steps, Step{App: p[0], Verb: p[1]})
		}
		return r
	}

	tests := []struct {
		name  string
		steps [][2]string
		want  invoke.Effect
	}{
		{"read only", [][2]string{{"org.aurora.lumen", "identify@v1"}}, invoke.EffectRead},
		{"read + write = write", [][2]string{{"org.aurora.lumen", "identify@v1"}, {"org.aurora.lumen", "resize@v1"}}, invoke.EffectWrite},
		{"write + destructive = destructive", [][2]string{{"org.aurora.lumen", "resize@v1"}, {"org.aurora.shred", "wipe@v1"}}, invoke.EffectDestructive},
		{"destructive + external = external", [][2]string{{"org.aurora.shred", "wipe@v1"}, {"org.aurora.net", "upload@v1"}}, invoke.EffectExternal},
		{"external + read = external", [][2]string{{"org.aurora.net", "upload@v1"}, {"org.aurora.lumen", "identify@v1"}}, invoke.EffectExternal},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			got, err := mkRecipe(tc.steps...).RollupEffect(lookup)
			if err != nil {
				t.Fatalf("RollupEffect: %v", err)
			}
			if got != tc.want {
				t.Fatalf("RollupEffect = %q, want %q", got, tc.want)
			}
		})
	}

	// Fail closed on missing verb, unknown effect, or nil lookup.
	if _, err := mkRecipe([2]string{"org.aurora.lumen", "resize@v1"}, [2]string{"org.aurora.nope", "ghost@v1"}).RollupEffect(lookup); err == nil {
		t.Fatal("expected fail-closed error for missing verb")
	}
	if _, err := mkRecipe([2]string{"org.aurora.bad", "mystery@v1"}).RollupEffect(lookup); err == nil {
		t.Fatal("expected fail-closed error for unknown effect class")
	}
	if _, err := mkRecipe([2]string{"org.aurora.lumen", "identify@v1"}).RollupEffect(nil); err == nil {
		t.Fatal("expected fail-closed error for nil lookup")
	}
}

func TestSaveFromProvenanceChainsPrevAndSynthesizesParams(t *testing.T) {
	chain := []ProvenanceStep{
		{
			App:    "org.aurora.lumen",
			Verb:   "resize@v1",
			Input:  "/home/alice/photo.png",
			Output: "/home/alice/photo.resize.png",
			Args:   map[string]any{"width": float64(800), "keep_aspect": true},
		},
		{
			App:    "org.aurora.lumen",
			Verb:   "export@v1",
			Input:  "/home/alice/photo.resize.png",
			Output: "/home/alice/photo.resize.export.jpg",
			Args:   map[string]any{"format": "jpg", "quality": 0.9, "width": float64(400)},
		},
	}

	r, err := SaveFromProvenance("alice-web", "Alice Web Pipeline", chain)
	if err != nil {
		t.Fatalf("SaveFromProvenance: %v", err)
	}
	if len(r.Steps) != 2 {
		t.Fatalf("want 2 steps, got %d", len(r.Steps))
	}
	if r.Steps[0].Input != "$input" {
		t.Errorf("step 0 input = %q, want $input", r.Steps[0].Input)
	}
	if r.Steps[1].Input != "$prev" {
		t.Errorf("step 1 input = %q, want $prev", r.Steps[1].Input)
	}
	if r.Steps[0].Output != "" || r.Steps[1].Output != "" {
		t.Errorf("saved recipe must not hardcode personal output paths: step0=%q step1=%q", r.Steps[0].Output, r.Steps[1].Output)
	}

	// Verify typed params synthesized and disambiguated cleanly.
	byName := map[string]Param{}
	for _, p := range r.Params {
		byName[p.Name] = p
	}
	if p, ok := byName["width"]; !ok || p.Type != ParamInt || p.Default != int64(800) {
		t.Errorf("width param = %+v, want int default 800", p)
	}
	if p, ok := byName["keep_aspect"]; !ok || p.Type != ParamBool || p.Default != true {
		t.Errorf("keep_aspect param = %+v, want bool default true", p)
	}
	if p, ok := byName["format"]; !ok || p.Type != ParamString || p.Default != "jpg" {
		t.Errorf("format param = %+v, want string default jpg", p)
	}
	if p, ok := byName["quality"]; !ok || p.Type != ParamFloat || p.Default != 0.9 {
		t.Errorf("quality param = %+v, want float default 0.9", p)
	}
	if p, ok := byName["width_step2"]; !ok || p.Type != ParamInt || p.Default != int64(400) {
		t.Errorf("width_step2 param = %+v, want int default 400", p)
	}

	// Must marshal cleanly and round-trip via Parse without containing Alice's personal path.
	raw, err := r.MarshalTOML()
	if err != nil {
		t.Fatalf("MarshalTOML: %v", err)
	}
	if strings.Contains(string(raw), "/home/alice") {
		t.Fatalf("saved TOML leaked personal file path:\n%s", raw)
	}
	if _, err := Parse(raw); err != nil {
		t.Fatalf("Parse saved TOML: %v\n%s", err, raw)
	}
}

func TestRunnerExecutesSequentiallyAndChainsOutputs(t *testing.T) {
	r, err := Parse([]byte(sampleTOML))
	if err != nil {
		t.Fatal(err)
	}
	rn, err := NewRunner(r)
	if err != nil {
		t.Fatal(err)
	}

	var calls []invoke.Request
	exec := ExecutorFunc(func(_ context.Context, req invoke.Request) (invoke.Result, error) {
		calls = append(calls, req)
		return invoke.Result{
			OK:         true,
			Output:     req.Output,
			Committed:  "local",
			Provenance: json.RawMessage(`{"verb":"` + req.Verb + `","committed":"local"}`),
		}, nil
	})

	res, err := rn.Run(context.Background(), exec, RunRequest{
		Input:        "/work/in.png",
		Output:       "/work/final.webp",
		Params:       map[string]any{"width": 640, "format": "webp"},
		DeriveOutput: DefaultStepOutput,
	})
	if err != nil {
		t.Fatalf("Run: %v", err)
	}
	if !res.OK || res.State != StateCompleted || res.Committed != "local" {
		t.Fatalf("unexpected run result: %+v", res)
	}
	if res.CompletedSteps != 2 || res.TotalSteps != 2 || res.Output != "/work/final.webp" {
		t.Fatalf("unexpected completion counts/output: %+v", res)
	}
	if len(calls) != 2 {
		t.Fatalf("want 2 invokes, got %d", len(calls))
	}
	if calls[0].Input != "/work/in.png" || calls[0].Output != "/work/in.step1.resize.png" {
		t.Errorf("step 0 paths: in=%q out=%q", calls[0].Input, calls[0].Output)
	}
	if calls[1].Input != "/work/in.step1.resize.png" || calls[1].Output != "/work/final.webp" {
		t.Errorf("step 1 paths: in=%q out=%q", calls[1].Input, calls[1].Output)
	}
	if string(calls[0].Args["width"]) != "640" || string(calls[0].Args["strip"]) != "true" {
		t.Errorf("step 0 args: %v", calls[0].Args)
	}
	if string(calls[1].Args["format"]) != `"webp"` || string(calls[1].Args["quality"]) != "0.85" {
		t.Errorf("step 1 args: %v", calls[1].Args)
	}
}

func TestRunnerStopsOnErrorDenialAndCancelPreservingCommitted(t *testing.T) {
	r := &Recipe{
		Schema: 1, ID: "three-step", Name: "Three Step",
		Steps: []Step{
			{ID: "s1", App: "org.aurora.net", Verb: "upload@v1", Input: "$input"},
			{ID: "s2", App: "org.aurora.shred", Verb: "wipe@v1", Input: "$prev"},
			{ID: "s3", App: "org.aurora.lumen", Verb: "identify@v1", Input: "$prev"},
		},
	}
	rn, err := NewRunner(r)
	if err != nil {
		t.Fatal(err)
	}

	t.Run("denial at step 2 stops step 3 and preserves external committed", func(t *testing.T) {
		called := 0
		exec := ExecutorFunc(func(_ context.Context, req invoke.Request) (invoke.Result, error) {
			called++
			if called == 1 {
				return invoke.Result{OK: true, Output: "/work/s1.out", Committed: "external"}, nil
			}
			return invoke.Result{}, &invoke.Error{Verb: req.Verb, Msg: "approval_denied", Detail: "user denied"}
		})
		res, err := rn.Run(context.Background(), exec, RunRequest{Input: "/work/in.png"})
		if err == nil {
			t.Fatal("expected denial error")
		}
		if called != 2 {
			t.Fatalf("step 3 must not run after step 2 denial; called=%d", called)
		}
		if res.OK || res.State != StateDenied || res.Committed != "external" || res.CompletedSteps != 1 || len(res.Steps) != 2 {
			t.Fatalf("unexpected denial result: %+v", res)
		}
	})

	t.Run("error at step 2 stops step 3", func(t *testing.T) {
		called := 0
		exec := ExecutorFunc(func(_ context.Context, req invoke.Request) (invoke.Result, error) {
			called++
			if called == 1 {
				return invoke.Result{OK: true, Output: "/work/s1.out", Committed: "local"}, nil
			}
			return invoke.Result{OK: false, Error: "boom", Detail: "disk full"}, nil
		})
		res, err := rn.Run(context.Background(), exec, RunRequest{Input: "/work/in.png"})
		if err == nil || called != 2 || res.State != StateFailed || res.Committed != "local" || res.CompletedSteps != 1 {
			t.Fatalf("unexpected error result: err=%v called=%d res=%+v", err, called, res)
		}
	})

	t.Run("cancel before step 2 stops cleanly", func(t *testing.T) {
		ctx, cancel := context.WithCancel(context.Background())
		called := 0
		exec := ExecutorFunc(func(_ context.Context, req invoke.Request) (invoke.Result, error) {
			called++
			cancel()
			return invoke.Result{OK: true, Output: "/work/s1.out", Committed: "local"}, nil
		})
		res, err := rn.Run(ctx, exec, RunRequest{Input: "/work/in.png"})
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("want context.Canceled, got %v", err)
		}
		if called != 1 || res.State != StateCancelled || res.Committed != "local" || res.CompletedSteps != 1 {
			t.Fatalf("unexpected cancel result: called=%d res=%+v", called, res)
		}
	})
}

func TestRunnerBatchInputsAndParamValidation(t *testing.T) {
	r := &Recipe{
		Schema: 1, ID: "batch-zip", Name: "Batch Zip",
		Params: []Param{
			{Name: "level", Type: ParamInt, Required: true},
		},
		Steps: []Step{
			{App: "org.aurora.archiver", Verb: "pack@v1", Inputs: []string{"$inputs"}, Args: map[string]any{"level": "$param.level"}},
		},
	}
	rn, err := NewRunner(r)
	if err != nil {
		t.Fatal(err)
	}

	// Missing required param fails before invoking anything.
	invoked := 0
	exec := ExecutorFunc(func(_ context.Context, req invoke.Request) (invoke.Result, error) {
		invoked++
		return invoke.Result{OK: true, Output: "/work/out.zip"}, nil
	})
	if _, err := rn.Run(context.Background(), exec, RunRequest{Inputs: []string{"/work/a.txt", "/work/b.txt"}}); err == nil {
		t.Fatal("expected missing required param error")
	}
	if invoked != 0 {
		t.Fatalf("must not invoke when param validation fails; invoked=%d", invoked)
	}

	// Unknown param fails closed.
	if _, err := rn.Run(context.Background(), exec, RunRequest{
		Inputs: []string{"/work/a.txt"},
		Params: map[string]any{"level": 5, "typo": 1},
	}); err == nil {
		t.Fatal("expected unknown param error")
	}

	// Valid batch inputs expand $inputs.
	var gotReq invoke.Request
	exec2 := ExecutorFunc(func(_ context.Context, req invoke.Request) (invoke.Result, error) {
		gotReq = req
		return invoke.Result{OK: true, Output: "/work/out.zip", Committed: "local"}, nil
	})
	res, err := rn.Run(context.Background(), exec2, RunRequest{
		Inputs: []string{"/work/a.txt", "/work/b.txt"},
		Params: map[string]any{"level": 9},
	})
	if err != nil || !res.OK {
		t.Fatalf("batch run failed: %v %+v", err, res)
	}
	if !slices.Equal(gotReq.Inputs, []string{"/work/a.txt", "/work/b.txt"}) || gotReq.Input != "/work/a.txt" {
		t.Fatalf("unexpected batch inputs: input=%q inputs=%v", gotReq.Input, gotReq.Inputs)
	}
}

func TestStoreSaveListLoadAndTraversalRejection(t *testing.T) {
	store := NewStore(t.TempDir())
	r, err := Parse([]byte(sampleTOML))
	if err != nil {
		t.Fatal(err)
	}

	path, err := store.Save(r, false)
	if err != nil {
		t.Fatalf("Save: %v", err)
	}
	if !strings.HasSuffix(path, "web-photo.recipe.toml") {
		t.Fatalf("unexpected saved path %q", path)
	}
	// Duplicate save without overwrite fails with os.ErrExist.
	if _, err := store.Save(r, false); !errors.Is(err, os.ErrExist) {
		t.Fatalf("want os.ErrExist on duplicate save, got %v", err)
	}
	if _, err := store.Save(r, true); err != nil {
		t.Fatalf("Save overwrite: %v", err)
	}

	loaded, err := store.Load("web-photo")
	if err != nil || loaded.ID != "web-photo" {
		t.Fatalf("Load: %v %+v", err, loaded)
	}

	entries, err := store.List()
	if err != nil || len(entries) != 1 || entries[0].ID != "web-photo" || entries[0].Err != nil {
		t.Fatalf("List: %v %+v", err, entries)
	}

	if _, err := store.Load("../secret"); err == nil {
		t.Fatal("expected traversal rejection")
	}
}
