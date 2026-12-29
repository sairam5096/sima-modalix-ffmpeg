/*
 * SiMa.ai MLSoC hardware video decoder (h264_sima / hevc_sima)
 *
 * Backend: drives the shipped SiMa GStreamer decode element
 *   appsrc ! h264parse|h265parse ! <neatdecoder|simaaidecoder> ! appsink
 * The GStreamer element is the IPC client to the sima_allegro_decode daemon
 * (ZMQ at /tmp/dec-srv-*.ipc) and is the supported silicon decode path. This
 * avoids linking the FPGA-only SimaDecoderWrapper library directly.
 *
 * The decode element is auto-selected at runtime (prefer "neatdecoder",
 * fall back to "simaaidecoder") and can be overridden with -decoder. neatdecoder
 * exposes the same dec-* properties and is expected to be the standardised
 * element in future releases.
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
#include <set>
#include <cstdint>
#include <cstring>
#include <cmath>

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
#include "libavcodec/internal.h"
#include "libavcodec/decode.h"
#include "sima_dec.h"
}

namespace {

/* How long to block while draining queued output after EOS (per attempt), and
 * how many such polls to tolerate with zero output before giving up draining. */
constexpr GstClockTime DRAIN_POLL     = 100 * GST_MSECOND;
constexpr int          DRAIN_MAX_IDLE = 50;   /* 50 * 100ms = 5s */
/* Loop-seam drain (flush_in_place): we do NOT signal EOS to the decoder, so it
 * will not emit its last reorder frames here — stop draining quickly instead of
 * waiting out DRAIN_MAX_IDLE. Those frames flush out on the next segment's IDR. */
constexpr int          SEAM_DRAIN_MAX_IDLE = 2;   /* 2 * 100ms = 200ms */

struct SimaDecPriv {
    GstElement *pipeline = nullptr;
    GstAppSrc  *src      = nullptr;
    GstAppSink *sink     = nullptr;

    AVPacket   *pkt      = nullptr;  /* reusable input packet (must be clean
                                        for av_bsf_receive_packet)           */

    bool built       = false;  /* pipeline constructed + PLAYING            */
    bool eos_sent    = false;  /* appsrc end-of-stream issued (draining)    */
    /* Frame rate substituted into the caps when the stream declares none — see
     * fix_framerate_probe. Set at build time, read from the streaming thread;
     * never mutated once the probe is attached. */
    int  fps_num     = 30;
    int  fps_den     = 1;
    bool fps_logged  = false;
    AVCodecContext *avctx_for_log = nullptr;
    bool header_sent = false;  /* in-band SPS/PPS pushed (RTSP/out-of-band) */
    bool hw_warned   = false;  /* "not keeping up" warning logged once      */
    int64_t  stall_since_us = 0; /* see stall_expired(); 0 = not stalled     */
    bool     failed         = false; /* fatal error reported; stream is ended  */
    bool     abandoned      = false; /* a wedged pipeline was left running     */
    uint64_t frames_out     = 0; /* decoded frames pulled from the element   */
    bool packed_warned = false; /* warn once if packed_out is overridden      */
    bool layout_logged = false; /* report decoded buffer layout once         */

    enum AVPixelFormat out_pix = AV_PIX_FMT_NV12;

    /* The hardware element stamps output buffers in CODED order, so for any
     * stream with B-frames the timestamps it hands back are a permutation of
     * display order (measured: 181 backwards steps in 442 frames). FFmpeg's
     * constant-frame-rate stage drops every frame whose PTS moves backwards,
     * which silently discarded most of the output when writing to a container.
     *
     * The decoder is 1:1 and emits pictures in display order, so display-order
     * timestamps are recovered by holding every submitted PTS and handing the
     * smallest outstanding one to each frame as it comes out. */
    std::multiset<int64_t> pending_pts;

    /* -out_fps output-rate cap: drop decoded frames at the source so only
     * out_fps frames/sec are handed out. 0 = off. Measured from frame PTS
     * (last_out_pts, in pkt_timebase); a PTS-less stream falls back to a fixed
     * stride derived from the declared input rate. No downstream videorate, so
     * dropped frames are released immediately and never accumulate in CMA. */
    int      out_fps       = 0;
    int64_t  last_out_pts  = AV_NOPTS_VALUE;
    int      out_stride    = 0;   /* PTS-less fallback: keep 1 of every stride  */
    int64_t  out_frame_ctr = 0;
    uint64_t out_dropped   = 0;
};

/* GStreamer timestamps are nanoseconds. */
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

/* gst_init() exactly once for the whole process. */
/* Neat >= 0.6 (SDK 3.x) installs neatdecoder / neatencoder / neatencoderinput in
 * /usr/lib/<triplet>/neat/gst-plugins, which is NOT on GStreamer's default
 * search path. Without this the auto-pick could not see them and fell back to
 * the legacy simaai* elements, which have no working codec service on 3.x and
 * hang. Scan the Neat directory once at init (SIMA_NEAT_GST_PLUGIN_DIR
 * overrides the location; GST_PLUGIN_PATH keeps working as before). */
void register_neat_plugins()
{
    GstElementFactory *f = gst_element_factory_find("neatdecoder");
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

/* Pick the decode element. Honour an explicit -decoder if its factory exists;
 * otherwise prefer neatdecoder and fall back to simaaidecoder. */
const char *pick_decoder_element(AVCodecContext *avctx, SimaDecContext *ctx)
{
    auto have = [](const char *name) -> bool {
        GstElementFactory *f = gst_element_factory_find(name);
        if (f) { gst_object_unref(f); return true; }
        return false;
    };

    if (ctx->decoder_element && ctx->decoder_element[0]) {
        if (have(ctx->decoder_element))
            return ctx->decoder_element;
        av_log(avctx, AV_LOG_ERROR,
               "requested decode element '%s' not found\n", ctx->decoder_element);
        return nullptr;
    }
    /* neatdecoder is the working element on every Neat SDK. The legacy
     * simaaidecoder is still registered on 3.x but has no working decode
     * service there and hangs, so it is never picked automatically; name it
     * with -decoder simaaidecoder to force it on an old SDK. */
    if (have("neatdecoder"))
        return "neatdecoder";
    av_log(avctx, AV_LOG_ERROR,
           "neatdecoder not found. Install the Neat runtime (sima-neat) or point "
           "SIMA_NEAT_GST_PLUGIN_DIR / GST_PLUGIN_PATH at its gst-plugins "
           "directory (e.g. /usr/lib/aarch64-linux-gnu/neat/gst-plugins).\n");
    return nullptr;
}

/* Poll the pipeline bus for a fatal error (non-blocking). */
bool pipeline_errored(AVCodecContext *avctx, SimaDecPriv *p)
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

/* Substitute a positive frame rate when the parsed caps declare none.
 *
 * An IP camera whose SPS omits VUI timing (common on VFR or older firmware)
 * parses as framerate=(fraction)0/1. neatdecoder treats that as a FATAL caps
 * error instead of falling back to a default:
 *
 *   Caps negotiation failed: invalid framerate   hint='Fix caps framerate to be > 0'
 *
 * and then loops caps negotiation until appsrc gives up with not-negotiated,
 * after which the element is in the wrong state to handle the EOS that follows.
 * The stream itself is perfectly decodable; only the timing metadata is absent.
 * The element's own sink pad template advertises framerate: [ 0/1, 2147483647/1 ],
 * so the caps it rejects are caps it claims to accept — sima-neat/core#857.
 *
 * We rewrite the caps event only when the rate is absent or <= 0; a stream that
 * declares a real rate passes through untouched. The substituted value is
 * metadata as far as the hardware is concerned: frames carry their own
 * timestamps and this codec reconstructs display order separately (pending_pts).
 *
 * This must be an override, not an intersect. A capsfilter pinning the rate
 * fails differently on the same stream ("Two connected pipeline stages require
 * incompatible media caps"), because intersecting 0/1 with a fixed rate is
 * empty — only replacing the field works. */
static GstPadProbeReturn fix_framerate_probe(GstPad *pad, GstPadProbeInfo *info,
                                             gpointer user)
{
    (void)pad;
    SimaDecPriv *p = (SimaDecPriv *)user;
    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
    if (!ev || GST_EVENT_TYPE(ev) != GST_EVENT_CAPS)
        return GST_PAD_PROBE_OK;

    GstCaps *caps = nullptr;
    gst_event_parse_caps(ev, &caps);
    if (!caps || gst_caps_get_size(caps) == 0)
        return GST_PAD_PROBE_OK;

    const GstStructure *st = gst_caps_get_structure(caps, 0);
    gint num = 0, den = 1;
    if (gst_structure_get_fraction(st, "framerate", &num, &den) && num > 0)
        return GST_PAD_PROBE_OK;      /* real rate declared — leave it alone */

    GstCaps *fixed = gst_caps_copy(caps);
    gst_caps_set_simple(fixed, "framerate", GST_TYPE_FRACTION,
                        p->fps_num, p->fps_den, nullptr);
    GstEvent *replacement = gst_event_new_caps(fixed);
    gst_caps_unref(fixed);
    if (!replacement)
        return GST_PAD_PROBE_OK;      /* keep the original rather than drop caps */

    if (!p->fps_logged) {
        p->fps_logged = true;
        av_log(p->avctx_for_log, AV_LOG_WARNING,
               "stream declares no frame rate (framerate=%d/%d); presenting %d/%d to the "
               "hardware decoder, which rejects 0/1 as fatal. Override with -dec_fps.\n",
               num, den, p->fps_num, p->fps_den);
    }

    gst_event_unref(ev);
    GST_PAD_PROBE_INFO_DATA(info) = replacement;
    return GST_PAD_PROBE_OK;
}

/* Build the GStreamer pipeline once stream dimensions are known. */
/* Forward declaration: build_pipeline unwinds through teardown so a
 * half-built pipeline never outlives a failed start. */
void teardown(SimaDecPriv *p);

int build_pipeline(AVCodecContext *avctx, SimaDecContext *ctx, SimaDecPriv *p)
{
    int w = avctx->width  > 0 ? avctx->width  : avctx->coded_width;
    int h = avctx->height > 0 ? avctx->height : avctx->coded_height;
    if (w <= 0 || h <= 0) {
        av_log(avctx, AV_LOG_ERROR,
               "stream dimensions unknown; cannot configure SiMa decoder\n");
        return AVERROR(EINVAL);
    }

    const char *elem = pick_decoder_element(avctx, ctx);
    if (!elem)
        return AVERROR(ENOSYS);

    const bool hevc      = (avctx->codec_id == AV_CODEC_ID_HEVC);
    const char *media    = hevc ? "video/x-h265" : "video/x-h264";
    const char *parser   = hevc ? "h265parse"    : "h264parse";
    const char *dec_type = hevc ? "h265"         : "h264";
    const bool i420      = (ctx->out_fmt == SIMA_OUT_YUV420P);
    const char *dec_fmt  = i420 ? "YUV420P" : "NV12";
    const char *raw_fmt  = i420 ? "I420"    : "NV12";
    p->out_pix           = i420 ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12;

    /* Low-memory tuning defaults (num-buffers=8, dec-ip-cnt=2, memory-opt=true).
     * The neatdecoder output pool defaults to 30 buffers (~41 MB CMA/stream at
     * 720p) which exhausts the fixed ~1.8 GB CMA pool under many concurrent
     * streams and reboots the board; these defaults keep multi-stream decode
     * within the pool. Emitted BEFORE the user "props" below so -props (and the
     * AVOptions) can still override any of them (GStreamer: last value wins). */
    GString *tune = g_string_new("");
    if (ctx->num_out_buf > 0)
        g_string_append_printf(tune, " num-buffers=%d", ctx->num_out_buf);
    if (ctx->num_ip_buf > 0)
        g_string_append_printf(tune, " dec-ip-cnt=%d", ctx->num_ip_buf);
    if (ctx->memory_opt)
        g_string_append(tune, " memory-opt=true");

    /* Caller-supplied element properties (the "props" AVOption), appended
     * verbatim: multi-channel admission needs e.g. decoder-tuning=low-memory. */
    gchar *extra = (ctx->extra_props && ctx->extra_props[0])
        ? g_strdup_printf(" %s", ctx->extra_props)
        : g_strdup("");

    /* v2 decoder admission lease (bind side). When admission_required is set we
     * attach decoder-admission-required + whatever lease coordinates the caller
     * supplied. The lease is minted out-of-band (Neat Core admit_decoder_graph);
     * here we only bind it onto the HW decode channel. */
    GString *adm = g_string_new("");
    if (ctx->admission_required) {
        g_string_append(adm, " decoder-admission-required=true");
        if (ctx->admission_group_id && ctx->admission_group_id[0])
            g_string_append_printf(adm, " admission-group-id=\"%s\"",
                                   ctx->admission_group_id);
        if (ctx->admission_stream_index >= 0)
            g_string_append_printf(adm, " admission-stream-index=%d",
                                   ctx->admission_stream_index);
        if (ctx->admission_token_hi && ctx->admission_token_hi[0])
            g_string_append_printf(adm, " admission-lease-token-hi=%s",
                                   ctx->admission_token_hi);
        if (ctx->admission_token_lo && ctx->admission_token_lo[0])
            g_string_append_printf(adm, " admission-lease-token-lo=%s",
                                   ctx->admission_token_lo);
        av_log(avctx, AV_LOG_VERBOSE, "SiMa decoder admission lease:%s\n",
               adm->str);
    }

    gchar *desc = g_strdup_printf(
        "appsrc name=src is-live=false block=false max-bytes=0 format=time "
            "do-timestamp=false caps=%s,stream-format=byte-stream,alignment=au ! "
        "%s config-interval=-1 ! "   /* re-insert SPS/PPS before every IDR so the
                                        HW decoder can sync mid-stream (RTSP) */
        "%s name=dec dec-type=%s dec-fmt=%s dec-width=%d dec-height=%d%s%s%s ! "
        "appsink name=sink sync=false max-buffers=8 drop=false "
            "caps=video/x-raw,format=%s",
        media, parser, elem, dec_type, dec_fmt, w, h, tune->str, extra, adm->str, raw_fmt);
    g_string_free(tune, TRUE);
    g_free(extra);
    g_string_free(adm, TRUE);

    GError *gerr = nullptr;
    p->pipeline = gst_parse_launch(desc, &gerr);
    if (!p->pipeline) {
        av_log(avctx, AV_LOG_ERROR, "failed to build pipeline (%s): %s\n",
               gerr ? gerr->message : "?", desc);
        if (gerr) g_error_free(gerr);
        g_free(desc);
        return AVERROR_EXTERNAL;
    }
    if (gerr) g_error_free(gerr);
    av_log(avctx, AV_LOG_VERBOSE, "SiMa decoder pipeline: %s\n", desc);
    g_free(desc);

    /* Choose the substitute rate before the pipeline runs: explicit -dec_fps
     * wins, else the container's rate when it has one, else 30. */
    p->avctx_for_log = avctx;
    if (ctx->dec_fps > 0) {
        p->fps_num = ctx->dec_fps;
        p->fps_den = 1;
    } else if (avctx->framerate.num > 0 && avctx->framerate.den > 0) {
        p->fps_num = avctx->framerate.num;
        p->fps_den = avctx->framerate.den;
    } else {
        p->fps_num = 30;
        p->fps_den = 1;
    }
    {
        GstElement *decel = gst_bin_get_by_name(GST_BIN(p->pipeline), "dec");
        if (decel) {
            GstPad *sinkpad = gst_element_get_static_pad(decel, "sink");
            if (sinkpad) {
                gst_pad_add_probe(sinkpad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                                  fix_framerate_probe, p, nullptr);
                gst_object_unref(sinkpad);
            }
            gst_object_unref(decel);
        }
    }

    p->src  = GST_APP_SRC (gst_bin_get_by_name(GST_BIN(p->pipeline), "src"));
    p->sink = GST_APP_SINK(gst_bin_get_by_name(GST_BIN(p->pipeline), "sink"));
    if (!p->src || !p->sink) {
        av_log(avctx, AV_LOG_ERROR, "could not retrieve appsrc/appsink\n");
        teardown(p);
        return AVERROR_EXTERNAL;
    }

    if (gst_element_set_state(p->pipeline, GST_STATE_PLAYING) ==
        GST_STATE_CHANGE_FAILURE) {
        av_log(avctx, AV_LOG_ERROR, "failed to set pipeline PLAYING\n");
        teardown(p);
        return AVERROR_EXTERNAL;
    }

    avctx->pix_fmt = p->out_pix;
    p->built = true;
    av_log(avctx, AV_LOG_VERBOSE, "SiMa %s decode via %s (%dx%d -> %s)\n",
           hevc ? "HEVC" : "H.264", elem, w, h, raw_fmt);
    return 0;
}

/* Allocate a tightly packed, single-allocation image for the decoded frame.
 *
 * ff_get_buffer() pads each plane independently (at 720p NV12 it leaves a
 * 2608-byte gap between Y and UV), which means a downstream hardware encoder
 * cannot be handed the image as-is and has to repack it into a second buffer.
 * Allocating the exact packed layout the hardware expects lets the encoder
 * wrap this frame instead of copying it. */
int alloc_packed_frame(AVCodecContext *avctx, SimaDecPriv *p, AVFrame *frame,
                       int w, int h)
{
    const size_t y_sz  = (size_t)w * h;
    const bool   nv12  = (p->out_pix == AV_PIX_FMT_NV12);
    /* Chroma dimensions round UP: H.264 cropping can yield odd width/height, and
     * truncating here under-allocates and drops the last chroma row/column. */
    const size_t cw    = (size_t)AV_CEIL_RSHIFT(w, 1);
    const size_t ch    = (size_t)AV_CEIL_RSHIFT(h, 1);
    const size_t total = nv12 ? y_sz + 2 * cw * ch : y_sz + 2 * (cw * ch);

    int ret = ff_decode_frame_props(avctx, frame);
    if (ret < 0)
        return ret;

    /* FFmpeg's own allocators pad well past the last row (av_frame_get_buffer
     * aligns the plane height to 32) because SIMD kernels in swscale and
     * libavfilter legitimately read in fixed-size blocks beyond the final row.
     * A tight allocation here would let those reads run off the end of the
     * mapping — an intermittent, resolution-dependent crash. Pad to match. */
    frame->buf[0] = av_buffer_alloc(total + (size_t)w * 32 + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!frame->buf[0])
        return AVERROR(ENOMEM);

    uint8_t *base = frame->buf[0]->data;
    frame->data[0] = base;
    frame->linesize[0] = w;
    if (nv12) {
        frame->data[1] = base + y_sz;
        frame->linesize[1] = w;
    } else {
        const size_t c_sz = cw * ch;
        frame->data[1] = base + y_sz;
        frame->data[2] = base + y_sz + c_sz;
        frame->linesize[1] = frame->linesize[2] = (int)cw;
    }
    return 0;
}

/* Copy one decoded GstSample into the AVFrame. */
int fill_frame(AVCodecContext *avctx, SimaDecPriv *p, GstSample *sample,
               AVFrame *frame)
{
    SimaDecContext *ctx = (SimaDecContext *)avctx->priv_data;
    GstCaps *caps = gst_sample_get_caps(sample);
    GstVideoInfo vinfo;
    if (!caps || !gst_video_info_from_caps(&vinfo, caps))
        return AVERROR_EXTERNAL;

    GstBuffer *buf = gst_sample_get_buffer(sample);
    GstVideoFrame vframe;
    if (!buf || !gst_video_frame_map(&vframe, &vinfo, buf, GST_MAP_READ))
        return AVERROR_EXTERNAL;

    const int w = GST_VIDEO_INFO_WIDTH(&vinfo);
    const int h = GST_VIDEO_INFO_HEIGHT(&vinfo);
    int ret = 0;

    if (avctx->width != w || avctx->height != h) {
        ret = ff_set_dimensions(avctx, w, h);
        if (ret < 0)
            goto done;
    }
    avctx->pix_fmt = p->out_pix;
    frame->format  = p->out_pix;
    frame->width   = w;
    frame->height  = h;
    /* packed_out allocates the frame itself, which bypasses avctx->get_buffer2.
     * That is fine for the default allocator, but an application that installed
     * its own (a pooled or zero-copy allocator) must not be silently ignored.
     * Scoped so the earlier `goto done` does not jump across an initialisation. */
    {
        const bool packed_ok = ctx->packed_out &&
                               avctx->get_buffer2 == avcodec_default_get_buffer2;
        if (ctx->packed_out && !packed_ok && !p->packed_warned) {
            p->packed_warned = true;
            av_log(avctx, AV_LOG_WARNING,
                   "packed_out disabled: the application installed a custom "
                   "get_buffer2, which takes precedence\n");
        }
        ret = packed_ok ? alloc_packed_frame(avctx, p, frame, w, h)
                        : ff_get_buffer(avctx, frame, 0);
    }
    if (ret < 0)
        goto done;

    if (!p->layout_logged) {
        p->layout_logged = true;
        const uint8_t *g0 = (const uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0);
        const uint8_t *g1 = (const uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(&vframe, 1);
        av_log(avctx, AV_LOG_VERBOSE,
               "SiMa decode layout %dx%d: gst stride %d/%d gap %ld (packed=%d) | "
               "avframe stride %d/%d gap %ld (packed=%d) | gst memories=%u\n",
               w, h,
               GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0),
               GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 1),
               (long)(g1 - g0),
               (int)(GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0) == w && (g1 - g0) == (long)w * h),
               frame->linesize[0], frame->linesize[1],
               (long)(frame->data[1] - frame->data[0]),
               (int)(frame->linesize[0] == w && (frame->data[1] - frame->data[0]) == (long)w * h),
               gst_buffer_n_memory(buf));
    }

    {
        auto copy_plane = [&](int plane, int row_bytes, int rows) {
            const uint8_t *s = (const uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(&vframe, plane);
            const int ss = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, plane);
            uint8_t *d = frame->data[plane];
            const int ds = frame->linesize[plane];
            for (int r = 0; r < rows; r++)
                memcpy(d + (size_t)r * ds, s + (size_t)r * ss, row_bytes);
        };
        if (p->out_pix == AV_PIX_FMT_NV12) {
            copy_plane(0, w, h);          /* Y               */
            copy_plane(1, w, h / 2);      /* interleaved UV  */
        } else { /* AV_PIX_FMT_YUV420P (I420) */
            copy_plane(0, w, h);
            copy_plane(1, w / 2, h / 2);
            copy_plane(2, w / 2, h / 2);
        }

        /* Prefer the timestamp the element carried on the buffer, but never
         * clobber what ff_decode_frame_props() already derived from the packet:
         * a missing GStreamer stamp means "unknown", not "no timestamp".
         *
         * frame->duration in particular must never be forced to 0. FFmpeg's
         * constant-frame-rate stage computes delta = (pts - next_pts) + duration
         * and drops the frame when delta < -1.1, so a zero duration removes a
         * whole frame period of tolerance and turns ordinary timestamp jitter
         * into mass frame dropping on the way to a muxer. */
        const GstClockTime bpts = GST_BUFFER_PTS(buf);
        const GstClockTime bdur = GST_BUFFER_DURATION(buf);
        if (!p->pending_pts.empty()) {
            /* smallest outstanding submitted PTS = this picture's display time */
            auto it = p->pending_pts.begin();
            frame->pts = *it;
            p->pending_pts.erase(it);
        } else if (tb_ok(avctx->pkt_timebase) && GST_CLOCK_TIME_IS_VALID(bpts)) {
            frame->pts = av_rescale_q((int64_t)bpts, GST_TB, avctx->pkt_timebase);
        }
        if (tb_ok(avctx->pkt_timebase) && GST_CLOCK_TIME_IS_VALID(bdur))
            frame->duration = av_rescale_q((int64_t)bdur, GST_TB, avctx->pkt_timebase);
        if (frame->duration <= 0 && tb_ok(avctx->pkt_timebase) &&
            avctx->framerate.num > 0 && avctx->framerate.den > 0)
            frame->duration = av_rescale_q(1, av_inv_q(avctx->framerate), avctx->pkt_timebase);
    }

done:
    gst_video_frame_unmap(&vframe);
    return ret;
}

/* -out_fps: decide whether to hand this decoded frame out or drop it, to cap the
 * emitted rate to out_fps. Rate is taken from the frame's own display PTS, so a
 * variable input rate is handled correctly; a keeper resets the reference so the
 * long-run average is exactly out_fps. When PTS is unavailable it falls back to a
 * fixed stride computed once from the declared input rate. out_fps <= 0 keeps
 * every frame. */
bool keep_out_frame(AVCodecContext *avctx, SimaDecPriv *p, AVFrame *frame)
{
    if (p->out_fps <= 0)
        return true;

    if (frame->pts != AV_NOPTS_VALUE && tb_ok(avctx->pkt_timebase)) {
        int64_t interval = av_rescale_q(1, AVRational{ 1, p->out_fps },
                                        avctx->pkt_timebase);
        if (interval < 1)
            interval = 1;
        /* small tolerance so an input that is an exact multiple (e.g. 30->5)
         * keeps on the intended frame despite integer-rescale rounding */
        if (p->last_out_pts == AV_NOPTS_VALUE ||
            frame->pts - p->last_out_pts >= interval - interval / 1000) {
            p->last_out_pts = frame->pts;
            return true;
        }
        return false;
    }

    /* PTS-less fallback: keep 1 of every out_stride frames. */
    if (p->out_stride <= 0) {
        double in_fps = (avctx->framerate.num > 0 && avctx->framerate.den > 0)
            ? av_q2d(avctx->framerate)
            : (double)p->fps_num / (p->fps_den > 0 ? p->fps_den : 1);
        long stride = (in_fps > 0.0) ? lround(in_fps / (double)p->out_fps) : 1;
        p->out_stride = (stride > 0) ? (int)stride : 1;
    }
    return (p->out_frame_ctr++ % p->out_stride) == 0;
}

/* Pull one decoded frame if available within timeout. Returns 0 (got frame),
 * AVERROR(EAGAIN) (none yet), AVERROR_EOF (sink drained), or an error. When
 * -out_fps is set, frames that fall between output intervals are dropped here
 * (released immediately, nothing buffered) and the next one is pulled without
 * blocking, so the caller only ever receives kept frames. */
int pull_frame(AVCodecContext *avctx, SimaDecPriv *p, AVFrame *frame,
               GstClockTime timeout)
{
    bool first = true;
    for (;;) {
        GstSample *sample =
            gst_app_sink_try_pull_sample(p->sink, first ? timeout : 0);
        first = false;
        if (sample) {
            p->stall_since_us = 0;
            p->frames_out++;
            int ret = fill_frame(avctx, p, sample, frame);
            gst_sample_unref(sample);
            if (ret < 0)
                return ret;
            if (keep_out_frame(avctx, p, frame))
                return 0;
            /* dropped to honour -out_fps: free it and try the next, non-blocking */
            av_frame_unref(frame);
            p->out_dropped++;
            continue;
        }
        if (gst_app_sink_is_eos(p->sink))
            return AVERROR_EOF;
        if (pipeline_errored(avctx, p))
            return AVERROR_EXTERNAL;
        return AVERROR(EAGAIN);
    }
}

/* Block until the next frame or end-of-stream. Used once draining has begun;
 * FFmpeg forbids returning EAGAIN to the caller while flushing, so we never do.
 * Bounded: if the decoder stops producing entirely (e.g. the HW daemon wedged
 * or died), give up after DRAIN_MAX_IDLE polls instead of hanging forever — a
 * hang here makes ffmpeg ignore SIGTERM and forces a SIGKILL, which is exactly
 * what leaves an unclean IPC disconnect and wedges the shared decode daemon. */
int drain_pull(AVCodecContext *avctx, SimaDecPriv *p, AVFrame *frame)
{
    int idle = 0;
    for (;;) {
        int ret = pull_frame(avctx, p, frame, DRAIN_POLL);
        if (ret != AVERROR(EAGAIN))
            return ret;                 /* 0 (frame), EOF, or error */
        if (pipeline_errored(avctx, p))
            return AVERROR_EXTERNAL;
        if (++idle >= DRAIN_MAX_IDLE) {
            if (p->frames_out == 0) {
                /* Input was accepted but not one frame ever came out: the
                 * decode element is not working. Exit with an error, not a
                 * silent empty "success". */
                av_log(avctx, AV_LOG_ERROR,
                       "SiMa decoder produced no frames at all; failing (check the "
                       "decode element and the codec service)\n");
                return AVERROR_EXTERNAL;
            }
            av_log(avctx, AV_LOG_WARNING,
                   "no decoded output for %d ms while draining; ending stream "
                   "(decoder may be stalled)\n", (int)(DRAIN_MAX_IDLE * 100));
            return AVERROR_EOF;
        }
    }
}

/* Loop-seam drain for flush_in_place mode. Pull frames already decoded WITHOUT
 * sending appsrc EOS (which would latch appsrc into EOS and could not be reused
 * across the -stream_loop seam), then report EOF once the queue runs dry. Any
 * frames still held in the decoder's reorder buffer are emitted on the next
 * segment's IDR, so nothing needs an EOS to come out here. */
int seam_drain(AVCodecContext *avctx, SimaDecPriv *p, AVFrame *frame)
{
    int idle = 0;
    for (;;) {
        int ret = pull_frame(avctx, p, frame, DRAIN_POLL);
        if (ret != AVERROR(EAGAIN))
            return ret;                     /* frame, EOF (unexpected), or error */
        if (pipeline_errored(avctx, p))
            return AVERROR_EXTERNAL;
        ++idle;

        /* How long we may wait depends on whether the decoder still has input to
         * work through. While appsrc holds undecoded data, output is merely slow
         * (a busy shared VCU can leave gaps far longer than a couple of polls, and
         * the input queue is normally deep because ffmpeg feeds at demux speed) —
         * giving up there would SILENTLY TRUNCATE the stream, so allow the same
         * bound as a real EOS drain. Only once the queue has run dry is a short
         * cutoff correct: no EOS was sent, so no end-of-stream is ever coming and
         * waiting longer would just stall every loop seam. */
        const bool pending = gst_app_src_get_current_level_bytes(p->src) > 0;
        if (idle >= (pending ? DRAIN_MAX_IDLE : SEAM_DRAIN_MAX_IDLE)) {
            if (pending)
                av_log(avctx, AV_LOG_WARNING,
                       "no decoded output for %d ms with input still queued; "
                       "ending stream (decoder may be stalled)\n",
                       (int)(DRAIN_MAX_IDLE * 100));
            return AVERROR_EOF;
        }
    }
}

/* True if a buffer begins with an Annex-B start code (00 00 01 / 00 00 00 01). */
inline bool is_annexb(const uint8_t *d, int n)
{
    return n >= 4 && d[0] == 0 && d[1] == 0 &&
           (d[2] == 1 || (d[2] == 0 && d[3] == 1));
}

/* Push one packet's bytes into appsrc. */
int feed_packet(AVCodecContext *avctx, SimaDecPriv *p, AVPacket *pkt)
{
    /* If the decode channel has already faulted on the daemon side (e.g. an
     * async STATUS_INTERNAL_MALFUNCTION surfaced on the pipeline bus), stop
     * pushing into it: more buffers only prolong the fault and delay a clean
     * process exit. The pull side checks too, but the feed path can run ahead of
     * it, so a wedged channel would otherwise keep getting fed. */
    if (pipeline_errored(avctx, p))
        return AVERROR_EXTERNAL;

    /* For sources that carry parameter sets out-of-band (e.g. RTSP, where
     * SPS/PPS come from the SDP into avctx->extradata and the mp4toannexb bsf
     * runs in passthrough), the elementary stream may have no in-band SPS at the
     * join point. PREPEND the Annex-B extradata to the first packet (one buffer)
     * so h264parse is guaranteed to see the SPS and derive width/height — a
     * separate header buffer proved unreliable. mp4 (avcC) and raw (in-band)
     * extradata are not Annex-B here, so they are correctly skipped. */
    const bool inject = !p->header_sent &&
                        is_annexb(avctx->extradata, avctx->extradata_size);
    p->header_sent = true;

    GstBuffer *buf;
    if (inject) {
        const int hn = avctx->extradata_size;
        buf = gst_buffer_new_allocate(nullptr, (gsize)hn + pkt->size, nullptr);
        if (!buf)
            return AVERROR(ENOMEM);
        GstMapInfo mi;
        if (!gst_buffer_map(buf, &mi, GST_MAP_WRITE)) {
            gst_buffer_unref(buf);
            return AVERROR(ENOMEM);
        }
        memcpy(mi.data, avctx->extradata, hn);
        memcpy(mi.data + hn, pkt->data, pkt->size);
        gst_buffer_unmap(buf, &mi);
        av_log(avctx, AV_LOG_VERBOSE,
               "sima: prepended %d-byte Annex-B SPS/PPS to first packet\n", hn);
    } else {
        buf = gst_buffer_new_memdup(pkt->data, pkt->size);
        if (!buf)
            return AVERROR(ENOMEM);
    }

    /* Carry the packet timestamps through the pipeline so we can restore the
     * correct PTS on the matching output frame (the decoder has latency and
     * may reorder; ff_get_buffer's auto-PTS would otherwise be wrong). */
    if (tb_ok(avctx->pkt_timebase)) {
        if (pkt->pts != AV_NOPTS_VALUE) {
            GST_BUFFER_PTS(buf) = av_rescale_q(pkt->pts, avctx->pkt_timebase, GST_TB);
            p->pending_pts.insert(pkt->pts);   /* reordered back on the way out */
        }
        if (pkt->dts != AV_NOPTS_VALUE)
            GST_BUFFER_DTS(buf) = av_rescale_q(pkt->dts, avctx->pkt_timebase, GST_TB);
        if (pkt->duration > 0)
            GST_BUFFER_DURATION(buf) = av_rescale_q(pkt->duration, avctx->pkt_timebase, GST_TB);
    }

    GstFlowReturn fr = gst_app_src_push_buffer(p->src, buf); /* takes ownership */
    if (fr != GST_FLOW_OK) {
        av_log(avctx, AV_LOG_ERROR, "appsrc push failed: %s\n",
               gst_flow_get_name(fr));
        return AVERROR_EXTERNAL;
    }
    return 0;
}

void teardown(SimaDecPriv *p)
{
    if (p->pipeline && !stop_pipeline_bounded(p->pipeline, p->src, p->sink)) {
        /* The framerate probe on that pipeline still points at p, so p must
         * outlive it: ff_sima_dec_close() leaks p instead of freeing it. */
        p->abandoned = true;
        av_log(p->avctx_for_log, AV_LOG_ERROR,
               "SiMa decode pipeline did not stop within %d ms; abandoning it so "
               "the process can exit\n", TEARDOWN_WAIT_MS);
    }
    p->pipeline = nullptr;
    p->src = nullptr;
    p->sink = nullptr;
    p->built = false;
    p->eos_sent = false;
    p->header_sent = false;
}

} /* anonymous namespace */

/* ---- FFmpeg entry points --------------------------------------------- */

int ff_sima_dec_init(AVCodecContext *avctx)
{
    SimaDecContext *ctx = (SimaDecContext *)avctx->priv_data;
    ensure_gst_init();

    SimaDecPriv *p = new (std::nothrow) SimaDecPriv;
    if (!p)
        return AVERROR(ENOMEM);
    ctx->priv = p;
    p->out_fps = ctx->out_fps;   /* output-rate cap; 0 = off (see keep_out_frame) */

    p->pkt = av_packet_alloc();
    if (!p->pkt)
        return AVERROR(ENOMEM);

    /* If the demuxer already knows the dimensions (e.g. mp4), build now;
     * otherwise defer until the first packet (raw elementary streams). */
    if ((avctx->width > 0 && avctx->height > 0) ||
        (avctx->coded_width > 0 && avctx->coded_height > 0)) {
        int ret = build_pipeline(avctx, ctx, p);
        if (ret < 0)
            return ret;
    } else {
        avctx->pix_fmt = (ctx->out_fmt == SIMA_OUT_YUV420P)
            ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12;
    }
    return 0;
}

static int receive_frame_impl(AVCodecContext *avctx, AVFrame *frame);

/* A hardware fault is reported ONCE as an error; afterwards the decoder reports
 * end-of-stream, so ffmpeg finishes the stream (and the run) instead of feeding
 * every remaining packet into a dead channel. fftools counts decode errors as
 * non-fatal: use -xerror to exit non-zero immediately on the first one. */
int ff_sima_dec_receive_frame(AVCodecContext *avctx, AVFrame *frame)
{
    SimaDecContext *ctx = (SimaDecContext *)avctx->priv_data;
    SimaDecPriv *p = (SimaDecPriv *)ctx->priv;
    if (p && p->failed)
        return AVERROR_EOF;
    int ret = receive_frame_impl(avctx, frame);
    if (ret == AVERROR_EXTERNAL && p) {
        p->failed = true;
        av_log(avctx, AV_LOG_ERROR,
               "SiMa hardware decode failed; ending this stream\n");
    }
    return ret;
}

static int receive_frame_impl(AVCodecContext *avctx, AVFrame *frame)
{
    SimaDecContext *ctx = (SimaDecContext *)avctx->priv_data;
    SimaDecPriv *p = (SimaDecPriv *)ctx->priv;
    int ret;

    /* 1) Hand back an already-decoded frame, if any. */
    if (p->built) {
        ret = pull_frame(avctx, p, frame, 0);
        if (ret != AVERROR(EAGAIN))
            return ret;
    }

    /* 2) Draining phase: input flushed, block for the remaining output. */
    if (p->eos_sent)
        return drain_pull(avctx, p, frame);

    /* 2b) Backpressure. If the hardware decoder is not draining our input queue,
     * do NOT accept another packet — block for output instead. Leaving the packet
     * in ffmpeg's internal buffer makes the next avcodec_send_packet() return
     * EAGAIN, which stalls the read loop upstream: that is real backpressure.
     * Accepting packets regardless (the previous behaviour, with an unbounded
     * appsrc) turns a stalled decoder into unbounded host memory growth and an
     * eventual OOM kill. */
    if (p->built && ctx->queue_bytes > 0) {
        int waited = 0;
        while (gst_app_src_get_current_level_bytes(p->src) >=
               (guint64)ctx->queue_bytes) {
            if (!p->hw_warned) {
                p->hw_warned = true;
                av_log(avctx, AV_LOG_WARNING,
                       "SiMa hardware decode is not keeping up; throttling input "
                       "(queue at %d bytes). Too many concurrent codec channels "
                       "or too high an aggregate frame rate for the VCU.\n",
                       ctx->queue_bytes);
            }
            /* Block on output. Returning a frame (or an error) here is safe;
             * returning EAGAIN would NOT be: we must never decline input without
             * consuming the packet ffmpeg already handed to avcodec, or the next
             * avcodec_send_packet() returns EAGAIN and fftools treats that as a
             * fatal "decoder returned an unexpected error code" (AVERROR_BUG).
             * So if the wait does not produce output we fall through and accept
             * the packet — the time spent waiting is itself the backpressure. */
            ret = pull_frame(avctx, p, frame, DRAIN_POLL);
            if (ret != AVERROR(EAGAIN))
                return ret;
            if (pipeline_errored(avctx, p))
                return AVERROR_EXTERNAL;
            if (stall_expired(avctx, p->stall_since_us, ctx->stall_timeout, "decode"))
                return AVERROR_EXTERNAL;
            if (++waited >= DRAIN_MAX_IDLE)
                break;                    /* HW may be wedged; don't hang here */
        }
        if (gst_app_src_get_current_level_bytes(p->src) < (guint64)ctx->queue_bytes)
            p->stall_since_us = 0;        /* queue drained: the channel is moving */
    }

    /* 3) Pull one input packet and feed it. p->pkt must be clean here:
     * av_bsf_receive_packet() hands it straight to the bitstream filter, which
     * (for hevc_mp4toannexb) grows it from its current size. */
    ret = ff_decode_get_packet(avctx, p->pkt);
    if (ret == AVERROR_EOF) {
        if (!p->built)
            return AVERROR_EOF;            /* never got any input */
        /* Two mutually exclusive requirements meet here, and a -stream_loop
         * seam is indistinguishable from a real end of input at this point:
         *
         *   - To release its reorder tail the element must see EOS. Without it
         *     a finite input loses its last frames (measured on a 264-frame
         *     clip: 264 with EOS, 255 without, and 245 with the 8-buffer pool).
         *   - EOS latches appsrc permanently, and a GStreamer flush does NOT
         *     clear that latch (measured: -stream_loop then yields 442 frames
         *     instead of 1350 — playback stops after the first pass). Reusing
         *     the channel afterwards requires destroying and recreating it,
         *     which is the channel-recreate storm that faults the shared VCU
         *     when many streams loop in lock-step.
         *
         * flush_in_place selects which requirement wins, defaulting to safety:
         *   1 (default) - never EOS. Looping and live streams work; a finite
         *                 input loses its tail. Raise -num_out_buf to shrink
         *                 the loss (8 -> 245, 16 -> 255, 30 -> 255 of 264).
         *   0           - EOS and drain fully: every frame of a finite input
         *                 (264/264 at -num_out_buf 30), at the cost of a
         *                 channel recreate on each seam.
         */
        if (ctx->flush_in_place)
            return seam_drain(avctx, p, frame);
        gst_app_src_end_of_stream(p->src);
        p->eos_sent = true;
        return drain_pull(avctx, p, frame); /* block; never EAGAIN while flushing */
    } else if (ret == AVERROR(EAGAIN)) {
        return AVERROR(EAGAIN);
    } else if (ret < 0) {
        return ret;
    }

    /* Lazily build the pipeline now that a parser has set the dimensions. */
    if (!p->built) {
        ret = build_pipeline(avctx, ctx, p);
        if (ret < 0) {
            av_packet_unref(p->pkt);
            return ret;
        }
    }

    ret = feed_packet(avctx, p, p->pkt);
    av_packet_unref(p->pkt);
    if (ret < 0)
        return ret;

    /* Opportunistically return a frame if one is ready, else ask for more. */
    ret = pull_frame(avctx, p, frame, 0);
    return ret == AVERROR_EOF ? AVERROR(EAGAIN) : ret;
}

void ff_sima_dec_flush(AVCodecContext *avctx)
{
    SimaDecContext *ctx = (SimaDecContext *)avctx->priv_data;
    SimaDecPriv *p = (SimaDecPriv *)ctx->priv;
    if (!p)
        return;

    /* Legacy behaviour, or nothing running yet: tear the pipeline down (the
     * daemon destroys the channel; it is rebuilt on the next packet once the
     * dimensions are known). */
    if (!ctx->flush_in_place || !p->built || !p->pipeline || !p->src) {
        teardown(p);
        return;
    }

    /* In-place flush: keep the HW decode channel and the running pipeline as-is.
     * FFmpeg calls .flush at a seek / -stream_loop seam; a channel
     * destroy+recreate is unnecessary — and destructive at scale: many streams
     * looping the same finite file tear their channels down and recreate them in
     * lock-step and storm the shared VCU (the STATUS_INTERNAL_MALFUNCTION cascade
     * in the field logs).
     *
     * We did NOT send appsrc an EOS (see receive_frame), so appsrc is not
     * latched. But keeping the channel is not the same as keeping its contents:
     * avcodec_flush_buffers() promises the caller that nothing decoded before
     * the flush will be emitted after it. A flush_start/flush_stop pair resets
     * appsrc and the decoder's segment without destroying the channel, so the
     * anti-storm property is preserved while the contract is honoured. Anything
     * already sitting in appsink is then discarded explicitly. */
    gst_element_send_event(p->pipeline, gst_event_new_flush_start());
    gst_element_send_event(p->pipeline, gst_event_new_flush_stop(TRUE));
    for (;;) {
        GstSample *stale = gst_app_sink_try_pull_sample(p->sink, 0);
        if (!stale)
            break;
        gst_sample_unref(stale);
    }
    p->header_sent = false;
    p->eos_sent    = false;
    p->pending_pts.clear();
    av_log(avctx, AV_LOG_VERBOSE,
           "sima: flushed decode channel in place (kept alive)\n");
}

int ff_sima_dec_close(AVCodecContext *avctx)
{
    SimaDecContext *ctx = (SimaDecContext *)avctx->priv_data;
    SimaDecPriv *p = (SimaDecPriv *)ctx->priv;
    if (!p)
        return 0;
    teardown(p);
    av_packet_free(&p->pkt);
    if (!p->abandoned)
        delete p;        /* else leaked on purpose: see teardown() */
    ctx->priv = nullptr;
    return 0;
}
