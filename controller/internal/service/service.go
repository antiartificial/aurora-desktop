// Package service serves the registry.* verbs on the bus.
package service

import (
	"context"
	"encoding/json"
	"fmt"
	"sync"

	"github.com/antiartificial/aurora/bus/client"
	"github.com/antiartificial/aurora/bus/proto"
	contract "github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/manifest"
	"github.com/antiartificial/aurora/contracts/plumb"
	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/invoke"
	"github.com/antiartificial/aurora/controller/internal/prov"
	ctlsurface "github.com/antiartificial/aurora/controller/internal/surface"
	"github.com/antiartificial/aurora/controller/internal/sysaudio"
	"github.com/antiartificial/aurora/controller/internal/sysdisplay"
	"github.com/antiartificial/aurora/controller/internal/sysnet"
)

// Service answers registry requests.
type Service struct {
	refreshMu sync.Mutex
	Reg       *apps.Registry
	Inv       *invoke.Invoker
	// AppDirs is the controller-owned manifest search path. It is read only by the
	// session-only registry.refresh@v1 operation; applications cannot choose paths.
	AppDirs []string
	// Actions is the bus client used to send a published surface action to its
	// exact publisher window. It is nil in unit tests that exercise only the
	// manifest-backed invoke path.
	Actions ActionCaller
	// Rules is the plumb rule set for registry.plumb@v1; nil means the
	// embedded default.
	Rules *plumb.RuleSet
	// How the audio verbs run their tool. nil means really run it; the tests
	// replace it so the parsing can be checked without an audio server.
	Audio sysaudio.Runner
	// ThemeDir holds aurora-glass.toml, for system.pointer@v1 and
	// system.keyboard@v1. Empty means those verbs answer "unavailable" and name
	// the flag: it is NOT guessed, because the compositor's own default is the
	// repo's contracts/theme and a controller that assumed it would answer
	// about a tree it may not be running from.
	ThemeDir string
	// Where the display and network verbs read. Zero value means the real /sys;
	// the tests point them at a fixture tree.
	DisplayRoots sysdisplay.Roots
	NetRoots     sysnet.Roots
	// NetLister is the kernel interface list; nil means the real netlink call.
	NetLister sysnet.Lister

	// Peers is the bus's client table, which is how a publication learns that
	// its publisher is gone (see lifetime.go). nil means no lifetime rule: the
	// in-process tests and any embedder that never wires one keep publications
	// forever, which is exactly the bug this field exists to end, so
	// controllerd always sets it.
	Peers Peers
	// Logf receives the lifetime rule's decisions (a publication ending, a
	// client-table read failing). nil means quiet.
	Logf func(format string, args ...any)

	// published holds the surfaces apps announced over surface.publish@v1,
	// keyed by publisher identity, so two windows of one app remain distinct.
	// Serve answers each request in its own goroutine on a Service that every
	// connection shares, so the map needs a lock; the zero value is ready to
	// use, because most constructors are struct literals.
	pubMu     sync.Mutex
	published map[string]publication

	// peerMu guards peerErr, the last failed client-table read, so one outage
	// is logged once rather than every time the set is read.
	peerMu  sync.Mutex
	peerErr string
}

// ActionCaller is the subset of bus.Client used to route an action request to
// the bus service registered by the exact window that published its surface.
type ActionCaller interface {
	Call(context.Context, proto.Envelope) (proto.Envelope, error)
}

// audio is Audio, or the real exec.
func (s *Service) audio(name string, args ...string) (string, error) {
	if s.Audio != nil {
		return s.Audio(name, args...)
	}
	return sysaudio.Exec(name, args...)
}

// Serve handles requests from c until it closes. Each runs in its own
// goroutine so a slow invoke does not block the registry queries.
func (s *Service) Serve(c *client.Client) {
	for req := range c.Requests() {
		go s.handle(c, req)
	}
}

func fail(c *client.Client, req proto.Envelope, e *invoke.Error) {
	// Error-kind envelope. The payload carries the bus's code/message and the
	// registry's {"ok":false,"error","detail"} so one reply serves both readers.
	p, _ := json.Marshal(map[string]any{
		"code": e.Code, "message": e.Msg,
		"ok": false, "error": e.Msg, "detail": e.Detail,
	})
	c.Send(proto.Envelope{Kind: proto.KindError, Verb: req.Verb, Corr: req.ID, Payload: p, QoS: req.QoS})
}

func (s *Service) handle(c *client.Client, req proto.Envelope) {
	out, e := s.dispatch(req)
	if e != nil {
		fail(c, req, e)
		return
	}
	b, _ := json.Marshal(out)
	c.Reply(req, b)
}

// dispatch answers one request. req.From is set by busd from SO_PEERCRED, so
// it is what the kernel says the caller is, not what the caller claims.
func (s *Service) dispatch(req proto.Envelope) (out any, e *invoke.Error) {
	// The system.* family. Its effect class and caller rule are declared in one table
	// (system.go) and applied there, so the policy is not nine `if` statements in nine arms
	// where a forgotten one is a verb silently open to every domain.
	if out, e, handled := s.systemDispatch(req); handled {
		return out, e
	}
	switch req.Verb {
	case "approval.decide@v1":
		return s.decide(req)
	case "registry.verify@v1":
		out, e = s.verify(req)
	case "registry.apps@v1":
		out = s.listApps()
	case "registry.provenance.describe@v1":
		return s.describeGrantedProvenance(req)
	case "registry.refresh@v1":
		if !mayDecide(req.From) {
			return nil, &invoke.Error{Code: "not_permitted", Msg: "registry.refresh@v1 may only be called from the session socket", Detail: "application domains cannot change the app catalog"}
		}
		s.refreshMu.Lock()
		defer s.refreshMu.Unlock()
		if s.Reg == nil {
			return nil, &invoke.Error{Code: "refresh_unavailable", Msg: "the controller has no app registry"}
		}
		if len(s.AppDirs) == 0 {
			return nil, &invoke.Error{Code: "refresh_unavailable", Msg: "the controller has no app manifest search path"}
		}
		candidate, skipped := apps.Load(s.AppDirs...)
		var report apps.RefreshReport
		var refreshErr error
		refreshNote := "grant-free apps are added; apps or updates requesting permissions need trusted review"
		if s.Inv == nil {
			// Embedded services without an Invoker have no trustworthy launch-lifetime view.
			// Retain the conservative add-only behavior for those callers.
			report, refreshErr = s.Reg.Refresh(candidate, skipped)
		} else if s.Inv.Reg != s.Reg {
			return nil, &invoke.Error{Code: "refresh_unavailable", Msg: "the service and invoker do not share an app registry"}
		} else {
			report, refreshErr = s.Inv.RefreshRegistry(candidate, skipped)
			refreshNote = "grant-free apps and no-consent updates apply now; permission-bearing installs and updates need trusted compositor review"
			if s.Inv.UnsandboxedWindows {
				refreshNote = "new safe apps are added; unsandboxed app lifetimes are not tracked, so updates/removals wait for restart"
			} else if refreshErr == nil && s.Inv.Approvals != nil && s.Inv.Approvals.Compositor != nil {
				accepted := make(map[string]apps.AcceptedUpdate)
				deferredReason := make(map[string]string)
				wait := invoke.DefaultApprovalTimeout
				if s.Inv.Approvals.Timeout > 0 {
					wait = s.Inv.Approvals.Timeout
				}
				for _, change := range report.Deferred {
					if !change.NeedsConsent || change.BlockedByRunning {
						continue
					}
					var answer *invoke.CompositorAnswer
					var promptErr error
					if change.Install {
						promptApp := change.App
						if change.DisplayName != "" && change.DisplayName != change.App {
							promptApp = fmt.Sprintf("%s (%s)", change.DisplayName, change.App)
						}
						answer, promptErr = s.Inv.Approvals.Compositor.AskAppInstall(
							context.Background(), promptApp, change.NewDigest, change.Changes, wait,
						)
					} else {
						answer, promptErr = s.Inv.Approvals.Compositor.AskManifestUpdate(
							context.Background(), change.App, change.NewDigest, change.Changes, wait,
						)
					}
					if promptErr != nil || answer == nil || answer.Decision != invoke.Allow {
						reason := "the operator declined or dismissed the trusted review; the app catalog remains unchanged"
						if promptErr != nil {
							reason = "the trusted review could not be shown completely; the app catalog remains unchanged"
						}
						deferredReason[change.App] = reason
						for i := range report.Deferred {
							if report.Deferred[i].App == change.App {
								report.Deferred[i].Reason = reason
							}
						}
						continue
					}
					accepted[change.App] = apps.AcceptedUpdate{OldDigest: change.OldDigest, NewDigest: change.NewDigest}
				}
				if len(accepted) != 0 {
					report, refreshErr = s.Inv.RefreshRegistryAccepted(candidate, skipped, accepted)
					for i := range report.Deferred {
						if reason := deferredReason[report.Deferred[i].App]; reason != "" {
							report.Deferred[i].Reason = reason
						}
					}
				}
			}
		}
		if refreshErr != nil {
			return nil, &invoke.Error{Code: "refresh_refused", Msg: "app catalog was not changed", Detail: refreshErr.Error()}
		}
		out = map[string]any{
			"ok": true, "added": report.Added, "updated": report.Updated,
			"removed": report.Removed, "kept": report.Kept,
			"removed_pending": report.RemovedPending, "deferred": report.Deferred,
			"note": refreshNote,
		}
	case "registry.verbs@v1":
		var q struct {
			Accepts string `json:"accepts"`
		}
		if e = decode(req, &q); e == nil {
			out = s.listVerbs(q.Accepts)
		}
	case "registry.plumb@v1":
		var q plumb.Request
		if e = decode(req, &q); e == nil {
			out = s.plumb(q, req.From)
		}
	case "registry.describe@v1":
		var q struct{ App, Verb string }
		if e = decode(req, &q); e == nil {
			// A descriptor names what an app can do and which grants it needs, so reading one is
			// already a disclosure. This is the same gate ui.act uses, not a second, looser one.
			if e = s.surfaceCaller(req.From, q.App); e == nil {
				out, e = s.describe(q.App, q.Verb)
			}
		}
	case "surface.publish@v1":
		// An app announces its own descriptor when it has no manifest for
		// describe to read. The gate is surfaceCaller, not a second rule; see
		// publish.go for why and what is stored.
		return s.publish(req)
	case "surface.list@v1":
		// Exactly the published set, canonicalised. list.go says why nothing
		// manifest-derived is mixed in and who may read it.
		return s.listSurfaces(req)
	case "surface.withdraw@v1":
		// The publisher's own way out, for a window that closes while its
		// process lives on (withdraw.go). It is not what makes a dead
		// publisher's descriptor go away -- lifetime.go does that.
		return s.withdraw(req)
	case "registry.launch@v1", "registry.stop@v1":
		// A window is the user's to open and close. A domain's app asking the
		// controller to start another app (inside another domain, with a
		// display grant) is not something any manifest has asked for.
		if !mayDecide(req.From) {
			return nil, &invoke.Error{Code: "not_permitted", Msg: req.Verb + " may only be called from the session socket", Detail: "caller " + req.From + " is not the session user"}
		}
		if req.Verb == "registry.launch@v1" {
			var q invoke.LaunchRequest
			if e = decode(req, &q); e == nil {
				out, e = launchResult(s.Inv.Launch(context.Background(), q))
			}
		} else {
			var q invoke.StopRequest
			if e = decode(req, &q); e == nil {
				var names []string
				if names, e = s.Inv.Stop(q); e == nil {
					out = map[string]any{"ok": true, "stopped": names}
				}
			}
		}
	case "registry.cancel@v1":
		// Stopping a running verb is the session user's to call, like registry.stop@v1.
		if !mayDecide(req.From) {
			return nil, &invoke.Error{Code: "not_permitted", Msg: "registry.cancel@v1 may only be called from the session socket", Detail: "caller " + req.From + " is not the session user"}
		}
		if s.Inv == nil {
			return nil, &invoke.Error{Code: "cancel_unavailable", Msg: "the controller has no invoker"}
		}
		var q invoke.CancelRequest
		if e = decode(req, &q); e == nil {
			out, e = cancelResult(s.Inv.Cancel(context.Background(), q.RequestID))
		}
	case "ui.act@v1":
		// One surface action, run only when the app holds every grant it
		// declares. The gate and its reasoning are in act.go.
		return s.act(req)
	case "registry.invoke@v1":
		var q contract.Request
		if e = decode(req, &q); e == nil {
			out, e = invokeResult(s.Inv.InvokeWithID(context.Background(), req.ID, q))
		}
	case "registry.export@v1":
		return s.export(req)
	case "registry.tx.begin@v1":
		return s.txBegin(req)
	case "registry.tx.diff@v1":
		return s.txDiff(req)
	case "registry.tx.commit@v1":
		return s.txCommit(req)
	case "registry.tx.discard@v1":
		return s.txDiscard(req)
	case "registry.agent.spawn@v1":
		return s.agentSpawn(req)
	case "registry.agent.stop@v1":
		return s.agentStop(req)
	case "registry.agent.list@v1":
		return s.agentList(req)
	case "registry.declassify@v1":
		return s.declassify(req)
	case "registry.media.preview@v1":
		return s.mediaPreview(req)
	case "registry.media.release@v1":
		return s.mediaRelease(req)
	default:
		e = &invoke.Error{Code: "no_such_verb", Msg: "registry has no verb " + req.Verb}
	}
	return out, e
}

func launchResult(r *invoke.LaunchResult, e *invoke.Error) (any, *invoke.Error) {
	if e != nil {
		return nil, e
	}
	return r, nil
}

func invokeResult(r *invoke.Result, e *invoke.Error) (any, *invoke.Error) {
	if e != nil {
		return nil, e
	}
	return r, nil
}

func cancelResult(r *invoke.CancelResult, e *invoke.Error) (any, *invoke.Error) {
	if e != nil {
		return nil, e
	}
	return r, nil
}

func decode(req proto.Envelope, into any) *invoke.Error {
	if len(req.Payload) == 0 {
		return nil
	}
	if err := json.Unmarshal(req.Payload, into); err != nil {
		return &invoke.Error{Code: "bad_request", Msg: "payload is not valid for " + req.Verb, Detail: err.Error()}
	}
	return nil
}

type appInfo struct {
	ID      string   `json:"id"`
	Name    string   `json:"name"`
	Version string   `json:"version"`
	Verbs   []string `json:"verbs"`
	// Windowed apps are launched directly (decision 0012). Exec is the resolved
	// path; ExecProblem is non-empty when it cannot be launched (e.g. not built).
	Windowed bool `json:"windowed,omitempty"`
	// Whether a dock click can do anything, and why not. Decided in
	// apps.App.Launchable, next to the filesystem.
	Launchable    bool   `json:"launchable"`
	LaunchProblem string `json:"launch_problem,omitempty"`
	Exec          string `json:"exec,omitempty"`
	ExecProblem   string `json:"exec_problem,omitempty"`
	// Category is the manifest's, unchanged, and presentation only. Empty
	// means the app files itself under no section.
	Category string `json:"category,omitempty"`
	// AtlasColumns are manifest-declared read-only metadata contributions. They
	// describe presentation only and never grant the caller access to their paths.
	AtlasColumns []manifest.AtlasColumn `json:"atlas_columns,omitempty"`
}

func (s *Service) listApps() any {
	list := []appInfo{}
	for _, a := range s.Reg.Apps() {
		m := a.Manifest
		info := appInfo{ID: m.App.ID, Name: m.App.Name, Version: m.App.Version, Verbs: []string{},
			AtlasColumns: append([]manifest.AtlasColumn(nil), m.Extensions.Atlas.Columns...)}
		info.Windowed = m.App.Windowed
		info.Category = m.App.Category
		info.Exec, info.ExecProblem = a.ExecStatus()
		info.Launchable, info.LaunchProblem = a.Launchable()
		// A launch that just failed is reported on the same channel, for a while.
		if info.Launchable && info.Windowed && s.Inv != nil {
			if p := s.Inv.LaunchProblem(a.ID()); p != "" {
				info.Launchable, info.LaunchProblem = false, p
			}
		}
		for _, v := range m.Verbs {
			info.Verbs = append(info.Verbs, v.Name)
		}
		list = append(list, info)
	}
	// categories is the vocabulary in display order; an app's section sorts by
	// its index here (decision 0025).
	return map[string]any{"apps": list, "categories": manifest.Categories}
}

type verbInfo struct {
	Name        string          `json:"name"`
	App         string          `json:"app"`
	Effect      manifest.Effect `json:"effect"`
	Cardinality string          `json:"cardinality,omitempty"`
	Accepts     []string        `json:"accepts"`
	Summary     string          `json:"summary"`
	// Default and Group are the manifest's, passed on unchanged. Group is
	// presentation only; Effect is the authority signal.
	Default bool   `json:"default,omitempty"`
	Group   string `json:"group,omitempty"`
}

func (s *Service) listVerbs(accepts string) any {
	list := []verbInfo{}
	for _, a := range s.Reg.Apps() {
		verbs := a.Manifest.Verbs
		if accepts != "" {
			verbs = a.Manifest.VerbsAccepting(accepts)
		}
		for _, v := range verbs {
			acc := v.Accepts
			if acc == nil {
				acc = []string{}
			}
			list = append(list, verbInfo{v.Name, a.ID(), v.Effect, v.Cardinality, acc, v.Summary, v.Default, v.Group})
		}
	}
	return map[string]any{"verbs": list}
}

// plumb serves registry.plumb@v1 {"selection":{"kind","value"},"limit"}: what
// could be done with a selection. It lists verbs and runs none of them.
// req.From, stamped by busd, decides how much of the filesystem the answer
// may look at (see plumb.ViewerKind); nothing in the payload can widen that.
func (s *Service) plumb(q plumb.Request, from string) plumb.Reply {
	rules := s.Rules
	if rules == nil {
		rules = plumb.Default()
	}
	var verbs []plumb.Verb
	for _, a := range s.Reg.Apps() {
		for _, v := range a.Manifest.Verbs {
			verbs = append(verbs, plumb.Verb{App: a.ID(), Name: v.Name, Summary: v.Summary,
				Effect: string(v.Effect), Group: v.Group, Accepts: v.Accepts, Default: v.Default})
		}
	}
	return plumb.ForViewer(rules, verbs, q, from)
}

// surfaceCaller is the one rule for who may read or act on an app's surface: the app's own domain,
// or the session (which is the person). Both registry.describe@v1 and ui.act@v1 call it, so a caller
// cannot find the looser of the two paths.
func (s *Service) surfaceCaller(from, app string) *invoke.Error {
	if _, isDomain := ctlsurface.DomainOf(from); isDomain {
		if e := ctlsurface.Permit(from, app, s.ownedBy); e != nil {
			return &invoke.Error{Code: e.Code, Msg: e.Message, Detail: e.Detail}
		}
		return nil
	}
	if !mayDecide(from) {
		return &invoke.Error{Code: "not_permitted",
			Msg:    "a surface is readable from the session socket or its own domain",
			Detail: fmt.Sprintf("caller %q is neither the session user nor the domain of %s", from, app)}
	}
	return nil
}

// ownedBy answers whether a bus domain name is the domain of appID: a verb
// domain is named by invoke.DomainName, and a launched window is found in the
// launch table, because its name is minted per launch. The nil guard is for
// in-process tests that build a Service without an Invoker; they have no
// launched windows, which is exactly false.
func (s *Service) ownedBy(name, appID string) bool {
	if name == invoke.DomainName(appID) {
		return true
	}
	if s.Inv == nil {
		return false
	}
	owner, _ := s.Inv.LaunchOwner(name)
	return owner == appID
}

func (s *Service) describe(appID, verb string) (any, *invoke.Error) {
	a, ok := s.Reg.App(appID)
	if !ok {
		return nil, &invoke.Error{Code: "no_such_app", Msg: "no such app: " + appID}
	}
	v, ok := a.Verb(verb)
	if !ok {
		return nil, &invoke.Error{Code: "no_such_verb", Msg: "app " + appID + " has no verb " + verb}
	}
	nz := func(m map[string]string) map[string]string {
		if m == nil {
			return map[string]string{}
		}
		return m
	}
	acc, caps := v.Accepts, v.Capabilities
	if acc == nil {
		acc = []string{}
	}
	if caps == nil {
		caps = []string{}
	}
	// The surface contract's descriptor travels alongside the per-verb fields,
	// under its own key, so a reader that knows only the old shape keeps
	// working: this verb stays @v1 and old clients decode into a struct that
	// simply has no field for "surface". Marshal (not json.Marshal) is what
	// makes the bytes canonical, and it validates first: a descriptor the shell
	// could not draw or the controller could not police is refused here, as a
	// structured error, rather than sent on for the shell to choke on.
	sb, err := windowSurface(a).Marshal()
	if err != nil {
		return nil, &invoke.Error{Code: "bad_surface", Msg: "app " + appID + " has no drawable surface", Detail: err.Error()}
	}
	desc := map[string]any{
		"app": appID, "verb": v.Name, "effect": v.Effect, "summary": v.Summary,
		"accepts": acc, "input": nz(v.Input), "output": nz(v.Output), "capabilities": caps,
		"surface": json.RawMessage(sb),
	}
	if v.Cardinality != "" {
		desc["cardinality"] = v.Cardinality
	}
	return desc, nil
}

// verify serves registry.verify@v1 {"record": <provenance record>}: it asks
// the daemon about the record's handle ids. Same caller rule as approvals,
// because the check probes with bus.revoke@v1 and that is the controller's
// own power to use.
func (s *Service) verify(req proto.Envelope) (any, *invoke.Error) {
	if !mayDecide(req.From) {
		return nil, &invoke.Error{Code: "not_permitted", Msg: "registry.verify@v1 may only be called from the session socket"}
	}
	var q struct {
		Record prov.Record `json:"record"`
	}
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	rep, err := s.Inv.VerifyCaps(q.Record)
	if err != nil {
		return nil, &invoke.Error{Code: "caps_unavailable", Msg: err.Error()}
	}
	return rep, nil
}
