// Package invoke runs a verb: validates the request, grants a domain exactly
// the requested input and output (classified ambient or gesture), runs the app, revokes, records provenance.
package invoke

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"

	"github.com/antiartificial/aurora/bus/hlc"
	contract "github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/manifest"
	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

// Result is the success reply at the controller's own fidelity: the same
// message as contracts/invoke.Result, with provenance, grants and approval as
// the types this package already has instead of raw JSON. A client cannot
// read it that way without importing the controller, which is why there are
// two. TestResultMatchesContract keeps their field sets identical.
//
// Provenance is nil for verbs that write no file.
type Result struct {
	OK       bool            `json:"ok"`
	Output   string          `json:"output,omitempty"`
	Result   json.RawMessage `json:"result,omitempty"`
	Isolated bool         `json:"isolated"`
	Committed string      `json:"committed,omitempty"`
	Grants   []prov.Grant `json:"grants"`
	// NeedsApproval is set when approval was required and given (the verb is
	// external/destructive and a grant was not ambient). Approval says how.
	NeedsApproval bool `json:"needs_approval,omitempty"`
	// Approval is set for external and destructive verbs only: whether it was
	// required, the route (interactive, auto-approve, ambient) and when.
	Approval *prov.Approval `json:"approval,omitempty"`
	// CapNote says why a grant has no handle, when that is so.
	CapNote    string       `json:"cap_note,omitempty"`
	Log        string       `json:"log,omitempty"` // tail of the app's stderr
	Provenance *prov.Record `json:"provenance,omitempty"`
}

// Error is the failure reply: {"ok":false,"error":...,"detail":...}.
type Error struct {
	Code   string `json:"code"`
	Msg    string `json:"error"`
	Detail string `json:"detail,omitempty"`
}

func (e *Error) Error() string { return e.Code + ": " + e.Msg }

func fail(code, msg, detail string, a ...any) *Error {
	return &Error{Code: code, Msg: fmt.Sprintf(msg, a...), Detail: detail}
}

// Invoker executes verbs.
type Invoker struct {
	Reg              *apps.Registry
	Runner           domain.Runner
	Publish          func(topic string, payload []byte) error
	Logf             func(format string, a ...any)
	RequireIsolation bool
	// NoGestureGrants refuses any grant not covered by the manifest.
	NoGestureGrants bool
	// RequirePowerbox refuses any grant that is neither ambient nor backed by
	// a valid powerbox ticket: bare gesture grants are rejected.
	RequirePowerbox bool
	// Approvals gates external/destructive verbs on non-ambient grants. nil
	// means no approval channel exists, and such verbs are refused.
	Approvals *Approver
	// Tickets verifies grant tickets; nil means every ticket is refused.
	Tickets *Tickets
	// Home expands "~/" in manifest paths (default: the user's home).
	Home    string
	Timeout time.Duration
	// SetProvenance writes the record onto the output file (default xattr).
	SetProvenance func(path string, r prov.Record) error
	// Bus, if set, gets each app domain registered when it is ensured so the
	// bus attributes the domain's connections to it; nil disables that.
	Bus DomainBus
	// Caps, if set, mints a daemon handle per grant and revokes it afterwards.
	Caps CapBus
	// Execs overrides executable lookup: app id to host path.
	Execs map[string]string
	// UnsandboxedWindows is the escape hatch for windowed apps: launch them as
	// plain host processes instead of in a domain. Off by default, set only by
	// an explicit flag, and announced on every launch (launch.go).
	UnsandboxedWindows bool
	// LaunchGrace is how long a launch waits to see the app stay up.
	LaunchGrace time.Duration

	// DropDeny lists paths a drop may never give away (the powerbox and approval keys), beyond /proc, /sys, /dev.
	DropDeny []string

	// Snapshotter backs snapshot transactions (ADR 0031). nil defaults to
	// domain.BtrfsSnapshotter{}, which refuses non-btrfs paths loudly.
	Snapshotter domain.Snapshotter

	launchOnce sync.Once
	dropOnce   sync.Once
	txOnce     sync.Once
	agentOnce  sync.Once
	taintOnce  sync.Once
	dstate     *dropState
	lstate     *launchState
	txMgr      *TxManager
	agentSt    *agentDomainState
	taintSt    *taintState
	// catalogMu serializes catalog replacement with operations that retain an app pointer. A
	// refresh can then decide whether a window is live without racing a just-starting launch.
	catalogMu sync.RWMutex

	clock      *hlc.Clock
	mu         sync.Mutex
	regMu      sync.Mutex
	registered map[string]string // domain name -> identity registered with the bus
	locks      map[string]*sync.Mutex

	activeMu sync.Mutex
	active   map[string]*activeInvoke
}

func (iv *Invoker) logf(f string, a ...any) {
	if iv.Logf != nil {
		iv.Logf(f, a...)
	}
}

func (iv *Invoker) nowTS() string {
	iv.mu.Lock()
	if iv.clock == nil {
		iv.clock = hlc.New()
	}
	clk := iv.clock
	iv.mu.Unlock()
	return clk.Now().String()
}

func (iv *Invoker) publishEvent(topic string, payload []byte) error {
	if iv.Publish != nil {
		return iv.Publish(topic, payload)
	}
	if iv.Caps != nil {
		return iv.Caps.Publish(topic, payload, nil)
	}
	return nil
}

// domainLock serialises invokes per domain (not per app id): invokes that
// share a domain share its grant list and its data/app image, so the lock key
// is the domain name itself and the invariant holds by construction.
func (iv *Invoker) domainLock(name string) *sync.Mutex {
	iv.mu.Lock()
	defer iv.mu.Unlock()
	if iv.locks == nil {
		iv.locks = map[string]*sync.Mutex{}
		iv.clock = hlc.New()
	}
	if iv.locks[name] == nil {
		iv.locks[name] = &sync.Mutex{}
	}
	return iv.locks[name]
}

var badName = regexp.MustCompile(`[^a-z0-9_-]`)
var gatewayCallIDPattern = regexp.MustCompile(`^[a-f0-9]{32}$`)

// DomainName maps an app id to a domain name (a-z 0-9 _ -, max 32): "app-",
// up to 11 characters of the sanitised id for readability, and always the
// first 64 bits of sha256 of the FULL id. The readable part is lossy ('.' and
// '-' both become '-'), the hash is what keeps distinct ids in distinct
// domains. Injective up to a 64-bit hash collision, which a 32-character
// name cannot do better than.
func DomainName(appID string) string {
	pre := badName.ReplaceAllString(strings.ToLower(appID), "-")
	if len(pre) > 11 {
		pre = strings.TrimRight(pre[:11], "-")
	}
	sum := sha256.Sum256([]byte(appID))
	return fmt.Sprintf("app-%s-%x", pre, sum[:8])
}

// Invoke runs one verb.
func (iv *Invoker) Invoke(ctx context.Context, req contract.Request) (*Result, *Error) {
	return iv.InvokeWithID(ctx, "", req)
}

// InvokeWithID runs one verb tagged with requestID for lifecycle events
// (invoke.started / invoke.cancelled) and cancellation (registry.cancel@v1).
// When requestID is empty, a fresh random id is minted.
func (iv *Invoker) InvokeWithID(ctx context.Context, requestID string, req contract.Request) (*Result, *Error) {
	iv.catalogMu.RLock()
	defer iv.catalogMu.RUnlock()
	return iv.invokeWithID(ctx, requestID, req)
}

// invoke is Invoke with the catalog read gate already held. Compound operations such as an
// approved dropped-file preview use it so the manifest checked before prompting remains the one
// used when the decoder runs.
func (iv *Invoker) invoke(ctx context.Context, req contract.Request) (*Result, *Error) {
	return iv.invokeWithID(ctx, "", req)
}

func (iv *Invoker) invokeWithID(ctx context.Context, requestID string, req contract.Request) (*Result, *Error) {
	if req.GatewayCallID != "" && !gatewayCallIDPattern.MatchString(req.GatewayCallID) {
		return nil, fail("bad_request", "gateway_call_id must be a 32-character lowercase hexadecimal id", "")
	}
	app, ok := iv.Reg.App(req.App)
	if !ok {
		return nil, fail("no_such_app", "no such app: %q", "", req.App)
	}
	verb, ok := app.Verb(req.Verb)
	if !ok {
		return nil, fail("no_such_verb", "app %s has no verb %q", "", req.App, req.Verb)
	}
	if verb.RequireIsolation {
		if err := iv.Runner.Available(); err != nil {
			return nil, fail("isolation_unavailable", "%s requires domain isolation", err.Error(), req.Verb)
		}
	}
	writes := verb.Effect != manifest.EffectRead
	succeeded := false
	inputs, output, outputIsDir, e := checkPaths(req, verb, writes)
	if e != nil {
		return nil, e
	}
	// Sound union taint collection and fail-closed barrier before external verbs (ADR 0031).
	propagatedTaint, e := iv.enforceAndCollectTaint(req.Verb, verb.Effect, inputs)
	if e != nil {
		return nil, e
	}
	if len(verb.Accepts) > 0 {
		for _, in := range inputs {
			if t := sniffMIME(in); t != "" && !acceptsMIME(verb.Accepts, t) {
				return nil, fail("unsupported_type", "%s does not accept %s", fmt.Sprintf("input %s; accepts %v", in, verb.Accepts), req.Verb, t)
			}
		}
	}
	if err := checkArgs(verb.Input, req.Args); err != nil {
		return nil, fail("bad_args", "invalid arguments for %s", err.Error(), req.Verb)
	}
	exe, err := iv.findExe(app)
	if err != nil {
		return nil, fail("not_implemented", "app %s has no runnable implementation", err.Error(), app.ID())
	}
	args := req.Args
	if args == nil {
		args = map[string]json.RawMessage{}
	}
	argsJSON, _ := json.Marshal(args)
	argv := []string{"--verb", req.Verb}
	firstInput := ""
	if len(inputs) > 0 {
		firstInput = inputs[0]
	}
	var stdinInputs []string
	if len(inputs) > 1 || verb.Cardinality == manifest.CardinalityMany {
		stdinInputs = inputs
	}
	stdin, _ := json.Marshal(struct {
		Input  string                     `json:"input,omitempty"`
		Inputs []string                   `json:"inputs,omitempty"`
		Output string                     `json:"output,omitempty"`
		Args   map[string]json.RawMessage `json:"args"`
	}{firstInput, stdinInputs, output, args})

	grants := iv.planGrants(app.Manifest, verb, inputs, output)
	redeem, e := iv.checkTickets(req, app.ID(), grants)
	if e != nil {
		return nil, e
	}
	if g, ok := firstGesture(grants); ok && iv.NoGestureGrants {
		return nil, fail("gesture_grant_refused", "%s would need a grant outside its manifest's declared capabilities", fmt.Sprintf("%s (%s) is not covered by any capabilities.paths of %s; --no-gesture-grants is set", g.Path, g.Mode, app.ID()), req.Verb)
	}

	if iv.RequirePowerbox {
		for _, g := range grants {
			if g.Source == prov.SourceGesture {
				return nil, fail("powerbox_required", "%s needs a grant that was neither declared by its manifest nor picked in the powerbox", fmt.Sprintf("%s (%s) is a bare gesture grant; --require-powerbox is set", g.Path, g.Mode), req.Verb)
			}
		}
	}
	// Blocks until a human (or --auto-approve) allows it; before any domain
	// lock, output file, ticket spend or grant, so a denial leaves nothing.
	approval, e := iv.approve(ctx, app, verb, req.Verb, argsJSON, grants, req.GatewayCallID)
	if e != nil {
		return nil, e
	}
	if e := redeem(); e != nil {
		return nil, e
	}

	dname := DomainName(app.ID())
	l := iv.domainLock(dname)
	l.Lock()
	defer l.Unlock()

	var active *activeInvoke
	defer func() {
		if active != nil {
			iv.unregisterActive(active.requestID)
			close(active.done)
		}
	}()

	runCtx, runCancel := context.WithCancel(ctx)
	defer runCancel()
	if iv.Timeout > 0 {
		var timeoutCancel context.CancelFunc
		runCtx, timeoutCancel = context.WithTimeout(runCtx, iv.Timeout)
		defer timeoutCancel()
	}

	if e := iv.bindUIGrants(app, grants); e != nil {
		return nil, e
	}
	cs := iv.mintCaps(grants)
	defer cs.release(iv.logf)

	if writes && !outputIsDir {
		created, e := prepareOutput(output)
		if e != nil {
			return nil, e
		}
		if created {
			defer func() {
				if !succeeded {
					os.Remove(output)
				}
			}()
		}
	}

	if requestID == "" {
		requestID = newID()
	}
	runDomain := ""
	if iv.Runner.Available() == nil {
		runDomain = dname
	}
	active = &activeInvoke{
		requestID:   requestID,
		cancel:      runCancel,
		domain:      runDomain,
		app:         app.ID(),
		verb:        req.Verb,
		effect:      string(verb.Effect),
		outputPath:  output,
		outputIsDir: outputIsDir,
		startedAt:   time.Now(),
		done:        make(chan struct{}),
	}
	iv.registerActive(active)
	iv.publishInvokeStarted(active, inputs)

	var ident domIdent
	res, isolated, e := iv.execute(runCtx, app, exe, argv, stdin, grants, &ident,
		iv.RequireIsolation || verb.RequireIsolation)
	if active.finishOrCancel() {
		cres := iv.finalizeCancelled(active)
		return nil, fail("cancelled", "%s was cancelled", cres.Note, req.Verb)
	}
	if e != nil {
		return nil, e
	}
	if res.Exit != 0 {
		return nil, fail("app_failed", "%s exited with status %d", tail(res.Stderr), req.Verb, res.Exit)
	}
	var reported json.RawMessage
	if rep, big := prov.ReportedFrom(bytes.TrimSpace(res.Stdout)); big {
		iv.logf("WARNING: %s reported more than %d bytes; not recorded in provenance", app.ID(), prov.MaxReported)
	} else {
		reported = rep
	}
	committed := prov.CommittedForEffect(string(verb.Effect))
	out := &Result{OK: true, Isolated: isolated, Committed: committed, Grants: grants, CapNote: cs.note, NeedsApproval: approval != nil && approval.Required, Approval: approval, Log: tail(res.Stderr)}
	if t := bytes.TrimSpace(res.Stdout); len(t) > 0 && json.Valid(t) {
		out.Result = json.RawMessage(t)
	}
	if !writes {
		return out, nil
	}
	if outputIsDir {
		if st, err := os.Lstat(output); err != nil || !st.IsDir() {
			return nil, fail("no_output", "%s finished but output directory %s is unusable", tail(res.Stderr), req.Verb, output)
		}
	} else {
		if st, err := os.Stat(output); err != nil || !st.Mode().IsRegular() || st.Size() == 0 {
			return nil, fail("no_output", "%s finished but wrote no file at %s", tail(res.Stderr), req.Verb, output)
		}
	}
	recInputs := inputs
	if len(recInputs) == 0 {
		recInputs = []string{""}
	}
	rec := prov.Record{File: output, App: app.ID(), Verb: req.Verb, Inputs: recInputs,
		Domain: ident.ID, DomainAttested: ident.Attested, Args: argsJSON, Isolated: isolated, Committed: committed, Grants: grants, Approval: approval, CapEpoch: cs.epoch, CapNote: cs.note, Reported: reported, Taint: propagatedTaint, TS: iv.nowTS()}
	set := iv.SetProvenance
	if set == nil {
		set = prov.Write
	}
	if err := set(output, rec); err != nil {
		iv.logf("WARNING: could not write provenance xattr on %s: %v (event still published)", output, err)
	}
	iv.recordOutputTaint(output, propagatedTaint)
	b, _ := json.Marshal(rec)
	if err := iv.publishRecord(cs, b); err != nil {
		iv.logf("WARNING: could not publish %s: %v", prov.Topic, err)
	}
	out.Output, out.Provenance = output, &rec
	succeeded = true
	return out, nil
}

// checkPaths canonicalises inputs and output and checks they are usable. The
// output is its resolved directory plus its base name; a base name that is
// itself a symlink is refused, so the granted path is the one the caller named
// and not wherever a link points. Batch verbs (cardinality = "many") may also
// target an existing real output directory.
func checkPaths(req contract.Request, verb manifest.Verb, writes bool) (inputs []string, output string, outputIsDir bool, e *Error) {
	rawInputs := req.AllInputs()
	if len(rawInputs) > 1 && verb.Cardinality != manifest.CardinalityMany {
		return nil, "", false, fail("too_many_inputs", "%s accepts at most one input (got %d)", fmt.Sprintf("verb %s has cardinality %q", req.Verb, verb.EffectiveCardinality()), req.Verb, len(rawInputs))
	}
	if len(rawInputs) == 0 && len(verb.Accepts) > 0 {
		return nil, "", false, fail("bad_request", "input must be an absolute path", "got ")
	}
	seen := make(map[string]bool, len(rawInputs))
	for _, rawIn := range rawInputs {
		if !filepath.IsAbs(rawIn) {
			return nil, "", false, fail("bad_request", "input must be an absolute path", "got "+rawIn)
		}
		p, err := filepath.EvalSymlinks(rawIn)
		if err != nil {
			return nil, "", false, fail("bad_input", "cannot read input", err.Error())
		}
		if st, err := os.Stat(p); err != nil || !st.Mode().IsRegular() {
			return nil, "", false, fail("bad_input", "input is not a regular file", p)
		}
		if seen[p] {
			return nil, "", false, fail("bad_request", "duplicate input path", p)
		}
		seen[p] = true
		inputs = append(inputs, p)
	}
	if !writes {
		if req.Output != "" {
			return nil, "", false, fail("bad_request", "%s is a read verb and takes no output", "", req.Verb)
		}
		return inputs, "", false, nil
	}
	if !filepath.IsAbs(req.Output) {
		return nil, "", false, fail("bad_request", "%s writes a file: output must be an absolute path", "got "+req.Output, req.Verb)
	}
	dir, err := filepath.EvalSymlinks(filepath.Dir(req.Output))
	if err != nil {
		return nil, "", false, fail("bad_output", "output directory unusable", err.Error())
	}
	if st, err := os.Stat(dir); err != nil || !st.IsDir() {
		return nil, "", false, fail("bad_output", "output directory is not a directory", dir)
	}
	output = filepath.Join(dir, filepath.Base(req.Output))
	if st, err := os.Lstat(output); err == nil {
		if st.IsDir() && verb.Cardinality == manifest.CardinalityMany {
			outputIsDir = true
		} else if !st.Mode().IsRegular() {
			return nil, "", false, fail("bad_output", "output exists and is not a regular file (symlinks are refused)", output)
		}
	}
	for _, in := range inputs {
		if output == in {
			return nil, "", false, fail("bad_request", "output must differ from input", "")
		}
	}
	return inputs, output, outputIsDir, nil
}

func tail(b []byte) string {
	s := strings.TrimSpace(string(b))
	if len(s) > 2000 {
		s = "..." + s[len(s)-2000:]
	}
	return s
}

// findExe locates an app's executable: an explicit override, else in the app
// directory `run`, `<last id segment>` or `bin/<last id segment>`.
func (iv *Invoker) findExe(app *apps.App) (string, error) {
	if p, ok := iv.Execs[app.ID()]; ok {
		p, err := filepath.Abs(p)
		if err != nil {
			return "", err
		}
		if st, err := os.Stat(p); err != nil || st.IsDir() {
			return "", fmt.Errorf("override executable %s is not a file", p)
		}
		return p, nil
	}
	seg := app.ID()[strings.LastIndex(app.ID(), ".")+1:]
	for _, rel := range []string{"run", seg, filepath.Join("bin", seg)} {
		p := filepath.Join(app.Dir, rel)
		if st, err := os.Stat(p); err == nil && st.Mode().IsRegular() && st.Mode().Perm()&0o100 != 0 {
			return p, nil
		}
	}
	return "", fmt.Errorf("no executable run, %s or bin/%s in %s (the app's code has not been built or installed)", seg, seg, app.Dir)
}
