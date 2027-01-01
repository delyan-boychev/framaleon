// SPDX-License-Identifier: GPL-3.0-or-later
// Decodes a video file into NV12 frames on the output grid, matching framaleon.py's decoder.
#pragma once

#include "live/picture_size.h"
#include "live/video_source.h"

#include <cstdint>
#include <memory>
#include <string>

namespace framaleon::live {

struct FileSourceOptions {
    std::string path;
    uint32_t width = 1920, height = 1080;    // processing size (NV12, even)
    int fpsNumerator = 60000, fpsDenominator = 1001;
    double start = 0;                        // seconds into the file (framaleon.py --start)
    double seconds = 0;                      // at most this much output (framaleon.py --seconds); 0: the whole file
    int threads = 4;                         // framaleon.py --threads: decoder and filter threads
};

class FileSource : public VideoSource {
public:
    explicit FileSource(const FileSourceOptions& options);   // throws std::runtime_error
    ~FileSource() override;
    FileSource(const FileSource&) = delete;
    FileSource& operator=(const FileSource&) = delete;

    bool read(Frame& frame, FrameStamp& stamp) override;
    double fps() const override { return double(options_.fpsNumerator) / options_.fpsDenominator; }
    std::string description() const override { return description_; }
    const PictureSize& size() const { return size_; }   // the file's own

private:
    struct State;
    bool pull(Frame& frame);
    FileSourceOptions options_;
    std::unique_ptr<State> state_;
    std::string description_;
    PictureSize size_;
};

// Parses "60000/1001" or "60". Returns false when invalid.
bool parseRate(const std::string& text, int& numerator, int& denominator);

} // namespace framaleon::live
