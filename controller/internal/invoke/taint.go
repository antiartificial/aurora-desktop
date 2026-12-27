package invoke

import (
	"encoding/json"
	"fmt"
	"path/filepath"
	"sort"
	"strings"
	"sync"

	"github.com/antiartificial/aurora/contracts/manifest"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

// DeclassifyRequest is the session-only registry.declassify@v1 payload (ADR 0031).
type DeclassifyRequest struct {
	Path   string   `json:"path"`
	Labels []string `json:"labels"`
	Reason string   `json:"reason"`
}

// DeclassifyResult is the registry.declassify@v1 reply.
type DeclassifyResult struct {
	OK        bool     `json:"ok"`
	Caller    string   `json:"caller"`
	Path      string   `json:"path"`
	Labels    []string `json:"labels"`
	Remaining []string `json:"remaining,omitempty"`
	Reason    string   `json:"reason"`
	TS        string   `json:"ts"`
}

type taintState struct {
	mu           sync.Mutex
	taints       map[string][]string            // canonical path -> tracked taint labels (supplements xattrs on tmpfs)
	declassified map[string]map[string]struct{} // canonical path -> explicitly declassified labels
}

func (iv *Invoker) taintStore() *taintState {
	iv.taintOnce.Do(func() {
		iv.taintSt = &taintState{
			taints:       map[string][]string{},
			declassified: map[string]map[string]struct{}{},
		}
	})
	return iv.taintSt
}

func canonicalTaintPath(p string) string {
	clean := filepath.Clean(p)
	if resolved, err := filepath.EvalSymlinks(clean); err == nil {
		return resolved
	}
	return clean
}

// MarkTaint attaches taint labels to path (writing user.aurora.taint best-effort
// and tracking them in memory so filesystems without user xattrs still enforce
// taint barriers). Any prior declassification for those labels on path is cleared.
func (iv *Invoker) MarkTaint(path string, labels []string) error {
	if path == "" || !filepath.IsAbs(path) {
		return fmt.Errorf("taint path must be absolute (got %q)", path)
	}
	cleanLabels := prov.TaintUnion(labels)
	for _, lbl := range cleanLabels {
		if err := prov.ValidateTaintLabel(lbl); err != nil {
			return err
		}
	}
	canon := canonicalTaintPath(path)

	st := iv.taintStore()
	st.mu.Lock()
	existing := prov.TaintUnion(st.taints[canon], prov.EffectiveTaint(canon))
	merged := prov.TaintUnion(existing, cleanLabels)
	if len(merged) == 0 {
		delete(st.taints, canon)
	} else {
		st.taints[canon] = merged
	}
	if dm := st.declassified[canon]; dm != nil {
		for _, lbl := range cleanLabels {
			delete(dm, lbl)
		}
		if len(dm) == 0 {
			delete(st.declassified, canon)
		}
	}
	st.mu.Unlock()

	if err := prov.WriteTaint(canon, merged); err != nil {
		// On filesystems without user xattrs (e.g. tmpfs), in-memory tracking
		// still enforces the taint barrier; log rather than losing the label.
		iv.logf("WARNING: could not write taint xattr on %s: %v (enforced via in-memory taint index)", canon, err)
	}
	return nil
}

// ActiveTaint returns the sorted, deduplicated non-declassified taint labels
// currently attached to path.
func (iv *Invoker) ActiveTaint(path string) []string {
	if path == "" {
		return nil
	}
	canon := canonicalTaintPath(path)
	onDisk := prov.EffectiveTaint(canon)

	st := iv.taintStore()
	st.mu.Lock()
	mem := append([]string(nil), st.taints[canon]...)
	declass := declassifiedSliceLocked(st.declassified, canon, filepath.Clean(path))
	st.mu.Unlock()

	combined := prov.TaintUnion(onDisk, mem)
	return prov.TaintSubtract(combined, declass)
}

func declassifiedSliceLocked(m map[string]map[string]struct{}, keys ...string) []string {
	var out []string
	for _, k := range keys {
		for lbl := range m[k] {
			out = append(out, lbl)
		}
	}
	return out
}

// recordOutputTaint persists propagated taint onto output (xattr + in-memory)
// and invalidates any stale declassification for labels that just flowed into output.
func (iv *Invoker) recordOutputTaint(output string, labels []string) {
	if output == "" {
		return
	}
	canon := canonicalTaintPath(output)
	clean := prov.TaintUnion(labels)

	st := iv.taintStore()
	st.mu.Lock()
	if len(clean) == 0 {
		delete(st.taints, canon)
	} else {
		st.taints[canon] = clean
		if dm := st.declassified[canon]; dm != nil {
			for _, lbl := range clean {
				delete(dm, lbl)
			}
			if len(dm) == 0 {
				delete(st.declassified, canon)
			}
		}
	}
	st.mu.Unlock()

	if err := prov.WriteTaint(canon, clean); err != nil {
		iv.logf("WARNING: could not write taint xattr on %s: %v", canon, err)
	}
}

// enforceAndCollectTaint computes the sound union of active taint across all
// canonical inputs. If effect is EffectExternal and any non-declassified taint
// remains, it fails closed with taint_requires_declassification.
func (iv *Invoker) enforceAndCollectTaint(verbName string, effect manifest.Effect, inputs []string) ([]string, *Error) {
	if len(inputs) == 0 {
		return nil, nil
	}
	var allSets [][]string
	var offending []string
	for _, in := range inputs {
		t := iv.ActiveTaint(in)
		if len(t) > 0 {
			allSets = append(allSets, t)
			offending = append(offending, fmt.Sprintf("%s [%s]", in, strings.Join(t, ", ")))
		}
	}
	union := prov.TaintUnion(allSets...)
	if effect == manifest.EffectExternal && len(union) > 0 {
		sort.Strings(offending)
		return nil, fail(
			"taint_requires_declassification",
			"external verb %s refused: tainted input requires explicit user declassification (labels: %s)",
			"offending paths: "+strings.Join(offending, "; "),
			verbName, strings.Join(union, ", "),
		)
	}
	return union, nil
}

// enforceExportTaint enforces the taint barrier for registry.export@v1 (effect=external),
// checking active taint on both hostPath and guestPath and honoring explicit
// declassification recorded against either path.
func (iv *Invoker) enforceExportTaint(guestPath, hostPath string) *Error {
	canonHost := ""
	if hostPath != "" {
		canonHost = canonicalTaintPath(hostPath)
	}
	cleanGuest := filepath.Clean(guestPath)

	var onDisk [][]string
	if canonHost != "" {
		if t := prov.EffectiveTaint(canonHost); len(t) > 0 {
			onDisk = append(onDisk, t)
		}
	}

	st := iv.taintStore()
	st.mu.Lock()
	var mem [][]string
	if canonHost != "" && len(st.taints[canonHost]) > 0 {
		mem = append(mem, st.taints[canonHost])
	}
	if len(st.taints[cleanGuest]) > 0 {
		mem = append(mem, st.taints[cleanGuest])
	}
	declass := declassifiedSliceLocked(st.declassified, canonHost, filepath.Clean(hostPath), cleanGuest)
	st.mu.Unlock()

	combined := prov.TaintUnion(append(onDisk, mem...)...)
	active := prov.TaintSubtract(combined, declass)
	if len(active) == 0 {
		return nil
	}
	detailPath := guestPath
	if canonHost != "" {
		detailPath = fmt.Sprintf("%s (%s)", guestPath, canonHost)
	}
	return fail(
		"taint_requires_declassification",
		"export refused: tainted file %s requires explicit user declassification (labels: %s)",
		fmt.Sprintf("offending path: %s [%s]", detailPath, strings.Join(active, ", ")),
		guestPath, strings.Join(active, ", "),
	)
}

// Declassify records an explicit, session-only user declassification of labels
// on req.Path, updates xattr/provenance state, and emits a non-ephemeral
// provenance.declassified chronicle event (ADR 0031).
func (iv *Invoker) Declassify(caller string, req DeclassifyRequest) (*DeclassifyResult, *Error) {
	if caller == "" {
		return nil, fail("bad_request", "declassify requires a caller identity", "")
	}
	if req.Path == "" || !filepath.IsAbs(req.Path) {
		return nil, fail("bad_request", "declassify requires an absolute path", fmt.Sprintf("got %q", req.Path))
	}
	if strings.ContainsAny(req.Path, "\x00\r\n") {
		return nil, fail("bad_request", "declassify path contains control characters", "")
	}
	for _, seg := range strings.Split(req.Path, "/") {
		if seg == ".." {
			return nil, fail("bad_request", "declassify path must not contain traversal segments", req.Path)
		}
	}
	reason := strings.TrimSpace(req.Reason)
	if reason == "" {
		return nil, fail("bad_request", "declassify requires a non-empty reason", "")
	}
	labels := prov.TaintUnion(req.Labels)
	if len(labels) == 0 {
		return nil, fail("bad_request", "declassify requires at least one taint label", "")
	}
	for _, lbl := range labels {
		if err := prov.ValidateTaintLabel(lbl); err != nil {
			return nil, fail("bad_request", "invalid taint label", err.Error())
		}
	}

	canon := canonicalTaintPath(req.Path)
	clean := filepath.Clean(req.Path)
	currentOnDisk := prov.EffectiveTaint(canon)

	st := iv.taintStore()
	st.mu.Lock()
	current := prov.TaintUnion(currentOnDisk, st.taints[canon], st.taints[clean])
	if st.declassified[canon] == nil {
		st.declassified[canon] = map[string]struct{}{}
	}
	for _, lbl := range labels {
		st.declassified[canon][lbl] = struct{}{}
	}
	if clean != canon {
		if st.declassified[clean] == nil {
			st.declassified[clean] = map[string]struct{}{}
		}
		for _, lbl := range labels {
			st.declassified[clean][lbl] = struct{}{}
		}
	}
	declass := declassifiedSliceLocked(st.declassified, canon, clean)
	remaining := prov.TaintSubtract(current, declass)
	if len(remaining) == 0 {
		delete(st.taints, canon)
		delete(st.taints, clean)
	} else {
		st.taints[canon] = remaining
	}
	st.mu.Unlock()

	// Best-effort update of on-disk xattrs so downstream readers see remaining taint.
	_ = prov.WriteTaint(canon, remaining)
	if rec, err := prov.Read(canon); err == nil {
		rec.Taint = remaining
		_ = prov.Write(canon, rec)
	}

	ts := iv.nowTS()
	ev := prov.DeclassifyRecord{
		Caller:    caller,
		Path:      canon,
		Labels:    labels,
		Remaining: remaining,
		Reason:    reason,
		TS:        ts,
	}
	b, _ := json.Marshal(ev)
	if err := iv.publishEvent(prov.TopicDeclassified, b); err != nil {
		iv.logf("WARNING: could not publish %s: %v", prov.TopicDeclassified, err)
	}

	return &DeclassifyResult{
		OK:        true,
		Caller:    caller,
		Path:      canon,
		Labels:    labels,
		Remaining: remaining,
		Reason:    reason,
		TS:        ts,
	}, nil
}
