package invoke

import (
	"encoding/json"
	"os"
	"path/filepath"
	"reflect"
	"sort"
	"strings"
	"testing"
)

func keys(t *testing.T, v any) []string {
	t.Helper()
	b, err := json.Marshal(v)
	if err != nil {
		t.Fatal(err)
	}
	var m map[string]json.RawMessage
	if err := json.Unmarshal(b, &m); err != nil {
		t.Fatal(err)
	}
	var ks []string
	for k := range m {
		ks = append(ks, k)
	}
	sort.Strings(ks)
	return ks
}

// TestRequestWireFields pins the wire field set of registry.invoke@v1. It
// fails if a field is added, renamed or retagged on either side, which is the
// whole reason there is only one Request: the controller decodes this struct.
func TestRequestWireFields(t *testing.T) {
	r := Request{App: "a", Verb: "v@v1", Input: "/in", Inputs: []string{"/in", "/in2"}, Output: "/out",
		Args:          map[string]json.RawMessage{"n": json.RawMessage(`1`)},
		GatewayCallID: "0123456789abcdef0123456789abcdef",
		Ticket:        "t", InputTickets: []string{"t1", "t2"}, OutputTicket: "ot", MayBlock: true}
	want := []string{"app", "args", "gateway_call_id", "input", "input_tickets", "inputs", "output", "output_ticket", "ticket", "verb"}
	if got := keys(t, r); !reflect.DeepEqual(got, want) {
		t.Fatalf("invoke request wire fields:\n got %v\nwant %v", got, want)
	}
}

func TestRequestAllInputs(t *testing.T) {
	cases := []struct {
		name string
		req  Request
		want []string
	}{
		{"empty", Request{}, nil},
		{"single input", Request{Input: "/a"}, []string{"/a"}},
		{"inputs only", Request{Inputs: []string{"/a", "/b"}}, []string{"/a", "/b"}},
		{"input mirrors inputs[0]", Request{Input: "/a", Inputs: []string{"/a", "/b"}}, []string{"/a", "/b"}},
		{"distinct input and inputs", Request{Input: "/a", Inputs: []string{"/b", "/c"}}, []string{"/a", "/b", "/c"}},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			if got := c.req.AllInputs(); !reflect.DeepEqual(got, c.want) {
				t.Fatalf("AllInputs() = %v, want %v", got, c.want)
			}
		})
	}
}

// TestMayBlockIsNotWireState is the guarantee that lets Request carry one
// transport hint without that hint becoming part of the protocol.
func TestMayBlockIsNotWireState(t *testing.T) {
	with, _ := json.Marshal(Request{App: "a", Verb: "v", MayBlock: true})
	without, _ := json.Marshal(Request{App: "a", Verb: "v"})
	if string(with) != string(without) {
		t.Fatalf("MayBlock reached the wire: %s != %s", with, without)
	}
	var back Request
	if err := json.Unmarshal([]byte(`{"app":"a","verb":"v","MayBlock":true,"may_block":true}`), &back); err != nil {
		t.Fatal(err)
	}
	if back.MayBlock {
		t.Fatal("MayBlock was set from the wire")
	}
}

func TestResultWireFields(t *testing.T) {
	iso := true
	r := Result{OK: true, Output: "/o", Result: json.RawMessage(`{}`), Isolated: &iso,
		Committed:  "external",
		Provenance: json.RawMessage(`{}`), Grants: json.RawMessage(`[]`),
		Approval: json.RawMessage(`{}`), Error: "e", Detail: "d"}
	want := []string{"approval", "committed", "detail", "error", "grants", "isolated", "ok", "output", "provenance", "result"}
	if got := keys(t, r); !reflect.DeepEqual(got, want) {
		t.Fatalf("invoke result wire fields:\n got %v\nwant %v", got, want)
	}
}

func TestEncodeArgsRoundTrip(t *testing.T) {
	in := map[string]any{"n": int64(3), "s": "x", "b": true}
	enc, err := EncodeArgs(in)
	if err != nil {
		t.Fatal(err)
	}
	if string(enc["n"]) != "3" {
		t.Fatalf("int64 lost its shape: %s", enc["n"])
	}
	dec, err := DecodeArgs(enc)
	if err != nil {
		t.Fatal(err)
	}
	if dec["s"] != "x" || dec["b"] != true {
		t.Fatalf("round trip: %#v", dec)
	}
	if got, _ := EncodeArgs(nil); got != nil {
		t.Fatal("nil args should encode to nil so the field is omitted")
	}
}

func TestGatedCoversEveryClass(t *testing.T) {
	for _, c := range []struct {
		effect string
		gated  bool
	}{
		{EffectRead, false}, {EffectWrite, false},
		{EffectDestructive, true}, {EffectExternal, true},
		{"", true}, {"nominal", true}, {"nuke", true},
	} {
		if Gated(c.effect) != c.gated {
			t.Errorf("Gated(%q) = %v, want %v", c.effect, !c.gated, c.gated)
		}
	}
	if v := (Verb{Effect: EffectExternal}); !v.NeedsApproval() {
		t.Error("external verbs need approval")
	}
}

// TestRustMirrorAgrees checks the compositor's copy of this vocabulary
// (compositor/src/trusted/socket.rs) spells the same four classes. The
// compositor cannot import Go, so this is the only thing standing between the
// two spellings. It skips when the compositor source is not alongside, so a
// standalone copy of this module still builds and tests.
func TestRustMirrorAgrees(t *testing.T) {
	path := filepath.Join("..", "..", "compositor", "src", "trusted", "socket.rs")
	src, err := os.ReadFile(path)
	if err != nil {
		t.Skipf("no compositor source alongside this module: %v", err)
	}
	for name, want := range map[string]string{
		"READ": EffectRead, "WRITE": EffectWrite,
		"DESTRUCTIVE": EffectDestructive, "EXTERNAL": EffectExternal,
	} {
		decl := "pub const " + name + ": &str = \"" + want + "\";"
		if !strings.Contains(string(src), decl) {
			t.Errorf("%s does not declare %s", path, decl)
		}
	}
}
