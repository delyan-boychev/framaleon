// SPDX-License-Identifier: GPL-3.0-or-later
// A frame as the capture card sent it, raw or JPEG, as an AVFrame. For systems that hand over the card's own bytes.
#pragma once

#include "live/capture.h"

#include <cstddef>
#include <cstdint>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace framaleon::live {

class CapturedPicture {
public:
    CapturedPicture();
    ~CapturedPicture();
    CapturedPicture(const CapturedPicture&) = delete;
    CapturedPicture& operator=(const CapturedPicture&) = delete;

    // Points at `data` or decodes it. Returns null for a frame that is damaged or cut short. stride: bytes from one line
    // to the next, or 0.
    const AVFrame* read(const CaptureMode& mode, const CaptureColors& colors, uint8_t* data, size_t bytes, int stride);

private:
    bool wrap(const CaptureMode& mode, uint8_t* data, size_t bytes, int stride);
    bool decodeJpeg(const uint8_t* data, size_t bytes);

    AVFrame* picture_ = nullptr;
    AVCodecContext* jpeg_ = nullptr;
    AVPacket* packet_ = nullptr;
};

} // namespace framaleon::live
