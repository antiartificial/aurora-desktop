// Package invoke is the verb-invocation contract: the wire form of
// registry.apps@v1, registry.verbs@v1, registry.describe@v1 and
// registry.invoke@v1, plus the client port (Backend) those four verbs are
// reached through.
//
// It is what makes "an agent gets exactly the verbs a person gets" a fact
// rather than a hope: the desktop shell and the agent gateway speak these
// types, and the controller serves them. Nothing here is presentation. How a
// verb is printed, prompted for or drawn belongs to the caller.
//
// This package is a leaf: it imports nothing from aurora, so every client and
// the server can depend on it without depending on each other.
//
// # Two effect vocabularies
//
// Aurora has two effect axes and they are deliberately NOT the same set:
//
//   - The verb effect class, here: read, write, destructive, external. It
//     says what running a verb can do to the world, and the controller holds
//     destructive and external for a person's approval.
//   - The surface action effect, in contracts/surface: read, write, nominal.
//     It says what acting on an already-running window's published control
//     does to that window. surface.Validate rejects anything outside its
//     three, "destructive" included, and that rejection is the point.
//
// They share the names read and write and mean compatible things by them,
// but "nominal" has no verb counterpart and "destructive"/"external" have no
// surface counterpart. Merging the two sets would disarm the surface
// validator. Do not.
//
// Effect, below, is the one declaration of the four verb classes.
// contracts/manifest aliases it, so the manifest's typed spelling and this
// one are the same symbol rather than two that have to be kept in step.
// compositor/src/trusted/socket.rs carries the Rust spelling, guarded by
// TestRustMirrorAgrees.
package invoke

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
)

// Effect is a verb's effect class. It is declared here, not in
// contracts/manifest, because the registry answers with it and both the CLI
// and the agent gateway compare against it; the manifest is where an app's
// author WRITES one, which is a narrower job than owning the type.
type Effect string

// Effect classes. Destructive and external are the ones that need approval
// when they run on a grant their manifest did not declare: the controller
// blocks them until someone answers.
//
// These are deliberately UNTYPED constants. The wire structs carry effect as
// a plain string (it arrives as JSON), while manifests carry it as an Effect,
// and an untyped constant is usable as either without a conversion at every
// comparison.
const (
	EffectRead        = "read"
	EffectWrite       = "write"
	EffectDestructive = "destructive"
	EffectExternal    = "external"
)

// Gated reports whether an effect class is one the controller holds for a
// person's approval. An unrecognised class is gated: an unknown effect is not
// a safe one.
func Gated(effect string) bool {
	return effect != EffectRead && effect != EffectWrite
}

// App is one entry of registry.apps@v1.
type App struct {
	ID          string   `json:"id"`
	Name        string   `json:"name"`
	Version     string   `json:"version"`
	Verbs       []string `json:"verbs"`
	Windowed    bool     `json:"windowed,omitempty"`
	Exec        string   `json:"exec,omitempty"`
	ExecProblem string   `json:"exec_problem,omitempty"`
	// Category is presentation only; empty means no section.
	Category string `json:"category,omitempty"`
}

// Verb is one entry of registry.verbs@v1.
type Verb struct {
	Name        string   `json:"name"`
	App         string   `json:"app"`
	Effect      string   `json:"effect"`
	Cardinality string   `json:"cardinality,omitempty"`
	Accepts     []string `json:"accepts"`
	Summary     string   `json:"summary"`
	// Default and Group come from the manifest. Group is presentation only.
	Default bool   `json:"default,omitempty"`
	Group   string `json:"group,omitempty"`
}

// NeedsApproval reports whether the effect class is one the plan gates.
func (v Verb) NeedsApproval() bool { return Gated(v.Effect) }

// Description is the reply of registry.describe@v1. The protocol only says
// "input/output schema and effect class", so Input is read tolerantly: a map
// of argument name to either a type string ("int", "int?") or an object
// {"type","default","description"}.
type Description struct {
	App         string                     `json:"app"`
	Verb        string                     `json:"verb"`
	Effect      string                     `json:"effect"`
	Cardinality string                     `json:"cardinality,omitempty"`
	Summary     string                     `json:"summary"`
	Input       map[string]json.RawMessage `json:"input"`
	Output      map[string]json.RawMessage `json:"output"`
}

// Request is the request of registry.invoke@v1. It is the one Go shape of
// that message: clients build it and the controller decodes it, so a field
// cannot be added on one side alone.
//
// Args is raw on purpose. The controller validates each argument against the
// verb's declared schema and needs to tell an int from a float to do it,
// which decoding into any destroys. Clients that hold arguments as Go values
// convert with EncodeArgs.
type Request struct {
	App    string                     `json:"app"`
	Verb   string                     `json:"verb"`
	Input  string                     `json:"input"`
	Inputs []string                   `json:"inputs,omitempty"`
	Args   map[string]json.RawMessage `json:"args,omitempty"`
	Output string                     `json:"output,omitempty"`
	// GatewayCallID correlates a gated agent call with its controller approval
	// event. It is informational and never participates in access decisions.
	GatewayCallID string `json:"gateway_call_id,omitempty"`
	// Tickets are powerbox grant tickets for the input(s) and output, carried
	// opaquely from the picker to the controller.
	Ticket       string   `json:"ticket,omitempty"`
	InputTickets []string `json:"input_tickets,omitempty"`
	OutputTicket string   `json:"output_ticket,omitempty"`
	// MayBlock is the one field that is not wire state: it tells a Backend
	// that this call can wait on an approval, so the transport may let it
	// outlast its usual timeout. It is tagged json:"-" and TestRequestWireFields
	// asserts it never reaches the wire.
	MayBlock bool `json:"-"`
}

// AllInputs normalizes Input and Inputs into a single ordered slice without
// breaking single-input callers. If both Input and Inputs are set and
// Inputs[0] == Input, Input is not duplicated.
func (r Request) AllInputs() []string {
	if len(r.Inputs) == 0 {
		if r.Input == "" {
			return nil
		}
		return []string{r.Input}
	}
	if r.Input != "" && r.Inputs[0] != r.Input {
		out := make([]string, 0, 1+len(r.Inputs))
		out = append(out, r.Input)
		out = append(out, r.Inputs...)
		return out
	}
	out := make([]string, len(r.Inputs))
	copy(out, r.Inputs)
	return out
}

// EncodeArgs converts arguments held as Go values into the raw form Request
// carries. A nil or empty map encodes to nil, so the field is omitted.
func EncodeArgs(args map[string]any) (map[string]json.RawMessage, error) {
	if len(args) == 0 {
		return nil, nil
	}
	out := make(map[string]json.RawMessage, len(args))
	for k, v := range args {
		b, err := json.Marshal(v)
		if err != nil {
			return nil, fmt.Errorf("argument %q: %w", k, err)
		}
		out[k] = b
	}
	return out, nil
}

// DecodeArgs is the reverse of EncodeArgs, for a client that wants plain Go
// values back out of a request it is about to display or audit.
func DecodeArgs(args map[string]json.RawMessage) (map[string]any, error) {
	if len(args) == 0 {
		return nil, nil
	}
	out := make(map[string]any, len(args))
	for k, raw := range args {
		var v any
		if err := json.Unmarshal(raw, &v); err != nil {
			return nil, fmt.Errorf("argument %q: %w", k, err)
		}
		out[k] = v
	}
	return out, nil
}

// Result is the reply of registry.invoke@v1 as a client reads it.
//
// Provenance, Grants and Approval stay raw: a client shows or forwards them,
// and reading them into types would make every client depend on the
// controller's provenance package. The controller's own reply type
// (controller/internal/invoke.Result) is the same message with those three
// fields typed; a conformance test there keeps the two field sets identical.
type Result struct {
	OK         bool            `json:"ok"`
	Output     string          `json:"output"`
	Result     json.RawMessage `json:"result,omitempty"` // read verbs: data instead of a file
	Isolated   *bool           `json:"isolated,omitempty"`
	Committed  string          `json:"committed,omitempty"` // "external", "local", or empty for read
	Provenance json.RawMessage `json:"provenance,omitempty"`
	Grants     json.RawMessage `json:"grants,omitempty"`
	Approval   json.RawMessage `json:"approval,omitempty"`
	Error      string          `json:"error,omitempty"`
	Detail     string          `json:"detail,omitempty"`
}

// ProvEvent is a provenance.created payload as a client reads it. The
// registry protocol does not pin the payload's shape, so the fields are the
// ones every producer agrees on; a Backend does the tolerant parsing.
type ProvEvent struct {
	Time   string
	App    string
	Verb   string
	Output string
	Inputs []string
}

// Backend is the client port for the four registry verbs: everything a
// caller needs from the system to list, describe and run verbs. Both the
// desktop shell and the agent gateway program against this and nothing else,
// which is what keeps "the agent gets exactly the verbs a person gets" true
// by construction rather than by review.
type Backend interface {
	Apps(ctx context.Context) ([]App, error)
	Verbs(ctx context.Context, accepts string) ([]Verb, error)
	Describe(ctx context.Context, app, verb string) (Description, error)
	Invoke(ctx context.Context, r Request) (Result, error)
	// Watch calls fn for each provenance.created event until ctx ends.
	Watch(ctx context.Context, fn func(ProvEvent)) error
	Close() error
}

// Sentinel errors a Backend returns. They are part of the port, not of any
// one caller's prose: a client has to be able to tell "the transport is not
// there" from "the call failed" before it can say anything useful about
// either. Turning one into an operator-facing sentence is the caller's job.
var (
	ErrBusDown        = errors.New("bus is not running")
	ErrRegistryAbsent = errors.New("registry service is not running")
)

// Error is a registry-reported failure (ok:false) as a client sees it: the
// verb that was called, the controller's message and its detail.
type Error struct{ Verb, Msg, Detail string }

func (e *Error) Error() string {
	s := fmt.Sprintf("%s failed: %s", e.Verb, e.Msg)
	if e.Detail != "" {
		s += " (" + e.Detail + ")"
	}
	return s
}
