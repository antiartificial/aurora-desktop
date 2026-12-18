// Package launcher is the logic behind the aurora CLI. Everything that talks
// to the bus sits behind contracts/invoke's Backend so tests can inject a
// fake.
//
// The registry protocol itself — App, Verb, Description, Request, Result, the
// effect classes, the Backend port and its sentinel errors — lives in
// contracts/invoke, because the agent gateway speaks the same four verbs and
// must not have to import a desktop UI package to do it. What stays here is
// presentation: turning those values into what an operator reads.
package launcher

import (
	"context"
	"errors"

	"github.com/antiartificial/aurora/contracts/invoke"
)

// hint turns a backend error into an operator-facing message.
func hint(err error) string {
	switch {
	case errors.Is(err, invoke.ErrBusDown):
		return err.Error() + ". Start it first: run `busd`, then `controllerd`."
	case errors.Is(err, invoke.ErrRegistryAbsent):
		return err.Error() + ". The bus is up but nothing serves `registry`: start `controllerd`."
	case errors.Is(err, context.DeadlineExceeded):
		return "timed out waiting for the bus (is `controllerd` hung? raise --timeout)"
	}
	return err.Error()
}
