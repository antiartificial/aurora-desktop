# 0028. A launched window may be an attested bus peer for its own surface

- **Status:** accepted — directed by the user, 2026-11-09
- **Date:** 2026-11-09

## Context

A window launched through `registry.launch@v1` runs in a sandbox (`--clearenv`, a per-window domain
named `win-…`). The original adversarial probe ran a fresh domain directly, outside the controller
launch path, so busd had no per-window socket registered for that probe. Controller launch registers
the window identity and cgroup before the child runs; `domain run` bind-mounts that socket at
`/run/aurora/bus.sock`. The sandbox sets both `AURORA_BUS_SOCK` (toolkit) and `AURORA_BUS_SOCKET`
(other clients). The remaining publication gate was `surfaceCaller`, which accepted a domain only
when its name equalled `invoke.DomainName(app)` (`app-…`). A launched window is `win-…` and could
not publish.

A bus connection carries authority. A sandboxed app can attempt any verb, read the log, or register
as a service. Giving a launched window a bus peer is therefore a real widening from no bus access,
which is made explicit in this decision. Busd grants and leases continue to decide which operations
are permitted.

## Decision

A launched window is an **attested, surface-only bus peer**. It may publish and withdraw its own
surface, and receive actions directed to that publication. It receives no new filesystem, device,
network, grant, or lease authority.

- The window connects only to the socket busd opened for its controller-minted domain identity,
  attested by the cgroup registered before the child starts. The controller launch table binds that
  identity to an app. The shared surface authorization check (`surfaceCaller`) accepts that exact
  binding, so a window acts for its own app only.
- The peer has a deny-by-default control allowlist. It may ping, subscribe/unsubscribe, and register
  one action endpoint whose name busd derives from its attested identity. General registration,
  log access, inspect, mint, and other control verbs remain forbidden. A domain peer is also
  forbidden from calling any `surface.*` endpoint; only the controller relays actions to them.
- The endpoint alias is controller-derived metadata: the publish response exposes it to the
  controller, the controller stores the bus-stamped publisher identity with the publication, and
  `surface.list@v1` returns that identity. `ui.act@v1` validates the selected publisher against
  this table and relays the request to that endpoint. Two windows of one app stay distinct. The
  compositor binds by publisher and exact title; a missing or ambiguous title fails closed.
- Subscriptions remain allowed for compatibility with domain event handling, but system topics are
  refused and delivery filters continue to apply. Action delivery uses a directed request endpoint,
  not a broadcast topic.
- Registration happens before the child starts, and the launch table entry is published before the
  child can run, so the window cannot outrun its attestation.
- Manifest-backed actions keep their existing effect checks, grants/leases, and
  `registry.invoke@v1` path. A published action without a manifest verb is handled by that window
  inside its existing sandbox. Any bus operation it attempts remains subject to busd grants and
  leases.

## Consequences

- Publication lifetime (0027) applies to launched windows: the publication dies with the window's
  connection, so a closed window's surface cannot be inherited.
- One window, one connection, one descriptor, and one directed action channel provide per-window
  routing and lifetime.
- Sandboxed apps become bus clients under per-window identities. They can attempt verbs, but busd
  grants and leases remain the authority for whether those requests succeed. Broader app bus policy
  remains outside this decision.
