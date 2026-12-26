package gateway

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"sort"
	"strings"
	"time"

	"github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/object"
)

// Policy is what one agent session is allowed. It is an operator-written file,
// or a live derivation from capability handles via PolicyFromCaps.
//
//	{"label": "photo-agent",
//	 "apps": ["org.aurora.magick"],
//	 "effects": ["read", "write", "destructive"],
//	 "roots": ["/home/me/Pictures/agent"]}
//
// A verb is offered as a tool only if its app is in Apps and its effect class
// is in Effects. A call may only name files under Roots.
//
// ENFORCEMENT: this is enforced by the gateway process, for callers that go
// through it: a tool outside the policy is neither listed nor callable, and a
// path outside Roots is refused before anything is sent to the controller.
// It is NOT a security boundary against anything else. The controller accepts
// registry.invoke@v1 from every process of the same uid, and the gateway is a
// same-uid process like any other, so a caller that bypasses the gateway is
// not constrained by this file at all. "An agent sees only the verbs it is
// allowed" holds for a client that speaks only MCP to this gateway; it is
// advisory for everything else.
type Policy struct {
	// Label names the grant in audit events. It is the operator's text, not an
	// authenticated identity.
	Label   string   `json:"label"`
	Apps    []string `json:"apps"`
	Effects []string `json:"effects"`
	Roots   []string `json:"roots"`
	// SystemVerbs is an exact allowlist of read-only machine-state queries.
	// These are opt-in because their results can expose hardware and locale details.
	SystemVerbs []string `json:"system_verbs,omitempty"`
	// UIServices is an exact allowlist of read-only accessibility tree services
	// (each named "ui.<slug>", ADR 0017). Replies are ephemeral and never logged.
	UIServices []string `json:"ui_services,omitempty"`
}

// CapHandle mirrors one live capability row from bus.inspect@v1. Never carries a token.
type CapHandle struct {
	ID       string     `json:"id"`
	Resource string     `json:"resource"`
	Rights   string     `json:"rights"`
	Holder   string     `json:"holder"`
	Minter   string     `json:"minter"`
	Access   string     `json:"access,omitempty"`
	Lease    bool       `json:"lease,omitempty"`
	Expires  *time.Time `json:"expires,omitempty"`
}

// ErrNoCapabilities is returned by PolicyFromCaps when zero valid capability
// handles match (or survive intersection with base). Callers fail closed.
var ErrNoCapabilities = errors.New("policy: no valid capability handles matched")

var (
	sessionIdentityRE = regexp.MustCompile(`^uid[0-9]+:.+`)
	uiServiceRE       = regexp.MustCompile(`^ui\.[A-Za-z0-9_.-]{1,61}$`)
)

var allowedUIVerbs = []string{"tree@v1", "node@v1", "text@v1"}

var allowedSystemReadVerbs = []string{
	"system.audio@v1", "system.audio.sinks@v1", "system.display@v1",
	"system.keyboard@v1", "system.network@v1", "system.pointer@v1",
}

// allEffects is the verb effect vocabulary, named from the contract rather
// than respelled here: a policy that offers an effect class the registry does
// not serve offers nothing.
var allEffects = []string{invoke.EffectRead, invoke.EffectWrite, invoke.EffectDestructive, invoke.EffectExternal}

func isSessionIdentity(id string) bool {
	return sessionIdentityRE.MatchString(id)
}

func validUIService(service string) bool {
	return strings.HasPrefix(service, "ui.") && uiServiceRE.MatchString(service)
}

func isAllowedUIVerb(verb string) bool {
	return slices.Contains(allowedUIVerbs, verb)
}

func normalizeRoot(r string) (string, error) {
	if !filepath.IsAbs(r) {
		return "", fmt.Errorf("policy: root %q is not absolute", r)
	}
	if rr, err := filepath.EvalSymlinks(r); err == nil {
		r = rr
	}
	return filepath.Clean(r), nil
}

// LoadPolicy reads and validates a policy file.
func LoadPolicy(path string) (*Policy, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var p Policy
	dec := json.NewDecoder(strings.NewReader(string(b)))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&p); err != nil {
		return nil, fmt.Errorf("policy %s: %w", path, err)
	}
	return &p, p.Validate()
}

// Validate normalises the policy and rejects one that would allow nothing
// sensible or everything by accident.
func (p *Policy) Validate() error {
	hasApps := len(p.Apps) > 0
	hasRoots := len(p.Roots) > 0
	hasSystem := len(p.SystemVerbs) > 0
	hasUI := len(p.UIServices) > 0
	if !hasApps && !hasSystem && !hasUI {
		return fmt.Errorf("policy: apps is empty; list the app ids this agent may use (there is no allow-all)")
	}
	if hasApps && !hasRoots {
		return fmt.Errorf("policy: roots is empty; list the directories this agent may name (there is no allow-all)")
	}
	if !hasApps && hasRoots {
		return fmt.Errorf("policy: apps is empty; list the app ids this agent may use (there is no allow-all)")
	}
	if hasApps && len(p.Effects) == 0 {
		p.Effects = slices.Clone(allEffects)
	}
	for _, e := range p.Effects {
		if !slices.Contains(allEffects, e) {
			return fmt.Errorf("policy: unknown effect class %q", e)
		}
	}
	seenSystem := map[string]bool{}
	for _, v := range p.SystemVerbs {
		if !slices.Contains(allowedSystemReadVerbs, v) {
			return fmt.Errorf("policy: system verb %q is unknown or not read-only", v)
		}
		if seenSystem[v] {
			return fmt.Errorf("policy: duplicate system verb %q", v)
		}
		seenSystem[v] = true
	}
	seenUI := map[string]bool{}
	for _, s := range p.UIServices {
		if !validUIService(s) {
			return fmt.Errorf("policy: ui service %q must start with \"ui.\" and use valid service characters", s)
		}
		if seenUI[s] {
			return fmt.Errorf("policy: duplicate ui service %q", s)
		}
		seenUI[s] = true
	}
	for i, r := range p.Roots {
		norm, err := normalizeRoot(r)
		if err != nil {
			return err
		}
		p.Roots[i] = norm
	}
	if p.Label == "" {
		p.Label = "unlabelled"
	}
	return nil
}

// PolicyFromCaps derives a least-privilege Policy from the live capability
// handles held by holder. Handles not held by holder, expired handles, or
// handles minted by a non-session identity (when Minter is present) are
// skipped. If base is non-nil, derived allowances are intersected with base so
// the result can only narrow, never widen beyond base. Fails closed with
// ErrNoCapabilities when zero valid handles match or survive intersection.
func PolicyFromCaps(holder string, handles []CapHandle, base *Policy) (*Policy, error) {
	if holder == "" {
		return nil, fmt.Errorf("%w: empty holder identity", ErrNoCapabilities)
	}
	var baseRoots []string
	var baseEffects []string
	if base != nil {
		for _, r := range base.Roots {
			norm, err := normalizeRoot(r)
			if err != nil {
				return nil, err
			}
			baseRoots = append(baseRoots, norm)
		}
		if len(base.Effects) > 0 {
			baseEffects = base.Effects
		} else if len(base.Apps) > 0 {
			baseEffects = allEffects
		}
	}

	now := time.Now()
	appSet := map[string]bool{}
	rootSet := map[string]bool{}
	effectSet := map[string]bool{}
	sysSet := map[string]bool{}
	uiSet := map[string]bool{}
	matched := 0

	for _, h := range handles {
		if h.Holder != holder {
			continue
		}
		if h.Minter != "" && !isSessionIdentity(h.Minter) {
			continue
		}
		if h.Expires != nil && !now.Before(*h.Expires) {
			continue
		}
		rights, err := object.ParseRights(h.Rights)
		if err != nil || rights == 0 {
			continue
		}

		// ADR 0017 UI read handle: "ui:read:<service>" with read/use rights.
		if svc, ok := strings.CutPrefix(h.Resource, "ui:read:"); ok {
			if !validUIService(svc) || (!rights.Has(object.Read) && !rights.Has(object.Use)) {
				continue
			}
			matched++
			if base == nil || slices.Contains(base.UIServices, svc) {
				uiSet[svc] = true
			}
			continue
		}

		ref, err := object.Parse(h.Resource)
		if err != nil || ref.Hashed {
			continue
		}

		switch ref.Class {
		case object.File:
			var fileEffects []string
			if rights.Has(object.Read) {
				fileEffects = append(fileEffects, invoke.EffectRead)
			}
			if rights.Has(object.Write) {
				fileEffects = append(fileEffects, invoke.EffectWrite)
			}
			if rights.Has(object.Destroy) {
				fileEffects = append(fileEffects, invoke.EffectDestructive)
			}
			if len(fileEffects) == 0 {
				continue
			}
			norm, err := normalizeRoot(ref.Name)
			if err != nil {
				continue
			}
			matched++
			if base == nil {
				rootSet[norm] = true
				for _, e := range fileEffects {
					effectSet[e] = true
				}
			} else {
				// Intersect this file root with base.Roots first so rights on a
				// disallowed path cannot leak into effects for allowed roots.
				var narrowed []string
				for _, br := range baseRoots {
					if within(br, norm) {
						narrowed = append(narrowed, norm)
					} else if within(norm, br) {
						narrowed = append(narrowed, br)
					}
				}
				if len(narrowed) == 0 {
					continue
				}
				var keptEffects []string
				for _, e := range fileEffects {
					if slices.Contains(baseEffects, e) {
						keptEffects = append(keptEffects, e)
					}
				}
				if len(keptEffects) == 0 {
					continue
				}
				for _, r := range narrowed {
					rootSet[r] = true
				}
				for _, e := range keptEffects {
					effectSet[e] = true
				}
			}

		case object.Service:
			if !rights.Has(object.Use) && !rights.Has(object.Read) {
				continue
			}
			svc, verb, hasVerb := strings.Cut(ref.Name, "/")
			if svc == "registry" {
				if !hasVerb || !slices.Contains(allowedSystemReadVerbs, verb) {
					continue
				}
				matched++
				if base == nil || slices.Contains(base.SystemVerbs, verb) {
					sysSet[verb] = true
				}
				continue
			}
			if strings.HasPrefix(svc, "ui.") {
				if !validUIService(svc) {
					continue
				}
				if hasVerb && !isAllowedUIVerb(verb) {
					continue
				}
				matched++
				if base == nil || slices.Contains(base.UIServices, svc) {
					uiSet[svc] = true
				}
				continue
			}
			matched++
			if base == nil || slices.Contains(base.Apps, svc) {
				appSet[svc] = true
			}
		}
	}

	if matched == 0 {
		return nil, fmt.Errorf("%w for holder %q", ErrNoCapabilities, holder)
	}

	p := &Policy{
		Label:       holder,
		Apps:        sortedKeys(appSet),
		Effects:     sortedKeys(effectSet),
		Roots:       sortedKeys(rootSet),
		SystemVerbs: sortedKeys(sysSet),
		UIServices:  sortedKeys(uiSet),
	}
	if base != nil && base.Label != "" {
		p.Label = base.Label
	}
	if len(p.Apps) == 0 && len(p.Roots) == 0 && len(p.SystemVerbs) == 0 && len(p.UIServices) == 0 {
		return nil, fmt.Errorf("%w after intersecting with base policy for holder %q", ErrNoCapabilities, holder)
	}
	return p, nil
}

func sortedKeys(m map[string]bool) []string {
	if len(m) == 0 {
		return nil
	}
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	sort.Strings(out)
	return out
}

// Allows says whether a verb is offered to this agent.
func (p *Policy) Allows(app, effect string) bool {
	if p == nil {
		return false
	}
	return slices.Contains(p.Apps, app) && slices.Contains(p.Effects, effect)
}

func (p *Policy) AllowsSystem(verb string) bool {
	if p == nil {
		return false
	}
	return slices.Contains(p.SystemVerbs, verb)
}

// AllowsUI reports whether service is a valid "ui.*" accessibility service
// permitted by this policy.
func (p *Policy) AllowsUI(service string) bool {
	if p == nil || !validUIService(service) {
		return false
	}
	return slices.Contains(p.UIServices, service)
}

// Confine resolves path (symlinks included) and returns it only if it lies
// under a root. An input must exist. An output need not, but its directory
// must, and is the part that is resolved.
func (p *Policy) Confine(path string, mustExist bool) (string, error) {
	if p == nil {
		return "", fmt.Errorf("policy is nil")
	}
	if !filepath.IsAbs(path) {
		return "", fmt.Errorf("path must be absolute")
	}
	path = filepath.Clean(path)
	var resolved string
	if mustExist {
		r, err := filepath.EvalSymlinks(path)
		if err != nil {
			return "", fmt.Errorf("cannot resolve path: %v", err)
		}
		resolved = r
	} else {
		dir, err := filepath.EvalSymlinks(filepath.Dir(path))
		if err != nil {
			return "", fmt.Errorf("output directory does not resolve: %v", err)
		}
		resolved = filepath.Join(dir, filepath.Base(path))
	}
	for _, r := range p.Roots {
		if within(r, resolved) {
			return resolved, nil
		}
	}
	return "", fmt.Errorf("path is outside every directory this agent may use")
}

func within(parent, child string) bool {
	return child == parent || strings.HasPrefix(child, strings.TrimSuffix(parent, "/")+"/")
}
