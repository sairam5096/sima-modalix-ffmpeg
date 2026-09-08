# Quick start

Everything below is for a Modalix DevKit — verified on **SDK 2.1.2 / Neat 0.3.0 and SDK 2.1.3 / Neat 0.4.0** (no rebuild needed between them). Read `README.md` first — it
lists two known defects you need to be aware of before you trust the output.

## 1. Unpack

```bash
unzip sima-ffmpeg-modalix-2026-08-24.zip
cd sima-ffmpeg-modalix
```

## 2. Check the prerequisites

```bash
systemctl is-active decoder.service encoder.service    # both must print "active"
gst-inspect-1.0 neatdecoder >/dev/null && gst-inspect-1.0 neatencoder >/dev/null && echo "elements OK"
```

If the services are not running: `sudo systemctl enable --now decoder.service encoder.service`.
Build dependencies: `git gcc g++ make pkg-config libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev`.

## 3. Build

```bash
./install.sh        # fetches FFmpeg at the pinned commit, applies the patch, builds
./test.sh           # verification — see the note below about expected results
```

`install.sh` installs to a local prefix and does not touch a system FFmpeg. It needs a few GB and
builds on the NVMe by default. Building FFmpeg from scratch on this board takes **over an hour**.

To apply the patch by hand instead:

```bash
git init -q FFmpeg-sima && cd FFmpeg-sima
git remote add origin https://github.com/FFmpeg/FFmpeg.git
git fetch -q --depth 1 origin 6028720d70d0f50512c66df43f7c9e05d6797463
git checkout -q -f FETCH_HEAD
git apply ../sima_ffmpeg_codec.patch          # 9 files, purely additive
./configure --prefix="$PWD/_install" --enable-shared --disable-static --disable-doc --enable-sima
make -j"$(nproc)" && make install
```

## 4. Use it

```bash
PREFIX=$PWD/_install
export LD_LIBRARY_PATH="$PREFIX/lib:$LD_LIBRARY_PATH"

# confirm the codecs registered
"$PREFIX/bin/ffmpeg" -hide_banner -decoders | grep sima
"$PREFIX/bin/ffmpeg" -hide_banner -encoders | grep sima

# transcode a camera
"$PREFIX/bin/ffmpeg" -rtsp_transport tcp -c:v h264_sima -i rtsp://<host>/<stream> \
    -c:v h264_sima -b:v 3M -f mpegts -y out.ts
```

## 5. About `test.sh`

Expect a clean **5/5 PASS**. The checks tolerate the one residual hardware behavior (the decoder
does not flush its last few frames at end of a finite file, so decode counts may be short by ≤6
tail frames — README, "Residual limitations"). Any other failure indicates a real problem with the
install or the board — do not accept it. `test.sh` prints which ffmpeg binary it is testing; when
more than one build exists on the board, pass `SIMA_FF_BIN=/path/to/ffmpeg ./test.sh` explicitly.

## What is in this package

| path | what it is |
|---|---|
| `README.md` | **start here** — what changed, known defects, capacity, install |
| `sima_ffmpeg_codec.patch` | the patch (applies to FFmpeg `6028720d70`; 9 files, additive) |
| `install.sh` / `test.sh` | one-shot build, and verification |
| `CAPABILITIES.md` | full option reference |
| `src/` | the codec sources, byte-identical to what the patch installs |
| `vms-detector/` | a complete VMS demo: decode → object detection → overlay → encode |
