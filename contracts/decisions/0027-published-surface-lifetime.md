# 0027. A published surface lives as long as the connection that published it

- **Status:** proposed
- **Date:** 2026-11-09

## Context

`surface.publish@v1` stores a descriptor in the controller's published set, keyed by app id, and
nothing ever removed it. `docs/surface-seam.md` lists the consequence as gap 4: an app that quits
leaves its descriptor in `surface.list@v1`, so the next process with that app id inherits a surface
it never published. That is not cosmetic. The compositor's relay (`SurfaceRelay`,
`compositor/src/shell/header.rs`) polls the set every 2 s and binds a band to the first window of an
app id, so an inherited descriptor puts a dead app's title, actions and grant count on a live
window.

The right end condition is the publisher's own session ending, and busd does not report it. Its
envelope carries the caller's identity string (`From`, stamped from SO_PEERCRED) and no connection
id; `drop` in `bus/server/server.go` closes the client's own pending requests and leases and tells
no service that a peer is gone. A service therefore cannot be pushed this fact, and tying it to an
app's *identity* alone would not be enough: busd's identity for a session client is `uid<N>:<comm>`
(a uid and a process name), so a restarted app has the same identity, which is exactly the case that
must not inherit.

## Decision

A publication is bound to the bus session that published it, and it ends when that session has no
connection left.

- At publish, the controller records the caller's identity (`From`) and the daemon connection ids
  that carried that identity at that moment (`bus.inspect@v1`, `Peers` / `BusPeers` in
  `controller/internal/service/lifetime.go`). The bus's own client table is the oracle, so a caller
  cannot appear live by asserting it.
- Before the published set is read, `reap` drops every publication for which none of the recorded
  connections is still in that table. `Published()` reaps, and `surface.list@v1` is its only reader,
  so a descriptor whose publisher is gone is never *served*. The set is not swept on a timer: there
  is nothing to sweep for.
- Recording connection ids and not only the identity is what makes a restart safe. A new process has
  the same identity on a new connection, so it has no overlap with the recorded set and the previous
  run's descriptor is removed rather than inherited. Two windows of one app record both connections,
  and the surface survives while either is open.
- If the client table cannot be read, the set is kept. A stopped or wedged daemon is not evidence
  that an app exited, and removing a live window's band on a transport error is the worse error. The
  failure is logged once per distinct error, not once per read.
- `surface.withdraw@v1` (`{"app": "..."}`, reply `{"ok": true, "withdrawn": <bool>}`) is added as the
  publisher's explicit end, for a window that closes while its process lives on. Its gate is
  `surfaceCaller` -- the same function `surface.publish@v1`, `registry.describe@v1` and `ui.act@v1`
  use, not a copy -- so a domain may withdraw only the app whose domain name it holds and the
  session may withdraw for any app it names. Withdrawing nothing is not an error, because an app
  that withdraws on exit will race its own disconnect.

A heartbeat/TTL was rejected: no publisher sends one today (the toolkit announces once at startup),
so a TTL would expire the live-but-idle case to catch the dead one, and the refresh would have to be
added to every app before the rule was true of any of them. Explicit withdrawal plus the session
binding covers the same ground without a deadline that a live window violates.

## Open questions

- Should busd gain a `bus.peer.gone` event (or carry the connection id on the envelope) so a service
  can be pushed this rather than reading the client table on every read of the set? It would remove
  one `bus.inspect@v1` round trip per `surface.list@v1` (currently the relay's 2 s cadence) and make
  the rule push-based. It is a bus change, so it is not made here.
- Nothing is decided about the trust questions this record touches: whether `ui.act@v1` may run a
  manifest-less surface, whether `shell_chrome` may gate the band, and whether `registry.describe@v1`
  keeps its caller gate. What a descriptor is *allowed to say* is unchanged; only how long it is
  kept is decided.

## Consequences

Easier: a window can no longer inherit a previous process's band, and the published set now shrinks
by itself, so `surface.list@v1` is the whole statement it claims to be. The compositor needs no
change: it already treats the list as the complete published set and removes a band whose descriptor
leaves it (`compositor/tests/header.rs` proves this on the list-only path).

Harder: every read of the published set is one control round trip to busd, capped at 1 s
(`PeerTimeout`). A controller wired without a `Peers` implementation keeps the old never-expiring
behaviour, which is the bug; `controllerd` always sets one, and the field's comment says so.

Not covered: how quickly a dead publisher's descriptor stops being *observable*. The rule is applied
when the set is read, so between the publisher's death and the next `surface.list@v1` the stale
descriptor sits in memory -- never served, and never inherited, because the read that would serve it
also removes it.
