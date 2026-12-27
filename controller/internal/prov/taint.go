package prov

import (
	"encoding/json"
	"errors"
	"fmt"
	"regexp"
	"sort"
	"strings"
	"syscall"
)

// AttrTaint is the extended attribute carrying taint labels on a file (ADR 0031).
const AttrTaint = "user.aurora.taint"

// TopicDeclassified is the non-ephemeral bus topic emitted whenever the session
// user explicitly declassifies taint labels on a path (ADR 0031).
const TopicDeclassified = "provenance.declassified"

// TopicTxCommitted and TopicTxDiscarded are chronicle topics emitted when a
// snapshot transaction completes (ADR 0031).
const (
	TopicTxCommitted = "tx.committed"
	TopicTxDiscarded = "tx.discarded"
)

// TopicAgentDomainSpawned and TopicAgentDomainStopped are chronicle topics
// emitted when attested per-session agent domains start and stop (ADR 0031).
const (
	TopicAgentDomainSpawned = "agent.domain.spawned"
	TopicAgentDomainStopped = "agent.domain.stopped"
)

var taintLabelRe = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._:/-]{0,127}$`)

// ValidateTaintLabel checks that label is a well-formed, bounded taint label.
func ValidateTaintLabel(label string) error {
	if !taintLabelRe.MatchString(label) {
		return fmt.Errorf("invalid taint label %q (want 1-128 chars from A-Za-z0-9._:/- starting with alnum)", label)
	}
	return nil
}

// TaintUnion computes the sound, sorted, deduplicated union of taint label sets.
// Empty strings and surrounding whitespace are dropped; returns nil when empty.
func TaintUnion(sets ...[]string) []string {
	seen := make(map[string]struct{})
	for _, s := range sets {
		for _, raw := range s {
			lbl := strings.TrimSpace(raw)
			if lbl == "" {
				continue
			}
			seen[lbl] = struct{}{}
		}
	}
	if len(seen) == 0 {
		return nil
	}
	out := make([]string, 0, len(seen))
	for lbl := range seen {
		out = append(out, lbl)
	}
	sort.Strings(out)
	return out
}

// TaintSubtract returns labels in base that are not present in remove, sorted
// and deduplicated. Returns nil when nothing remains.
func TaintSubtract(base, remove []string) []string {
	if len(base) == 0 {
		return nil
	}
	rem := make(map[string]struct{}, len(remove))
	for _, raw := range remove {
		if lbl := strings.TrimSpace(raw); lbl != "" {
			rem[lbl] = struct{}{}
		}
	}
	var kept []string
	for _, lbl := range TaintUnion(base) {
		if _, ok := rem[lbl]; !ok {
			kept = append(kept, lbl)
		}
	}
	if len(kept) == 0 {
		return nil
	}
	return kept
}

// WriteTaint stores the sorted, deduplicated taint label set on path in the
// user.aurora.taint xattr. An empty set removes the attribute.
func WriteTaint(path string, labels []string) error {
	clean := TaintUnion(labels)
	if len(clean) == 0 {
		err := syscall.Removexattr(path, AttrTaint)
		if errors.Is(err, syscall.ENODATA) || errors.Is(err, syscall.ENOENT) {
			return nil
		}
		return err
	}
	b, err := json.Marshal(clean)
	if err != nil {
		return err
	}
	return syscall.Setxattr(path, AttrTaint, b, 0)
}

// ReadTaint returns the taint labels stored in path's user.aurora.taint xattr.
// A missing attribute returns nil, nil.
func ReadTaint(path string) ([]string, error) {
	sz, err := syscall.Getxattr(path, AttrTaint, nil)
	if err != nil {
		if errors.Is(err, syscall.ENODATA) || errors.Is(err, syscall.ENOTSUP) || errors.Is(err, syscall.EOPNOTSUPP) {
			return nil, nil
		}
		return nil, err
	}
	if sz == 0 {
		return nil, nil
	}
	buf := make([]byte, sz)
	n, err := syscall.Getxattr(path, AttrTaint, buf)
	if err != nil {
		return nil, err
	}
	var labels []string
	if err := json.Unmarshal(buf[:n], &labels); err != nil {
		return nil, err
	}
	return TaintUnion(labels), nil
}

// EffectiveTaint returns the sound union of taint labels stored in path's
// user.aurora.taint xattr and its user.aurora.provenance record.
func EffectiveTaint(path string) []string {
	var sets [][]string
	if t, err := ReadTaint(path); err == nil && len(t) > 0 {
		sets = append(sets, t)
	}
	if rec, err := Read(path); err == nil && len(rec.Taint) > 0 {
		sets = append(sets, rec.Taint)
	}
	return TaintUnion(sets...)
}

// DeclassifyRecord is the non-ephemeral chronicle event published on
// TopicDeclassified whenever the user declassifies tainted data (ADR 0031).
type DeclassifyRecord struct {
	Caller    string   `json:"caller"`
	Path      string   `json:"path"`
	Labels    []string `json:"labels"`
	Remaining []string `json:"remaining,omitempty"`
	Reason    string   `json:"reason"`
	TS        string   `json:"ts"`
}

// TxEvent is the chronicle event published on TopicTxCommitted and TopicTxDiscarded.
type TxEvent struct {
	TxID    string `json:"tx_id"`
	BaseDir string `json:"base_dir"`
	Domain  string `json:"domain,omitempty"`
	Label   string `json:"label,omitempty"`
	State   string `json:"state"`
	Added   int    `json:"added,omitempty"`
	Mod     int    `json:"modified,omitempty"`
	Deleted int    `json:"deleted,omitempty"`
	TS      string `json:"ts"`
}

// AgentDomainEvent is the chronicle event published on TopicAgentDomainSpawned
// and TopicAgentDomainStopped.
type AgentDomainEvent struct {
	Domain      string   `json:"domain"`
	Identity    string   `json:"identity"`
	Attested    bool     `json:"attested,omitempty"`
	Slug        string   `json:"slug,omitempty"`
	Caps        []string `json:"caps,omitempty"`
	RevokedCaps []string `json:"revoked_caps,omitempty"`
	TS          string   `json:"ts"`
}
