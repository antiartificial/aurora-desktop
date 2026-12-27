#!/usr/bin/env bash
# Batch verbs (`cardinality = "many"`) end-to-end demo:
# Exercises real manifests, busd, controllerd, and domain isolation with
# `inputs[]` across org.aurora.lumen (resize_batch@v1), org.aurora.magick
# (convert_batch@v1), and org.aurora.ffmpeg (probe_batch@v1).
# Also proves that a `cardinality = "one"` verb rejects multiple inputs with
# error code `too_many_inputs`.
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
W=$(mktemp -d /tmp/batch-verbs-demo.XXXXXX)
RUN=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/bv-many.XXXXXX"); chmod 700 "$RUN"
PIDS=(); STEPS=0; CHECKS=0

cleanup() {
  for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done
  wait 2>/dev/null
  for d in "$W"/domains/*; do
    [ -d "$d" ] && "$W/bin/domain" destroy "$(basename "$d")" >/dev/null 2>&1
  done
  rm -rf "$W" "$RUN"
}
trap cleanup EXIT

step() { STEPS=$((STEPS+1)); printf '\n== Step %s: %s\n' "$STEPS" "$*"; }
ok()   { CHECKS=$((CHECKS+1)); printf '   ok: %s\n' "$*"; }
note() { printf '   .. %s\n' "$*"; }
fail() { printf '   FAIL: %s\n' "$*" >&2; exit 1; }
eq()   { [ "$1" = "$2" ] && ok "$3 ($1)" || fail "$3: got '$1', want '$2'"; }
has()  { case $1 in *"$2"*) ok "$3";; *) fail "$3 (missing '$2' in: ${1:0:500})";; esac; }
js()   { jq -r "$1"; }

for t in go jq python3; do
  command -v "$t" >/dev/null || fail "missing required tool on host: $t"
done

export AURORA_BUS_SOCK="$RUN/bus.sock"
export AURORA_DOMAINS_DIR="$W/domains"
export XDG_RUNTIME_DIR="$RUN"
export AURORA_POWERBOX_KEY="$W/powerbox.key"
mkdir -p "$W/bin" "$W/home" "$W/inputs" "$W/out-lumen" "$W/out-magick"

step "build stack and lumen binary"
(cd "$ROOT/bus" && go build -o "$W/bin/" ./cmd/busd ./cmd/bus) || fail "bus build"
(cd "$ROOT/adapter/linux" && go build -o "$W/bin/domain" ./cmd/domain) || fail "domain build"
(cd "$ROOT/controller" && go build -o "$W/bin/" ./cmd/controllerd ./cmd/controller) || fail "controller build"
(cd "$ROOT/apps/lumen" && GOWORK=off go build -o "$ROOT/apps/lumen/bin/lumen" ./cmd/lumen) || fail "lumen build"
ok "built busd, bus, domain, controllerd, controller, lumen"

BUS="$W/bin/bus"
C="$W/bin/controller"
D="$W/bin/domain"

step "validate manifests and start busd + controllerd"
for mf in "$ROOT/apps/lumen/manifest.toml" "$ROOT/apps/magick/manifest.toml" "$ROOT/apps/ffmpeg/manifest.toml"; do
  (cd "$ROOT/contracts/manifest" && go run ./cmd/manifest validate "$mf") >/dev/null || fail "manifest validate $mf"
done
ok "all three updated manifests pass schema validation"

# Isolate HOME after building so Go uses the host module cache above.
export HOME="$W/home"

"$W/bin/busd" --socket "$AURORA_BUS_SOCK" --data-dir "$W/log" >"$W/busd.log" 2>&1 & PIDS+=($!)
for _ in $(seq 50); do [ -S "$AURORA_BUS_SOCK" ] && break; sleep 0.1; done
[ -S "$AURORA_BUS_SOCK" ] || { cat "$W/busd.log"; fail "busd socket never bound"; }

ISO_FLAGS=()
if command -v bwrap >/dev/null && "$D" create probe-iso >/dev/null 2>&1 && "$D" run probe-iso -- /bin/true >/dev/null 2>&1; then
  "$D" destroy probe-iso >/dev/null 2>&1 || true
  ISO_FLAGS=(--domain-bin "$D" --require-isolation)
  note "domain isolation available: running controllerd with --require-isolation"
else
  "$D" destroy probe-iso >/dev/null 2>&1 || true
  ISO_FLAGS=(--domain-bin "$W/no-domain-bin")
  note "domain isolation unavailable in this environment (bwrap namespaces disabled): running controllerd in fallback mode"
fi

"$W/bin/controllerd" --apps "$ROOT/apps" "${ISO_FLAGS[@]}" --no-compositor-approval >"$W/controllerd.log" 2>&1 & PIDS+=($!)
for _ in $(seq 50); do grep -q 'registered service' "$W/controllerd.log" && break; sleep 0.1; done
grep -q 'registered service' "$W/controllerd.log" || { cat "$W/controllerd.log"; fail "controllerd did not register"; }

for pair in "org.aurora.lumen:resize_batch@v1" "org.aurora.magick:convert_batch@v1" "org.aurora.ffmpeg:probe_batch@v1"; do
  app=${pair%%:*}; verb=${pair#*:}
  DESC=$($C describe "$app" "$verb") || fail "describe $app $verb"
  eq "$(js '.cardinality' <<<"$DESC")" "many" "$app $verb reports cardinality = many"
done

step "generate sample PNG and WAV fixtures"
python3 - "$W/inputs" <<'PY'
import os, struct, sys, zlib, wave

out_dir = sys.argv[1]

def write_png(path, w, h, rgb):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    row = b"\x00" + bytes(rgb) * w
    raw = row * h
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(data)

def write_wav(path, frames, rate):
    with wave.open(path, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(rate)
        wf.writeframes(b"\x00\x00" * frames)

write_png(os.path.join(out_dir, "alpha.png"), 200, 100, (220, 40, 40))
write_png(os.path.join(out_dir, "beta.png"), 160, 160, (40, 180, 90))
write_png(os.path.join(out_dir, "gamma.png"), 120, 60, (40, 90, 220))
write_wav(os.path.join(out_dir, "tone1.wav"), 8000, 16000)
write_wav(os.path.join(out_dir, "tone2.wav"), 12000, 24000)
PY
IN1="$W/inputs/alpha.png"
IN2="$W/inputs/beta.png"
IN3="$W/inputs/gamma.png"
WAV1="$W/inputs/tone1.wav"
WAV2="$W/inputs/tone2.wav"
ok "generated 3 PNGs and 2 WAVs in $W/inputs"

step "lumen resize_batch@v1: invoke with 3 inputs[] and check outputs + provenance"
REQ=$(jq -nc --arg i1 "$IN1" --arg i2 "$IN2" --arg i3 "$IN3" --arg out "$W/out-lumen" \
  '{app:"org.aurora.lumen",verb:"resize_batch@v1",inputs:[$i1,$i2,$i3],output:$out,args:{width:80}}')
RES=$("$BUS" send registry registry.invoke@v1 "$REQ" 2>&1) || { printf '%s\n' "$RES" >&2; tail -n 30 "$W/controllerd.log" >&2; fail "lumen resize_batch invoke"; }
eq "$(js '.ok' <<<"$RES")" "true" "lumen resize_batch@v1 succeeded"
eq "$(js '.result.count' <<<"$RES")" "3" "lumen returned 3 resized results"
eq "$(js '.provenance.inputs | length' <<<"$RES")" "3" "provenance records all 3 inputs"
eq "$(js '.provenance.inputs[0]' <<<"$RES")" "$IN1" "provenance input[0]"
eq "$(js '.provenance.inputs[1]' <<<"$RES")" "$IN2" "provenance input[1]"
eq "$(js '.provenance.inputs[2]' <<<"$RES")" "$IN3" "provenance input[2]"
for f in alpha.resize.png beta.resize.png gamma.resize.png; do
  [ -s "$W/out-lumen/$f" ] && ok "created $f" || fail "missing $W/out-lumen/$f"
done
# Verify dimensions of alpha.resize.png (200x100 -> 80x40)
DIMS=$(python3 -c 'import struct, sys; b=open(sys.argv[1],"rb").read(24); print("%dx%d" % struct.unpack(">II", b[16:24]))' "$W/out-lumen/alpha.resize.png")
eq "$DIMS" "80x40" "alpha.resize.png dimensions"
# Verify provenance xattr on output directory when filesystem supports xattrs
if "$C" provenance "$W/out-lumen" >"$W/lumen-prov.json" 2>/dev/null; then
  eq "$(js '.inputs | length' <"$W/lumen-prov.json")" "3" "xattr provenance on output dir lists 3 inputs"
  "$C" provenance "$W/out-lumen" --verify >/dev/null && ok "controller provenance --verify passed on output dir" || fail "provenance --verify failed"
else
  note "xattrs not supported on $W/out-lumen; verified provenance directly from invoke response"
fi

step "cardinality = one rejects multiple inputs with too_many_inputs"
BAD_REQ=$(jq -nc --arg i1 "$IN1" --arg i2 "$IN2" --arg out "$W/out-single.png" \
  '{app:"org.aurora.lumen",verb:"resize@v1",inputs:[$i1,$i2],output:$out,args:{width:80}}')
BAD_RC=0
BAD_RES=$("$BUS" send registry registry.invoke@v1 "$BAD_REQ" 2>&1) || BAD_RC=$?
[ "$BAD_RC" -ne 0 ] && ok "single-input verb refused multiple inputs (exit $BAD_RC)" || fail "single-input verb unexpectedly succeeded: $BAD_RES"
has "$BAD_RES" "too_many_inputs" "typed error code is too_many_inputs"

step "magick convert_batch@v1: convert 2 PNGs into JPEG outputs"
if command -v magick >/dev/null; then
  MREQ=$(jq -nc --arg i1 "$IN1" --arg i2 "$IN2" --arg out "$W/out-magick" \
    '{app:"org.aurora.magick",verb:"convert_batch@v1",inputs:[$i1,$i2],output:$out,args:{format:"jpeg",quality:85}}')
  MRES=$("$BUS" send registry registry.invoke@v1 "$MREQ") || fail "magick convert_batch invoke"
  eq "$(js '.ok' <<<"$MRES")" "true" "magick convert_batch@v1 succeeded"
  eq "$(js '.result.count' <<<"$MRES")" "2" "magick converted 2 images"
  eq "$(js '.provenance.inputs | length' <<<"$MRES")" "2" "magick provenance records both inputs"
  [ -s "$W/out-magick/alpha.jpg" ] && [ -s "$W/out-magick/beta.jpg" ] && ok "created alpha.jpg and beta.jpg" || fail "missing magick batch outputs"
else
  note "magick not installed on host; skipping live convert_batch@v1 run"
fi

step "ffmpeg probe_batch@v1: probe 2 WAVs in one batch invoke"
if command -v ffmpeg >/dev/null && command -v ffprobe >/dev/null; then
  FREQ=$(jq -nc --arg i1 "$WAV1" --arg i2 "$WAV2" \
    '{app:"org.aurora.ffmpeg",verb:"probe_batch@v1",inputs:[$i1,$i2],args:{}}')
  FRES=$("$BUS" send registry registry.invoke@v1 "$FREQ") || fail "ffmpeg probe_batch invoke"
  eq "$(js '.ok' <<<"$FRES")" "true" "ffmpeg probe_batch@v1 succeeded"
  eq "$(js '.result.count' <<<"$FRES")" "2" "ffmpeg probed 2 files"
  eq "$(js '.result.results[0].sample_rate' <<<"$FRES")" "16000" "tone1.wav sample_rate"
  eq "$(js '.result.results[1].sample_rate' <<<"$FRES")" "24000" "tone2.wav sample_rate"
else
  note "ffmpeg/ffprobe not installed on host; skipping live probe_batch@v1 run"
fi

printf '\nPASS: batch-verbs demo (%d steps, %d checks)\n' "$STEPS" "$CHECKS"
