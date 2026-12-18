package service

import (
	"context"
	"encoding/json"
	"time"

	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/controller/internal/invoke"
	ctlsurface "github.com/antiartificial/aurora/controller/internal/surface"
)

const atlasMediaApp = "org.example.atlas"

// mediaPreview exposes the drop-backed, isolated preview route only to a live
// Atlas window. The payload contains a guest path and media kind, never a host
// path; the Invoker resolves that path through its own live drop table.
func (s *Service) mediaPreview(req proto.Envelope) (any, *invoke.Error) {
	var q struct {
		Path string   `json:"path"`
		Kind string   `json:"kind"`
		At   *float64 `json:"at,omitempty"`
	}
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	if e := s.surfaceCaller(req.From, atlasMediaApp); e != nil {
		return nil, e
	}
	if s.Inv == nil {
		return nil, &invoke.Error{Code: "unavailable", Msg: "media preview service is unavailable"}
	}
	domainName, ok := ctlsurface.DomainOf(req.From)
	if !ok {
		return nil, &invoke.Error{Code: "not_permitted", Msg: "dropped media preview must come from a launched Atlas window"}
	}
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	defer cancel()
	result, e := s.Inv.PreviewDropped(ctx, domainName, atlasMediaApp, invoke.DroppedPreviewRequest{
		GuestPath: q.Path,
		Kind:      q.Kind,
		AtSeconds: q.At,
	})
	if e != nil {
		return nil, e
	}
	// Do not return invoke.Result.Grants: they contain the host source path.
	return map[string]any{"ok": result.OK, "isolated": result.Isolated,
		"result": json.RawMessage(result.Result)}, nil
}

// mediaRelease lets a live Atlas window revoke one of its own dropped-file
// mounts. The guest path is resolved against the controller's drop table.
func (s *Service) mediaRelease(req proto.Envelope) (any, *invoke.Error) {
	var q struct {
		Path string `json:"path"`
	}
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	if e := s.surfaceCaller(req.From, atlasMediaApp); e != nil {
		return nil, e
	}
	if s.Inv == nil {
		return nil, &invoke.Error{Code: "unavailable", Msg: "dropped-file release service is unavailable"}
	}
	domainName, ok := ctlsurface.DomainOf(req.From)
	if !ok {
		return nil, &invoke.Error{Code: "not_permitted", Msg: "drop release must come from a launched Atlas window"}
	}
	if e := s.Inv.ReleaseDropped(domainName, atlasMediaApp, q.Path); e != nil {
		return nil, e
	}
	return map[string]any{"ok": true}, nil
}
