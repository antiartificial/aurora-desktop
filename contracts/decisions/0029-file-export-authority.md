# 0029. Exporting a file out of a domain, and the authority that makes it possible

- **Status:** accepted (ratified 2026-12-26)
- **Date:** 2026-12-18

## Context

`0020` built drag and drop both ways and then stopped at one case, deliberately and
loudly: a confined app's file drag out does not work. Its reasoning is quoted here
because this record exists to answer it and should not be read as disagreeing with it.

> Mapping an in-domain path back to the host path it was granted from is possible in
> principle (the controller knows both) and is not done; a confined app's file drag
> out therefore does not work, loudly.

The roadmap's "Not being built" list says the same thing in the other direction:
mapping a guest path to a host path "would quietly undo the boundary the rest of the
system maintains; a future export needs an explicit file-authority flow."

This is that flow. It is the keystone for three queued features -- Atlas Stage 12
provenance browsing, query windows, and third-party column providers -- because each
of them wants to hand a path to something outside the sandbox. Deciding it once means
those three inherit one answer; deciding it three times is the contract drift the
`contracts/surface` fixture corpus was built to catch.

Four facts constrain the design, all from built code rather than from plan:

1. **The gesture is attributable.** `0020` hands a guest drag to the host at the
   window edge, when the pointer leaves Aurora's window with the button still down.
   The compositor sees that, not a client. It is the same class of evidence the drop
   direction already treats as authority (`0007`, `0011`).
2. **Nothing in the hand-off may block.** `start_drag` takes the pointer away the
   instant it is called. An approval prompt between the pointer crossing the window
   edge and `start_drag` would drop the drag on the floor. Whatever authority this
   flow needs must already be settled by then, or be settled after the drop.
3. **A path is not the only thing withheld; for most exports there is no path to
   map.** `0020`'s framing assumes the file came in from the host and can be mapped
   back. A file the app *made* -- the normal case, and the one provenance exists for
   -- was never on the host and has no host path. A mapping design answers a minority
   of exports.
4. **Rights exist and are enforced nowhere.** `0018` defines `grant` as "the one that
   makes routing possible" and `Rights.Reduce` as "a derived handle is never stronger
   than its source, and only a holder of `grant` derives at all", exhaustively tested.
   Its own "What follows" records that `capbus.Mint` sends no rights, so every
   controller-minted handle records `none`, and that this "becomes a fail-closed outage
   the moment something does" enforce them.

## Decision

**Export moves content, never a path.** Aurora does not map a guest path to a host
path, in either direction, for any export. The host is offered a path inside a
controller-owned export area that holds a copy; the domain's own path never leaves the
domain. This is chosen over path mapping on fact 3 as much as on the boundary argument:
mapping is both weaker and narrower than staging, so there is no case where mapping is
the better half of a hybrid.

**Export is a verb with effect `external`.** `registry.export@v1`, owned by the
controller. `0009`'s four effect classes are `read | write | destructive | external`,
and export is the canonical `external`: the data leaves the system and no later
revocation reaches it. Saying `read` for it would understate it in every log line and
in every agent policy that consults the class.

**The drag-out gesture is the authority, under the same rule the drop direction uses.**
A single regular file, read only, needs no prompt beyond the drag: the user named the
file by dragging it and the compositor saw them do it. More than one file, a directory,
or any request to export with write authority goes to the compositor-drawn prompt
(`0011`). By fact 2 that prompt cannot run inside the hand-off, so for this record
those cases are **refused loudly**, exactly as `0020` refuses today, and the prompt
timing is an open question rather than a thing half-built.

**Export requires `grant` on the source handle, and this is the first place rights are
enforced.** The domain holds `file:<guest path>` with some rights; `registry.export@v1`
refuses unless those include `grant`, and the staged copy derives through
`Rights.Reduce` to `read` alone. Per `0018`'s item 5 this is not a free check: handles
currently mint with no rights, so the mint must start carrying them in the same change
that adds this refusal -- `read` or `read,write` for a file, plus `grant` only where an
app is meant to be able to export at all. Adding the check first would refuse every
export; adding the rights first would grant silently for a release. They go together.

**The export area is controller-owned**, at `$XDG_RUNTIME_DIR/aurora/exports/<export
id>/<basename>`, created mode 0700 and walked from a pinned root with
`openat(O_NOFOLLOW)` the way the Atlas thumbnail cache already is. The controller
copies the bytes, because it is the party that set up the domain's mounts and can read
them. **The compositor never reads guest file content** -- `0020` keeps Aurora out of
the data path for every other transfer and this does not change it.

**A URI export is not zero-copy and not drag-scoped, and this is its honest cost.**
Every other transfer in `0020` hands the target's pipe to the source and copies
nothing. A `text/uri-list` naming a staged path cannot work that way: the host reads
the file whenever it likes, possibly long after the drag ended. The staged copy
therefore has a bounded lifetime of its own -- removed on `dnd_finished` or `cancelled`
if the host never read it, and otherwise on a TTL -- and the bytes are copied once, at
`send`, not streamed.

**The staged copy must not be recorded as a lease.** `0019`'s rule is that a tier 3
grant must never be recorded as one, because "a log that overstates its own authority
is read as if it did not". An export is strictly weaker than a tier 3 grant: it cannot
be taken back at all once the host has read it. Provenance records it as an export with
its TTL, and `bus inspect` shows it as staged, never leased.

**Export is a provenance event**, in the hash-chained log, naming the app, the verb, the
source object, the derived rights and the export id. Export is where a file's
provenance would otherwise end silently; recording it is most of why the flow is worth
having rather than an obstacle to route around.

## Open questions

- **When the prompt runs for the cases that need one.** Fact 2 rules out the hand-off.
  Two shapes: prompt at `send`, after the drop, so a denial closes the pipe empty and
  looks to the host like a withheld type; or a pre-authorized export right that the
  user grants once per app and the drag then spends. The first keeps one gesture, one
  decision, but prompts after the user believes the drag succeeded. The second is
  closer to how the powerbox already works. Answered by the pass that builds the
  non-trivial cases; until then they refuse.
- **Whether a re-export of a dropped-in file should be recognised as one.** The
  controller does know both paths for that case, and copying a file back out to the
  host next to where it came from is wasteful. Deliberately not optimised here: the
  special case re-introduces the mapping this record removed, and it should only be
  added against a measurement.
- **Haiku apps.** `0020` left their drops as an open question because `B_SIMPLE_DATA`
  carries `refs` the shim must build; the export direction has the mirror problem, a
  `ref` to a guest path that must become a staged one.
- **Who owns `$XDG_RUNTIME_DIR/aurora/`.** This record places the export area there and
  so is the fourth thing to assume that directory's layout; `"bus.sock"` appears at 18
  sites and two naming conventions already coexist. Not decided here, flagged because
  this record adds to the problem rather than solving it.

## Consequences

- A confined app can hand a file to the host, and the host never learns a path inside a
  domain. The failure mode for everything not yet built stays the loud refusal `0020`
  established, not a silent partial export.
- Rights stop being decorative. The fail-closed outage `0018` predicted becomes real on
  the change that adds this check, which is why the mint has to carry rights in the same
  change and why that change wants its own verification pass.
- Provenance survives leaving the system, as a recorded export rather than a gap.
- Three queued features get one answer to "how does a path get out" instead of three.
- Export costs a copy and a bounded-lifetime file on disk, where every other transfer in
  the system costs neither. That is the price of not mapping paths and it is paid per
  export, so a feature that exports in a loop should be reviewed against this record
  before it is built.
- `demos/drag-drop/run.sh` grows a confined-source case, which is currently the thing it
  cannot cover; as with the rest of `0020`, a real host is checked by hand with
  `--manual`.

## Ratification and verification (2026-12-26)

Accepted with `registry.export@v1` (`effect=external`), `O_NOFOLLOW` staging under `$XDG_RUNTIME_DIR/aurora/exports`, `access=staged` handles, `grant` + `Rights.Reduce(Read)` enforcement, non-blocking compositor drag-out wiring, and `provenance.exported` events verified by:

- Controller export staging, rights enforcement, TTL/unread cleanup, and drop wire protocol: `controller/internal/invoke/export_test.go` (`TestExportSingleFileStagesDerivesStagedCapAndLogsProvenance`, `TestExportFromActiveDropCopiesNeverMapsHostPath`, `TestExportRefusesInvalidInputsLoudly`, `TestExportEnforcesGrantRightLocallyAndOnBus`, `TestExportBoundedLifetimeUnreadCleanupAndTTLReaper`, `TestDropServerExportWireProtocolAndFixture`, `TestMintSendsRealRightsOnInvoke`).
- Registry verb boundary: `controller/internal/service/export_test.go` (`TestExportRegistryVerbStagesRecordsProvenanceAndRefusesDomains`).
- End-to-end stack regression: `demos/file-export/run.sh`.
