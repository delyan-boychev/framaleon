// SPDX-License-Identifier: GPL-3.0-or-later
// Converts decoded frames to limited-range BT.709 NV12 at the processing size, centred on black.
#pragma once

#include "frame_io.h"

#include <cstdint>

struct AVFrame;
struct SwsContext;

namespace framaleon::live {

class FrameConverter {
public:
    // More than one thread is faster but copies the source once more.
    FrameConverter(uint32_t width, uint32_t height, int threads = 1);
    ~FrameConverter();
    FrameConverter(const FrameConverter&) = delete;
    FrameConverter& operator=(const FrameConverter&) = delete;

    // Uses the source's own colour matrix and range (AVFrame::colorspace, color_range).
    void convert(const AVFrame& source, Frame& output);

private:
    uint32_t width_, height_;
    int threads_;
    SwsContext* sws_ = nullptr;
    int sourceWidth_ = 0, sourceHeight_ = 0, sourceFormat_ = -1;
    bool sourceFull_ = false;
};

} // namespace framaleon::live
