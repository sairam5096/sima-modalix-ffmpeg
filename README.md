# SiMa Modalix hardware video codecs for FFmpeg

Adds `h264_sima` and `hevc_sima` to FFmpeg as both **decoders** and **encoders**, so ordinary FFmpeg
command lines use the video hardware on a [SiMa.ai](https://sima.ai) Modalix board:

```bash
ffmpeg -c:v h264_sima -i rtsp://camera/stream -c:v h264_sima -b:v 3M -f mpegts out.ts
```

It is a patch against a pinned FFmpeg commit plus the codec sources it adds, a one-shot installer,
and a worked example application.

It also adds two frame-rate controls the stock decoder lacks: **`-dec_fps`** lets cameras that
declare no frame rate (`framerate=0/1`) decode at all, and **`-out_fps N`** caps the decoded-output
rate by dropping frames at the source — decimating a 30 fps camera to, say, 5 fps for inference
*without* a downstream `videorate` buffering decoded frames into the CMA pool:

```bash
ffmpeg -c:v h264_sima -out_fps 5 -i rtsp://camera/stream -c:v h264_sima -f mpegts out.ts
```

See [CODEC.md](CODEC.md) for both.

| | |
|---|---|
| `sima_ffmpeg_codec.patch` | the complete patch — applies to FFmpeg `6028720d70` |
| `install.sh` / `test.sh` | fetch, patch, build; then verify encode/decode/transcode/HEVC |
| `src/` | the codec sources, for reading — identical to what the patch installs |
| `CODEC.md` | full documentation: options, buffer sizing, measured capacity, limitations |
| `CAPABILITIES.md` | complete option reference |
| `QUICKSTART.md` | applying the patch by hand |
| `vms-detector/` | end-to-end example: decode → object detection on the MLA → overlay → encode |

## Start here

```bash
./install.sh     # fetches FFmpeg at the pinned commit, applies the patch, builds to a local prefix
./test.sh        # verifies encode, decode, transcode, HEVC round-trip
```

**SDK 3.x / Neat 0.6:** supported as-is — the codecs find the Neat GStreamer plugins on their own
(they moved to `/usr/lib/aarch64-linux-gnu/neat/gst-plugins`), always use `neatdecoder` /
`neatencoder` (the encoder is fed through `neatencoderinput`, which 0.6 requires), and exit with an
error instead of hanging when the hardware path stalls. Verified on 3.0.0 + Neat 0.6.0:
`test.sh` 5/5. See [CAPABILITIES.md](CAPABILITIES.md) for `-stall_timeout` and `-g`.

`install.sh` does not touch a system FFmpeg. Read **[CODEC.md](CODEC.md)** next — it covers the
options that matter, how to size buffers for multi-camera work, measured capacity, and the residual
limitations you should know about before deploying.

## What this is and is not

This is an integration layer written against the public GStreamer elements that ship with the SiMa
Neat runtime (`neatdecoder` / `neatencoder`). It is **not** a SiMa product, is not affiliated with or
endorsed by SiMa.ai, and contains none of their source. You need a Modalix board with the Neat
runtime installed for it to do anything.

Two behaviours here are workarounds for issues in the underlying elements rather than fixes:
cameras that declare no frame rate, and the seek/loop seam cost. Both are documented in
[CODEC.md](CODEC.md) with the upstream issue where relevant.

## Licence

**LGPL-2.1-or-later**, the same terms as the FFmpeg source it patches. Every source file in `src/`
carries the FFmpeg LGPL header. See [LICENSE](LICENSE).
