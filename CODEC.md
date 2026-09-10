# SiMa Modalix hardware video codecs for FFmpeg

Adds `h264_sima` and `hevc_sima` to FFmpeg as both **decoders** and **encoders**, so standard
FFmpeg command lines use the Modalix video hardware.

Everything here was built and measured on a Modalix DevKit (SDK 2.1.2, Neat 0.3.0). The sources in
`src/` are byte-identical to the build that produced the numbers below.

---

## What changed in this release

**1. Both reported bugs are fixed.**

| | before | after |
|---|---|---|
| `STATUS_INTERNAL_MALFUNCTION` under `-stream_loop` | decode channel destroyed and rebuilt at every loop boundary — 18 channel rebuilds, 1 malfunction | **3 rebuilds, 0 malfunctions** |
| Host memory at 7–8 concurrent cameras | unbounded queues → ~1.8 GB and climbing → OOM | **flat 600–850 MB from 10 to 20 cameras** |

*Crash:* the codec now flushes the hardware channel in place instead of tearing it down, so
concurrent loop boundaries no longer collide on the shared video unit. On by default.

*Memory:* the decoder and encoder input queues are now bounded, with backpressure and a warning
when the hardware cannot keep up. Tunable with `-queue_bytes` (decoder) and `-queue_frames`
(encoder); the defaults are sensible.

**2. Clean unwind when a hardware channel cannot be acquired.**

The codecs stop at a finite number of hardware channels. Previously, when a pipeline failed to
reach `PLAYING`, the codec returned the error *without* releasing the half-built pipeline, leaving
live GStreamer references behind — which could take the whole process down during cleanup. Both the
decoder and the encoder now unwind properly, so a channel that cannot start fails as a normal
error and the remaining streams are unaffected.

**3. One less full-frame memory copy per frame.**

FFmpeg's frame allocator pads image planes independently (at 720p NV12 it leaves a 2,608-byte gap
between the Y and UV planes), while the SiMa decoder emits one tightly packed block. That mismatch
forced a repack of every frame on its way into the encoder. The decoder now emits the hardware's
exact packed layout, so the encoder consumes FFmpeg's frame directly.

Two new options control this, both **on by default**:

| option | codec | meaning |
|---|---|---|
| `-packed_out 0\|1` | decoder | emit frames in the hardware's packed layout (`0` = FFmpeg's padded default) |
| `-zerocopy_in 0\|1` | encoder | hand FFmpeg's frame straight to the hardware (`0` = always copy) |

Output is bit-identical either way; the options exist as an escape hatch. Confirm the fast path
with `-v verbose`, which prints:

```
SiMa encode input: wrapping FFmpeg frames (no host copy)
```

> Install side effects worth knowing: `install.sh` builds in `WORK` (default
> `/media/nvme/ffmpeg_support_build` — override with `WORK=/path ./install.sh`; an existing tree
> there is reused and hard-reset with `git checkout -f`), and it (re)writes the `~/bin/ffmpeg-sima`
> and `~/bin/ffprobe-sima` wrappers to point at THIS build. With several builds on one board, run
> `test.sh` with an explicit `SIMA_FF_BIN=` and check the "testing binary" line it prints.

**Be aware this does not by itself make transcoding faster.** We measured 4 cameras at 720p30 with
the options on and off: **116.9 fps aggregate either way, and CPU unchanged at ~0.8 of 16 cores.**
Plain transcoding is bound by the video hardware, not the CPU, so removing a memory copy from an
idle CPU changes nothing. What it does buy is roughly 40 MB/s per camera less DRAM traffic, and —
more usefully — it lets an application hand a decoded frame straight to the ML accelerator without
a further copy, which is what the `vms-detector` example relies on. Expect the benefit where the
CPU is contended, not on transcode alone.

---

## Buffer sizing — the defaults, and when to change them

Per-stream **CMA** is what limits camera count on this board: about **124 MB per 720p stream**
(1 decode + 1 encode) at the current defaults, against a fixed ~1.75 GB pool. Measured while the
streams are actually running — an idle reading is misleading, since almost everything reads free
once the processes exit:

| streams | CMA used | per stream |
|:--:|:--:|:--:|
| 8 | 995 MB | 124.4 MB |
| 10 | 1239 MB | 123.9 MB |

That puts the memory ceiling near 14 streams, which is above the ~10 the hardware will actually
run, so CMA is not what limits you in practice — codec channels are.

The defaults are tuned for continuous multi-camera operation:

| setting | default | why |
|---|:--:|---|
| `-num_out_buf` (decode pool) | 16 | 8 loses ~19 frames off the end of a finite input, 16 loses ~3, the element default of 30 loses none but costs ~30 MB more per stream. **See the warning below — at high camera counts this default costs you cameras.** |
| encoder input queue | 8/4 | the element defaults to 30/15; 8/4 returns ~6 MB per stream and measurably costs nothing in throughput (17.5 → 17.4 fps/stream across 8 streams) |
| `-queue_bytes` / `-queue_frames` | 4 MB / 8 | bound **host** memory so a stalled hardware unit cannot grow it without limit |
| `-flush_in_place` | 0 | recreate the channel at a seek/loop seam, which drains the decoder fully so a finite input keeps its last frames. Verified safe at 10 concurrent looping streams: 0 malfunctions, 0 pipeline errors. Set `1` to keep the channel across seams and skip the recreate path entirely, at the cost of the tail |

> ### Set `-num_out_buf 8` if you are running more than about six cameras
>
> The decode pool is reserved per channel, so the default of 16 doubles the CMA each decode channel
> holds against the pool of ~1.75 GB. Measured on one board, 8 cameras at 1 decode + 2 encodes each
> (24 channels), changing nothing else:
>
> | `-num_out_buf` | result |
> |:--:|---|
> | 16 (default) | **0 of 8 cameras start** — `failed to set pipeline PLAYING` |
> | 8 | **8 of 8**, 7200 of 7200 frames, no acquisition failures |
> | 4 | 8 of 8, 7200 of 7200 frames |
>
> The only thing the larger pool buys is the tail of a **finite file** (~3 frames lost instead of
> ~19). **A live camera never reaches end-of-input**, so for a camera deployment the larger pool is
> pure cost. We are reviewing the shipped default; until it changes, pass `-num_out_buf 8`
> explicitly for anything above ~6 cameras.

**Three profiles worth knowing:**

```bash
# 1. Live multi-camera (the default) — nothing to pass
ffmpeg -c:v h264_sima -i rtsp://... -c:v h264_sima -b:v 3M -f mpegts out.ts

# 2. Decoding a finite file and you want literally every frame
#    (the defaults already deliver 261 of 264; this returns all 264)
ffmpeg -c:v h264_sima -num_out_buf 30 -i in.mp4 ...

# 3. Squeezing the last MB out for maximum camera count
ffmpeg -c:v h264_sima -num_out_buf 8 -i rtsp://... \
       -c:v h264_sima -enc_props "ip-queue-max-buffers=4 ip-queue-min-buffers=2" ...
```

Profile 2 exists because the decode pool bounds how much of a **finite** input's tail survives.
Measured on three clips with the current defaults: 261/264, 449/450, 291/294 — about 99 %.
`-num_out_buf 30` returns 100 %. **Live streams never reach end-of-input and are unaffected**, and
we have not observed frames lost mid-stream in any configuration we tested.

On `-flush_in_place`: the hardware only releases its final frames when it sees end-of-stream, and
signalling that latches the input so the channel must be recreated for the next segment. That
recreate path is the mechanism behind the original `STATUS_INTERNAL_MALFUNCTION` crash, so it was
avoided by default at first. It has since been measured directly — 10 concurrent streams each
looping a clip four times, which is the shape of the original failure — and produced **0
malfunctions, 0 channel-destroy events and 0 pipeline errors**, with looping intact
(1799 of 1800 frames). Hence the default is now `0`, which gives complete output. `1` remains
available if you would rather never exercise the recreate path.

**Beyond this, per-stream memory is not reducible from here.** Of the ~107 MB, roughly 11 MB is the
decode pool and ~5 MB the encoder queue; the rest is inside the SiMa encode daemon, which exposes
no pool-sizing property. That is raised with SiMa, since it is what caps camera count.

## Frame timestamps — fixed, and the old workaround is no longer needed

Earlier builds of this codec lost most frames when writing to a container, and the advice was to
pass `-fps_mode passthrough`. **That is fixed; the flag is no longer required.**

The cause was in the decoder. The hardware element stamps its output buffers in **coded** order, so
on any stream with B-frames the timestamps it returns are a permutation of display order — we
measured 181 backwards steps in 442 frames. FFmpeg's constant-frame-rate stage drops every frame
whose timestamp moves backwards, which silently discarded roughly 60 % of the output. The decoder
now reconstructs display order before handing frames to FFmpeg.

| 720p30 clip | before | now |
|---|:--:|:--:|
| single pass, no flag | 176 | **440** |
| `-stream_loop`, 30 s window, no flag | 359 | **887** |

Passing `-fps_mode passthrough` is now harmless but unnecessary.

## Cameras that do not declare a frame rate

Some IP cameras omit VUI timing from the SPS — common on variable-frame-rate or older firmware.
`h264parse` then reports `framerate=(fraction)0/1`, and `neatdecoder` treats that as a **fatal** caps
error rather than falling back to a default:

```
Caps negotiation failed: invalid framerate   hint='Fix caps framerate to be > 0'
```

It then loops caps negotiation until `appsrc` gives up with `not-negotiated`, after which the element
is in the wrong state to handle the EOS that follows and the pipeline tears down. The stream itself is
perfectly decodable — only the timing metadata is missing. (The element's own sink pad template
advertises `framerate: [ 0/1, 2147483647/1 ]`, so the caps it rejects are caps it claims to accept.
Reported to SiMa as `sima-neat/core#857`.)

**This build works around it.** The decoder substitutes a positive frame rate when, and only when,
the parsed caps declare none — a stream that declares a real rate is passed through untouched. The
substituted value is metadata as far as the hardware is concerned: frames carry their own timestamps
and this codec reconstructs display order separately.

Measured on one board against the same RTSP source, with and without the workaround:

| | frames decoded in 10 s |
|---|:--:|
| stock build, camera with no VUI timing | **0** — `decoded_output_frames=0`, exits with an error |
| this build, same camera | **250** (27 fps) |
| this build, camera that does declare a rate | 250 — rate passed through unchanged |

| option | default | meaning |
|---|:--:|---|
| `-dec_fps N` | 0 (auto) | rate to present when the stream declares none. `0` = use the container's rate if known, else 30. Ignored when the stream declares a real rate |

Nothing needs to be passed for the common case — a no-VUI camera decodes with the defaults. Set
`-dec_fps` only if you want a specific value in the caps.

> **This is a workaround, not a fix.** The correct fix belongs in `neatdecoder` (fall back to a
> default on `fps<=0` instead of raising a fatal). Note also that pinning the rate with a
> **capsfilter** does *not* work — intersecting `0/1` with a fixed rate is empty, and fails with
> `misconfig.media_caps` instead. It has to be an override.

## Running a 30 fps camera at a lower analysis rate (`-out_fps`)

A common need is to ingest a 30 fps camera but only feed inference (or an encoder / recorder) a few
frames a second. The obvious approaches on this platform both have a sting:

- a downstream `videorate`, or an application-level `target_fps`, **buffers decoded frames** to
  reshape the rate. At density that queue draws down the fixed ~1.8 GB CMA pool (measured ~19 MB/s)
  until allocation fails and the board reboots.
- dropping frames *before* the decoder (e.g. by parsing fewer packets) breaks the reference chain —
  H.264 P/B frames need their references — so it is not a valid way to decimate.

`-out_fps N` caps the decoder's **output** rate by dropping decoded frames at the source: a frame is
handed downstream only when an output interval has elapsed, otherwise it is released immediately.
There is no `videorate`, nothing accumulates, so it decimates **without drawing down CMA**. The rate
is measured from each frame's display PTS, so a variable-rate input is handled correctly; on a stream
with no usable PTS it falls back to a fixed stride derived from the declared input rate.

```bash
# decode a 30 fps camera, emit 5 fps to the encoder/recorder (or an inference sink)
ffmpeg -c:v h264_sima -out_fps 5 -i rtsp://<camera> -c:v h264_sima -f mpegts out.ts
```

| option | default | meaning |
|---|:--:|---|
| `-out_fps N` | 0 (off) | cap the decoded-output rate to `N` fps by dropping frames at the decoder output. `0` emits every frame |

> **Scope.** `-out_fps` reduces **downstream / inference load, not the decode pixel rate** — the
> hardware still decodes every frame (it must, to satisfy inter-frame references), so this does not
> raise the per-core decode ceiling. It is complementary to using a camera sub-stream, not a
> substitute. The matching decoder-native capability is requested from SiMa as `sima-neat/core#863`.

## Residual limitations you should know before deploying

**1. Intermittent hang on live RTSP at start-up.** A run occasionally hangs after the model or
pipeline is set up but before the first frame appears — no error, an empty output file, and the
process has to be killed. We have reproduced it at a similar rate with a second, independent
integration of the same underlying elements, so it does not appear specific to this codec, and the
cause is not yet established. One contributing cause *was* ours and is fixed:
the sample application passed `stimeout` to the RTSP demuxer, an option removed from FFmpeg 8 (it is
now `timeout`); unknown keys are silently ignored, so socket I/O had no deadline at all. Run
long benchmarks under a watchdog and discard hung runs rather than averaging them in.

**2. A seek or `-stream_loop` seam is expensive** — about 13 s per seam — far more than the operation needs to cost. Looping a short file therefore understates this build's throughput badly; with
no seam at all the two builds are within one frame of each other over a 60 s window. **Live sources
never seek and are unaffected.** Benchmark with live input or a clip longer than your run.

**3. One of our H.264 test clips is not decodable by `neatdecoder` 1.7 on this board at all** — the
element accepted 842 MB of compressed input and emitted zero frames, with every pull timing out, on
both builds. The same clip decoded normally on the previous DevKit. If a particular camera or file
yields no frames and no error, this is the likely cause; it is raised with SiMa.

**4. `systemctl is-active` is not a readiness signal.** The codec daemons report `active` before
they can actually build a channel; starting work too early gives a silent all-zero run with
`failed to set pipeline PLAYING`. Wait for a real `h264_sima` transcode to succeed first.

## Install

```bash
./install.sh          # fetches FFmpeg at the pinned commit, applies the patch, builds
./test.sh             # verifies encode, decode, transcode, HEVC round-trip

# then confirm the hardware is actually ready before timing anything:
ffmpeg -c:v h264_sima -i sample.mp4 -frames:v 20 -c:v h264_sima -b:v 2M -f null /dev/null
```

`install.sh` is idempotent and installs to a local prefix — it does not touch a system FFmpeg.
It needs a few GB, so it builds on the NVMe by default (the eMMC root is usually too small).
Prerequisites: `libgstreamer1.0-dev`, `libgstreamer-plugins-base1.0-dev`, and the codec daemons
active (`systemctl enable --now decoder.service encoder.service`).

**If you were given a prebuilt tree** rather than building it yourself, there is no `ffmpeg-sima`
wrapper on your PATH. Run the binaries directly and point the loader at the matching libraries:

```bash
PREFIX=/media/nvme/ffmpeg_support_build/FFmpeg-sima/_install   # wherever the build lives
export LD_LIBRARY_PATH="$PREFIX/lib:$LD_LIBRARY_PATH"
"$PREFIX/bin/ffmpeg" -hide_banner -decoders | grep sima
```

To apply the patch by hand instead, see `QUICKSTART.md`. Full option reference: `CAPABILITIES.md`.

### Throttle warnings are expected at rated capacity

At the stream counts in the table below you will see, repeatedly:

```
SiMa hardware decode is not keeping up; throttling input (queue at 4194304 bytes).
```

This is the bounded-queue backpressure working as designed — it is how host memory stays flat
instead of growing until the process is killed. It is informational. Act on it only if throughput
actually falls below your target; the summary line tells you whether it did.

---

## Measured capacity

720p, counting frames actually produced. **Measured against live RTSP cameras**, rebooting the
board and smoke-testing a real hardware transcode before every run (see "Measuring this yourself"):

| workload | 30 fps cameras | basis |
|---|:--:|---|
| 1 decode + 2 encodes (the common VMS shape), **live cameras** | **6** | every camera held 1348 of 1350 frames (99.9 % of the window). With `-num_out_buf 8`, 8 cameras start cleanly and 6 of 8 still hold — above 6 the limit is throughput, not channels |
| 1 decode + 2 encodes, **file input** | **8** | 7200 of 7200 frames, no acquisition failures, with `-num_out_buf 8`. Live cameras cost about two cameras' worth of CPU for RTSP/TCP receive |
| 1 decode + object detection + overlay + 1 encode, live | **4** | 1899 frames/stream = 99 % of the measurement window; 6 cameras = 80 %, 8 = 60 % |

Two things follow directly:

- **A second encode rendition is much cheaper than we previously reported.** Six cameras each
  running one decode and two encodes is 540 frame-operations per second sustained.
- **Detection costs about a third of the camera count** — 6 cameras pass-through against 4 with
  per-frame detection and burnt-in overlay.

> **Withdrawn:** earlier revisions of this document gave a sizing rule of
> `cameras = 240 / (fps x (1 + encodes per camera))`. That rule is **wrong** — it predicts 2.7
> cameras for the 1-decode-2-encode shape that measurably sustains 6. It was derived from
> file-based runs on the previous DevKit that we now know were depressed by two artefacts: an
> expensive seek/loop seam on looped file input, and measuring back-to-back without rebooting.
> Do not size a deployment from it. No throughput ceiling has been found below the channel ceiling.

**Not re-measured on the current board:** the 10 fps and 5 fps columns, and the 1-decode-1-encode
row, all date from the retired DevKit and are quoted in `RESULTS_2026-08-12.md` with that
provenance. Treat them as indicative until re-run.

Separately, the hardware stops accepting new codec channels somewhere between 24 and 32 (a decode
and an encode are each one channel). Throughput is reached first in every configuration above.

---

## Test application: `vms-detector/`

A complete VMS pipeline in ~300 lines, and the reason the frame-access work matters:

```
h264_sima decode → object detection on the ML accelerator → boxes drawn into the
frame → h264_sima encode → file
```

See `vms-detector/README.md`. It also serves as a worked example of the two things that are easy
to get wrong: pipelining decode against encode, and running inference asynchronously so the video
path never blocks on it.

---

## Contents

| path | what it is |
|---|---|
| `sima_ffmpeg_codec.patch` | the complete patch (applies to FFmpeg `6028720d70`) |
| `install.sh` / `test.sh` | one-shot build, and verification |
| `README.md` / `QUICKSTART.md` / `CAPABILITIES.md` | this file, manual install, full option reference |
| `src/` | codec sources, for reading — identical to what the patch installs |
| `vms-detector/` | the end-to-end test application |

## Environment

Modalix DevKit, SDK 2.1.2, Neat core 0.3.0, elements `neatdecoder` / `neatencoder`.
FFmpeg base commit `6028720d70d0f50512c66df43f7c9e05d6797463`, configured with `--enable-sima`.

---

## 2026-08-24 update — SDK 2.1.3 compatibility + decoder start-up watchdog

- **Verified on SDK 2.1.3 / Neat 0.4.0** (in-place OTA from 2.1.2): the codecs work unchanged
  against `neat-gst-plugins 0.4.0` — no rebuild required for the elements interface; this package's
  patch/binaries were rebuilt anyway. Measured on 2.1.3: 6 cameras × (1 decode + 2 encodes) 720p30
  live RTSP all hold full rate (default pool), 8 cameras marginal; CPU load for the same transcode
  work is roughly **half** of 2.1.2.
- **New decoder option `-startup_timeout <s>` (default 10, 0 = off).** Rarely (~1 in 10 concurrent
  live-RTSP starts under load, observed on 2.1.2 and less often on 2.1.3) the shared decode daemon
  accepts a channel and then never returns a frame (`async pushBuffer failed rc=-22
  STATUS_INTERNAL_MALFUNCTION` in `journalctl -u decoder`). Previously the stream sat at 0 fps
  forever and even ignored SIGTERM. Now the codec logs one ERROR line
  (`SiMa decoder start-up watchdog: ...`) and **ends the stream** so a supervisor can restart it.
  Validated: 6-camera live run unaffected (no false trips), watchdog re-arms after a channel
  re-create on seek/loop seams.
