// SPDX-License-Identifier: GPL-3.0-or-later
// Owners for FFmpeg's objects.
#pragma once

#include <memory>

struct AVCodecContext;
struct AVFormatContext;
struct AVFrame;
struct AVPacket;
struct SwrContext;
struct SwsContext;

namespace framaleon::live {

struct MediaDeleter {
    void operator()(AVCodecContext* codec) const;
    void operator()(AVFormatContext* format) const;   // of an opened input
    void operator()(AVFrame* frame) const;
    void operator()(AVPacket* packet) const;
    void operator()(SwrContext* resampler) const;
    void operator()(SwsContext* scaler) const;
};

template <class T>
using MediaPtr = std::unique_ptr<T, MediaDeleter>;

// These throw std::bad_alloc instead of returning null.
MediaPtr<AVFrame> newFrame();
MediaPtr<AVPacket> newPacket();

} // namespace framaleon::live
