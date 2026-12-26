---
name: aurora-verify
description: >-
  Run Aurora's polyglot verification matrix (Go standalone & module tests, Rust
  compositor tests, C++ kits/Atlas/terminal CTest, Haiku pin check, clean-checkout
  verification, and CodeGraph checks). Use before claiming any Aurora change works
  or is ready to commit.
---

# Aurora Verification Playbook

Run only the layers affected by your change for inner-loop iteration, and run the full applicable matrix before concluding or committing.

## 1. Go Module Honesty & Tests (16 modules)

```bash
# Proves every go.mod is honest and the module graph is acyclic
make standalone

# Run Go tests across all modules in go.work
for m in $(go work edit -json | grep DiskPath | cut -d'"' -f4); do
  echo "== go test $m"
  (cd "$m" && go test -timeout 30s ./...) || exit 1
done
```

**Sandbox note:** Inside a nested container without userns creation or writable `/sys/fs/cgroup`, these three packages fail on OS-level isolation primitives (not code regressions):
- `adapter/linux/internal/dom` (`usernsGate.mapChild`)
- `bus/server` (`TestAncestryOrphanInsideSandboxStillDescends`)
- `controller/internal/service` (`TestALaunchedWindowPublishesItsOwnSurfaceAndNothingElse`)

Run them on the host (or filter non-sandbox tests) to distinguish real failures (e.g., panics, policy errors) from sandbox limits.

## 2. Rust Compositor Tests

```bash
cd compositor && cargo test --release
```

- Fast unit-only loop: `cd compositor && cargo test --release --bin aurora-compositor`
- Integration suites live in `compositor/tests/` (e.g., `budget`, `chrome`, etc.).

## 3. C++ Kits, `aurora::ui`, Atlas, and Terminal

```bash
cmake -S kits -B kits/build
cmake --build kits/build -j"$(nproc)"
ctest --test-dir kits/build --output-on-failure
```

**Haiku source pin check:** If CMake warns that `HAIKU_SRC` (e.g., `../Vitruvian`) does not match `kits/haiku-src.lock`, `haiku_app_real` may fail to compile. Either check out the pinned commit in `HAIKU_SRC` or verify Aurora's own targets directly:

```bash
cmake --build kits/build --target atlas test_atlas_columns test_atlas_frame \
  test_atlas_surface test_folder_state test_trash_dirs test_media_cache \
  test_preview_provider test_sidebar test_slider test_launcher_model \
  test_chooser_model test_terminal_pty -j"$(nproc)"
ctest --test-dir kits/build -E 'haiku|compat|bus|demo|two_process' --output-on-failure
```

## 4. Clean-Checkout & CodeGraph Gates

Before finalizing a commit that adds files or edits CMake/Go/Cargo manifests:

```bash
# Confirm CodeGraph index is current and no new import cycles appeared
codegraph sync && codegraph status --strict
codegraph cycles

# Prove HEAD configures and builds without untracked local files
TMPWT=$(mktemp -d /tmp/aurora-clean-check.XXXXXX)
git worktree add --detach "$TMPWT" HEAD
make -C "$TMPWT" standalone
cmake -S "$TMPWT/kits" -B "$TMPWT/kits/build"
git worktree remove --force "$TMPWT"
```

## 5. Reporting Discipline

Match `ROADMAP.md` terminology:
- Report exact command outcomes (passed/failed counts, skipped due to sandbox/pin).
- Never label an automated test or scripted capture as **accepted** live desktop UX.
