/*
 * SiMa.ai MLSoC hardware video decoder wrapper - shared declarations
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

#ifndef AVCODEC_SIMA_DEC_H
#define AVCODEC_SIMA_DEC_H

#include "avcodec.h"

/* Output pixel format selection (the "out_fmt" AVOption). */
enum {
    SIMA_OUT_NV12    = 0,
    SIMA_OUT_YUV420P = 1,
};

/*
 * Private decoder context. C-visible so the FFCodec registration unit
 * (sima_dec_c.c) can size priv_data and expose AVOptions; the C++
 * implementation (sima_dec.cpp) stores all wrapper/threading state behind
 * the opaque "priv" pointer.
 */
typedef struct SimaDecContext {
    const AVClass *avclass;
    int out_fmt;             /* enum above: NV12 (default) or YUV420P       */
    int num_ip_buf;          /* dec-ip-cnt; 0 = leave to the GStreamer elem */
    /* Low-memory defaults (applied unless overridden): the neatdecoder output
     * pool defaults to 30 buffers (~41 MB CMA/stream at 720p) which exhausts the
     * fixed ~1.8 GB CMA pool under many concurrent streams and reboots the board.
     * We default num-buffers=8 + memory-opt=true so multi-stream decode+encode is
     * stable out of the box; both are overridable via AVOption or -props. */
    int num_out_buf;         /* num-buffers; 0 = leave to the elem (default 8) */
    int memory_opt;          /* memory-opt (bool); 1 = on (default)            */
    int dec_fps;             /* framerate substituted when the parsed caps carry
                              * none or 0/1 (neatdecoder treats that as fatal);
                              * 0 = auto (use the container rate, else 30)      */
    int  out_fps;            /* cap the DECODED-output rate to this many fps by
                              * dropping frames at the decoder output (no
                              * downstream videorate, so no buffered decoded
                              * frames draining CMA). 0 = off (emit every frame).
                              * Reduces downstream/inference load, NOT the decode
                              * pixel rate. Rate is measured from frame PTS.    */
    /* On a seek / -stream_loop seam FFmpeg calls .flush. By default we flush the
     * HW decode channel IN PLACE instead of destroying + recreating it: the next
     * segment starts with an IDR that re-syncs the decoder anyway, so a channel
     * teardown is unnecessary — and destructive at scale. When many streams loop
     * the same finite file in lock-step, their seams align and the simultaneous
     * channel destroy+recreate storms the shared VCU (the observed
     * STATUS_INTERNAL_MALFUNCTION cascade). 0 = legacy teardown+recreate. */
    int flush_in_place;      /* 1 = flush channel in place on seam (default)   */
    /* Max compressed bytes buffered toward the HW decoder before we stop
     * accepting input and back-pressure ffmpeg instead. 0 = unbounded (legacy).
     * Unbounded lets a stalled/over-subscribed VCU grow host memory until OOM. */
    int queue_bytes;
    /* Hand decoded frames out in the hardware's packed layout rather than
     * ff_get_buffer's per-plane-padded one, so a downstream SiMa encoder can
     * use the buffer directly instead of repacking it. */
    int packed_out;
    const char *decoder_element; /* GStreamer elem override; NULL = auto    */
    const char *extra_props; /* extra props appended to the decode element  */

    /* v2 decoder admission lease (bind side). A lease is minted out-of-band
     * (Neat Core admit_decoder_graph / an admission manager) and its token is
     * handed to us here; we set decoder-admission-required + the token on the
     * neatdecoder element so the daemon binds the reserved budget. Minting is
     * NOT done here (no public client API in the codec). */
    int   admission_required;    /* 1 -> require a bound lease before START   */
    const char *admission_group_id;    /* group UUID string (empty = none)    */
    int   admission_stream_index;      /* stream index in the group (-1=unset) */
    const char *admission_token_hi;    /* lease token high 64b, decimal string */
    const char *admission_token_lo;    /* lease token low 64b, decimal string  */

    /* Fail (instead of waiting forever) when the hardware decoder has accepted
     * input but produced no frame for this many seconds. 0 = never fail. */
    int stall_timeout;

    void *priv;              /* opaque -> SimaDecPriv (C++)                 */
} SimaDecContext;

#ifdef __cplusplus
extern "C" {
#endif

int  ff_sima_dec_init(AVCodecContext *avctx);
int  ff_sima_dec_receive_frame(AVCodecContext *avctx, AVFrame *frame);
int  ff_sima_dec_close(AVCodecContext *avctx);
void ff_sima_dec_flush(AVCodecContext *avctx);

#ifdef __cplusplus
}
#endif

#endif /* AVCODEC_SIMA_DEC_H */
