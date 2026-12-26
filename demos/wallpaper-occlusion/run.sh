#!/usr/bin/env bash
# Verify that wallpaper time pauses only under opaque, output-covering fullscreen clients.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
COMP="$ROOT/compositor/target/release/aurora-compositor"
CAP="$ROOT/harness/capture/target/release/aurora-capture"
CLIENT="$ROOT/compositor/target/release/examples/testclient"
PIX="$ROOT/demos/kitchen-sink/pix.py"
for bin in "$COMP" "$CAP"; do
  [[ -x "$bin" ]] || { echo "wallpaper-occlusion: missing $bin; run make build" >&2; exit 2; }
done
command -v cargo >/dev/null || { echo "wallpaper-occlusion: cargo is required" >&2; exit 2; }
(cd "$ROOT/compositor" && cargo build --release --example testclient >/dev/null)
[[ -x "$CLIENT" ]] || { echo "wallpaper-occlusion: testclient did not build" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/aurora-wallpaper-occlusion.XXXXXX")
RUN=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/aurora-wallpaper-runtime.XXXXXX")
chmod 700 "$WORK" "$RUN"
CP=; AP=
cleanup() {
  [[ -z "$AP" ]] || kill "$AP" 2>/dev/null || true
  [[ -z "$CP" ]] || kill "$CP" 2>/dev/null || true
  wait 2>/dev/null || true
  rm -rf "$WORK" "$RUN"
}
trap cleanup EXIT INT TERM

mkdir -p "$WORK/theme/shaders"
cat >"$WORK/theme/aurora-glass.toml" <<'TOML'
[background]
mode = "shader"
speed = 1.0
TOML
cat >"$WORK/theme/shaders/background.frag" <<'GLSL'
#version 100
//_DEFINES_
precision highp float;
uniform float alpha;
uniform float time;
varying vec2 v_coords;
void main() {
    float value = clamp(time * 0.06, 0.0, 1.0);
    gl_FragColor = vec4(value, 0.18, 0.72, 1.0) * alpha;
}
GLSL

env -u WAYLAND_DISPLAY XDG_RUNTIME_DIR="$RUN" \
  "$COMP" --headless=1280x800 --theme "$WORK/theme" >"$WORK/compositor.log" 2>&1 & CP=$!
for _ in $(seq 150); do
  for sock in "$RUN"/wayland-[0-9]*; do
    case "$sock" in *.lock) ;; *) [[ -S "$sock" ]] && SOCK=$(basename "$sock");; esac
  done
  [[ -n "${SOCK:-}" ]] && break
  kill -0 "$CP" 2>/dev/null || { cat "$WORK/compositor.log" >&2; exit 1; }
  sleep 0.05
done
[[ -n "${SOCK:-}" ]] || { cat "$WORK/compositor.log" >&2; echo "wallpaper-occlusion: compositor socket did not appear" >&2; exit 1; }

capture() {
  XDG_RUNTIME_DIR="$RUN" "$CAP" --display "$SOCK" -o "$WORK/$1.png" >/dev/null
}
pixel() { python3 -I "$PIX" px "$WORK/$1.png" 320 320; }
start_client() {
  local kind=$1; shift
  env XDG_RUNTIME_DIR="$RUN" WAYLAND_DISPLAY="$SOCK" \
    "$CLIENT" --fullscreen --follow --size 1280x800 --title "Wallpaper $kind" "$@" \
    >"$WORK/$kind.log" 2>&1 & AP=$!
  for _ in $(seq 120); do
    grep -q '^mapped$' "$WORK/$kind.log" && return 0
    kill -0 "$AP" 2>/dev/null || { cat "$WORK/$kind.log" >&2; return 1; }
    sleep 0.05
  done
  cat "$WORK/$kind.log" >&2
  echo "wallpaper-occlusion: $kind client did not map" >&2
  return 1
}
stop_client() {
  kill "$AP" 2>/dev/null || true
  wait "$AP" 2>/dev/null || true
  AP=
  sleep 0.12
}

# A fully transparent fullscreen surface has no opaque pixels: the clock must continue advancing.
start_client transparent --pattern glass --alpha 0.0
sleep 0.25
capture transparent-before
sleep 1.2
capture transparent-after
read -r transparent_before _ _ <<<"$(pixel transparent-before)"
read -r transparent_after _ _ <<<"$(pixel transparent-after)"
transparent_delta=$((transparent_after - transparent_before))
(( transparent_delta < 0 )) && transparent_delta=$((-transparent_delta))
stop_client
(( transparent_delta >= 3 )) || {
  echo "wallpaper-occlusion: transparent fullscreen stopped advancing (red channel changed $transparent_delta)" >&2
  exit 1
}
echo "PASS: transparent fullscreen leaves wallpaper advancing (red channel +$transparent_delta)"

# XRGB8888 is opaque. Its fullscreen surface covers the output; after it leaves, the wallpaper
# should resume from the paused shader time rather than jump forward during the covered interval.
capture opaque-before
read -r opaque_before _ _ <<<"$(pixel opaque-before)"
start_client opaque --pattern solid --rgb 220,30,40
sleep 1.5
stop_client
capture opaque-after
read -r opaque_after _ _ <<<"$(pixel opaque-after)"
opaque_delta=$((opaque_after - opaque_before))
(( opaque_delta < 0 )) && opaque_delta=$((-opaque_delta))
(( opaque_delta <= 12 )) || {
  echo "wallpaper-occlusion: opaque fullscreen advanced the background (red channel changed $opaque_delta)" >&2
  tail -n 12 "$WORK/compositor.log" >&2
  cat "$WORK/opaque.log" >&2
  exit 1
}
echo "PASS: opaque fullscreen pauses wallpaper time (red channel changed $opaque_delta)"
