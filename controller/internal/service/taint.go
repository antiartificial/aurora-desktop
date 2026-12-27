package service

import (
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/controller/internal/invoke"
)

func (s *Service) declassify(req proto.Envelope) (any, *invoke.Error) {
	if e := s.requireSessionInvoker(req, "taint_unavailable"); e != nil {
		return nil, e
	}
	var q invoke.DeclassifyRequest
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	res, e := s.Inv.Declassify(req.From, q)
	if e != nil {
		return nil, e
	}
	return res, nil
}
