package invoke

import (
	"context"
	"encoding/json"
	contract "github.com/antiartificial/aurora/contracts/invoke"
	"math"
	"os"
	"path/filepath"

	"github.com/antiartificial/aurora/contracts/manifest"
	"github.com/antiartificial/aurora/controller/internal/prov"
	"github.com/antiartificial/aurora/controller/ticket"
)

const atlasPreviewApp = "org.example.atlas"

// DroppedPreviewRequest names a path in the caller's drop mount. It never
// accepts a host path; the controller resolves the guest path through its own
// live drop table before it asks an isolated decoder to read the file.
type DroppedPreviewRequest struct {
	GuestPath string
	Kind      string
	AtSeconds *float64
}

// PreviewDropped runs one bounded media preview for an Atlas file received via
// the controller's read-only drop mechanism. Consent is scoped to this dropped
// file and decoder, and lasts only while the drop is mounted. Each invocation
// still receives a fresh, single-use, read-only ticket for exactly one file.
func (iv *Invoker) PreviewDropped(ctx context.Context, domainName, callerApp string, req DroppedPreviewRequest) (*Result, *Error) {
	iv.catalogMu.RLock()
	defer iv.catalogMu.RUnlock()
	if callerApp != atlasPreviewApp {
		return nil, fail("not_permitted", "dropped media preview is available only to Atlas", "")
	}
	owner, running := iv.windowApp(domainName)
	if !running || owner != atlasPreviewApp {
		return nil, fail("no_such_window", "domain %q is not a running Atlas window", "", domainName)
	}
	if !filepath.IsAbs(req.GuestPath) || filepath.Clean(req.GuestPath) != req.GuestPath {
		return nil, fail("bad_request", "preview path must be an absolute clean path in the drop mount", "")
	}

	decoderID, verbName := "", ""
	args := map[string]json.RawMessage{}
	switch req.Kind {
	case "image":
		decoderID, verbName = "org.aurora.magick", "thumbnail@v1"
		args["width"], _ = json.Marshal(256)
		args["height"], _ = json.Marshal(256)
		if req.AtSeconds != nil {
			return nil, fail("bad_request", "a frame timestamp is valid only for video previews", "")
		}
	case "pdf":
		decoderID, verbName = "org.aurora.magick", "pdf.thumbnail@v1"
		args["width"], _ = json.Marshal(256)
		args["height"], _ = json.Marshal(256)
		if req.AtSeconds != nil {
			return nil, fail("bad_request", "a frame timestamp is valid only for video previews", "")
		}
	case "video":
		decoderID, verbName = "org.aurora.ffmpeg", "frame.thumbnail@v1"
		if req.AtSeconds != nil {
			if math.IsNaN(*req.AtSeconds) || math.IsInf(*req.AtSeconds, 0) || *req.AtSeconds < 0 {
				return nil, fail("bad_request", "frame timestamp must be a finite non-negative number", "")
			}
			args["at"], _ = json.Marshal(*req.AtSeconds)
		}
	default:
		return nil, fail("bad_request", "preview kind must be image, pdf, or video", "")
	}
	if iv.Tickets == nil {
		return nil, fail("ticket_unavailable", "the controller cannot issue a one-file decoder grant", "")
	}
	decoder, ok := iv.Reg.App(decoderID)
	if !ok {
		return nil, fail("no_such_app", "isolated media decoder %q is unavailable", "", decoderID)
	}
	verb, ok := decoder.Verb(verbName)
	// Output is the verb's structured reply schema (the RGBA pixels, dimensions, and format),
	// not a filesystem output path. Read verbs are forbidden from accepting a req.Output by
	// Invoke/checkPaths, and this call never supplies an output ticket. Requiring Output == nil
	// here accidentally rejected every decoder that correctly declared its structured result.
	if !ok || verb.Effect != manifest.EffectRead || !verb.RequireIsolation {
		return nil, fail("unsafe_decoder", "the selected media verb is not an isolated read-only decoder", "")
	}
	argsJSON, err := json.Marshal(args)
	if err != nil {
		return nil, fail("bad_request", "cannot encode preview arguments", err.Error())
	}

	st := iv.dropState()
	st.mu.Lock()
	rec, hostPath, e := droppedFileLocked(iv, st, domainName, req.GuestPath)
	approved := false
	if e == nil {
		consentKey := decoderID + "\x00" + hostPath
		approved = rec.previewApproved[consentKey]
	}
	st.mu.Unlock()
	if e != nil {
		return nil, e
	}
	consentKey := decoderID + "\x00" + hostPath
	if !approved {
		// Reading the dropped file was authorized for Atlas. Letting a separate
		// parser read it is a distinct grant, so present an explicit operator
		// approval with the exact file and decoder named.
		promptVerb := verb
		promptVerb.Effect = manifest.EffectExternal
		grants := []prov.Grant{{Path: hostPath, Mode: "ro", Source: prov.SourcePowerbox}}
		if _, e := iv.approveIn(ctx, decoder, domainName, promptVerb, verbName, argsJSON, grants, ""); e != nil {
			return nil, safePreviewError(e)
		}
	}

	// Revalidate after approval and hold only this drop's lock while the bounded
	// decoder runs. Release waits for this file, but unrelated drops can proceed.
	rec.previewMu.Lock()
	defer rec.previewMu.Unlock()
	st.mu.Lock()
	live, currentPath, e := droppedFileLocked(iv, st, domainName, req.GuestPath)
	if e != nil || live != rec || currentPath != hostPath {
		st.mu.Unlock()
		if e != nil {
			return nil, e
		}
		return nil, fail("no_such_drop", "the file's drop was released while preview approval was open", "")
	}
	if !rec.previewApproved[consentKey] {
		if rec.previewApproved == nil {
			rec.previewApproved = map[string]bool{}
		}
		rec.previewApproved[consentKey] = true
	}
	st.mu.Unlock()

	tok, err := ticket.Mint(iv.Tickets.Key, ticket.Claims{
		Path: hostPath, Mode: "ro", App: decoderID, Verb: verbName,
	}, iv.Tickets.now(), ticket.DefaultTTL)
	if err != nil {
		return nil, fail("ticket_unavailable", "cannot mint the one-file decoder ticket", err.Error())
	}
	result, e := iv.invoke(ctx, contract.Request{App: decoderID, Verb: verbName, Input: hostPath, Args: args, Ticket: tok})
	if e != nil {
		return nil, safePreviewError(e)
	}
	return result, nil
}

// ReleaseDropped revokes the live host-file grant containing guestPath. Atlas
// can name only a path inside one of its own live drops; the drop ID is resolved
// from the controller's table rather than accepted from the client.
func (iv *Invoker) ReleaseDropped(domainName, callerApp, guestPath string) *Error {
	if callerApp != atlasPreviewApp {
		return fail("not_permitted", "dropped-file release is available only to Atlas", "")
	}
	owner, running := iv.windowApp(domainName)
	if !running || owner != atlasPreviewApp {
		return fail("no_such_window", "domain %q is not a running Atlas window", "", domainName)
	}
	const root = "/run/aurora/drops"
	if !filepath.IsAbs(guestPath) || filepath.Clean(guestPath) != guestPath || !within(root, guestPath) {
		return fail("bad_request", "release path must be inside the drop mount", "")
	}

	st := iv.dropState()
	st.mu.Lock()
	var id string
	for _, rec := range st.drops[domainName] {
		if guestPath == rec.Guest || (rec.Dir && within(rec.Guest, guestPath)) {
			id = rec.ID
			break
		}
	}
	st.mu.Unlock()
	if id == "" {
		return fail("no_such_drop", "the path is not covered by a live drop for this window", "")
	}
	return iv.ReleaseDrop(domainName, id)
}

// safePreviewError keeps the controller's host path out of the reply to Atlas.
func safePreviewError(e *Error) *Error {
	if e == nil {
		return nil
	}
	msg := "The isolated media preview could not read this dropped file."
	switch e.Code {
	case "approval_denied":
		msg = "The isolated media preview was not approved."
	case "isolation_unavailable":
		msg = "Isolated media decoding is unavailable."
	case "unsupported_type":
		msg = "This file type is not supported by the isolated preview service."
	case "exec_error", "domain_error", "timeout":
		msg = "The isolated media preview failed while decoding the file."
	}
	return &Error{Code: e.Code, Msg: msg}
}

// droppedFileLocked resolves only paths covered by a live drop in this window.
// The caller holds dropState.mu. Symlinks are resolved and confined to the
// originally dropped root before the controller accepts the host path.
func droppedFileLocked(iv *Invoker, st *dropState, domainName, guestPath string) (*dropRec, string, *Error) {
	for _, rec := range st.drops[domainName] {
		guestRoot := filepath.Clean(rec.Guest)
		if rec.Dir {
			if !within(guestRoot, guestPath) {
				continue
			}
		} else if guestRoot != guestPath {
			continue
		}
		rel, err := filepath.Rel(guestRoot, guestPath)
		if err != nil || rel == ".." || filepath.IsAbs(rel) {
			continue
		}
		candidate := rec.Host
		if rec.Dir && rel != "." {
			candidate = filepath.Join(rec.Host, rel)
		}
		root, err := filepath.EvalSymlinks(rec.Host)
		if err != nil {
			return nil, "", fail("drop_changed", "the dropped source is no longer available", "")
		}
		path, err := filepath.EvalSymlinks(candidate)
		if err != nil {
			return nil, "", fail("drop_changed", "the selected dropped file is no longer available", "")
		}
		if !within(root, path) {
			return nil, "", fail("drop_escape", "the selected path resolves outside the dropped folder", "")
		}
		isDir, err := iv.checkDropPath(path)
		if err != nil {
			return nil, "", fail("drop_refused", "the selected dropped path is not readable", "")
		}
		if isDir {
			return nil, "", fail("bad_request", "media preview requires one regular file", "")
		}
		if info, err := os.Stat(path); err != nil || !info.Mode().IsRegular() {
			return nil, "", fail("drop_refused", "the selected dropped path is not a regular file", "")
		}
		return rec, path, nil
	}
	return nil, "", fail("no_such_drop", "the path is not covered by a live drop for this window", "")
}
