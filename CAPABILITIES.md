# SiMa FFmpeg HW Codec — Capabilities

FFmpeg codecs that drive the SiMa Modalix MLSoC hardware video engine (VCU) through the
shipped, supported GStreamer elements (`neatdecoder` / `neatencoder` → the
`sima_allegro_decode` / `sima_allegro_encode` daemons). **No proprietary SiMa codec library is
linked** — the codecs build against GStreamer dev headers only and use the real production
silicon path.

Verified on a Modalix DevKit: **SDK 2.1.2 / Neat 0.3.0 AND SDK 2.1.3 / Neat 0.4.0** (identical behavior, no rebuild), FFmpeg 8.0.git (libavcodec 62).

---

## 1. Codecs provided

Four codecs are registered in `libavcodec`:

| Codec | Type | Standard |
|-------|------|----------|
| `h264_sima` | decoder | H.264 / AVC |
| `hevc_sima` | decoder | H.265 / HEVC |
| `h264_sima` | encoder | H.264 / AVC |
| `hevc_sima` | encoder | H.265 / HEVC |

They appear in `ffmpeg -decoders | grep sima` and `ffmpeg -encoders | grep sima`.

---

## 2. Decode

- **Input codecs:** H.264 and H.265/HEVC elementary streams.
- **Sources:** any FFmpeg demuxer — local files (mp4/mkv/ts/…) **and live RTSP/RTP** (SPS/PPS
  is re-inserted before every IDR via `config-interval=-1`, so mid-stream RTSP join works).
- **Output pixel format:** `NV12` (default) or `YUV420P` (`-out_fmt yuv420p`).
- **Resolutions:** validated 320×240, 352×288, 640×360, 640×480, 704×576, 1280×720,
  1920×1080; the VCU supports up to 4K.
- **Element selection:** auto — `neatdecoder` only. On SDK 3.x / Neat 0.6 the Neat GStreamer
  plugins live in `/usr/lib/aarch64-linux-gnu/neat/gst-plugins`, outside GStreamer's default
  search path; the codecs register that directory themselves at init
  (`SIMA_NEAT_GST_PLUGIN_DIR` overrides it), so no `GST_PLUGIN_PATH` is needed. The legacy
  `simaaidecoder` is **never picked automatically** (it has no working decode service on 3.x and
  hung); name it with `-decoder simaaidecoder` only on an old SDK. If `neatdecoder` cannot be
  found the codec fails at init with an error instead of falling back.
- **Failure behaviour:** a hardware fault (pipeline error, or `-stall_timeout` seconds with the
  input queue full and no output) is reported once as an error and the stream then ends; a run
  that decoded nothing exits non-zero (`Conversion failed!`, exit 69). Add `-xerror` to exit
  non-zero on the first error. Pipeline teardown is bounded (5 s), so a wedged element can no
  longer make ffmpeg ignore SIGTERM.

**Decoder options** (`-h decoder=h264_sima`):

| Option | Meaning |
|--------|---------|
| `-out_fmt` | `nv12` (default) or `yuv420p` |
| `-num_out_buf` | **[new]** decoder output pool (`num-buffers`); **default 16**, 0 = element default (30) |
| `-num_ip_buf` | decoder input buffer count (`dec-ip-cnt`); **default 2**, 0 = element default |
| `-memory_opt` | **[new]** internal decoder memory optimisation (`memory-opt`); **default on** |
| `-dec_fps` | **[new]** frame rate presented to the HW decoder when the stream declares none (cameras whose SPS omits VUI timing parse as `framerate=0/1`, which `neatdecoder` rejects as fatal — `sima-neat/core#857`). Only applied when the parsed rate is absent or <= 0; a stream with a real rate keeps it. **default 0 = auto** (container rate if known, else 30) |
| `-flush_in_place` | **[new]** on a seek / `-stream_loop` seam, keep the HW decode channel instead of destroying + recreating it; **default 0 (off)**. The default recreates the channel, which drains the decoder fully so a finite input keeps its last frames, and was verified safe at 10 concurrent looping streams (0 malfunctions). **Setting `1` is not recommended:** on seam-heavy input it measured ~2.4x *worse* (1912 vs 4538-5124 frames over the same window), as well as costing the tail. Note that either way a seek/loop seam is expensive on this build (~13 s per seam) — live sources never seek and are unaffected |
| `-decoder` | GStreamer decode element; empty = auto (`neatdecoder`). The legacy `simaaidecoder` is used only when named here |
| `-stall_timeout` | **[new]** seconds with the input queue full and no decoded frame before the decoder fails with an error instead of waiting. **Default 10**, 0 = never |
| `-queue_bytes` | max compressed bytes buffered toward the HW decoder before input is throttled; bounds host memory when the VCU stalls or is over-subscribed. **Default 4194304**, 0 = unbounded |
| `-packed_out` | emit decoded frames in a single tightly-packed allocation so a downstream SiMa encoder can consume them without a repacking copy. **Default on**; 0 = FFmpeg's padded default layout |
| `-startup_timeout` | **[new]** start-up watchdog: if the decoder produces no frame within this many seconds of channel start, the stream is ended with an error log so the application can retry it (rarely, ~1 in 10 concurrent live-RTSP starts, the shared decode daemon accepts a channel and never delivers a frame; without this the stream sits at 0 fps forever and ignores SIGTERM). **Default 10**, 0 = disabled |
| `-props` | **[new]** arbitrary properties appended verbatim to the decode element, **after** the defaults above so they override (e.g. `"dec-fps=10 decoder-tuning=low-memory memory-opt=true"`; note **do not** set `num-buffers` below 8 — it starves real-time) |
| `-admission_required` | **[new]** require a v2 decoder admission lease before decode start |
| `-admission_group_id` | **[new]** admission lease group UUID |
| `-admission_stream_index` | **[new]** stream index within the admission group |
| `-admission_token_hi` / `-admission_token_lo` | **[new]** 64-bit halves of the admission lease token |

Example:
```bash
ffmpeg -c:v h264_sima -i in.mp4 -f null -
ffmpeg -c:v h264_sima -rtsp_transport tcp -i rtsp://cam/stream out.yuv
```

---

## 3. Encode

- **Output codecs:** H.264 (profiles **baseline / main / high**, default `high`) and
  H.265/HEVC (profile **main**).
- **Input:** raw **NV12** or **I420** (`-pix_fmt nv12|yuv420p`).
- **Rate control:** bitrate via `-b:v`; frame-rate quality target from the input frame rate.
- **Level:** 4.0, 4.1, 4.2, 5.0, 5.1, 5.2 (`-level`).

**Encoder options** (`-h encoder=h264_sima`):

| Option | Meaning |
|--------|---------|
| `-profile` | `baseline`/`main`/`high` (H.264) or `main` (H.265); empty = default |
| `-level` | e.g. `4.1`, `5.0`; empty = element default |
| `-sima_encoder` | GStreamer encode element; empty = auto (`neatencoder`, fed through `neatencoderinput` when present — Neat 0.6 `neatencoder` accepts only NV12 in encoder DMA-BUF surfaces, so system-memory NV12 and I420 are converted there). The legacy `simaaiencoder` is used only when named here |
| `-g` | **[new]** GOP length in frames → `enc-gop-length`. Default unset (element default); FFmpeg's generic default of 12 is not applied |
| `-stall_timeout` | **[new]** seconds with the input queue full and no encoded packet before the encoder fails with an error instead of waiting. **Default 10**, 0 = never |
| `-queue_frames` | max raw frames buffered toward the HW encoder before input is throttled; bounds host memory when the VCU stalls or is over-subscribed. **Default 8**, 0 = unbounded |
| `-zerocopy_in` | hand FFmpeg's frame memory to the HW encoder without a packing copy when the image is already tightly packed. **Default on**; 0 = always copy |

Example:
```bash
ffmpeg -f rawvideo -pix_fmt nv12 -s 1280x720 -r 30 -i in.nv12 \
       -c:v h264_sima -b:v 4M -profile:v main out.mp4
```

---

## 4. Transcode (decode + encode chained)

Full hardware decode → hardware encode in a single pipeline, including live RTSP:
```bash
ffmpeg -c:v h264_sima -rtsp_transport tcp -i rtsp://cam/stream \
       -c:v h264_sima -b:v 4M -profile:v main out.mp4
```

---

## 5. Measured capacity (decode-only path) — **SUPERSEDED for transcode sizing**

> ⚠ For camera/transcode sizing use **README → "Measured capacity"** (2026-08 live-RTSP numbers:
> 6 cameras solid / 8 marginal at 1 decode + 2 encodes, 720p30). The table below is the older
> decode-only sweep and is kept for the per-resolution admission caps only.

The decode path copies frames to CPU/ARM memory; throughput is a fixed **frames-per-second
budget** per resolution, plus a per-stream **admission cap**.

| Resolution | Copy ceiling (fps) | Admission cap | Max streams @10 / 15 / 25 / 30 fps |
|------------|-------------------:|--------------:|-----------------------------------:|
| 320×240    | ~1300 | high | 48+ / 48+ / 44 / 37 |
| 352×288    | ~1000 | high | 48+ / 48+ / 40 / 33 |
| 640×360    | 541   | ~40  | 40 / 37 / 22 / 18 |
| 640×480    | 451   | ~36  | 36 / 30 / 18 / 15 |
| 704×576    | 345   | ~15  | 15 / 15 / 13 / 11 |
| 1280×720   | 157   | 10   | 10 / 10 / 6 / 5 |
| 1920×1080  | ~70   | ~4   | 4 / 4 / 4 / 4 |

Note: the "not keeping up; throttling" warnings can appear once per stream transiently during
multi-stream start-up — that is normal; only a sustained stream of these warnings indicates the
VCU is actually over-subscribed.

Rule of thumb: **max_streams ≈ min(admission_cap, ceiling_fps ÷ target_fps)**. Run ~80% of
these for headroom. **H.265** matches H.264 at ≥720p and is ~0.8× at smaller frames.

---

## 6. Scope / constraints (important)

- **Decode-to-CPU only.** Decoded frames are delivered to ARM (CPU-readable), which is what
  FFmpeg requires. This copy is the throughput ceiling above.
- **Transcode (decode+encode) density & stability.** The decoder ships low-memory-leaning defaults
  (`num-buffers=16 dec-ip-cnt=2 memory-opt=true`; pass `-num_out_buf 8` above ~6 cameras — see README) that keep many streams inside the fixed ~1.8 GB
  CMA pool — without them the `neatdecoder` default (`num-buffers=30`, ~41 MB/720p stream)
  fragments CMA and watchdog-reboots the board. Measured transcode ceiling: **~12 concurrent
  720p streams** (a VCU concurrent-channel limit — flat across 5–10 fps, does not rise with
  lower fps or fewer buffers; `num-buffers` below 8 *starves* real-time). **640×480 → 16.**
  Beyond that, use the Neat zero-copy/CVU path. Full sweep in the stability note.
- **High-density (e.g. 48×720p, or 16×720p@30) is NOT reachable through this FFmpeg path** — it
  needs the Neat zero-copy/CVU graph (frames stay on-chip, feed the MLA). Use the Neat
  application framework for on-chip analytics at that density; use these FFmpeg codecs for
  CPU-side decode/encode/transcode within the capacity table above.
- **Codecs:** H.264 and H.265 only. MPEG-2/MPEG-4 Part 2 are not hardware-decodable on this
  SoC. MJPEG/JPEG are supported by the hardware element but not exposed as FFmpeg codecs in
  this patch.
- **Admission leases:** the codecs implement the lease *bind* side (options above). The lease
  *token* is minted out-of-band by the Neat runtime (`admit_decoder_graph`); the plain FFmpeg
  path uses the daemon's implicit admission and does not require a token.

---

## 7. Authoritative option reference

The tables above are maintained by hand and can drift. The binary is always correct:

```bash
ffmpeg -h decoder=h264_sima
ffmpeg -h encoder=h264_sima
```

## 8. Residual limitation affecting the numbers in this document

Hardware decode does not return its final buffered frames at end-of-input, so any frame count taken
from a finite file is short by roughly 8–47 frames depending on the clip. The loss is strictly at
the tail — no frames are lost mid-stream, and continuous live decoding is unaffected. See
"Residual limitations" in `README.md`.
