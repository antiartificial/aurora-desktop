package invoke

// The approval.requested conversation: the wire payload the controller
// publishes when an invoke is held for a person, and the optional half of a
// Backend that can see those requests and answer them.
//
// This is part of the invoke contract, not a separate one: a gated invoke is
// an invoke that waits, and both the desktop shell and the agent gateway have
// to read the same payload to say anything true about what is waiting. How a
// request is PRINTED or prompted for is presentation and belongs to the
// caller (shell/launcher formats one for a terminal).

import (
	"context"
	"encoding/json"
)

// ApprovalRequest is an approval.requested payload from the controller: the
// real verb, grants and arguments of an invoke that is blocked waiting.
type ApprovalRequest struct {
	RequestID string `json:"request_id"`
	// GatewayCallID correlates the controller prompt with one agent call.
	GatewayCallID  string `json:"gateway_call_id,omitempty"`
	App            string `json:"app"`
	Domain         string `json:"domain"`
	DomainName     string `json:"domain_name"`
	DomainAttested bool   `json:"domain_attested"`
	// DomainSource is "bus" when Domain came from an approval.preflight event
	// busd stamped from inside the domain, "claim" when it is only the
	// controller's assertion. The controller publishes these three; dropping
	// them would hide a mismatch from the person being asked to approve.
	DomainSource   string          `json:"domain_source"`
	DomainMismatch bool            `json:"domain_mismatch"`
	DomainClaim    string          `json:"domain_claim"`
	Verb           string          `json:"verb"`
	Effect         string          `json:"effect"`
	EffectPreview  string          `json:"effect_preview,omitempty"`
	Grants         []ApprovalGrant `json:"grants"`
	Args           json.RawMessage `json:"args"`
	TimeoutSeconds int             `json:"timeout_seconds"`
	ExpiresAt      string          `json:"expires_at"`
}

// ApprovalGrant is one filesystem grant the request asks for.
type ApprovalGrant struct {
	Path   string `json:"path"`
	Mode   string `json:"mode"`
	Source string `json:"source"`
}

// Approver is the optional half of a Backend that can see approval requests
// and answer them. The bus backend implements it; plain fakes need not.
type Approver interface {
	// WatchApprovals subscribes (before returning) and delivers requests until
	// ctx ends, then closes the channel.
	WatchApprovals(ctx context.Context) (<-chan ApprovalRequest, error)
	// Decide answers a request: "allow" or "deny".
	Decide(ctx context.Context, id, decision string) error
}
