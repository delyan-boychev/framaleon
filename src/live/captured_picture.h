// SPDX-License-Identifier: GPL-3.0-or-later
// A frame as the capture card sent it, raw or JPEG, as an AVFrame. For systems that hand over the card's own bytes.
#pragma once

#include "live/capture.h"
#include "live/media_ptr.h"

#include <cstddef>
#include <cstdint>

namespace framaleon::live {

class CapturedPicture {
public:
    // Points at `data` or decodes it. Returns null for a frame that is damaged or cut short. stride: bytes from one line
    // to the next, or 0.
    const AVFrame* read(const CaptureMode& mode, const CaptureColors& colors, uint8_t* data, size_t bytes, int stride);

private:
    bool wrap(const CaptureMode& mode, uint8_t* data, size_t bytes, int stride);
    bool decodeJpeg(const uint8_t* data, size_t bytes);

    MediaPtr<AVFrame> picture_ = newFrame();
    MediaPtr<AVCodecContext> jpeg_;
    MediaPtr<AVPacket> packet_ = newPacket();
};

} // namespace framaleon::live
