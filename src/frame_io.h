// SPDX-License-Identifier: GPL-3.0-or-later
// Raw frames on the worker's stdin and stdout.
#pragma once
#include <array>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace framaleon {

using Frame = std::vector<uint8_t>;

// Returns false at the end of the input. Throws std::runtime_error on a partial frame.
bool readFrame(Frame& frame);
// Reads in small pieces and calls arrived(n) once the first n bytes are in place.
bool readFrame(Frame& frame, const std::function<void(size_t)>& arrived);
// Throws std::runtime_error on failure.
void writeFrame(const uint8_t* pixels, size_t bytes);

// Reads up to four frames ahead on a thread.
class FrameReader {
public:
    explicit FrameReader(size_t bytes);
    ~FrameReader();
    FrameReader(const FrameReader&) = delete;
    FrameReader& operator=(const FrameReader&) = delete;

    // Swaps the next frame into output. Returns false at the end of the input; rethrows read errors.
    bool read(Frame& output);

private:
    void readAhead();

    std::array<Frame, 4> frames_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::thread thread_;
    std::exception_ptr error_;
    size_t readIndex_ = 0, count_ = 0;
    bool eof_ = false, stop_ = false;
};

} // namespace framaleon
