# The surface corpus

`cases.json` is the shared truth about the presentation contract. Three
validators must agree on it, and each keeps its own implementation:

| side | validator | reader |
|---|---|---|
| Go (controller) | `Descriptor.Validate` / `Marshal` / `Unmarshal` — `contracts/surface/surface.go` | `contracts/surface/surface_test.go` |
| C++ (toolkit) | `SurfaceOk` / `SurfaceJson` — `kits/ui/surface.cpp` | `kits/ui/tests/test_surface.cpp` |
| Rust (compositor) | `Descriptor::validated` / `load` / `from_value` — `compositor/src/shell/header.rs` | the `mod tests` block in that file |

The validators are deliberately NOT consolidated and NOT generated from a
schema. The compositor must not trust the controller's validation: a descriptor
reaching the shell is whatever some app published, and a single shared
implementation would mean one bug let an unpoliced action through all three
sides at once. Three readers of one corpus is the point — drift shows up as a
test failure instead of as a header nobody can click.

## Why one file

One `cases.json` rather than a file per case plus a manifest. The cheapest
reader wins: the C++ suite links no JSON library and hand-writes a parser for
exactly the contract's shape, so a directory listing and a second level of
indirection would be more test-only machinery than the corpus is worth. One
open, one parse, one loop, in all three languages.

The shape stays inside what that hand-written parser accepts: objects, arrays,
strings and booleans. No numbers and no `null` anywhere in this file.

## The shape

```jsonc
{
  "cases": [
    {
      "name":  "per-action-grants-sort",       // unique; names the rule, not the data
      "note":  "why this case exists",         // the reason, for whoever reads a failure
      "accept": true,
      "descriptor": { ... },                   // app, title, actions[], grants?, shell_chrome?

      // accept cases only:
      "canonical": "{\"app\":...}",            // the exact canonical bytes
      "expect_actions": [                      // the descriptor AFTER canonicalisation
        { "id": "rename", "grants": ["fs:read", "fs:write"] }
      ],
      "expect_grants": ["fs:read"],

      // reject cases only:
      "error_contains": "names a capability class"
    }
  ]
}
```

`expect_actions` and `expect_grants` are omitted when empty; a reader defaults
them to the empty list.

`canonical` is checked by the two sides that have a canonical encoder (Go's
`Marshal`, C++'s `SurfaceJson`). The compositor only ever decodes, so Rust
checks `expect_actions` / `expect_grants` instead: the ordering facts are the
part all three must agree on, and they are what `canonical` encodes.

`error_contains` is a substring, not the whole message. The three sides word
their refusals slightly differently where the value they are refusing sits in a
different place in the sentence; what must agree is that each refuses, and that
the refusal names the mistake.

Every `descriptor` states `app`, `title` and `actions` explicitly, and every
action states `id`, `label` and `effect`. The contract's own `omitempty`
behaviour is covered by the `canonical` field rather than by leaving keys out of
the input, because Rust's `Descriptor` has no serde default for `actions` — by
design, since `Marshal` guarantees `[]` is always written (`surface.go:94`).

`publisher` is not in the corpus. It is controller-added relay metadata rather
than part of what the three sides validate, and the toolkit does not model it at
all; the compositor's own tests cover it.

## Adding a case

Add it to `cases.json` by hand and run all three suites. A case needs a `note`
that says what would break without it. `canonical` must be the contract's
`Marshal` output byte for byte — if you are unsure, add the case with
`"canonical": ""` and run the Go suite, which fails with the bytes it produced.
