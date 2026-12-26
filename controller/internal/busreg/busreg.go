// Package busreg registers domains with busd so that connections arriving on a
// domain's socket are attributed to that domain.
package busreg

import (
	"context"
	"encoding/json"
	"errors"
	"strings"
	"time"

	"github.com/antiartificial/aurora/bus/client"
)

// Client registers domains over a session-socket connection (the only place
// busd accepts bus.domain.add@v1 and bus.domain.remove@v1 from).
type Client struct {
	C       *client.Client
	Timeout time.Duration // default 5s
}

func (b Client) call(verb string, payload any) error {
	t := b.Timeout
	if t == 0 {
		t = 5 * time.Second
	}
	ctx, cancel := context.WithTimeout(context.Background(), t)
	defer cancel()
	_, err := b.C.Control(ctx, verb, payload)
	return err
}

// AddDomain registers identity at the socket path with the domain's cgroup
// (`domain cgroup <name>`) and enables per-run namespace attestation. The
// domain runner registers each sandbox's live namespace IDs before releasing
// its payload, so busd can check both cgroup and namespace membership. An empty
// cgroup still cannot be attested. surfaceOnly marks it as a launched window
// (see the invoke DomainBus interface). If busd already has a domain under that
// identity, re-adding it counts as success (a controller restart, or a second
// controller); every other refusal is returned.
func (b Client) AddDomain(identity, path, cgroup string, surfaceOnly bool) error {
	return b.addDomain(identity, path, cgroup, surfaceOnly, "")
}

// AddWindowDomain additionally authorizes one controller-validated ui.*
// service for a launched window that opted into the accessibility tree.
func (b Client) AddWindowDomain(identity, path, cgroup, uiService string) error {
	return b.addDomain(identity, path, cgroup, true, uiService)
}

func (b Client) addDomain(identity, path, cgroup string, surfaceOnly bool, uiService string) error {
	payload := map[string]any{
		"identity": identity,
		"path":     path,
		"cgroup":   cgroup,
		"ns":       true,
		"surface":  surfaceOnly,
	}
	if uiService != "" {
		payload["ui_service"] = uiService
	}
	err := b.call("bus.domain.add@v1", payload)
	var re *client.RemoteError
	if errors.As(err, &re) {
		// With a cgroup, re-adding the same domain is reported by busd as an
		// overlap with itself rather than as "already registered".
		if strings.Contains(re.Message, "is already registered") || strings.Contains(re.Message, " of "+identity+":") {
			return nil
		}
	}
	return err
}

// RemoveDomain unregisters identity. A domain busd does not know is success.
func (b Client) RemoveDomain(identity string) error {
	err := b.call("bus.domain.remove@v1", map[string]string{"identity": identity})
	var re *client.RemoteError
	if errors.As(err, &re) && strings.Contains(re.Message, "is not registered") {
		return nil
	}
	return err
}

// Log reads the bus log (bus.log@v1) for one topic since a duration like "2m".
// The reply is busd's own: each message's `from` was stamped by the daemon.
func (b Client) Log(topic, since string, limit int) (json.RawMessage, error) {
	t := b.Timeout
	if t == 0 {
		t = 5 * time.Second
	}
	ctx, cancel := context.WithTimeout(context.Background(), t)
	defer cancel()
	return b.C.Control(ctx, "bus.log@v1", map[string]any{"topic": topic, "since": since, "limit": limit})
}
