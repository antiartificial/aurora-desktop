package invoke

import (
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"path/filepath"
	"sort"
	"sync"

	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

// TxBeginRequest is the registry.tx.begin@v1 payload (ADR 0031).
type TxBeginRequest struct {
	BaseDir string `json:"base_dir"`
	Domain  string `json:"domain,omitempty"`
	Label   string `json:"label,omitempty"`
}

// TxBeginResult is the registry.tx.begin@v1 reply.
type TxBeginResult struct {
	OK          bool   `json:"ok"`
	TxID        string `json:"tx_id"`
	BaseDir     string `json:"base_dir"`
	SnapshotDir string `json:"snapshot_dir"`
	Domain      string `json:"domain,omitempty"`
	Label       string `json:"label,omitempty"`
	State       string `json:"state"`
	CreatedAt   string `json:"created_at"`
}

// TxIDRequest is the shared payload for diff, commit, and discard verbs.
type TxIDRequest struct {
	TxID string `json:"tx_id"`
}

// TxDiffSummary aggregates counts of file changes for UI/chronicle display.
type TxDiffSummary struct {
	Added    int `json:"added"`
	Modified int `json:"modified"`
	Deleted  int `json:"deleted"`
	Total    int `json:"total"`
}

// TxDiffResult is the registry.tx.diff@v1 reply, structured for an Atlas diff view.
type TxDiffResult struct {
	OK          bool                `json:"ok"`
	TxID        string              `json:"tx_id"`
	BaseDir     string              `json:"base_dir"`
	SnapshotDir string              `json:"snapshot_dir"`
	Domain      string              `json:"domain,omitempty"`
	Label       string              `json:"label,omitempty"`
	State       string              `json:"state"`
	Changes     []domain.FileChange `json:"changes"`
	Summary     TxDiffSummary       `json:"summary"`
}

// TxCommitResult is the registry.tx.commit@v1 reply.
type TxCommitResult struct {
	OK          bool                `json:"ok"`
	TxID        string              `json:"tx_id"`
	BaseDir     string              `json:"base_dir"`
	Domain      string              `json:"domain,omitempty"`
	Label       string              `json:"label,omitempty"`
	State       string              `json:"state"`
	Changes     []domain.FileChange `json:"changes"`
	Summary     TxDiffSummary       `json:"summary"`
	CommittedAt string              `json:"committed_at"`
}

// TxDiscardResult is the registry.tx.discard@v1 reply.
type TxDiscardResult struct {
	OK          bool   `json:"ok"`
	TxID        string `json:"tx_id"`
	BaseDir     string `json:"base_dir"`
	Domain      string `json:"domain,omitempty"`
	Label       string `json:"label,omitempty"`
	State       string `json:"state"`
	DiscardedAt string `json:"discarded_at"`
}

type txRecord struct {
	id        string
	baseDir   string
	snapDir   string
	domain    string
	label     string
	state     string // "open" | "committed" | "discarded"
	createdAt string
}

// TxManager coordinates copy-on-write snapshot transactions via a
// domain.Snapshotter seam (ADR 0031).
type TxManager struct {
	snap    domain.Snapshotter
	publish func(topic string, payload []byte) error
	nowTS   func() string
	logf    func(string, ...any)

	mu  sync.Mutex
	txs map[string]*txRecord
}

// NewTxManager creates a TxManager backed by snap (defaulting to
// domain.BtrfsSnapshotter{} so non-btrfs paths fail closed loudly).
func NewTxManager(snap domain.Snapshotter, publish func(string, []byte) error, nowTS func() string, logf func(string, ...any)) *TxManager {
	if snap == nil {
		snap = domain.BtrfsSnapshotter{}
	}
	return &TxManager{
		snap:    snap,
		publish: publish,
		nowTS:   nowTS,
		logf:    logf,
		txs:     map[string]*txRecord{},
	}
}

func (iv *Invoker) txManager() *TxManager {
	iv.txOnce.Do(func() {
		iv.txMgr = NewTxManager(iv.Snapshotter, iv.publishEvent, iv.nowTS, iv.logf)
	})
	return iv.txMgr
}

// Tx returns the invoker's snapshot transaction manager.
func (iv *Invoker) Tx() *TxManager { return iv.txManager() }

// BeginTx starts a snapshot transaction on req.BaseDir.
func (iv *Invoker) BeginTx(req TxBeginRequest) (*TxBeginResult, *Error) {
	return iv.txManager().Begin(req)
}

// DiffTx returns the structured file diff for an open snapshot transaction.
func (iv *Invoker) DiffTx(txID string) (*TxDiffResult, *Error) {
	return iv.txManager().Diff(txID)
}

// CommitTx atomically applies an open snapshot transaction and emits tx.committed.
func (iv *Invoker) CommitTx(txID string) (*TxCommitResult, *Error) {
	return iv.txManager().Commit(txID)
}

// DiscardTx removes an open snapshot cleanly and emits tx.discarded.
func (iv *Invoker) DiscardTx(txID string) (*TxDiscardResult, *Error) {
	return iv.txManager().Discard(txID)
}

// Begin creates a new snapshot transaction on req.BaseDir. Non-btrfs paths are
// refused loudly with code "snapshot_unsupported" when using BtrfsSnapshotter.
func (m *TxManager) Begin(req TxBeginRequest) (*TxBeginResult, *Error) {
	if req.BaseDir == "" || !filepath.IsAbs(req.BaseDir) {
		return nil, fail("bad_request", "tx begin requires an absolute base_dir", fmt.Sprintf("got %q", req.BaseDir))
	}
	snap, err := m.snap.Begin(req.BaseDir)
	if err != nil {
		if errors.Is(err, domain.ErrSnapshotUnsupported) {
			return nil, fail("snapshot_unsupported", "snapshot transactions require btrfs (no silent overlay fallback)", err.Error())
		}
		return nil, fail("tx_begin_failed", "cannot begin snapshot transaction on %s", err.Error(), req.BaseDir)
	}
	txID := newTxID()
	ts := m.ts()
	rec := &txRecord{
		id:        txID,
		baseDir:   snap.BaseDir,
		snapDir:   snap.SnapDir,
		domain:    req.Domain,
		label:     req.Label,
		state:     "open",
		createdAt: ts,
	}
	m.mu.Lock()
	m.txs[txID] = rec
	m.mu.Unlock()
	return &TxBeginResult{
		OK:          true,
		TxID:        rec.id,
		BaseDir:     rec.baseDir,
		SnapshotDir: rec.snapDir,
		Domain:      rec.domain,
		Label:       rec.label,
		State:       rec.state,
		CreatedAt:   rec.createdAt,
	}, nil
}

// Diff computes added, modified, and deleted files between baseDir and snapDir.
func (m *TxManager) Diff(txID string) (*TxDiffResult, *Error) {
	rec, e := m.openTx(txID)
	if e != nil {
		return nil, e
	}
	changes, err := m.snap.Diff(rec.baseDir, rec.snapDir)
	if err != nil {
		return nil, fail("tx_diff_failed", "cannot diff transaction %s", err.Error(), txID)
	}
	return &TxDiffResult{
		OK:          true,
		TxID:        rec.id,
		BaseDir:     rec.baseDir,
		SnapshotDir: rec.snapDir,
		Domain:      rec.domain,
		Label:       rec.label,
		State:       rec.state,
		Changes:     changes,
		Summary:     summarizeDiff(changes),
	}, nil
}

// Commit atomically replaces baseDir with snapDir and emits tx.committed.
func (m *TxManager) Commit(txID string) (*TxCommitResult, *Error) {
	m.mu.Lock()
	rec, ok := m.txs[txID]
	if !ok {
		m.mu.Unlock()
		return nil, fail("no_such_tx", "no snapshot transaction with tx_id %q", "", txID)
	}
	if rec.state != "open" {
		st := rec.state
		m.mu.Unlock()
		return nil, fail("tx_closed", "transaction %s is already %s", "", txID, st)
	}
	// Hold lock across diff + commit so two callers cannot commit/discard concurrently.
	defer m.mu.Unlock()

	changes, err := m.snap.Diff(rec.baseDir, rec.snapDir)
	if err != nil {
		return nil, fail("tx_diff_failed", "cannot diff transaction %s before commit", err.Error(), txID)
	}
	if err := m.snap.Commit(rec.baseDir, rec.snapDir); err != nil {
		if errors.Is(err, domain.ErrSnapshotUnsupported) {
			return nil, fail("snapshot_unsupported", "snapshot commit requires btrfs", err.Error())
		}
		return nil, fail("tx_commit_failed", "cannot commit transaction %s", err.Error(), txID)
	}
	rec.state = "committed"
	ts := m.ts()
	sum := summarizeDiff(changes)
	m.emit(prov.TopicTxCommitted, prov.TxEvent{
		TxID:    rec.id,
		BaseDir: rec.baseDir,
		Domain:  rec.domain,
		Label:   rec.label,
		State:   rec.state,
		Added:   sum.Added,
		Mod:     sum.Modified,
		Deleted: sum.Deleted,
		TS:      ts,
	})
	return &TxCommitResult{
		OK:          true,
		TxID:        rec.id,
		BaseDir:     rec.baseDir,
		Domain:      rec.domain,
		Label:       rec.label,
		State:       rec.state,
		Changes:     changes,
		Summary:     sum,
		CommittedAt: ts,
	}, nil
}

// Discard deletes snapDir cleanly without modifying baseDir and emits tx.discarded.
func (m *TxManager) Discard(txID string) (*TxDiscardResult, *Error) {
	m.mu.Lock()
	rec, ok := m.txs[txID]
	if !ok {
		m.mu.Unlock()
		return nil, fail("no_such_tx", "no snapshot transaction with tx_id %q", "", txID)
	}
	if rec.state != "open" {
		st := rec.state
		m.mu.Unlock()
		return nil, fail("tx_closed", "transaction %s is already %s", "", txID, st)
	}
	defer m.mu.Unlock()

	if err := m.snap.Discard(rec.snapDir); err != nil {
		if errors.Is(err, domain.ErrSnapshotUnsupported) {
			return nil, fail("snapshot_unsupported", "snapshot discard requires btrfs", err.Error())
		}
		return nil, fail("tx_discard_failed", "cannot discard transaction %s", err.Error(), txID)
	}
	rec.state = "discarded"
	ts := m.ts()
	m.emit(prov.TopicTxDiscarded, prov.TxEvent{
		TxID:    rec.id,
		BaseDir: rec.baseDir,
		Domain:  rec.domain,
		Label:   rec.label,
		State:   rec.state,
		TS:      ts,
	})
	return &TxDiscardResult{
		OK:          true,
		TxID:        rec.id,
		BaseDir:     rec.baseDir,
		Domain:      rec.domain,
		Label:       rec.label,
		State:       rec.state,
		DiscardedAt: ts,
	}, nil
}

// discardOpen cleans up any open snapshots during controller shutdown.
func (m *TxManager) discardOpen() {
	m.mu.Lock()
	ids := make([]string, 0, len(m.txs))
	for id, rec := range m.txs {
		if rec.state == "open" {
			ids = append(ids, id)
		}
	}
	m.mu.Unlock()
	sort.Strings(ids)
	for _, id := range ids {
		_, _ = m.Discard(id)
	}
}

func (m *TxManager) openTx(txID string) (txRecord, *Error) {
	if txID == "" {
		return txRecord{}, fail("bad_request", "tx_id is required", "")
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	rec, ok := m.txs[txID]
	if !ok {
		return txRecord{}, fail("no_such_tx", "no snapshot transaction with tx_id %q", "", txID)
	}
	if rec.state != "open" {
		return txRecord{}, fail("tx_closed", "transaction %s is already %s", "", txID, rec.state)
	}
	return *rec, nil
}

func (m *TxManager) ts() string {
	if m.nowTS != nil {
		return m.nowTS()
	}
	return ""
}

func (m *TxManager) emit(topic string, ev prov.TxEvent) {
	if m.publish == nil {
		return
	}
	b, err := json.Marshal(ev)
	if err != nil {
		return
	}
	if err := m.publish(topic, b); err != nil && m.logf != nil {
		m.logf("WARNING: could not publish %s: %v", topic, err)
	}
}

func summarizeDiff(changes []domain.FileChange) TxDiffSummary {
	var sum TxDiffSummary
	for _, c := range changes {
		switch c.Kind {
		case domain.FileAdded:
			sum.Added++
		case domain.FileModified:
			sum.Modified++
		case domain.FileDeleted:
			sum.Deleted++
		}
	}
	sum.Total = len(changes)
	return sum
}

func newTxID() string {
	var b [12]byte
	_, _ = rand.Read(b[:])
	return "tx-" + hex.EncodeToString(b[:])
}
