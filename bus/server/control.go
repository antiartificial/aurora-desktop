package server

import (
	"encoding/json"
	"errors"
	"fmt"
	"regexp"
	"sort"
	"strings"
	"time"

	"github.com/antiartificial/aurora/bus/buslog"
	"github.com/antiartificial/aurora/bus/proto"
)

var nameRE = regexp.MustCompile(`^[A-Za-z0-9_.-]+$`)

// control handles requests addressed to the daemon itself. The requests and
// replies are deliberately not logged: a replay would re-execute them (a
// logged bus.mint@v1 would mint again, bus.domain.add@v1 would open sockets),
// the mint reply carries the live token, and pings and subscribes are noise.
// What control does that matters for the record (capability mint, transfer,
// revoke) is published as bus.cap.* events instead (see emitCap), which replay
// treats as inert data. Callers hold s.mu.
func (s *Server) control(c *conn, e proto.Envelope, clientID string) {
	var out any
	var err error
	// A launched window is a surface-only peer: it may publish, withdraw and
	// receive actions for its own surface, and nothing else. busd knows this
	// from the registration (the controller is the only party that can tell a
	// window from a verb domain), not from anything the peer sends. This is an
	// allowlist, not a list of denials: decision 0028 says the rest of the
	// daemon's control surface is not the window's vocabulary, so a control
	// verb added later is refused by default and must be let in deliberately.
	if c.surfaceOnly {
		switch e.Verb {
		case "bus.ping@v1", "bus.subscribe@v1", "bus.unsubscribe@v1", "bus.register@v1":
			// The minimum a peer needs to be connected and to listen for
			// events on the topics a domain may subscribe to.
		default:
			s.sendError(c, clientID, "forbidden", e.Verb+" is not available to a launched window: it may publish, withdraw and receive actions for its own surface")
			return
		}
	}
	switch e.Verb {
	case "bus.ping@v1":
		out = map[string]string{"pong": s.clock.Now().String()}
	case "bus.register@v1":
		out, err = s.ctlRegister(c, e.Payload)
	case "bus.subscribe@v1":
		out, err = s.ctlSubscribe(c, e.Payload, true)
	case "bus.unsubscribe@v1":
		out, err = s.ctlSubscribe(c, e.Payload, false)
	case "bus.inspect@v1":
		out = s.inspect()
	case "bus.log@v1":
		out, err = s.ctlLog(e.Payload)
	case "bus.mint@v1":
		out, err = s.ctlMint(c, e.Payload)
	case "bus.transfer@v1":
		out, err = s.ctlTransfer(c, e.Payload)
	case "bus.derive@v1":
		out, err = s.ctlDerive(c, e.Payload)
	case "bus.lease@v1":
		out, err = s.ctlLease(c, e.Payload)
	case "bus.revoke@v1":
		out, err = s.ctlRevoke(c, e.Payload)
	case "bus.domain.add@v1", "bus.domain.remove@v1":
		out, err = s.ctlDomain(c, e.Verb, e.Payload)
	case "bus.domain.ns@v1":
		out, err = s.ctlDomainNS(c, e.Payload)
	case "bus.net.report@v1":
		out, err = s.ctlNetReport(c, e.Payload)
	default:
		err = fmt.Errorf("unknown control verb %q", e.Verb)
	}
	if err != nil {
		code := "control_failed"
		var ce *codedErr
		if errors.As(err, &ce) {
			code = ce.code
		}
		s.sendError(c, clientID, code, err.Error())
		return
	}
	payload, _ := json.Marshal(out)
	s.enqueue(c, proto.Envelope{
		ID: s.newID(), TS: s.clock.Now().String(), From: "bus", To: c.domain,
		Kind: proto.KindResponse, Verb: e.Verb, QoS: proto.QoSInteractive, Corr: clientID, Payload: payload,
	})
}

func (s *Server) ctlRegister(c *conn, raw json.RawMessage) (any, error) {
	var p struct{ Name string }
	if err := json.Unmarshal(raw, &p); err != nil || !nameRE.MatchString(p.Name) || p.Name == proto.BusTarget {
		return nil, fmt.Errorf("register needs {\"name\":\"...\"} using [A-Za-z0-9_.-], not %q", proto.BusTarget)
	}
	if c.surfaceOnly && p.Name != surfaceActionServiceName(c.domain) && p.Name != c.uiService {
		return nil, cerr("forbidden", "a launched window may register only its own surface action endpoint and its manifest-authorized accessibility service")
	}
	if owner := s.services[p.Name]; owner != nil {
		return nil, fmt.Errorf("service %q is already registered by %s", p.Name, owner.domain)
	}
	s.services[p.Name] = c
	c.services = append(c.services, p.Name)
	return map[string]string{"registered": p.Name, "domain": c.domain}, nil
}

// surfaceActionServiceName is deterministic and scoped to the domain identity
// busd assigned to a launched window. The window can expose one request service
// to receive actions for the surface it published, without gaining the ability
// to register a general-purpose bus service.
func surfaceActionServiceName(identity string) string {
	return "surface." + strings.ReplaceAll(identity, ":", ".")
}

func (s *Server) ctlSubscribe(c *conn, raw json.RawMessage, add bool) (any, error) {
	var p struct{ Topic string }
	if err := json.Unmarshal(raw, &p); err != nil || p.Topic == "" {
		return nil, fmt.Errorf("needs {\"topic\":\"glob\"}")
	}
	if add {
		// SUBSCRIPTION refusal, the explicit half: see publish for why the
		// delivery filter is the one that closes the hole and this one is only
		// the honest answer. A literal pattern in a system namespace gets an
		// error rather than a subscription that can never fire. Wildcards that
		// merely could match one ("**", "*.created") are accepted and filtered
		// at delivery. Like reserved_topic for publishing, the test is on what
		// busd stamped on the connection (viaDomain), not on anything sent.
		if c.viaDomain && isSystemTopic(p.Topic) {
			return nil, cerr("reserved_topic", "domains may not subscribe to system topics (%s); a domain learns about its own outputs from the registry.invoke@v1 reply", strings.Join(systemPrefixes, " "))
		}
		c.subs = append(c.subs, p.Topic)
		return map[string]string{"subscribed": p.Topic}, nil
	}
	for i, t := range c.subs {
		if t == p.Topic {
			c.subs = append(c.subs[:i], c.subs[i+1:]...)
			break
		}
	}
	return map[string]string{"unsubscribed": p.Topic}, nil
}

func (s *Server) ctlLog(raw json.RawMessage) (any, error) {
	var p struct {
		Since string `json:"since"`
		Topic string `json:"topic"`
		Limit int    `json:"limit"`
	}
	if len(raw) > 0 {
		if err := json.Unmarshal(raw, &p); err != nil {
			return nil, err
		}
	}
	q := buslog.Query{Topic: p.Topic, Limit: p.Limit}
	if p.Since != "" {
		d, err := time.ParseDuration(p.Since)
		if err != nil {
			return nil, fmt.Errorf("bad since: %w", err)
		}
		q.SinceWall = time.Now().Add(-d).UnixNano()
	}
	msgs, err := s.log.Query(q)
	if err != nil {
		return nil, err
	}
	return map[string]any{"messages": msgs}, nil
}

// InspectClient, InspectService and InspectSub are the bus.inspect@v1 reply.
type InspectClient struct {
	ID        int64     `json:"id"`
	Domain    string    `json:"domain"`
	PID       int32     `json:"pid"`
	UID       uint32    `json:"uid"`
	Connected time.Time `json:"connected"`
	// LastRecv is when a frame was last read from this client. Zero means
	// nothing since it connected. A watchdog can use this instead of sending
	// a liveness request: see the note on conn.lastRecvNS.
	LastRecv      time.Time `json:"last_recv"`
	Services      []string  `json:"services"`
	Subscriptions []string  `json:"subscriptions"`
	// Outbox is the per-class backlog, indexed by QoS rank (0 user-interactive
	// ... 3 background). A growing OldestAgeMS in a low class beside traffic
	// in a higher one is starvation (no aging; see README).
	Outbox  [proto.NumQoS]ClassStats `json:"outbox"`
	Dropped int                      `json:"dropped"`
	// Segments: fds the daemon holds open for this client right now (queued
	// for delivery to it), and lifetime counts. Bytes are declared sizes.
	Segments SegmentStats `json:"segments"`
}

// SegmentStats is one client's shared-memory activity.
type SegmentStats struct {
	OpenQueued   int   `json:"open_queued"`
	OpenBytes    int64 `json:"open_bytes"`
	Delivered    int   `json:"delivered"`
	Received     int64 `json:"received"`
	ReceivedByte int64 `json:"received_bytes"`
}
type InspectService struct {
	Name   string `json:"name"`
	Domain string `json:"domain"`
	Client int64  `json:"client"`
}
type InspectSub struct {
	Topic  string `json:"topic"`
	Domain string `json:"domain"`
	Client int64  `json:"client"`
}
type InspectReply struct {
	Clients       []InspectClient  `json:"clients"`
	Services      []InspectService `json:"services"`
	Subscriptions []InspectSub     `json:"subscriptions"`
	Handles       []InspectHandle  `json:"handles"`
	Domains       []InspectDomain  `json:"domains"`
	Clock         string           `json:"clock"`
}

func (s *Server) inspect() InspectReply {
	r := InspectReply{Clients: []InspectClient{}, Services: []InspectService{}, Subscriptions: []InspectSub{}, Clock: s.clock.Now().String(),
		Handles: s.inspectHandles(), Domains: s.inspectDomains()}
	for _, c := range s.conns {
		cs, dropped := c.out.stats()
		oq, ob, sent := c.out.segStats()
		r.Clients = append(r.Clients, InspectClient{
			Outbox: cs, Dropped: dropped,
			Segments: SegmentStats{oq, ob, sent, c.segsIn, c.segBytesIn},
			ID:       c.id, Domain: c.domain, PID: c.cred.PID, UID: c.cred.UID, Connected: c.since,
			LastRecv: lastRecv(c),
			Services: append([]string{}, c.services...), Subscriptions: append([]string{}, c.subs...),
		})
		for _, t := range c.subs {
			r.Subscriptions = append(r.Subscriptions, InspectSub{t, c.domain, c.id})
		}
	}
	for n, c := range s.services {
		r.Services = append(r.Services, InspectService{n, c.domain, c.id})
	}
	sort.Slice(r.Clients, func(i, j int) bool { return r.Clients[i].ID < r.Clients[j].ID })
	sort.Slice(r.Services, func(i, j int) bool { return r.Services[i].Name < r.Services[j].Name })
	sort.Slice(r.Subscriptions, func(i, j int) bool {
		a, b := r.Subscriptions[i], r.Subscriptions[j]
		return a.Client < b.Client || (a.Client == b.Client && a.Topic < b.Topic)
	})
	return r
}

// ctlDomain registers or removes a per-domain socket. Only a client on the
// session socket may: a domain must not be able to mint other domains.
func (s *Server) ctlDomain(c *conn, verb string, raw json.RawMessage) (any, error) {
	if c.viaDomain {
		return nil, cerr("forbidden", "domain sockets are managed from the session socket only")
	}
	var p struct {
		Identity, Path, Cgroup string
		UIService              string `json:"ui_service,omitempty"`
		NS                     bool
		Surface                bool
		UID                    *uint32
	}
	if err := json.Unmarshal(raw, &p); err != nil || p.Identity == "" {
		return nil, errors.New(`needs {"identity":"domain:<name>:<id>","path":"<socket>","cgroup":"<optional, /proc/<pid>/cgroup form>","ns":<optional bool: attest namespaces too>,"uid":<optional: required peer uid>}`)
	}
	if verb == "bus.domain.remove@v1" {
		return map[string]string{"removed": p.Identity}, s.removeDomainLocked(p.Identity)
	}
	if p.UIService != "" && (!p.Surface || !strings.HasPrefix(p.UIService, "ui.") || !nameRE.MatchString(p.UIService)) {
		return nil, errors.New("ui_service must be a valid ui.* service on a surface-only window")
	}
	// AddDomain takes s.mu, which control's caller already holds.
	err := s.addDomainLockedWithUI(p.Identity, p.Path, p.Cgroup, p.NS, p.Surface, p.UIService)
	if err == nil && p.UID != nil {
		if err = s.setDomainUIDLocked(p.Identity, *p.UID); err != nil {
			s.removeDomainLocked(p.Identity)
		}
	}
	return map[string]string{"added": p.Identity}, err
}

// lastRecv is conn.lastRecvNS as a time, zero when nothing has been read from
// the client since it connected.
func lastRecv(c *conn) time.Time {
	ns := c.lastRecvNS.Load()
	if ns == 0 {
		return time.Time{}
	}
	return time.Unix(0, ns)
}
