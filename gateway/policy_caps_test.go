package gateway

import (
	"errors"
	"os"
	"path/filepath"
	"slices"
	"testing"
	"time"
)

func TestPolicyAllowsUIAndValidation(t *testing.T) {
	p := &Policy{
		Label:      "ui-only",
		UIServices: []string{"ui.kitchensink", "ui.atlas"},
	}
	if err := p.Validate(); err != nil {
		t.Fatalf("ui-only policy should validate: %v", err)
	}
	if !p.AllowsUI("ui.kitchensink") || !p.AllowsUI("ui.atlas") {
		t.Fatalf("expected listed ui services to be allowed")
	}
	for _, bad := range []string{"", "ui.", "kitchensink", "ui.other", "ui.bad/slash", "app.a"} {
		if p.AllowsUI(bad) {
			t.Errorf("AllowsUI(%q) = true, want false", bad)
		}
	}

	// Reject malformed or duplicate ui_services in Validate.
	for _, invalid := range [][]string{
		{"kitchensink"},
		{"ui."},
		{"ui.a", "ui.a"},
		{"ui.bad space"},
	} {
		bad := &Policy{UIServices: invalid}
		if err := bad.Validate(); err == nil {
			t.Errorf("Validate() with UIServices=%v succeeded, want error", invalid)
		}
	}
}

func TestPolicyFromCapsDerivesFileServiceSystemAndUI(t *testing.T) {
	root, _ := filepath.EvalSymlinks(t.TempDir())
	sub := filepath.Join(root, "docs")
	if err := os.MkdirAll(sub, 0o755); err != nil {
		t.Fatal(err)
	}
	future := time.Now().Add(time.Hour)
	holder := "domain:agent-photo:11223344"

	handles := []CapHandle{
		{ID: "c1", Resource: "file:" + sub, Rights: "read,write,destroy", Holder: holder, Minter: "uid1000:controllerd", Expires: &future},
		{ID: "c2", Resource: "service:org.aurora.magick", Rights: "use", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "c3", Resource: "service:org.aurora.notes/summarize@v1", Rights: "use", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "c4", Resource: "service:registry/system.network@v1", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
		// Non-allowlisted system verb must be ignored and must not add "registry" to Apps.
		{ID: "c5", Resource: "service:registry/system.reboot@v1", Rights: "use", Holder: holder, Minter: "uid1000:controllerd"},
		// Bare registry handle must not add "registry" to Apps.
		{ID: "c6", Resource: "service:registry", Rights: "use", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "c7", Resource: "ui:read:ui.kitchensink", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "c8", Resource: "service:ui.atlas", Rights: "use", Holder: holder, Minter: "uid1000:controllerd"},
		// ui.* with write-only rights must not be allowed.
		{ID: "c9", Resource: "service:ui.secret", Rights: "write", Holder: holder, Minter: "uid1000:controllerd"},
	}

	p, err := PolicyFromCaps(holder, handles, nil)
	if err != nil {
		t.Fatalf("PolicyFromCaps: %v", err)
	}
	if p.Label != holder {
		t.Errorf("Label = %q, want %q", p.Label, holder)
	}
	if !slices.Equal(p.Roots, []string{sub}) {
		t.Errorf("Roots = %v, want [%s]", p.Roots, sub)
	}
	if !slices.Equal(p.Effects, []string{"destructive", "read", "write"}) {
		t.Errorf("Effects = %v, want [destructive read write]", p.Effects)
	}
	if !slices.Equal(p.Apps, []string{"org.aurora.magick", "org.aurora.notes"}) {
		t.Errorf("Apps = %v, want [org.aurora.magick org.aurora.notes]", p.Apps)
	}
	if !slices.Equal(p.SystemVerbs, []string{"system.network@v1"}) {
		t.Errorf("SystemVerbs = %v, want [system.network@v1]", p.SystemVerbs)
	}
	if !slices.Equal(p.UIServices, []string{"ui.atlas", "ui.kitchensink"}) {
		t.Errorf("UIServices = %v, want [ui.atlas ui.kitchensink]", p.UIServices)
	}
	if p.AllowsUI("ui.secret") {
		t.Errorf("ui.secret with write-only rights must not be allowed")
	}
}

func TestPolicyFromCapsIntersectsBaseAndNeverWidens(t *testing.T) {
	root, _ := filepath.EvalSymlinks(t.TempDir())
	allowedSub := filepath.Join(root, "allowed")
	narrowSub := filepath.Join(allowedSub, "narrow")
	outside := filepath.Join(root, "outside")
	for _, d := range []string{narrowSub, outside} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}

	base := &Policy{
		Label:       "operator-cap",
		Apps:        []string{"org.aurora.magick"},
		Effects:     []string{"read", "write"},
		Roots:       []string{allowedSub},
		SystemVerbs: []string{"system.network@v1"},
		UIServices:  []string{"ui.atlas"},
	}
	holder := "domain:agent-1:abcd"

	handles := []CapHandle{
		// Narrower than base root: keeps narrowSub and read only.
		{ID: "h1", Resource: "file:" + narrowSub, Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
		// Outside base root with write+destroy: must be rejected and NOT leak write/destructive into Effects.
		{ID: "h2", Resource: "file:" + outside, Rights: "write,destroy", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "h3", Resource: "service:org.aurora.magick", Rights: "use", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "h4", Resource: "service:org.aurora.other", Rights: "use", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "h5", Resource: "service:registry/system.network@v1", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "h6", Resource: "service:registry/system.display@v1", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "h7", Resource: "ui:read:ui.atlas", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "h8", Resource: "ui:read:ui.secret", Rights: "read", Holder: holder, Minter: "uid1000:controllerd"},
	}

	p, err := PolicyFromCaps(holder, handles, base)
	if err != nil {
		t.Fatalf("PolicyFromCaps with base: %v", err)
	}
	if p.Label != "operator-cap" {
		t.Errorf("Label = %q, want operator-cap", p.Label)
	}
	if !slices.Equal(p.Roots, []string{narrowSub}) {
		t.Errorf("Roots = %v, want [%s]", p.Roots, narrowSub)
	}
	if !slices.Equal(p.Effects, []string{"read"}) {
		t.Errorf("Effects = %v, want [read] (outside handle rights must not leak)", p.Effects)
	}
	if !slices.Equal(p.Apps, []string{"org.aurora.magick"}) {
		t.Errorf("Apps = %v, want [org.aurora.magick]", p.Apps)
	}
	if !slices.Equal(p.SystemVerbs, []string{"system.network@v1"}) {
		t.Errorf("SystemVerbs = %v, want [system.network@v1]", p.SystemVerbs)
	}
	if !slices.Equal(p.UIServices, []string{"ui.atlas"}) {
		t.Errorf("UIServices = %v, want [ui.atlas]", p.UIServices)
	}

	// Broader handle root than base root must narrow to base root.
	broaderHandles := []CapHandle{
		{ID: "b1", Resource: "file:" + root, Rights: "read,write,destroy", Holder: holder, Minter: "uid1000:controllerd"},
		{ID: "b2", Resource: "service:org.aurora.magick", Rights: "use", Holder: holder, Minter: "uid1000:controllerd"},
	}
	p2, err := PolicyFromCaps(holder, broaderHandles, base)
	if err != nil {
		t.Fatalf("PolicyFromCaps with broader handle: %v", err)
	}
	if !slices.Equal(p2.Roots, []string{allowedSub}) {
		t.Errorf("broader handle Roots = %v, want narrowed [%s]", p2.Roots, allowedSub)
	}
	if !slices.Equal(p2.Effects, []string{"read", "write"}) {
		t.Errorf("broader handle Effects = %v, want [read write] (destructive not in base)", p2.Effects)
	}
}

func TestPolicyFromCapsRejectsUntrustedMinterWrongHolderExpiredAndEmpty(t *testing.T) {
	root, _ := filepath.EvalSymlinks(t.TempDir())
	holder := "domain:agent-1:abcd"
	past := time.Now().Add(-time.Minute)

	cases := map[string]struct {
		holder  string
		handles []CapHandle
		base    *Policy
	}{
		"empty handles": {
			holder:  holder,
			handles: nil,
		},
		"empty holder": {
			holder: "",
			handles: []CapHandle{
				{ID: "c1", Resource: "file:" + root, Rights: "read", Holder: holder, Minter: "uid1000:ctl"},
			},
		},
		"wrong holder": {
			holder: holder,
			handles: []CapHandle{
				{ID: "c1", Resource: "file:" + root, Rights: "read", Holder: "domain:other:9999", Minter: "uid1000:ctl"},
				{ID: "c2", Resource: "service:app.a", Rights: "use", Holder: "domain:other:9999", Minter: "uid1000:ctl"},
			},
		},
		"domain-minted (untrusted minter)": {
			holder: holder,
			handles: []CapHandle{
				{ID: "c1", Resource: "file:" + root, Rights: "read", Holder: holder, Minter: holder},
				{ID: "c2", Resource: "service:app.a", Rights: "use", Holder: holder, Minter: "domain:attacker:deadbeef"},
				{ID: "c3", Resource: "ui:read:ui.kitchensink", Rights: "read", Holder: holder, Minter: "untrusted"},
			},
		},
		"expired handle": {
			holder: holder,
			handles: []CapHandle{
				{ID: "c1", Resource: "file:" + root, Rights: "read", Holder: holder, Minter: "uid1000:ctl", Expires: &past},
			},
		},
		"zero or non-granting rights": {
			holder: holder,
			handles: []CapHandle{
				{ID: "c1", Resource: "file:" + root, Rights: "none", Holder: holder, Minter: "uid1000:ctl"},
				{ID: "c2", Resource: "file:" + root, Rights: "enumerate", Holder: holder, Minter: "uid1000:ctl"},
				{ID: "c3", Resource: "service:app.a", Rights: "", Holder: holder, Minter: "uid1000:ctl"},
				{ID: "c4", Resource: "ui:read:ui.atlas", Rights: "none", Holder: holder, Minter: "uid1000:ctl"},
			},
		},
		"disjoint from base fails closed": {
			holder: holder,
			handles: []CapHandle{
				{ID: "c1", Resource: "service:app.b", Rights: "use", Holder: holder, Minter: "uid1000:ctl"},
				{ID: "c2", Resource: "ui:read:ui.other", Rights: "read", Holder: holder, Minter: "uid1000:ctl"},
			},
			base: &Policy{
				Label: "strict",
				Apps:  []string{"app.a"},
				Roots: []string{root},
			},
		},
	}

	for name, tc := range cases {
		t.Run(name, func(t *testing.T) {
			p, err := PolicyFromCaps(tc.holder, tc.handles, tc.base)
			if err == nil {
				t.Fatalf("expected error, got policy %+v", p)
			}
			if !errors.Is(err, ErrNoCapabilities) {
				t.Fatalf("expected ErrNoCapabilities, got %v", err)
			}
		})
	}
}
