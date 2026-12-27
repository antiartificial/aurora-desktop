package prov

import (
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"syscall"
	"testing"
)

func TestTaintUnionSortsDeduplicatesAndDropsEmpty(t *testing.T) {
	got := TaintUnion(
		[]string{"untrusted:web", " pii:email ", "", "   "},
		[]string{"pii:email", "secret:token"},
		nil,
	)
	want := []string{"pii:email", "secret:token", "untrusted:web"}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("TaintUnion = %v, want %v", got, want)
	}
	if empty := TaintUnion(nil, []string{"", "  "}); empty != nil {
		t.Fatalf("TaintUnion(empty) = %v, want nil", empty)
	}
}

func TestTaintSubtract(t *testing.T) {
	base := []string{"pii:email", "secret:token", "untrusted:web"}
	got := TaintSubtract(base, []string{"untrusted:web", "other"})
	want := []string{"pii:email", "secret:token"}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("TaintSubtract = %v, want %v", got, want)
	}
	if none := TaintSubtract(base, base); none != nil {
		t.Fatalf("TaintSubtract(all) = %v, want nil", none)
	}
}

func TestValidateTaintLabel(t *testing.T) {
	for _, valid := range []string{"untrusted:web", "pii/email", "source.gmail-1", "a"} {
		if err := ValidateTaintLabel(valid); err != nil {
			t.Errorf("ValidateTaintLabel(%q) unexpected error: %v", valid, err)
		}
	}
	for _, bad := range []string{"", " leading", "has space", "-leading-dash", "bad\nline", "bad;semi"} {
		if err := ValidateTaintLabel(bad); err == nil {
			t.Errorf("ValidateTaintLabel(%q) = nil, want error", bad)
		}
	}
}

func TestTaintXattrRoundTripAndEffectiveTaint(t *testing.T) {
	// Prefer a temp dir under current working directory (btrfs on dev host) if
	// /tmp lacks user xattr support; fall back to t.TempDir() and skip only if
	// xattrs are unsupported.
	dir := t.TempDir()
	probe := filepath.Join(dir, "probe")
	_ = os.WriteFile(probe, []byte("x"), 0o600)
	if err := WriteTaint(probe, []string{"probe:ok"}); errors.Is(err, syscall.ENOTSUP) || errors.Is(err, syscall.EOPNOTSUPP) || errors.Is(err, syscall.EPERM) {
		wd, wdErr := os.Getwd()
		if wdErr == nil {
			if alt, mkErr := os.MkdirTemp(wd, ".taint-xattr-test-*"); mkErr == nil {
				t.Cleanup(func() { os.RemoveAll(alt) })
				dir = alt
			}
		}
	}

	f := filepath.Join(dir, "doc.txt")
	if err := os.WriteFile(f, []byte("hello"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := WriteTaint(f, []string{"untrusted:web", "pii:email", "untrusted:web"}); err != nil {
		if errors.Is(err, syscall.ENOTSUP) || errors.Is(err, syscall.EOPNOTSUPP) || errors.Is(err, syscall.EPERM) {
			t.Skipf("filesystem has no user xattrs: %v", err)
		}
		t.Fatal(err)
	}
	got, err := ReadTaint(f)
	if err != nil {
		t.Fatal(err)
	}
	want := []string{"pii:email", "untrusted:web"}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("ReadTaint = %v, want %v", got, want)
	}

	// EffectiveTaint merges user.aurora.taint and user.aurora.provenance.Taint.
	rec := Record{File: f, App: "org.aurora.demo", Verb: "copy@v1", Inputs: []string{"/in"}, Args: []byte(`{}`), Taint: []string{"secret:key"}, TS: "t1"}
	if err := Write(f, rec); err != nil {
		t.Fatal(err)
	}
	eff := EffectiveTaint(f)
	wantEff := []string{"pii:email", "secret:key", "untrusted:web"}
	if !reflect.DeepEqual(eff, wantEff) {
		t.Fatalf("EffectiveTaint = %v, want %v", eff, wantEff)
	}

	// Clearing taint removes the xattr cleanly.
	if err := WriteTaint(f, nil); err != nil {
		t.Fatal(err)
	}
	if after, err := ReadTaint(f); err != nil || after != nil {
		t.Fatalf("ReadTaint after clear = %v, %v, want nil, nil", after, err)
	}
}
