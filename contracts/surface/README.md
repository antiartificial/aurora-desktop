# The surface contract

`contracts/surface` is the wire form of a window's presentation: **what it offers, what it is
allowed to do, and what it did**. It exists as its own Go module because three sides must agree on
it and none of them may depend on another's code:

| Side | Uses it for |
|---|---|
| `kits/ui/surface.{h,cpp}` (C++) | emits a descriptor from a `Desc` tree |
| `controller/internal/service` (Go) | relays `registry.describe@v1`, gates `ui.act@v1`, mints `Receipt`s |
| `compositor/src/shell/header.rs` (Rust) | draws the header band |

## Shape

```
Descriptor { app, title, actions[Action], grants[], shell_chrome? }
Action     { id, label, effect, grants[] }
Receipt    { action, artifact, effect, detail }
effect     = "read" | "write" | "nominal"
```

`grants` are **declared, never inferred**. A descriptor is a claim about access; a receipt is the
evidence of what happened.

## Two rules that make it usable

1. **Canonical encoding.** `Marshal` sorts actions by id and every grants list, so the same tree
   produces the same bytes. That is what makes a golden diff meaningful and what lets the C++ and
   Go encoders be compared with `cmp` — they are byte-identical for the same surface, and that is
   tested rather than assumed.
2. **Validate is part of parsing.** `Unmarshal` validates; there is no path that reads a descriptor
   without checking it. An unknown `effect` is an unpoliced action, so it is refused rather than
   defaulted to `nominal`.

## How an app names an action

A node named `act:<verb>`, `act:<verb>=<label>`, or either plus `#<effect>` (e.g.
`act:save#write`) is an action. The verb becomes the action id, the label defaults to the verb, and
the effect defaults to `nominal`. `SurfaceOf` in `kits/ui/surface.cpp` is the single parser; the
older `Describe` delegates to it, so the two cannot disagree about the same node.

Navigation and view preferences are deliberately **not** actions: `Back`, `Forward`, sorting or
hiding files change what you are looking at, not what the app does to anything.

## How it travels

`registry.describe@v1` carries a manifest-derived descriptor for an app that has verbs. That covers
manifest apps and nothing else -- an app with no manifest has no verbs to describe.

So an app can also publish its own:

| Verb | Payload | Reply |
|---|---|---|
| `surface.publish@v1` | `{"surface": <Descriptor>}` | `{"ok": true}` |
| `surface.list@v1` | `{}` | `{"surfaces": [<Descriptor>, ...]}` |
| `surface.withdraw@v1` | `{"app": "<id>"}` | `{"ok": true, "withdrawn": <bool>}` |

The compositor's relay asks `apps@v1` + `describe@v1` for manifest apps and `surface.list@v1` for
published ones, merging the two: a publication wins on the same app id, because it is the app's own
claim about itself while `describe` is the manifest's.

A publication lasts as long as the bus session that made it: the controller records the daemon
connections that carried the caller's identity at publish time and drops the descriptor when none of
them is connected any more, so an app that quits cannot leave a surface for the next process to
inherit. `surface.withdraw@v1` is the same end, taken early and on purpose, behind the same caller
rule as publish. The rule and what it does not cover are decision 0027.

## Where it is enforced

- `registry.describe@v1` and `ui.act@v1` share one caller gate (`surfaceCaller`): the app's own
  domain, or the session. A domain cannot describe another domain's surface.
- `ui.act@v1` runs an action only when the app's manifest declares every grant the action needs;
  refusals never reach the domain, and successes carry a receipt.

## Known limits

`docs/surface-seam.md` is the fuller account; these are the ones a reader of this file needs.

- **A published-only action needs a live publisher service.** The controller routes `ui.act@v1` to
  the exact `surface.<publisher>` service under the window identity. Atlas now registers that service
  and handles its five published actions on the UI loop. The gateway exposes them only when the
  operator profile allows the app/effect and supplies a path inside its roots; Atlas matches that
  path to the current selection or directory. End-to-end routing still needs live acceptance.
- **`shell_chrome` is parsed everywhere and honoured nowhere.** Gating the band on it is wrong until
  the action-authority question above is settled, because the band also carries grants.
- The relay polls every 2 s rather than subscribing: the bus session wire is request/reply.
- A header binds to the first window of an app, on one output.
- Publications live in the controller's memory, so a controller restart forgets them. An app that
  quits no longer leaves a stale descriptor behind (decision 0027); one whose identity is shared by
  another live process of the same name is kept while that process is connected.
