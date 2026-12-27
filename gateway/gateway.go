// Package gateway is the Phase 10 agent gateway, MVP slice. It generates MCP
// tool definitions from the verbs the registry serves and runs a tool call by
// sending registry.invoke@v1 to the controller. Isolation, grants, approval,
// capability handles and provenance are all the controller's; the gateway adds
// a policy filter, an effect-class check, a call table and audit events. It
// does not run anything itself and has no parallel execution path.
package gateway

import (
	"bytes"
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"github.com/antiartificial/aurora/contracts/invoke"
)

// Audit topics. Both are published non-ephemeral, so they are in the bus log.
const (
	TopicCall   = "agent.tool.call"
	TopicResult = "agent.tool.result"
)

// Call statuses.
const (
	StatusOK              = "ok"
	StatusAwaiting        = "awaiting_approval"
	StatusRunning         = "running"
	StatusCancelled       = "cancelled"
	StatusDenied          = "denied"
	StatusApprovalTimeout = "approval_timeout"
	StatusRefused         = "refused"
	StatusError           = "error"
	DefaultApprovalWait   = 10 * time.Second
	maxRecordedCalls      = 1000
)

// Action lifecycle states surfaced on CallResult.State (docs/future-directions.md §3.2).
const (
	StateProposed          = "proposed"
	StateRunning           = "running"
	StateCompleted         = "completed"
	StateFailed            = "failed"
	StateCancelled         = "cancelled"
	StateCommittedExternal = "committed_external"
	StateDenied            = "denied"
	StateAwaitingApproval  = "awaiting_approval"
)

// Gateway serves one agent policy.
type Gateway struct {
	Ctl    Controller
	Aud    Auditor
	Policy *Policy
	// Caps optionally supplies live capability handles. If nil and CapHolder is
	// set, Gateway falls back to Ctl.(CapController).
	Caps CapController
	// UI optionally handles read-only ui.* accessibility tree queries. If nil,
	// Gateway falls back to Ctl.(UIController).
	UI UIController
	// CapHolder names the bus identity whose live capability handles derive the
	// effective policy when live capability inspection is active.
	CapHolder string
	// BasePolicy is an optional static upper-bound policy intersected with live
	// capability handles. When nil in live-cap mode, Policy is used as the base.
	BasePolicy *Policy
	// StrictSurfaceApproval causes a gated/destructive surface action that
	// completes without a correlated approval.requested event to fail closed
	// with StatusError in addition to recording a warning.
	StrictSurfaceApproval bool
	// ApprovalWait is how long a destructive or external call waits for the
	// controller to raise its approval before reporting "running".
	ApprovalWait time.Duration
	// Home expands "~/" in declared capability paths (default: user's home).
	Home string
	// RecipeDir enables the aurora.recipe.* MCP tools backed by <id>.recipe.toml
	// files in this directory when non-empty.
	RecipeDir string

	session string
	mu      sync.Mutex
	calls   map[string]*callState
	order   []string
	watch   bool
	cache   []Tool
	cacheAt time.Time
}

// toolCacheTTL bounds how stale a call's view of the catalogue may be. A call
// resolves its tool from the list built for the last tools/list or call, so a
// burst of calls does not put a verbs and describe round trip per call into
// the bus log. The policy filter is applied when the list is built.
// When live capability inspection is active, caching is bypassed so revocations
// take effect immediately.
const toolCacheTTL = 5 * time.Second
const surfaceActionControllerWait = 65 * time.Second

func (g *Gateway) capController() CapController {
	if g.Caps != nil {
		return g.Caps
	}
	if cc, ok := g.Ctl.(CapController); ok {
		return cc
	}
	return nil
}

func (g *Gateway) uiController() UIController {
	if g.UI != nil {
		return g.UI
	}
	if uc, ok := g.Ctl.(UIController); ok {
		return uc
	}
	return nil
}

func (g *Gateway) policyLabel(pol *Policy) string {
	if pol != nil && pol.Label != "" {
		return pol.Label
	}
	if g.BasePolicy != nil && g.BasePolicy.Label != "" {
		return g.BasePolicy.Label
	}
	if g.Policy != nil && g.Policy.Label != "" {
		return g.Policy.Label
	}
	if g.CapHolder != "" {
		return g.CapHolder
	}
	return "unlabelled"
}

// resolvePolicy returns the effective policy for the current request and
// whether it was refreshed from live capabilities. When live capability
// inspection is configured (Caps != nil or CapHolder != ""), InspectCaps is
// queried every time; ErrNoCapabilities yields an empty policy so all
// capability-backed tools disappear and calls fail closed.
func (g *Gateway) resolvePolicy(ctx context.Context) (*Policy, bool, error) {
	if g.Caps != nil || g.CapHolder != "" {
		cc := g.capController()
		if cc == nil {
			return nil, true, errors.New("controller does not support live capability inspection")
		}
		base := g.BasePolicy
		if base == nil {
			base = g.Policy
		}
		holder := g.CapHolder
		if holder == "" && base != nil {
			holder = base.Label
		}
		handles, err := cc.InspectCaps(ctx)
		if err != nil {
			return nil, true, fmt.Errorf("inspect capabilities: %w", err)
		}
		pol, err := PolicyFromCaps(holder, handles, base)
		if errors.Is(err, ErrNoCapabilities) {
			return &Policy{Label: g.policyLabel(base)}, true, nil
		}
		if err != nil {
			return nil, true, err
		}
		return pol, true, nil
	}
	if g.Policy == nil {
		return nil, false, errors.New("gateway has no policy")
	}
	return g.Policy, false, nil
}

func (g *Gateway) cachedTools(ctx context.Context, pol *Policy) ([]Tool, error) {
	g.mu.Lock()
	if g.cache != nil && time.Since(g.cacheAt) < toolCacheTTL {
		t := g.cache
		g.mu.Unlock()
		return t, nil
	}
	g.mu.Unlock()
	out, err := g.toolsForPolicy(ctx, pol)
	if err != nil {
		return nil, err
	}
	g.mu.Lock()
	g.cache, g.cacheAt = out, time.Now()
	g.mu.Unlock()
	return out, nil
}

type callState struct {
	id, agent, label, tool, app, verb, effect, args string
	approval                                        chan invoke.ApprovalRequest
	done                                            chan struct{}
	finished                                        bool
	final                                           *CallResult
	req                                             *invoke.ApprovalRequest
}

// CallResult is what a tool call returns. Strings that came from the agent or
// from an app have been cleaned.
type CallResult struct {
	Status    string `json:"status"`
	State     string `json:"state,omitempty"`
	Committed string `json:"committed,omitempty"`
	CallID    string `json:"call_id,omitempty"`
	Tool      string `json:"tool,omitempty"`
	Effect    string `json:"effect,omitempty"`
	Message   string `json:"message,omitempty"`
	Output    string `json:"output,omitempty"`
	Code      string `json:"code,omitempty"`
	// Warning is set when the effect ran without the interactive approval the
	// gateway expected for its class.
	Warning string `json:"warning,omitempty"`
	// Approval holds what the controller reported about the approval; every
	// field is the controller's, none is the agent's.
	Approval   json.RawMessage `json:"approval,omitempty"`
	Result     json.RawMessage `json:"result,omitempty"`
	Isolated   *bool           `json:"isolated,omitempty"`
	Grants     json.RawMessage `json:"grants,omitempty"`
	Provenance json.RawMessage `json:"provenance,omitempty"`
}

func stateForResult(status, effect, committed string) (state, outCommitted string) {
	switch status {
	case StatusOK:
		if committed == "external" || effect == invoke.EffectExternal {
			return StateCommittedExternal, "external"
		}
		return StateCompleted, committed
	case StatusAwaiting:
		return StateAwaitingApproval, ""
	case StatusRunning:
		return StateRunning, ""
	case StatusCancelled:
		if committed == "external" || effect == invoke.EffectExternal {
			return StateCancelled, "external"
		}
		return StateCancelled, committed
	case StatusDenied, StatusApprovalTimeout:
		return StateDenied, ""
	default:
		return StateFailed, ""
	}
}

func committedFromProvenance(raw json.RawMessage) string {
	if len(raw) == 0 {
		return ""
	}
	var p struct {
		Committed string `json:"committed"`
	}
	if json.Unmarshal(raw, &p) == nil {
		return clean(p.Committed)
	}
	return ""
}

// IsError is the MCP isError flag: set for every outcome that is not a
// success or a pending approval.
func (r CallResult) IsError() bool {
	switch r.Status {
	case StatusOK, StatusAwaiting, StatusRunning:
		return false
	}
	return true
}

func newID() string {
	var b [16]byte
	rand.Read(b[:])
	return hex.EncodeToString(b[:])
}

// New builds a gateway. Call Start before the first Call.
func New(c Controller, a Auditor, p *Policy) *Gateway {
	return &Gateway{Ctl: c, Aud: a, Policy: p, ApprovalWait: DefaultApprovalWait, session: newID(), calls: map[string]*callState{}}
}

// Start subscribes to approval.requested so a gated call can tell the agent
// it is waiting. Without it gated calls are refused (fail closed).
func (g *Gateway) Start(ctx context.Context) error {
	ch, err := g.Ctl.WatchApprovals(ctx)
	if err != nil {
		return fmt.Errorf("cannot watch approval requests: %w", err)
	}
	g.mu.Lock()
	g.watch = true
	g.mu.Unlock()
	go func() {
		for r := range ch {
			g.offer(r)
		}
		g.mu.Lock()
		g.watch = false
		g.mu.Unlock()
	}()
	return nil
}

// offer matches an approval request to the gateway call id propagated through
// the controller. App, verb, effect and canonical arguments are checked as
// guards against mismatched controller events. The id is reporting metadata
// only; it does not participate in authorization or the controller's approval
// decision.
func (g *Gateway) offer(r invoke.ApprovalRequest) {
	if r.GatewayCallID == "" {
		return
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	want := canonArgs(r.Args)
	cs := g.calls[r.GatewayCallID]
	if cs == nil || cs.finished || cs.final != nil || cs.req != nil || cs.app != r.App || cs.verb != r.Verb || cs.effect != r.Effect || cs.args != want {
		return
	}
	rr := r
	cs.req = &rr
	select {
	case cs.approval <- r:
	default:
	}
}

func canonArgs(raw json.RawMessage) string {
	var v any
	if len(raw) == 0 || json.Unmarshal(raw, &v) != nil || v == nil {
		return "{}"
	}
	b, _ := json.Marshal(v)
	return string(b)
}

func (g *Gateway) record(cs *callState) {
	g.mu.Lock()
	defer g.mu.Unlock()
	g.calls[cs.id] = cs
	g.order = append(g.order, cs.id)
	if len(g.order) > maxRecordedCalls {
		delete(g.calls, g.order[0])
		g.order = g.order[1:]
	}
}

func (g *Gateway) audit(topic string, v map[string]any) error {
	v["session"] = g.session
	b, _ := json.Marshal(v)
	return g.Aud.Publish(topic, b)
}

func refuse(tool, format string, a ...any) CallResult {
	return CallResult{Status: StatusRefused, State: StateFailed, Tool: clean(tool), Message: clean(fmt.Sprintf(format, a...))}
}

// gated is the contract's own test, named here because the gateway reads it
// on nearly every path. An unrecognised effect is gated.
func gated(effect string) bool { return invoke.Gated(effect) }

func (g *Gateway) home() string {
	if g.Home != "" {
		return g.Home
	}
	h, _ := os.UserHomeDir()
	return h
}

// declaredCover reports whether the controller would classify path as
// ambient because of one of the verb's declared path capabilities. The test is
// deliberately broader than the controller's (it ignores read/write access),
// so it can only err toward refusing.
func (g *Gateway) declaredCover(t Tool, path string) bool {
	for _, c := range t.pathCaps {
		if rest, ok := strings.CutPrefix(c, "~/"); ok {
			c = filepath.Join(g.home(), rest)
		}
		c = filepath.Clean(c)
		if r, err := filepath.EvalSymlinks(c); err == nil {
			c = r
		}
		if within(c, path) {
			return true
		}
	}
	return false
}

// Call runs one tool call for the agent named by agent (the name the MCP
// client gave in initialize: a claim, not an authenticated identity).
func (g *Gateway) Call(ctx context.Context, agent, name string, raw json.RawMessage) CallResult {
	if name == ResultTool {
		return g.lookup(raw)
	}
	pol, live, err := g.resolvePolicy(ctx)
	if err != nil {
		return CallResult{Status: StatusError, State: StateFailed, Tool: clean(name), Message: clean("cannot refresh capability policy: " + err.Error())}
	}
	var tools []Tool
	if live {
		tools, err = g.toolsForPolicy(ctx, pol)
	} else {
		tools, err = g.cachedTools(ctx, pol)
	}
	if err != nil {
		return CallResult{Status: StatusError, State: StateFailed, Tool: clean(name), Message: clean("cannot read the verb catalogue: " + err.Error())}
	}
	var tool *Tool
	for i := range tools {
		if tools[i].Name == name {
			tool = &tools[i]
		}
	}
	args := map[string]any{}
	if len(bytes.TrimSpace(raw)) > 0 && string(bytes.TrimSpace(raw)) != "null" {
		if err := json.Unmarshal(raw, &args); err != nil {
			g.audit(TopicCall, map[string]any{"call_id": "", "agent": g.agentField(agent, pol), "tool": name, "refused": "arguments are not a JSON object"})
			return refuse(name, "arguments must be a JSON object")
		}
	}
	id := newID()
	if tool == nil {
		// Not offered to this policy: the same answer whether the verb does not
		// exist or exists and is not allowed, so the call is not a probe of the catalogue.
		g.audit(TopicCall, map[string]any{"call_id": id, "agent": g.agentField(agent, pol), "tool": name, "refused": "no such tool for this policy", "args": args})
		return refuse(name, "no such tool: %s", name)
	}
	if tool.ui {
		return g.callUI(ctx, agent, pol, tool, id, args)
	}
	if tool.recipe {
		return g.callRecipe(ctx, agent, pol, tool, id, args)
	}
	if tool.system {
		return g.callSystem(ctx, agent, pol, tool, id, args)
	}
	in, _ := args["input"].(string)
	out, _ := args["output"].(string)
	delete(args, "input")
	delete(args, "output")
	if tool.surface {
		return g.callSurface(ctx, agent, pol, tool, id, args, in, out)
	}
	rawInputs, hasInputs := args["inputs"]
	if hasInputs {
		delete(args, "inputs")
	}
	var inList []string
	if hasInputs {
		if tool.cardinality != "many" {
			return g.refused(id, agent, pol, tool, args, in, out, "inputs is only supported for batch tools (cardinality: many)")
		}
		arr, ok := rawInputs.([]any)
		if !ok || len(arr) == 0 {
			return g.refused(id, agent, pol, tool, args, in, out, "inputs must be a non-empty array of file paths")
		}
		for i, item := range arr {
			s, ok := item.(string)
			if !ok || s == "" {
				return g.refused(id, agent, pol, tool, args, in, out, fmt.Sprintf("inputs[%d] must be a non-empty string", i))
			}
			inList = append(inList, s)
		}
	}
	var requestedInputs []string
	if len(inList) > 0 {
		if in != "" && inList[0] != in {
			requestedInputs = append([]string{in}, inList...)
		} else {
			requestedInputs = inList
		}
	} else if in != "" {
		requestedInputs = []string{in}
	}
	var inPath, outPath string
	var inPaths []string
	if tool.takesInput || len(requestedInputs) > 0 {
		if len(requestedInputs) == 0 {
			if tool.cardinality == "many" {
				return g.refused(id, agent, pol, tool, args, in, out, "input or inputs is required")
			}
			return g.refused(id, agent, pol, tool, args, in, out, "input is required")
		}
		for i, p := range requestedInputs {
			confined, err := pol.Confine(p, true)
			if err != nil {
				prefix := "input: "
				if len(requestedInputs) > 1 || hasInputs {
					prefix = fmt.Sprintf("inputs[%d]: ", i)
				}
				return g.refused(id, agent, pol, tool, args, p, out, prefix+err.Error())
			}
			inPaths = append(inPaths, confined)
		}
		inPath = inPaths[0]
	}
	if tool.effect == invoke.EffectRead {
		if out != "" {
			return g.refused(id, agent, pol, tool, args, in, out, "a read tool takes no output")
		}
	} else {
		if out == "" {
			return g.refused(id, agent, pol, tool, args, in, out, "output is required")
		}
		if outPath, err = pol.Confine(out, false); err != nil {
			return g.refused(id, agent, pol, tool, args, in, out, "output: "+err.Error())
		}
	}
	if gated(tool.effect) {
		g.mu.Lock()
		watching := g.watch
		g.mu.Unlock()
		if !watching {
			return g.refused(id, agent, pol, tool, args, in, out, "cannot watch approval requests, so this call could not be reported as awaiting approval; refusing rather than running it blind")
		}
		// The controller asks only when some grant is not declared by the app's
		// manifest. If every path this call names is declared (or it names none),
		// the controller would run it with no prompt. Refuse that here.
		nonAmbient := false
		checkPaths := append(append([]string(nil), inPaths...), outPath)
		for _, p := range checkPaths {
			if p != "" && !g.declaredCover(*tool, p) {
				nonAmbient = true
			}
		}
		if !nonAmbient {
			return g.refused(id, agent, pol, tool, args, in, out, "this "+tool.effect+" call would not reach an approval: the controller treats a path the app's manifest declares as consented at install time, and a call with no path has no grant to ask about. The gateway refuses it rather than run it unapproved")
		}
	}
	argsCanon, _ := json.Marshal(args)
	cs := &callState{id: id, agent: agent, label: g.policyLabel(pol), tool: tool.Name, app: tool.app, verb: tool.verb, effect: tool.effect,
		args: canonArgs(argsCanon), approval: make(chan invoke.ApprovalRequest, 1), done: make(chan struct{})}
	// Audit first and fail closed: a call that cannot be recorded is not made.
	auditFields := map[string]any{
		"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name, "app": tool.app, "verb": tool.verb, "effect": tool.effect,
		"input": inPath, "output": outPath, "args": args, "gated": gated(tool.effect),
	}
	if len(inPaths) > 1 || hasInputs {
		auditFields["inputs"] = inPaths
	}
	if err := g.audit(TopicCall, auditFields); err != nil {
		return CallResult{Status: StatusError, State: StateFailed, CallID: id, Tool: clean(tool.Name), Message: "audit event could not be published, so the call was not made: " + clean(err.Error())}
	}
	g.record(cs)
	rawArgs, err := invoke.EncodeArgs(args)
	if err != nil {
		return g.refused(id, agent, pol, tool, args, in, out, "arguments: "+err.Error())
	}
	req := invoke.Request{App: tool.app, Verb: tool.verb, Input: inPath, Output: outPath, Args: rawArgs, GatewayCallID: id, MayBlock: gated(tool.effect)}
	if len(inPaths) > 1 || hasInputs {
		req.Inputs = inPaths
	}
	if !gated(tool.effect) {
		g.run(ctx, cs, req)
		return *g.finalOf(cs)
	}
	// The invoke outlives this MCP request: it blocks in the controller until
	// a human decides, and the agent is told so instead of being held.
	go g.run(context.Background(), cs, req)
	wait := time.NewTimer(g.ApprovalWait)
	defer wait.Stop()
	select {
	case <-cs.done:
		return *g.finalOf(cs)
	case ar := <-cs.approval:
		return awaitingResult(cs, ar)
	case <-wait.C:
		return CallResult{Status: StatusRunning, State: StateRunning, CallID: id, Tool: clean(tool.Name), Effect: tool.effect,
			Message: "the controller has not raised an approval yet; poll " + ResultTool + " with this call_id"}
	case <-ctx.Done():
		return CallResult{Status: StatusRunning, State: StateRunning, CallID: id, Tool: clean(tool.Name), Effect: tool.effect, Message: "request canceled; the call continues; poll " + ResultTool}
	}
}

func (g *Gateway) callSurface(ctx context.Context, agent string, pol *Policy, tool *Tool, id string,
	args map[string]any, input, output string) CallResult {
	if len(args) != 0 {
		return g.refused(id, agent, pol, tool, args, input, output, "surface actions do not accept extra arguments")
	}
	if input == "" {
		return g.refused(id, agent, pol, tool, args, input, output, "input is required")
	}
	if output != "" {
		return g.refused(id, agent, pol, tool, args, input, output, "a surface action takes no output")
	}
	resolved, err := pol.Confine(input, true)
	if err != nil {
		return g.refused(id, agent, pol, tool, args, input, output, "input: "+err.Error())
	}
	sc, ok := g.Ctl.(SurfaceController)
	if !ok {
		return g.refused(id, agent, pol, tool, args, input, output, "controller cannot run published surface actions")
	}
	if gated(tool.effect) {
		g.mu.Lock()
		watching := g.watch
		g.mu.Unlock()
		if !watching {
			return g.refused(id, agent, pol, tool, args, input, output,
				"cannot watch approval requests, so this mutating surface action is refused rather than run without person approval")
		}
	}
	argsCanon, _ := json.Marshal(args)
	cs := &callState{id: id, agent: agent, label: g.policyLabel(pol), tool: tool.Name, app: tool.app, verb: tool.verb,
		effect: tool.effect, args: canonArgs(argsCanon), approval: make(chan invoke.ApprovalRequest, 1), done: make(chan struct{})}
	if err := g.audit(TopicCall, map[string]any{
		"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name, "app": tool.app,
		"action": tool.verb, "publisher": tool.publisher, "effect": tool.effect,
		"input": resolved, "args": args, "gated": gated(tool.effect), "surface_action": true,
	}); err != nil {
		return CallResult{Status: StatusError, CallID: id, Tool: clean(tool.Name),
			Message: "audit event could not be published, so the action was not made: " + clean(err.Error())}
	}
	g.record(cs)
	finish := func() {
		raw, err := sc.Act(context.Background(), tool.app, tool.publisher, tool.verb, resolved, id, surfaceActionControllerWait)
		r := CallResult{CallID: id, Tool: clean(tool.Name), Effect: tool.effect}
		if err != nil {
			r.Status, r.Code, r.Message = StatusError, "surface_action_failed", clean(err.Error())
			var ie *invoke.Error
			if errors.As(err, &ie) {
				switch {
				case strings.HasPrefix(ie.Msg, "approval_denied"):
					r.Status, r.Code = StatusDenied, "approval_denied"
				case strings.HasPrefix(ie.Msg, "approval_timeout"):
					r.Status, r.Code = StatusApprovalTimeout, "approval_timeout"
				default:
					r.Code = ie.Msg
				}
			}
		} else if !json.Valid(raw) {
			r.Status, r.Code, r.Message = StatusError, "bad_surface_reply", "the publishing window returned invalid JSON"
		} else {
			r.Status, r.Result = StatusOK, cleanJSON(raw)
		}
		g.mu.Lock()
		cs.finished = true
		req := cs.req
		g.mu.Unlock()
		if len(r.Approval) == 0 && req != nil {
			r.Approval = approvalMetadata(*req)
		}
		if r.Status == StatusOK && gated(tool.effect) && req == nil {
			r.Warning = "this " + tool.effect + " surface action ran without a correlated approval request on record; it is already done."
			if g.StrictSurfaceApproval {
				r.Status = StatusError
				r.Code = "unapproved_surface_action"
				r.Message = r.Warning
			}
		}
		r.State, r.Committed = stateForResult(r.Status, tool.effect, "")
		approvalReqID := approvalRequestID(req, r.Approval)
		g.audit(TopicResult, map[string]any{"call_id": id, "agent": agentFieldWithLabel(agent, cs.label),
			"tool": tool.Name, "status": r.Status, "state": r.State, "committed": r.Committed, "code": r.Code, "surface_action": true,
			"approval": json.RawMessage(orNull(r.Approval)), "approval_request_id": approvalReqID,
			"warning": r.Warning, "result": json.RawMessage(orNull(r.Result))})
		g.mu.Lock()
		cs.final = &r
		g.mu.Unlock()
		close(cs.done)
	}
	if !gated(tool.effect) {
		finish()
		return *g.finalOf(cs)
	}
	go finish()
	wait := time.NewTimer(g.ApprovalWait)
	defer wait.Stop()
	select {
	case <-cs.done:
		return *g.finalOf(cs)
	case ar := <-cs.approval:
		return awaitingResult(cs, ar)
	case <-wait.C:
		return CallResult{Status: StatusRunning, State: StateRunning, CallID: id, Tool: clean(tool.Name), Effect: tool.effect,
			Message: "the controller has not raised an approval yet; poll " + ResultTool + " with this call_id"}
	case <-ctx.Done():
		return CallResult{Status: StatusRunning, State: StateRunning, CallID: id, Tool: clean(tool.Name), Effect: tool.effect,
			Message: "request canceled; the action continues; poll " + ResultTool + " with this call_id"}
	}
}

func (g *Gateway) callSystem(ctx context.Context, agent string, pol *Policy, tool *Tool, id string, args map[string]any) CallResult {
	if len(args) != 0 {
		return g.refused(id, agent, pol, tool, args, "", "", "system query takes no arguments")
	}
	sc, ok := g.Ctl.(SystemController)
	if !ok {
		return g.refused(id, agent, pol, tool, args, "", "", "controller does not support system queries")
	}
	cs := &callState{id: id, agent: agent, label: g.policyLabel(pol), tool: tool.Name, verb: tool.verb, effect: tool.effect,
		args: "{}", approval: make(chan invoke.ApprovalRequest, 1), done: make(chan struct{})}
	if err := g.audit(TopicCall, map[string]any{
		"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name, "verb": tool.verb,
		"effect": tool.effect, "system": true, "args": args, "gated": false,
	}); err != nil {
		return CallResult{Status: StatusError, CallID: id, Tool: clean(tool.Name), Message: "audit event could not be published, so the call was not made: " + clean(err.Error())}
	}
	g.record(cs)
	result, err := sc.CallSystem(ctx, tool.verb, json.RawMessage(`{}`))
	r := CallResult{CallID: id, Tool: clean(tool.Name), Effect: tool.effect}
	if err != nil {
		r.Status, r.Code, r.Message = StatusError, "system_query_failed", clean(err.Error())
	} else {
		r.Status, r.Result = StatusOK, cleanJSON(result)
	}
	r.State, r.Committed = stateForResult(r.Status, tool.effect, "")
	g.mu.Lock()
	cs.final = &r
	g.mu.Unlock()
	close(cs.done)
	g.audit(TopicResult, map[string]any{"call_id": id, "agent": agentFieldWithLabel(agent, cs.label), "tool": tool.Name,
		"status": r.Status, "code": r.Code, "system": true, "result": json.RawMessage(orNull(r.Result))})
	return r
}

func parseJSONInt(v any) (int, bool) {
	f, ok := v.(float64)
	if !ok || math.IsNaN(f) || math.IsInf(f, 0) || f != math.Trunc(f) {
		return 0, false
	}
	return int(f), true
}

func validateUIArgs(verb string, args map[string]any) (map[string]any, error) {
	out := map[string]any{}
	switch verb {
	case "tree@v1":
		for k, v := range args {
			switch k {
			case "window", "root", "depth":
				n, ok := parseJSONInt(v)
				if !ok {
					return nil, fmt.Errorf("%s must be an integer", k)
				}
				out[k] = n
			case "text":
				b, ok := v.(bool)
				if !ok {
					return nil, fmt.Errorf("text must be a boolean")
				}
				out[k] = b
			default:
				return nil, fmt.Errorf("unknown argument %q", k)
			}
		}
	case "node@v1", "text@v1":
		for k, v := range args {
			switch k {
			case "window", "token":
				n, ok := parseJSONInt(v)
				if !ok {
					return nil, fmt.Errorf("%s must be an integer", k)
				}
				out[k] = n
			case "deep":
				if verb != "text@v1" {
					return nil, fmt.Errorf("unknown argument %q", k)
				}
				b, ok := v.(bool)
				if !ok {
					return nil, fmt.Errorf("deep must be a boolean")
				}
				out[k] = b
			default:
				return nil, fmt.Errorf("unknown argument %q", k)
			}
		}
		if _, ok := out["window"]; !ok {
			return nil, errors.New("window is required")
		}
		if _, ok := out["token"]; !ok {
			return nil, errors.New("token is required")
		}
	default:
		return nil, fmt.Errorf("unsupported ui verb %q", verb)
	}
	return out, nil
}

// callUI dispatches a read-only accessibility tree query to a ui.* service.
// Audit events carry metadata only (service, verb, query params, status, byte
// count) and NEVER log drawn window text, preserving ADR 0017's ephemeral rule.
func (g *Gateway) callUI(ctx context.Context, agent string, pol *Policy, tool *Tool, id string, args map[string]any) CallResult {
	cleanArgs, err := validateUIArgs(tool.verb, args)
	if err != nil {
		return g.refused(id, agent, pol, tool, nil, "", "", "arguments: "+err.Error())
	}
	uc := g.uiController()
	if uc == nil {
		return g.refused(id, agent, pol, tool, cleanArgs, "", "", "controller does not support ui accessibility queries")
	}
	cs := &callState{id: id, agent: agent, label: g.policyLabel(pol), tool: tool.Name, app: tool.uiService, verb: tool.verb, effect: tool.effect,
		args: "{}", approval: make(chan invoke.ApprovalRequest, 1), done: make(chan struct{})}
	if err := g.audit(TopicCall, map[string]any{
		"call_id": id, "agent": g.agentField(agent, pol), "tool": tool.Name,
		"ui": true, "ui_service": tool.uiService, "verb": tool.verb, "effect": tool.effect,
		"args": cleanArgs, "ephemeral": true, "gated": false,
	}); err != nil {
		return CallResult{Status: StatusError, CallID: id, Tool: clean(tool.Name), Message: "audit event could not be published, so the call was not made: " + clean(err.Error())}
	}
	g.record(cs)
	raw, err := uc.CallUI(ctx, tool.uiService, tool.verb, cleanArgs)
	r := CallResult{CallID: id, Tool: clean(tool.Name), Effect: tool.effect}
	if err != nil {
		r.Status, r.Code, r.Message = StatusError, "ui_query_failed", clean(err.Error())
		var ie *invoke.Error
		if errors.As(err, &ie) && ie.Msg != "" {
			r.Code = clean(ie.Msg)
		}
	} else if !json.Valid(raw) {
		r.Status, r.Code, r.Message = StatusError, "bad_ui_reply", "the ui service returned invalid JSON"
	} else {
		r.Status, r.Result = StatusOK, cleanJSON(raw)
	}
	r.State, r.Committed = stateForResult(r.Status, tool.effect, "")
	g.mu.Lock()
	cs.final = &r
	g.mu.Unlock()
	close(cs.done)
	// Metadata-only audit: never include r.Result or r.Message (drawn window text must stay ephemeral).
	g.audit(TopicResult, map[string]any{
		"call_id": id, "agent": agentFieldWithLabel(agent, cs.label), "tool": tool.Name,
		"ui": true, "ui_service": tool.uiService, "verb": tool.verb,
		"status": r.Status, "code": r.Code, "ephemeral": true, "result_bytes": len(r.Result),
	})
	return r
}

func approvalMetadata(ar invoke.ApprovalRequest) json.RawMessage {
	ap, _ := json.Marshal(map[string]any{
		"request_id": clean(ar.RequestID), "timeout_seconds": ar.TimeoutSeconds,
		// Reported by the controller in its approval.requested event. Not the agent's.
		"controller_reported_domain": clean(ar.Domain), "domain_attested": ar.DomainAttested, "domain_source": clean(ar.DomainSource),
	})
	return ap
}

func approvalRequestID(req *invoke.ApprovalRequest, raw json.RawMessage) string {
	if req != nil && req.RequestID != "" {
		return clean(req.RequestID)
	}
	if len(raw) > 0 {
		var a struct {
			RequestID string `json:"request_id"`
		}
		if json.Unmarshal(raw, &a) == nil && a.RequestID != "" {
			return clean(a.RequestID)
		}
	}
	return ""
}

func awaitingResult(cs *callState, ar invoke.ApprovalRequest) CallResult {
	return CallResult{Status: StatusAwaiting, State: StateAwaitingApproval, CallID: cs.id, Tool: clean(cs.tool), Effect: cs.effect, Approval: approvalMetadata(ar),
		Message: fmt.Sprintf("awaiting approval: a person must allow this %s call on their own approval prompt. This tool cannot approve it. The controller denies it if nobody answers within %ds. Poll %s with call_id %s.", cs.effect, ar.TimeoutSeconds, ResultTool, cs.id)}
}

func (g *Gateway) refused(id, agent string, pol *Policy, t *Tool, args map[string]any, in, out, why string) CallResult {
	g.audit(TopicCall, map[string]any{"call_id": id, "agent": g.agentField(agent, pol), "tool": t.Name, "app": t.app, "verb": t.verb, "effect": t.effect,
		"input": in, "output": out, "args": args, "refused": why})
	r := refuse(t.Name, "%s", why)
	r.CallID, r.Effect = id, t.effect
	return r
}

func (g *Gateway) agentField(claimed string, pol *Policy) map[string]any {
	return agentFieldWithLabel(claimed, g.policyLabel(pol))
}

func agentFieldWithLabel(claimed, label string) map[string]any {
	return map[string]any{"claimed_by_client": claimed, "policy_label": label, "authenticated": false}
}

func (g *Gateway) finalOf(cs *callState) *CallResult {
	g.mu.Lock()
	defer g.mu.Unlock()
	return cs.final
}

// run sends registry.invoke@v1 and records the outcome. It is the whole of
// execution: everything else is the controller.
func (g *Gateway) run(ctx context.Context, cs *callState, req invoke.Request) {
	res, err := g.Ctl.Invoke(ctx, req)
	r := CallResult{CallID: cs.id, Tool: clean(cs.tool), Effect: cs.effect}
	committed := ""
	switch {
	case err != nil:
		var ie *invoke.Error
		msg := err.Error()
		r.Status = StatusError
		if errors.As(err, &ie) {
			msg = ie.Msg
			if ie.Detail != "" {
				msg += " (" + ie.Detail + ")"
			}
			switch {
			case strings.HasPrefix(ie.Msg, "approval_denied"):
				r.Status = StatusDenied
			case strings.HasPrefix(ie.Msg, "approval_timeout"):
				r.Status = StatusApprovalTimeout
			case strings.HasPrefix(ie.Msg, "cancelled"):
				r.Status = StatusCancelled
			}
			r.Code, _, _ = strings.Cut(ie.Msg, ":")
		}
		r.Message = clean(msg)
	case !res.OK:
		r.Status, r.Message, r.Code = StatusError, clean(res.Error+" "+res.Detail), "not_ok"
	default:
		r.Status, r.Output = StatusOK, clean(res.Output)
		r.Result, r.Grants, r.Provenance, r.Approval = cleanJSON(res.Result), cleanJSON(res.Grants), cleanJSON(res.Provenance), cleanJSON(res.Approval)
		r.Isolated = res.Isolated
		committed = clean(res.Committed)
		if committed == "" {
			committed = committedFromProvenance(res.Provenance)
		}
		if gated(cs.effect) && !approvedInteractively(res.Approval) {
			r.Warning = "this " + cs.effect + " call ran without an interactive approval on record; the controller treated it as consented. It is already done."
		}
	}
	r.State, r.Committed = stateForResult(r.Status, cs.effect, committed)
	g.mu.Lock()
	cs.finished = true
	apReq := cs.req
	g.mu.Unlock()
	if len(r.Approval) == 0 && apReq != nil {
		r.Approval = approvalMetadata(*apReq)
	}
	approvalReqID := approvalRequestID(apReq, r.Approval)
	g.audit(TopicResult, map[string]any{"call_id": cs.id, "agent": agentFieldWithLabel(cs.agent, cs.label), "tool": cs.tool, "status": r.Status, "state": r.State, "committed": r.Committed, "code": r.Code,
		"output": r.Output, "approval": json.RawMessage(orNull(r.Approval)), "approval_request_id": approvalReqID, "warning": r.Warning})
	g.mu.Lock()
	cs.final = &r
	g.mu.Unlock()
	close(cs.done)
}

func orNull(b json.RawMessage) json.RawMessage {
	if len(b) == 0 {
		return json.RawMessage("null")
	}
	return b
}

func approvedInteractively(raw json.RawMessage) bool {
	var a struct {
		Required bool   `json:"required"`
		Route    string `json:"route"`
		Decision string `json:"decision"`
	}
	return json.Unmarshal(raw, &a) == nil && a.Required && a.Decision == "allow" && a.Route != "auto-approve" && a.Route != "ambient"
}

// lookup implements aurora_result.
func (g *Gateway) lookup(raw json.RawMessage) CallResult {
	var a struct {
		CallID string `json:"call_id"`
	}
	if json.Unmarshal(raw, &a) != nil || a.CallID == "" {
		return refuse(ResultTool, "call_id is required")
	}
	g.mu.Lock()
	cs := g.calls[a.CallID]
	g.mu.Unlock()
	if cs == nil {
		return refuse(ResultTool, "no call %s in this session", a.CallID)
	}
	if f := g.finalOf(cs); f != nil {
		return *f
	}
	g.mu.Lock()
	req := cs.req
	g.mu.Unlock()
	if req != nil {
		return awaitingResult(cs, *req)
	}
	return CallResult{Status: StatusRunning, State: StateRunning, CallID: cs.id, Tool: clean(cs.tool), Effect: cs.effect, Message: "still running"}
}
