package service

import (
	"context"
	"encoding/json"
	"fmt"
	"path/filepath"
	"time"

	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/controller/internal/invoke"
	ctlsurface "github.com/antiartificial/aurora/controller/internal/surface"
)

// describeGrantedProvenance is the narrow bridge from a sandboxed window to
// indexd's session-level view. It only forwards one path that remains covered
// by the caller window's active read-only host drop for the duration of the
// bounded index request.
func (s *Service) describeGrantedProvenance(req proto.Envelope) (any, *invoke.Error) {
	domain, isDomain := ctlsurface.DomainOf(req.From)
	if !isDomain || domain == "" {
		return nil, &invoke.Error{Code: "not_permitted", Msg: "provenance inspection requires a window domain"}
	}
	var p struct {
		Path  string   `json:"path,omitempty"`
		Paths []string `json:"paths,omitempty"`
	}
	if json.Unmarshal(req.Payload, &p) != nil || (p.Path != "" && len(p.Paths) != 0) {
		return nil, &invoke.Error{Code: "bad_request", Msg: "want path or paths, not both"}
	}
	guestPaths := p.Paths
	if p.Path != "" {
		guestPaths = []string{p.Path}
	}
	if len(guestPaths) == 0 || len(guestPaths) > 256 {
		return nil, &invoke.Error{Code: "bad_request", Msg: "want 1..256 selected paths"}
	}
	seen := make(map[string]bool, len(guestPaths))
	for _, guestPath := range guestPaths {
		if guestPath == "" || len(guestPath) > 4096 || !filepath.IsAbs(guestPath) ||
			filepath.Clean(guestPath) != guestPath || seen[guestPath] {
			return nil, &invoke.Error{Code: "bad_request", Msg: "paths must be unique clean absolute paths no longer than 4096 bytes"}
		}
		seen[guestPath] = true
	}
	if s.Inv == nil || s.Actions == nil {
		return nil, &invoke.Error{Code: "unavailable", Msg: "drop or index service is unavailable"}
	}
	var descriptions []json.RawMessage
	err := s.Inv.WithReadOnlyDropPaths(domain, guestPaths, func(hostPaths []string) error {
		payload, _ := json.Marshal(map[string][]string{"paths": hostPaths})
		ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		reply, err := s.Actions.Call(ctx, proto.Envelope{
			To: "index", Verb: "index.describe@v1", Payload: payload,
		})
		if err != nil {
			return err
		}
		var result struct {
			Descriptions []json.RawMessage `json:"descriptions"`
		}
		if err := json.Unmarshal(reply.Payload, &result); err != nil || len(result.Descriptions) != len(hostPaths) {
			return fmt.Errorf("index.describe@v1 returned an invalid response")
		}
		for i, raw := range result.Descriptions {
			var item struct {
				Path string `json:"path"`
			}
			if err := json.Unmarshal(raw, &item); err != nil || item.Path != hostPaths[i] {
				return fmt.Errorf("index.describe@v1 returned a different path")
			}
			var public map[string]json.RawMessage
			if err := json.Unmarshal(raw, &public); err != nil {
				return fmt.Errorf("index.describe@v1 returned an invalid description")
			}
			publicPath, _ := json.Marshal(guestPaths[i])
			public["path"] = publicPath // never disclose the host side of the drop mount
			encoded, err := json.Marshal(public)
			if err != nil {
				return fmt.Errorf("cannot encode provenance description: %w", err)
			}
			descriptions = append(descriptions, encoded)
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	result := map[string]any{
		"descriptions": descriptions,
		"scope":        "paths covered by this window's current read-only file drops",
	}
	if len(descriptions) == 1 {
		result["description"] = descriptions[0]
	}
	return result, nil
}
