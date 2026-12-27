package service

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/antiartificial/aurora/bus/client"
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/invoke"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

type cancelFakeRunner struct {
	*domain.Fake
	onRunCtx func(ctx context.Context, argv []string, stdin []byte) (domain.Result, error)
}

func (r *cancelFakeRunner) Run(ctx context.Context, name string, argv []string, stdin []byte) (domain.Result, error) {
	if r.onRunCtx != nil {
		return r.onRunCtx(ctx, argv, stdin)
	}
	return r.Fake.Run(ctx, name, argv, stdin)
}

func TestCancelSessionOnlyRefusesDomainCaller(t *testing.T) {
	reg, skipped := apps.Load("../../testdata/apps")
	if len(skipped) != 0 {
		t.Fatalf("skipped %v", skipped)
	}
	svc := &Service{
		Reg: reg,
		Inv: &invoke.Invoker{Reg: reg, Runner: &domain.Fake{}},
	}
	_, e := svc.dispatch(proto.Envelope{
		From:    "domain:app-org-aurora-demo-12345678:aabbccdd",
		Verb:    "registry.cancel@v1",
		Payload: json.RawMessage(`{"request_id":"req-1"}`),
	})
	if e == nil || e.Code != "not_permitted" {
		t.Fatalf("expected not_permitted for domain caller, got %+v", e)
	}
}

func TestCancelNotRunningReturnsError(t *testing.T) {
	e := start(t, &domain.Fake{}, "../../testdata/apps")
	_, err := e.call(t, "registry.cancel@v1", map[string]any{"request_id": "does-not-exist"})
	var re *client.RemoteError
	if !errors.As(err, &re) || re.Code != "not_running" {
		t.Fatalf("want not_running RemoteError, got %v", err)
	}
}

func TestCancelRunningInvokeOverBus(t *testing.T) {
	fk := &domain.Fake{}
	runner := &cancelFakeRunner{
		Fake: fk,
		onRunCtx: func(ctx context.Context, _ []string, stdin []byte) (domain.Result, error) {
			var rq struct{ Output string }
			json.Unmarshal(stdin, &rq)
			if rq.Output != "" {
				os.WriteFile(rq.Output, []byte("partial"), 0o644)
			}
			<-ctx.Done()
			return domain.Result{}, ctx.Err()
		},
	}
	e := start(t, runner, "../../testdata/apps")

	sub := e.dial()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if err := sub.Subscribe(ctx, prov.TopicInvokeStarted); err != nil {
		t.Fatal(err)
	}
	if err := sub.Subscribe(ctx, prov.TopicInvokeCancelled); err != nil {
		t.Fatal(err)
	}

	in := filepath.Join(e.dir, "in.png")
	out := filepath.Join(e.dir, "out.png")
	os.WriteFile(in, png, 0o644)

	invCaller := e.dial()
	invDone := make(chan error, 1)
	go func() {
		payload, _ := json.Marshal(map[string]any{
			"app": "org.aurora.demo", "verb": "copy@v1", "input": in, "output": out,
		})
		_, err := invCaller.Call(ctx, proto.Envelope{To: "registry", Verb: "registry.invoke@v1", Payload: payload})
		invDone <- err
	}()

	var started prov.InvokeStartedEvent
	select {
	case ev := <-sub.Events():
		if ev.Topic != prov.TopicInvokeStarted {
			t.Fatalf("expected %s, got %s", prov.TopicInvokeStarted, ev.Topic)
		}
		if err := json.Unmarshal(ev.Payload, &started); err != nil {
			t.Fatal(err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for invoke.started")
	}
	if started.RequestID == "" || started.App != "org.aurora.demo" || started.Verb != "copy@v1" {
		t.Fatalf("unexpected started event: %+v", started)
	}

	raw, err := e.call(t, "registry.cancel@v1", map[string]any{"request_id": started.RequestID})
	if err != nil {
		t.Fatalf("registry.cancel@v1 failed: %v", err)
	}
	var cres invoke.CancelResult
	if err := json.Unmarshal(raw, &cres); err != nil {
		t.Fatal(err)
	}
	if !cres.OK || !cres.Clean || cres.CancelSemantics != "clean_discard" || cres.State != prov.StateCancelled || cres.RequestID != started.RequestID {
		t.Fatalf("unexpected CancelResult: %+v", cres)
	}
	if _, statErr := os.Stat(out); !os.IsNotExist(statErr) {
		t.Fatalf("expected output file to be cleanly discarded, stat err=%v", statErr)
	}

	select {
	case ev := <-sub.Events():
		if ev.Topic != prov.TopicInvokeCancelled {
			t.Fatalf("expected %s, got %s", prov.TopicInvokeCancelled, ev.Topic)
		}
		var cev prov.InvokeCancelledEvent
		if err := json.Unmarshal(ev.Payload, &cev); err != nil {
			t.Fatal(err)
		}
		if cev.RequestID != started.RequestID || !cev.Clean || cev.CancelSemantics != "clean_discard" {
			t.Fatalf("unexpected cancelled event: %+v", cev)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for invoke.cancelled")
	}

	var re *client.RemoteError
	if err := <-invDone; !errors.As(err, &re) || re.Code != "cancelled" {
		t.Fatalf("expected invoke to fail with cancelled, got %v", err)
	}
}
