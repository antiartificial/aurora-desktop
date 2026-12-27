package invoke

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"sync"
	"time"

	"github.com/antiartificial/aurora/controller/internal/prov"
)

// CancelRequest is the registry.cancel@v1 payload.
type CancelRequest struct {
	RequestID string `json:"request_id"`
}

// CancelResult is the registry.cancel@v1 reply.
type CancelResult struct {
	OK              bool   `json:"ok"`
	RequestID       string `json:"request_id"`
	App             string `json:"app"`
	Verb            string `json:"verb"`
	Domain          string `json:"domain,omitempty"`
	Effect          string `json:"effect"`
	State           string `json:"state"`
	ElapsedMS       int64  `json:"elapsed_ms"`
	Clean           bool   `json:"clean"`
	CancelSemantics string `json:"cancel_semantics"`
	Committed       string `json:"committed,omitempty"`
	Note            string `json:"note"`
}

type activeInvoke struct {
	requestID   string
	cancel      context.CancelFunc
	domain      string
	app         string
	verb        string
	effect      string
	outputPath  string
	outputIsDir bool
	startedAt   time.Time
	done        chan struct{}

	mu        sync.Mutex
	cancelled bool
	finished  bool
	cancelRes *CancelResult
}

func (a *activeInvoke) requestCancel() (alreadyFinished bool) {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.finished {
		return true
	}
	a.cancelled = true
	return false
}

// finishOrCancel atomically commits either normal completion or cancellation.
// Returns true when Cancel won the race before normal completion.
func (a *activeInvoke) finishOrCancel() (wasCancelled bool) {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.cancelled {
		return true
	}
	a.finished = true
	return false
}

func (a *activeInvoke) setCancelResult(r *CancelResult) {
	a.mu.Lock()
	a.cancelRes = r
	a.mu.Unlock()
}

func (a *activeInvoke) getCancelResult() *CancelResult {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.cancelRes
}

func (iv *Invoker) registerActive(a *activeInvoke) {
	iv.activeMu.Lock()
	if iv.active == nil {
		iv.active = map[string]*activeInvoke{}
	}
	iv.active[a.requestID] = a
	iv.activeMu.Unlock()
}

func (iv *Invoker) unregisterActive(requestID string) {
	iv.activeMu.Lock()
	delete(iv.active, requestID)
	iv.activeMu.Unlock()
}

func (iv *Invoker) lookupActive(requestID string) *activeInvoke {
	iv.activeMu.Lock()
	defer iv.activeMu.Unlock()
	return iv.active[requestID]
}

func (iv *Invoker) publishInvokeStarted(a *activeInvoke, inputs []string) {
	if iv.Publish == nil {
		return
	}
	ev := prov.InvokeStartedEvent{
		RequestID: a.requestID,
		App:       a.app,
		Verb:      a.verb,
		Domain:    a.domain,
		Effect:    a.effect,
		Inputs:    inputs,
		State:     prov.StateRunning,
		TS:        iv.clock.Now().String(),
	}
	b, _ := json.Marshal(ev)
	if err := iv.Publish(prov.TopicInvokeStarted, b); err != nil {
		iv.logf("WARNING: could not publish %s: %v", prov.TopicInvokeStarted, err)
	}
}

func (iv *Invoker) finalizeCancelled(a *activeInvoke) *CancelResult {
	sem := prov.CancelSemantics(a.effect, a.outputIsDir)
	elapsed := time.Since(a.startedAt).Milliseconds()
	if elapsed < 0 {
		elapsed = 0
	}
	clean := false
	committed := ""
	note := ""
	switch sem {
	case "free":
		clean = true
		note = "read-only verb cancelled; nothing to undo"
	case "clean_discard":
		clean = true
		note = "cancelled cleanly; output file discarded"
		if a.outputPath != "" {
			if err := os.Remove(a.outputPath); err != nil && !errors.Is(err, os.ErrNotExist) {
				clean = false
				committed = "local"
				note = "cancelling is not undoing: failed to discard output file: " + err.Error()
			}
		}
	case "partial_dir":
		clean = false
		committed = "local"
		note = "cancelling is not undoing: files already written into the output directory remain"
	case "irreversible_local":
		clean = false
		committed = "local"
		note = "cancelling is not undoing: destructive changes already made cannot be undone"
	default: // irreversible_external
		clean = false
		committed = "external"
		note = "cancelling is not undoing: external effects already sent cannot be undone"
	}

	res := &CancelResult{
		OK:              true,
		RequestID:       a.requestID,
		App:             a.app,
		Verb:            a.verb,
		Domain:          a.domain,
		Effect:          a.effect,
		State:           prov.StateCancelled,
		ElapsedMS:       elapsed,
		Clean:           clean,
		CancelSemantics: sem,
		Committed:       committed,
		Note:            note,
	}
	a.setCancelResult(res)

	if iv.Publish != nil {
		ev := prov.InvokeCancelledEvent{
			RequestID:       res.RequestID,
			App:             res.App,
			Verb:            res.Verb,
			Domain:          res.Domain,
			Effect:          res.Effect,
			State:           res.State,
			ElapsedMS:       res.ElapsedMS,
			Clean:           res.Clean,
			CancelSemantics: res.CancelSemantics,
			Committed:       res.Committed,
			Note:            res.Note,
			TS:              iv.clock.Now().String(),
		}
		b, _ := json.Marshal(ev)
		if err := iv.Publish(prov.TopicInvokeCancelled, b); err != nil {
			iv.logf("WARNING: could not publish %s: %v", prov.TopicInvokeCancelled, err)
		}
	}
	return res
}

// Cancel stops a running invoke identified by requestID. It cancels the invoke's
// context, terminates its domain cgroup when supported, waits for cleanup to
// complete (discarding a single-file write output or honestly reporting partial
// / irreversible state), emits invoke.cancelled, and returns CancelResult.
func (iv *Invoker) Cancel(ctx context.Context, requestID string) (*CancelResult, *Error) {
	if requestID == "" {
		return nil, fail("bad_request", "cancel requires a request_id", "")
	}
	ai := iv.lookupActive(requestID)
	if ai == nil {
		return nil, fail("not_running", "no running invoke with request_id %q", "", requestID)
	}
	if ai.requestCancel() {
		return nil, fail("not_running", "invoke %q has already completed", "", requestID)
	}
	ai.cancel()
	if ai.domain != "" {
		if terminator, ok := iv.Runner.(interface{ Terminate(string) error }); ok {
			if err := terminator.Terminate(ai.domain); err != nil {
				iv.logf("WARNING: terminating domain %s for cancel %s failed: %v", ai.domain, requestID, err)
			}
		}
	}
	wait := time.NewTimer(5 * time.Second)
	defer wait.Stop()
	select {
	case <-ai.done:
		if res := ai.getCancelResult(); res != nil {
			return res, nil
		}
		return nil, fail("not_running", "invoke %q ended before cancellation completed", "", requestID)
	case <-ctx.Done():
		return nil, fail("cancel_timeout", "timed out waiting for invoke %q to stop", ctx.Err().Error(), requestID)
	case <-wait.C:
		return nil, fail("cancel_timeout", "invoke %q did not stop within 5s", "", requestID)
	}
}
