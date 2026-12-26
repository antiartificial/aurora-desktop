# Aurora — Agent Working Guide

Aurora is a polyglot research desktop OS prototype: **16 Go modules** (`go.work`), a **Rust** Wayland compositor (`compositor/`), and **C/C++** kits (`kits/` — BeOS/Haiku compat, renderer, terminal, `aurora::ui`, Atlas).

## Navigation: Use CodeGraph First

This repo maintains a live CodeGraph index in `.codegraph/` (620+ files across Go, Rust, C++, C, Python). Before grepping or reading large files:

- Prefer CodeGraph MCP tools (`codegraph_explore`, `codegraph_node`, `codegraph_impact`, `codegraph_affected`, `codegraph_cycles`) when connected, or run the `codegraph` CLI directly:
  - `codegraph explore "<area or question>"` — locate symbols, source snippets, and call graphs in one call
  - `codegraph impact <symbol>` — check blast radius before changing shared types or contracts
  - `codegraph affected <files...>` — find impacted tests
  - `codegraph cycles` — verify no new circular imports were introduced
  - `codegraph sync` — refresh the index after substantial edits

See `.agents/skills/aurora-codegraph/SKILL.md` for detailed workflows.

## Architectural & Repo Invariants

1. **Acyclic, honest Go modules (`make standalone`)**: `go.work` hides missing `require`/`replace` entries. Always keep `make standalone` (`GOWORK=off go build ./...` for all 16 modules) green. Contracts are leaves; `bus` sits above them; `gateway` does not depend on `shell`.
2. **Decision records are the trust-boundary spec**: Check `contracts/decisions/0001`–`0029` before changing grants, manifests, domain isolation, trusted overlays, window bus peers (`0028`), or file export (`0029`).
3. **Never commit compiled binaries or review captures**: Build outputs belong in `build/bin/`, `target/`, `kits/build/`, or temp directories—never tracked in `adapter/`, `apps/`, or `harness/*-out/`.
4. **Respect `compositor/rustfmt.toml`**: Do not run blind `cargo fmt` across untouched compositor files.
5. **Clean-checkout integrity**: Any file referenced by `kits/ui/CMakeLists.txt` or `#include`d by committed sources must be tracked in git before committing.
6. **Honest status language (see `ROADMAP.md`)**: Distinguish **implemented** (code present), **validated** (build/automated test passed), **captured** (scripted UI recording), and **accepted** (interactive live desktop review).

## Verification

Load `.agents/skills/aurora-verify/SKILL.md` for the full verification matrix:

- Go module boundaries: `make standalone`
- Go unit tests: run per module from `go.work` (note: `adapter/linux`, `bus/server`, and `controller/internal/service` contain userns/cgroup tests that require host namespaces/writable cgroups outside a nested sandbox)
- Compositor: `cd compositor && cargo test --release`
- C++ kits / Atlas / terminal: `cmake -S kits -B kits/build && cmake --build kits/build -j$(nproc) && ctest --test-dir kits/build --output-on-failure` (check `kits/haiku-src.lock` if `haiku_app_real` fails due to `HAIKU_SRC` commit drift)
- Full stack demos: `make demos` (host session with `bwrap`, cgroup v2, `/etc/subuid`)
