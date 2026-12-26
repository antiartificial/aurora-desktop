package service

import (
	"context"

	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/controller/internal/invoke"
)

// export serves registry.export@v1 (effect = external, decision 0029).
// Only the session socket (the user/compositor) may invoke it: a confined
// domain cannot export its own files without an attributable user gesture.
func (s *Service) export(req proto.Envelope) (any, *invoke.Error) {
	if !mayDecide(req.From) {
		return nil, &invoke.Error{
			Code:   "not_permitted",
			Msg:    "registry.export@v1 may only be called from the session socket",
			Detail: "caller " + req.From + " cannot export files out of a domain without a user gesture",
		}
	}
	if s.Inv == nil {
		return nil, &invoke.Error{Code: "export_unavailable", Msg: "the controller has no invoker"}
	}
	var q invoke.ExportRequest
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	res, e := s.Inv.Export(context.Background(), q)
	if e != nil {
		return nil, e
	}
	return res, nil
}
