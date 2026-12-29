/*
 * SiMa.ai MLSoC hardware video decoder - FFCodec registration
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

#include <limits.h>

#include "libavutil/opt.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "sima_dec.h"

#define OFFSET(x) offsetof(SimaDecContext, x)
#define VD AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_DECODING_PARAM

static const AVOption options[] = {
    { "out_fmt", "output pixel format", OFFSET(out_fmt), AV_OPT_TYPE_INT,
        { .i64 = SIMA_OUT_NV12 }, SIMA_OUT_NV12, SIMA_OUT_YUV420P, VD, .unit = "out_fmt" },
        { "nv12",    NULL, 0, AV_OPT_TYPE_CONST, { .i64 = SIMA_OUT_NV12    }, 0, 0, VD, .unit = "out_fmt" },
        { "yuv420p", NULL, 0, AV_OPT_TYPE_CONST, { .i64 = SIMA_OUT_YUV420P }, 0, 0, VD, .unit = "out_fmt" },
    { "num_ip_buf", "decoder input buffer count (dec-ip-cnt); 0 = element default",
        OFFSET(num_ip_buf), AV_OPT_TYPE_INT, { .i64 = 2 }, 0, 100, VD },
    { "num_out_buf", "decoder output pool size (num-buffers); 0 = element default (30). "
                     "Bounds how much of a finite input's tail survives: at 8 the last ~19 "
                     "frames are lost, at 16 ~3, at 30 none. Costs ~1.4 MB CMA per buffer "
                     "per stream, so lower values allow more concurrent streams.",
        OFFSET(num_out_buf), AV_OPT_TYPE_INT, { .i64 = 16 }, 0, 100, VD },
    { "memory_opt", "optimise internal decoder memory (memory-opt); recommended for multi-stream",
        OFFSET(memory_opt), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, VD },
    { "dec_fps", "frame rate to present to the hardware decoder when the stream does not "
                 "declare one. Cameras whose SPS omits VUI timing parse as framerate=0/1, "
                 "which neatdecoder rejects as a fatal caps error ('Fix caps framerate to be "
                 "> 0'); this substitutes a positive rate so such streams decode. Only used "
                 "when the parsed rate is absent or <= 0 — a stream that declares a real rate "
                 "keeps it. 0 = auto: use the container's rate if known, otherwise 30.",
        OFFSET(dec_fps), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 1000, VD },
    { "out_fps", "cap the decoded-OUTPUT frame rate to this many fps by dropping "
                 "frames at the decoder output. Unlike a downstream 'videorate' "
                 "(or an app-level target_fps), nothing buffers the decoded frames "
                 "— each dropped frame is released immediately — so it decimates "
                 "without draining the CMA pool. It lowers downstream / inference "
                 "load, not the decode pixel rate (the HW still decodes every "
                 "frame). The rate is measured from frame PTS, so a variable input "
                 "rate is handled correctly. 0 = off (emit every decoded frame).",
        OFFSET(out_fps), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 1000, VD },
    { "flush_in_place", "on a seek / -stream_loop seam, keep the HW decode channel instead of "
                        "destroying and recreating it. Default 0: the channel is recreated, "
                        "which drains the decoder fully so a finite input keeps its last "
                        "frames. Set 1 to keep the channel and skip the recreate path "
                        "entirely, at the cost of that tail; both are measurably safe at 10 "
                        "concurrent looping streams.",
        OFFSET(flush_in_place), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, VD },
    { "queue_bytes", "max compressed bytes buffered toward the HW decoder before input is "
                     "throttled; bounds host memory when the VCU stalls or is over-subscribed "
                     "(0 = unbounded)",
        OFFSET(queue_bytes), AV_OPT_TYPE_INT, { .i64 = 4 * 1024 * 1024 }, 0, INT_MAX, VD },
    { "packed_out", "emit decoded frames in a single tightly-packed allocation so a "
                    "downstream SiMa encoder can use them without a repacking copy "
                    "(0 = use FFmpeg's padded default layout)",
        OFFSET(packed_out), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, VD },
    { "stall_timeout", "seconds without any decoded frame (while input is queued) before "
                       "the decoder fails with an error instead of waiting; 0 = never",
        OFFSET(stall_timeout), AV_OPT_TYPE_INT, { .i64 = 10 }, 0, 3600, VD },
    { "decoder", "GStreamer decode element; empty = auto (neatdecoder). The legacy "
                 "simaaidecoder is only used when named here explicitly",
        OFFSET(decoder_element), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VD },
    { "props", "extra GStreamer properties appended to the decode element "
               "(e.g. \"dec-fps=10 decoder-tuning=low-memory memory-opt=true\")",
        OFFSET(extra_props), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VD },
    /* v2 decoder admission lease (bind side; token minted out-of-band). */
    { "admission_required", "require a bound v2 decoder admission lease before decode start",
        OFFSET(admission_required), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, VD },
    { "admission_group_id", "admission lease group UUID (from admit_decoder_graph)",
        OFFSET(admission_group_id), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VD },
    { "admission_stream_index", "admission lease stream index within the group",
        OFFSET(admission_stream_index), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, INT_MAX, VD },
    { "admission_token_hi", "admission lease token, high 64 bits (decimal)",
        OFFSET(admission_token_hi), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VD },
    { "admission_token_lo", "admission lease token, low 64 bits (decimal)",
        OFFSET(admission_token_lo), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VD },
    { NULL },
};

static const AVClass sima_dec_class = {
    .class_name = "sima decoder",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

#define DEFINE_SIMA_DECODER(ctype, CTYPE, bsf_name)                       \
const FFCodec ff_##ctype##_sima_decoder = {                               \
    .p.name         = #ctype "_sima",                                     \
    CODEC_LONG_NAME("SiMa.ai MLSoC " #CTYPE " decoder"),                  \
    .p.type         = AVMEDIA_TYPE_VIDEO,                                 \
    .p.id           = AV_CODEC_ID_##CTYPE,                                \
    .priv_data_size = sizeof(SimaDecContext),                             \
    .p.priv_class   = &sima_dec_class,                                    \
    .init           = ff_sima_dec_init,                                   \
    FF_CODEC_RECEIVE_FRAME_CB(ff_sima_dec_receive_frame),                 \
    .close          = ff_sima_dec_close,                                  \
    .flush          = ff_sima_dec_flush,                                  \
    .bsfs           = bsf_name,                                           \
    .p.capabilities = AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_DELAY |        \
                      AV_CODEC_CAP_AVOID_PROBING,                         \
    .caps_internal  = FF_CODEC_CAP_NOT_INIT_THREADSAFE |                  \
                      FF_CODEC_CAP_INIT_CLEANUP,                          \
    .p.wrapper_name = "sima",                                             \
}

DEFINE_SIMA_DECODER(h264, H264, "h264_mp4toannexb");
DEFINE_SIMA_DECODER(hevc, HEVC, "hevc_mp4toannexb");
