package service

import (
	"context"
	"encoding/json"
	"sort"
	"strings"

	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/contracts/surface"
	"github.com/antiartificial/aurora/controller/internal/invoke"
	ctlsurface "github.com/antiartificial/aurora/controller/internal/surface"
)

// publish serves surface.publish@v1 {"surface": {...}}.
//
// # WHY THE BUS CARRIES THIS AND THE MANIFEST CANNOT
//
// registry.describe@v1 builds a descriptor from a manifest, so an app without
// one -- Atlas is the case that made this necessary -- has no surface for the
// compositor to relay at all. Publishing lets such an app announce its own
// descriptor rather than have the controller invent one from a manifest it
// does not have.
//
// # THE GATE
//
// A descriptor is a claim about what an app can do and which grants it needs,
// so writing one for another app would forge that claim in every compositor's
// listing. The rule is therefore the one registry.describe@v1 and ui.act@v1
// already apply -- surfaceCaller -- and it is that function, not a copy: a
// domain may publish only the surface of the app whose domain name it holds
// (invoke.DomainName, the same mapping the launch path uses), and the session,
// which is the person, may publish for any app it names. Reusing the function
// is what keeps publish from becoming the looser door.
//
// # WHAT IS KEPT
//
// surface.Unmarshal validates in the same step as parsing, so an invalid
// descriptor is refused with the validator's reason instead of being stored
// for the shell to choke on at draw time. The canonical bytes (Marshal) are
// re-read into the stored value, so the in-memory set and what list puts on
// the wire are the same sorted shape rather than two descriptions that drift.
//
// The publisher identity plus app id is the key: republishing from one window
// replaces its descriptor while another window of the same app remains
// distinct and independently routable.
//
// # HOW LONG IT LASTS
//
// The stored descriptor is bound to the bus connection identity that published
// it and is dropped when that publisher is no longer connected; lifetime.go
// holds the rule. Publishing records which daemon connections carry the
// caller's identity, which is why the bind happens here and not in the store.
func (s *Service) publish(req proto.Envelope) (any, *invoke.Error) {
	var q struct {
		Surface json.RawMessage `json:"surface"`
	}
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	if len(q.Surface) == 0 {
		return nil, &invoke.Error{Code: "bad_surface",
			Msg:    "surface.publish@v1 needs {\"surface\": {...}}",
			Detail: "the descriptor travels under \"surface\"; nothing was published"}
	}
	d, err := surface.Unmarshal(q.Surface)
	if err != nil {
		return nil, &invoke.Error{Code: "bad_surface",
			Msg:    "the published surface does not validate",
			Detail: err.Error()}
	}
	if e := s.surfaceCaller(req.From, d.App); e != nil {
		return nil, e
	}
	if d.Publisher != "" {
		return nil, &invoke.Error{Code: "bad_surface", Msg: "publisher is controller metadata and may not be set by an app"}
	}
	// A domain's grant chip is controller metadata derived from the validated
	// manifest. Do not trust the app process to describe its own access: it could
	// otherwise hide a declared capability or claim one it was never granted.
	// Session publishers are the person, rather than an app identity, and keep
	// their explicit descriptor unchanged.
	if _, isDomain := ctlsurface.DomainOf(req.From); isDomain {
		d.Grants = []string{}
		if s.Reg != nil {
			if app, ok := s.Reg.App(d.App); ok && app.Manifest != nil {
				d.Grants = descriptorGrants(app.Manifest.Capabilities)
			}
		}
	}
	// Unmarshal already validated, so Marshal cannot fail here; it is still
	// checked rather than ignored, because a silent store of unvalidated bytes
	// would be exactly the failure this path exists to prevent.
	b, err := d.Marshal()
	if err != nil {
		return nil, &invoke.Error{Code: "bad_surface",
			Msg:    "the published surface does not validate",
			Detail: err.Error()}
	}
	canon, err := surface.Unmarshal(b)
	if err != nil {
		return nil, &invoke.Error{Code: "bad_surface",
			Msg:    "the published surface does not survive canonicalisation",
			Detail: err.Error()}
	}
	p := publication{d: canon, from: req.From, bound: s.bind(context.Background(), req.From)}
	s.setPublished(p)
	return map[string]any{"ok": true, "publisher": p.from, "action_service": actionServiceName(p.from)}, nil
}

// setPublished records p under its bus-stamped publisher identity. A process
// may publish one surface per connection; another window of the same app has
// another identity and therefore another entry.
func (s *Service) setPublished(p publication) {
	s.pubMu.Lock()
	defer s.pubMu.Unlock()
	if s.published == nil {
		s.published = make(map[string]publication)
	}
	p.d = cloneDescriptor(p.d)
	s.published[publicationKey(p.from, p.d.App)] = p
}

func publicationKey(publisher, app string) string { return publisher + "\x00" + app }

// Published returns every surface published over the bus whose publisher is
// still connected, ordered by app id and already canonical (actions and
// grants sorted).
//
// It is the set surface.list@v1 answers with, exported so an in-process reader
// sees exactly what the wire would carry instead of rebuilding the rule.
// Manifest-derived descriptors are deliberately absent: registry.describe@v1
// covers those under its own gate, and mixing them in would let a manifest
// claim the authority of a person's grant merely by sharing an array.
//
// It reaps first: the lifetime rule is applied where the set is read, so a
// descriptor whose publisher is gone is never observed. That costs one
// bus.inspect@v1 round trip per call, which is why the compositor's polling
// interval (2 s) is the real rate.
func (s *Service) Published() []surface.Descriptor {
	s.reap()
	s.pubMu.Lock()
	defer s.pubMu.Unlock()
	out := make([]surface.Descriptor, 0, len(s.published))
	for _, p := range s.published {
		d := cloneDescriptor(p.d)
		d.Publisher = p.from
		out = append(out, d)
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i].App == out[j].App {
			return out[i].Publisher < out[j].Publisher
		}
		return out[i].App < out[j].App
	})
	return out
}

// actionServiceName is a bus service name a launched window may claim for its
// own identity. busd enforces the same derivation when accepting registration.
func actionServiceName(identity string) string {
	return "surface." + strings.ReplaceAll(identity, ":", ".")
}

// cloneDescriptor copies the slices a Descriptor owns, so a caller holding the
// returned value cannot mutate what another request is about to read.
func cloneDescriptor(d surface.Descriptor) surface.Descriptor {
	cp := d
	cp.Actions = make([]surface.Action, len(d.Actions))
	for i, a := range d.Actions {
		a.Grants = append([]string(nil), a.Grants...)
		cp.Actions[i] = a
	}
	cp.Grants = append([]string(nil), d.Grants...)
	return cp
}
