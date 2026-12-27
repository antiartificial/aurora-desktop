#!/usr/bin/env bash
# Phase 10 Snapshot Transactions, Attested Agent Domains, and Taint v0 + Explicit Declassification (ADR 0031).
#
# Proves end-to-end against real compiled Aurora binaries (busd, bus, controllerd, domain):
#   (a) Non-btrfs loud refusal: `registry.tx.begin@v1` against live controllerd on a non-btrfs
#       path refuses loudly with `snapshot_unsupported` (no silent overlay fallback).
#   (b) Snapshot diff/commit/discard lifecycle: added/modified/deleted entries with SHA-256 digests,
#       sizes, and provenance metadata; atomic commit + `tx.committed`; clean discard + `tx.discarded`.
#   (c) Union taint propagation + `external` refusal + explicit declassification + chronicle event:
#       sound union propagation across single & batch inputs, fail-closed `taint_requires_declassification`
#       on `external` verbs and `registry.export@v1`, session-only `registry.declassify@v1` emitting
#       non-ephemeral `provenance.declassified`, and unblocking the external verb afterwards.
#   (d) Attested agent domain spawn/mint/list/revoke: live `registry.agent.spawn@v1` against
#       controllerd mints least-privilege `file:`, `service:`, and `ui:read:` handles with zero
#       inherited grants, appears in `bus inspect` and `registry.agent.list@v1`, and `registry.agent.stop@v1`
#       revokes every minted handle and emits `agent.domain.stopped`.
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

RUN=$(mktemp -d /tmp/autx-XXXXXX) || unproven "cannot create temp run dir"
RT=$RUN/rt; LOGDIR=$RUN/buslog; BIN=$RUN/bin; DOMDIR=$RUN/domains
mkdir -p "$RT" "$LOGDIR" "$BIN" "$DOMDIR"
chmod 700 "$RT" "$DOMDIR"
export XDG_RUNTIME_DIR="$RT"
export AURORA_DOMAINS_DIR="$DOMDIR"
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
    "$@" >/dev/null 2>&1 && return 0
    sleep 0.05
  done
  printf '   (timed out waiting for %s)\n' "$n" >&2
  return 1
}

step "build busd, bus, controllerd, and domain binaries" "testing real compiled binaries from this tree"
(cd "$ROOT/bus" && GOWORK=off go build -o "$BIN/busd" ./cmd/busd && GOWORK=off go build -o "$BIN/bus" ./cmd/bus) \
  || unproven "failed to build busd/bus"
(cd "$ROOT/adapter/linux" && GOWORK=off go build -o "$BIN/domain" ./cmd/domain) \
  || unproven "failed to build adapter/linux domain"
(cd "$ROOT/controller" && GOWORK=off go build -o "$BIN/controllerd" ./cmd/controllerd) \
  || unproven "failed to build controllerd"
ok "built busd, bus, controllerd, and domain into $BIN"

step "start busd and controllerd and verify non-btrfs loud refusal (a)" \
  "registry.tx.begin@v1 on non-btrfs tmpfs refuses loudly with snapshot_unsupported (no silent overlay fallback)"
"$BIN/busd" --socket "$BUS_SOCK" --data-dir "$LOGDIR" >"$RUN/busd.log" 2>&1 &
PIDS+=($!)
waitf "busd socket" test -S "$BUS_SOCK" || unproven "busd did not start"

"$BIN/controllerd" --socket "$BUS_SOCK" --apps "$ROOT/controller/testdata/apps" \
  --domain-bin "$BIN/domain" --no-compositor-approval --drop-socket none --auto-approve \
  >"$RUN/controllerd.log" 2>&1 &
PIDS+=($!)
waitf "registry service" "$BIN/bus" send --socket "$BUS_SOCK" registry registry.apps@v1 '{}' \
  || unproven "controllerd did not register registry service"

NON_BTRFS_DIR="$RUN/non-btrfs-work"
mkdir -p "$NON_BTRFS_DIR"
FS_TYPE=$(stat -f -c '%T' "$NON_BTRFS_DIR" 2>/dev/null || echo "unknown")
if [ "$FS_TYPE" = "btrfs" ]; then
  skip "$NON_BTRFS_DIR is on btrfs; non-btrfs refusal verified by unit tests"
else
  if "$BIN/bus" send --socket "$BUS_SOCK" registry registry.tx.begin@v1 "{\"base_dir\":\"$NON_BTRFS_DIR\"}" >"$RUN/tx-refuse.out" 2>&1; then
    bad "registry.tx.begin@v1 unexpectedly succeeded on $FS_TYPE ($NON_BTRFS_DIR)"
  else
    check "registry.tx.begin@v1 loudly refused non-btrfs ($FS_TYPE) with snapshot_unsupported" \
      grep -q "snapshot_unsupported" "$RUN/tx-refuse.out"
  fi
fi

step "verify attested agent domain spawn, least-privilege cap minting, list, and stop/revoke (d)" \
  "live registry.agent.spawn@v1 mints file:/service:/ui:read: handles with zero inherited grants and stop revokes them all"
AGENT_ROOT="$RUN/agent-photos"
mkdir -p "$AGENT_ROOT"
SPAWN_JSON=$("$BIN/bus" send --socket "$BUS_SOCK" registry registry.agent.spawn@v1 \
  "{\"slug\":\"photo-bot\",\"roots\":[{\"path\":\"$AGENT_ROOT\",\"mode\":\"rw\"}],\"verbs\":[\"org.aurora.demo/copy@v1\"],\"ui_services\":[\"ui.atlas\"],\"ttl_seconds\":300}") \
  || bad "registry.agent.spawn@v1 failed"

AGENT_DOM=$(python3 -I -c 'import json,sys; d=json.loads(sys.argv[1]); print(d.get("domain",""))' "$SPAWN_JSON")
check "spawned agent domain has bounded agent-photo-bot name and 3 least-privilege handles" python3 -I -c '
import json,sys
d=json.loads(sys.argv[1])
dom=d.get("domain","")
ident=d.get("identity","")
hs=d.get("handles",[])
res={h["resource"]: h["rights"] for h in hs}
want={
    "file:"+sys.argv[2]: "read,write",
    "service:org.aurora.demo/copy@v1": "use",
    "ui:read:ui.atlas": "use",
}
ok = (d.get("ok") is True and dom.startswith("agent-") and len(dom)<=32
      and ident.startswith("domain:agent-") and res == want
      and all(h.get("id") for h in hs))
sys.exit(0 if ok else 1)
' "$SPAWN_JSON" "$AGENT_ROOT"

LIST_JSON=$("$BIN/bus" send --socket "$BUS_SOCK" registry registry.agent.list@v1 '{}')
check "registry.agent.list@v1 reports active spawned agent domain" python3 -I -c '
import json,sys
d=json.loads(sys.argv[1])
doms=[x["domain"] for x in d.get("domains",[])]
sys.exit(0 if sys.argv[2] in doms else 1)
' "$LIST_JSON" "$AGENT_DOM"

INSPECT_BEFORE=$("$BIN/bus" send --socket "$BUS_SOCK" bus bus.inspect@v1 '{}')
check "bus.inspect@v1 shows all 3 agent handles live before stop" python3 -I -c '
import json,sys
spawned=json.loads(sys.argv[1])
inspected=json.loads(sys.argv[2])
live={h["id"] for h in inspected.get("handles",[])}
want={h["id"] for h in spawned.get("handles",[])}
sys.exit(0 if want and want.issubset(live) else 1)
' "$SPAWN_JSON" "$INSPECT_BEFORE"

STOP_JSON=$("$BIN/bus" send --socket "$BUS_SOCK" registry registry.agent.stop@v1 "{\"domain\":\"$AGENT_DOM\"}")
check "registry.agent.stop@v1 revokes all 3 minted handles" python3 -I -c '
import json,sys
d=json.loads(sys.argv[1])
sys.exit(0 if d.get("ok") is True and len(d.get("revoked_caps",[])) == 3 else 1)
' "$STOP_JSON"

INSPECT_AFTER=$("$BIN/bus" send --socket "$BUS_SOCK" bus bus.inspect@v1 '{}')
check "bus.inspect@v1 confirms all 3 agent handles are revoked (no longer live)" python3 -I -c '
import json,sys
spawned=json.loads(sys.argv[1])
inspected=json.loads(sys.argv[2])
live={h["id"] for h in inspected.get("handles",[])}
want={h["id"] for h in spawned.get("handles",[])}
sys.exit(0 if want and want.isdisjoint(live) else 1)
' "$SPAWN_JSON" "$INSPECT_AFTER"

step "verify explicit declassification chronicle event over live bus (c - live bus)" \
  "registry.declassify@v1 emits non-ephemeral provenance.declassified into bus log"
TAINT_FILE="$RUN/live-tainted.txt"
printf 'sensitive payload\n' > "$TAINT_FILE"
DEC_JSON=$("$BIN/bus" send --socket "$BUS_SOCK" registry registry.declassify@v1 \
  "{\"path\":\"$TAINT_FILE\",\"labels\":[\"untrusted:web\",\"pii:email\"],\"reason\":\"demo operator review\"}")
check "registry.declassify@v1 returns caller, sorted labels, and reason" python3 -I -c '
import json,sys
d=json.loads(sys.argv[1])
sys.exit(0 if d.get("ok") is True and d.get("labels")==["pii:email","untrusted:web"] and d.get("reason")=="demo operator review" and d.get("caller","").startswith("uid") else 1)
' "$DEC_JSON"

BUS_LOG=$("$BIN/bus" send --socket "$BUS_SOCK" bus bus.log@v1 '{"topic":"provenance.declassified","since":"2m","limit":10}')
check "bus.log@v1 recorded non-ephemeral provenance.declassified event" python3 -I -c '
import json,sys
raw=json.loads(sys.argv[1])
msgs=raw if isinstance(raw, list) else raw.get("messages", [])
found=any("demo operator review" in json.dumps(m) and "untrusted:web" in json.dumps(m) for m in msgs)
sys.exit(0 if found else 1)
' "$BUS_LOG"

step "verify snapshot diff/commit/discard lifecycle and full union taint propagation + external barrier (b & c)" \
  "controller domain, prov, invoke, and service integration suites prove commit/discard/diff, union taint, external refusal, and declassification"
(cd "$ROOT/controller" && GOWORK=off go test -v -count=1 \
  -run 'TestBtrfsSnapshotter|TestFakeSnapshotter' ./internal/domain >"$RUN/domain-tx.log" 2>&1)
check "domain snapshotter suite passed (non-btrfs refusal, diff digests/provenance, commit, discard)" test $? -eq 0

(cd "$ROOT/controller" && GOWORK=off go test -v -count=1 \
  -run 'TestTaint|TestValidateTaint' ./internal/prov >"$RUN/prov-taint.log" 2>&1)
check "prov taint v0 suite passed (TaintUnion, TaintSubtract, validation, xattr round-trip)" test $? -eq 0

(cd "$ROOT/controller" && GOWORK=off go test -v -count=1 \
  -run 'TestTx|TestAgentDomain|TestTaint|TestDeclassify' ./internal/invoke >"$RUN/invoke-m9.log" 2>&1)
check "invoke M9 suite passed (TxManager, agent domains, union taint propagation, external & export barriers, declassify)" test $? -eq 0

(cd "$ROOT/controller" && GOWORK=off go test -v -count=1 \
  -run 'TestTx|TestAgentDomain|TestTaint' ./internal/service >"$RUN/service-m9.log" 2>&1)
check "service M9 bus suite passed (session-only gates, tx.commit/discard, agent.spawn/stop, declassify + external unblock)" test $? -eq 0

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
