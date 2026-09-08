/**
 * ffmpeg-vms-detector — the VMS workload end to end, on the FFmpeg path.
 *
 *   h264_sima decode -> YOLO on the MLA -> draw boxes into the frame -> h264_sima encode -> file
 *
 * This is the shape the customer actually needs (decode, detect, annotate, save) and the one
 * the Neat graph path could not do: reaching the pixels there collapsed throughput to ~0.1 fps.
 * Here the decoded frame is an ordinary AVFrame in host memory, so drawing is a plain memory
 * write, and the encoder consumes the annotated frame directly.
 *
 * Two decoder/encoder behaviours this exercises on purpose:
 *   - `packed_out=1`  : the decoder emits the hardware's tightly packed NV12 layout, so the
 *                       frame can be handed to the MLA as a zero-copy cv::Mat header AND
 *                       wrapped by the encoder without a repacking copy.
 *   - `zerocopy_in=1` : the encoder wraps the annotated AVFrame instead of copying it.
 *
 * All streams share ONE model (one load, one MLA route, many sources), which is the pattern
 * that scales on this silicon. Inference is serialised behind a mutex because the MLA is a
 * single co-processor anyway.
 */
#include <set>
#include <sstream>
#include <neat.h>
#include <pipeline/DetectionTypes.h>
#include <nodes/common/Output.h>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <algorithm>
#include <string>
#include <thread>
#include <vector>
#include <unordered_map>
#include <queue>
#include <condition_variable>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
}

namespace neat = simaai::neat;

namespace {

struct Config {
  int streams = 4;
  std::string src = "/media/nvme/seamtest.mp4";
  std::string model = "/media/nvme/yolo26app/yolo26n_toolchain_int8_mpk.tar.gz";
  std::string out_dir = "/media/nvme/vmsout";
  int save_stream = 0;   // which stream's annotated output is written to disk; -1 = all
  int secs = 30;
  int width = 1280, height = 720, fps = 30;
  int bitrate_k = 3000;
  float score = 0.60f, nms = 0.35f;   // 0.50 boxes more distant vehicles; 0.60 is stricter
  int top_k = 50;
  /* The model's own NMS only suppresses boxes that overlap each other heavily.
   * A detection spanning most of the scene has low IoU with every small box, so
   * NMS keeps it — these show up as full-width rectangles over the image. Filter
   * on geometry as well as score. Fractions are of the full frame area. */
  float max_area = 0.04f;   // drop boxes larger than this fraction of the frame
  float min_area = 0.0002f; // drop specks (~184 px at 720p)
  float max_ar   = 8.0f;    // drop extreme slivers (w:h or h:w beyond this)
  int   dump_boxes = 0;     // print the first N decoded box sets, then stop
  /* COCO ids to keep. The worst offenders on a road scene are class 6 (train)
   * boxes covering a third to half the frame; restricting to the classes that
   * can actually appear removes them without touching real vehicles.
   * 0 person, 1 bicycle, 2 car, 3 motorcycle, 5 bus, 7 truck. */
  std::string classes = "0,1,2,3,5,7";
  std::set<int> class_ok;
  int packed_out = 1, zerocopy_in = 1;
  int flush_in_place = -1;   // -1 = leave the codec default
  /* Each decode channel reserves this many output buffers of CMA. The codec
   * defaults to 16, which is fine for a few streams but exhausts the pool at
   * high channel counts (12 cameras = 24 channels) — where it shows up as a
   * hang rather than a clean acquisition failure. 8 halves the reservation. */
  int num_out_buf = -1;      // -1 = leave the codec default
  bool draw = true;
  bool infer = true;
  int infer_every = 1;   // run detection on every Nth frame
  /* Feeding NV12 straight to the model's preprocess would remove a full-frame
   * CPU colour conversion per inference. The preprocess stage does support NV12
   * — that is exactly how the in-graph path runs (SimaDecode -> CapsRaw("NV12")
   * -> Model, with the frames staying in GStreamer buffers throughout).
   *
   * It is the APPLICATION PUSH path that has no NV12 entry point. Tried and
   * measured, all on 2026-08-14:
   *   - Tensor::from_cv_mat(mat, NV12, EV74)      -> "unsupported pixel format"
   *   - Tensor::from_cv_mat_view(mat, NV12)       -> "unsupported pixel format"
   *   - Tensor::from_vector(raw bytes) + a Sample tagged video/x-raw + NV12,
   *     pushed into an Input built from model->input_appsrc_options(false)
   *     (the planner's own media-mode options) -> every push rejected.
   * A media-mode appsrc wants a video buffer, and no public Tensor constructor
   * produces an NV12 image tensor, so the two cannot be joined from outside.
   *
   * The supported way to get NV12 inference with no conversion is the in-graph
   * path — but that is the path where the application cannot reach the pixels,
   * which is the whole reason this example decodes with FFmpeg instead. Kept as
   * a flag to retest if an NV12-capable input path is added. */
  int nv12_direct = 0;
};

int arg_int(int c, char** v, const char* k, int d) {
  for (int i = 1; i + 1 < c; i++) if (!std::strcmp(v[i], k)) return std::atoi(v[i + 1]);
  return d;
}
float arg_f(int c, char** v, const char* k, float d) {
  for (int i = 1; i + 1 < c; i++) if (!std::strcmp(v[i], k)) return (float)std::atof(v[i + 1]);
  return d;
}
std::string arg_s(int c, char** v, const char* k, std::string d) {
  for (int i = 1; i + 1 < c; i++) if (!std::strcmp(v[i], k)) return v[i + 1];
  return d;
}
bool arg_flag(int c, char** v, const char* k) {
  for (int i = 1; i < c; i++) if (!std::strcmp(v[i], k)) return true;
  return false;
}

/* Draw a box outline straight into the NV12 luma plane — the cheapest possible
 * annotation: ~2*(w+h) bytes per box, no colour conversion, no extra buffer. */
void draw_box_luma(AVFrame* f, const neat::Box& b, uint8_t v, int thick) {
  const int W = f->width, H = f->height, ls = f->linesize[0];
  uint8_t* Y = f->data[0];
  int x1 = std::max(0, std::min(W - 1, (int)b.x1));
  int x2 = std::max(0, std::min(W - 1, (int)b.x2));
  int y1 = std::max(0, std::min(H - 1, (int)b.y1));
  int y2 = std::max(0, std::min(H - 1, (int)b.y2));
  if (x2 <= x1 || y2 <= y1) return;
  for (int t = 0; t < thick; t++) {
    const int yt = std::min(H - 1, y1 + t), yb = std::max(0, y2 - t);
    std::memset(Y + (size_t)yt * ls + x1, v, (size_t)(x2 - x1 + 1));
    std::memset(Y + (size_t)yb * ls + x1, v, (size_t)(x2 - x1 + 1));
    const int xl = std::min(W - 1, x1 + t), xr = std::max(0, x2 - t);
    for (int y = y1; y <= y2; y++) { Y[(size_t)y * ls + xl] = v; Y[(size_t)y * ls + xr] = v; }
  }
}

struct Stats {
  std::atomic<long> decoded{0}, encoded{0}, dets{0}, infers{0}, dropped{0};
  std::atomic<int>  started{0}, failed{0};
  /* Why a decoded box did not survive to be drawn. */
  std::atomic<long> kept{0}, drop_score{0}, drop_big{0}, drop_small{0}, drop_ar{0}, drop_degen{0}, drop_class{0};
};

/* Keep only detections that are plausible objects.
 *
 * The decoder hands back `top_k` slots per inference (50 by default) and the
 * model's NMS has already run, but two kinds of junk still get through: boxes
 * covering most of the frame, which no IoU test removes because they overlap
 * each little box only slightly, and degenerate or sliver boxes. Both are
 * cheap to reject on geometry. */
static std::vector<neat::Box> filter_boxes(const std::vector<neat::Box>& in,
                                           const Config& cfg, Stats& st) {
  const float frame_area = float(cfg.width) * float(cfg.height);
  std::vector<neat::Box> out;
  out.reserve(in.size());
  for (const auto& b : in) {
    const float w = b.x2 - b.x1, h = b.y2 - b.y1;
    if (w <= 1.0f || h <= 1.0f)              { st.drop_degen.fetch_add(1); continue; }
    if (b.score < cfg.score)                 { st.drop_score.fetch_add(1); continue; }
    const float frac = (w * h) / frame_area;
    if (frac > cfg.max_area)                 { st.drop_big.fetch_add(1);   continue; }
    if (frac < cfg.min_area)                 { st.drop_small.fetch_add(1); continue; }
    const float ar = (w > h) ? w / h : h / w;
    if (ar > cfg.max_ar)                     { st.drop_ar.fetch_add(1);    continue; }
    if (!cfg.class_ok.empty() && !cfg.class_ok.count(b.class_id))
                                             { st.drop_class.fetch_add(1); continue; }
    out.push_back(b);
  }
  st.kept.fetch_add((long)out.size());
  return out;
}

/* Bounded hand-off between a stream's decode thread and its encode thread, so
 * decode and encode overlap instead of paying both latencies per frame. */
class FrameQueue {
 public:
  explicit FrameQueue(size_t cap) : cap_(cap) {}
  /* Takes ownership. Returns false if the deadline passed before space freed —
   * an over-subscribed encoder must never pin the decode thread indefinitely. */
  bool push(AVFrame* f, std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lk(mu_);
    if (!cv_.wait_until(lk, deadline, [&] { return q_.size() < cap_ || closed_; })) {
      av_frame_free(&f);            // encoder is not draining; give up on this frame
      return false;
    }
    if (closed_) { av_frame_free(&f); return false; }
    q_.push(f); lk.unlock(); cv_.notify_all();
    return true;
  }
  AVFrame* pop() {                           // caller frees; nullptr = finished
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait(lk, [&] { return !q_.empty() || closed_; });
    if (q_.empty()) return nullptr;
    AVFrame* f = q_.front(); q_.pop(); lk.unlock(); cv_.notify_all();
    return f;
  }
  void close() {
    { std::lock_guard<std::mutex> g(mu_); closed_ = true; }
    cv_.notify_all();
  }
 private:
  size_t cap_;
  bool closed_ = false;
  std::queue<AVFrame*> q_;
  std::mutex mu_;
  std::condition_variable cv_;
};

/* Most recent detections per stream. The video path never waits on inference:
 * it draws whatever the detector produced last, which is what a VMS does. */
struct BoxStore {
  std::mutex mu;
  std::unordered_map<std::string, std::vector<neat::Box>> latest;
  void put(const std::string& sid, std::vector<neat::Box> b) {
    std::lock_guard<std::mutex> g(mu); latest[sid] = std::move(b);
  }
  std::vector<neat::Box> get(const std::string& sid) {
    std::lock_guard<std::mutex> g(mu);
    auto it = latest.find(sid); return it == latest.end() ? std::vector<neat::Box>{} : it->second;
  }
};

/* Hardware codec channels are a shared, finite resource. Bringing one up and
 * tearing one down BOTH touch the same shared state in the codec plugin (the
 * client to the codec daemon, and a refcounted platform object that is
 * destroyed when the last channel goes away). Creating channels on one thread
 * while another thread destroys them races on that refcount, which is what
 * crashed teardown at high stream counts: the last release freed the platform
 * while a late stream was still acquiring.
 *
 * So the SAME lock guards acquisition and release, and there is exactly one
 * locking discipline. It costs nothing at steady state — each is once per
 * stream. */
std::mutex g_channel_mu;

/* One camera: demux -> hardware decode -> (async detect) -> annotate -> hardware encode -> file. */
void run_stream(const Config& cfg, int idx, neat::Model::Runner* runner, std::mutex& push_mu,
                BoxStore& store, Stats& st, std::atomic<bool>& stop,
                std::chrono::steady_clock::time_point t_end) {
  const std::string sid = std::to_string(idx);
  AVFormatContext* fmt = nullptr;
  AVCodecContext*  dc  = nullptr;
  AVCodecContext*  ec  = nullptr;
  AVPacket*        pkt = nullptr;
  FILE*            out = nullptr;
  AVFrame*         frm = nullptr;

  /* One exit path. A stream that cannot start must release what it took and let
   * the remaining streams carry on — the hardware has a finite number of codec
   * channels, so failing to start is an expected outcome, not a crash. */
  auto cleanup = [&] {
    if (out) { fclose(out); out = nullptr; }
    if (frm) av_frame_free(&frm);
    if (pkt) av_packet_free(&pkt);
    /* Releasing codec contexts destroys hardware channels — same shared state
     * as acquiring them, so take the same lock. */
    {
      std::lock_guard<std::mutex> g(g_channel_mu);
      if (dc) avcodec_free_context(&dc);
      if (ec) avcodec_free_context(&ec);
    }
    if (fmt) avformat_close_input(&fmt);
  };

  /* "%N" in --src expands to this stream's index, zero-padded to two digits,
   * so one invocation can pull a distinct camera per stream
   * (rtsp://host:8554/mystream_720p%N -> ...p01, ...p02, ...). */
  std::string url = cfg.src;
  {
    const std::string tok = "%N";
    const size_t at = url.find(tok);
    if (at != std::string::npos) {
      char n[8];
      snprintf(n, sizeof n, "%02d", idx + 1);
      url.replace(at, tok.size(), n);
    }
  }

  /* RTSP over UDP silently loses packets under load, which would show up as a
   * codec deficiency rather than a network one. Force TCP so a capacity number
   * measures the board. */
  AVDictionary* iopt = nullptr;
  if (url.rfind("rtsp://", 0) == 0) {
    av_dict_set(&iopt, "rtsp_transport", "tcp", 0);
    /* "timeout", not the long-removed "stimeout": an unknown key is silently
     * ignored, leaving socket I/O with no deadline, and a stalled RTSP server
     * then hangs the stream forever instead of failing it. */
    av_dict_set(&iopt, "timeout", "5000000", 0);
  }
  const int oret = avformat_open_input(&fmt, url.c_str(), nullptr, &iopt);
  if (av_dict_count(iopt)) {                 /* anything left over was not understood */
    const AVDictionaryEntry* e = nullptr;
    while ((e = av_dict_iterate(iopt, e)))
      std::cerr << "[" << idx << "] input option ignored: " << e->key << "\n";
  }
  av_dict_free(&iopt);
  if (oret < 0) {
    std::cerr << "[" << idx << "] cannot open " << url << "\n";
    st.failed.fetch_add(1); cleanup(); return;
  }
  avformat_find_stream_info(fmt, nullptr);
  int vs = -1;
  for (unsigned i = 0; i < fmt->nb_streams; i++)
    if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { vs = (int)i; break; }
  if (vs < 0) {
    std::cerr << "[" << idx << "] no video stream in " << url << "\n";
    st.failed.fetch_add(1); cleanup(); return;
  }

  const AVCodec* dec = avcodec_find_decoder_by_name("h264_sima");
  const AVCodec* enc = avcodec_find_encoder_by_name("h264_sima");
  if (!dec || !enc) {
    std::cerr << "sima codecs not found — is the patched FFmpeg on LD_LIBRARY_PATH?\n";
    st.failed.fetch_add(1); cleanup(); return;
  }

  dc = avcodec_alloc_context3(dec);
  if (!dc) { st.failed.fetch_add(1); cleanup(); return; }
  avcodec_parameters_to_context(dc, fmt->streams[vs]->codecpar);
  dc->pkt_timebase = fmt->streams[vs]->time_base;
  av_opt_set_int(dc->priv_data, "packed_out", cfg.packed_out, 0);
  if (cfg.flush_in_place >= 0)
    av_opt_set_int(dc->priv_data, "flush_in_place", cfg.flush_in_place, 0);
  if (cfg.num_out_buf > 0)
    av_opt_set_int(dc->priv_data, "num_out_buf", cfg.num_out_buf, 0);
  /* Channel acquisition is serialised, so with many streams a late arrival can
   * reach this point after the measurement window has already closed. Starting
   * it then would only delay shutdown, so skip it. */
  if (std::chrono::steady_clock::now() >= t_end) {
    std::cerr << "[" << idx << "] not started — run window elapsed while waiting for a "
                 "hardware channel\n";
    st.failed.fetch_add(1); cleanup(); return;
  }
  std::unique_lock<std::mutex> open_lk(g_channel_mu);   /* serialise channel acquisition */
  if (std::chrono::steady_clock::now() >= t_end) {
    open_lk.unlock();
    std::cerr << "[" << idx << "] not started — run window elapsed while waiting for a "
                 "hardware channel\n";
    st.failed.fetch_add(1); cleanup(); return;
  }
  if (!dc || avcodec_open2(dc, dec, nullptr) < 0) {
    open_lk.unlock();
    std::cerr << "[" << idx << "] decode channel could not start — hardware channel limit reached; "
                 "this stream is skipped\n";
    st.failed.fetch_add(1); cleanup(); return;
  }

  ec = avcodec_alloc_context3(enc);
  if (!ec) { open_lk.unlock(); st.failed.fetch_add(1); cleanup(); return; }
  ec->width = cfg.width; ec->height = cfg.height;
  ec->pix_fmt = AV_PIX_FMT_NV12;
  ec->time_base = AVRational{1, cfg.fps};
  ec->framerate = AVRational{cfg.fps, 1};
  ec->bit_rate = (int64_t)cfg.bitrate_k * 1000;
  av_opt_set_int(ec->priv_data, "zerocopy_in", cfg.zerocopy_in, 0);
  if (!ec || avcodec_open2(ec, enc, nullptr) < 0) {
    open_lk.unlock();
    std::cerr << "[" << idx << "] encode channel could not start — hardware channel limit reached; "
                 "this stream is skipped\n";
    st.failed.fetch_add(1); cleanup(); return;
  }
  st.started.fetch_add(1);
  open_lk.unlock();                                  /* channels are up; run concurrently */

  if (cfg.save_stream < 0 ? (cfg.save_stream == -1) : (cfg.save_stream == idx)) {
    const std::string path = cfg.out_dir + "/stream" + std::to_string(idx) + "_annotated.h264";
    out = fopen(path.c_str(), "wb");
  }

  pkt = av_packet_alloc();
  frm = av_frame_alloc();
  int64_t seen = 0;
  bool stalled = false;   /* encoder stopped draining; leave rather than hang */

  /* Encode runs on its own thread so it overlaps decode of the next frame. */
  FrameQueue fq(4);
  std::thread encoder([&] {
    AVPacket* opkt = av_packet_alloc();
    int64_t pts = 0;
    while (AVFrame* f = fq.pop()) {
      f->pts = pts++;
      if (avcodec_send_frame(ec, f) == 0) {
        while (avcodec_receive_packet(ec, opkt) == 0) {
          st.encoded.fetch_add(1);
          if (out) fwrite(opkt->data, 1, opkt->size, out);
          av_packet_unref(opkt);
        }
      }
      av_frame_free(&f);
    }
    avcodec_send_frame(ec, nullptr);
    while (avcodec_receive_packet(ec, opkt) == 0) {
      st.encoded.fetch_add(1);
      if (out) fwrite(opkt->data, 1, opkt->size, out);
      av_packet_unref(opkt);
    }
    av_packet_free(&opkt);
  });

  while (!stalled && !stop.load() && std::chrono::steady_clock::now() < t_end) {
    if (av_read_frame(fmt, pkt) < 0) {                 // loop the clip
      av_seek_frame(fmt, vs, 0, AVSEEK_FLAG_BACKWARD);
      avcodec_flush_buffers(dc);
      continue;
    }
    if (pkt->stream_index != vs) { av_packet_unref(pkt); continue; }
    if (avcodec_send_packet(dc, pkt) < 0) { av_packet_unref(pkt); continue; }
    av_packet_unref(pkt);

    while (!stalled && avcodec_receive_frame(dc, frm) == 0) {
      st.decoded.fetch_add(1);

      /* Submit for detection without waiting for the result. */
      if (cfg.infer && runner && (seen++ % cfg.infer_every) == 0 &&
          frm->format == AV_PIX_FMT_NV12 && frm->linesize[0] == frm->width &&
          frm->linesize[1] == frm->width &&
          frm->data[1] == frm->data[0] + (size_t)frm->width * frm->height) {
        /* Zero-copy NV12 view of the decoded frame — valid because packed_out
         * gives one contiguous, tightly packed block. */
        cv::Mat nv12(frm->height * 3 / 2, frm->width, CV_8UC1, frm->data[0], frm->linesize[0]);
        try {
          neat::Sample in;
          in.kind = neat::SampleKind::Tensor;
          if (cfg.nv12_direct) {
            /* The model's preprocess stage is configured for NV12, so the frame
             * goes to the accelerator as-is. No colour conversion on the A65. */
            /* The cv::Mat helpers only cover the RGB/BGR family, so hand the
             * preprocess raw NV12 bytes and declare the format on the Sample. */
            const size_t nbytes = (size_t)frm->width * frm->height * 3 / 2;
            std::vector<uint8_t> raw(frm->data[0], frm->data[0] + nbytes);
            in.tensor = neat::Tensor::from_vector(
                raw, {(int64_t)(frm->height * 3 / 2), (int64_t)frm->width, 1},
                neat::Memory::EV74);
            in.media_type = "video/x-raw";
            in.payload_tag = "NV12";
            in.caps_string = "video/x-raw,format=NV12,width=" + std::to_string(frm->width) +
                             ",height=" + std::to_string(frm->height) +
                             ",framerate=" + std::to_string(cfg.fps) + "/1";
          } else {
            /* Legacy path: convert to BGR on the CPU first — a full-frame
             * operation per inference, kept only for comparison. */
            cv::Mat bgr;
            cv::cvtColor(nv12, bgr, cv::COLOR_YUV2BGR_NV12);
            in.tensor = neat::Tensor::from_cv_mat(bgr, neat::ImageType::BGR, neat::Memory::EV74);
          }
          in.stream_id = sid;
          std::lock_guard<std::mutex> g(push_mu);
          if (runner->push(in)) st.infers.fetch_add(1);
          else                  st.dropped.fetch_add(1);
        } catch (const std::exception& e) {
          static std::once_flag once;
          std::call_once(once, [&] { std::cerr << "[infer] " << e.what() << "\n"; });
          st.dropped.fetch_add(1);
        }
      }

      if (cfg.draw) {
        const auto boxes = store.get(sid);
        if (!boxes.empty()) {
          /* The decoder may hand back a read-only frame that still refers to
           * hardware memory it owns (a zero-copy carrier). Drawing into that
           * directly would mutate a buffer we do not own and that the encoder
           * may forward as-is. av_frame_make_writable() copies only when the
           * frame is actually shared, so frames with no detections keep the
           * zero-copy path and only annotated frames pay for a copy. */
          if (av_frame_make_writable(frm) < 0) {
            static std::once_flag once;
            std::call_once(once, [] {
              std::cerr << "[draw] could not obtain a writable frame; skipping overlay\n"; });
          } else {
            for (const auto& b : boxes)      /* already score- and geometry-filtered */
              draw_box_luma(frm, b, 235, 2);
          }
        }
      }

      AVFrame* q = av_frame_clone(frm);      /* refcounted: no pixel copy */
      av_frame_unref(frm);
      if (!q) { stalled = true; break; }
      if (!fq.push(q, t_end)) {              /* deadline reached, or shutting down */
        if (std::chrono::steady_clock::now() < t_end)
          stalled = true;                    /* genuinely not draining */
        break;
      }
    }
  }

  if (stalled)
    std::cerr << "[" << idx << "] encoder stopped draining (hardware over-subscribed); "
                 "stream ended early\n";
  fq.close();
  encoder.join();
  cleanup();
}

}  // namespace

int main(int argc, char** argv) {
  Config cfg;
  cfg.streams     = arg_int(argc, argv, "--streams", cfg.streams);
  cfg.src         = arg_s(argc, argv, "--src", cfg.src);
  cfg.model       = arg_s(argc, argv, "--model", cfg.model);
  cfg.out_dir     = arg_s(argc, argv, "--out-dir", cfg.out_dir);
  cfg.save_stream = arg_int(argc, argv, "--save-stream", cfg.save_stream);
  cfg.secs        = arg_int(argc, argv, "--secs", cfg.secs);
  cfg.fps         = arg_int(argc, argv, "--fps", cfg.fps);
  cfg.score       = arg_f(argc, argv, "--score", cfg.score);
  cfg.top_k       = arg_int(argc, argv, "--top-k", cfg.top_k);
  cfg.nms         = arg_f(argc, argv, "--nms", cfg.nms);
  cfg.max_area    = arg_f(argc, argv, "--max-area", cfg.max_area);
  cfg.min_area    = arg_f(argc, argv, "--min-area", cfg.min_area);
  cfg.max_ar      = arg_f(argc, argv, "--max-ar", cfg.max_ar);
  cfg.dump_boxes  = arg_int(argc, argv, "--dump-boxes", cfg.dump_boxes);
  cfg.classes     = arg_s(argc, argv, "--classes", cfg.classes);
  if (cfg.classes != "all") {                       /* "all" disables the allowlist */
    std::stringstream cs(cfg.classes);
    std::string tok;
    while (std::getline(cs, tok, ',')) if (!tok.empty()) cfg.class_ok.insert(std::stoi(tok));
  }
  cfg.packed_out  = arg_int(argc, argv, "--packed-out", cfg.packed_out);
  cfg.flush_in_place = arg_int(argc, argv, "--flush-in-place", cfg.flush_in_place);
  cfg.num_out_buf = arg_int(argc, argv, "--num-out-buf", cfg.num_out_buf);
  cfg.zerocopy_in = arg_int(argc, argv, "--zerocopy-in", cfg.zerocopy_in);
  cfg.infer_every = std::max(1, arg_int(argc, argv, "--infer-every", cfg.infer_every));
  cfg.nv12_direct = arg_int(argc, argv, "--nv12-direct", cfg.nv12_direct);
  if (arg_flag(argc, argv, "--no-draw"))  cfg.draw = false;
  if (arg_flag(argc, argv, "--no-infer")) cfg.infer = false;

  std::cout << "streams=" << cfg.streams << " secs=" << cfg.secs
            << " packed_out=" << cfg.packed_out << " zerocopy_in=" << cfg.zerocopy_in
            << " flush_in_place=" << cfg.flush_in_place << " num_out_buf=" << cfg.num_out_buf
            << " infer=" << (cfg.infer ? 1 : 0) << " infer_every=" << cfg.infer_every
            << " draw=" << (cfg.draw ? 1 : 0)
            << " nv12_direct=" << cfg.nv12_direct << "\nsrc=" << cfg.src << "\n" << std::flush;

  neat::Model::Options mo;
  mo.preprocess.kind = neat::InputKind::Image;
  mo.preprocess.enable = neat::AutoFlag::On;
  mo.preprocess.color_convert.input_format = cfg.nv12_direct
      ? neat::PreprocessColorFormat::NV12    /* decoder-native: no CPU conversion */
      : neat::PreprocessColorFormat::BGR;
  mo.preprocess.preset = neat::NormalizePreset::COCO_YOLO;
  mo.decode_type = neat::BoxDecodeType::YoloV26;
  mo.score_threshold = cfg.score;
  mo.nms_iou_threshold = cfg.nms;
  mo.top_k = cfg.top_k;

  std::unique_ptr<neat::Model> model;
  std::unique_ptr<neat::Model::Runner> runner;
  if (cfg.infer) {
    try {
      model = std::make_unique<neat::Model>(cfg.model, mo);
      runner = std::make_unique<neat::Model::Runner>(model->build());
    } catch (const std::exception& e) {
      std::cerr << "model load failed: " << e.what() << "\n";
      return 1;
    }
    std::cout << "model loaded (streaming Runner)\n" << std::flush;
  }

  Stats st;
  BoxStore store;
  std::mutex push_mu;
  std::atomic<bool> stop{false};

  /* Detections arrive asynchronously and are attributed back by stream_id. */
  std::thread puller;
  std::atomic<int> dumped{0};
  if (cfg.infer) {
    puller = std::thread([&] {
      while (!stop.load()) {
        try {
          neat::Sample s = runner->pull(200);
          if (s.empty()) continue;
          const neat::Tensor* t = nullptr;
          if (s.tensor.has_value())    t = &s.tensor.value();
          else if (!s.tensors.empty()) t = &s.tensors.front();
          if (t == nullptr) continue;
          auto raw = neat::decode_bbox_tensor(*t, cfg.width, cfg.height, cfg.top_k, false).boxes;
          if (cfg.dump_boxes > 0 && dumped.fetch_add(1) < cfg.dump_boxes) {
            const float fa = float(cfg.width) * float(cfg.height);
            std::cerr << "[boxes] " << raw.size() << " decoded\n";
            for (const auto& b : raw)
              std::cerr << "  score=" << b.score << " cls=" << b.class_id
                        << " area=" << ((b.x2 - b.x1) * (b.y2 - b.y1)) / fa
                        << " wh=" << (b.x2 - b.x1) << "x" << (b.y2 - b.y1) << "\n";
          }
          auto boxes = filter_boxes(raw, cfg, st);
          st.dets.fetch_add((long)boxes.size());
          store.put(s.stream_id.empty() ? std::string("0") : s.stream_id, std::move(boxes));
        } catch (const std::exception&) { break; }
      }
    });
  }

  const auto t0 = std::chrono::steady_clock::now();
  /* Bringing up hardware channels is serialised, so a large stream count starts
   * staggered. Share one deadline so the measurement window is the same for all
   * streams and the process always terminates. */
  const auto t_end = t0 + std::chrono::seconds(cfg.secs) +
                     std::chrono::seconds(cfg.streams);   /* + start-up allowance */
  std::vector<std::thread> th;
  for (int i = 0; i < cfg.streams; i++)
    th.emplace_back([&, i] { run_stream(cfg, i, runner.get(), push_mu, store, st, stop, t_end); });
  for (auto& t : th) t.join();
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  stop.store(true);
  if (puller.joinable()) puller.join();
  if (runner) runner->close();

  const int ran = std::max(1, st.started.load());
  const double dec_fps = st.decoded.load() / secs;
  const double enc_fps = st.encoded.load() / secs;
  const double inf_fps = st.infers.load() / secs;
  std::cout << "\n=== " << cfg.streams << " streams, " << secs << "s ==="
            << "\nstreams    " << st.started.load() << " of " << cfg.streams << " started"
               << (st.failed.load() ? "  (" + std::to_string(st.failed.load()) + " could not start)" : "")
            << "\ndecoded    " << st.decoded.load() << "  (" << dec_fps << " fps agg, "
            << dec_fps / ran << " fps/stream)"
            << "\nsubmitted  " << st.infers.load() << "  (" << inf_fps << " fps agg)"
            << "  dropped " << st.dropped.load()
            << "\nencoded    " << st.encoded.load() << "  (" << enc_fps << " fps agg, "
            << enc_fps / ran << " fps/stream)"
            << "\ndetections " << st.dets.load() << " drawn"
            << "  (dropped: score " << st.drop_score.load()
            << ", too-large " << st.drop_big.load()
            << ", too-small " << st.drop_small.load()
            << ", sliver " << st.drop_ar.load()
            << ", degenerate " << st.drop_degen.load()
            << ", wrong-class " << st.drop_class.load() << ")"
            << "\nrealtime   " << (st.failed.load() == 0 && enc_fps / ran >= cfg.fps * 0.9 ? "YES" : "NO")
            << " (target " << cfg.fps << " fps/stream)\n";
  return 0;
}
