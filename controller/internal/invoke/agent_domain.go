package invoke

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"sync"
	"time"

	"github.com/antiartificial/aurora/contracts/object"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

// AgentRootGrant requests a filesystem capability handle for an agent domain.
type AgentRootGrant struct {
	Path string `json:"path"`
	// Mode is "ro" (default -> read), "rw" (read,write), or "destroy" (read,write,destroy).
	Mode string `json:"mode,omitempty"`
}

// AgentSpawnRequest is the registry.agent.spawn@v1 payload (ADR 0031).
type AgentSpawnRequest struct {
	Slug       string           `json:"slug,omitempty"`
	Roots      []AgentRootGrant `json:"roots,omitempty"`
	Verbs      []string         `json:"verbs,omitempty"`
	UIServices []string         `json:"ui_services,omitempty"`
	TTLSeconds int              `json:"ttl_seconds,omitempty"`
}

// AgentStopRequest is the registry.agent.stop@v1 payload.
type AgentStopRequest struct {
	Domain   string `json:"domain,omitempty"`
	Identity string `json:"identity,omitempty"`
}

// AgentCap describes one minted least-privilege capability handle for an agent
// domain, directly compatible with gateway.PolicyFromCaps.
type AgentCap struct {
	ID       string `json:"id,omitempty"`
	Resource string `json:"resource"`
	Rights   string `json:"rights"`
	Holder   string `json:"holder"`
	Access   string `json:"access,omitempty"`
}

// AgentDomainInfo describes one active attested per-session agent domain.
type AgentDomainInfo struct {
	OK         bool             `json:"ok,omitempty"`
	Domain     string           `json:"domain"`
	Identity   string           `json:"identity"`
	Attested   bool             `json:"attested"`
	Slug       string           `json:"slug"`
	Roots      []AgentRootGrant `json:"roots,omitempty"`
	Verbs      []string         `json:"verbs,omitempty"`
	UIServices []string         `json:"ui_services,omitempty"`
	Handles    []AgentCap       `json:"handles"`
	CreatedAt  string           `json:"created_at"`
}

// AgentStopResult is the registry.agent.stop@v1 reply.
type AgentStopResult struct {
	OK          bool     `json:"ok"`
	Domain      string   `json:"domain"`
	Identity    string   `json:"identity"`
	RevokedCaps []string `json:"revoked_caps"`
	StoppedAt   string   `json:"stopped_at"`
}

type agentDomainRec struct {
	info      AgentDomainInfo
	capIDs    []string
	hasRunner bool
}

type agentDomainState struct {
	mu      sync.Mutex
	domains map[string]*agentDomainRec // keyed by domain name
}

func (iv *Invoker) agentDomains() *agentDomainState {
	iv.agentOnce.Do(func() {
		iv.agentSt = &agentDomainState{domains: map[string]*agentDomainRec{}}
	})
	return iv.agentSt
}

var uiServiceRe = regexp.MustCompile(`^ui\.[a-z0-9][a-z0-9._-]*$`)

// AgentDomainName generates a bounded domain name of the form
// "agent-<slug>-<hash>-<rand>" (at most 32 characters, valid dom.ValidName).
func AgentDomainName(slug string) string {
	clean := badName.ReplaceAllString(strings.ToLower(strings.TrimSpace(slug)), "-")
	clean = strings.Trim(clean, "-_")
	if clean == "" {
		clean = "s"
	}
	if len(clean) > 8 {
		clean = strings.TrimRight(clean[:8], "-_")
		if clean == "" {
			clean = "s"
		}
	}
	sum := sha256.Sum256([]byte(slug))
	var r [4]byte
	_, _ = rand.Read(r[:])
	// 6 ("agent-") + <=8 + 1 + 8 + 1 + 8 = <= 32 chars.
	return fmt.Sprintf("agent-%s-%x-%x", clean, sum[:4], r[:])
}

type plannedAgentCap struct {
	resource  string
	rights    object.Rights
	access    string
	mountPath string
	mountMode string
}

// SpawnAgentDomain creates an isolated per-session agent domain with zero
// inherited grants, mints only the explicitly requested contracts/object
// handles (compatible with gateway.PolicyFromCaps), registers the domain with
// busreg, and emits agent.domain.spawned.
func (iv *Invoker) SpawnAgentDomain(req AgentSpawnRequest) (*AgentDomainInfo, *Error) {
	if req.TTLSeconds < 0 {
		return nil, fail("bad_request", "ttl_seconds must be >= 0", "")
	}
	planned, normRoots, normVerbs, normUI, e := planAgentCaps(req)
	if e != nil {
		return nil, e
	}

	slug := strings.TrimSpace(req.Slug)
	if slug == "" {
		slug = "session"
	}
	dname := AgentDomainName(slug)

	hasRunner := iv.Runner != nil && iv.Runner.Available() == nil
	if !hasRunner && iv.RequireIsolation {
		errMsg := "no runner configured"
		if iv.Runner != nil {
			errMsg = iv.Runner.Available().Error()
		}
		return nil, fail("isolation_unavailable", "agent domain requires domain isolation", errMsg)
	}

	var identity string
	var attested bool
	if hasRunner {
		if err := iv.Runner.Ensure(dname); err != nil {
			return nil, fail("agent_spawn_failed", "cannot create agent domain %s", err.Error(), dname)
		}
		for _, p := range planned {
			if p.mountPath == "" {
				continue
			}
			if err := iv.Runner.Grant(dname, p.mountPath, p.mountMode); err != nil {
				_ = iv.Runner.Destroy(dname)
				return nil, fail("agent_grant_failed", "cannot grant %s (%s) to agent domain %s", err.Error(), p.mountPath, p.mountMode, dname)
			}
		}
		identity, attested = iv.domainIdentity(dname, false)
	}
	if identity == "" {
		var r [8]byte
		_, _ = rand.Read(r[:])
		identity = "domain:" + dname + ":" + hex.EncodeToString(r[:])
	}

	ttl := time.Duration(req.TTLSeconds) * time.Second
	handles := make([]AgentCap, 0, len(planned))
	var mintedIDs []string
	for _, p := range planned {
		ac := AgentCap{
			Resource: p.resource,
			Rights:   p.rights.String(),
			Holder:   identity,
			Access:   p.access,
		}
		if iv.Caps != nil {
			h, err := iv.Caps.Mint(p.resource, p.rights, ttl, p.access)
			if err != nil {
				// Fail closed: revoke already-minted handles, unregister, and destroy domain.
				for _, id := range mintedIDs {
					_ = iv.Caps.Revoke(id)
				}
				if hasRunner {
					_ = iv.Teardown(dname)
					_ = iv.Runner.Destroy(dname)
				}
				return nil, fail("cap_mint_failed", "cannot mint handle for %s", err.Error(), p.resource)
			}
			ac.ID = h.ID
			mintedIDs = append(mintedIDs, h.ID)
		}
		handles = append(handles, ac)
	}

	ts := iv.nowTS()
	info := AgentDomainInfo{
		OK:         true,
		Domain:     dname,
		Identity:   identity,
		Attested:   attested,
		Slug:       slug,
		Roots:      normRoots,
		Verbs:      normVerbs,
		UIServices: normUI,
		Handles:    handles,
		CreatedAt:  ts,
	}
	st := iv.agentDomains()
	st.mu.Lock()
	st.domains[dname] = &agentDomainRec{
		info:      info,
		capIDs:    mintedIDs,
		hasRunner: hasRunner,
	}
	st.mu.Unlock()

	iv.emitAgentEvent(prov.TopicAgentDomainSpawned, prov.AgentDomainEvent{
		Domain:   dname,
		Identity: identity,
		Attested: attested,
		Slug:     slug,
		Caps:     mintedIDs,
		TS:       ts,
	})
	return &info, nil
}

// StopAgentDomain revokes every capability handle minted for the agent domain,
// unregisters it from busreg, destroys its domain storage, and emits
// agent.domain.stopped.
func (iv *Invoker) StopAgentDomain(req AgentStopRequest) (*AgentStopResult, *Error) {
	key := strings.TrimSpace(req.Domain)
	ident := strings.TrimSpace(req.Identity)
	if key == "" && ident == "" {
		return nil, fail("bad_request", "agent stop requires domain or identity", "")
	}

	st := iv.agentDomains()
	st.mu.Lock()
	var rec *agentDomainRec
	if key != "" {
		rec = st.domains[key]
	} else {
		for _, candidate := range st.domains {
			if candidate.info.Identity == ident {
				rec = candidate
				break
			}
		}
	}
	if rec == nil {
		st.mu.Unlock()
		target := key
		if target == "" {
			target = ident
		}
		return nil, fail("no_such_agent_domain", "no active agent domain %q", "", target)
	}
	delete(st.domains, rec.info.Domain)
	st.mu.Unlock()

	revoked := make([]string, 0, len(rec.capIDs))
	if iv.Caps != nil {
		for _, id := range rec.capIDs {
			if err := iv.Caps.Revoke(id); err != nil {
				iv.logf("WARNING: revoking agent cap %s for %s failed: %v", id, rec.info.Domain, err)
			} else {
				revoked = append(revoked, id)
			}
		}
	}
	if err := iv.Teardown(rec.info.Domain); err != nil {
		iv.logf("WARNING: unregistering agent domain %s failed: %v", rec.info.Domain, err)
	}
	if rec.hasRunner && iv.Runner != nil {
		if err := iv.Runner.Destroy(rec.info.Domain); err != nil {
			iv.logf("WARNING: destroying agent domain %s failed: %v", rec.info.Domain, err)
		}
	}

	ts := iv.nowTS()
	iv.emitAgentEvent(prov.TopicAgentDomainStopped, prov.AgentDomainEvent{
		Domain:      rec.info.Domain,
		Identity:    rec.info.Identity,
		Attested:    rec.info.Attested,
		Slug:        rec.info.Slug,
		RevokedCaps: revoked,
		TS:          ts,
	})
	return &AgentStopResult{
		OK:          true,
		Domain:      rec.info.Domain,
		Identity:    rec.info.Identity,
		RevokedCaps: revoked,
		StoppedAt:   ts,
	}, nil
}

// ListAgentDomains returns active agent domains sorted by domain name.
func (iv *Invoker) ListAgentDomains() []AgentDomainInfo {
	st := iv.agentDomains()
	st.mu.Lock()
	out := make([]AgentDomainInfo, 0, len(st.domains))
	for _, rec := range st.domains {
		cp := rec.info
		cp.OK = false
		cp.Handles = append([]AgentCap(nil), rec.info.Handles...)
		out = append(out, cp)
	}
	st.mu.Unlock()
	sort.Slice(out, func(i, j int) bool { return out[i].Domain < out[j].Domain })
	return out
}

func (iv *Invoker) stopAgentDomains() {
	if iv.agentSt == nil {
		return
	}
	for _, info := range iv.ListAgentDomains() {
		_, _ = iv.StopAgentDomain(AgentStopRequest{Domain: info.Domain})
	}
}

func (iv *Invoker) emitAgentEvent(topic string, ev prov.AgentDomainEvent) {
	b, err := json.Marshal(ev)
	if err != nil {
		return
	}
	if err := iv.publishEvent(topic, b); err != nil {
		iv.logf("WARNING: could not publish %s: %v", topic, err)
	}
}

func planAgentCaps(req AgentSpawnRequest) (planned []plannedAgentCap, roots []AgentRootGrant, verbs []string, uiSvcs []string, e *Error) {
	seenRes := map[string]bool{}
	for _, rg := range req.Roots {
		if rg.Path == "" || !filepath.IsAbs(rg.Path) {
			return nil, nil, nil, nil, fail("bad_request", "agent root path must be absolute", fmt.Sprintf("got %q", rg.Path))
		}
		if strings.ContainsAny(rg.Path, "\x00\r\n") {
			return nil, nil, nil, nil, fail("bad_request", "agent root path contains control characters", "")
		}
		clean := filepath.Clean(rg.Path)
		if resolved, err := filepath.EvalSymlinks(clean); err == nil {
			clean = resolved
		} else if !os.IsNotExist(err) {
			return nil, nil, nil, nil, fail("bad_request", "agent root path unusable", err.Error())
		}
		ref, err := object.NewFile(clean)
		if err != nil {
			return nil, nil, nil, nil, fail("bad_request", "invalid agent root %q", err.Error(), rg.Path)
		}
		mode := strings.TrimSpace(rg.Mode)
		if mode == "" {
			mode = "ro"
		}
		var rights object.Rights
		mountMode := "ro"
		switch mode {
		case "ro":
			rights = object.Read
			mountMode = "ro"
		case "rw":
			rights = object.Read | object.Write
			mountMode = "rw"
		case "destroy":
			rights = object.Read | object.Write | object.Destroy
			mountMode = "rw"
		default:
			return nil, nil, nil, nil, fail("bad_request", "agent root mode must be ro, rw, or destroy", fmt.Sprintf("got %q for %s", mode, clean))
		}
		wire := ref.Wire()
		if seenRes[wire] {
			continue
		}
		seenRes[wire] = true
		roots = append(roots, AgentRootGrant{Path: clean, Mode: mode})
		planned = append(planned, plannedAgentCap{
			resource:  wire,
			rights:    rights,
			access:    prov.AccessMounted,
			mountPath: clean,
			mountMode: mountMode,
		})
	}

	for _, rawVerb := range req.Verbs {
		v := strings.TrimSpace(rawVerb)
		if v == "" {
			return nil, nil, nil, nil, fail("bad_request", "agent verb entry must not be empty", "")
		}
		app, verb, hasVerb := strings.Cut(v, "/")
		if app == "registry" && !hasVerb {
			return nil, nil, nil, nil, fail("bad_request", "bare service:registry grant is not permitted for agent domains", v)
		}
		ref, err := object.NewService(app, verb)
		if err != nil {
			return nil, nil, nil, nil, fail("bad_request", "invalid agent verb %q", err.Error(), v)
		}
		wire := ref.Wire()
		if seenRes[wire] {
			continue
		}
		seenRes[wire] = true
		verbs = append(verbs, v)
		planned = append(planned, plannedAgentCap{
			resource: wire,
			rights:   object.Use,
		})
	}

	for _, rawUI := range req.UIServices {
		svc := strings.TrimSpace(rawUI)
		if !uiServiceRe.MatchString(svc) {
			return nil, nil, nil, nil, fail("bad_request", "invalid ui_service %q (want ui.<slug>)", "", svc)
		}
		res := "ui:read:" + svc
		if seenRes[res] {
			continue
		}
		seenRes[res] = true
		uiSvcs = append(uiSvcs, svc)
		planned = append(planned, plannedAgentCap{
			resource: res,
			rights:   object.Use,
		})
	}
	return planned, roots, verbs, uiSvcs, nil
}
