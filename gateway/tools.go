package gateway

import (
	"context"
	"fmt"
	"regexp"
	"sort"
	"strings"
	"time"

	"github.com/antiartificial/aurora/contracts/invoke"
)

// ResultTool is the one tool that is not a verb: it reports on an earlier call
// by its call id. It is how an agent learns the outcome of a call that stopped
// at an approval. It reads gateway state only and decides nothing.
const ResultTool = "aurora_result"

// Tool is an MCP tool definition generated from one manifest verb.
type Tool struct {
	Name        string         `json:"name"`
	Title       string         `json:"title,omitempty"`
	Description string         `json:"description"`
	InputSchema map[string]any `json:"inputSchema"`
	Annotations map[string]any `json:"annotations,omitempty"`
	Meta        map[string]any `json:"_meta,omitempty"`

	app, verb, effect string
	cardinality       string
	accepts           []string
	takesInput        bool
	pathCaps          []string // "path:" capabilities the verb declares, for the approval pre-check
	system            bool
	surface           bool
	publisher         string
	ui                bool
	uiService         string
	recipe            bool
}

var badToolChar = regexp.MustCompile(`[^A-Za-z0-9_.-]`)

// toolName maps (app, verb) to an MCP tool name: the app id and the verb with
// '@' replaced by '_' ("org.aurora.magick.resize_v1"). MCP names are
// [A-Za-z0-9_.-], at most 128 characters. Names are looked up in a table, not
// parsed back, so a verb whose name sanitises to the same string as another
// is disambiguated rather than conflated.
func toolName(app, verb string) string {
	n := badToolChar.ReplaceAllString(app+"."+strings.ReplaceAll(verb, "@", "_"), "_")
	if len(n) > 128 {
		n = n[:128]
	}
	return n
}

// jsonType maps a manifest argument type to JSON Schema. MIME-typed and bytes
// fields have no scalar type, so they are left unconstrained (the controller
// does not check them either).
func jsonType(t string) map[string]any {
	switch t {
	case "int", "integer":
		return map[string]any{"type": "integer"}
	case "float", "number":
		return map[string]any{"type": "number"}
	case "bool", "boolean":
		return map[string]any{"type": "boolean"}
	case "string", "path":
		return map[string]any{"type": "string"}
	}
	return map[string]any{"description": "manifest type " + t}
}

// buildTool turns a verb and its description into a tool definition.
func buildTool(v invoke.Verb, d describeReply) Tool {
	props := map[string]any{}
	var required []string
	card := v.Cardinality
	if card == "" {
		card = d.Cardinality
	}
	t := Tool{app: v.App, verb: v.Name, effect: v.Effect, cardinality: card, accepts: v.Accepts}
	for _, c := range d.Capabilities {
		if strings.HasPrefix(c, "path:") {
			t.pathCaps = append(t.pathCaps, strings.TrimPrefix(c, "path:"))
		}
	}
	// A verb that declares accepted types takes an input file. The controller
	// treats a missing input as no grant; a verb without accepts may be
	// generative, so input is optional there.
	t.takesInput = len(v.Accepts) > 0
	if t.takesInput {
		if card == "many" {
			props["input"] = map[string]any{
				"type":        "string",
				"description": "Absolute path of a single input file (or use inputs for a batch). Accepted types: " + strings.Join(v.Accepts, ", ") + ".",
			}
			props["inputs"] = map[string]any{
				"type":        "array",
				"items":       map[string]any{"type": "string"},
				"minItems":    1,
				"description": "Absolute paths of multiple input files for a batch call. Accepted types: " + strings.Join(v.Accepts, ", ") + ".",
			}
		} else {
			props["input"] = map[string]any{
				"type":        "string",
				"description": "Absolute path of the input file. Accepted types: " + strings.Join(v.Accepts, ", ") + ".",
			}
			required = append(required, "input")
		}
	}
	if v.Effect != invoke.EffectRead {
		props["output"] = map[string]any{
			"type":        "string",
			"description": "Absolute path of the file to create. Its directory must already exist.",
		}
		required = append(required, "output")
	}
	for _, s := range invoke.ParseSchema(d.Input) {
		if s.Name == "input" || s.Name == "output" || (card == "many" && s.Name == "inputs") {
			continue // would shadow the path fields; the manifest cannot rename them
		}
		p := jsonType(s.Type)
		if s.Doc != "" {
			p["description"] = s.Doc
		}
		props[s.Name] = p
		if !s.Optional {
			required = append(required, s.Name)
		}
	}
	sort.Strings(required)
	schema := map[string]any{"type": "object", "properties": props, "additionalProperties": false}
	if len(required) > 0 {
		schema["required"] = required
	}
	t.InputSchema = schema
	t.Name = toolName(v.App, v.Name)
	t.Title = v.Name + " (" + v.App + ")"
	t.Description = fmt.Sprintf("%s [effect: %s]", v.Summary, v.Effect)
	switch v.Effect {
	case invoke.EffectRead:
		t.Description += ". Runs without asking."
	case invoke.EffectWrite:
		t.Description += ". Writes the output file. It is NOT staged in a snapshot: the file is written for real."
	default:
		t.Description += ". Stops at a user approval before anything runs; this tool cannot approve itself and the call may be denied."
	}
	// MCP annotations are hints a client may show; they enforce nothing.
	t.Annotations = map[string]any{
		"readOnlyHint":    v.Effect == invoke.EffectRead,
		"destructiveHint": v.Effect == invoke.EffectDestructive,
		"openWorldHint":   v.Effect == invoke.EffectExternal,
	}
	t.Meta = map[string]any{
		"aurora/app":    v.App,
		"aurora/verb":   v.Name,
		"aurora/effect": v.Effect,
		"aurora/accepts": func() []string {
			if v.Accepts == nil {
				return []string{}
			}
			return v.Accepts
		}(),
	}
	if card != "" {
		t.Meta["aurora/cardinality"] = card
	}
	return t
}

func resultTool() Tool {
	return Tool{
		Name:        ResultTool,
		Title:       "Result of an earlier call",
		Description: "Reports the status, action state (completed, committed_external, cancelled, failed, denied, awaiting_approval, running), and committed scope of an earlier tool call by call_id. It cannot approve anything.",
		InputSchema: map[string]any{
			"type":                 "object",
			"properties":           map[string]any{"call_id": map[string]any{"type": "string"}},
			"required":             []string{"call_id"},
			"additionalProperties": false,
		},
		Annotations: map[string]any{"readOnlyHint": true, "destructiveHint": false, "openWorldHint": false},
		Meta:        map[string]any{"aurora/effect": "read", "aurora/builtin": true},
	}
}

func buildSystemTool(v SystemVerb) Tool {
	return Tool{
		Name: toolName("aurora", v.Name), Title: v.Name + " (Aurora system)",
		Description: fmt.Sprintf("%s [effect: %s]. Read-only query; results may include machine details. %s", v.Summary, v.Effect, v.ConfinedReason),
		InputSchema: map[string]any{"type": "object", "properties": map[string]any{}, "additionalProperties": false},
		Annotations: map[string]any{"readOnlyHint": true, "destructiveHint": false, "openWorldHint": false},
		Meta: map[string]any{"aurora/system": true, "aurora/verb": v.Name, "aurora/effect": v.Effect,
			"aurora/session_only": v.SessionOnly, "aurora/confined_reason": v.ConfinedReason},
		verb: v.Name, effect: v.Effect, system: true,
	}
}

// buildSurfaceTool represents one published window action. The action contract
// has no argument schema, so the gateway supplies only a required input path;
// Atlas verifies that path is the current selection (or the current directory
// for new-folder) before dispatching it.
func buildSurfaceTool(app, publisher, action, label, effect string) Tool {
	policyEffect := effect
	if effect == "nominal" {
		policyEffect = invoke.EffectRead
	} else if effect == invoke.EffectWrite {
		// Published window actions do not have the manifest invoke path's
		// destructive/external approval gates. Treat mutations as destructive
		// at the agent boundary; the controller asks the compositor before it
		// dispatches the action to the window.
		policyEffect = invoke.EffectDestructive
	}
	name := toolName(app, "surface."+publisher+"."+action)
	return Tool{
		Name: name, Title: label + " (" + app + ")",
		Description: fmt.Sprintf("%s [effect: %s]. Requires an absolute input path inside the agent profile roots. The path must be the active selection in this window; new-folder requires the displayed directory. Mutating actions stop for person approval.", label, policyEffect),
		InputSchema: map[string]any{
			"type": "object",
			"properties": map[string]any{
				"input": map[string]any{"type": "string", "description": "Absolute path within an allowed root and currently selected in this window (the displayed directory for new-folder)."},
			},
			"required": []string{"input"}, "additionalProperties": false,
		},
		Annotations: map[string]any{"readOnlyHint": policyEffect == invoke.EffectRead,
			"destructiveHint": policyEffect == invoke.EffectDestructive, "openWorldHint": false},
		Meta: map[string]any{"aurora/app": app, "aurora/action": action,
			"aurora/publisher": publisher, "aurora/effect": policyEffect, "aurora/surface": true},
		app: app, verb: action, effect: policyEffect, surface: true, publisher: publisher,
		takesInput: true,
	}
}

func buildUITool(service, verb string) Tool {
	var schema map[string]any
	var summary string
	switch verb {
	case "tree@v1":
		summary = fmt.Sprintf("Read the accessibility tree of %s", service)
		schema = map[string]any{
			"type": "object",
			"properties": map[string]any{
				"window": map[string]any{"type": "integer", "description": "Optional window creation index to filter to one window."},
				"root":   map[string]any{"type": "integer", "description": "Optional view token to return only that subtree."},
				"depth":  map[string]any{"type": "integer", "description": "Levels below the start (-1 for all, 0 for just the root)."},
				"text":   map[string]any{"type": "boolean", "description": "Include drawn text runs (default true)."},
			},
			"additionalProperties": false,
		}
	case "node@v1":
		summary = fmt.Sprintf("Read one accessibility tree node of %s", service)
		schema = map[string]any{
			"type": "object",
			"properties": map[string]any{
				"window": map[string]any{"type": "integer", "description": "Window creation index."},
				"token":  map[string]any{"type": "integer", "description": "View token."},
			},
			"required":             []string{"token", "window"},
			"additionalProperties": false,
		}
	case "text@v1":
		summary = fmt.Sprintf("Read drawn text from a view or subtree of %s", service)
		schema = map[string]any{
			"type": "object",
			"properties": map[string]any{
				"window": map[string]any{"type": "integer", "description": "Window creation index."},
				"token":  map[string]any{"type": "integer", "description": "View token."},
				"deep":   map[string]any{"type": "boolean", "description": "Include text from descendant views in reading order."},
			},
			"required":             []string{"token", "window"},
			"additionalProperties": false,
		}
	}
	return Tool{
		Name:        toolName("aurora."+service, verb),
		Title:       verb + " (" + service + ")",
		Description: fmt.Sprintf("%s [effect: %s]. Ephemeral read-only query; drawn window text is never logged.", summary, invoke.EffectRead),
		InputSchema: schema,
		Annotations: map[string]any{"readOnlyHint": true, "destructiveHint": false, "openWorldHint": false},
		Meta: map[string]any{
			"aurora/ui":         true,
			"aurora/ui_service": service,
			"aurora/verb":       verb,
			"aurora/effect":     invoke.EffectRead,
			"aurora/ephemeral":  true,
		},
		verb: verb, effect: invoke.EffectRead, ui: true, uiService: service,
	}
}

// Tools generates the tool list for this policy, fresh from the registry on
// every call: one tool per allowed verb, plus aurora_result. When live
// capability inspection is active, the effective policy is refreshed from
// InspectCaps before filtering.
func (g *Gateway) Tools(ctx context.Context) ([]Tool, error) {
	pol, live, err := g.resolvePolicy(ctx)
	if err != nil {
		return nil, err
	}
	out, err := g.toolsForPolicy(ctx, pol)
	if err != nil {
		return nil, err
	}
	g.mu.Lock()
	if live {
		g.cache = nil
	} else {
		g.cache, g.cacheAt = out, time.Now()
	}
	g.mu.Unlock()
	return out, nil
}

func (g *Gateway) toolsForPolicy(ctx context.Context, pol *Policy) ([]Tool, error) {
	verbs, err := g.Ctl.Verbs(ctx)
	if err != nil {
		return nil, err
	}
	var out []Tool
	seen := map[string]bool{}
	for _, v := range verbs {
		if !pol.Allows(v.App, v.Effect) {
			continue
		}
		d, err := g.Ctl.Describe(ctx, v.App, v.Name)
		if err != nil {
			return nil, fmt.Errorf("describe %s %s: %w", v.App, v.Name, err)
		}
		t := buildTool(v, d)
		for seen[t.Name] { // distinct verbs that sanitise alike
			t.Name += "_"
		}
		seen[t.Name] = true
		out = append(out, t)
	}
	if sc, ok := g.Ctl.(SurfaceController); ok {
		surfaces, err := sc.Surfaces(ctx)
		if err != nil {
			return nil, fmt.Errorf("list published surfaces: %w", err)
		}
		for _, d := range surfaces {
			for _, a := range d.Actions {
				policyEffect := a.Effect
				switch a.Effect {
				case "nominal":
					policyEffect = invoke.EffectRead
				case invoke.EffectWrite:
					policyEffect = invoke.EffectDestructive
				}
				if !pol.Allows(d.App, policyEffect) || d.Publisher == "" {
					continue
				}
				t := buildSurfaceTool(d.App, d.Publisher, a.ID, a.Label, a.Effect)
				for seen[t.Name] {
					t.Name += "_"
				}
				seen[t.Name] = true
				out = append(out, t)
			}
		}
	}
	if len(pol.SystemVerbs) > 0 {
		sc, ok := g.Ctl.(SystemController)
		if !ok {
			return nil, fmt.Errorf("controller does not support system verbs requested by policy")
		}
		systemVerbs, err := sc.SystemVerbs(ctx)
		if err != nil {
			return nil, fmt.Errorf("list system verbs: %w", err)
		}
		for _, v := range systemVerbs {
			if !pol.AllowsSystem(v.Name) {
				continue
			}
			if v.Effect != invoke.EffectRead {
				return nil, fmt.Errorf("system verb %s is not read-only", v.Name)
			}
			t := buildSystemTool(v)
			for seen[t.Name] {
				t.Name += "_"
			}
			seen[t.Name] = true
			out = append(out, t)
		}
	}
	for _, svc := range pol.UIServices {
		if !pol.AllowsUI(svc) {
			continue
		}
		for _, verb := range allowedUIVerbs {
			t := buildUITool(svc, verb)
			for seen[t.Name] {
				t.Name += "_"
			}
			seen[t.Name] = true
			out = append(out, t)
		}
	}
	for _, t := range g.recipeTools(pol) {
		for seen[t.Name] {
			t.Name += "_"
		}
		seen[t.Name] = true
		out = append(out, t)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	out = append(out, resultTool())
	return out, nil
}
