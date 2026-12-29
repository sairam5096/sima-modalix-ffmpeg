/*
 * SiMa.ai MLSoC hardware video encoder (h264_sima / hevc_sima)
 *
 * Backend: drives the shipped SiMa GStreamer encode element
 *   appsrc(raw NV12/I420) ! <neatencoder|simaaiencoder> ! h264parse|h265parse ! appsink
 * The GStreamer element is the IPC client to the sima_allegro_encode daemon
 * (ZMQ at /tmp/enc-srv-*.ipc) and is the supported silicon encode path. This
 * mirrors the sima_dec.cpp decoder; see that file for the rationale on why we
 * drive the GStreamer element rather than linking the FPGA-only wrapper lib.
 *
 * The encode element is auto-selected (prefer "neatencoder", fall back to
 * "simaaiencoder") and can be overridden with -sima_encoder.
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <queue>
#include <cstdint>
#include <cstring>

#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>

extern "C" {
#include "libavutil/imgutils.h"
#include "libavutil/time.h"
#include "libavutil/frame.h"
#include "libavutil/log.h"
#include "libavutil/mathematics.h"
#include "libavutil/pixfmt.h"
#include "libavcodec/avcodec.h"
#include "libavcodec/codec_internal.h"
#include "libavcodec/encode.h"
#include "sima_enc.h"
}

namespace {

/* Drain bound after EOS, matching the decoder (5s of 100ms idle polls). */
constexpr GstClockTime DRAIN_POLL     = 100 * GST_MSECOND;
constexpr int          DRAIN_MAX_IDLE = 50;

struct SimaEncPriv {
    GstElement *pipeline = nullptr;
    GstAppSrc  *src      = nullptr;
    GstAppSink *sink     = nullptr;

    bool built    = false;
    bool eos_sent = false;

    bool   nv12   = true;   /* input layout: NV12 (else I420)  */
    AVRational fr = { 30, 1 };

    /* High-water mark for the appsrc input queue, in bytes (0 = unbounded).
     * Raw frames are large (1.3 MB at 720p NV12), so an unbounded queue turns a
     * stalled/over-subscribed hardware encoder into unbounded HOST memory growth
     * and eventually an OOM. Set from the frame size at build time. */
    guint64 queue_max = 0;
    bool    hw_warned = false;   /* log the "not keeping up" warning once */
    int64_t stall_since_us = 0;  /* see stall_expired(); 0 = not stalled  */
    bool    failed         = false; /* fatal error reported; stream is ended */
    uint64_t packets_out   = 0;  /* encoded packets pulled from the element */
    bool    ts_source_logged = false; /* report the timestamp source once      */
    bool    zc_logged = false;   /* report the input path (wrap/copy) once     */
    int64_t last_pts = AV_NOPTS_VALUE; /* enforce strictly increasing output   */

    /* The GStreamer encode element does not propagate input PTS to its output
     * buffers. This HW encoder is 1:1 and in presentation order (no B-frames),
     * so we carry input PTS in a FIFO and stamp output packets in order. */
    std::queue<int64_t> in_pts;
};

constexpr AVRational GST_TB = { 1, GST_SECOND };

/* Stop and release a pipeline without risking a hang. A wedged element can
 * block set_state(NULL) forever (its streaming thread never returns), and since
 * fftools closes codecs on SIGTERM too, that made the whole process ignore
 * SIGTERM. Run the stop on a helper thread and wait at most TEARDOWN_WAIT; if
 * it has not finished by then, abandon the pipeline (the helper keeps its
 * references) so the caller can carry on and the process can exit — the OS
 * reclaims everything at exit. Returns false when the pipeline was abandoned. */
constexpr int TEARDOWN_WAIT_MS = 5000;
bool stop_pipeline_bounded(GstElement *pipeline, GstAppSrc *src, GstAppSink *sink)
{
    struct Done { std::mutex m; std::condition_variable cv; bool done = false; };
    auto st = std::make_shared<Done>();
    std::thread([st, pipeline, src, sink] {
        gst_element_set_state(pipeline, GST_STATE_NULL);
        if (src)  gst_object_unref(src);
        if (sink) gst_object_unref(sink);
        gst_object_unref(pipeline);
        std::lock_guard<std::mutex> l(st->m);
        st->done = true;
        st->cv.notify_all();
    }).detach();
    std::unique_lock<std::mutex> l(st->m);
    return st->cv.wait_for(l, std::chrono::milliseconds(TEARDOWN_WAIT_MS),
                           [&] { return st->done; });
}

/* Stall watchdog. stall_since_us is set when the input queue is found full
 * with no output, and cleared by any output or by the queue draining; if it
 * stays set for stall_timeout seconds the channel is wedged and we FAIL with an
 * error rather than trickling one more input in every few seconds (which looks
 * like a hang to the caller). Live-input gaps cannot trip it: the queue is
 * empty during a gap. */
bool stall_expired(AVCodecContext *avctx, int64_t &stall_since_us, int timeout_s,
                   const char *what)
{
    const int64_t now = av_gettime_relative();
    if (!stall_since_us)
        stall_since_us = now;
    if (timeout_s <= 0 || now - stall_since_us < (int64_t)timeout_s * 1000000)
        return false;
    av_log(avctx, AV_LOG_ERROR,
           "SiMa hardware %s produced no output for %d s with input queued; "
           "failing instead of waiting (raise -stall_timeout, or 0 to disable)\n",
           what, timeout_s);
    return true;
}

inline bool tb_ok(const AVRational &tb) { return tb.num > 0 && tb.den > 0; }

/* Neat >= 0.6 (SDK 3.x) installs neatdecoder / neatencoder / neatencoderinput in
 * /usr/lib/<triplet>/neat/gst-plugins, which is NOT on GStreamer's default
 * search path. Without this the auto-pick could not see them and fell back to
 * the legacy simaai* elements, which have no working codec service on 3.x and
 * hang. Scan the Neat directory once at init (SIMA_NEAT_GST_PLUGIN_DIR
 * overrides the location; GST_PLUGIN_PATH keeps working as before). */
void register_neat_plugins()
{
    GstElementFactory *f = gst_element_factory_find("neatencoder");
    if (f) { gst_object_unref(f); return; }          /* already visible */
    GstRegistry *reg = gst_registry_get();
    const char *env = g_getenv("SIMA_NEAT_GST_PLUGIN_DIR");
    const char *dirs[] = { env,
                           "/usr/lib/aarch64-linux-gnu/neat/gst-plugins",
                           "/usr/lib/neat/gst-plugins" };
    for (const char *d : dirs)
        if (d && *d && g_file_test(d, G_FILE_TEST_IS_DIR))
            gst_registry_scan_path(reg, d);
}

void ensure_gst_init()
{
    static std::once_flag once;
    std::call_once(once, []{ gst_init(nullptr, nullptr); register_neat_plugins(); });
}

bool have_element(const char *name)
{
    GstElementFactory *f = gst_element_factory_find(name);
    if (f) { gst_object_unref(f); return true; }
    return false;
}

const char *pick_encoder_element(AVCodecContext *avctx, SimaEncContext *ctx)
{
    auto have = [](const char *name) -> bool {
        GstElementFactory *f = gst_element_factory_find(name);
        if (f) { gst_object_unref(f); return true; }
        return false;
    };
    if (ctx->encoder_element && ctx->encoder_element[0]) {
        if (have(ctx->encoder_element))
            return ctx->encoder_element;
        av_log(avctx, AV_LOG_ERROR, "requested encode element '%s' not found\n",
               ctx->encoder_element);
        return nullptr;
    }
    /* neatencoder is the working element on every Neat SDK. The legacy
     * simaaiencoder is never picked automatically; name it with
     * -sima_encoder simaaiencoder to force it on an old SDK. */
    if (have("neatencoder"))
        return "neatencoder";
    av_log(avctx, AV_LOG_ERROR,
           "neatencoder not found. Install the Neat runtime (sima-neat) or point "
           "SIMA_NEAT_GST_PLUGIN_DIR / GST_PLUGIN_PATH at its gst-plugins "
           "directory (e.g. /usr/lib/aarch64-linux-gnu/neat/gst-plugins).\n");
    return nullptr;
}

bool pipeline_errored(AVCodecContext *avctx, SimaEncPriv *p)
{
    if (!p->pipeline)
        return false;
    GstBus *bus = gst_element_get_bus(p->pipeline);
    if (!bus)
        return false;
    bool err = false;
    GstMessage *msg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
    if (msg) {
        GError *gerr = nullptr;
        gchar *dbg = nullptr;
        gst_message_parse_error(msg, &gerr, &dbg);
        av_log(avctx, AV_LOG_ERROR, "gstreamer pipeline error: %s (%s)\n",
               gerr ? gerr->message : "?", dbg ? dbg : "");
        if (gerr) g_error_free(gerr);
        g_free(dbg);
        gst_message_unref(msg);
        err = true;
    }
    gst_object_unref(bus);
    return err;
}

/* Forward declaration: build_pipeline unwinds through teardown so a
 * half-built pipeline never outlives a failed start. */
void teardown(SimaEncPriv *p);

int build_pipeline(AVCodecContext *avctx, SimaEncContext *ctx, SimaEncPriv *p)
{
    const int w = avctx->width;
    const int h = avctx->height;
    if (w <= 0 || h <= 0) {
        av_log(avctx, AV_LOG_ERROR, "encoder requires known width/height\n");
        return AVERROR(EINVAL);
    }

    const char *elem = pick_encoder_element(avctx, ctx);
    if (!elem)
        return AVERROR(ENOSYS);

    const bool hevc      = (avctx->codec_id == AV_CODEC_ID_HEVC);
    const char *media    = hevc ? "video/x-h265" : "video/x-h264";
    const char *parser   = hevc ? "h265parse"    : "h264parse";
    const char *enc_type = hevc ? "h265"         : "h264";

    p->nv12 = (avctx->pix_fmt != AV_PIX_FMT_YUV420P);
    const char *raw_fmt = p->nv12 ? "NV12" : "I420";

    /* neatencoder (Neat 0.6 / SDK 3.x) only accepts NV12 in encoder DMA-BUF
     * surfaces; system-memory input fails with "Encoder requires standard
     * DMA-BUF memory" and I420 is refused. Neat's own graphs put
     * neatencoderinput in front of it, which converts system-memory NV12 / I420
     * into encoder NV12 surfaces, so do the same whenever it is available. */
    const bool use_encin = strcmp(elem, "neatencoder") == 0 &&
                           have_element("neatencoderinput");
    const char *encin   = use_encin
        ? "neatencoderinput name=encin ! video/x-raw,format=NV12 ! " : "";
    const char *enc_fmt = (use_encin || p->nv12) ? "NV12" : "YUV420P";

    /* framerate: prefer avctx->framerate, else invert time_base, else 30. */
    if (avctx->framerate.num > 0 && avctx->framerate.den > 0)
        p->fr = avctx->framerate;
    else if (avctx->time_base.num > 0 && avctx->time_base.den > 0)
        p->fr = av_inv_q(avctx->time_base);
    else
        p->fr = (AVRational){ 30, 1 };

    /* Under -fps_mode passthrough/vfr, avctx->time_base is the filter link
     * timebase (1/90000 for mpegts/RTSP, 1/1000000 via AV_TIME_BASE_Q), not a
     * frame period. Inverting it yields 90000 fps and destroys rate control, so
     * reject anything outside a plausible video range. */
    if (p->fr.num <= 0 || p->fr.den <= 0 ||
        av_q2d(p->fr) > 1000.0 || av_q2d(p->fr) < 1.0) {
        av_log(avctx, AV_LOG_WARNING,
               "implausible frame rate %d/%d derived from time_base; using 30\n",
               p->fr.num, p->fr.den);
        p->fr = (AVRational){ 30, 1 };
    }

    const int kbps = avctx->bit_rate > 0 ? (int)(avctx->bit_rate / 1000) : 4000;
    const int fps  = p->fr.den > 0 ? (p->fr.num + p->fr.den / 2) / p->fr.den : 30;

    /* default profile: high for h264, main for hevc (the only HEVC option). */
    const char *profile = (ctx->profile && ctx->profile[0]) ? ctx->profile
                          : (hevc ? "main" : "high");
    gchar *lvl = (ctx->level && ctx->level[0])
        ? g_strdup_printf(" enc-level=%s", ctx->level) : g_strdup("");
    /* The encode element's input queue defaults to 30/15 buffers. At 720p NV12
     * that is a meaningful slice of the fixed ~1.8 GB CMA pool per stream, and
     * measurement shows 8/4 costs nothing in throughput (17.5 -> 17.4 fps per
     * stream across 8 concurrent streams) while returning ~5.6 MB per stream.
     * On a board where camera count is limited by CMA, that is free capacity.
     * Emitted BEFORE the caller's own props so -enc_props still overrides. */
    const bool caller_sets_queue =
        ctx->extra_props && strstr(ctx->extra_props, "ip-queue-");
    gchar *qtune = caller_sets_queue
        ? g_strdup("")
        : g_strdup(" ip-queue-max-buffers=8 ip-queue-min-buffers=4");

    /* -g -> exact GOP length (frames). Unset (-1) keeps the element default. */
    gchar *gop = avctx->gop_size > 0
        ? g_strdup_printf(" enc-gop-length=%d", avctx->gop_size) : g_strdup("");

    /* Caller-supplied element properties, appended last so they override. */
    gchar *xprops = (ctx->extra_props && ctx->extra_props[0])
        ? g_strdup_printf(" %s", ctx->extra_props) : g_strdup("");

    gchar *desc = g_strdup_printf(
        "appsrc name=src is-live=false block=false max-bytes=0 format=time "
            "do-timestamp=false caps=video/x-raw,format=%s,width=%d,height=%d,"
            "framerate=%d/%d ! "
        "%s%s name=enc enc-type=%s enc-fmt=%s enc-width=%d enc-height=%d "
            "enc-bitrate=%d enc-frame-rate=%d enc-profile=%s%s%s%s%s ! "
        "%s ! "
        "appsink name=sink sync=false max-buffers=8 drop=false "
            "caps=%s,stream-format=byte-stream",
        raw_fmt, w, h, p->fr.num, p->fr.den,
        encin, elem, enc_type, enc_fmt, w, h, kbps, fps, profile, lvl, gop, qtune, xprops,
        parser, media);
    g_free(lvl);
    g_free(gop);
    g_free(qtune);
    g_free(xprops);

    GError *gerr = nullptr;
    p->pipeline = gst_parse_launch(desc, &gerr);
    if (!p->pipeline) {
        av_log(avctx, AV_LOG_ERROR, "failed to build encode pipeline (%s): %s\n",
               gerr ? gerr->message : "?", desc);
        if (gerr) g_error_free(gerr);
        g_free(desc);
        return AVERROR_EXTERNAL;
    }
    if (gerr) g_error_free(gerr);
    av_log(avctx, AV_LOG_VERBOSE, "SiMa encode pipeline: %s\n", desc);
    g_free(desc);

    p->src  = GST_APP_SRC (gst_bin_get_by_name(GST_BIN(p->pipeline), "src"));
    p->sink = GST_APP_SINK(gst_bin_get_by_name(GST_BIN(p->pipeline), "sink"));
    if (!p->src || !p->sink) {
        av_log(avctx, AV_LOG_ERROR, "could not retrieve appsrc/appsink\n");
        teardown(p);
        return AVERROR_EXTERNAL;
    }

    /* Bound the input queue to ~queue_frames raw frames. appsrc's own max-bytes
     * cannot enforce this for us: with block=false it only emits "enough-data"
     * and queues the buffer anyway, so the limit is applied in
     * ff_sima_enc_receive_packet() (it stops accepting new frames above the mark
     * and blocks on output instead, which back-pressures the whole ffmpeg
     * pipeline). Without it, a stalled or over-subscribed hardware encoder grows
     * host memory without limit until the process is OOM-killed. */
    if (ctx->queue_frames > 0) {
        const int64_t fsz = av_image_get_buffer_size(
            p->nv12 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P, w, h, 1);
        if (fsz > 0)
            p->queue_max = (guint64)fsz * (guint64)ctx->queue_frames;
        av_log(avctx, AV_LOG_VERBOSE,
               "SiMa encode input queue bound: %d frames (%llu bytes)\n",
               ctx->queue_frames, (unsigned long long)p->queue_max);
    }

    if (gst_element_set_state(p->pipeline, GST_STATE_PLAYING) ==
        GST_STATE_CHANGE_FAILURE) {
        av_log(avctx, AV_LOG_ERROR, "failed to set encode pipeline PLAYING\n");
        teardown(p);
        return AVERROR_EXTERNAL;
    }
    p->built = true;
    av_log(avctx, AV_LOG_VERBOSE, "SiMa %s encode via %s%s (%dx%d %s %dkbps @%dfps %s)\n",
           hevc ? "HEVC" : "H.264", use_encin ? "neatencoderinput + " : "", elem,
           w, h, raw_fmt, kbps, fps, profile);
    return 0;
}

/* Release the AVFrame reference a wrapped (zero-copy) GstBuffer was holding. */
void unref_held_frame(gpointer data)
{
    AVFrame *held = (AVFrame *)data;
    av_frame_free(&held);
}

/* Push one raw AVFrame into appsrc as a tightly-packed buffer (+ video meta).
 *
 * Fast path: when FFmpeg's own image is already tightly packed and contiguous
 * (the common case for 64-aligned widths such as 1280 and 1920), the AVFrame's
 * memory is handed to the element directly and the AVFrame is kept referenced
 * for the buffer's lifetime, saving a full-frame memcpy per frame per encoder.
 * Otherwise the packing copy below is still required. */
int feed_frame(AVCodecContext *avctx, SimaEncPriv *p, const AVFrame *frame)
{
    SimaEncContext *ctx = (SimaEncContext *)avctx->priv_data;
    const int w = frame->width, h = frame->height;
    const gsize y_sz = (gsize)w * h;
    const gsize c_sz = p->nv12 ? (gsize)w * (h / 2)        /* interleaved UV */
                               : (gsize)(w / 2) * (h / 2); /* per chroma plane */
    const gsize total = p->nv12 ? y_sz + c_sz : y_sz + 2 * c_sz;

    gsize off[3]; gint stride[3]; guint n_planes;
    if (p->nv12) {
        n_planes = 2; off[0] = 0; off[1] = y_sz; stride[0] = w; stride[1] = w;
    } else {
        n_planes = 3; off[0] = 0; off[1] = y_sz; off[2] = y_sz + c_sz;
        stride[0] = w; stride[1] = w / 2; stride[2] = w / 2;
    }

    /* Wrappable only if every plane's stride equals its packed row length and
     * the planes sit back to back, so the element sees the exact same bytes it
     * would have seen after the copy. */
    bool wrappable = ctx->zerocopy_in && frame->buf[0] &&
                     frame->linesize[0] == stride[0] &&
                     frame->linesize[1] == stride[1] &&
                     frame->data[1] == frame->data[0] + off[1];
    if (wrappable && !p->nv12)
        wrappable = frame->linesize[2] == stride[2] &&
                    frame->data[2] == frame->data[0] + off[2];

    GstBuffer *buf = nullptr;

    if (wrappable) {
        AVFrame *held = av_frame_alloc();
        if (held && av_frame_ref(held, frame) == 0) {
            buf = gst_buffer_new();
            gst_buffer_append_memory(
                buf, gst_memory_new_wrapped(GST_MEMORY_FLAG_READONLY,
                                            frame->data[0], total, 0, total,
                                            held, unref_held_frame));
        } else if (held) {
            av_frame_free(&held);   /* fall through to the copy path */
        }
    }

    if (!buf) {
        buf = gst_buffer_new_allocate(nullptr, total, nullptr);
        if (!buf)
            return AVERROR(ENOMEM);

        GstMapInfo mi;
        if (!gst_buffer_map(buf, &mi, GST_MAP_WRITE)) {
            gst_buffer_unref(buf);
            return AVERROR(ENOMEM);
        }

        /* copy planes from frame strides into packed (stride == width) layout */
        auto pack = [&](uint8_t *dst, const uint8_t *src, int src_stride,
                        int row_bytes, int rows) {
            for (int r = 0; r < rows; r++)
                memcpy(dst + (size_t)r * row_bytes, src + (size_t)r * src_stride, row_bytes);
        };
        pack(mi.data + off[0], frame->data[0], frame->linesize[0], stride[0], h);
        pack(mi.data + off[1], frame->data[1], frame->linesize[1], stride[1], h / 2);
        if (!p->nv12)
            pack(mi.data + off[2], frame->data[2], frame->linesize[2], stride[2], h / 2);
        gst_buffer_unmap(buf, &mi);
        wrappable = false;
    }

    if (!p->zc_logged) {
        p->zc_logged = true;
        av_log(avctx, AV_LOG_VERBOSE, "SiMa encode input: %s\n",
               wrappable ? "wrapping FFmpeg frames (no host copy)"
                         : ctx->zerocopy_in
                               ? "copying (frame not packed/contiguous)"
                               : "copying (zerocopy_in=0)");
    }

    /* Declare the exact layout so the element interprets the buffer correctly
     * regardless of width alignment. */
    gst_buffer_add_video_meta_full(
        buf, GST_VIDEO_FRAME_FLAG_NONE,
        p->nv12 ? GST_VIDEO_FORMAT_NV12 : GST_VIDEO_FORMAT_I420,
        w, h, n_planes, off, stride);

    if (tb_ok(avctx->time_base) && frame->pts != AV_NOPTS_VALUE)
        GST_BUFFER_PTS(buf) = av_rescale_q(frame->pts, avctx->time_base, GST_TB);
    if (p->fr.num > 0)
        GST_BUFFER_DURATION(buf) =
            av_rescale_q(1, av_inv_q(p->fr), GST_TB);

    p->in_pts.push(frame->pts);   /* matched to the next output packet, in order */

    GstFlowReturn fr = gst_app_src_push_buffer(p->src, buf); /* takes ownership */
    if (fr != GST_FLOW_OK) {
        av_log(avctx, AV_LOG_ERROR, "appsrc push failed: %s\n", gst_flow_get_name(fr));
        return AVERROR_EXTERNAL;
    }
    return 0;
}

/* Copy one encoded GstSample into the AVPacket. */
int fill_packet(AVCodecContext *avctx, SimaEncPriv *p, GstSample *sample, AVPacket *pkt)
{
    GstBuffer *buf = gst_sample_get_buffer(sample);
    if (!buf)
        return AVERROR_EXTERNAL;

    GstMapInfo mi;
    if (!gst_buffer_map(buf, &mi, GST_MAP_READ))
        return AVERROR_EXTERNAL;

    int ret = ff_get_encode_buffer(avctx, pkt, (int64_t)mi.size, 0);
    if (ret >= 0)
        memcpy(pkt->data, mi.data, mi.size);
    gst_buffer_unmap(buf, &mi);
    if (ret < 0)
        return ret;

    /* Stamp PTS/DTS on the output packet.
     *
     * PREFER the encoder buffer's own timestamp. The input FIFO below is only a
     * fallback, because it assumes a strict 1:1 in-order correspondence between
     * frames pushed and packets emitted. When that slips (the element coalescing,
     * dropping, or emitting a header packet), every later packet takes the wrong
     * PTS and output timestamps drift. FFmpeg's constant-frame-rate logic then sees
     * irregular timestamps and silently discards ~2/3 of frames when muxing to a
     * container — measured 338 vs 1137 frames over the same 30 s transcode.
     *
     * Keep the FIFO drained in lockstep either way, so the fallback stays aligned
     * if the element ever stops providing timestamps mid-stream. */
    int64_t fifo_pts = AV_NOPTS_VALUE;
    if (!p->in_pts.empty()) {
        fifo_pts = p->in_pts.front();
        p->in_pts.pop();
    }

    int64_t pts = AV_NOPTS_VALUE;
    const GstClockTime bpts = GST_BUFFER_PTS(buf);
    if (tb_ok(avctx->time_base) && GST_CLOCK_TIME_IS_VALID(bpts))
        pts = av_rescale_q((int64_t)bpts, GST_TB, avctx->time_base);
    if (pts == AV_NOPTS_VALUE)
        pts = fifo_pts;

    if (!p->ts_source_logged) {
        p->ts_source_logged = true;
        av_log(avctx, AV_LOG_VERBOSE, "SiMa encode timestamps: %s\n",
               GST_CLOCK_TIME_IS_VALID(bpts) ? "from encoder buffers"
                                             : "from input FIFO (element carries none)");
    }

    /* Guard against a non-monotonic run reaching the muxer, which stalls it. */
    if (pts != AV_NOPTS_VALUE && p->last_pts != AV_NOPTS_VALUE && pts <= p->last_pts)
        pts = p->last_pts + 1;
    if (pts != AV_NOPTS_VALUE)
        p->last_pts = pts;

    pkt->pts = pts;
    pkt->dts = pts;   /* HW encoder emits in presentation order; no reordering */

    if (!GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT))
        pkt->flags |= AV_PKT_FLAG_KEY;
    return 0;
}

/* Pull one encoded packet. 0 = got it, EAGAIN = none yet, EOF = drained, <0 err. */
int pull_packet(AVCodecContext *avctx, SimaEncPriv *p, AVPacket *pkt,
                GstClockTime timeout)
{
    GstSample *sample = gst_app_sink_try_pull_sample(p->sink, timeout);
    if (sample) {
        p->stall_since_us = 0;
        p->packets_out++;
        int ret = fill_packet(avctx, p, sample, pkt);
        gst_sample_unref(sample);
        return ret;
    }
    if (gst_app_sink_is_eos(p->sink))
        return AVERROR_EOF;
    if (pipeline_errored(avctx, p))
        return AVERROR_EXTERNAL;
    return AVERROR(EAGAIN);
}

int drain_pull(AVCodecContext *avctx, SimaEncPriv *p, AVPacket *pkt)
{
    int idle = 0;
    for (;;) {
        int ret = pull_packet(avctx, p, pkt, DRAIN_POLL);
        if (ret != AVERROR(EAGAIN))
            return ret;
        if (pipeline_errored(avctx, p))
            return AVERROR_EXTERNAL;
        if (++idle >= DRAIN_MAX_IDLE) {
            if (p->packets_out == 0) {
                av_log(avctx, AV_LOG_ERROR,
                       "SiMa encoder produced no packets at all; failing (check the "
                       "encode element and the codec service)\n");
                return AVERROR_EXTERNAL;
            }
            av_log(avctx, AV_LOG_WARNING,
                   "no encoded output for %d ms while draining; ending stream\n",
                   (int)(DRAIN_MAX_IDLE * 100));
            return AVERROR_EOF;
        }
    }
}

void teardown(SimaEncPriv *p)
{
    if (p->pipeline && !stop_pipeline_bounded(p->pipeline, p->src, p->sink))
        av_log(nullptr, AV_LOG_ERROR,
               "SiMa encode pipeline did not stop within %d ms; abandoning it so "
               "the process can exit\n", TEARDOWN_WAIT_MS);
    p->pipeline = nullptr;
    p->src = nullptr;
    p->sink = nullptr;
    p->built = false;
    p->eos_sent = false;
}

} /* anonymous namespace */

/* ---- FFmpeg entry points --------------------------------------------- */

int ff_sima_enc_init(AVCodecContext *avctx)
{
    SimaEncContext *ctx = (SimaEncContext *)avctx->priv_data;
    ensure_gst_init();

    SimaEncPriv *p = new (std::nothrow) SimaEncPriv;
    if (!p)
        return AVERROR(ENOMEM);
    ctx->priv = p;

    /* Dimensions and pix_fmt are known at init for encoders -> build now. */
    return build_pipeline(avctx, ctx, p);
}

static int receive_packet_impl(AVCodecContext *avctx, AVPacket *pkt);

/* Report a hardware fault ONCE, then end the stream (EOF) so ffmpeg finishes
 * instead of feeding every remaining frame into a dead channel. */
int ff_sima_enc_receive_packet(AVCodecContext *avctx, AVPacket *pkt)
{
    SimaEncContext *ctx = (SimaEncContext *)avctx->priv_data;
    SimaEncPriv *p = (SimaEncPriv *)ctx->priv;
    if (p && p->failed)
        return AVERROR_EOF;
    int ret = receive_packet_impl(avctx, pkt);
    if (ret == AVERROR_EXTERNAL && p) {
        p->failed = true;
        av_log(avctx, AV_LOG_ERROR,
               "SiMa hardware encode failed; ending this stream\n");
    }
    return ret;
}

static int receive_packet_impl(AVCodecContext *avctx, AVPacket *pkt)
{
    SimaEncContext *ctx = (SimaEncContext *)avctx->priv_data;
    SimaEncPriv *p = (SimaEncPriv *)ctx->priv;
    int ret;

    /* 1) Return an already-encoded packet, if any. */
    if (p->built) {
        ret = pull_packet(avctx, p, pkt, 0);
        if (ret != AVERROR(EAGAIN))
            return ret;
    }

    /* 2) Draining: input flushed, block for remaining packets. */
    if (p->eos_sent)
        return drain_pull(avctx, p, pkt);

    /* 2b) Backpressure. If the hardware encoder is not draining our input queue,
     * do NOT accept another frame — block for output instead. Leaving the frame
     * in ffmpeg's internal buffer makes the next avcodec_send_frame() return
     * EAGAIN, which stalls the transcode loop upstream: that is real
     * backpressure. Accepting frames regardless (the previous behaviour, with an
     * unbounded appsrc) turns a stalled encoder into unbounded host memory growth
     * and an eventual OOM kill — at 720p NV12 every queued frame is ~1.3 MB. */
    if (p->built && p->queue_max) {
        int waited = 0;
        while (gst_app_src_get_current_level_bytes(p->src) >= p->queue_max) {
            if (!p->hw_warned) {
                p->hw_warned = true;
                av_log(avctx, AV_LOG_WARNING,
                       "SiMa hardware encode is not keeping up; throttling input "
                       "(queue at %d frames). Too many concurrent codec channels "
                       "or too high an aggregate frame rate for the VCU.\n",
                       ctx->queue_frames);
            }
            /* Block on output. Returning a packet (or an error) is safe;
             * returning EAGAIN would NOT be: declining input without consuming
             * the frame already handed to avcodec makes the next
             * avcodec_send_frame() return EAGAIN, which fftools reports as
             * "Error submitting frame to the encoder" and aborts. So if the wait
             * yields nothing we fall through and accept the frame — the time
             * spent waiting is itself the backpressure. */
            ret = pull_packet(avctx, p, pkt, DRAIN_POLL);
            if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
                return ret;
            if (pipeline_errored(avctx, p))
                return AVERROR_EXTERNAL;
            if (stall_expired(avctx, p->stall_since_us, ctx->stall_timeout, "encode"))
                return AVERROR_EXTERNAL;
            if (++waited >= DRAIN_MAX_IDLE)
                break;                    /* HW may be wedged; don't hang here */
        }
        if (gst_app_src_get_current_level_bytes(p->src) < p->queue_max)
            p->stall_since_us = 0;        /* queue drained: the channel is moving */
    }

    /* 3) Pull one input frame and feed it. */
    AVFrame *frame = av_frame_alloc();
    if (!frame)
        return AVERROR(ENOMEM);
    ret = ff_encode_get_frame(avctx, frame);
    if (ret == AVERROR_EOF) {
        av_frame_free(&frame);
        gst_app_src_end_of_stream(p->src);
        p->eos_sent = true;
        return drain_pull(avctx, p, pkt);   /* block; never EAGAIN while flushing */
    } else if (ret == AVERROR(EAGAIN)) {
        av_frame_free(&frame);
        return AVERROR(EAGAIN);
    } else if (ret < 0) {
        av_frame_free(&frame);
        return ret;
    }

    ret = feed_frame(avctx, p, frame);
    av_frame_free(&frame);
    if (ret < 0)
        return ret;

    /* Opportunistically return a packet if one is ready, else ask for more. */
    ret = pull_packet(avctx, p, pkt, 0);
    return ret == AVERROR_EOF ? AVERROR(EAGAIN) : ret;
}

int ff_sima_enc_close(AVCodecContext *avctx)
{
    SimaEncContext *ctx = (SimaEncContext *)avctx->priv_data;
    SimaEncPriv *p = (SimaEncPriv *)ctx->priv;
    if (!p)
        return 0;
    teardown(p);
    delete p;
    ctx->priv = nullptr;
    return 0;
}
