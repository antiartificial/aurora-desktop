# 0028. A launched window may be an attested bus peer for its own surface

- **Status:** accepted — directed by the user, 2026-11-09
- **Date:** 2026-11-09

## Context

A window launched through `registry.launch@v1` runs in a sandbox (`--clearenv`, a per-window domain
named `win-…`). It has no bus connection at all: the sandbox sets `AURORA_BUS_SOCKET` while the
toolkit dials `AURORA_BUS_SOCK`, and even if it dialled the right name, `surface.publish@v1` is gated
by `surfaceCaller`, which accepts a domain only when its name equals `invoke.DomainName(app)` —
`app-…`. A launched window is therefore `win-…` and can publish nothing. Measured, not inferred:
the same binary in the same sandbox is refused as `win-…` and accepted as `app-…`.

The consequence is that the surface seam only works for apps started by hand on the session socket.
Every app the launcher starts — the intended path — draws no band, and (once routing exists) could
not receive an action either. Meanwhile the machinery to fix it exists and is unused: busd can open a
listener for a domain at runtime (`bus.domain.add@v1`), the controller already registers each launch
with its cgroup for attestation (`domainIdentity`), and `domain run` binds that socket into the
sandbox at `/run/aurora`.

The reason this was not simply switched on is that a bus connection is authority. A sandboxed app
with a bus can call any service it can reach, read the log, or register itself as a service.

## Decision

A launched window may become an **attested bus peer for its own surface**: it may publish, withdraw
and receive actions for itself, and nothing else. Connecting grants no additional filesystem,
device or network access.

- The window connects only to the socket busd opened for its own domain, attested by the cgroup the
  controller registered before the child starts. The identity and its attestation are recorded
  against the app at launch, and the shared surface authorisation check (`surfaceCaller`, and every
  verb that delegates to it: publish, withdraw, describe, act, list) consults that binding, so a
  `win-…` domain acts for exactly the app it was minted for and for no other.
- The peer is **surface-only**. Log access (`bus.log@v1`) and service registration
  (`bus.register@v1`) are refused for it, along with the rest of the daemon's control surface. These
  refusals are part of the same change that opens the socket, not a later hardening pass: a peer is
  not exposed before it is bounded. The implementation is a **deny-by-default allowlist** at the
  control-verb dispatch point (`bus/server/control.go`): `bus.ping@v1`, `bus.subscribe@v1` and
  `bus.unsubscribe@v1`, and every other verb answers `forbidden` with the reason. That also closes
  `bus.inspect@v1` and `bus.mint@v1`, which a narrower two-verb gate would have left open.
- `subscribe` is allowed because receiving an action is receiving an event. Subscriptions from a
  domain are already refused for system topics (`reserved_topic`, including `provenance.*` and
  `bus.*`), so a window cannot listen to the daemon's own voice or another app's outputs. When an
  action-delivery topic exists, it must be scoped per app: today nothing stops a window subscribing
  to a non-system topic that names another app's surface.
- Registration happens before the child starts, and the launch table entry is published before the
  child can run, so "attested" is never a claim the window can outrun.
- General bus access for app peers stays **deferred** until there is an explicit policy for what
  they may call. This decision is deliberately narrower than "sandboxed apps get a bus".

## Consequences

- Publication lifetime (0027) now applies to launched windows too: the publication dies with the
  window's connection, so a closed window's band cannot be inherited.
- Action routing (the descriptor-authority decision) has a transport: one window, one connection,
  one descriptor, one action channel. An action delivered to a window runs **inside that window's
  existing sandbox permissions**; anything needing more authority still goes through the
  controller's grant path, unchanged.
- The sandbox's reachable surface grows from "no bus" to "a bus peer under a per-window identity".
  That is the trade, stated rather than implied, and it is the same trade a normal desktop app makes
  by existing.

## Not covered

- `bus.mint@v1` and the rest of the control verbs are not part of the window's vocabulary; the
  surface-only flag is the carrier and any future verb must be added to the gate deliberately.
- The window may not register a service, so it cannot receive calls from anything except the
  controller's surface path.
- Deferring general access means an app that wants to be a bus service still needs a manifest-based
  launch path and a policy that does not exist yet.
