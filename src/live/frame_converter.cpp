// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/frame_converter.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace framaleon::live {

FrameConverter::FrameConverter(uint32_t width, uint32_t height, int threads)
    : width_(width), height_(height), threads_(threads) {
    if (width % 2 || height % 2) throw std::runtime_error("The processing size must be even");
}

FrameConverter::~FrameConverter() { sws_freeContext(sws_); }

void FrameConverter::convert(const AVFrame& source, Frame& output) {
    // The "J" formats are the plain ones with full range.
    int format = source.format;
    if (format == AV_PIX_FMT_YUVJ420P) format = AV_PIX_FMT_YUV420P;
    else if (format == AV_PIX_FMT_YUVJ422P) format = AV_PIX_FMT_YUV422P;
    else if (format == AV_PIX_FMT_YUVJ444P) format = AV_PIX_FMT_YUV444P;
    const bool full = source.color_range == AVCOL_RANGE_JPEG ||
                      (format != source.format && source.color_range != AVCOL_RANGE_MPEG);
    const uint32_t W = width_, H = height_;
    output.resize(size_t(W) * H * 3 / 2);
    uint8_t* const luma = output.data();
    uint8_t* const chroma = luma + size_t(W) * H;
    if (source.format == AV_PIX_FMT_NV12 && source.width == int(W) && source.height == int(H) &&
        source.colorspace == AVCOL_SPC_BT709 && source.color_range == AVCOL_RANGE_MPEG) {
        for (uint32_t y = 0; y < H; ++y) std::memcpy(luma + size_t(y) * W, source.data[0] + y * source.linesize[0], W);
        for (uint32_t y = 0; y < H / 2; ++y) {
            std::memcpy(chroma + size_t(y) * W, source.data[1] + y * source.linesize[1], W);
        }
        return;
    }
    int w = int(W), h = int(H);
    if (int64_t(source.width) * H != int64_t(source.height) * W) {
        const double scale = std::min(double(W) / source.width, double(H) / source.height);
        w = std::max(2, int(source.width * scale) & ~1);
        h = std::max(2, int(source.height * scale) & ~1);
    }
    if (!sws_ || sourceWidth_ != source.width || sourceHeight_ != source.height || sourceFormat_ != format ||
        sourceFull_ != full) {
        sws_freeContext(sws_);
        sws_ = sws_alloc_context();
        if (sws_) {
            av_opt_set_int(sws_, "srcw", source.width, 0);
            av_opt_set_int(sws_, "srch", source.height, 0);
            av_opt_set_int(sws_, "src_format", format, 0);
            av_opt_set_int(sws_, "src_range", full, 0);   // or it takes a plain copy for enough
            av_opt_set_int(sws_, "dstw", w, 0);
            av_opt_set_int(sws_, "dsth", h, 0);
            av_opt_set_int(sws_, "dst_format", AV_PIX_FMT_NV12, 0);
            av_opt_set_int(sws_, "sws_flags", SWS_BICUBIC, 0);
            av_opt_set_int(sws_, "threads", threads_, 0);
        }
        if (!sws_ || sws_init_context(sws_, nullptr, nullptr) < 0) {
            sws_freeContext(sws_);
            sws_ = nullptr;
            throw std::runtime_error("swscale cannot convert this video");
        }
        sourceWidth_ = source.width;
        sourceHeight_ = source.height;
        sourceFormat_ = format;
        sourceFull_ = full;
    }
    const int matrix = source.colorspace == AVCOL_SPC_UNSPECIFIED ? SWS_CS_DEFAULT : int(source.colorspace);
    sws_setColorspaceDetails(sws_, sws_getCoefficients(matrix), full,
                             sws_getCoefficients(SWS_CS_ITU709), 0, 0, 1 << 16, 1 << 16);
    if (w != int(W) || h != int(H)) {
        std::memset(luma, 16, size_t(W) * H);
        std::memset(chroma, 128, size_t(W) * H / 2);
    }
    const int x = ((int(W) - w) / 2) & ~1, y = ((int(H) - h) / 2) & ~1;
    uint8_t* const planes[4] = {luma + size_t(y) * W + x, chroma + size_t(y / 2) * W + x, nullptr, nullptr};
    const int strides[4] = {int(W), int(W), 0, 0};
    if (threads_ <= 1) {
        sws_scale(sws_, source.data, source.linesize, 0, source.height, planes, strides);
        return;
    }
    const auto free = [](AVFrame* frame) { av_frame_free(&frame); };
    const std::unique_ptr<AVFrame, decltype(free)> target(av_frame_alloc(), free);
    target->width = w;
    target->height = h;
    target->format = AV_PIX_FMT_NV12;
    for (int i = 0; i < 2; ++i) {
        target->data[i] = planes[i];
        target->linesize[i] = strides[i];
    }
    // swscale takes a reference to the target, so it needs an owner. The memory stays the output's.
    target->buf[0] = av_buffer_create(output.data(), output.size(), [](void*, uint8_t*) {}, nullptr, 0);
    if (!target->buf[0] || sws_scale_frame(sws_, target.get(), &source) < 0) {
        throw std::runtime_error("swscale could not convert a frame");
    }
}

} // namespace framaleon::live
