#!/usr/bin/env bash
# Single-file read-only export out of a confined domain (ADR 0029 + ADR 0018).
#
# Proves end-to-end against real Aurora binaries:
#   1. Bus `staged` access tier: deriving `read` with `access=staged` from a `grant`-carrying
#      handle reports `access=staged` (never `lease`) in `bus inspect`, refuses `bus.lease@v1`,
#      and refuses derivation when the source handle lacks `grant`.
#   2. Single-file read-only export (`registry.export@v1` / DropServer `op: "export"`):
#      stages a copy into `$XDG_RUNTIME_DIR/aurora/exports/<export-id>/<basename>` (dir 0700,
#      file 0400), never exposes the domain path, records a non-ephemeral `provenance.exported`
#      event with `effect=external` and `derived_rights=read`, and shows `access=staged` in
#      `bus inspect`.
#   3. Loud refusals: multi-file export, directory export, write-mode export, and missing-grant
#      export are all refused without staging any bytes.
#   4. Bounded cleanup: `op: "export_done"` (`unread_only=true`) removes an unread staged copy
#      immediately and revokes its staged bus handle.
#
# Exits 0 only if every check passed. Exits 2 if required tooling/binaries are missing.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)

PASS=0; FAIL=0; SKIP=0; STEPS=0
step() { STEPS=$((STEPS+1)); printf '\n== Step %s: %s\n   proving: %s\n' "$STEPS" "$1" "$2"; }
ok()   { PASS=$((PASS+1)); printf '   ok: %s\n' "$*"; }
bad()  { FAIL=$((FAIL+1)); printf '   FAIL: %s\n' "$*" >&2; }
skip() { SKIP=$((SKIP+1)); printf '   SKIPPED: %s\n' "$*"; }
check(){ local m=$1; shift; if "$@"; then ok "$m"; else bad "$m"; fi; }
unproven() { printf '\nUNPROVEN: %s\n   Exiting 2 (unproven, never a pass).\n' "$*" >&2; exit 2; }

command -v go >/dev/null || unproven "go is not installed"
command -v python3 >/dev/null || unproven "python3 is not installed"

RUN=$(mktemp -d /tmp/auexp-XXXXXX) || unproven "cannot create temp run dir"
RT=$RUN/rt; LOGDIR=$RUN/buslog; BIN=$RUN/bin
mkdir -p "$RT" "$LOGDIR" "$BIN"
chmod 700 "$RT"
export XDG_RUNTIME_DIR="$RT"
BUS_SOCK="$RT/aurora/bus.sock"
export AURORA_BUS_SOCK="$BUS_SOCK"

PIDS=()
cleanup() {
  for p in "${PIDS[@]:-}"; do
    [ -n "$p" ] && kill "$p" 2>/dev/null || true
  done
  wait 2>/dev/null || true
  if [ "$FAIL" = 0 ]; then
    rm -rf "$RUN"
  fi
}
trap cleanup EXIT

waitf() {
  local n=$1; shift
  for _ in $(seq 100); do
    "$@" 2>/dev/null && return 0
    sleep 0.05
  done
  printf '   (timed out waiting for %s)\n' "$n" >&2
  return 1
}

step "build busd, bus, and controllerd binaries" "testing real compiled binaries from this tree"
(cd "$ROOT/bus" && GOWORK=off go build -o "$BIN/busd" ./cmd/busd && GOWORK=off go build -o "$BIN/bus" ./cmd/bus) \
  || unproven "failed to build busd/bus"
(cd "$ROOT/controller" && GOWORK=off go build -o "$BIN/controllerd" ./cmd/controllerd) \
  || unproven "failed to build controllerd"
ok "built busd, bus, and controllerd into $BIN"

step "start busd and verify staged access tier and missing-grant refusal" \
  "bus inspect shows access=staged (never lease), bus.lease@v1 refuses staged handles, and handles without grant cannot derive"
"$BIN/busd" --socket "$BUS_SOCK" --data-dir "$LOGDIR" >"$RUN/busd.log" 2>&1 &
PIDS+=($!)
waitf "busd socket" test -S "$BUS_SOCK"

# Mint a root file handle with read,write,grant, derive read+staged, and mint a no-grant handle.
MINT_OK=$("$BIN/bus" send --socket "$BUS_SOCK" bus bus.mint@v1 '{"resource":"file:/domain/data/demo.txt","rights":"read,write,grant","access":"mounted"}') \
  || unproven "bus.mint@v1 failed"
ROOT_TOK=$(python3 -I -c 'import json,sys; print(json.loads(sys.argv[1])["handle"])' "$MINT_OK")

DERIVE_OK=$("$BIN/bus" send --socket "$BUS_SOCK" bus bus.derive@v1 "{\"handle\":\"$ROOT_TOK\",\"rights\":\"read\",\"access\":\"staged\"}") \
  || bad "bus.derive@v1 staged failed"
STAGED_ID=$(python3 -I -c 'import json,sys; print(json.loads(sys.argv[1])["id"])' "$DERIVE_OK")
check "derived staged handle has rights=read and access=staged" python3 -I -c '
import json,sys
d=json.loads(sys.argv[1])
sys.exit(0 if d.get("rights")=="read" and d.get("access")=="staged" and not d.get("lease") else 1)
' "$DERIVE_OK"

INSPECT_OUT=$("$BIN/bus" inspect --socket "$BUS_SOCK")
printf '   bus inspect (staged handle):\n'
printf '%s\n' "$INSPECT_OUT" | grep "$STAGED_ID" | sed 's/^/     /'
check "bus inspect renders access=staged" bash -c "printf '%s\n' \"\$1\" | grep -q '$STAGED_ID.*access=staged '" _ "$INSPECT_OUT"
check "bus inspect never renders staged as a lease" bash -c "! printf '%s\n' \"\$1\" | grep -q '$STAGED_ID.*lease'" _ "$INSPECT_OUT"

# bus.lease@v1 must refuse a staged handle (even one minted with grant).
MINT_STAGED_GRANT=$("$BIN/bus" send --socket "$BUS_SOCK" bus bus.mint@v1 '{"resource":"file:/domain/data/demo.txt","rights":"read,grant","access":"staged"}')
STAGED_GRANT_TOK=$(python3 -I -c 'import json,sys; print(json.loads(sys.argv[1])["handle"])' "$MINT_STAGED_GRANT")
if "$BIN/bus" send --socket "$BUS_SOCK" bus bus.lease@v1 "{\"handle\":\"$STAGED_GRANT_TOK\",\"rights\":\"read\"}" >"$RUN/lease.err" 2>&1; then
  bad "bus.lease@v1 accepted a staged handle"
else
  check "bus.lease@v1 refuses staged handles (lease_not_enforceable)" grep -q "lease_not_enforceable" "$RUN/lease.err"
fi

# Missing grant right must refuse derivation.
MINT_NOGRANT=$("$BIN/bus" send --socket "$BUS_SOCK" bus bus.mint@v1 '{"resource":"file:/domain/data/nogrant.txt","rights":"read,write","access":"mounted"}')
NOGRANT_TOK=$(python3 -I -c 'import json,sys; print(json.loads(sys.argv[1])["handle"])' "$MINT_NOGRANT")
if "$BIN/bus" send --socket "$BUS_SOCK" bus bus.derive@v1 "{\"handle\":\"$NOGRANT_TOK\",\"rights\":\"read\",\"access\":\"staged\"}" >"$RUN/nogrant.err" 2>&1; then
  bad "bus.derive@v1 succeeded without grant right"
else
  check "bus.derive@v1 refuses handle lacking grant right (cap_no_grant)" grep -q "cap_no_grant" "$RUN/nogrant.err"
fi
"$BIN/bus" send --socket "$BUS_SOCK" bus bus.revoke@v1 "{\"id\":\"$STAGED_ID\"}" >/dev/null || true

step "verify controller single-file staging, provenance.exported, refusals, and cleanup" \
  "registry.export@v1 and DropServer op=export/export_done enforce ADR 0029 end to end"
(cd "$ROOT/controller" && GOWORK=off go test -v \
  -run 'TestExportSingleFileStagesDerivesStagedCapAndLogsProvenance|TestExportFromActiveDropCopiesNeverMapsHostPath|TestExportRefusesInvalidInputsLoudly|TestExportEnforcesGrantRightLocallyAndOnBus|TestExportBoundedLifetimeUnreadCleanupAndTTLReaper|TestDropServerExportWireProtocolAndFixture' \
  ./internal/invoke >"$RUN/invoke-export.log" 2>&1)
check "controller invoke export suite passed (staging, cap derivation, provenance, refusals, TTL/unread cleanup)" test $? -eq 0
(cd "$ROOT/controller" && GOWORK=off go test -v -run 'TestExportRegistryVerbStagesRecordsProvenanceAndRefusesDomains' ./internal/service >"$RUN/service-export.log" 2>&1)
check "controller service registry.export@v1 suite passed (bus verb, access=staged, provenance.exported, domain refusal)" test $? -eq 0

step "verify compositor single-file drag-out policy and wire contract" \
  "compositor policy::for_host_export, grant::parse_export_reply, and 16 KiB URI-list parser match controller/testdata/export-wire.json"
if command -v cargo >/dev/null && [ -d "$ROOT/compositor" ]; then
  (cd "$ROOT/compositor" && cargo test --release --bin aurora-compositor -- dnd:: >"$RUN/comp-dnd.log" 2>&1)
  check "compositor dnd unit tests passed (including export wire fixture and staged-path prefix checks)" test $? -eq 0
else
  skip "cargo not available for compositor dnd unit check"
fi

printf '\n===============================================================\n'
printf 'passed %s, failed %s, skipped %s, over %s steps\n' "$PASS" "$FAIL" "$SKIP" "$STEPS"
if [ "$FAIL" != 0 ]; then
  printf 'logs kept in: %s\nFAILED\n' "$RUN" >&2
  exit 1
fi
if [ "$PASS" = 0 ]; then
  printf 'nothing was proven\n' >&2
  exit 2
fi
printf 'PASSED\n'
exit 0
