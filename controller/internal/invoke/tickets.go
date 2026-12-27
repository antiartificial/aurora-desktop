package invoke

import (
	"errors"
	contract "github.com/antiartificial/aurora/contracts/invoke"
	"time"

	"github.com/antiartificial/aurora/controller/internal/prov"
	"github.com/antiartificial/aurora/controller/ticket"
)

// Tickets verifies and redeems powerbox grant tickets.
type Tickets struct {
	Key    []byte
	Now    func() time.Time // default time.Now
	ledger ticket.Ledger
}

func (t *Tickets) now() time.Time {
	if t.Now != nil {
		return t.Now()
	}
	return time.Now()
}

// checkTickets verifies the request's tickets against the planned grants and
// reclassifies the grants they authorise as powerbox. It spends nothing: the
// returned redeem func spends the tickets, and is called only once every other
// check has passed, so a request refused for another reason does not burn them.
// A ticket that does not verify is an error, never a silent downgrade to a
// gesture. A valid ticket outranks a manifest declaration: it is the more
// specific authority, and the record says so.
func (iv *Invoker) checkTickets(req contract.Request, app string, grants []prov.Grant) (func() *Error, *Error) {
	none := func() *Error { return nil }
	var claims []ticket.Claims

	var roIdx []int
	rwIdx := -1
	for i, g := range grants {
		switch g.Mode {
		case "ro":
			roIdx = append(roIdx, i)
		case "rw":
			rwIdx = i
		}
	}

	verifyOne := func(tok, what string, gi int) *Error {
		if iv.Tickets == nil {
			return fail("ticket_unavailable", "this controller has no powerbox key, so it cannot verify tickets", "")
		}
		cl, err := ticket.Verify(iv.Tickets.Key, tok, iv.Tickets.now())
		if err == nil {
			err = cl.Check(ticket.Want{Path: grants[gi].Path, Mode: grants[gi].Mode, App: app, Verb: req.Verb})
		}
		if err != nil {
			var te *ticket.Error
			errors.As(err, &te)
			return fail(te.Code, "%s ticket refused: %s", te.Msg, what, te.Msg)
		}
		grants[gi].Source = prov.SourcePowerbox
		claims = append(claims, cl)
		return nil
	}

	if len(req.InputTickets) > 0 {
		if req.Ticket != "" && (len(req.InputTickets) != 1 || req.InputTickets[0] != req.Ticket) {
			return nil, fail("bad_request", "specify either ticket or input_tickets, not both", "")
		}
		if len(req.InputTickets) > len(roIdx) {
			return nil, fail("bad_request", "got %d input tickets for %d input grant(s)", "", len(req.InputTickets), len(roIdx))
		}
		for i, tok := range req.InputTickets {
			if tok == "" {
				continue
			}
			if e := verifyOne(tok, "input", roIdx[i]); e != nil {
				return nil, e
			}
		}
	} else if req.Ticket != "" {
		if len(roIdx) == 0 {
			return nil, fail("bad_request", "a input ticket was given but this verb has no input grant", "")
		}
		if e := verifyOne(req.Ticket, "input", roIdx[0]); e != nil {
			return nil, e
		}
	}

	if req.OutputTicket != "" {
		if rwIdx < 0 {
			return nil, fail("bad_request", "a output ticket was given but this verb has no output grant", "")
		}
		if e := verifyOne(req.OutputTicket, "output", rwIdx); e != nil {
			return nil, e
		}
	}

	if len(claims) == 0 {
		return none, nil
	}
	return func() *Error {
		if err := iv.Tickets.ledger.Redeem(iv.Tickets.now(), claims...); err != nil {
			var te *ticket.Error
			errors.As(err, &te)
			return fail(te.Code, "ticket refused: %s", te.Msg, te.Msg)
		}
		return nil
	}, nil
}
