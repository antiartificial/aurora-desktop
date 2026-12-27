package launcher

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"path/filepath"
	"strings"

	"github.com/antiartificial/aurora/bus/buslog"
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/recipe"
)

const recipeUsage = `Usage:
  aurora recipe list [--dir DIR] [--json]
  aurora recipe show <id> [--dir DIR] [--json]
  aurora recipe save <id> [--from-log DIR|FILE] [--name NAME] [--description TEXT] [--output FILE] [--last N] [--overwrite] [--dir DIR]
  aurora recipe run <id> --input PATH [--input PATH...] [--arg k=v]... [--output PATH] [--yes] [--dry-run] [--dir DIR] [--json]
`

func defaultRecipeDir(env *Env) string {
	if env != nil && env.RecipeDir != "" {
		return env.RecipeDir
	}
	return recipe.DefaultDir()
}

func cmdRecipe(env *Env, args []string) int {
	if len(args) == 0 {
		fmt.Fprint(env.Err, recipeUsage)
		return 2
	}
	sub, rest := args[0], args[1:]
	switch sub {
	case "-h", "--help", "help":
		fmt.Fprint(env.Out, recipeUsage)
		return 0
	case "list":
		return cmdRecipeList(env, rest)
	case "show":
		return cmdRecipeShow(env, rest)
	case "save":
		return cmdRecipeSave(env, rest)
	case "run":
		return cmdRecipeRun(env, rest)
	default:
		fmt.Fprintf(env.Err, "aurora recipe: unknown subcommand %q\n\n%s", sub, recipeUsage)
		return 2
	}
}

func cmdRecipeList(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "recipe list", "recipe list [--dir DIR] [--json]", &c)
	dir := fs.String("dir", defaultRecipeDir(env), "recipe directory")
	asJSON := fs.Bool("json", false, "output JSON")
	if _, err := parseInterleaved(fs, args); err != nil {
		return parseFailed(err)
	}
	store := recipe.NewStore(*dir)
	entries, err := store.List()
	if err != nil {
		return fail(env, err)
	}
	if *asJSON {
		type jsonEntry struct {
			ID          string `json:"id"`
			Name        string `json:"name,omitempty"`
			Description string `json:"description,omitempty"`
			Steps       int    `json:"steps,omitempty"`
			Params      int    `json:"params,omitempty"`
			Path        string `json:"path"`
			Error       string `json:"error,omitempty"`
		}
		out := make([]jsonEntry, 0, len(entries))
		for _, e := range entries {
			je := jsonEntry{ID: e.ID, Path: e.Path}
			if e.Err != nil {
				je.Error = e.Err.Error()
			} else if e.Recipe != nil {
				je.Name = e.Recipe.Name
				je.Description = e.Recipe.Description
				je.Steps = len(e.Recipe.Steps)
				je.Params = len(e.Recipe.Params)
			}
			out = append(out, je)
		}
		enc := json.NewEncoder(env.Out)
		enc.SetIndent("", "  ")
		_ = enc.Encode(out)
		return 0
	}
	if len(entries) == 0 {
		fmt.Fprintln(env.Out, "no recipes")
		return 0
	}
	for _, e := range entries {
		if e.Err != nil {
			fmt.Fprintf(env.Out, "%-24s  INVALID (%s)\n", short(e.ID), short(e.Err.Error()))
			continue
		}
		fmt.Fprintf(env.Out, "%-24s  %s  (%d step(s), %d param(s))\n",
			short(e.Recipe.ID), short(e.Recipe.Name), len(e.Recipe.Steps), len(e.Recipe.Params))
	}
	return 0
}

func loadRecipeArg(store *recipe.Store, idOrPath string) (*recipe.Recipe, string, error) {
	if strings.HasSuffix(idOrPath, recipe.FileSuffix) || strings.Contains(idOrPath, string(filepath.Separator)) {
		r, err := recipe.ParseFile(idOrPath)
		return r, idOrPath, err
	}
	p, err := store.Path(idOrPath)
	if err != nil {
		return nil, "", err
	}
	r, err := store.Load(idOrPath)
	return r, p, err
}

func cmdRecipeShow(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "recipe show", "recipe show <id> [--dir DIR] [--json]", &c)
	dir := fs.String("dir", defaultRecipeDir(env), "recipe directory")
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 1 {
		fmt.Fprintln(env.Err, "aurora recipe show: need exactly one recipe id")
		return 2
	}
	r, path, err := loadRecipeArg(recipe.NewStore(*dir), pos[0])
	if err != nil {
		return fail(env, err)
	}
	if *asJSON {
		enc := json.NewEncoder(env.Out)
		enc.SetIndent("", "  ")
		_ = enc.Encode(r)
		return 0
	}
	fmt.Fprintf(env.Out, "Recipe: %s (%s)\n", short(r.ID), short(r.Name))
	fmt.Fprintf(env.Out, "File:   %s\n", short(path))
	if r.Description != "" {
		fmt.Fprintf(env.Out, "About:  %s\n", short(r.Description))
	}
	if len(r.Accepts) > 0 {
		fmt.Fprintf(env.Out, "Accepts: %s\n", strings.Join(r.Accepts, ", "))
	}
	if len(r.Params) > 0 {
		fmt.Fprintln(env.Out, "Params:")
		for _, p := range r.Params {
			extra := ""
			if p.Required {
				extra += " required"
			}
			if p.Default != nil {
				extra += fmt.Sprintf(" default=%v", p.Default)
			}
			if len(p.Options) > 0 {
				extra += fmt.Sprintf(" options=[%s]", strings.Join(p.Options, ","))
			}
			fmt.Fprintf(env.Out, "  %-16s %-8s%s\n", short(p.Name), p.Type, extra)
		}
	}
	fmt.Fprintln(env.Out, "Steps:")
	for i, st := range r.Steps {
		in := st.Input
		if in == "" && len(st.Inputs) > 0 {
			in = strings.Join(st.Inputs, ", ")
		}
		fmt.Fprintf(env.Out, "  %d. %s %s", i+1, short(st.App), short(st.Verb))
		if in != "" {
			fmt.Fprintf(env.Out, "  input=%s", short(in))
		}
		if st.Output != "" {
			fmt.Fprintf(env.Out, "  output=%s", short(st.Output))
		}
		fmt.Fprintln(env.Out)
	}
	return 0
}

func cmdRecipeSave(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "recipe save", "recipe save <id> [--from-log DIR|FILE] [--name NAME] [--description TEXT] [--output FILE] [--last N] [--overwrite] [--dir DIR]", &c)
	dir := fs.String("dir", defaultRecipeDir(env), "recipe directory")
	fromLog := fs.String("from-log", "", "Chronicle bus log directory or seg-*.jsonl file (default: read from busd)")
	name := fs.String("name", "", "human-readable recipe name (default: id)")
	desc := fs.String("description", "", "short recipe description")
	targetOut := fs.String("output", "", "trace the Chronicle provenance chain producing this output file")
	lastN := fs.Int("last", 0, "take only the last N successful invocations from the Chronicle")
	overwrite := fs.Bool("overwrite", false, "replace an existing recipe with the same id")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 1 {
		fmt.Fprintln(env.Err, "aurora recipe save: need exactly one recipe id")
		return 2
	}
	id := pos[0]
	if !recipe.ValidID(id) {
		fmt.Fprintf(env.Err, "aurora recipe save: invalid recipe id %q\n", id)
		return 2
	}

	var entries []proto.Envelope
	if *fromLog != "" {
		entries, err = buslog.ReadFile(*fromLog)
	} else {
		be := env.Backend(c.socket, c.timeout)
		defer be.Close()
		lr, ok := be.(LogReader)
		if !ok {
			return fail(env, errors.New("this backend cannot read the Chronicle log; pass --from-log DIR"))
		}
		entries, err = lr.ReadLog(context.Background())
	}
	if err != nil {
		return fail(env, err)
	}

	steps, err := extractProvenanceSteps(entries, *targetOut, *lastN)
	if err != nil {
		return fail(env, err)
	}

	r, err := recipe.SaveFromProvenance(id, *name, steps)
	if err != nil {
		return fail(env, err)
	}
	r.Description = *desc

	path, err := recipe.NewStore(*dir).Save(r, *overwrite)
	if err != nil {
		return fail(env, err)
	}
	fmt.Fprintf(env.Out, "Saved recipe %s (%d step(s), %d param(s)) -> %s\n",
		short(r.ID), len(r.Steps), len(r.Params), short(path))
	return 0
}

// extractProvenanceSteps correlates Chronicle entries and returns verified
// successful invocations in execution order.
func extractProvenanceSteps(entries []proto.Envelope, targetOutput string, lastN int) ([]recipe.ProvenanceStep, error) {
	tl := correlate(entries)
	var all []recipe.ProvenanceStep
	for _, iv := range tl.invokes {
		if iv.reply == nil || !iv.rp.OK {
			continue
		}
		app := iv.rq.App
		if app == "" {
			app = iv.pv.App
		}
		verb := iv.rq.Verb
		if verb == "" {
			verb = iv.pv.Verb
		}
		if app == "" || verb == "" {
			continue
		}
		output := iv.rp.Output
		if output == "" {
			output = iv.pv.File
		}
		if output == "" {
			output = iv.rq.Output
		}
		var argsMap map[string]any
		rawArgs := iv.rq.Args
		if len(rawArgs) == 0 {
			rawArgs = iv.pv.Args
		}
		if len(rawArgs) > 0 && string(rawArgs) != "null" {
			_ = json.Unmarshal(rawArgs, &argsMap)
		}
		inputs := iv.rq.Inputs
		if len(inputs) == 0 && len(iv.pv.Inputs) > 0 && iv.rq.Input == "" {
			inputs = iv.pv.Inputs
		}
		all = append(all, recipe.ProvenanceStep{
			App:    app,
			Verb:   verb,
			Input:  iv.rq.Input,
			Inputs: inputs,
			Output: output,
			Args:   argsMap,
		})
	}
	if len(all) == 0 {
		return nil, errors.New("no completed verb invocations found in Chronicle log")
	}

	if targetOutput != "" {
		absTarget := targetOutput
		if a, err := filepath.Abs(targetOutput); err == nil {
			absTarget = a
		}
		chain := traceChainForOutput(all, targetOutput, absTarget)
		if len(chain) == 0 {
			return nil, fmt.Errorf("no Chronicle provenance chain found for output %q", targetOutput)
		}
		all = chain
	}
	if lastN > 0 && lastN < len(all) {
		all = all[len(all)-lastN:]
	}
	return all, nil
}

func traceChainForOutput(all []recipe.ProvenanceStep, rawTarget, absTarget string) []recipe.ProvenanceStep {
	match := func(p string) bool { return p != "" && (p == rawTarget || p == absTarget) }
	idx := -1
	for i := len(all) - 1; i >= 0; i-- {
		if match(all[i].Output) {
			idx = i
			break
		}
	}
	if idx < 0 {
		return nil
	}
	var rev []recipe.ProvenanceStep
	visited := map[int]bool{}
	for idx >= 0 && !visited[idx] {
		visited[idx] = true
		cur := all[idx]
		rev = append(rev, cur)
		prevIdx := -1
		need := append([]string(nil), cur.Inputs...)
		if cur.Input != "" {
			need = append([]string{cur.Input}, need...)
		}
		for j := idx - 1; j >= 0 && prevIdx < 0; j-- {
			if all[j].Output == "" {
				continue
			}
			for _, in := range need {
				if in == all[j].Output {
					prevIdx = j
					break
				}
			}
		}
		idx = prevIdx
	}
	for l, r := 0, len(rev)-1; l < r; l, r = l+1, r-1 {
		rev[l], rev[r] = rev[r], rev[l]
	}
	return rev
}

func cmdRecipeRun(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "recipe run", "recipe run <id> --input PATH [--arg k=v]... [--output PATH] [--yes] [--dry-run] [--dir DIR]", &c)
	dir := fs.String("dir", defaultRecipeDir(env), "recipe directory")
	var inputs, kv listFlag
	fs.Var(&inputs, "input", "input file path (repeatable for batch recipes)")
	fs.Var(&kv, "arg", "recipe parameter key=value (repeatable)")
	output := fs.String("output", "", "final output path")
	yes := fs.Bool("yes", false, "TEST AFFORDANCE: allow approval requests without asking (defeats approval)")
	dryRun := fs.Bool("dry-run", false, "validate recipe, roll up effect, and print steps without executing")
	asJSON := fs.Bool("json", false, "output run receipt as JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	env.Yes = *yes
	if len(pos) < 1 || len(pos) > 2 {
		fmt.Fprintln(env.Err, "aurora recipe run: need recipe id (and optional positional input or --input)")
		return 2
	}
	idOrPath := pos[0]
	if len(pos) == 2 {
		inputs = append(inputs, pos[1])
	}

	r, _, err := loadRecipeArg(recipe.NewStore(*dir), idOrPath)
	if err != nil {
		return fail(env, err)
	}

	rawKV, err := parseKV(kv)
	if err != nil {
		fmt.Fprintf(env.Err, "aurora recipe run: %v\n", err)
		return 2
	}
	paramMap, err := coerceRecipeCLIArgs(r, rawKV)
	if err != nil {
		return fail(env, err)
	}

	absInputs := make([]string, 0, len(inputs))
	for _, in := range inputs {
		abs, err := filepath.Abs(in)
		if err != nil {
			return fail(env, err)
		}
		absInputs = append(absInputs, abs)
	}
	absOutput := ""
	if *output != "" {
		absOutput, err = filepath.Abs(*output)
		if err != nil {
			return fail(env, err)
		}
	}

	be := env.Backend(c.socket, c.timeout)
	defer be.Close()
	ctx := context.Background()

	verbs, err := be.Verbs(ctx, "")
	if err != nil {
		return fail(env, err)
	}
	verbEffects := make(map[string]invoke.Effect, len(verbs))
	for _, v := range verbs {
		verbEffects[v.App+"/"+v.Name] = invoke.Effect(v.Effect)
	}
	lookup := func(app, verb string) (invoke.Effect, error) {
		e, ok := verbEffects[app+"/"+verb]
		if !ok {
			return "", fmt.Errorf("verb %s/%s is not registered", app, verb)
		}
		return e, nil
	}
	rolledUp, err := r.RollupEffect(lookup)
	if err != nil {
		return fail(env, err)
	}

	if *dryRun {
		if _, err := r.ResolveParams(paramMap); err != nil {
			return fail(env, err)
		}
		fmt.Fprintf(env.Out, "Dry-run recipe %s (%s) [rolled-up effect: %s, %d step(s)]\n",
			short(r.ID), short(r.Name), rolledUp, len(r.Steps))
		for i, st := range r.Steps {
			e := verbEffects[st.App+"/"+st.Verb]
			fmt.Fprintf(env.Out, "  %d. %s %s [%s]\n", i+1, short(st.App), short(st.Verb), e)
		}
		return 0
	}

	if !*asJSON {
		fmt.Fprintf(env.Out, "Running recipe %s (%s) [effect: %s, %d step(s)]\n",
			short(r.ID), short(r.Name), rolledUp, len(r.Steps))
		if invoke.Gated(string(rolledUp)) {
			fmt.Fprintf(env.Out, "!! recipe has %s effect: gated steps will pause for approval\n", rolledUp)
		}
	}

	if invoke.Gated(string(rolledUp)) {
		if stop, err := startResponder(ctx, env, be, env.Yes); err == nil {
			defer stop()
		}
	}

	rn, err := recipe.NewRunner(r)
	if err != nil {
		return fail(env, err)
	}

	exec := recipe.ExecutorFunc(func(ctx context.Context, req invoke.Request) (invoke.Result, error) {
		stepEff := verbEffects[req.App+"/"+req.Verb]
		if stepEff == invoke.EffectRead {
			req.Output = ""
		}
		if invoke.Gated(string(stepEff)) {
			req.MayBlock = true
		}
		return be.Invoke(ctx, req)
	})

	runReq := recipe.RunRequest{
		Output:       absOutput,
		Params:       paramMap,
		DeriveOutput: recipe.DefaultStepOutput,
	}
	if len(absInputs) == 1 {
		runReq.Input = absInputs[0]
	} else if len(absInputs) > 1 {
		runReq.Input = absInputs[0]
		runReq.Inputs = absInputs
	}

	res, runErr := rn.Run(ctx, exec, runReq)
	if *asJSON && res != nil {
		enc := json.NewEncoder(env.Out)
		enc.SetIndent("", "  ")
		_ = enc.Encode(res)
		if runErr != nil {
			return 1
		}
		return 0
	}
	if res != nil {
		for _, st := range res.Steps {
			status := "OK"
			if !st.OK {
				status = strings.ToUpper(st.State)
			}
			fmt.Fprintf(env.Out, "  [%d/%d] %-9s %s %s", st.StepIndex+1, res.TotalSteps, status, short(st.App), short(st.Verb))
			if st.Output != "" {
				fmt.Fprintf(env.Out, " -> %s", short(st.Output))
			}
			if st.Error != "" {
				fmt.Fprintf(env.Out, " (%s)", short(st.Error))
			}
			fmt.Fprintln(env.Out)
		}
	}
	if runErr != nil {
		if res != nil && res.Committed != "" {
			fmt.Fprintf(env.Err, "aurora: recipe stopped at step %d/%d (state=%s, committed=%s): %s\n",
				res.CompletedSteps+1, res.TotalSteps, res.State, res.Committed, hint(runErr))
			return 1
		}
		return fail(env, runErr)
	}
	fmt.Fprintf(env.Out, "Recipe complete: state=%s", res.State)
	if res.Committed != "" {
		fmt.Fprintf(env.Out, " committed=%s", res.Committed)
	}
	if res.Output != "" {
		fmt.Fprintf(env.Out, " output=%s", short(res.Output))
	}
	fmt.Fprintln(env.Out)
	return 0
}

func coerceRecipeCLIArgs(r *recipe.Recipe, kv map[string]string) (map[string]any, error) {
	if len(kv) == 0 {
		return nil, nil
	}
	byName := make(map[string]recipe.Param, len(r.Params))
	for _, p := range r.Params {
		byName[p.Name] = p
	}
	out := make(map[string]any, len(kv))
	for k, text := range kv {
		p, ok := byName[k]
		if !ok {
			return nil, fmt.Errorf("unknown recipe parameter %q", k)
		}
		v, err := recipe.CoerceParamString(p, text)
		if err != nil {
			return nil, fmt.Errorf("parameter %q: %w", k, err)
		}
		out[k] = v
	}
	return out, nil
}
