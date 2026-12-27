package recipe

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"path/filepath"
	"strings"

	"github.com/antiartificial/aurora/contracts/invoke"
)

// Lifecycle states matching Aurora's action lifecycle vocabulary.
const (
	StateCompleted         = "completed"
	StateCommittedExternal = "committed_external"
	StateFailed            = "failed"
	StateDenied            = "denied"
	StateCancelled         = "cancelled"
)

// Executor runs one resolved verb invocation (normally via registry.invoke@v1).
type Executor interface {
	Invoke(ctx context.Context, req invoke.Request) (invoke.Result, error)
}

// ExecutorFunc adapts a function to Executor.
type ExecutorFunc func(ctx context.Context, req invoke.Request) (invoke.Result, error)

func (f ExecutorFunc) Invoke(ctx context.Context, req invoke.Request) (invoke.Result, error) {
	return f(ctx, req)
}

// RunRequest supplies inputs, parameter values, and optional output derivation
// for a single recipe execution.
type RunRequest struct {
	Input        string
	Inputs       []string
	Output       string
	Params       map[string]any
	DeriveOutput func(stepIndex int, step Step, input string, args map[string]any) string
}

// StepReceipt records the exact resolved request and outcome of one step.
type StepReceipt struct {
	StepIndex  int             `json:"step_index"`
	StepID     string          `json:"step_id,omitempty"`
	App        string          `json:"app"`
	Verb       string          `json:"verb"`
	Input      string          `json:"input,omitempty"`
	Inputs     []string        `json:"inputs,omitempty"`
	Output     string          `json:"output,omitempty"`
	Args       map[string]any  `json:"args,omitempty"`
	OK         bool            `json:"ok"`
	State      string          `json:"state"`
	Committed  string          `json:"committed,omitempty"`
	Result     json.RawMessage `json:"result,omitempty"`
	Provenance json.RawMessage `json:"provenance,omitempty"`
	Error      string          `json:"error,omitempty"`
}

// RunResult is the structured summary of a completed or stopped recipe run.
type RunResult struct {
	RecipeID       string        `json:"recipe_id"`
	OK             bool          `json:"ok"`
	State          string        `json:"state"`
	Committed      string        `json:"committed,omitempty"`
	Output         string        `json:"output,omitempty"`
	CompletedSteps int           `json:"completed_steps"`
	TotalSteps     int           `json:"total_steps"`
	Steps          []StepReceipt `json:"steps"`
	Error          string        `json:"error,omitempty"`
}

// Runner executes a validated Recipe step-by-step.
type Runner struct {
	Recipe *Recipe
}

// NewRunner validates r and returns a Runner ready to execute it.
func NewRunner(r *Recipe) (*Runner, error) {
	if err := r.Validate(); err != nil {
		return nil, err
	}
	return &Runner{Recipe: r}, nil
}

// ResolveParams validates supplied values against r.Params, applies defaults,
// rejects unknown parameter names, and checks required parameters.
func (r *Recipe) ResolveParams(supplied map[string]any) (map[string]any, error) {
	if err := r.Validate(); err != nil {
		return nil, err
	}
	known := make(map[string]Param, len(r.Params))
	for _, p := range r.Params {
		known[p.Name] = p
	}
	for k := range supplied {
		if _, ok := known[k]; !ok {
			return nil, fmt.Errorf("recipe %s: unknown param %q", r.ID, k)
		}
	}
	resolved := make(map[string]any, len(r.Params))
	for _, p := range r.Params {
		if raw, ok := supplied[p.Name]; ok && raw != nil {
			v, err := CoerceParam(p, raw)
			if err != nil {
				return nil, fmt.Errorf("recipe %s: param %q: %w", r.ID, p.Name, err)
			}
			resolved[p.Name] = v
			continue
		}
		if p.Default != nil {
			resolved[p.Name] = p.Default
			continue
		}
		if p.Required {
			return nil, fmt.Errorf("recipe %s: missing required param %q (%s)", r.ID, p.Name, p.Type)
		}
	}
	return resolved, nil
}

// Run executes each step sequentially through exec, stopping immediately on the
// first error, denial, or cancellation.
func (rn *Runner) Run(ctx context.Context, exec Executor, req RunRequest) (*RunResult, error) {
	if rn == nil || rn.Recipe == nil {
		return nil, errors.New("recipe: nil runner")
	}
	if exec == nil {
		return nil, errors.New("recipe: nil executor")
	}
	r := rn.Recipe
	params, err := r.ResolveParams(req.Params)
	if err != nil {
		return nil, err
	}

	out := &RunResult{
		RecipeID:   r.ID,
		TotalSteps: len(r.Steps),
		Steps:      make([]StepReceipt, 0, len(r.Steps)),
	}

	primaryInput := req.Input
	if primaryInput == "" && len(req.Inputs) > 0 {
		primaryInput = req.Inputs[0]
	}
	batchInputs := req.Inputs
	if len(batchInputs) == 0 && req.Input != "" {
		batchInputs = []string{req.Input}
	}

	prevOutput := ""
	committed := ""

	for i, st := range r.Steps {
		if cerr := ctx.Err(); cerr != nil {
			out.State = StateCancelled
			out.Committed = committed
			out.Error = cerr.Error()
			return out, cerr
		}

		stepInput, err := bindString(st.Input, primaryInput, prevOutput, params)
		if err != nil {
			err = fmt.Errorf("recipe %s step[%d] input: %w", r.ID, i, err)
			out.State, out.Committed, out.Error = StateFailed, committed, err.Error()
			return out, err
		}

		var stepInputs []string
		for j, rawIn := range st.Inputs {
			if rawIn == "$inputs" {
				if len(batchInputs) == 0 {
					err := fmt.Errorf("recipe %s step[%d] inputs[%d]: $inputs requires at least one input path", r.ID, i, j)
					out.State, out.Committed, out.Error = StateFailed, committed, err.Error()
					return out, err
				}
				stepInputs = append(stepInputs, batchInputs...)
				continue
			}
			val, err := bindString(rawIn, primaryInput, prevOutput, params)
			if err != nil {
				err = fmt.Errorf("recipe %s step[%d] inputs[%d]: %w", r.ID, i, j, err)
				out.State, out.Committed, out.Error = StateFailed, committed, err.Error()
				return out, err
			}
			stepInputs = append(stepInputs, val)
		}
		if stepInput == "" && len(stepInputs) > 0 {
			stepInput = stepInputs[0]
		}

		boundArgs := make(map[string]any, len(st.Args))
		for k, v := range st.Args {
			bv, err := bindValue(v, primaryInput, prevOutput, params)
			if err != nil {
				err = fmt.Errorf("recipe %s step[%d] arg %q: %w", r.ID, i, k, err)
				out.State, out.Committed, out.Error = StateFailed, committed, err.Error()
				return out, err
			}
			if bv != nil {
				boundArgs[k] = bv
			}
		}

		stepOutput := ""
		if st.Output != "" {
			stepOutput, err = bindString(st.Output, primaryInput, prevOutput, params)
			if err != nil {
				err = fmt.Errorf("recipe %s step[%d] output: %w", r.ID, i, err)
				out.State, out.Committed, out.Error = StateFailed, committed, err.Error()
				return out, err
			}
		} else if i == len(r.Steps)-1 && req.Output != "" {
			stepOutput = req.Output
		} else if req.DeriveOutput != nil {
			stepOutput = req.DeriveOutput(i, st, stepInput, boundArgs)
		}

		rawArgs, err := invoke.EncodeArgs(boundArgs)
		if err != nil {
			err = fmt.Errorf("recipe %s step[%d] encode args: %w", r.ID, i, err)
			out.State, out.Committed, out.Error = StateFailed, committed, err.Error()
			return out, err
		}

		invReq := invoke.Request{
			App:    st.App,
			Verb:   st.Verb,
			Input:  stepInput,
			Inputs: stepInputs,
			Args:   rawArgs,
			Output: stepOutput,
		}

		res, err := exec.Invoke(ctx, invReq)
		stepCommitted := res.Committed
		if stepCommitted == "" {
			stepCommitted = committedFromProv(res.Provenance)
		}
		committed = mergeCommitted(committed, stepCommitted)

		receipt := StepReceipt{
			StepIndex:  i,
			StepID:     st.ID,
			App:        st.App,
			Verb:       st.Verb,
			Input:      stepInput,
			Inputs:     stepInputs,
			Output:     res.Output,
			Args:       boundArgs,
			Committed:  stepCommitted,
			Result:     res.Result,
			Provenance: res.Provenance,
		}

		if err != nil {
			state := classifyErrorState(err, "")
			receipt.OK = false
			receipt.State = state
			receipt.Error = err.Error()
			out.Steps = append(out.Steps, receipt)
			out.State = state
			out.Committed = committed
			out.Error = err.Error()
			return out, err
		}
		if !res.OK {
			ie := &invoke.Error{Verb: st.Verb, Msg: res.Error, Detail: res.Detail}
			state := classifyErrorState(ie, res.Error)
			receipt.OK = false
			receipt.State = state
			receipt.Error = ie.Error()
			out.Steps = append(out.Steps, receipt)
			out.State = state
			out.Committed = committed
			out.Error = ie.Error()
			return out, ie
		}

		receipt.OK = true
		if stepCommitted == "external" {
			receipt.State = StateCommittedExternal
		} else {
			receipt.State = StateCompleted
		}
		out.Steps = append(out.Steps, receipt)
		out.CompletedSteps++
		if res.Output != "" {
			prevOutput = res.Output
		}
	}

	out.OK = true
	out.Output = prevOutput
	out.Committed = committed
	if committed == "external" {
		out.State = StateCommittedExternal
	} else {
		out.State = StateCompleted
	}
	return out, nil
}

// DefaultStepOutput derives a deterministic output path next to input for a step.
func DefaultStepOutput(stepIndex int, step Step, input string, args map[string]any) string {
	if input == "" {
		return ""
	}
	ext := filepath.Ext(input)
	if f, ok := args["format"].(string); ok && f != "" {
		ext = "." + strings.TrimPrefix(f, ".")
	}
	base := strings.TrimSuffix(input, filepath.Ext(input))
	verbBase, _, _ := strings.Cut(step.Verb, "@")
	return fmt.Sprintf("%s.step%d.%s%s", base, stepIndex+1, verbBase, ext)
}

func bindString(raw, primaryInput, prevOutput string, params map[string]any) (string, error) {
	if raw == "" {
		return "", nil
	}
	v, err := bindValue(raw, primaryInput, prevOutput, params)
	if err != nil {
		return "", err
	}
	if v == nil {
		return "", nil
	}
	s, ok := v.(string)
	if !ok {
		return "", fmt.Errorf("binding %q resolved to %T, want string", raw, v)
	}
	return s, nil
}

func bindValue(raw any, primaryInput, prevOutput string, params map[string]any) (any, error) {
	s, ok := raw.(string)
	if !ok || !strings.HasPrefix(s, "$") {
		return raw, nil
	}
	switch s {
	case "$input":
		if primaryInput == "" {
			return nil, errors.New("$input requires an input path")
		}
		return primaryInput, nil
	case "$prev":
		if prevOutput == "" {
			return nil, errors.New("$prev has no output from previous step")
		}
		return prevOutput, nil
	}
	if name, ok := strings.CutPrefix(s, "$param."); ok {
		v, exists := params[name]
		if !exists {
			// Optional parameter without default -> omit from args.
			return nil, nil
		}
		return v, nil
	}
	return nil, fmt.Errorf("unsupported binding %q", s)
}

func classifyErrorState(err error, errCode string) string {
	if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
		return StateCancelled
	}
	msg := errCode
	var ie *invoke.Error
	if msg == "" && errors.As(err, &ie) {
		msg = ie.Msg
	}
	switch {
	case strings.HasPrefix(msg, "approval_denied"), strings.HasPrefix(msg, "approval_timeout"):
		return StateDenied
	case strings.HasPrefix(msg, "cancelled"):
		return StateCancelled
	default:
		return StateFailed
	}
}

func mergeCommitted(cur, next string) string {
	rank := func(c string) int {
		switch c {
		case "external":
			return 2
		case "local":
			return 1
		default:
			return 0
		}
	}
	if rank(next) > rank(cur) {
		return next
	}
	return cur
}

func committedFromProv(raw json.RawMessage) string {
	if len(raw) == 0 {
		return ""
	}
	var p struct {
		Committed string `json:"committed"`
	}
	if json.Unmarshal(raw, &p) == nil {
		return p.Committed
	}
	return ""
}
