package service

import (
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/controller/internal/invoke"
)

func (s *Service) agentSpawn(req proto.Envelope) (any, *invoke.Error) {
	if e := s.requireSessionInvoker(req, "agent_unavailable"); e != nil {
		return nil, e
	}
	var q invoke.AgentSpawnRequest
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	res, e := s.Inv.SpawnAgentDomain(q)
	if e != nil {
		return nil, e
	}
	return res, nil
}

func (s *Service) agentStop(req proto.Envelope) (any, *invoke.Error) {
	if e := s.requireSessionInvoker(req, "agent_unavailable"); e != nil {
		return nil, e
	}
	var q invoke.AgentStopRequest
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	res, e := s.Inv.StopAgentDomain(q)
	if e != nil {
		return nil, e
	}
	return res, nil
}

func (s *Service) agentList(req proto.Envelope) (any, *invoke.Error) {
	if e := s.requireSessionInvoker(req, "agent_unavailable"); e != nil {
		return nil, e
	}
	return map[string]any{
		"ok":      true,
		"domains": s.Inv.ListAgentDomains(),
	}, nil
}
