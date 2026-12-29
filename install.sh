#!/usr/bin/env bash
#
# install.sh — build & install the SiMa HW-codec FFmpeg (h264_sima / hevc_sima)
#              on a fresh Modalix board, following README.md.
#
# Idempotent: safe to re-run. Captures the env-specific steps that the README's
# verified DevKit already had in place (codec daemons, git, build tools).
#
# Usage:
#   ./install.sh                 # build under $WORK (default below), install to _install/
#   WORK=/path/to/build ./install.sh
#
# Override-able env vars:
#   WORK         build directory            (default: /media/nvme/ffmpeg_support_build, or $HOME if NVMe absent)
#   BASE_COMMIT  FFmpeg base commit          (default: 6028720d70d0f50512c66df43f7c9e05d6797463)
#   FF_REPO      FFmpeg git remote           (default: https://github.com/FFmpeg/FFmpeg.git)
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PATCH="${PATCH:-$SCRIPT_DIR/sima_ffmpeg_codec.patch}"
BASE_COMMIT="${BASE_COMMIT:-6028720d70d0f50512c66df43f7c9e05d6797463}"
FF_REPO="${FF_REPO:-https://github.com/FFmpeg/FFmpeg.git}"

# Pick a build dir with space: prefer the NVMe (the 14 GB eMMC root is too small for an FFmpeg tree).
# If the NVMe is not mounted, fall back to the current working directory.
if [ -z "${WORK:-}" ]; then
  if mountpoint -q /media/nvme 2>/dev/null; then WORK=/media/nvme/ffmpeg_support_build
  else
    WORK="$PWD/ffmpeg_support_build"
    echo "NOTE: /media/nvme not mounted — building under current path: $WORK"
  fi
fi
SRC="$WORK/FFmpeg-sima"

say() { printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
die() { printf '\n\033[1;31mERROR: %s\033[0m\n' "$*" >&2; exit 1; }

[ -f "$PATCH" ] || die "patch not found: $PATCH"

# ----------------------------------------------------------------------------
say "1/6  Build-tool prerequisites (compiler, make, pkg-config, and a way to fetch FFmpeg)"
# git is NOT required: if it is absent we fetch the pinned commit as a tarball
# and apply the patch with `patch` (see step 4). Only escalate to apt for things
# that genuinely have no alternative.
need_pkgs=()
for t in gcc g++ make pkg-config; do
  command -v "$t" >/dev/null 2>&1 || need_pkgs+=("$t")
done
# fetching FFmpeg needs git, or (curl|wget) plus patch
if ! command -v git >/dev/null 2>&1; then
  command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1 || need_pkgs+=(curl)
  command -v patch >/dev/null 2>&1 || need_pkgs+=(patch)
fi
if [ "${#need_pkgs[@]}" -gt 0 ]; then
  echo "Installing missing tools: ${need_pkgs[*]}"
  sudo apt-get update -qq || die "need root to install: ${need_pkgs[*]}"
  sudo apt-get install -y "${need_pkgs[@]}" || die "could not install: ${need_pkgs[*]}"
else
  if command -v git >/dev/null 2>&1; then
    echo "all build tools present (git available)"
  else
    echo "all build tools present (no git — will use the tarball path)"
  fi
fi

# ----------------------------------------------------------------------------
say "2/6  GStreamer dev headers (build links against these via pkg-config)"
if ! pkg-config --exists gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0; then
  echo "Installing GStreamer dev packages"
  sudo apt-get install -y libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
fi
pkg-config --exists gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 \
  && echo "gst dev OK" || die "GStreamer dev still missing"

# ----------------------------------------------------------------------------
say "3/6  SiMa codec daemons (decoder.service / encoder.service)"
# The gst elements (simaaidecoder/encoder) talk to these daemons over ZMQ IPC.
# They ship as enabled-but-inactive systemd units; without them gst-inspect fails
# with "Connection refused".
for svc in decoder.service encoder.service; do
  if ! systemctl list-unit-files 2>/dev/null | grep -q "^$svc"; then
    echo "NOTE: $svc not found — expected on SDK 3.x / Neat 0.6 (codecs run in-process, no daemon); skipping"
  elif [ "$(systemctl is-active "$svc" 2>/dev/null)" = "active" ]; then
    # Already running: no need for root at all on a properly provisioned board.
    echo "$svc: active"
  else
    sudo systemctl enable --now "$svc" 2>/dev/null || sudo systemctl start "$svc" \
      || echo "WARNING: could not start $svc (needs root); start it manually"
    echo "$svc: $(systemctl is-active "$svc")"
  fi
done
# Confirm a working gst decode+encode element loads (non-fatal). Current Neat SDKs
# (0.1.0/0.3.0) provide neat*; older platforms provide simaai* — either is fine.
# Neat >= 0.6 (SDK 3.x) installs its plugins outside GStreamer's default path.
NEAT_GST="${SIMA_NEAT_GST_PLUGIN_DIR:-/usr/lib/aarch64-linux-gnu/neat/gst-plugins}"
[ -d "$NEAT_GST" ] && export GST_PLUGIN_PATH="$NEAT_GST${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
for pair in "neatdecoder simaaidecoder" "neatencoder simaaiencoder"; do
  found=""
  for e in $pair; do gst-inspect-1.0 "$e" >/dev/null 2>&1 && { echo "$e: OK"; found=1; break; }; done
  [ -n "$found" ] || echo "WARNING: none of [$pair] loadable yet (check daemon / gst-plugins)"
done

# ----------------------------------------------------------------------------
say "4/6  Fetch FFmpeg @ $BASE_COMMIT and apply patch  ->  $SRC"
mkdir -p "$WORK"

# A DevKit image may not ship git. Prefer it when present; otherwise fetch the
# pinned commit as a tarball and apply the patch with plain `patch`, which needs
# only curl/wget and patch.
if command -v git >/dev/null 2>&1; then
  if [ ! -d "$SRC/.git" ]; then
    rm -rf "$SRC"
    git init -q "$SRC"
    git -C "$SRC" remote add origin "$FF_REPO"
  fi
  git -C "$SRC" fetch -q --depth 1 origin "$BASE_COMMIT"
  git -C "$SRC" checkout -q -f FETCH_HEAD
  git -C "$SRC" clean -fdq
  echo "checked out $(git -C "$SRC" rev-parse --short HEAD) (git)"
  cd "$SRC"
  git apply --check "$PATCH" || die "patch does not apply on $BASE_COMMIT"
  git apply "$PATCH"
  echo "patch applied ($(git status --short | wc -l) files changed)"
else
  echo "git not found — using the tarball path"
  if [ ! -f "$SRC/configure" ]; then
    rm -rf "$SRC"
    TARBALL="$WORK/ffmpeg-$BASE_COMMIT.tar.gz"
    URL="https://codeload.github.com/FFmpeg/FFmpeg/tar.gz/$BASE_COMMIT"
    if command -v curl >/dev/null 2>&1; then
      curl -fsSL "$URL" -o "$TARBALL" || die "download failed: $URL"
    elif command -v wget >/dev/null 2>&1; then
      wget -q -O "$TARBALL" "$URL" || die "download failed: $URL"
    else
      die "need git, or curl/wget, to fetch FFmpeg"
    fi
    tar xf "$TARBALL" -C "$WORK" || die "could not unpack $TARBALL"
    mv "$WORK/FFmpeg-$BASE_COMMIT" "$SRC"
    rm -f "$TARBALL"
  fi
  echo "unpacked FFmpeg @ ${BASE_COMMIT:0:12} (tarball)"
  cd "$SRC"
  command -v patch >/dev/null 2>&1 || die "the tarball path needs the 'patch' utility"
  patch -p1 --forward --dry-run < "$PATCH" >/dev/null || die "patch does not apply on $BASE_COMMIT"
  patch -p1 --forward < "$PATCH" >/dev/null
  n=$(ls libavcodec/sima_* 2>/dev/null | wc -l)
  [ "$n" -eq 6 ] || die "patch incomplete: $n/6 sima sources present"
  echo "patch applied (6 new sources + 3 build files)"
fi

# ----------------------------------------------------------------------------
say "5/6  configure --enable-sima  +  build  +  install (local prefix)"
./configure --prefix="$PWD/_install" --enable-shared --disable-static --disable-doc --enable-sima
grep -E "H264_SIMA_(DE|EN)CODER|HEVC_SIMA_(DE|EN)CODER" ffbuild/config.mak | grep -c '=yes' \
  | grep -qx 4 || die "configure did not enable all 4 SiMa codecs"
make -j"$(nproc)"
make install
echo "installed -> $PWD/_install/bin"

# ----------------------------------------------------------------------------
say "6/6  Convenience wrapper ~/bin/ffmpeg-sima"
mkdir -p "$HOME/bin"
cat > "$HOME/bin/ffmpeg-sima" <<EOF
#!/usr/bin/env bash
# SiMa HW-codec FFmpeg (h264_sima / hevc_sima). Auto-generated by install.sh.
export LD_LIBRARY_PATH="$SRC/_install/lib:\${LD_LIBRARY_PATH:-}"
exec "$SRC/_install/bin/ffmpeg" "\$@"
EOF
chmod +x "$HOME/bin/ffmpeg-sima"

# Drop a small env file the test script can source to find the build.
cat > "$WORK/sima-ffmpeg.env" <<EOF
export SIMA_FF_SRC="$SRC"
export SIMA_FF_BIN="$SRC/_install/bin/ffmpeg"
export SIMA_FF_PROBE="$SRC/_install/bin/ffprobe"
export LD_LIBRARY_PATH="$SRC/_install/lib:\${LD_LIBRARY_PATH:-}"
EOF

say "DONE"
echo "ffmpeg : $SRC/_install/bin/ffmpeg"
echo "wrapper: ~/bin/ffmpeg-sima   (ensure ~/bin is on PATH)"
echo "env    : $WORK/sima-ffmpeg.env  (sourced by test.sh)"
"$SRC/_install/bin/ffmpeg" -hide_banner -decoders 2>/dev/null | grep sima || true
echo
echo "Next: run  ./test.sh   to verify."
