# 0032. Chronicle: naming the append-only provenance log

- **Status:** accepted
- **Date:** 2026-12-26

## Context

Aurora's append-only, hash-chained bus and provenance log is one of the system's defining mechanisms: every verb invocation, capability handle lifecycle event, approval decision, export, and `provenance.created` record lands in it, feeds invariant-checked replay, drives `aurora activity`, feeds `indexd`'s live queries, and now supplies verified chains to `aurora recipe save` (`0030`).

Until now, the log had no settled name in the repository. `README.md` listed **"A name for the chronicle"** as its sole open question, calling it "the chronicle" in prose while the code used `buslog`, `bus.log@v1`, and `aurora activity`. `ROADMAP.md` and `docs/future-directions.md` also drifted between "bus log", "provenance log", and "chronicle".

## Decision

**The official name of Aurora's append-only, hash-chained provenance and event log is Chronicle** (in prose: *the Chronicle*).

### Naming scope

- **Documentation, decision records, UI copy, and new contracts/APIs** use **Chronicle** when referring to the append-only hash-chained log and its verified history.
- **Permanent stable aliases stay unchanged.** Existing technical packages, wire verbs, and CLI commands are **not** renamed or broken:
  - `bus/buslog` remains the Go package name for the segment reader/writer and hash chain.
  - `bus.log@v1` remains the bus control verb.
  - `aurora activity` remains the CLI command for inspecting the Chronicle timeline.
  - `provenance.created` and `provenance.exported` remain the bus event topics.

### Why keep stable aliases

Renaming `buslog` or `bus.log@v1` would cause churn across 16 Go modules, demos, and existing replay fixtures while buying no security or clarity at the wire layer. Settling **Chronicle** as the product and architecture term while explicitly declaring `buslog` and `aurora activity` permanent stable aliases closes the naming ambiguity without breaking compatibility.

## Open questions

- **CLI alias (`aurora chronicle`).** Whether to add `aurora chronicle` as a thin synonym for `aurora activity` in a future shell polish pass. Not required for this decision.

## Consequences

- Closes the open question in `README.md` ("A name for the chronicle").
- Gives `README.md`, `ROADMAP.md`, `docs/future-directions.md`, Atlas Stage 12 provenance views, and `0030` (Recipes saved from the Chronicle) one consistent vocabulary.
- Zero breaking changes to `bus/buslog`, `bus.log@v1`, `aurora activity`, or existing demos and tests.
