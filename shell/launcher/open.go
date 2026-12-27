package launcher

import (
	"bufio"
	"context"
	"fmt"
	"io"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/antiartificial/aurora/contracts/invoke"
)

// PrintVerbs writes the verb listing. Destructive and external verbs are
// flagged with "!!" because the controller blocks them for approval.
// numbered adds a 1-based index for the picker.
func PrintVerbs(w io.Writer, verbs []invoke.Verb, numbered bool) {
	for i, v := range verbs {
		prefix := ""
		if numbered {
			prefix = fmt.Sprintf("%2d. ", i+1)
		}
		effect := v.Effect
		if v.NeedsApproval() {
			effect = "!! " + strings.ToUpper(v.Effect)
		}
		fmt.Fprintf(w, "%s%-14s %-20s %-14s %s\n", prefix, v.Name, v.App, effect, v.Summary)
		if v.NeedsApproval() {
			fmt.Fprintf(w, "%s   ^ %s effect: blocks for approval unless every grant is declared by the app\n", strings.Repeat(" ", len(prefix)), v.Effect)
		}
	}
}

// FilterByMIME keeps verbs that accept the type. A verb with no accepts list
// accepts anything. Matching understands wildcards such as image/*.
func FilterByMIME(verbs []invoke.Verb, mime string) []invoke.Verb {
	var out []invoke.Verb
	for _, v := range verbs {
		if len(v.Accepts) == 0 {
			out = append(out, v)
			continue
		}
		for _, a := range v.Accepts {
			if a == mime || a == "*/*" || (strings.HasSuffix(a, "/*") && strings.HasPrefix(mime, strings.TrimSuffix(a, "*"))) {
				out = append(out, v)
				break
			}
		}
	}
	return out
}

// ResolveVerb finds a verb by exact name or by name without its @version.
func ResolveVerb(verbs []invoke.Verb, name, app string) (invoke.Verb, error) {
	var hits []invoke.Verb
	for _, v := range verbs {
		if app != "" && v.App != app {
			continue
		}
		if v.Name == name || strings.SplitN(v.Name, "@", 2)[0] == name {
			hits = append(hits, v)
		}
	}
	switch len(hits) {
	case 1:
		return hits[0], nil
	case 0:
		var have []string
		for _, v := range verbs {
			have = append(have, v.Name)
		}
		return invoke.Verb{}, fmt.Errorf("no applicable verb %q (available: %s)", name, strings.Join(have, ", "))
	}
	var apps []string
	for _, v := range hits {
		apps = append(apps, v.App)
	}
	return invoke.Verb{}, fmt.Errorf("verb %q is offered by several apps (%s); pick one with --app", name, strings.Join(apps, ", "))
}

// parseKV splits repeated --arg k=v flags.
func parseKV(items []string) (map[string]string, error) {
	m := map[string]string{}
	for _, it := range items {
		k, v, ok := strings.Cut(it, "=")
		if !ok || k == "" {
			return nil, fmt.Errorf("bad --arg %q (want key=value)", it)
		}
		m[k] = v
	}
	return m, nil
}

// pickVerb asks the user to choose by number or name.
func pickVerb(verbs []invoke.Verb, in *bufio.Reader, out io.Writer) (invoke.Verb, error) {
	for {
		fmt.Fprintf(out, "Pick a verb [1-%d]: ", len(verbs))
		line, err := in.ReadString('\n')
		line = strings.TrimSpace(line)
		if err != nil && line == "" {
			return invoke.Verb{}, fmt.Errorf("input ended before a verb was chosen")
		}
		if n, e := strconv.Atoi(line); e == nil && n >= 1 && n <= len(verbs) {
			return verbs[n-1], nil
		}
		if v, e := ResolveVerb(verbs, line, ""); e == nil && line != "" {
			return v, nil
		}
		fmt.Fprintln(out, "  not a valid choice")
	}
}

// deriveOutput names the result next to the input: photo.png + resize@v1 ->
// photo.resize.png. A string "format" argument decides the extension, since
// export-style verbs change the type.
func deriveOutput(input, verb string, args map[string]any) string {
	ext := filepath.Ext(input)
	if f, ok := args["format"].(string); ok && f != "" {
		ext = "." + strings.TrimPrefix(f, ".")
	}
	base := strings.TrimSuffix(input, filepath.Ext(input))
	return base + "." + strings.SplitN(verb, "@", 2)[0] + ext
}

type runOpts struct {
	pick        func([]invoke.ArgSpec) (map[string]string, error) // which --arg values apply to this verb
	interactive bool
	inputs      []string // optional batch inputs (>1 files); Input stays inputs[0]
	output      string   // explicit output path, else derived
	inTicket    string   // powerbox ticket for the input, if it was picked
	// pickOutput, when set, has the user choose the output in the powerbox;
	// the argument is the proposed path.
	pickOutput func(proposed string) (PickResult, error)
}

// runVerb describes, collects arguments, invokes and prints one step. It
// returns the output path ("" for verbs that produce no file).
func runVerb(ctx context.Context, env *Env, be invoke.Backend, input string, v invoke.Verb, o runOpts) (string, error) {
	d, err := be.Describe(ctx, v.App, v.Name)
	if err != nil {
		return "", err
	}
	specs := invoke.ParseSchema(d.Input)
	if len(specs) > 0 && o.interactive {
		fmt.Fprintf(env.Out, "Arguments for %s:\n", v.Name)
	}
	supplied, err := o.pick(specs)
	if err != nil {
		return "", err
	}
	args, err := BuildArgs(specs, supplied, o.interactive, env.In, env.Out)
	if err != nil {
		return "", err
	}
	rawArgs, err := invoke.EncodeArgs(args)
	if err != nil {
		return "", err
	}
	req := invoke.Request{App: v.App, Verb: v.Name, Input: input, Args: rawArgs, Output: o.output}
	if len(o.inputs) > 1 {
		req.Input = o.inputs[0]
		req.Inputs = append([]string(nil), o.inputs...)
	}
	if req.Output == "" && v.Effect != invoke.EffectRead {
		req.Output = deriveOutput(req.Input, v.Name, args)
	}
	req.Ticket = o.inTicket
	if o.pickOutput != nil && v.Effect != invoke.EffectRead {
		pr, err := o.pickOutput(req.Output)
		if err != nil {
			return "", err
		}
		req.Output, req.OutputTicket = pr.Path, pr.Ticket
	}
	if len(req.Inputs) > 1 {
		fmt.Fprintf(env.Out, "Running %s (%s) on %d inputs (%s) ...\n", v.Name, v.App, len(req.Inputs), strings.Join(req.Inputs, ", "))
	} else {
		fmt.Fprintf(env.Out, "Running %s (%s) on %s ...\n", v.Name, v.App, req.Input)
	}
	if v.NeedsApproval() {
		// The invoke blocks in the controller until someone answers; answer
		// here, in the same terminal flow, on /dev/tty.
		req.MayBlock = true
		if stop, err := startResponder(ctx, env, be, env.Yes); err != nil {
			fmt.Fprintf(env.Err, "aurora: cannot watch for approval requests (%v); run `aurora approvals` elsewhere or it will be denied on timeout\n", err)
		} else {
			defer stop()
		}
	}
	res, err := be.Invoke(ctx, req)
	if err != nil {
		return "", err
	}
	if !res.OK {
		return "", &invoke.Error{Verb: v.Name, Msg: res.Error, Detail: res.Detail}
	}
	fmt.Fprintf(env.Out, "OK  %s\n", v.Name)
	if res.Output != "" {
		fmt.Fprintf(env.Out, "    output: %s\n", res.Output)
	} else {
		fmt.Fprintln(env.Out, "    (verb produced no output file)")
	}
	if len(res.Result) > 0 && string(res.Result) != "null" {
		fmt.Fprintf(env.Out, "    result: %s\n", res.Result)
	}
	if res.Isolated != nil {
		fmt.Fprintf(env.Out, "    isolated: %v\n", *res.Isolated)
	}
	if len(res.Grants) > 0 && string(res.Grants) != "null" {
		fmt.Fprintf(env.Out, "    grants: %s\n", res.Grants)
	}
	if len(res.Approval) > 0 && string(res.Approval) != "null" {
		fmt.Fprintf(env.Out, "    approval: %s\n", res.Approval)
	}
	if len(res.Provenance) > 0 && string(res.Provenance) != "null" {
		fmt.Fprintf(env.Out, "    provenance: %s\n", res.Provenance)
	}
	return res.Output, nil
}

func cmdOpen(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "open", "open <file>...|--pick [--verb NAME] [--app ID] [--arg k=v]... [--output PATH]", &c)
	verb := fs.String("verb", "", "run this verb without the picker")
	app := fs.String("app", "", "disambiguate --verb when several apps offer it")
	output := fs.String("output", "", "output path (default: next to the input)")
	yes := fs.Bool("yes", false, "TEST AFFORDANCE: allow approval requests without asking (defeats approval)")
	pick := fs.Bool("pick", false, "choose the input (and the output) in the powerbox instead of the command line")
	var kv listFlag
	fs.Var(&kv, "arg", "verb argument key=value (repeatable); skips prompting")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	env.Yes = *yes
	if *pick {
		if len(pos) != 0 {
			fmt.Fprintln(env.Err, "aurora open: --pick takes no file; the powerbox chooses it")
			return 2
		}
		supplied, err := parseKV(kv)
		if err != nil {
			fmt.Fprintf(env.Err, "aurora open: %v\n", err)
			return 2
		}
		be := env.Backend(c.socket, c.timeout)
		defer be.Close()
		return pickOpen(context.Background(), env, be, *verb, *app, *output, supplied)
	}
	if len(pos) == 0 {
		fmt.Fprintln(env.Err, "aurora open: need at least one file")
		return 2
	}
	supplied, err := parseKV(kv)
	if err != nil {
		fmt.Fprintf(env.Err, "aurora open: %v\n", err)
		return 2
	}
	files := make([]string, len(pos))
	mimes := make([]string, len(pos))
	seenMIME := make(map[string]bool, len(pos))
	uniqueMIMEs := make([]string, 0, len(pos))
	for i, raw := range pos {
		abs, err := filepath.Abs(raw)
		if err != nil {
			return fail(env, err)
		}
		m, err := DetectMIME(abs)
		if err != nil {
			return fail(env, err)
		}
		files[i] = abs
		mimes[i] = m
		if !seenMIME[m] {
			seenMIME[m] = true
			uniqueMIMEs = append(uniqueMIMEs, m)
		}
	}
	be := env.Backend(c.socket, c.timeout)
	defer be.Close()
	ctx := context.Background()
	queryMIME := ""
	if len(uniqueMIMEs) == 1 {
		queryMIME = uniqueMIMEs[0]
	}
	all, err := be.Verbs(ctx, queryMIME)
	if err != nil {
		return fail(env, err)
	}
	// Filter again client-side: cheap, and it keeps a registry that ignores
	// "accepts" from offering verbs that cannot take every input file.
	verbs := all
	for _, m := range uniqueMIMEs {
		verbs = FilterByMIME(verbs, m)
	}
	for i, f := range files {
		fmt.Fprintf(env.Out, "%s  (%s)\n", f, mimes[i])
	}
	if len(verbs) == 0 {
		fmt.Fprintf(env.Err, "aurora: no verbs accept %s\n", strings.Join(uniqueMIMEs, ", "))
		return 1
	}
	var chosen invoke.Verb
	if *verb != "" {
		chosen, err = ResolveVerb(verbs, *verb, *app)
	} else {
		pickList := verbs
		if len(files) > 1 {
			var batch []invoke.Verb
			for _, v := range verbs {
				if v.Cardinality == "many" {
					batch = append(batch, v)
				}
			}
			if len(batch) > 0 {
				pickList = batch
			}
		}
		PrintVerbs(env.Out, pickList, true)
		chosen, err = pickVerb(pickList, env.In, env.Out)
	}
	if err != nil {
		return fail(env, err)
	}
	opts := runOpts{
		pick:        func([]invoke.ArgSpec) (map[string]string, error) { return supplied, nil },
		interactive: len(supplied) == 0,
		output:      *output,
	}
	if len(files) > 1 {
		opts.inputs = files
	}
	_, err = runVerb(ctx, env, be, files[0], chosen, opts)
	if err != nil {
		return fail(env, err)
	}
	return 0
}
