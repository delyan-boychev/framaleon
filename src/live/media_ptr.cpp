// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/media_ptr.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <new>

namespace framaleon::live {

void MediaDeleter::operator()(AVCodecContext* codec) const { avcodec_free_context(&codec); }
void MediaDeleter::operator()(AVFormatContext* format) const { avformat_close_input(&format); }
void MediaDeleter::operator()(AVFrame* frame) const { av_frame_free(&frame); }
void MediaDeleter::operator()(AVPacket* packet) const { av_packet_free(&packet); }
void MediaDeleter::operator()(SwrContext* resampler) const { swr_free(&resampler); }
void MediaDeleter::operator()(SwsContext* scaler) const { sws_freeContext(scaler); }

MediaPtr<AVFrame> newFrame() {
    MediaPtr<AVFrame> frame(av_frame_alloc());
    if (!frame) throw std::bad_alloc();
    return frame;
}

MediaPtr<AVPacket> newPacket() {
    MediaPtr<AVPacket> packet(av_packet_alloc());
    if (!packet) throw std::bad_alloc();
    return packet;
}

} // namespace framaleon::live
