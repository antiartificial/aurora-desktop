package service

import (
	"context"
	"encoding/json"
	"fmt"
	"sort"
	"time"

	"github.com/antiartificial/aurora/contracts/surface"
)

// A published surface lives exactly as long as the bus session that published
// it. This file is that rule and nothing else.
//
// # WHY A SESSION, AND WHAT A SESSION IS HERE
//
// The harmful case is a descriptor outliving the process that wrote it: the
// compositor binds a band to the first window of an app id, so a leftover
// descriptor attaches a header -- an app's name, its actions, its grant count
// -- to a window that does not describe it. The publication therefore has to
// die with its publisher, not at some deadline of its own.
//
// busd does not notify a service when a peer disconnects (there is no
// peer-gone event; an envelope carries the caller's identity string and no
// connection id), so the controller cannot be pushed this fact. It asks
// instead: bus.inspect@v1 is the daemon's own client table, and a client's
// (identity, connection id) pair is stable for exactly the life of one
// connection. The set is read when the published set is read, so a stale
// descriptor is never *served*, whatever happened between reads.
//
// # WHY THE CONNECTION ID IS RECORDED, NOT JUST THE IDENTITY
//
// Publishing records the daemon connection ids that carried that identity at
// publish time. Identity alone would be wrong in the case that matters most:
// an app that quits and is started again gets the same identity ("uid1000:atlas"
// is a uid and a process name), so a descriptor bound to the name would be
// inherited by the next run that has a surface, and by the next run that has
// none it would stay. Bound to the connection that published, a restart has no
// overlap with the recorded ids and the old descriptor is gone.
//
// # WHAT IT DOES NOT COVER
//
// A publication from a caller busd cannot be asked about (Peers nil: the
// in-process tests, and any embedder that never wires one) has no lifetime
// rule at all and keeps today's behaviour. A publication whose publish-time
// inspect failed is bound to the identity only, so it survives while any
// connection with that identity exists. Neither case can extend a publication
// past a live publisher, and both are visible in the log.
//
// # WHY NOT A TTL
//
// A heartbeat would make a live but idle app lose its header, and no publisher
// sends a heartbeat today -- the toolkit announces once at startup -- so a TTL
// would be a rule that every existing app violates. It expires the honest
// case to catch the dead one. Explicit withdrawal (surface.withdraw@v1) is the
// publisher's own way to end a publication early; this rule ends it when the
// publisher can no longer be found.

// Session is one bus connection: the identity busd stamped on it and the
// daemon's id for the connection itself. Both come from busd, never from the
// caller.
type Session struct {
	Domain string
	ID     int64
}

// Peers is the bus's client table, narrowed to what the lifetime rule needs:
// who is connected right now. A test supplies a fake; controllerd supplies
// BusPeers.
type Peers interface {
	Sessions(ctx context.Context) ([]Session, error)
}

// Caller is the one bus client method BusPeers uses, narrowed so this file
// does not depend on a socket.
type Caller interface {
	Control(ctx context.Context, verb string, payload any) (json.RawMessage, error)
}

// PeerTimeout bounds the inspect call. The compositor asks for the published
// set every 2 s; a stalled daemon must not make that read hang, and a read
// that cannot reach the daemon keeps what it has rather than emptying the set
// on a transport error.
const PeerTimeout = time.Second

// BusPeers reads busd's client table.
type BusPeers struct {
	C Caller
}

// Sessions returns every connected client's identity and connection id. It is
// bus.inspect@v1, the daemon's own account of the connections, so a caller
// cannot appear live by asserting it: the row exists only while the socket
// does.
func (p BusPeers) Sessions(ctx context.Context) ([]Session, error) {
	if p.C == nil {
		return nil, fmt.Errorf("no bus client to inspect")
	}
	ctx, cancel := context.WithTimeout(ctx, PeerTimeout)
	defer cancel()
	raw, err := p.C.Control(ctx, "bus.inspect@v1", nil)
	if err != nil {
		return nil, err
	}
	var r struct {
		Clients []struct {
			ID     int64  `json:"id"`
			Domain string `json:"domain"`
		} `json:"clients"`
	}
	if err := json.Unmarshal(raw, &r); err != nil {
		return nil, fmt.Errorf("bus.inspect@v1 reply: %w", err)
	}
	out := make([]Session, 0, len(r.Clients))
	for _, c := range r.Clients {
		out = append(out, Session{Domain: c.Domain, ID: c.ID})
	}
	return out, nil
}

// publication is one stored descriptor with the session that may keep it
// alive: the identity it was published under, and the daemon connections that
// identity had at that moment.
type publication struct {
	d     surface.Descriptor
	from  string
	bound []int64
}

// bind records which connections currently carry from. It is normally
// non-empty: the caller is publishing over one of them. An empty result -- the
// client table could not be read, or the identity has already gone between the
// publish and this read -- leaves the publication tied to the identity alone,
// which is the weaker but still safe rule (see reap).
func (s *Service) bind(ctx context.Context, from string) []int64 {
	if s.Peers == nil {
		return nil
	}
	sessions, err := s.Peers.Sessions(ctx)
	if err != nil {
		s.logf("surface: cannot read the bus client table (%v); the publication for %q is tied to its identity, not its connection", err, from)
		return nil
	}
	var ids []int64
	for _, se := range sessions {
		if se.Domain == from {
			ids = append(ids, se.ID)
		}
	}
	sort.Slice(ids, func(i, j int) bool { return ids[i] < ids[j] })
	return ids
}

// reap drops every publication whose publisher is no longer connected. It is
// called before the published set is read, so the rule is applied to what is
// served rather than on a timer of its own.
//
// A failure to read the client table keeps the set: losing the daemon is not
// evidence that an app is gone, and removing a live app's header because the
// bus hiccuped would be the worse error. The failure is logged once per
// distinct error, so a daemon that stays down does not write the same line
// every 2 s.
func (s *Service) reap() {
	if s.Peers == nil {
		return
	}
	s.pubMu.Lock()
	empty := len(s.published) == 0
	s.pubMu.Unlock()
	if empty {
		return
	}
	sessions, err := s.Peers.Sessions(context.Background())
	if err != nil {
		s.logPeerError(err)
		return
	}
	s.clearPeerError()
	live := make(map[string]map[int64]bool, len(sessions))
	for _, se := range sessions {
		m := live[se.Domain]
		if m == nil {
			m = make(map[int64]bool)
			live[se.Domain] = m
		}
		m[se.ID] = true
	}
	s.pubMu.Lock()
	defer s.pubMu.Unlock()
	for publisher, p := range s.published {
		ids := live[p.from]
		kept := false
		if len(p.bound) == 0 {
			kept = len(ids) > 0
		} else {
			for _, id := range p.bound {
				if ids[id] {
					kept = true
					break
				}
			}
		}
		if !kept {
			delete(s.published, publisher)
			s.logf("surface: publication for %s ended: its publisher (%s) is no longer connected", p.d.App, p.from)
		}
	}
}

// logPeerError writes a failed client-table read, once per distinct error.
func (s *Service) logPeerError(err error) {
	msg := err.Error()
	s.peerMu.Lock()
	dup := msg == s.peerErr
	s.peerErr = msg
	s.peerMu.Unlock()
	if !dup {
		s.logf("surface: cannot read the bus client table (%v); keeping every publication until it answers", err)
	}
}

func (s *Service) clearPeerError() {
	s.peerMu.Lock()
	s.peerErr = ""
	s.peerMu.Unlock()
}

// logf is Logf when a logger is wired, and silence otherwise.
func (s *Service) logf(format string, args ...any) {
	if s.Logf != nil {
		s.Logf(format, args...)
	}
}
