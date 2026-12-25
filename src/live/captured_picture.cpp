// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/captured_picture.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
}

#include <algorithm>
#include <cstring>
#include <new>
#include <stdexcept>

namespace framaleon::live {

CapturedPicture::CapturedPicture() : picture_(av_frame_alloc()) {
    if (!picture_) throw std::bad_alloc();
}

CapturedPicture::~CapturedPicture() {
    avcodec_free_context(&jpeg_);
    av_packet_free(&packet_);
    av_frame_free(&picture_);
}

const AVFrame* CapturedPicture::read(const CaptureMode& mode, const CaptureColors& colors, uint8_t* data, size_t bytes,
                                     int stride) {
    av_frame_unref(picture_);
    if (!(mode.format == PixelFormat::Mjpeg ? decodeJpeg(data, bytes) : wrap(mode, data, bytes, stride))) return nullptr;
    picture_->colorspace = colors.bt709 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    picture_->color_range = colors.full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    return picture_;
}

bool CapturedPicture::wrap(const CaptureMode& mode, uint8_t* data, size_t bytes, int stride) {
    static constexpr AVPixelFormat kFormats[] = {AV_PIX_FMT_NV12, AV_PIX_FMT_YUYV422, AV_PIX_FMT_UYVY422,
                                                 AV_PIX_FMT_YUV420P};
    const int width = int(mode.width), height = int(mode.height);
    const bool packed = mode.format == PixelFormat::Yuyv || mode.format == PixelFormat::Uyvy;
    stride = std::max(stride, packed ? 2 * width : width);
    const size_t luma = size_t(stride) * size_t(height);
    if (bytes < (packed ? luma : luma * 3 / 2)) return false;   // cut short
    picture_->width = width;
    picture_->height = height;
    picture_->format = kFormats[int(mode.format)];
    picture_->data[0] = data;
    picture_->linesize[0] = stride;
    if (mode.format == PixelFormat::Nv12) {
        picture_->data[1] = data + luma;
        picture_->linesize[1] = stride;
    } else if (mode.format == PixelFormat::Yuv420) {
        picture_->data[1] = data + luma;
        picture_->data[2] = data + luma + luma / 4;
        picture_->linesize[1] = picture_->linesize[2] = stride / 2;
    }
    return true;
}

bool CapturedPicture::decodeJpeg(const uint8_t* data, size_t bytes) {
    if (!jpeg_) {
        jpeg_ = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_MJPEG));
        packet_ = av_packet_alloc();
        if (!jpeg_ || !packet_) throw std::bad_alloc();
        jpeg_->thread_count = 1;   // more threads would hold frames back
        jpeg_->log_level_offset = 16;   // damaged frames are skipped quietly
        if (avcodec_open2(jpeg_, nullptr, nullptr) < 0) throw std::runtime_error("Could not open the MJPEG decoder");
    }
    // The decoder reads a little past the end, so it gets a padded copy.
    if (av_new_packet(packet_, int(bytes)) < 0) return false;
    std::memcpy(packet_->data, data, bytes);
    const bool sent = avcodec_send_packet(jpeg_, packet_) == 0;
    av_packet_unref(packet_);
    return sent && avcodec_receive_frame(jpeg_, picture_) == 0;
}

} // namespace framaleon::live
