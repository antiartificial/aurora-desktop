package service

import (
	"strings"

	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/controller/internal/invoke"
)

// withdraw serves surface.withdraw@v1 {"app": "..."}.
//
// # WHY IT EXISTS
//
// The lifetime rule (lifetime.go) ends a publication when its publisher is
// gone, but a window can close while its process lives on -- a multi-window
// app, or one whose chrome should stop offering actions without quitting -- and
// then nothing would ever remove the descriptor until the process exited. This
// is the publisher's own way to say the surface is over.
//
// # THE GATE
//
// Exactly surfaceCaller: the same function, not a copy, so a domain can
// withdraw only the app whose domain name it holds and the session may
// withdraw for any app it names. If a caller may not publish a descriptor for
// an app, it may not take one away either; otherwise withdraw would be the
// looser door publish.go refuses to be.
//
// Withdrawing something that is not there is not an error. An app that
// withdraws on exit will race its own disconnect and retry, and a refusal
// would tell it nothing it can act on; the reply says whether anything was
// actually removed.
func (s *Service) withdraw(req proto.Envelope) (any, *invoke.Error) {
	var q struct {
		App       string `json:"app"`
		Publisher string `json:"publisher,omitempty"`
	}
	if e := decode(req, &q); e != nil {
		return nil, e
	}
	if q.App == "" {
		return nil, &invoke.Error{Code: "bad_request",
			Msg:    "surface.withdraw@v1 needs {\"app\": \"...\"}",
			Detail: "the app id names which publication to withdraw; one window's surface is not another's"}
	}
	if e := s.surfaceCaller(req.From, q.App); e != nil {
		return nil, e
	}
	key := req.From
	if !strings.HasPrefix(req.From, "domain:") {
		key = q.Publisher
	}
	s.pubMu.Lock()
	had := false
	if key != "" {
		storedKey := publicationKey(key, q.App)
		if _, ok := s.published[storedKey]; ok {
			delete(s.published, storedKey)
			had = true
		}
	} else {
		// The session may withdraw all windows of an app when no publisher was
		// named explicitly; domains can only remove their own identity above.
		for publisher, p := range s.published {
			if p.d.App == q.App {
				delete(s.published, publisher)
				had = true
			}
		}
	}
	s.pubMu.Unlock()
	if had {
		s.logf("surface: publication for %s withdrawn by %s", q.App, req.From)
	}
	return map[string]any{"ok": true, "withdrawn": had}, nil
}
