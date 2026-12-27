package service

import (
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/controller/internal/invoke"
)

func (s *Service) requireSessionInvoker(req proto.Envelope, unavailableCode string) *invoke.Error {
	if !mayDecide(req.From) {
		return &invoke.Error{
			Code:   "not_permitted",
			Msg:    req.Verb + " may only be called from the session socket",
			Detail: "caller " + req.From + " is not the session user",
		}
	}
	if s.Inv == nil {
		return &invoke.Error{Code: unavailableCode, Msg: "the controller has no invoker"}
	}
	return nil
}

func (s *Service) txBegin(req proto.Envelope) (any, *invoke.Error) {
	if e := s.requireSessionInvoker(req, "tx_unavailable"); e != nil {
		return nil, e
	}
	var q invoke.TxBeginRequest
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	res, e := s.Inv.BeginTx(q)
	if e != nil {
		return nil, e
	}
	return res, nil
}

func (s *Service) txDiff(req proto.Envelope) (any, *invoke.Error) {
	if e := s.requireSessionInvoker(req, "tx_unavailable"); e != nil {
		return nil, e
	}
	var q invoke.TxIDRequest
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	res, e := s.Inv.DiffTx(q.TxID)
	if e != nil {
		return nil, e
	}
	return res, nil
}

func (s *Service) txCommit(req proto.Envelope) (any, *invoke.Error) {
	if e := s.requireSessionInvoker(req, "tx_unavailable"); e != nil {
		return nil, e
	}
	var q invoke.TxIDRequest
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	res, e := s.Inv.CommitTx(q.TxID)
	if e != nil {
		return nil, e
	}
	return res, nil
}

func (s *Service) txDiscard(req proto.Envelope) (any, *invoke.Error) {
	if e := s.requireSessionInvoker(req, "tx_unavailable"); e != nil {
		return nil, e
	}
	var q invoke.TxIDRequest
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	res, e := s.Inv.DiscardTx(q.TxID)
	if e != nil {
		return nil, e
	}
	return res, nil
}
