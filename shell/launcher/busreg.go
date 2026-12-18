package launcher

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

type busBackend struct {
	socket  string
	timeout time.Duration
	mu      sync.Mutex
	c       *client.Client
}

// DialBackend returns a Backend that talks to busd. It connects lazily, on
// the first call, so `aurora -h` and argument errors never need a bus.
func DialBackend(socket string, timeout time.Duration) invoke.Backend {
	return &busBackend{socket: socket, timeout: timeout}
}

func (b *busBackend) conn() (*client.Client, error) {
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

func (b *busBackend) Close() error {
	if b.c != nil {
		return b.c.Close()
	}
	return nil
}

// call sends one request to the registry service and decodes the reply.
func (b *busBackend) call(ctx context.Context, verb string, req, resp any) error {
	return b.callWithin(ctx, b.timeout, verb, req, resp)
}

// approvalGrace is added to the call timeout for an invoke that may wait on an
// approval (the controller's own default wait is 60s).
const approvalGrace = 75 * time.Second

func (b *busBackend) callWithin(ctx context.Context, timeout time.Duration, verb string, req, resp any) error {
	c, err := b.conn()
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

func (b *busBackend) Apps(ctx context.Context) ([]invoke.App, error) {
	var out struct {
		Apps []invoke.App `json:"apps"`
	}
	err := b.call(ctx, "registry.apps@v1", struct{}{}, &out)
	return out.Apps, err
}

func (b *busBackend) Verbs(ctx context.Context, accepts string) ([]invoke.Verb, error) {
	req := map[string]string{}
	if accepts != "" {
		req["accepts"] = accepts
	}
	var out struct {
		Verbs []invoke.Verb `json:"verbs"`
	}
	err := b.call(ctx, "registry.verbs@v1", req, &out)
	return out.Verbs, err
}

func (b *busBackend) Describe(ctx context.Context, app, verb string) (invoke.Description, error) {
	var d invoke.Description
	err := b.call(ctx, "registry.describe@v1", map[string]string{"app": app, "verb": verb}, &d)
	return d, err
}

func (b *busBackend) Invoke(ctx context.Context, r invoke.Request) (invoke.Result, error) {
	var out invoke.Result
	timeout := b.timeout
	if r.MayBlock {
		timeout += approvalGrace
	}
	err := b.callWithin(ctx, timeout, "registry.invoke@v1", r, &out)
	return out, err
}

func (b *busBackend) Watch(ctx context.Context, fn func(invoke.ProvEvent)) error {
	c, err := b.conn()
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

func (b *busBackend) Decide(ctx context.Context, id, decision string) error {
	var out json.RawMessage
	return b.call(ctx, "approval.decide@v1", map[string]string{"request_id": id, "decision": decision}, &out)
}

// WatchApprovals uses its own connection: the main one's event channel
// belongs to Watch, and a prompt must not steal provenance events. Requests
// published by a domain are ignored; only the controller (a session-socket
// process) is a legitimate source. The bus does not stop a same-user process
// from publishing the topic, so a prompt is only as trustworthy as that.
func (b *busBackend) WatchApprovals(ctx context.Context) (<-chan ApprovalRequest, error) {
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
	out := make(chan ApprovalRequest, 16)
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
				var r ApprovalRequest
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
