package invoke

import (
	"encoding/json"
	"reflect"
	"sort"
	"testing"

	contract "github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/contracts/manifest"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

// The registry.invoke@v1 request has exactly one Go shape — contract.Request,
// which this package decodes and every client builds — so there is nothing to
// compare for it. The reply does not: the controller answers with typed
// provenance, grants and approval, and a client reads those three raw rather
// than import this package. These tests are what stops the two readings of
// that one message from drifting apart in silence.

func wireKeys(t *testing.T, v any) []string {
	t.Helper()
	b, err := json.Marshal(v)
	if err != nil {
		t.Fatal(err)
	}
	var m map[string]json.RawMessage
	if err := json.Unmarshal(b, &m); err != nil {
		t.Fatal(err)
	}
	ks := make([]string, 0, len(m))
	for k := range m {
		ks = append(ks, k)
	}
	sort.Strings(ks)
	return ks
}

// fullResult is a reply with every field set, so marshalling cannot hide one
// behind omitempty.
func fullResult() *Result {
	return &Result{
		OK: true, Output: "/out/o.png", Result: json.RawMessage(`{"width":1}`),
		Isolated:      true,
		Committed:     "external",
		Grants:        []prov.Grant{{Path: "/in.png", Mode: "ro", Source: "ambient", Cap: "cap:aa"}},
		NeedsApproval: true,
		Approval:      &prov.Approval{Required: true, Route: "interactive", Decision: "allow", RequestID: "r1", At: "2026-01-01T00:00:00Z"},
		CapNote:       "note", Log: "stderr tail",
		Provenance: &prov.Record{File: "/out/o.png", App: "org.aurora.demo", Verb: "copy@v1",
			Inputs: []string{"/in.png"}, Args: json.RawMessage(`{}`), Isolated: true, Committed: "external"},
	}
}

// TestResultFieldSetsAreAccountedFor pins which wire field belongs to which
// side. Adding, renaming or retagging a field on either struct breaks it, and
// the fix is to decide deliberately whether the other side should see the
// field — not to re-run with the new name.
func TestResultFieldSetsAreAccountedFor(t *testing.T) {
	// Shared: the same key, read at both fidelities.
	shared := []string{"approval", "committed", "grants", "isolated", "ok", "output", "provenance", "result"}
	// Server only: a client has no use for these, and they are not in
	// contract.Result on purpose.
	serverOnly := []string{"cap_note", "log", "needs_approval"}
	// Client only: carried in the error envelope, not in a success reply, so
	// the controller's Result never produces them (see Error).
	clientOnly := []string{"detail", "error"}

	want := append(append([]string{}, shared...), serverOnly...)
	sort.Strings(want)
	if got := wireKeys(t, fullResult()); !reflect.DeepEqual(got, want) {
		t.Errorf("controller reply fields:\n got %v\nwant %v", got, want)
	}

	iso := true
	full := contract.Result{OK: true, Output: "o", Result: json.RawMessage(`{}`), Isolated: &iso,
		Committed:  "external",
		Provenance: json.RawMessage(`{}`), Grants: json.RawMessage(`[]`), Approval: json.RawMessage(`{}`),
		Error: "e", Detail: "d"}
	want = append(append([]string{}, shared...), clientOnly...)
	sort.Strings(want)
	if got := wireKeys(t, full); !reflect.DeepEqual(got, want) {
		t.Errorf("contract reply fields:\n got %v\nwant %v", got, want)
	}
}

// TestContractReadsEveryFieldItClaims runs the real reply through the real
// client decode. Every field contract.Result declares as shared must arrive
// populated; a rename on the server side leaves one of them zero.
func TestContractReadsEveryFieldItClaims(t *testing.T) {
	b, err := json.Marshal(fullResult())
	if err != nil {
		t.Fatal(err)
	}
	var got contract.Result
	if err := json.Unmarshal(b, &got); err != nil {
		t.Fatalf("a client cannot decode the controller's reply: %v", err)
	}
	switch {
	case !got.OK:
		t.Error("ok did not survive")
	case got.Output != "/out/o.png":
		t.Errorf("output did not survive: %q", got.Output)
	case len(got.Result) == 0:
		t.Error("result did not survive")
	case got.Isolated == nil || !*got.Isolated:
		t.Errorf("isolated did not survive: %v", got.Isolated)
	case got.Committed != "external":
		t.Errorf("committed did not survive: %q", got.Committed)
	case len(got.Grants) == 0:
		t.Error("grants did not survive")
	case len(got.Approval) == 0:
		t.Error("approval did not survive")
	case len(got.Provenance) == 0:
		t.Error("provenance did not survive")
	}
	// The raw fields are the typed ones verbatim, not a reshaping of them.
	gr, _ := json.Marshal(fullResult().Grants)
	if string(got.Grants) != string(gr) {
		t.Errorf("grants reshaped:\n got %s\nwant %s", got.Grants, gr)
	}
}

// TestEffectVocabularyIsOneVocabulary checks the Go spellings of the verb
// effect class agree. The first half is now a compile-time identity --
// manifest.Effect is an ALIAS of invoke.Effect and the constants are
// re-exports -- so it stands as a tripwire: it stops compiling, rather than
// failing, if someone re-forks the vocabulary into two defined types.
//
// The second half is the part that can still break. Nothing makes the
// controller's idea of which classes need approval match the contract's
// Gated; they are separate code, and an agent and a person seeing different
// verbs as risky is the bug this catches.
//
// contracts/invoke carries the matching check for the compositor's Rust copy.
func TestEffectVocabularyIsOneVocabulary(t *testing.T) {
	for _, c := range []struct {
		m manifest.Effect
		w string
	}{
		{manifest.EffectRead, contract.EffectRead},
		{manifest.EffectWrite, contract.EffectWrite},
		{manifest.EffectDestructive, contract.EffectDestructive},
		{manifest.EffectExternal, contract.EffectExternal},
	} {
		if string(c.m) != c.w {
			t.Errorf("manifest %q and contract %q are not the same class", c.m, c.w)
		}
	}
	// What the controller gates and what the contract says it gates must be
	// the same set, or an agent and a person see different verbs as risky.
	for _, e := range []manifest.Effect{manifest.EffectRead, manifest.EffectWrite,
		manifest.EffectDestructive, manifest.EffectExternal, manifest.Effect("")} {
		gated := e == manifest.EffectDestructive || e == manifest.EffectExternal || e == ""
		if contract.Gated(string(e)) != gated {
			t.Errorf("effect %q: contract.Gated says %v, the controller treats it as %v",
				e, contract.Gated(string(e)), gated)
		}
	}
}
