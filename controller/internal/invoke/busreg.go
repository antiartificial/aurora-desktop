package invoke

import "fmt"

// DomainBus registers domains with the bus (see internal/busreg). surfaceOnly
// says the domain is a launched window: it may publish, withdraw and receive
// actions for its own surface and nothing else (decision 0028).
type DomainBus interface {
	AddDomain(identity, path, cgroup string, surfaceOnly bool) error
	RemoveDomain(identity string) error
}

// WindowServiceBus can bind one optional, manifest-authorized accessibility
// endpoint to a surface-only launched window.
type WindowServiceBus interface {
	AddWindowDomain(identity, path, cgroup, uiService string) error
}

type domIdent struct {
	ID       string
	Attested bool
}

// domainIdentity makes sure the domain is registered with busd and returns
// its identity and whether the bus is attesting it. Registration failures
// never fail the invoke: the app still runs, but the record says
// attested=false and the app is not reachable as a domain on the bus.
//
// surfaceOnly marks the domain as a launched window, which busd uses to refuse
// it the daemon's control surface (everything but ping and subscribe). Only
// the controller knows which domains are windows: a window's name is minted per
// launch (LaunchDomainName), and busd cannot tell it from a verb domain by
// identity or cgroup.
func (iv *Invoker) domainIdentity(name string, surfaceOnly bool, uiServices ...string) (id string, attested bool) {
	id, sock, err := iv.Runner.Identity(name)
	if err != nil {
		iv.logf("WARNING: cannot read identity of %s: %v", name, err)
		return "", false
	}
	if iv.Bus == nil {
		return id, false
	}
	iv.regMu.Lock()
	defer iv.regMu.Unlock()
	if iv.registered[name] == id {
		return id, true
	}
	cg, err := iv.Runner.Cgroup(name)
	if err != nil {
		iv.logf("WARNING: cannot read the cgroup of %s: %v; registering it WITHOUT one, so busd cannot attest it and the compositor will not verify it", name, err)
		cg = ""
	}
	var addErr error
	uiService := ""
	if len(uiServices) > 0 {
		uiService = uiServices[0]
	}
	if uiService != "" {
		b, ok := iv.Bus.(WindowServiceBus)
		if !ok {
			iv.logf("WARNING: bus client cannot bind accessibility service %s for %s", uiService, name)
			return id, false
		}
		addErr = b.AddWindowDomain(id, sock, cg, uiService)
	} else {
		addErr = iv.Bus.AddDomain(id, sock, cg, surfaceOnly)
	}
	if addErr != nil {
		iv.logf("WARNING: bus refused or could not register %s (%s): %v; the app will not appear as its domain on the bus", id, sock, addErr)
		return id, false
	}
	if iv.registered == nil {
		iv.registered = map[string]string{}
	}
	iv.registered[name] = id
	iv.logf("registered %s with the bus at %s", id, sock)
	return id, true
}

// Teardown unregisters one domain from the bus.
func (iv *Invoker) Teardown(name string) error {
	iv.regMu.Lock()
	defer iv.regMu.Unlock()
	id, ok := iv.registered[name]
	if !ok || iv.Bus == nil {
		return nil
	}
	if err := iv.Bus.RemoveDomain(id); err != nil {
		return fmt.Errorf("unregister %s: %w", id, err)
	}
	delete(iv.registered, name)
	return nil
}

// Close unregisters every domain this controller registered. Domains
// themselves are never destroyed by the controller, so this is the teardown.
func (iv *Invoker) Close() {
	// Windows first: their teardown revokes handles and unregisters domains.
	iv.stopLaunches()
	// Stop attested agent domains and discard lingering open snapshot transactions.
	iv.stopAgentDomains()
	if iv.txMgr != nil {
		iv.txMgr.discardOpen()
	}
	iv.regMu.Lock()
	names := make([]string, 0, len(iv.registered))
	for n := range iv.registered {
		names = append(names, n)
	}
	iv.regMu.Unlock()
	for _, n := range names {
		if err := iv.Teardown(n); err != nil {
			iv.logf("WARNING: %v", err)
		}
	}
	// Revoke the capability epoch handle. capbus.Client.Close does this; it
	// was never called, so every controllerd run left its epoch handle minted
	// and unrevoked in the log forever. That made "minted and never revoked"
	// meaningless noise in `aurora activity`. Revoking it on a clean stop
	// gives that signal its meaning back: an epoch handle still outstanding
	// means the controller did not shut down cleanly.
	if c, ok := iv.Caps.(interface{ Close() }); ok && c != nil {
		c.Close()
	}
}
