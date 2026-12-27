// SPDX-License-Identifier: GPL-3.0-or-later
// Where the engine gets its frames: a file (file_source.h) or a capture card (capture.h).
#pragma once

#include "frame_io.h"

#include <cstdint>
#include <string>

namespace framaleon::live {

// When a capture card took a frame. Files leave it empty: the engine paces them.
struct FrameStamp {
    int64_t sequence = -1;   // the frame's number; gaps are frames that got lost
    double time = 0;         // host_clock.h seconds
    bool restart = false;    // the first frame after the start, a lost signal or a change of mode
};

class VideoSource {
public:
    VideoSource() = default;
    VideoSource(const VideoSource&) = delete;
    VideoSource& operator=(const VideoSource&) = delete;
    virtual ~VideoSource() = default;

    // Waits for the next frame, as limited-range BT.709 NV12 at the processing size. Returns false at the end.
    virtual bool read(Frame& frame, FrameStamp& stamp) = 0;
    virtual double fps() const = 0;
    virtual std::string description() const = 0;
    // Makes read() return false, from any thread.
    virtual void stop() {}
};

} // namespace framaleon::live
