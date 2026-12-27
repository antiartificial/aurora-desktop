package invoke

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"
	"unicode"

	"github.com/antiartificial/aurora/contracts/manifest"
	"github.com/antiartificial/aurora/contracts/object"
	"github.com/antiartificial/aurora/controller/internal/capbus"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

// ExportVerb is the controller-owned verb for exporting a single file out of a domain (decision 0029).
const ExportVerb = "registry.export@v1"

// DefaultExportTTL bounds how long a staged export copy lives on disk when the host reads it.
const DefaultExportTTL = 5 * time.Minute

// ExportRequest asks the controller to stage one regular file from a running domain read-only.
type ExportRequest struct {
	Domain string `json:"domain"`
	App    string `json:"app,omitempty"`
	Path   string `json:"path,omitempty"`
	// Paths is decoded so multi-file export requests are refused loudly rather than
	// silently dropping extra entries (decision 0029).
	Paths []string `json:"paths,omitempty"`
	Mode  string   `json:"mode,omitempty"` // "" or "ro"; any write mode is refused loudly
}

// ExportResult is the success reply for registry.export@v1 and DropServer op "export".
type ExportResult struct {
	OK            bool   `json:"ok"`
	App           string `json:"app"`
	Domain        string `json:"domain"`
	Verb          string `json:"verb"`
	Effect        string `json:"effect"`
	ExportID      string `json:"export_id"`
	StagedPath    string `json:"staged_path"`
	SourceObject  string `json:"source_object"`
	DerivedRights string `json:"derived_rights"`
	Access        string `json:"access"`
	TTLSeconds    int    `json:"ttl_seconds"`
	Cap           string `json:"cap,omitempty"`
}

// ExportDoneRequest tells the controller a drag-out finished or was cancelled.
type ExportDoneRequest struct {
	ExportID   string `json:"export_id"`
	UnreadOnly bool   `json:"unread_only,omitempty"`
}

type exportRec struct {
	id           string
	domain       string
	app          string
	exportsRoot  string
	stagedPath   string
	capID        string
	initialAtime time.Time
	expires      time.Time
	timer        *time.Timer
}

type exportState struct {
	mu      sync.Mutex
	ttl     time.Duration
	records map[string]*exportRec
}

func newExportState() *exportState {
	return &exportState{
		ttl:     DefaultExportTTL,
		records: map[string]*exportRec{},
	}
}

func (iv *Invoker) exports() *exportState {
	return iv.launches().exports
}

// SetExportTTL overrides the staged-copy lifetime for this invoker (used by tests).
func (iv *Invoker) SetExportTTL(d time.Duration) {
	st := iv.exports()
	st.mu.Lock()
	defer st.mu.Unlock()
	if d <= 0 {
		st.ttl = DefaultExportTTL
		return
	}
	st.ttl = d
}

// Export stages a single regular file read-only from a running window domain into
// $XDG_RUNTIME_DIR/aurora/exports/<export-id>/<sanitized-basename> (decision 0029).
func (iv *Invoker) Export(ctx context.Context, req ExportRequest) (*ExportResult, *Error) {
	if ctx != nil && ctx.Err() != nil {
		return nil, fail("cancelled", "export request was cancelled", ctx.Err().Error())
	}
	if req.Mode != "" && req.Mode != "ro" {
		return nil, fail("write_export_refused", "write export is refused: only single-file read-only export is permitted without a prompt (decision 0029)", fmt.Sprintf("mode=%q", req.Mode))
	}
	if len(req.Paths) > 1 || (req.Path != "" && len(req.Paths) > 0) {
		return nil, fail("multi_file_refused", "multi-file export is refused: only a single regular file may be exported (decision 0029)", "")
	}
	guestPath := req.Path
	if guestPath == "" && len(req.Paths) == 1 {
		guestPath = req.Paths[0]
	}
	if guestPath == "" {
		return nil, fail("bad_request", "export requires a single guest file path", "")
	}
	if err := validateGuestExportPath(guestPath); err != nil {
		return nil, err
	}
	if req.Domain == "" {
		return nil, fail("bad_request", "export requires a domain name", "")
	}

	ls := iv.launches()
	ls.mu.Lock()
	l := ls.running[req.Domain]
	var appID, identity string
	var attested bool
	var dataCap sourceCap
	if l != nil {
		appID, identity, attested, dataCap = l.app, l.identity, l.attested, l.dataCap
	}
	ls.mu.Unlock()
	if l == nil {
		return nil, fail("no_such_window", "domain %q is not a running window launched by this controller", "", req.Domain)
	}
	if req.App != "" && req.App != appID {
		return nil, fail("app_mismatch", "domain %s runs %s, not %s", "", req.Domain, appID, req.App)
	}
	dst := iv.dropState()
	dst.mu.Lock()
	closing := dst.closing[req.Domain]
	dst.mu.Unlock()
	if closing {
		return nil, fail("no_such_window", "domain %q is ending and cannot export files", "", req.Domain)
	}

	inFile, srcCap, hostPath, e := iv.openExportSource(req.Domain, guestPath, dataCap)
	if e != nil {
		return nil, e
	}
	defer inFile.Close()

	// Taint barrier (ADR 0031): registry.export@v1 has effect=external and must
	// fail closed before deriving handles or staging any bytes if tainted.
	if e := iv.enforceExportTaint(guestPath, hostPath); e != nil {
		return nil, e
	}

	// Enforce grant + read rights via Rights.Reduce before staging any bytes (decisions 0018, 0029).
	derivedRights, rerr := srcCap.rights.Reduce(object.Read)
	if rerr != nil {
		return nil, fail("cap_no_grant", "source handle does not authorize export: grant and read rights are required (decision 0029)", rerr.Error())
	}

	var stagedCap capbus.Handle
	if iv.Caps != nil {
		if srcCap.handle.Token == "" {
			return nil, fail("cap_no_grant", "source handle has no bus capability token; refusing export fail-closed (decision 0029)", "")
		}
		h, derr := iv.Caps.Derive(srcCap.handle.Token, derivedRights, prov.AccessStaged)
		if derr != nil {
			code := capbus.Code(derr)
			if code == "" {
				code = "cap_derive_failed"
			}
			return nil, fail(code, "bus refused deriving read-only staged handle for export", derr.Error())
		}
		stagedCap = h
	}
	revokeOnErr := func() {
		if iv.Caps != nil && stagedCap.ID != "" {
			_ = iv.Caps.Revoke(stagedCap.ID)
		}
	}

	exportsRoot, e := exportRootDir()
	if e != nil {
		revokeOnErr()
		return nil, e
	}
	if err := os.MkdirAll(exportsRoot, 0o700); err != nil {
		revokeOnErr()
		return nil, fail("export_failed", "cannot create export staging root", err.Error())
	}
	if err := os.Chmod(exportsRoot, 0o700); err != nil {
		revokeOnErr()
		return nil, fail("export_failed", "cannot secure export staging root permissions", err.Error())
	}
	rootDir, err := domain.OpenDirNoFollow(exportsRoot)
	if err != nil {
		revokeOnErr()
		return nil, fail("export_failed", "cannot open export staging root without following symlinks", err.Error())
	}
	defer rootDir.Close()

	exportID, err := newExportID()
	if err != nil {
		revokeOnErr()
		return nil, fail("export_failed", "cannot generate export id", err.Error())
	}
	exportDir, err := domain.CreateDirAt(rootDir, exportID, 0o700)
	if err != nil {
		revokeOnErr()
		return nil, fail("export_failed", "cannot create export staging directory", err.Error())
	}
	safeBase := sanitizeExportBasename(filepath.Base(guestPath))
	copyErr := domain.CopyOpenedRegularToDir(inFile, exportDir, safeBase, 0o400)
	closeErr := exportDir.Close()
	if copyErr != nil || closeErr != nil {
		_ = domain.RemoveTreeAt(rootDir, exportID)
		revokeOnErr()
		if copyErr != nil {
			return nil, fail("export_failed", "cannot stage exported file bytes", copyErr.Error())
		}
		return nil, fail("export_failed", "cannot finalize export staging directory", closeErr.Error())
	}

	stagedPath := filepath.Join(exportsRoot, exportID, safeBase)
	// Anchor mtime/atime slightly in the past so relatime reliably updates atime
	// on the first host read, letting ReleaseExport(..., unreadOnly=true) tell
	// unread copies from read ones even within the same millisecond.
	anchor := time.Now().Add(-2 * time.Second).Truncate(time.Second)
	_ = os.Chtimes(stagedPath, anchor, anchor)
	var initialAtime time.Time
	if st, err := os.Lstat(stagedPath); err == nil {
		initialAtime = statAtime(st)
	}

	es := iv.exports()
	es.mu.Lock()
	ttl := es.ttl
	if ttl <= 0 {
		ttl = DefaultExportTTL
	}
	rec := &exportRec{
		id:           exportID,
		domain:       req.Domain,
		app:          appID,
		exportsRoot:  exportsRoot,
		stagedPath:   stagedPath,
		capID:        stagedCap.ID,
		initialAtime: initialAtime,
		expires:      time.Now().Add(ttl),
	}
	rec.timer = time.AfterFunc(ttl, func() { iv.reapExport(exportID) })
	es.records[exportID] = rec
	es.mu.Unlock()

	srcObj := "file:" + guestPath
	if ref, err := object.NewFile(guestPath); err == nil {
		srcObj = ref.Wire()
	}
	ttlSec := int(ttl.Seconds())
	if ttlSec <= 0 {
		ttlSec = 1
	}
	provDomain := identity
	if provDomain == "" {
		provDomain = req.Domain
	}
	evRec := prov.ExportRecord{
		App:            appID,
		Domain:         provDomain,
		DomainAttested: attested,
		Verb:           ExportVerb,
		Effect:         string(manifest.EffectExternal),
		SourceObject:   srcObj,
		DerivedRights:  derivedRights.String(),
		ExportID:       exportID,
		TTLSeconds:     ttlSec,
		Cap:            stagedCap.ID,
		SourceCap:      srcCap.handle.ID,
		Access:         prov.AccessStaged,
		TS:             time.Now().UTC().Format(time.RFC3339Nano),
	}
	iv.publishExportRecord(evRec, stagedCap.Token)
	iv.logf("export: %s from %s (%s) staged as %s (rights=%s access=%s ttl=%ds cap=%s)",
		srcObj, req.Domain, appID, exportID, derivedRights, prov.AccessStaged, ttlSec, stagedCap.ID)

	return &ExportResult{
		OK:            true,
		App:           appID,
		Domain:        req.Domain,
		Verb:          ExportVerb,
		Effect:        string(manifest.EffectExternal),
		ExportID:      exportID,
		StagedPath:    stagedPath,
		SourceObject:  srcObj,
		DerivedRights: derivedRights.String(),
		Access:        prov.AccessStaged,
		TTLSeconds:    ttlSec,
		Cap:           stagedCap.ID,
	}, nil
}

// ReleaseExport cleans up a staged export copy and revokes its staged capability.
// When unreadOnly is true, a staged copy whose atime advanced (indicating the host
// already read it) is left for its TTL reaper; unread copies are removed immediately.
func (iv *Invoker) ReleaseExport(exportID string, unreadOnly bool) (bool, *Error) {
	if exportID == "" || strings.ContainsAny(exportID, "/\\\x00\r\n") || exportID == "." || exportID == ".." {
		return false, fail("bad_request", "invalid export_id", exportID)
	}
	es := iv.exports()
	es.mu.Lock()
	rec, ok := es.records[exportID]
	if !ok {
		es.mu.Unlock()
		return false, nil
	}
	if unreadOnly {
		if st, err := os.Lstat(rec.stagedPath); err == nil && !rec.initialAtime.IsZero() {
			if statAtime(st).After(rec.initialAtime) {
				es.mu.Unlock()
				return false, nil
			}
		}
	}
	delete(es.records, exportID)
	if rec.timer != nil {
		rec.timer.Stop()
	}
	es.mu.Unlock()

	iv.cleanupExportRec(rec)
	return true, nil
}

func (iv *Invoker) reapExport(exportID string) {
	es := iv.exports()
	es.mu.Lock()
	rec, ok := es.records[exportID]
	if !ok {
		es.mu.Unlock()
		return
	}
	delete(es.records, exportID)
	es.mu.Unlock()
	iv.cleanupExportRec(rec)
}

func (iv *Invoker) closeExports() {
	es := iv.exports()
	es.mu.Lock()
	recs := make([]*exportRec, 0, len(es.records))
	for id, rec := range es.records {
		if rec.timer != nil {
			rec.timer.Stop()
		}
		recs = append(recs, rec)
		delete(es.records, id)
	}
	es.mu.Unlock()
	for _, rec := range recs {
		iv.cleanupExportRec(rec)
	}
}

func (iv *Invoker) cleanupExportRec(rec *exportRec) {
	if rec == nil {
		return
	}
	if rootDir, err := domain.OpenDirNoFollow(rec.exportsRoot); err == nil {
		if err := domain.RemoveTreeAt(rootDir, rec.id); err != nil {
			iv.logf("WARNING: removing staged export %s failed: %v", rec.id, err)
		}
		_ = rootDir.Close()
	}
	if iv.Caps != nil && rec.capID != "" {
		if err := iv.Caps.Revoke(rec.capID); err != nil {
			iv.logf("WARNING: revoking staged export handle %s failed: %v", rec.capID, err)
		}
	}
}

func (iv *Invoker) publishExportRecord(rec prov.ExportRecord, capToken string) {
	payload, err := json.Marshal(rec)
	if err != nil {
		iv.logf("WARNING: cannot marshal %s: %v", prov.TopicExported, err)
		return
	}
	if iv.Caps != nil && capToken != "" {
		if err := iv.Caps.Publish(prov.TopicExported, payload, []string{capToken}); err != nil {
			iv.logf("WARNING: could not publish %s: %v", prov.TopicExported, err)
		}
		return
	}
	if iv.Publish != nil {
		if err := iv.Publish(prov.TopicExported, payload); err != nil {
			iv.logf("WARNING: could not publish %s: %v", prov.TopicExported, err)
		}
	}
}

func validateGuestExportPath(p string) *Error {
	if strings.ContainsAny(p, "\x00\r\n") {
		return fail("path_traversal", "guest path contains forbidden control characters", "")
	}
	if !filepath.IsAbs(p) {
		return fail("path_traversal", "guest path must be absolute", p)
	}
	for _, seg := range strings.Split(p, "/") {
		if seg == ".." {
			return fail("path_traversal", "guest path must not contain path traversal segments", p)
		}
	}
	if filepath.Clean(p) != p {
		return fail("path_traversal", "guest path must be clean and canonical", p)
	}
	return nil
}

func (iv *Invoker) openExportSource(domainName, guestPath string, dataCap sourceCap) (*os.File, sourceCap, string, *Error) {
	const domainDataGuest = "/domain/data"
	if guestPath == domainDataGuest {
		return nil, sourceCap{}, "", fail("directory_refused", "export refuses directories; only a single regular file is allowed (decision 0029)", guestPath)
	}
	if rel, err := filepath.Rel(domainDataGuest, guestPath); err == nil && rel != "." && rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator)) {
		dataRootPath := filepath.Join(domain.Root(), domainName, "data")
		dataDir, err := domain.OpenDirNoFollow(dataRootPath)
		if err != nil {
			return nil, sourceCap{}, "", classifyOpenErr(err, guestPath)
		}
		defer dataDir.Close()
		f, err := domain.OpenRegularAtNoFollow(dataDir, rel)
		if err != nil {
			return nil, sourceCap{}, "", classifyOpenErr(err, guestPath)
		}
		return f, dataCap, filepath.Join(dataRootPath, rel), nil
	}

	// Otherwise, check active drops for this running domain.
	st := iv.dropState()
	st.mu.Lock()
	var best *dropRec
	var bestRel string
	for _, candidate := range st.drops[domainName] {
		rel, err := filepath.Rel(candidate.Guest, guestPath)
		if err != nil || rel == ".." || strings.HasPrefix(rel, ".."+string(filepath.Separator)) || filepath.IsAbs(rel) {
			continue
		}
		if rel != "." && !candidate.Dir {
			continue
		}
		if best == nil || len(candidate.Guest) > len(best.Guest) {
			best, bestRel = candidate, rel
		}
	}
	st.mu.Unlock()
	if best == nil {
		return nil, sourceCap{}, "", fail("not_permitted", "path %q is outside domain %s data and active drops", "", guestPath, domainName)
	}

	best.previewMu.Lock()
	defer best.previewMu.Unlock()
	st.mu.Lock()
	live := dropTracked(st.drops[domainName], best) && !st.closing[domainName]
	srcCap := best.source
	st.mu.Unlock()
	if !live {
		return nil, sourceCap{}, "", fail("not_permitted", "the drop backing %q is no longer active", "", guestPath)
	}
	if bestRel == "." {
		if best.Dir {
			return nil, sourceCap{}, "", fail("directory_refused", "export refuses directories; only a single regular file is allowed (decision 0029)", guestPath)
		}
		f, err := domain.OpenRegularNoFollow(best.Host)
		if err != nil {
			return nil, sourceCap{}, "", classifyOpenErr(err, guestPath)
		}
		return f, srcCap, best.Host, nil
	}
	dropDir, err := domain.OpenDirNoFollow(best.Host)
	if err != nil {
		return nil, sourceCap{}, "", classifyOpenErr(err, guestPath)
	}
	defer dropDir.Close()
	f, err := domain.OpenRegularAtNoFollow(dropDir, bestRel)
	if err != nil {
		return nil, sourceCap{}, "", classifyOpenErr(err, guestPath)
	}
	return f, srcCap, filepath.Join(best.Host, bestRel), nil
}

func classifyOpenErr(err error, guestPath string) *Error {
	switch {
	case errors.Is(err, syscall.ELOOP):
		return fail("symlink_refused", "export refuses symlinks (decision 0029)", guestPath)
	case errors.Is(err, syscall.EISDIR):
		return fail("directory_refused", "export refuses directories; only a single regular file is allowed (decision 0029)", guestPath)
	case errors.Is(err, syscall.EINVAL), errors.Is(err, syscall.ENXIO):
		return fail("not_regular_file", "export accepts only a regular file (decision 0029)", guestPath)
	case errors.Is(err, syscall.ENOENT), os.IsNotExist(err):
		return fail("not_found", "source file does not exist", guestPath)
	default:
		return fail("export_failed", "cannot open source file for export", err.Error())
	}
}

func exportRootDir() (string, *Error) {
	rt := os.Getenv("XDG_RUNTIME_DIR")
	if rt == "" {
		return "", fail("export_unavailable", "XDG_RUNTIME_DIR is not set; cannot stage exported file", "")
	}
	return filepath.Join(rt, "aurora", "exports"), nil
}

func newExportID() (string, error) {
	var b [12]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	return "exp-" + hex.EncodeToString(b[:]), nil
}

func sanitizeExportBasename(base string) string {
	var b strings.Builder
	for _, r := range base {
		if r == '/' || r == '\\' || r == 0 || unicode.IsControl(r) {
			continue
		}
		b.WriteRune(r)
		if b.Len() >= 128 {
			break
		}
	}
	s := strings.TrimSpace(b.String())
	for strings.Contains(s, "..") {
		s = strings.ReplaceAll(s, "..", "_")
	}
	s = strings.TrimLeft(s, ".")
	if s == "" || s == "." || s == ".." {
		return "export"
	}
	return s
}

func statAtime(info os.FileInfo) time.Time {
	st, ok := info.Sys().(*syscall.Stat_t)
	if !ok {
		return time.Time{}
	}
	return time.Unix(int64(st.Atim.Sec), int64(st.Atim.Nsec))
}
