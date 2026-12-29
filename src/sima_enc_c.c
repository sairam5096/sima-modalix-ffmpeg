/*
 * SiMa.ai MLSoC hardware video encoder - FFCodec registration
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

#include "libavutil/opt.h"
#include "libavutil/pixfmt.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "sima_enc.h"

#define OFFSET(x) offsetof(SimaEncContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM

static const AVOption options[] = {
    { "profile", "encode profile: h264 baseline|main|high, h265 main (empty = default)",
        OFFSET(profile), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VE },
    { "level", "encode level, e.g. 4.0 4.1 4.2 5.0 5.1 5.2 (empty = element default)",
        OFFSET(level), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VE },
    { "sima_encoder", "GStreamer encode element; empty = auto (neatencoder). The legacy simaaiencoder is "
                      "only used when named here explicitly",
        OFFSET(encoder_element), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VE },
    { "queue_frames", "max raw frames buffered toward the HW encoder before input is throttled; "
                      "bounds host memory when the VCU stalls or is over-subscribed (0 = unbounded)",
        OFFSET(queue_frames), AV_OPT_TYPE_INT, { .i64 = 8 }, 0, 1024, VE },
    { "stall_timeout", "seconds with the input queue full and no encoded output before the "
                       "encoder fails with an error instead of waiting; 0 = never",
        OFFSET(stall_timeout), AV_OPT_TYPE_INT, { .i64 = 10 }, 0, 3600, VE },
    { "zerocopy_in", "pass FFmpeg's frame memory to the HW encoder without a packing copy "
                     "when the image is already tightly packed (0 = always copy)",
        OFFSET(zerocopy_in), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, VE },
    { "enc_props", "extra GStreamer properties appended to the encode element; the encoder's input "
                   "pool dominates per-stream CMA, so \"ip-queue-max-buffers=8 ip-queue-min-buffers=4\" "
                   "buys concurrent streams at the cost of less input buffering",
        OFFSET(extra_props), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VE },
    { NULL },
};

static const enum AVPixelFormat sima_enc_pix_fmts[] = {
    AV_PIX_FMT_NV12,
    AV_PIX_FMT_YUV420P,
    AV_PIX_FMT_NONE,
};

/* -g defaults to "unset" (FFmpeg's generic default is 12, far too short for
 * these streams); unset keeps the hardware's frame-rate-derived GOP. */
static const FFCodecDefault sima_enc_defaults[] = {
    { "g", "-1" },
    { NULL },
};

static const AVClass sima_enc_class = {
    .class_name = "sima encoder",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

#define DEFINE_SIMA_ENCODER(ctype, CTYPE)                                 \
const FFCodec ff_##ctype##_sima_encoder = {                               \
    .p.name         = #ctype "_sima",                                     \
    CODEC_LONG_NAME("SiMa.ai MLSoC " #CTYPE " encoder"),                  \
    .p.type         = AVMEDIA_TYPE_VIDEO,                                 \
    .p.id           = AV_CODEC_ID_##CTYPE,                                \
    .p.capabilities = AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_DELAY,         \
    .p.pix_fmts     = sima_enc_pix_fmts,                                  \
    .p.priv_class   = &sima_enc_class,                                    \
    .p.wrapper_name = "sima",                                             \
    .priv_data_size = sizeof(SimaEncContext),                            \
    .defaults       = sima_enc_defaults,                                  \
    .init           = ff_sima_enc_init,                                   \
    FF_CODEC_RECEIVE_PACKET_CB(ff_sima_enc_receive_packet),               \
    .close          = ff_sima_enc_close,                                  \
    .caps_internal  = FF_CODEC_CAP_NOT_INIT_THREADSAFE |                  \
                      FF_CODEC_CAP_INIT_CLEANUP,                          \
    .color_ranges   = AVCOL_RANGE_MPEG,                                   \
}

DEFINE_SIMA_ENCODER(h264, H264);
DEFINE_SIMA_ENCODER(hevc, HEVC);
