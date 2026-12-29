#!/usr/bin/env bash
#
# test.sh — verify the SiMa HW-codec FFmpeg build (README section 3).
#
# Runs:
#   0) codec listing            -> 2 decoders + 2 encoders
#   A) HW encode  h264 -> mp4    -> duration 3.000000, no "did not produce pts"
#   B) HW decode  h264 -> raw    -> 120 frames
#   C) full HW transcode         -> if RTSP_URL is set: live decode+encode = 150 frames
#                                   else: file-based decode+encode = 120 frames
#   D) HEVC encode + decode      -> 2.000000s / 60 frames
#
# Usage:
#   ./test.sh                          # auto-finds the build via sima-ffmpeg.env
#   SIMA_FF_BIN=/path/to/ffmpeg ./test.sh
#   RTSP_URL="rtsp://host/axis-media/media.amp" ./test.sh   # also runs the live transcode
#
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# --- locate the build -------------------------------------------------------
if [ -z "${SIMA_FF_BIN:-}" ]; then
  # Prefer the build belonging to THIS package checkout over the shared default,
  # so `./test.sh` never silently validates a different build on the same board.
  for envf in "$SCRIPT_DIR/ffmpeg_support_build/sima-ffmpeg.env" \
              "$PWD/ffmpeg_support_build/sima-ffmpeg.env" \
              "${WORK:-/media/nvme/ffmpeg_support_build}/sima-ffmpeg.env" \
              "$HOME/ffmpeg_support_build/sima-ffmpeg.env"; do
    [ -f "$envf" ] && { . "$envf"; SIMA_FF_ENV_USED="$envf"; break; }
  done
fi
FF="${SIMA_FF_BIN:-$HOME/bin/ffmpeg-sima}"
echo "== testing binary: $FF ${SIMA_FF_ENV_USED:+(via $SIMA_FF_ENV_USED)} — set SIMA_FF_BIN to override =="
case "${SIMA_FF_ENV_USED:-}" in
  ""|"$SCRIPT_DIR"/*|"$PWD"/*) : ;;
  *) echo "WARNING: env came from a shared location, not this package's own build dir." ;;
esac
PROBE="${SIMA_FF_PROBE:-ffprobe}"
command -v "$PROBE" >/dev/null 2>&1 || PROBE="$(dirname "$FF")/ffprobe"
[ -x "$FF" ] || { echo "ERROR: ffmpeg not found ($FF). Run ./install.sh first."; exit 1; }

TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0
ok()   { printf '  \033[1;32mPASS\033[0m %s\n' "$1"; pass=$((pass+1)); }
bad()  { printf '  \033[1;31mFAIL\033[0m %s\n' "$1"; fail=$((fail+1)); }
hdr()  { printf '\n\033[1;36m== %s\033[0m\n' "$*"; }

echo "ffmpeg : $FF"
"$FF" -hide_banner -version 2>/dev/null | head -1

# --- 0) codecs present ------------------------------------------------------
hdr "0) Codecs registered"
dec=$("$FF" -hide_banner -decoders 2>/dev/null | grep -c 'sima')
enc=$("$FF" -hide_banner -encoders 2>/dev/null | grep -c 'sima')
"$FF" -hide_banner -decoders 2>/dev/null | grep sima
"$FF" -hide_banner -encoders 2>/dev/null | grep sima
[ "$dec" -eq 2 ] && [ "$enc" -eq 2 ] && ok "2 decoders + 2 encoders" || bad "expected 2+2, got dec=$dec enc=$enc"

# --- A) HW encode -----------------------------------------------------------
hdr "A) HW encode  testsrc2 -> h264_sima -> mp4"
"$FF" -hide_banner -f lavfi -i testsrc2=size=1280x720:rate=30 -frames:v 90 \
  -c:v h264_sima -b:v 4M -y "$TMP/enc.mp4" 2>"$TMP/A.log"
durA=$("$PROBE" -v error -show_entries format=duration -of default=nk=1:nw=1 "$TMP/enc.mp4" 2>/dev/null)
echo "  duration=$durA"
if [ "$durA" = "3.000000" ] && ! grep -qi 'did not produce' "$TMP/A.log"; then
  ok "encode mp4 duration 3.000000, no PTS warning"
else
  bad "encode: duration=$durA  (PTS warning: $(grep -ci 'did not produce' "$TMP/A.log"))"; tail -3 "$TMP/A.log"
fi

# --- B) HW decode -----------------------------------------------------------
hdr "B) HW decode  (gst-encoded h264) -> h264_sima -> raw"
if command -v gst-launch-1.0 >/dev/null 2>&1; then
  # Neat >= 0.6 (SDK 3.x) keeps its GStreamer plugins outside the default search
  # path, so gst-inspect/gst-launch cannot see neatencoder without this (the
  # ffmpeg codecs register the directory themselves).
  NEAT_GST="${SIMA_NEAT_GST_PLUGIN_DIR:-/usr/lib/aarch64-linux-gnu/neat/gst-plugins}"
  [ -d "$NEAT_GST" ] && export GST_PLUGIN_PATH="$NEAT_GST${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
  # pick the working HW encode chain for this SDK. neatencoder on 0.6 needs its
  # input in encoder DMA-BUF surfaces, which neatencoderinput provides.
  if gst-inspect-1.0 neatencoderinput >/dev/null 2>&1; then
    ENCEL="neatencoderinput ! video/x-raw,format=NV12 ! neatencoder"
  elif gst-inspect-1.0 neatencoder >/dev/null 2>&1; then
    ENCEL=neatencoder
  else
    ENCEL=simaaiencoder
  fi
  echo "  reference encode element: $ENCEL"
  gst-launch-1.0 -e videotestsrc num-buffers=120 \
    ! video/x-raw,format=NV12,width=1280,height=720,framerate=30/1 \
    ! $ENCEL enc-type=h264 enc-fmt=NV12 enc-width=1280 enc-height=720 enc-bitrate=4000 enc-profile=high \
    ! h264parse ! filesink location="$TMP/hwtest.h264" >/dev/null 2>"$TMP/B_gst.log"
  "$FF" -hide_banner -c:v h264_sima -i "$TMP/hwtest.h264" -f rawvideo -pix_fmt nv12 -y "$TMP/out.nv12" 2>"$TMP/B.log"
  frames=$(python3 -c "import os;print(int(os.path.getsize('$TMP/out.nv12')/(1280*720*3//2)))" 2>/dev/null)
  # Reference against SOFTWARE decode of the same file rather than a constant:
  # the hardware does not return its last frames at end-of-input, by an amount
  # that depends on -num_out_buf (see README, "Buffer sizing"). Comparing to
  # software still catches real losses, including anything mid-stream.
  "$FF" -hide_banner -v error -c:v h264 -i "$TMP/hwtest.h264" -f rawvideo -pix_fmt nv12 -y "$TMP/ref.nv12" 2>/dev/null
  swframes=$(python3 -c "import os;print(int(os.path.getsize('$TMP/ref.nv12')/(1280*720*3//2)))" 2>/dev/null)
  lost=$(( ${swframes:-0} - ${frames:-0} ))
  echo "  frames=$frames  (software reference=$swframes, tail short by $lost)"
  if [ "$frames" = "$swframes" ]; then
    ok "decode = $frames frames, matches software exactly"
  elif [ "$lost" -ge 0 ] && [ "$lost" -le 6 ]; then
    ok "decode = $frames of $swframes ($lost-frame tail; expected at -num_out_buf 16 — use 30 for none)"
  else
    bad "decode: got $frames, software got $swframes ($lost lost — more than the known tail)"
  fi
else
  bad "gst-launch-1.0 not found — cannot build decode reference"
fi

# --- C) full HW transcode ---------------------------------------------------
hdr "C) Full HW transcode (decode + encode both on HW)"
if [ -n "${RTSP_URL:-}" ]; then
  echo "  source: live RTSP $RTSP_URL"
  "$FF" -hide_banner -rtsp_transport tcp -c:v h264_sima -i "$RTSP_URL" \
     -c:v h264_sima -b:v 3M -frames:v 150 -y "$TMP/transcode.mp4" 2>"$TMP/C.log"
  want=150
else
  echo "  source: file (no RTSP_URL set) — exercises both HW paths sans live source"
  "$FF" -hide_banner -c:v h264_sima -i "$TMP/hwtest.h264" -c:v h264_sima -b:v 3M -y "$TMP/transcode.mp4" 2>"$TMP/C.log"
  want=$(python3 -c "import os;print(int(os.path.getsize('$TMP/ref.nv12')/(1280*720*3//2)))" 2>/dev/null || echo 120)
fi
read -r codecC framesC < <("$PROBE" -v error -select_streams v:0 \
  -show_entries stream=codec_name,nb_frames -of csv=p=0 "$TMP/transcode.mp4" 2>/dev/null | tr ',' ' ')
echo "  codec=$codecC frames=$framesC (expected h264 / $want)"
shortC=$(( ${want:-0} - ${framesC:-0} ))
if [ "$codecC" = "h264" ] && [ "${shortC#-}" -le 12 ] && ! grep -qi 'did not produce' "$TMP/C.log"; then
  ok "transcode = h264, $framesC of $want frames (within the end-of-stream tail), no PTS warning"
else
  bad "transcode: codec=$codecC frames=$framesC (expected ~$want)"; tail -3 "$TMP/C.log"
fi

# --- D) HEVC roundtrip ------------------------------------------------------
hdr "D) HEVC encode + decode roundtrip"
"$FF" -hide_banner -f lavfi -i testsrc2=size=1280x720:rate=30 -frames:v 60 \
  -c:v hevc_sima -b:v 4M -y "$TMP/hevc.mp4" 2>"$TMP/D1.log"
durD=$("$PROBE" -v error -show_entries format=duration -of default=nk=1:nw=1 "$TMP/hevc.mp4" 2>/dev/null)
"$FF" -hide_banner -c:v hevc_sima -i "$TMP/hevc.mp4" -f rawvideo -pix_fmt nv12 -y "$TMP/hevc.nv12" 2>"$TMP/D2.log"
framesD=$(python3 -c "import os;print(int(os.path.getsize('$TMP/hevc.nv12')/(1280*720*3//2)))" 2>/dev/null)
echo "  duration=$durD frames=$framesD"
[ "$durD" = "2.000000" ] && [ "$framesD" = "60" ] && ok "HEVC 2.000000s / 60 frames" \
  || bad "HEVC: duration=$durD frames=$framesD (expected 2.000000 / 60)"

# --- summary ----------------------------------------------------------------
hdr "SUMMARY"
printf '  passed: %d   failed: %d\n' "$pass" "$fail"
[ "$fail" -eq 0 ] && { echo "  ALL TESTS PASSED ✅"; exit 0; } || { echo "  SOME TESTS FAILED ❌"; exit 1; }
