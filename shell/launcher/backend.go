package launcher

import (
	"time"

	"github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/registry"
)

// busBackend is the shell's backend over busd: a registry client plus the
// other halves the CLI needs from the same connection -- indexd for `aurora
// query` (query.go), an application's a11y server for `aurora ui` (ui.go),
// the bus log for `aurora activity` (activity.go), and registry.plumb@v1
// (plumb.go). Those are the shell's own appetites, which is why they are
// methods here and not in the registry module: the agent gateway wants none
// of them.
type busBackend struct {
	*registry.Backend
}

// Dial returns the shell's backend. It connects lazily, on the first call, so
// `aurora -h` and argument errors never need a bus.
func Dial(socket string, timeout time.Duration) invoke.Backend {
	return &busBackend{registry.New(socket, timeout)}
}
