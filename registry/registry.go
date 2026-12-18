// Package registry is the client library for the registry protocol over the
// bus: registry.apps@v1, registry.verbs@v1, registry.describe@v1,
// registry.invoke@v1 and the approval.requested/approval.decide@v1 pair, as
// one lazily-dialed Backend.
//
// It is the bus-backed implementation of contracts/invoke's Backend and
// Approver ports, and it is where EVERY caller that wants the real system
// gets one: the desktop shell and the agent gateway both dial here, so
// neither has to reimplement the protocol and the gateway does not have to
// import the shell to borrow it.
//
// The registry is an application protocol that happens to run on the bus, not
// a part of the bus: bus/* is generic transport and knows nothing of verbs or
// approvals. That is why this is its own module rather than bus/registry.
//
// Nothing here is presentation. A caller that wants more than the registry
// from the same connection (the shell asks indexd, app a11y servers and the
// bus log) embeds a Backend and adds its own methods on Client().
package registry

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/antiartificial/aurora/bus/client"
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/contracts/invoke"
)

// DefaultSocket mirrors busd's own default.
func DefaultSocket() string {
	if s := os.Getenv("AURORA_BUS_SOCK"); s != "" {
		return s
	}
	rt := os.Getenv("XDG_RUNTIME_DIR")
	if rt == "" {
		rt = filepath.Join(os.TempDir(), fmt.Sprintf("aurora-%d", os.Getuid()))
	}
	return filepath.Join(rt, "aurora", "bus.sock")
}

type Backend struct {
	socket  string
	timeout time.Duration
	mu      sync.Mutex
	c       *client.Client
}

// New returns a Backend that talks to busd. It connects lazily, on the first
// call, so `aurora -h` and argument errors never need a bus.
func New(socket string, timeout time.Duration) *Backend {
	return &Backend{socket: socket, timeout: timeout}
}

// DialBackend is New as the invoke.Backend port, for a caller that wants
// nothing but the four registry verbs.
func DialBackend(socket string, timeout time.Duration) invoke.Backend {
	return New(socket, timeout)
}

// Timeout is the per-call timeout this Backend was dialed with. A caller that
// adds its own verbs on Client() bounds them with the same budget.
func (b *Backend) Timeout() time.Duration { return b.timeout }

// Client returns the bus connection, dialing it on first use. It is here for
// a caller that speaks to OTHER services over the same connection; the
// registry protocol itself is the methods below.
func (b *Backend) Client() (*client.Client, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.c != nil {
		return b.c, nil
	}
	c, err := client.Dial(b.socket)
	if err != nil {
		return nil, fmt.Errorf("%w (socket %s)", invoke.ErrBusDown, b.socket)
	}
	b.c = c
	return c, nil
}

func (b *Backend) Close() error {
	if b.c != nil {
		return b.c.Close()
	}
	return nil
}

// Call sends one request to the registry service and decodes the reply. It is
// exported for the registry verbs this package does not model as a method
// (registry.plumb@v1, whose types live in contracts/plumb): they get the same
// error mapping without this module depending on their contract.
func (b *Backend) Call(ctx context.Context, verb string, req, resp any) error {
	return b.callWithin(ctx, b.timeout, verb, req, resp)
}

// approvalGrace is added to the call timeout for an invoke that may wait on an
// approval (the controller's own default wait is 60s).
const approvalGrace = 75 * time.Second

func (b *Backend) callWithin(ctx context.Context, timeout time.Duration, verb string, req, resp any) error {
	c, err := b.Client()
	if err != nil {
		return err
	}
	payload, err := json.Marshal(req)
	if err != nil {
		return err
	}
	ctx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()
	r, err := c.Call(ctx, proto.Envelope{To: "registry", Verb: verb, Payload: payload})
	if err != nil {
		var re *client.RemoteError
		errors.As(err, &re)
		if re != nil && re.Code == "no_such_service" {
			return invoke.ErrRegistryAbsent
		}
		if re != nil {
			// The registry answers failures as an error envelope whose payload
			// also carries {"error","detail"}; the client drops those fields.
			var body struct{ Error, Detail string }
			_ = json.Unmarshal(r.Payload, &body)
			if body.Error == "" {
				body.Error = re.Message
			}
			return &invoke.Error{Verb: verb, Msg: re.Code + ": " + body.Error, Detail: body.Detail}
		}
		if errors.Is(err, client.ErrClosed) {
			return fmt.Errorf("%w (connection closed)", invoke.ErrBusDown)
		}
		return fmt.Errorf("%s: %w", verb, err)
	}
	if err := json.Unmarshal(r.Payload, resp); err != nil {
		return fmt.Errorf("%s: malformed reply: %w", verb, err)
	}
	return nil
}

func (b *Backend) Apps(ctx context.Context) ([]invoke.App, error) {
	var out struct {
		Apps []invoke.App `json:"apps"`
	}
	err := b.Call(ctx, "registry.apps@v1", struct{}{}, &out)
	return out.Apps, err
}

func (b *Backend) Verbs(ctx context.Context, accepts string) ([]invoke.Verb, error) {
	req := map[string]string{}
	if accepts != "" {
		req["accepts"] = accepts
	}
	var out struct {
		Verbs []invoke.Verb `json:"verbs"`
	}
	err := b.Call(ctx, "registry.verbs@v1", req, &out)
	return out.Verbs, err
}

func (b *Backend) Describe(ctx context.Context, app, verb string) (invoke.Description, error) {
	var d invoke.Description
	err := b.Call(ctx, "registry.describe@v1", map[string]string{"app": app, "verb": verb}, &d)
	return d, err
}

func (b *Backend) Invoke(ctx context.Context, r invoke.Request) (invoke.Result, error) {
	var out invoke.Result
	timeout := b.timeout
	if r.MayBlock {
		timeout += approvalGrace
	}
	err := b.callWithin(ctx, timeout, "registry.invoke@v1", r, &out)
	return out, err
}

func (b *Backend) Watch(ctx context.Context, fn func(invoke.ProvEvent)) error {
	c, err := b.Client()
	if err != nil {
		return err
	}
	sctx, cancel := context.WithTimeout(ctx, b.timeout)
	err = c.Subscribe(sctx, "provenance.created")
	cancel()
	if err != nil {
		return fmt.Errorf("subscribe provenance.created: %w", err)
	}
	for {
		select {
		case <-ctx.Done():
			return nil
		case e, ok := <-c.Events():
			if !ok {
				return fmt.Errorf("%w (connection closed)", invoke.ErrBusDown)
			}
			fn(parseProv(e))
		}
	}
}

// parseProv reads a provenance.created payload. The registry protocol does
// not pin its shape, so this accepts: app, verb, inputs (array) or
// input (string), and output or file (the controller uses file), and a time under time/ts/created (RFC3339). The envelope's
// hybrid-clock timestamp is the fallback for the time.
func parseProv(e proto.Envelope) invoke.ProvEvent {
	var p struct {
		App    string   `json:"app"`
		Verb   string   `json:"verb"`
		Output string   `json:"output"`
		File   string   `json:"file"` // controller's provenance record names the output "file"
		Inputs []string `json:"inputs"`
		Input  string   `json:"input"`
		Time   string   `json:"time"`
		TS     string   `json:"ts"`
		At     string   `json:"created"`
	}
	_ = json.Unmarshal(e.Payload, &p)
	ev := invoke.ProvEvent{App: p.App, Verb: p.Verb, Output: p.Output, Inputs: p.Inputs}
	if ev.Output == "" {
		ev.Output = p.File
	}
	if len(ev.Inputs) == 0 && p.Input != "" {
		ev.Inputs = []string{p.Input}
	}
	for _, t := range []string{p.Time, p.TS, p.At, e.TS} {
		if t != "" {
			ev.Time = normTime(t)
			break
		}
	}
	return ev
}

// normTime turns a bus hybrid-clock stamp (19-digit wall ns, "-", counter)
// into RFC3339; anything else (already RFC3339, say) passes through.
func normTime(t string) string {
	if len(t) >= 19 {
		if ns, err := strconv.ParseInt(t[:19], 10, 64); err == nil {
			return time.Unix(0, ns).Format(time.RFC3339Nano)
		}
	}
	return t
}

func (b *Backend) Decide(ctx context.Context, id, decision string) error {
	var out json.RawMessage
	return b.Call(ctx, "approval.decide@v1", map[string]string{"request_id": id, "decision": decision}, &out)
}

// WatchApprovals uses its own connection: the main one's event channel
// belongs to Watch, and a prompt must not steal provenance events. Requests
// published by a domain are ignored; only the controller (a session-socket
// process) is a legitimate source. The bus does not stop a same-user process
// from publishing the topic, so a prompt is only as trustworthy as that.
func (b *Backend) WatchApprovals(ctx context.Context) (<-chan invoke.ApprovalRequest, error) {
	c, err := client.Dial(b.socket)
	if err != nil {
		return nil, fmt.Errorf("%w (socket %s)", invoke.ErrBusDown, b.socket)
	}
	sctx, cancel := context.WithTimeout(ctx, b.timeout)
	err = c.Subscribe(sctx, "approval.requested")
	cancel()
	if err != nil {
		c.Close()
		return nil, fmt.Errorf("subscribe approval.requested: %w", err)
	}
	out := make(chan invoke.ApprovalRequest, 16)
	go func() {
		defer close(out)
		defer c.Close()
		for {
			select {
			case <-ctx.Done():
				return
			case e, ok := <-c.Events():
				if !ok {
					return
				}
				if strings.HasPrefix(e.From, "domain:") {
					continue
				}
				var r invoke.ApprovalRequest
				if json.Unmarshal(e.Payload, &r) == nil && r.RequestID != "" {
					select {
					case out <- r:
					case <-ctx.Done():
						return
					}
				}
			}
		}
	}()
	return out, nil
}
