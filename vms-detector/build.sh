#!/bin/bash
# Build ffmpeg-vms-detector on the Modalix board.
#
#   FF=/path/to/ffmpeg/_install ./build.sh
#
# FF must point at the prefix produced by ../install.sh (the directory holding
# include/ and lib/). The default matches install.sh's default build location.
set -e
cd "$(dirname "$0")"

FF="${FF:-/media/nvme/ffmpeg_support_build/FFmpeg-sima/_install}"
if [ ! -d "$FF/include/libavcodec" ]; then
  echo "error: no FFmpeg build at FF=$FF" >&2
  echo "       run ../install.sh first, or set FF=/path/to/_install" >&2
  exit 1
fi

# -std=c++20      : the Neat headers use std::span
# -DSIMA_WITH_OPENCV : without it every cv::Mat entry point in the Neat headers
#                      is compiled out and Tensor::from_cv_mat "does not exist"
g++ -O2 -std=c++20 -DSIMA_WITH_OPENCV main.cpp -o ffmpeg-vms-detector \
  -I"$FF/include" \
  $(pkg-config --cflags opencv4 gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0) \
  -L"$FF/lib" -lavformat -lavcodec -lavutil \
  -lsima_neat $(pkg-config --libs opencv4 gstreamer-1.0) \
  -lopencv_imgproc -lpthread -Wl,-rpath,"$FF/lib"

echo "built: $(pwd)/ffmpeg-vms-detector"
echo "run:   LD_LIBRARY_PATH=$FF/lib SIMA_ALLOW_INPUTSTREAM_CPU_TO_EV74_COPY=1 \\"
echo "         ./ffmpeg-vms-detector --streams 4 --src <file> --model <mpk.tar.gz>"
