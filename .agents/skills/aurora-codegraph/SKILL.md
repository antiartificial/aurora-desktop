---
name: aurora-codegraph
description: >-
  Use CodeGraph across Aurora's Go, Rust, and C++ codebase for symbol lookup,
  blast-radius analysis, affected-test discovery, and import-cycle checks. Use
  before editing shared contracts, compositor modules, or kits/ui internals.
---

# Using CodeGraph in Aurora

Aurora spans 620+ files across Go (16 modules), Rust (`compositor/`), C++ (`kits/`), C, and Python. Use CodeGraph (MCP tools when active, or CLI via shell) instead of brute-force grep to map cross-module dependencies accurately.

## Quick Reference

| Goal | MCP Tool | CLI Equivalent |
| :--- | :--- | :--- |
| Understand a subsystem or feature | `codegraph_explore` | `codegraph explore "<query>"` |
| Read a symbol + callers/callees | `codegraph_node` | `codegraph node <symbol>` |
| Check blast radius before editing | `codegraph_impact` | `codegraph impact <symbol>` |
| Find tests impacted by changed files | `codegraph_affected` | `codegraph affected <file...>` |
| Detect circular file imports | `codegraph_cycles` | `codegraph cycles` |
| Refresh index after edits | — | `codegraph sync` (or `codegraph index` after engine upgrades) |

## Recommended Workflow

1. **Before editing a contract or shared widget (`contracts/`, `bus/`, `kits/ui/ui.h`, `compositor/src/shell/`)**:
   - Run `codegraph explore` on the topic to see verbatim definitions and relationships.
   - Run `codegraph impact <symbol>` to enumerate every caller and test within reach.
2. **After modifying files**:
   - Run `codegraph sync` so subsequent queries reflect your edits.
   - Run `codegraph affected <changed files>` to pick the exact test targets to run first.
   - Run `codegraph cycles` to ensure no new circular imports were added (baseline currently tracks 2 existing cycles in `compositor/src/fx/` and `compositor/src/text.rs` ↔ `trusted/`).
3. **If `codegraph status` warns about an older index version**:
   - Run `codegraph index` (~3–4s on Aurora) to rebuild `.codegraph/codegraph.db`.
