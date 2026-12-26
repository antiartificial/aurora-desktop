package gateway

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"time"

	"github.com/antiartificial/aurora/bus/client"
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/surface"
	"github.com/antiartificial/aurora/registry"
)

// describeReply is registry.describe@v1 including the capability references
// contracts/invoke's Description drops.
type describeReply struct {
	invoke.Description
	Capabilities []string `json:"capabilities"`
}

// Controller is everything the gateway asks of the system: the registry's
// verb catalogue and registry.invoke@v1. There is deliberately no method that
// decides an approval. The gateway cannot approve anything because it has no
// way to ask for it.
type Controller interface {
	Verbs(ctx context.Context) ([]invoke.Verb, error)
	Describe(ctx context.Context, app, verb string) (describeReply, error)
	// Invoke is registry.invoke@v1. mayBlock allows it to wait on an approval.
	Invoke(ctx context.Context, r invoke.Request) (invoke.Result, error)
	// WatchApprovals delivers approval.requested events from the controller.
	WatchApprovals(ctx context.Context) (<-chan invoke.ApprovalRequest, error)
}

// SystemController is the optional read-only system query surface. Keeping it
// separate lets test and embedded controllers expose only the capabilities
// they actually implement.
type SystemController interface {
	SystemVerbs(ctx context.Context) ([]SystemVerb, error)
	CallSystem(ctx context.Context, verb string, args json.RawMessage) (json.RawMessage, error)
}

// SurfaceController is the optional session surface path. Surface tools are
// exposed only when the concrete controller can list and address publications.
type SurfaceController interface {
	Surfaces(ctx context.Context) ([]surface.Descriptor, error)
	Act(ctx context.Context, app, publisher, action, input, gatewayCallID string, wait time.Duration) (json.RawMessage, error)
}

// CapController is the optional live capability inspection surface. When wired
// on Gateway, the gateway refreshes its effective policy from busd's handle
// table on Tools() and Call() entry.
type CapController interface {
	InspectCaps(ctx context.Context) ([]CapHandle, error)
}

// UIController is the optional read-only accessibility tree surface (ADR 0017).
// Calls to ui.* services must be ephemeral so drawn window text never enters
// the bus log.
type UIController interface {
	CallUI(ctx context.Context, service, verb string, args map[string]any) (json.RawMessage, error)
}

type SystemVerb struct {
	Name           string `json:"name"`
	Effect         string `json:"effect"`
	Summary        string `json:"summary"`
	SessionOnly    bool   `json:"session_only"`
	ConfinedReason string `json:"confined_reason,omitempty"`
}

// Auditor publishes an event on the bus. busd stamps the sender.
type Auditor interface {
	Publish(topic string, payload []byte) error
}

// BusConn is the production Controller and Auditor: busd over its socket,
// reusing the registry client for everything it already does.
type BusConn struct {
	be      invoke.Backend
	apr     invoke.Approver
	c       *client.Client
	timeout time.Duration
}

// Dial connects to busd. timeout bounds each registry call except an invoke
// that may block on an approval, which the registry backend extends.
func Dial(socket string, timeout time.Duration) (*BusConn, error) {
	c, err := client.Dial(socket)
	if err != nil {
		return nil, fmt.Errorf("cannot reach busd at %s: %w", socket, err)
	}
	be := registry.DialBackend(socket, timeout)
	apr, ok := be.(invoke.Approver)
	if !ok {
		c.Close()
		return nil, errors.New("registry backend cannot watch approvals")
	}
	return &BusConn{be: be, apr: apr, c: c, timeout: timeout}, nil
}

func (b *BusConn) Close() error { b.be.Close(); return b.c.Close() }

func (b *BusConn) Verbs(ctx context.Context) ([]invoke.Verb, error) { return b.be.Verbs(ctx, "") }

func (b *BusConn) SystemVerbs(ctx context.Context) ([]SystemVerb, error) {
	var out struct {
		Verbs []SystemVerb `json:"verbs"`
	}
	ctx, cancel := context.WithTimeout(ctx, b.timeout)
	defer cancel()
	r, err := b.c.Call(ctx, proto.Envelope{To: "registry", Verb: "system.verbs@v1", Payload: []byte(`{}`)})
	if err != nil {
		return nil, err
	}
	if err := json.Unmarshal(r.Payload, &out); err != nil {
		return nil, err
	}
	return out.Verbs, nil
}

func (b *BusConn) CallSystem(ctx context.Context, verb string, args json.RawMessage) (json.RawMessage, error) {
	if len(args) == 0 {
		args = json.RawMessage(`{}`)
	}
	ctx, cancel := context.WithTimeout(ctx, b.timeout)
	defer cancel()
	r, err := b.c.Call(ctx, proto.Envelope{To: "registry", Verb: verb, Payload: args})
	if err != nil {
		return nil, err
	}
	return json.RawMessage(r.Payload), nil
}

func (b *BusConn) Describe(ctx context.Context, app, verb string) (describeReply, error) {
	var d describeReply
	payload, _ := json.Marshal(map[string]string{"app": app, "verb": verb})
	ctx, cancel := context.WithTimeout(ctx, b.timeout)
	defer cancel()
	r, err := b.c.Call(ctx, proto.Envelope{To: "registry", Verb: "registry.describe@v1", Payload: payload})
	if err != nil {
		return d, err
	}
	return d, json.Unmarshal(r.Payload, &d)
}

func (b *BusConn) Invoke(ctx context.Context, r invoke.Request) (invoke.Result, error) {
	return b.be.Invoke(ctx, r)
}

func (b *BusConn) Surfaces(ctx context.Context) ([]surface.Descriptor, error) {
	ctx, cancel := context.WithTimeout(ctx, b.timeout)
	defer cancel()
	r, err := b.c.Call(ctx, proto.Envelope{To: "registry", Verb: "surface.list@v1", Payload: []byte(`{}`)})
	if err != nil {
		return nil, err
	}
	var reply struct {
		Surfaces []surface.Descriptor `json:"surfaces"`
	}
	if err := json.Unmarshal(r.Payload, &reply); err != nil {
		return nil, fmt.Errorf("surface.list@v1 reply: %w", err)
	}
	return reply.Surfaces, nil
}

func (b *BusConn) Act(ctx context.Context, app, publisher, action, input, gatewayCallID string, wait time.Duration) (json.RawMessage, error) {
	payload, err := json.Marshal(map[string]string{
		"app": app, "publisher": publisher, "action": action, "input": input,
		"gateway_call_id": gatewayCallID,
	})
	if err != nil {
		return nil, err
	}
	if wait <= 0 || wait < b.timeout {
		wait = b.timeout
	}
	ctx, cancel := context.WithTimeout(ctx, wait)
	defer cancel()
	r, err := b.c.Call(ctx, proto.Envelope{To: "registry", Verb: "ui.act@v1", Payload: payload})
	if err != nil {
		var remote *client.RemoteError
		if errors.As(err, &remote) {
			return nil, &invoke.Error{Verb: "ui.act@v1", Msg: remote.Code, Detail: remote.Message}
		}
		return nil, err
	}
	return json.RawMessage(r.Payload), nil
}

func (b *BusConn) WatchApprovals(ctx context.Context) (<-chan invoke.ApprovalRequest, error) {
	return b.apr.WatchApprovals(ctx)
}

// InspectCaps queries bus.inspect@v1 for the daemon's live capability handle table.
func (b *BusConn) InspectCaps(ctx context.Context) ([]CapHandle, error) {
	ctx, cancel := context.WithTimeout(ctx, b.timeout)
	defer cancel()
	raw, err := b.c.Control(ctx, "bus.inspect@v1", nil)
	if err != nil {
		return nil, err
	}
	var reply struct {
		Handles []CapHandle `json:"handles"`
	}
	if err := json.Unmarshal(raw, &reply); err != nil {
		return nil, fmt.Errorf("bus.inspect@v1 reply: %w", err)
	}
	return reply.Handles, nil
}

// CallUI sends an ephemeral read-only request to an application's ui.* service.
func (b *BusConn) CallUI(ctx context.Context, service, verb string, args map[string]any) (json.RawMessage, error) {
	if !validUIService(service) {
		return nil, fmt.Errorf("invalid ui service %q", service)
	}
	if !isAllowedUIVerb(verb) {
		return nil, fmt.Errorf("unsupported ui verb %q", verb)
	}
	if args == nil {
		args = map[string]any{}
	}
	payload, err := json.Marshal(args)
	if err != nil {
		return nil, err
	}
	ctx, cancel := context.WithTimeout(ctx, b.timeout)
	defer cancel()
	r, err := b.c.Call(ctx, proto.Envelope{
		To:        service,
		Verb:      verb,
		Payload:   payload,
		Ephemeral: true,
	})
	if err != nil {
		var remote *client.RemoteError
		if errors.As(err, &remote) {
			return nil, &invoke.Error{Verb: verb, Msg: remote.Code, Detail: remote.Message}
		}
		return nil, err
	}
	return json.RawMessage(r.Payload), nil
}

// Publish sends a logged (non-ephemeral) event.
func (b *BusConn) Publish(topic string, payload []byte) error {
	return b.c.Publish(topic, payload, proto.QoSUtility, false)
}
