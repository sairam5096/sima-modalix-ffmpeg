# vms-detector — a complete VMS pipeline on the FFmpeg path

```
h264_sima decode → object detection on the MLA → boxes drawn into the frame → h264_sima encode → file
```

This is the workload a VMS actually runs: decode the camera, detect something, mark it, and keep
recording. It exists to show the pattern end to end, and to be a load generator you can point at
your own footage.

## Build (on the board)

```bash
./build.sh
```

Needs the patched FFmpeg installed (see `../README.md`), plus the Neat headers and OpenCV that ship
with the SDK. The two non-obvious build flags are already in `build.sh`:

- `-std=c++20` — the Neat headers use `std::span`
- `-DSIMA_WITH_OPENCV` — **required**, or every `cv::Mat` entry point in the Neat headers is
  compiled out and `Tensor::from_cv_mat` appears not to exist

## Run

```bash
export LD_LIBRARY_PATH=/path/to/ffmpeg/_install/lib
export SIMA_ALLOW_INPUTSTREAM_CPU_TO_EV74_COPY=1     # see "Gotchas"

./ffmpeg-vms-detector --streams 4 --fps 30 --secs 60 \
    --src /path/to/camera.mp4 \
    # or live cameras (recommended for any benchmarking; %N expands to 01, 02, …):
    # --src "rtsp://<host>:8554/camera_%N" \
    --model /path/to/yolo26n_toolchain_int8_mpk.tar.gz \
    --save-stream 0 --out-dir /tmp/out
```

It prints frames decoded, inferences submitted, frames encoded, detections, and whether every
stream held realtime. `--save-stream 0` writes stream 0's annotated video so you can watch it;
`-1` saves all, `-99` saves none (use that when benchmarking).

**Read those last two numbers carefully — both are easy to misread:**

- **`realtime` is advisory, and on a live source it under-reports.** It divides total frames by the
  whole wall clock, which includes model load, staggered channel start-up and teardown, and then by
  the stream count — so it is an aggregate/N figure over a window in which not every stream was
  running. A run that genuinely delivered 30 fps per camera routinely prints `NO`. To judge a live
  run, compare **frames per stream** against the measurement window: 1899 frames/stream over a 64 s
  window is 63.3 s of 30 fps video, i.e. realtime.
- **`detections` is not the number of objects found.** It counts decoded box slots, `--top-k` of
  them per inference (50 by default, ~40 non-empty in practice), *before* the `--score` filter that
  decides what is actually drawn. Use it as a smoke test that inference ran, not as an accuracy
  number.
- **Do not benchmark by looping a short file.** A seek/loop seam costs about 13 s on this build, so
  a 15 s clip looped through a 60 s run spends most of the window in seam handling and understates
  throughput roughly 2x. Use live RTSP, or a clip longer than `--secs`.

| option | default | meaning |
|---|---|---|
| `--streams N` | 4 | concurrent cameras |
| `--fps N` | 30 | source frame rate; sets the encoder rate and the realtime threshold |
| `--secs N` | 30 | how long to run |
| `--src PATH` | — | input file, looped to fill the duration |
| `--model PATH` | — | detection model archive (`.tar.gz` mpk) |
| `--score F` | 0.60 | score threshold for drawing (0.50 boxes more distant vehicles) |
| `--infer-every N` | 1 | detect on every Nth frame — raise it to cut inference load |
| `--no-infer` | off | video path only, for an isolation baseline |
| `--no-draw` | off | detect but do not annotate |
| `--packed-out 0\|1`, `--zerocopy-in 0\|1` | 1 | the codec options from the main README |

## Filtering the detections

The int8 YOLO26n output needs filtering before it is worth drawing. Straight from the box decoder at
a 0.45 score threshold, a 720p road scene produced **39 boxes per inference**, and the junk had a
clear signature:

- Scores piled up in a narrow band, **0.503–0.554**, with the *same* value repeating many times
  (`0.509492` six times in one frame) — that is int8 quantisation noise, not confidence.
- The worst artefacts were **class 6 (train)** boxes on a highway, covering **58 %** and **32 %** of
  the frame. NMS never removes these: a box spanning the scene has low IoU with each small box, so
  nothing suppresses it.
- Real vehicles occupied **0.03 %–2.1 %** of the frame; every artefact was **4.5 % or larger**.
  Area separates the two cleanly where score does not.

Raising the score threshold alone does not work — at `--score 0.60` real cars are lost (one vehicle
boxed in a frame containing eight). The filter therefore works on geometry and class as well:

| option | default | what it does |
|---|:--:|---|
| `--score F` | 0.60 | confidence floor, also passed to the model's own decoder |
| `--nms F` | 0.35 | NMS IoU; lower than the 0.5 default to suppress stacked duplicates |
| `--max-area F` | 0.04 | drop boxes larger than this fraction of the frame — this is what removes the whole-scene artefacts |
| `--min-area F` | 0.0002 | drop specks (~184 px at 720p) |
| `--max-ar F` | 8.0 | drop extreme slivers |
| `--classes LIST` | `0,1,2,3,5,7` | COCO ids to keep (person, bicycle, car, motorcycle, bus, truck). `all` disables the allowlist |
| `--dump-boxes N` | 0 | print the first N decoded box sets with score, class and area — use this to pick thresholds for **your** scene rather than inheriting ours |

The summary line reports what each rule removed, so you can tune from evidence:

```
detections 19111 drawn  (dropped: score 0, too-large 1586, too-small 221,
                         sliver 0, degenerate 0, wrong-class 1110)
```

**These defaults were tuned on a highway camera.** A different scene — indoors, close-range, or with
genuinely large objects filling the frame — will need `--max-area` raised and probably a different
class list. Run with `--dump-boxes 2` first and look at the actual distribution.

## Two things it demonstrates

**1. Decode and encode must be pipelined.** A naive loop — decode a frame, encode it, repeat —
pays both latencies serially and reached only 72 fps on one stream. Moving encode to its own thread
behind a bounded queue took the same stream to 97 fps. That is `FrameQueue` in the source.

**2. Inference must not block the video path.** Detection is submitted asynchronously and the
video path draws the most recent result, which is what a real VMS does. Making the video path wait
for each inference caps aggregate throughput at one inference latency and drops it by roughly a
third.

Measured with both in place, 720p, against live RTSP cameras:

| | 30 fps |
|---|:--:|
| cameras sustaining decode + detection + overlay + encode | **4** |

At 4 cameras each stream delivered 1899 frames against a 64 s window — 99 % of realtime. Six
cameras reach 80 % and eight 60 %, so 4 is the supported number.

**Detection is not free.** The same board sustains 6 cameras of pass-through transcoding
(1 decode + 2 encodes each) but only 4 with per-frame detection and a burnt-in overlay — detection
costs roughly a third of the camera count. An earlier revision of this file claimed detection was
"close to free", citing a ~10 % difference; that comparison came from looped-file runs dominated by
seam handling and does not hold. The 10 fps column has not been re-measured on the current board.

## Staying within hardware capacity

The board has a finite number of codec channels, and this application will tell you when it runs
out rather than failing silently. The summary reports how many streams actually started:

```
streams    13 of 16 started  (3 could not start)
```

Channel acquisition is serialised — bringing up a hardware channel builds a GStreamer pipeline
against the codec daemon, and doing that from many threads at once races on shared state. The cost
is only at start-up, but it means a large stream count takes noticeably longer to come up, and
streams whose measurement window has already elapsed are skipped.

**Known limitations:**

- Well above capacity (roughly 20+ concurrent streams), process teardown is occasionally unstable.
- **A run intermittently hangs at start-up on live RTSP** — after the model loads, before any frame,
  leaving a zero-byte output and needing to be killed. It is not specific to this codec build (we
  reproduced it at a similar rate with a second, independent integration of the same elements) and
  the cause is not established. Run benchmarks under a watchdog and discard hung runs.
- "Could not start" reliably indicates the hardware channel limit, but it is **not** the only way a
  stream fails — the hang above produces no message at all, so do not treat a silent run as healthy.

Measured ceiling for this pipeline, 720p, live RTSP: **4 cameras at 30 fps**.

The 10 fps and 5 fps rows previously given here were measured on the retired DevKit using looped
file input, which we now know understates this build by roughly 2x because of seam cost. They have
been removed rather than restated; re-measure against live sources at your target frame rate.

## Gotchas

- **`SIMA_ALLOW_INPUTSTREAM_CPU_TO_EV74_COPY=1` is currently required.** `Model::build()`'s own
  preflight pushes a CPU-backed probe tensor into a device-visible route and fails without it, even
  though every tensor the application then pushes is already EV74-placed. Raised with SiMa.
- **This example converts NV12 → BGR on the CPU before each inference.** It would be better not
  to: the model's preprocess stage accepts NV12 directly
  (`preprocess.color_convert.input_format = PreprocessColorFormat::NV12`), which is how the
  in-graph path works — a hardware decoder feeds NV12 in with no conversion at all. But no public
  `Tensor` constructor accepts NV12 for an application push: `from_cv_mat` and `from_cv_mat_view`
  both report `unsupported pixel format`, and a raw byte tensor tagged NV12 is accepted without
  producing detections. Pass `--nv12-direct 1` to retry that path if a future SDK adds it; it is
  off by default because it currently yields no detections.

- **Model load takes minutes for large models**, and the accelerator is fragile under rapid
  load/unload. Load once at start-up and keep the process alive; do not load per request.
- Boxes are drawn as outlines directly into the NV12 luma plane (~2·(w+h) bytes per box, no colour
  conversion). Cheap, and monochrome by design — colour would need the chroma plane too.
