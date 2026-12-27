# 0030. Recipes: linear, data-only verb chains

- **Status:** accepted
- **Date:** 2026-12-26

## Context

`0002` left two open questions: how the launcher collects many typed parameters without becoming a form (open question 1) and whether chains of verbs are saved as reusable recipes (open question 2). `docs/future-directions.md` §3.4 settles the design direction on Aurora's trust boundary: users should be able to perform an operation, inspect its parameters in the Chronicle, save a repeatable sequence as a durable instrument, expose selected parameters as typed controls, and run it again with or without an agent — without introducing executable scripts or interpreted content.

Aurora's trust story forbids content from becoming executable code. A recipe must therefore be **data only**: an ordered list of manifest verb invocations with typed parameters and explicit bindings, where every step runs through `registry.invoke@v1` with its own domain, grants, approval gate, and Chronicle provenance record.

## Decision

### File format and location

- Recipes are TOML files named `<id>.recipe.toml`.
- Default user storage directory is `$XDG_DATA_HOME/aurora/recipes` (falling back to `~/.local/share/aurora/recipes`), overridable by `--dir` or `AURORA_RECIPE_DIR`.
- `contracts/recipe` owns the parser, validator, effect roll-up, Chronicle synthesizer, and sequential runner.

### Schema (`schema = 1`)

```toml
schema = 1
id = "web-photo"
name = "Resize and export for web"
description = "Downscale an image and write a compressed JPEG."
accepts = ["image/png", "image/jpeg"]

[[param]]
name = "width"
type = "int"
label = "Max width (px)"
description = "Target width in pixels."
default = 1200
min = 64
max = 8192

[[param]]
name = "format"
type = "enum"
label = "Output format"
default = "jpeg"
options = ["jpeg", "webp", "png"]

[[step]]
id = "resize"
app = "org.aurora.lumen"
verb = "resize@v1"
input = "$input"
[step.args]
width = "$param.width"

[[step]]
id = "export"
app = "org.aurora.lumen"
verb = "export@v1"
input = "$prev"
[step.args]
format = "$param.format"
```

#### Header fields

- `schema` (required integer): must be `1`.
- `id` (required string): lowercase identifier matching `^[a-z0-9][a-z0-9._-]{0,63}$` and containing no `..` sequence, so recipe IDs map safely to `<id>.recipe.toml` without path traversal.
- `name` (required string): short human-readable title.
- `description` (optional string): one-line summary.
- `accepts` (optional list of MIME patterns): advisory filter for UI/launcher matching.

#### Typed parameters (`[[param]]`)

Parameters are designed to map 1:1 to `SchemaForm` controls in `aurora::ui` and JSON Schema in MCP tools:

| `type` | Semantics | Constraints |
| --- | --- | --- |
| `string` | Single-line text | — |
| `int` | 64-bit integer | Optional whole-number `min`, `max` (`min <= max`) |
| `float` | 64-bit floating-point number | Optional `min`, `max` (`min <= max`) |
| `bool` | Boolean toggle | — |
| `enum` | Closed choice | Required non-empty unique `options` list |
| `path` | File path (confined by policy / powerbox) | — |

Each `[[param]]` declares `name` (`^[a-zA-Z_][a-zA-Z0-9_-]{0,63}$`, unique), `type`, optional `label`, optional `description`, optional `required` (bool), optional `default` (validated against `type`, `min`/`max`, and `options`).

#### Ordered steps (`[[step]]`)

- At least one `[[step]]` is required. Steps execute strictly sequentially (`0 .. n-1`).
- Each step declares `app` (non-empty app ID), `verb` (versioned verb `name@vN`), optional `id` (unique slug), optional `input`, optional `inputs`, optional `output`, and optional `args` table.
- Allowed reference bindings in `input`, `inputs`, `output`, and `args` string values:
  - `$input`: the primary input file of the recipe run.
  - `$inputs`: the batch input list (allowed in `step.inputs` only).
  - `$prev`: the output file path produced by the immediately preceding step (`i - 1`). Forbidden in step `0`; no forward or arbitrary step indexing is permitted.
  - `$param.<name>`: binds to the validated, typed value of declared parameter `<name>`. Unknown parameter names are rejected at parse/validation time.
- Any other `$`-prefixed token is rejected fail-closed so typos never pass silently as literal strings.
- Unknown TOML keys are rejected at parse time.

### Explicit refusal of Turing-complete control flow

Recipes deliberately **forbid** conditionals (`if`/`else`), loops (`for`/`while`), expressions, string interpolation templates, shell commands, embedded scripts, and `eval`. A recipe is a static, linear pipeline of manifest verbs. Any workflow requiring branching or arbitrary computation belongs in a sandboxed manifest app (with its own image hash and capabilities) or in an interactive user/agent session where each decision is separately audited.

### Deterministic rolled-up effect class

A recipe's effect class is the strictest effect class across all of its steps under the total order from `0009` and `contracts/invoke`:

```
read < write < destructive < external
```

`RollupEffect` resolves every step's `(app, verb)` against the live registry and fails closed if any verb is missing or declares an unrecognised effect class. A recipe never declares its own self-asserted effect class in TOML: authority comes from the installed manifests, not from the recipe file.

### Execution, failure, and partial takeover

- Every step runs through `registry.invoke@v1` with its own isolated domain, grants, approval prompt (when gated), and Chronicle provenance entry.
- On the first error, approval denial, approval timeout, or cancellation, the runner stops immediately and does not start subsequent steps.
- The returned receipt reports per-step outcomes, `completed_steps`, `total_steps`, final `state` (`completed`, `committed_external`, `failed`, `denied`, `cancelled`), and monotonic `committed` scope (`"" < local < external`). Steps `1..k` that already completed remain recorded in the Chronicle, defining "take over partway" precisely.

### Save from Chronicle and Agent Proposal

- **Save from Chronicle** (`aurora recipe save <id> --from-log ...` / `SaveFromProvenance`): extracts a verified invocation sequence from the Chronicle, replaces intermediate file hand-offs with `$prev`, replaces initial input(s) with `$input`/`$inputs`, strips personal output paths, and promotes observed verb arguments into typed `[[param]]` entries with observed defaults.
- **Agent Gateway tools** (`aurora.recipe.list_v1`, `aurora.recipe.propose_v1`, `aurora.recipe.run_v1`):
  - `aurora.recipe.propose_v1` parses, validates, resolves rolled-up effect against the registry, checks policy, and returns canonical TOML + step preview with `state: "proposed"` without executing anything.
  - `aurora.recipe.run_v1` enforces policy on every step, confines all input/output/`path`-param paths under `policy.Roots`, enforces rolled-up effect class and approval-watching rules, and executes each step through the controller.

## Open questions

- **Launcher `SchemaForm` visual layout.** How `aurora::ui` lays out grouped parameters and live previews for recipes with many `[[param]]` entries. Deferred to the UI form pass.
- **Sharing and signing recipes.** Whether imported third-party `.recipe.toml` files carry an optional signature or trust banner before first run. Because recipes contain no executable code and every step still runs under manifest capabilities and approval prompts, unsigned recipes are already bounded by the existing capability model.

## Consequences

- Closes `0002` open question 2 (reusable verb chains) and specifies the typed parameter schema needed for `0002` open question 1 (`SchemaForm`).
- Agents can hand a user a durable, inspectable `.recipe.toml` via `aurora.recipe.propose_v1` instead of a one-off transcript.
- Recipes cannot escalate privilege: removing or narrowing a capability handle or app manifest immediately updates `RollupEffect` and policy enforcement for every recipe referencing that verb.
- Workflows that require conditional branching cannot be expressed as a recipe and must remain explicit multi-step invocations or manifest apps.
