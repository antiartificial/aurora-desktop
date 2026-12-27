package invoke

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/antiartificial/aurora/contracts/object"
	"github.com/antiartificial/aurora/controller/internal/capbus"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

type fakeAgentCaps struct {
	mu      sync.Mutex
	next    int
	minted  map[string]struct{ res string; rights object.Rights; access string }
	revoked []string
	failAt  int // fail on Nth mint (1-based) if > 0
}

func (f *fakeAgentCaps) Mint(resource string, rights object.Rights, _ time.Duration, access string) (capbus.Handle, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.next++
	if f.failAt > 0 && f.next == f.failAt {
		return capbus.Handle{}, errors.New("simulated mint failure")
	}
	if f.minted == nil {
		f.minted = map[string]struct{ res string; rights object.Rights; access string }{}
	}
	id := fmt.Sprintf("cap:agent-%d", f.next)
	f.minted[id] = struct{ res string; rights object.Rights; access string }{resource, rights, access}
	return capbus.Handle{Token: "tok-" + id, ID: id}, nil
}

func (f *fakeAgentCaps) Derive(string, object.Rights, string) (capbus.Handle, error) {
	return capbus.Handle{}, errors.New("unused")
}

func (f *fakeAgentCaps) Revoke(id string) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.revoked = append(f.revoked, id)
	return nil
}

func (f *fakeAgentCaps) Present([]string) error                     { return nil }
func (f *fakeAgentCaps) Publish(string, []byte, []string) error     { return nil }
func (f *fakeAgentCaps) Epoch() (string, error)                     { return "cap:epoch", nil }
func (f *fakeAgentCaps) Verify(prov.Record) prov.CapReport          { return prov.CapReport{} }

func TestAgentDomainNameBoundedAndUnique(t *testing.T) {
	validRe := regexp.MustCompile(`^[a-z0-9][a-z0-9_-]{0,31}$`)
	a := AgentDomainName("Photo Resize Session With Very Long Name!!!")
	b := AgentDomainName("Photo Resize Session With Very Long Name!!!")
	if !strings.HasPrefix(a, "agent-") {
		t.Fatalf("name %q missing agent- prefix", a)
	}
	if len(a) > 32 || !validRe.MatchString(a) {
		t.Fatalf("name %q violates dom.ValidName (len=%d)", a, len(a))
	}
	if a == b {
		t.Fatalf("expected unique random suffix per session, got identical %q", a)
	}
	empty := AgentDomainName("")
	if !strings.HasPrefix(empty, "agent-") || len(empty) > 32 || !validRe.MatchString(empty) {
		t.Fatalf("empty slug name %q invalid", empty)
	}
}

func TestAgentDomainSpawnMintAttestListAndStop(t *testing.T) {
	rootDir := t.TempDir()
	photos := filepath.Join(rootDir, "photos")
	if err := os.MkdirAll(photos, 0o700); err != nil {
		t.Fatal(err)
	}

	fk := &domain.Fake{CgroupPath: "/user.slice/aurora-agent.scope"}
	fb := &fakeBus{}
	fc := &fakeAgentCaps{}
	var mu sync.Mutex
	var events []struct {
		topic string
		ev    prov.AgentDomainEvent
	}
	iv := &Invoker{
		Runner: fk,
		Bus:    fb,
		Caps:   fc,
		Publish: func(topic string, payload []byte) error {
			var ev prov.AgentDomainEvent
			_ = json.Unmarshal(payload, &ev)
			mu.Lock()
			events = append(events, struct {
				topic string
				ev    prov.AgentDomainEvent
			}{topic, ev})
			mu.Unlock()
			return nil
		},
	}

	info, e := iv.SpawnAgentDomain(AgentSpawnRequest{
		Slug: "photo-bot",
		Roots: []AgentRootGrant{
			{Path: photos, Mode: "rw"},
		},
		Verbs:      []string{"org.aurora.demo/copy@v1", "org.aurora.magick"},
		UIServices: []string{"ui.atlas"},
		TTLSeconds: 600,
	})
	if e != nil {
		t.Fatalf("SpawnAgentDomain: %v (%s)", e, e.Detail)
	}
	if !info.OK || !strings.HasPrefix(info.Domain, "agent-photo") || !strings.HasPrefix(info.Identity, "domain:agent-") || !info.Attested {
		t.Fatalf("unexpected AgentDomainInfo: %+v", info)
	}
	if len(info.Handles) != 4 {
		t.Fatalf("expected 4 minted handles (1 root + 2 verbs + 1 ui), got %d: %+v", len(info.Handles), info.Handles)
	}
	// Verify exact contracts/object resources & rights expected by gateway.PolicyFromCaps.
	wantHandles := map[string]string{
		"file:" + photos:                  "read,write",
		"service:org.aurora.demo/copy@v1": "use",
		"service:org.aurora.magick":       "use",
		"ui:read:ui.atlas":                "use",
	}
	for _, h := range info.Handles {
		wantR, ok := wantHandles[h.Resource]
		if !ok {
			t.Fatalf("unexpected handle resource %q", h.Resource)
		}
		if h.Rights != wantR || h.Holder != info.Identity || h.ID == "" {
			t.Fatalf("handle %+v does not match want rights=%q holder=%q", h, wantR, info.Identity)
		}
		delete(wantHandles, h.Resource)
	}
	if len(wantHandles) != 0 {
		t.Fatalf("missing handles: %v", wantHandles)
	}
	// Verify busreg registered the domain as non-surface-only with cgroup.
	if len(fb.adds) != 1 || fb.adds[0][0] != info.Identity || fb.surface[0] {
		t.Fatalf("unexpected busreg adds: adds=%v surface=%v", fb.adds, fb.surface)
	}
	// Verify zero inherited grants: runner only got ensure + the 1 requested root grant.
	wantCalls := []string{"ensure " + info.Domain, "grant " + info.Domain + " " + photos + " rw"}
	if got := fk.Log(); len(got) != len(wantCalls) || got[0] != wantCalls[0] || got[1] != wantCalls[1] {
		t.Fatalf("runner calls = %v, want %v", got, wantCalls)
	}

	// ListAgentDomains reports the active session.
	listed := iv.ListAgentDomains()
	if len(listed) != 1 || listed[0].Domain != info.Domain || len(listed[0].Handles) != 4 {
		t.Fatalf("ListAgentDomains = %+v", listed)
	}

	// Stop revokes all 4 handles, unregisters from busreg, destroys domain, emits event.
	stopRes, e := iv.StopAgentDomain(AgentStopRequest{Domain: info.Domain})
	if e != nil {
		t.Fatalf("StopAgentDomain: %v", e)
	}
	if !stopRes.OK || stopRes.Domain != info.Domain || len(stopRes.RevokedCaps) != 4 {
		t.Fatalf("unexpected StopAgentDomain result: %+v", stopRes)
	}
	if len(fc.revoked) != 4 {
		t.Fatalf("expected 4 revoked caps, got %v", fc.revoked)
	}
	if len(fb.removes) != 1 || fb.removes[0] != info.Identity {
		t.Fatalf("expected busreg RemoveDomain(%s), got %v", info.Identity, fb.removes)
	}
	if calls := fk.Log(); calls[len(calls)-1] != "destroy "+info.Domain {
		t.Fatalf("expected runner destroy %s, got calls %v", info.Domain, calls)
	}
	if len(iv.ListAgentDomains()) != 0 {
		t.Fatalf("expected empty list after stop")
	}

	mu.Lock()
	defer mu.Unlock()
	if len(events) != 2 || events[0].topic != prov.TopicAgentDomainSpawned || events[1].topic != prov.TopicAgentDomainStopped || len(events[1].ev.RevokedCaps) != 4 {
		t.Fatalf("unexpected agent domain events: %+v", events)
	}
}

func TestAgentDomainRefusesInvalidGrantsAndRollsBackOnMintFailure(t *testing.T) {
	fk := &domain.Fake{}
	fb := &fakeBus{}
	fc := &fakeAgentCaps{failAt: 2}
	iv := &Invoker{Runner: fk, Bus: fb, Caps: fc}

	for _, tc := range []struct {
		name string
		req  AgentSpawnRequest
	}{
		{"relative root", AgentSpawnRequest{Roots: []AgentRootGrant{{Path: "relative/dir"}}}},
		{"invalid mode", AgentSpawnRequest{Roots: []AgentRootGrant{{Path: "/tmp", Mode: "admin"}}}},
		{"bare registry verb", AgentSpawnRequest{Verbs: []string{"registry"}}},
		{"bad ui service", AgentSpawnRequest{UIServices: []string{"notui.foo"}}},
		{"negative ttl", AgentSpawnRequest{TTLSeconds: -1}},
	} {
		if _, e := iv.SpawnAgentDomain(tc.req); e == nil || e.Code != "bad_request" {
			t.Errorf("%s: got %+v, want bad_request", tc.name, e)
		}
	}

	// Mint failure on 2nd handle must roll back 1st handle, unregister, and destroy domain.
	_, e := iv.SpawnAgentDomain(AgentSpawnRequest{
		Slug:  "rollback",
		Verbs: []string{"org.aurora.demo/copy@v1", "org.aurora.demo/read@v1"},
	})
	if e == nil || e.Code != "cap_mint_failed" {
		t.Fatalf("expected cap_mint_failed, got %+v", e)
	}
	if len(fc.revoked) != 1 || fc.revoked[0] != "cap:agent-1" {
		t.Fatalf("expected rollback revoke of cap:agent-1, got %v", fc.revoked)
	}
	if len(fb.removes) != 1 {
		t.Fatalf("expected busreg rollback RemoveDomain, got %v", fb.removes)
	}
	if len(iv.ListAgentDomains()) != 0 {
		t.Fatalf("expected no lingering agent domains after failed spawn")
	}
}
