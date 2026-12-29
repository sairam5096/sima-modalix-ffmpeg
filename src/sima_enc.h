/*
 * SiMa.ai MLSoC hardware video encoder wrapper - shared declarations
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

#ifndef AVCODEC_SIMA_ENC_H
#define AVCODEC_SIMA_ENC_H

#include "avcodec.h"

/*
 * Private encoder context. C-visible so the FFCodec registration unit
 * (sima_enc_c.c) can size priv_data and expose AVOptions; the C++
 * implementation (sima_enc.cpp) keeps all GStreamer state behind "priv".
 */
typedef struct SimaEncContext {
    const AVClass *avclass;
    const char *profile;          /* enc-profile: baseline|main|high (h264) / main (h265) */
    const char *level;            /* enc-level: e.g. 4.0,4.1,...,5.2; empty = element default */
    const char *encoder_element;  /* GStreamer elem override; NULL = auto (simaaiencoder) */
    /* Max raw input frames buffered toward the HW encoder before we stop
     * accepting input and back-pressure ffmpeg instead. 0 = unbounded (legacy).
     * Unbounded lets a stalled/over-subscribed VCU grow host memory until OOM. */
    int queue_frames;
    /* Hand FFmpeg's own frame memory to the encode element instead of packing
     * a second copy, whenever the image is already tightly packed. */
    int zerocopy_in;
    /* Extra GStreamer properties appended to the encode element, e.g.
     * "ip-queue-max-buffers=8" to shrink the per-stream encoder CMA pool. */
    const char *extra_props;
    int stall_timeout;            /* s with queue full + no output before failing; 0 = never */
    void *priv;                   /* opaque -> SimaEncPriv (C++) */
} SimaEncContext;

#ifdef __cplusplus
extern "C" {
#endif

int ff_sima_enc_init(AVCodecContext *avctx);
int ff_sima_enc_receive_packet(AVCodecContext *avctx, AVPacket *pkt);
int ff_sima_enc_close(AVCodecContext *avctx);

#ifdef __cplusplus
}
#endif

#endif /* AVCODEC_SIMA_ENC_H */
