package surface

import (
	"bytes"
	"encoding/json"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
)

func TestValidateRejectsWhatTheShellCannotDraw(t *testing.T) {
	cases := []struct {
		name string
		d    Descriptor
	}{
		{"no app", Descriptor{Title: "t"}},
		{"no id", Descriptor{App: "a", Actions: []Action{{Label: "x", Effect: EffectRead}}}},
		{"duplicate id", Descriptor{App: "a", Actions: []Action{
			{ID: "open", Label: "x", Effect: EffectRead},
			{ID: "open", Label: "y", Effect: EffectRead},
		}}},
		{"unknown effect", Descriptor{App: "a", Actions: []Action{{ID: "open", Effect: "maybe"}}}},
	}
	for _, c := range cases {
		if err := c.d.Validate(); err == nil {
			t.Errorf("%s: expected an error", c.name)
		}
	}
}

func TestMarshalIsCanonical(t *testing.T) {
	a := Descriptor{App: "org.example.atlas", Title: "Atlas",
		Actions: []Action{
			{ID: "rename", Label: "Rename", Effect: EffectWrite, Grants: []string{"fs:write", "fs:read"}},
			{ID: "open", Label: "Open", Effect: EffectRead},
		},
		Grants: []string{"fs:write", "fs:read"}}
	b := Descriptor{App: "org.example.atlas", Title: "Atlas",
		Actions: []Action{
			{ID: "open", Label: "Open", Effect: EffectRead},
			{ID: "rename", Label: "Rename", Effect: EffectWrite, Grants: []string{"fs:read", "fs:write"}},
		},
		Grants: []string{"fs:read", "fs:write"}}

	ab, err := a.Marshal()
	if err != nil {
		t.Fatal(err)
	}
	bb, err := b.Marshal()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(ab, bb) {
		t.Fatalf("the same surface produced two encodings:\n%s\n%s", ab, bb)
	}
}

func TestRoundTripKeepsTheContract(t *testing.T) {
	d := Descriptor{App: "a", Title: "t", Actions: []Action{{ID: "open", Label: "Open", Effect: EffectRead}}}
	b, err := d.Marshal()
	if err != nil {
		t.Fatal(err)
	}
	got, err := Unmarshal(b)
	if err != nil {
		t.Fatal(err)
	}
	if got.App != d.App || len(got.Actions) != 1 || got.Actions[0].ID != "open" {
		t.Fatalf("round trip lost the surface: %+v", got)
	}
}

func TestUnmarshalValidates(t *testing.T) {
	bad := []byte(`{"app":"a","actions":[{"id":"x","effect":"nonsense"}]}`)
	if _, err := Unmarshal(bad); err == nil {
		t.Fatal("an unknown effect must be refused")
	}
	// and json.Unmarshal alone must not be the path anyone takes
	var raw map[string]any
	if err := json.Unmarshal(bad, &raw); err != nil {
		t.Fatal(err)
	}
}

func TestShellChromeSurvivesAndDefaultsOff(t *testing.T) {
	// A claim the shell has to honour, so it must not be dropped in the round trip -- an app that
	// opted out of drawing its own chrome would keep drawing it, and the user would see two headers.
	on := Descriptor{App: "a", Title: "t", ShellChrome: true}
	b, err := on.Marshal()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Contains(b, []byte(`"shell_chrome":true`)) {
		t.Fatalf("the claim was dropped: %s", b)
	}
	got, err := Unmarshal(b)
	if err != nil {
		t.Fatal(err)
	}
	if !got.ShellChrome {
		t.Fatal("shell_chrome did not survive the round trip")
	}

	off := Descriptor{App: "a", Title: "t"}
	b2, err := off.Marshal()
	if err != nil {
		t.Fatal(err)
	}
	if bytes.Contains(b2, []byte("shell_chrome")) {
		t.Fatalf("the default must not be emitted: %s", b2)
	}
}

func TestEmptyActionsEncodeAsAList(t *testing.T) {
	// Three languages decode this: [] is a list everywhere, null is only a list in two of them.
	b, err := Descriptor{App: "a", Title: "t"}.Marshal()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Contains(b, []byte(`"actions":[]`)) {
		t.Fatalf("empty actions must be [], not null: %s", b)
	}
}

func TestValidateRefusesACapabilityClassInAnActionID(t *testing.T) {
	// The toolkit refuses act:open@ui:write instead of minting the verb id "open@ui:write"
	// (surface.cpp parse_action). The wire side must refuse the same id, or a hand-composed
	// descriptor validates here and produces a button no app can run.
	d := Descriptor{App: "a", Title: "t", Actions: []Action{
		{ID: "open@ui:write", Label: "open", Effect: EffectRead},
	}}
	err := d.Validate()
	if err == nil {
		t.Fatal("a capability class in an action id must be refused, not accepted")
	}
	if !strings.Contains(err.Error(), "names a capability class") {
		t.Fatalf("the refusal must name the mistake, got: %v", err)
	}
	// And the same descriptor must not encode.
	if _, merr := d.Marshal(); merr == nil {
		t.Fatal("Marshal must refuse what Validate refuses")
	}
}

// ---- the shared corpus -------------------------------------------------------------------
//
// testdata/cases.json is read by this suite, by kits/ui/tests/test_surface.cpp and by the
// compositor's header tests. Three validators, one corpus: each side keeps its own
// implementation (the compositor must not trust the controller's validation), so the only thing
// that stops them drifting is a case list none of them owns. testdata/README.md has the shape.

type corpusAction struct {
	ID     string   `json:"id"`
	Grants []string `json:"grants"`
}

type corpusCase struct {
	Name          string          `json:"name"`
	Note          string          `json:"note"`
	Accept        bool            `json:"accept"`
	Descriptor    json.RawMessage `json:"descriptor"`
	Canonical     string          `json:"canonical"`
	ExpectActions []corpusAction  `json:"expect_actions"`
	ExpectGrants  []string        `json:"expect_grants"`
	ErrorContains string          `json:"error_contains"`
}

func readCorpus(t *testing.T) []corpusCase {
	t.Helper()
	b, err := os.ReadFile(filepath.Join("testdata", "cases.json"))
	if err != nil {
		t.Fatalf("the shared corpus is missing: %v", err)
	}
	var doc struct {
		Cases []corpusCase `json:"cases"`
	}
	if err := json.Unmarshal(b, &doc); err != nil {
		t.Fatalf("testdata/cases.json is not readable: %v", err)
	}
	if len(doc.Cases) == 0 {
		t.Fatal("the corpus is empty, so a green run would prove nothing")
	}
	return doc.Cases
}

func TestCorpus(t *testing.T) {
	for _, c := range readCorpus(t) {
		t.Run(c.Name, func(t *testing.T) {
			got, err := Unmarshal(c.Descriptor)
			if !c.Accept {
				if err == nil {
					t.Fatalf("accepted what the corpus rejects: %s\n  because: %s", c.Descriptor, c.Note)
				}
				if !strings.Contains(err.Error(), c.ErrorContains) {
					t.Fatalf("the refusal does not name the mistake\n  want substring: %q\n  got: %v", c.ErrorContains, err)
				}
				return
			}
			if err != nil {
				t.Fatalf("rejected what the corpus accepts: %v\n  because: %s", err, c.Note)
			}

			// The canonical bytes, exactly. An encoder that escapes or orders differently
			// produces different bytes for the same surface, and a golden diff goes blind.
			b, err := got.Marshal()
			if err != nil {
				t.Fatalf("a valid descriptor did not encode: %v", err)
			}
			if c.Canonical == "" {
				t.Fatalf("the case states no canonical bytes; they are:\n%s", b)
			}
			if string(b) != c.Canonical {
				t.Fatalf("the canonical bytes drifted\n  got:  %s\n  want: %s", b, c.Canonical)
			}

			// Re-reading those bytes must give the order the corpus states. This is the half
			// the compositor checks, so Go must agree with it and not only with itself.
			again, err := Unmarshal(b)
			if err != nil {
				t.Fatalf("the canonical bytes did not decode: %v", err)
			}
			if len(again.Actions) != len(c.ExpectActions) {
				t.Fatalf("got %d actions, want %d", len(again.Actions), len(c.ExpectActions))
			}
			for i, want := range c.ExpectActions {
				if again.Actions[i].ID != want.ID {
					t.Errorf("action %d is %q, want %q", i, again.Actions[i].ID, want.ID)
				}
				if !slices.Equal(nonNilStrings(again.Actions[i].Grants), nonNilStrings(want.Grants)) {
					t.Errorf("action %q grants are %v, want %v", want.ID, again.Actions[i].Grants, want.Grants)
				}
			}
			if !slices.Equal(nonNilStrings(again.Grants), nonNilStrings(c.ExpectGrants)) {
				t.Errorf("surface grants are %v, want %v", again.Grants, c.ExpectGrants)
			}
		})
	}
}

func nonNilStrings(s []string) []string {
	if s == nil {
		return []string{}
	}
	return s
}

func TestCorpusStillCoversTheRulesTheSidesDisagreedOn(t *testing.T) {
	// Deleting a case is how a corpus goes quietly green. These two are the rules the compositor
	// was missing, so losing them would be losing the reason this corpus exists.
	want := map[string]bool{
		"action-id-names-a-capability-class": false,
		"per-action-grants-sort":             false,
	}
	for _, c := range readCorpus(t) {
		if _, ok := want[c.Name]; ok {
			want[c.Name] = true
		}
	}
	for name, found := range want {
		if !found {
			t.Errorf("the corpus no longer has the case %q", name)
		}
	}
}
