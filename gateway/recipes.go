package gateway

import (
	"context"
	"encoding/json"
	"fmt"
	"slices"
	"strings"
	"time"

	"github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/recipe"
)

// MCP tool names for ADR 0030 recipes.
const (
	RecipeListTool    = "aurora.recipe.list_v1"
	RecipeProposeTool = "aurora.recipe.propose_v1"
	RecipeRunTool     = "aurora.recipe.run_v1"
)

func (g *Gateway) recipeTools(pol *Policy) []Tool {
	if g.RecipeDir == "" || pol == nil || len(pol.Apps) == 0 {
		return nil
	}
	tools := []Tool{
		{
			Name:        RecipeListTool,
			Title:       "List saved recipes",
			Description: "List saved .recipe.toml recipes whose steps are all permitted by the active agent policy [effect: read]. Runs without asking.",
			InputSchema: map[string]any{
				"type":                 "object",
				"properties":           map[string]any{},
				"additionalProperties": false,
			},
			Annotations: map[string]any{"readOnlyHint": true, "destructiveHint": false, "openWorldHint": false},
			Meta:        map[string]any{"aurora/recipe": true, "aurora/effect": invoke.EffectRead},
			verb:        "recipe.list@v1",
			effect:      invoke.EffectRead,
			recipe:      true,
		},
		{
			Name:        RecipeProposeTool,
			Title:       "Propose a recipe",
			Description: "Validate a linear data-only .recipe.toml (or structured recipe JSON), compute its rolled-up effect class against the live registry, and return canonical TOML plus a step preview without executing anything [effect: read].",
			InputSchema: map[string]any{
				"type": "object",
				"properties": map[string]any{
					"toml":        map[string]any{"type": "string", "description": "Raw .recipe.toml document to validate and preview."},
					"id":          map[string]any{"type": "string", "description": "Recipe identifier when proposing structured JSON instead of raw toml."},
					"name":        map[string]any{"type": "string", "description": "Human-readable recipe name."},
					"description": map[string]any{"type": "string", "description": "Short recipe description."},
					"accepts":     map[string]any{"type": "array", "items": map[string]any{"type": "string"}},
					"params":      map[string]any{"type": "array", "items": map[string]any{"type": "object"}},
					"steps":       map[string]any{"type": "array", "items": map[string]any{"type": "object"}},
				},
				"additionalProperties": false,
			},
			Annotations: map[string]any{"readOnlyHint": true, "destructiveHint": false, "openWorldHint": false},
			Meta:        map[string]any{"aurora/recipe": true, "aurora/effect": invoke.EffectRead},
			verb:        "recipe.propose@v1",
			effect:      invoke.EffectRead,
			recipe:      true,
		},
	}
	if len(pol.Roots) > 0 {
		tools = append(tools, Tool{
			Name:        RecipeRunTool,
			Title:       "Run a saved recipe",
			Description: "Execute a saved linear .recipe.toml step by step through the controller. Enforces policy, path root confinement, and the recipe's rolled-up effect class (destructive/external recipes pause for human approval).",
			InputSchema: map[string]any{
				"type": "object",
				"properties": map[string]any{
					"id":     map[string]any{"type": "string", "description": "Saved recipe identifier."},
					"input":  map[string]any{"type": "string", "description": "Absolute path of the primary input file within allowed roots."},
					"inputs": map[string]any{"type": "array", "items": map[string]any{"type": "string"}, "description": "Absolute paths of batch input files within allowed roots."},
					"output": map[string]any{"type": "string", "description": "Optional absolute path for the final output file within allowed roots."},
					"params": map[string]any{"type": "object", "description": "Typed parameter bindings for the recipe."},
				},
				"required":             []string{"id"},
				"additionalProperties": false,
			},
			Annotations: map[string]any{"readOnlyHint": false, "destructiveHint": true, "openWorldHint": true},
			Meta:        map[string]any{"aurora/recipe": true, "aurora/effect": "dynamic"},
			verb:        "recipe.run@v1",
			effect:      invoke.EffectWrite,
			recipe:      true,
		})
	}
	return tools
}

func (g *Gateway) callRecipe(ctx context.Context, agent string, pol *Policy, tool *Tool, id string, args map[string]any) CallResult {
	switch tool.Name {
	case RecipeListTool:
		return g.callRecipeList(ctx, agent, pol, tool, id, args)
	case RecipeProposeTool:
		return g.callRecipePropose(ctx, agent, pol, tool, id, args)
	case RecipeRunTool:
		return g.callRecipeRun(ctx, agent, pol, tool, id, args)
	default:
		return g.refused(id, agent, pol, tool, args, "", "", "unsupported recipe tool")
	}
}

func (g *Gateway) verbEffectMap(ctx context.Context) (map[string]invoke.Effect, error) {
	verbs, err := g.Ctl.Verbs(ctx)
	if err != nil {
		return nil, err
	}
	m := make(map[string]invoke.Effect, len(verbs))
	for _, v := range verbs {
		m[v.App+"/"+v.Name] = invoke.Effect(v.Effect)
	}
	return m, nil
}

func recipeAllowedByPolicy(r *recipe.Recipe, pol *Policy, verbEffects map[string]invoke.Effect) (invoke.Effect, error) {
	lookup := func(app, verb string) (invoke.Effect, error) {
		e, ok := verbEffects[app+"/"+verb]
		if !ok {
			return "", fmt.Errorf("verb %s/%s is not registered", app, verb)
		}
		return e, nil
	}
	rolledUp, err := r.RollupEffect(lookup)
	if err != nil {
		return "", err
	}
	for i, st := range r.Steps {
		stepEff := verbEffects[st.App+"/"+st.Verb]
		if !pol.Allows(st.App, string(stepEff)) {
			return "", fmt.Errorf("step[%d] (%s %s, effect %s) is not allowed by policy", i, st.App, st.Verb, stepEff)
		}
	}
	if !slices.Contains(pol.Effects, string(rolledUp)) {
		return "", fmt.Errorf("rolled-up effect %q is not allowed by policy", rolledUp)
	}
	return rolledUp, nil
}

func (g *Gateway) callRecipeList(ctx context.Context, agent string, pol *Policy, tool *Tool, id string, args map[string]any) CallResult {
	if len(args) != 0 {
		return g.refused(id, agent, pol, tool, args, "", "", "recipe list takes no arguments")
	}
	verbEffects, err := g.verbEffectMap(ctx)
	if err != nil {
		return CallResult{Status: StatusError, State: StateFailed, CallID: id, Tool: clean(tool.Name), Message: clean("cannot read verb catalogue: " + err.Error())}
	}
	if err := g.audit(TopicCall, map[string]any{
		"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name,
		"verb": tool.verb, "effect": invoke.EffectRead, "recipe": true, "gated": false,
	}); err != nil {
		return CallResult{Status: StatusError, State: StateFailed, CallID: id, Tool: clean(tool.Name), Message: "audit event could not be published, so the call was not made: " + clean(err.Error())}
	}
	entries, err := recipe.NewStore(g.RecipeDir).List()
	if err != nil {
		res := CallResult{Status: StatusError, State: StateFailed, CallID: id, Tool: clean(tool.Name), Effect: invoke.EffectRead, Message: clean(err.Error())}
		g.audit(TopicResult, map[string]any{"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name, "status": res.Status, "state": res.State, "recipe": true})
		return res
	}
	type recipeSummary struct {
		ID          string         `json:"id"`
		Name        string         `json:"name"`
		Description string         `json:"description,omitempty"`
		Effect      string         `json:"effect"`
		Steps       int            `json:"steps"`
		Accepts     []string       `json:"accepts,omitempty"`
		Params      []recipe.Param `json:"params,omitempty"`
	}
	list := make([]recipeSummary, 0, len(entries))
	for _, e := range entries {
		if e.Err != nil || e.Recipe == nil {
			continue
		}
		rolledUp, err := recipeAllowedByPolicy(e.Recipe, pol, verbEffects)
		if err != nil {
			continue
		}
		list = append(list, recipeSummary{
			ID:          e.Recipe.ID,
			Name:        e.Recipe.Name,
			Description: e.Recipe.Description,
			Effect:      string(rolledUp),
			Steps:       len(e.Recipe.Steps),
			Accepts:     e.Recipe.Accepts,
			Params:      e.Recipe.Params,
		})
	}
	payload, _ := json.Marshal(map[string]any{"recipes": list})
	res := CallResult{
		Status: StatusOK,
		State:  StateCompleted,
		CallID: id,
		Tool:   clean(tool.Name),
		Effect: invoke.EffectRead,
		Result: cleanJSON(payload),
	}
	g.audit(TopicResult, map[string]any{
		"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name,
		"status": res.Status, "state": res.State, "recipe": true, "count": len(list),
	})
	return res
}

func (g *Gateway) callRecipePropose(ctx context.Context, agent string, pol *Policy, tool *Tool, id string, args map[string]any) CallResult {
	var r *recipe.Recipe
	var err error
	if rawTOML, ok := args["toml"]; ok {
		s, ok := rawTOML.(string)
		if !ok || strings.TrimSpace(s) == "" {
			return g.refused(id, agent, pol, tool, args, "", "", "toml must be a non-empty string")
		}
		if len(args) > 1 {
			return g.refused(id, agent, pol, tool, args, "", "", "pass either toml or structured recipe fields, not both")
		}
		r, err = recipe.Parse([]byte(s))
		if err != nil {
			return g.refused(id, agent, pol, tool, args, "", "", err.Error())
		}
	} else {
		b, merr := json.Marshal(args)
		if merr != nil {
			return g.refused(id, agent, pol, tool, args, "", "", "cannot encode recipe proposal: "+merr.Error())
		}
		var cand recipe.Recipe
		dec := json.NewDecoder(strings.NewReader(string(b)))
		dec.DisallowUnknownFields()
		if derr := dec.Decode(&cand); derr != nil {
			return g.refused(id, agent, pol, tool, args, "", "", "invalid recipe proposal: "+derr.Error())
		}
		if cand.Schema == 0 {
			cand.Schema = recipe.SchemaVersion
		}
		if verr := cand.Validate(); verr != nil {
			return g.refused(id, agent, pol, tool, args, "", "", verr.Error())
		}
		r = &cand
	}

	verbEffects, err := g.verbEffectMap(ctx)
	if err != nil {
		return CallResult{Status: StatusError, State: StateFailed, CallID: id, Tool: clean(tool.Name), Message: clean("cannot read verb catalogue: " + err.Error())}
	}
	rolledUp, err := recipeAllowedByPolicy(r, pol, verbEffects)
	if err != nil {
		return g.refused(id, agent, pol, tool, args, "", "", err.Error())
	}
	canonicalTOML, err := r.MarshalTOML()
	if err != nil {
		return g.refused(id, agent, pol, tool, args, "", "", err.Error())
	}
	if err := g.audit(TopicCall, map[string]any{
		"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name,
		"verb": tool.verb, "recipe_id": r.ID, "effect": string(rolledUp),
		"steps": len(r.Steps), "proposed": true, "gated": false,
	}); err != nil {
		return CallResult{Status: StatusError, State: StateFailed, CallID: id, Tool: clean(tool.Name), Message: "audit event could not be published, so the call was not made: " + clean(err.Error())}
	}

	type stepPreview struct {
		Index         int            `json:"index"`
		ID            string         `json:"id,omitempty"`
		App           string         `json:"app"`
		Verb          string         `json:"verb"`
		Effect        string         `json:"effect"`
		NeedsApproval bool           `json:"needs_approval"`
		Input         string         `json:"input,omitempty"`
		Inputs        []string       `json:"inputs,omitempty"`
		Output        string         `json:"output,omitempty"`
		Args          map[string]any `json:"args,omitempty"`
	}
	preview := make([]stepPreview, len(r.Steps))
	for i, st := range r.Steps {
		eff := verbEffects[st.App+"/"+st.Verb]
		preview[i] = stepPreview{
			Index:         i,
			ID:            clean(st.ID),
			App:           clean(st.App),
			Verb:          clean(st.Verb),
			Effect:        string(eff),
			NeedsApproval: gated(string(eff)),
			Input:         clean(st.Input),
			Inputs:        cleanStrings(st.Inputs),
			Output:        clean(st.Output),
			Args:          cleanMap(st.Args),
		}
	}
	cleanedParams := make([]recipe.Param, len(r.Params))
	for i, p := range r.Params {
		p.Name = clean(p.Name)
		p.Label = clean(p.Label)
		p.Description = clean(p.Description)
		p.Options = cleanStrings(p.Options)
		if s, ok := p.Default.(string); ok {
			p.Default = clean(s)
		}
		cleanedParams[i] = p
	}
	body, _ := json.Marshal(map[string]any{
		"recipe_id":      clean(r.ID),
		"name":           clean(r.Name),
		"description":    clean(r.Description),
		"effect":         string(rolledUp),
		"needs_approval": gated(string(rolledUp)),
		"toml":           cleanMultiline(string(canonicalTOML)),
		"params":         cleanedParams,
		"steps":          preview,
	})
	res := CallResult{
		Status:  StatusOK,
		State:   StateProposed,
		CallID:  id,
		Tool:    clean(tool.Name),
		Effect:  string(rolledUp),
		Message: "recipe validated and proposed; nothing was executed",
		Result:  body,
	}
	g.audit(TopicResult, map[string]any{
		"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name,
		"recipe_id": r.ID, "status": res.Status, "state": res.State, "effect": string(rolledUp), "proposed": true,
	})
	return res
}

func (g *Gateway) callRecipeRun(ctx context.Context, agent string, pol *Policy, tool *Tool, id string, args map[string]any) CallResult {
	recipeID, _ := args["id"].(string)
	if !recipe.ValidID(recipeID) {
		return g.refused(id, agent, pol, tool, args, "", "", fmt.Sprintf("invalid recipe id %q", recipeID))
	}
	for k := range args {
		switch k {
		case "id", "input", "inputs", "output", "params":
		default:
			return g.refused(id, agent, pol, tool, args, "", "", fmt.Sprintf("unknown argument %q", k))
		}
	}
	r, err := recipe.NewStore(g.RecipeDir).Load(recipeID)
	if err != nil {
		return g.refused(id, agent, pol, tool, args, "", "", err.Error())
	}

	verbEffects, err := g.verbEffectMap(ctx)
	if err != nil {
		return CallResult{Status: StatusError, State: StateFailed, CallID: id, Tool: clean(tool.Name), Message: clean("cannot read verb catalogue: " + err.Error())}
	}
	rolledUp, err := recipeAllowedByPolicy(r, pol, verbEffects)
	if err != nil {
		return g.refused(id, agent, pol, tool, args, "", "", err.Error())
	}

	// Confine input, inputs, output, and any path-typed recipe parameters.
	rawIn, _ := args["input"].(string)
	rawOut, _ := args["output"].(string)
	var requestedInputs []string
	if rawIns, has := args["inputs"]; has {
		arr, ok := rawIns.([]any)
		if !ok || len(arr) == 0 {
			return g.refused(id, agent, pol, tool, args, rawIn, rawOut, "inputs must be a non-empty array of file paths")
		}
		for i, item := range arr {
			s, ok := item.(string)
			if !ok || s == "" {
				return g.refused(id, agent, pol, tool, args, rawIn, rawOut, fmt.Sprintf("inputs[%d] must be a non-empty string", i))
			}
			requestedInputs = append(requestedInputs, s)
		}
	}
	if rawIn != "" && (len(requestedInputs) == 0 || requestedInputs[0] != rawIn) {
		requestedInputs = append([]string{rawIn}, requestedInputs...)
	}

	var confinedInputs []string
	for i, p := range requestedInputs {
		cp, err := pol.Confine(p, true)
		if err != nil {
			return g.refused(id, agent, pol, tool, args, p, rawOut, fmt.Sprintf("input[%d]: %v", i, err))
		}
		confinedInputs = append(confinedInputs, cp)
	}
	confinedInput := ""
	if len(confinedInputs) > 0 {
		confinedInput = confinedInputs[0]
	}

	confinedOutput := ""
	if rawOut != "" {
		cp, err := pol.Confine(rawOut, false)
		if err != nil {
			return g.refused(id, agent, pol, tool, args, confinedInput, rawOut, "output: "+err.Error())
		}
		confinedOutput = cp
	}

	var rawParams map[string]any
	if pv, has := args["params"]; has && pv != nil {
		pm, ok := pv.(map[string]any)
		if !ok {
			return g.refused(id, agent, pol, tool, args, confinedInput, confinedOutput, "params must be a JSON object")
		}
		rawParams = pm
	}
	resolvedParams, err := r.ResolveParams(rawParams)
	if err != nil {
		return g.refused(id, agent, pol, tool, args, confinedInput, confinedOutput, err.Error())
	}
	for _, p := range r.Params {
		if p.Type == recipe.ParamPath {
			if val, ok := resolvedParams[p.Name].(string); ok && val != "" {
				cp, err := pol.Confine(val, true)
				if err != nil {
					return g.refused(id, agent, pol, tool, args, confinedInput, confinedOutput, fmt.Sprintf("param %q: %v", p.Name, err))
				}
				resolvedParams[p.Name] = cp
			}
		}
	}

	// Enforce approval-watching & non-ambient path checks for gated recipes.
	isGated := gated(string(rolledUp))
	if isGated {
		g.mu.Lock()
		watching := g.watch
		g.mu.Unlock()
		if !watching {
			return g.refused(id, agent, pol, tool, args, confinedInput, confinedOutput,
				"cannot watch approval requests, so this "+string(rolledUp)+" recipe is refused rather than run blind")
		}
		for i, st := range r.Steps {
			stepEff := verbEffects[st.App+"/"+st.Verb]
			if !gated(string(stepEff)) {
				continue
			}
			desc, derr := g.Ctl.Describe(ctx, st.App, st.Verb)
			if derr != nil {
				return CallResult{Status: StatusError, State: StateFailed, CallID: id, Tool: clean(tool.Name), Effect: string(rolledUp), Message: clean("describe step: " + derr.Error())}
			}
			probeTool := Tool{app: st.App, verb: st.Verb, effect: string(stepEff)}
			for _, capRef := range desc.Capabilities {
				if p, ok := strings.CutPrefix(capRef, "path:"); ok {
					probeTool.pathCaps = append(probeTool.pathCaps, p)
				}
			}
			checkPaths := append(append([]string(nil), confinedInputs...), confinedOutput)
			nonAmbient := false
			for _, p := range checkPaths {
				if p != "" && !g.declaredCover(probeTool, p) {
					nonAmbient = true
				}
			}
			if !nonAmbient {
				return g.refused(id, agent, pol, tool, args, confinedInput, confinedOutput,
					fmt.Sprintf("step[%d] (%s %s, %s) would not reach an approval because every path is declared ambient or omitted; refusing rather than run unapproved", i, st.App, st.Verb, stepEff))
			}
		}
	}

	rn, err := recipe.NewRunner(r)
	if err != nil {
		return g.refused(id, agent, pol, tool, args, confinedInput, confinedOutput, err.Error())
	}

	cs := &callState{
		id:       id,
		agent:    agent,
		label:    g.policyLabel(pol),
		tool:     tool.Name,
		app:      r.Steps[0].App,
		verb:     r.Steps[0].Verb,
		effect:   string(rolledUp),
		args:     "{}",
		approval: make(chan invoke.ApprovalRequest, 1),
		done:     make(chan struct{}),
	}
	if err := g.audit(TopicCall, map[string]any{
		"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name,
		"verb": tool.verb, "recipe_id": r.ID, "effect": string(rolledUp),
		"input": confinedInput, "inputs": confinedInputs, "output": confinedOutput,
		"params": resolvedParams, "steps": len(r.Steps), "gated": isGated,
	}); err != nil {
		return CallResult{Status: StatusError, State: StateFailed, CallID: id, Tool: clean(tool.Name), Message: "audit event could not be published, so the call was not made: " + clean(err.Error())}
	}
	g.record(cs)

	execRecipe := func(runCtx context.Context) {
		exec := recipe.ExecutorFunc(func(stepCtx context.Context, req invoke.Request) (invoke.Result, error) {
			stepEff := verbEffects[req.App+"/"+req.Verb]
			// Re-verify confinement on every step path before hitting controller.
			if req.Input != "" {
				if _, cerr := pol.Confine(req.Input, false); cerr != nil {
					return invoke.Result{}, fmt.Errorf("step input outside policy roots: %w", cerr)
				}
			}
			for _, in := range req.Inputs {
				if _, cerr := pol.Confine(in, false); cerr != nil {
					return invoke.Result{}, fmt.Errorf("step inputs outside policy roots: %w", cerr)
				}
			}
			if stepEff == invoke.EffectRead {
				req.Output = ""
			} else if req.Output != "" {
				cp, cerr := pol.Confine(req.Output, false)
				if cerr != nil {
					return invoke.Result{}, fmt.Errorf("step output outside policy roots: %w", cerr)
				}
				req.Output = cp
			}
			req.GatewayCallID = id
			req.MayBlock = gated(string(stepEff))

			// Keep cs aligned with the active step so g.offer correlates approval events safely.
			decoded, _ := invoke.DecodeArgs(req.Args)
			argsCanon, _ := json.Marshal(decoded)
			g.mu.Lock()
			cs.app = req.App
			cs.verb = req.Verb
			cs.effect = string(stepEff)
			cs.args = canonArgs(argsCanon)
			cs.req = nil
			g.mu.Unlock()

			return g.Ctl.Invoke(stepCtx, req)
		})

		runReq := recipe.RunRequest{
			Input:        confinedInput,
			Inputs:       confinedInputs,
			Output:       confinedOutput,
			Params:       resolvedParams,
			DeriveOutput: recipe.DefaultStepOutput,
		}
		rr, runErr := rn.Run(runCtx, exec, runReq)

		outRes := CallResult{
			CallID: id,
			Tool:   clean(tool.Name),
			Effect: string(rolledUp),
		}
		if rr != nil {
			outRes.Output = clean(rr.Output)
			outRes.Committed = clean(rr.Committed)
			b, _ := json.Marshal(rr)
			outRes.Result = cleanJSON(b)
		}
		switch {
		case runErr == nil && rr != nil && rr.OK:
			outRes.Status = StatusOK
		case rr != nil && rr.State == recipe.StateDenied:
			outRes.Status = StatusDenied
			outRes.Code = "approval_denied"
			if runErr != nil {
				outRes.Message = clean(runErr.Error())
			}
		case rr != nil && rr.State == recipe.StateCancelled:
			outRes.Status = StatusCancelled
			outRes.Code = "cancelled"
			if runErr != nil {
				outRes.Message = clean(runErr.Error())
			}
		default:
			outRes.Status = StatusError
			outRes.Code = "recipe_failed"
			if runErr != nil {
				outRes.Message = clean(runErr.Error())
			}
		}
		outRes.State, outRes.Committed = stateForResult(outRes.Status, string(rolledUp), outRes.Committed)

		g.mu.Lock()
		cs.finished = true
		apReq := cs.req
		g.mu.Unlock()
		if apReq != nil {
			outRes.Approval = approvalMetadata(*apReq)
		}

		completedSteps := 0
		if rr != nil {
			completedSteps = rr.CompletedSteps
		}
		g.audit(TopicResult, map[string]any{
			"call_id": id, "agent": agentFieldWithLabel(agent, cs.label), "tool": tool.Name,
			"recipe_id": r.ID, "status": outRes.Status, "state": outRes.State, "committed": outRes.Committed,
			"output": outRes.Output, "completed_steps": completedSteps, "total_steps": len(r.Steps),
			"approval_request_id": approvalRequestID(apReq, outRes.Approval),
		})
		g.mu.Lock()
		cs.final = &outRes
		g.mu.Unlock()
		close(cs.done)
	}

	if !isGated {
		execRecipe(ctx)
		return *g.finalOf(cs)
	}

	go execRecipe(context.Background())
	wait := time.NewTimer(g.ApprovalWait)
	defer wait.Stop()
	select {
	case <-cs.done:
		return *g.finalOf(cs)
	case ar := <-cs.approval:
		return awaitingResult(cs, ar)
	case <-wait.C:
		return CallResult{
			Status: StatusRunning, State: StateRunning, CallID: id, Tool: clean(tool.Name), Effect: string(rolledUp),
			Message: "the controller has not raised an approval yet; poll " + ResultTool + " with this call_id",
		}
	case <-ctx.Done():
		return CallResult{
			Status: StatusRunning, State: StateRunning, CallID: id, Tool: clean(tool.Name), Effect: string(rolledUp),
			Message: "request canceled; the recipe continues; poll " + ResultTool,
		}
	}
}

func cleanMultiline(s string) string {
	lines := strings.Split(s, "\n")
	for i, line := range lines {
		lines[i] = clean(line)
	}
	return strings.Join(lines, "\n")
}

func cleanStrings(in []string) []string {
	if len(in) == 0 {
		return nil
	}
	out := make([]string, len(in))
	for i, s := range in {
		out[i] = clean(s)
	}
	return out
}

func cleanMap(in map[string]any) map[string]any {
	if len(in) == 0 {
		return nil
	}
	out := make(map[string]any, len(in))
	for k, v := range in {
		if s, ok := v.(string); ok {
			out[clean(k)] = clean(s)
		} else {
			out[clean(k)] = v
		}
	}
	return out
}
