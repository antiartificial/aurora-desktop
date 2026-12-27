# 0031. Snapshot transactions, attested agent domains, and taint labels v0

- **Status:** proposed
- **Date:** 2026-12-27

## Context

Phase 10 of `docs/toy-desktop-os-plan.md` requires agents to use the same verbs as
everything else, inside isolated per-session domains, with every risky effect gated by
the user. Three pieces of controller and adapter infrastructure must agree on one
contract before the gateway, Atlas diff view, and activity timeline rely on them:

1. **Copy-on-write snapshot transactions.** `docs/future-directions.md` §3.2 defines
   snapshot transactions as the mechanism behind proposed write verbs: an agent works in
   a btrfs copy-on-write snapshot, the user inspects a structured file diff (with
   provenance metadata), and then commits or discards. `adapter/linux/internal/dom`
   already uses btrfs subvolumes when the data directory is on btrfs, and falls back to
   plain directories only for domain creation. For snapshot transactions, a silent
   overlay or copy fallback would either hide performance/semantic cliffs or weaken
   atomicity; non-btrfs paths must refuse loudly.
2. **Attested per-session agent domains.** The gateway's `PolicyFromCaps` derives an
   agent's live tool surface strictly from bus capability handles held by a domain
   identity (`file:<path>`, `service:<app>/<verb>`, `ui:read:<service>`). Without a
   controller-owned spawn/stop lifecycle that creates a zero-grant domain, mints those
   exact `contracts/object` handles, registers the domain with `busreg`, and revokes
   everything on stop, agent sessions would either inherit ambient session rights or
   rely on static policy files alone.
3. **Taint labels v0 and explicit declassification.** General-purpose wrapped CLI tools
   are opaque to the bus. As noted in Phase 10 and Debenedetti et al. ("Defeating Prompt
   Injections by Design", CaMeL, 2025), the only sound propagation rule across opaque
   verbs is the union of input labels. That rule saturates over time; the honest answer
   is not heuristic sanitization, but an explicit, logged user declassification gesture
   before tainted data may cross an `external` verb boundary.

## Decision

### 1. Btrfs CoW snapshot transactions

Snapshot transactions are exposed through a `domain.Snapshotter` seam (`Begin`, `Diff`,
`Commit`, `Discard`) and managed by `invoke.TxManager` via four session-only registry
verbs:

- `registry.tx.begin@v1` (`{"base_dir", "domain?", "label?"}`): creates a writable btrfs
  CoW snapshot of `base_dir` and returns `tx_id`, `base_dir`, `snapshot_dir`, and state
  `"open"`.
- `registry.tx.diff@v1` (`{"tx_id"}`): walks `base_dir` and `snapshot_dir` and returns
  deterministic `added`, `modified`, and `deleted` file entries carrying relative path,
  change kind, SHA-256 digests (`sha256`, `old_sha256`), byte sizes (`size`, `old_size`),
  `user.aurora.provenance` records, and taint labels — ready for an Atlas diff view.
- `registry.tx.commit@v1` (`{"tx_id"}`): atomically exchanges `snapshot_dir` into
  `base_dir` (via `renameat2(RENAME_EXCHANGE)` on Linux, deleting the replaced subvolume)
  and emits a non-ephemeral `tx.committed` chronicle event.
- `registry.tx.discard@v1` (`{"tx_id"}`): removes `snapshot_dir` cleanly without touching
  `base_dir` and emits a non-ephemeral `tx.discarded` chronicle event.

**Loud refusal on non-btrfs filesystems.** The real `BtrfsSnapshotter` checks filesystem
magic via `syscall.Statfs` against `BTRFS_SUPER_MAGIC` (`0x9123683e`). If `base_dir` (or
`snapshot_dir`) is not on btrfs, it fails closed with `snapshot_unsupported`. There is no
silent overlayfs or recursive-copy fallback in production. Tests inject a `FakeSnapshotter`
through the `domain.Snapshotter` seam to exercise commit, discard, and diff semantics on
any host filesystem.

**Caller rule.** All four `registry.tx.*@v1` verbs are session-only (`mayDecide`). Domain
callers are refused with `not_permitted`.

### 2. Attested per-session agent domains

The controller owns three session-only verbs for per-session agent domains:

- `registry.agent.spawn@v1`: creates a fresh domain named `agent-<slug>-<hash>-<rand>`
  (bounded to <= 32 characters, satisfying `dom.ValidName`) with **zero inherited grants**.
  It validates and mints only the explicitly requested least-privilege `contracts/object`
  handles:
  - `roots`: `file:<canonical-path>` with rights `read` (`mode: "ro"`), `read,write`
    (`mode: "rw"`), or `read,write,destroy` (`mode: "destroy"`).
  - `verbs`: `service:<app>/<verb>` (or `service:<app>`) with right `use`. Bare
    `service:registry` handles are refused.
  - `ui_services`: `ui:read:<ui.slug>` with right `use`, matching `gateway.PolicyFromCaps`.
  The controller registers the domain's attested `domain:agent-...` identity with
  `busreg`, tracks every minted handle id, and emits `agent.domain.spawned`.
- `registry.agent.stop@v1`: revokes every capability handle minted for the session,
  unregisters the domain from `busreg`, destroys the domain storage, and emits
  `agent.domain.stopped`.
- `registry.agent.list@v1`: returns all active agent domains and their granted handles.

When `Invoker.Close()` runs on controller shutdown, every active agent domain is stopped
so no session handles outlive the controller.

### 3. Taint labels v0 and explicit user declassification

**Representation and sound union propagation.** `prov.Record` gains `Taint []string`
(`json:"taint,omitempty"`), backed by a companion extended attribute `user.aurora.taint`
(JSON array of sorted, deduplicated strings) and an in-memory controller index for
filesystems without user xattr support (such as tmpfs). `prov.TaintUnion(sets...)`
computes the sorted, deduplicated union of all input taint sets.

On every verb invocation (including batch verbs with `inputs[]`), the controller computes
the union of active taint labels across all canonical inputs and writes that union onto
the output file's `prov.Record.Taint` and `user.aurora.taint`. Writing tainted output to
a path invalidates any prior declassification of those labels on that path.

**Fail-closed barrier at `external` verbs.** Before approval, ticket spend, or execution
in `Invoker.Invoke`, and before handle derivation or staging in `Invoker.Export`
(`effect = external`), the controller checks active taint across every input. If any
non-declassified taint label remains, the call fails closed with error code
`taint_requires_declassification`, naming both the offending paths and their active taint
labels.

**Explicit session-only declassification.** `registry.declassify@v1` (session-only) takes
`{"path", "labels", "reason"}`, requiring a non-empty canonical absolute path, non-empty
valid label list, and non-empty human reason. It removes those labels from the path's
active taint set, updates `user.aurora.taint` (and any existing `user.aurora.provenance`
xattr), records the declassification, and emits a non-ephemeral `provenance.declassified`
chronicle event carrying `caller`, `path`, `labels`, `remaining`, `reason`, and `ts`.
Once all taint labels on the inputs are explicitly declassified, the `external` verb is
unblocked and proceeds through its normal approval and execution path.

## Consequences

- **No hidden weakening of snapshot guarantees.** Operators on ext4 or tmpfs get an
  immediate, actionable `snapshot_unsupported` error rather than degraded copy/overlay
  behavior.
- **One capability grammar across controller and gateway.** Handles minted by
  `registry.agent.spawn@v1` feed `gateway.PolicyFromCaps` without translation layers or
  parallel policy vocabularies.
- **Honest taint bounds.** Union propagation never drops taint through opaque tools, and
  every declassification is an explicit, attributable, non-ephemeral chronicle entry.
  Stronger structural isolation (privileged planner vs. quarantined reader, as in CaMeL)
  remains future work and is not claimed by taint v0.
