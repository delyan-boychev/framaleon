// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame_io.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace framaleon {

bool readFrame(Frame& frame) {
    const size_t count = std::fread(frame.data(), 1, frame.size(), stdin);
    if (count == frame.size()) return true;
    if (count == 0 && std::feof(stdin) && !std::ferror(stdin)) return false;
    throw std::runtime_error("Incomplete RGBA frame from decoder");
}

bool readFrame(Frame& frame, const std::function<void(size_t)>& arrived) {
    constexpr size_t piece = size_t(64) << 10;
    size_t count = 0;
    while (count < frame.size()) {
        const size_t want = std::min(piece, frame.size() - count);
        const size_t got = std::fread(frame.data() + count, 1, want, stdin);
        count += got;
        if (got != want) break;
        arrived(count);
    }
    if (count == frame.size()) return true;
    if (count == 0 && std::feof(stdin) && !std::ferror(stdin)) return false;
    throw std::runtime_error("Incomplete RGBA frame from decoder");
}

void writeFrame(const uint8_t* pixels, size_t bytes) {
    if (std::fwrite(pixels, 1, bytes, stdout) != bytes) throw std::runtime_error("Could not write output frame");
}

FrameReader::FrameReader(size_t bytes) {
    for (auto& frame : frames_) frame.resize(bytes);
    thread_ = std::thread([this] { readAhead(); });
}

FrameReader::~FrameReader() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
        changed_.notify_all();
    }
    thread_.join();
}

bool FrameReader::read(Frame& output) {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [&] { return count_ || eof_ || error_; });
    if (count_ == 0 && error_) std::rethrow_exception(error_);
    if (count_ == 0) return false;
    output.swap(frames_[readIndex_]);
    readIndex_ = (readIndex_ + 1) % frames_.size();
    --count_;
    changed_.notify_one();
    return true;
}

void FrameReader::readAhead() {
    try {
        for (size_t index = 0;; index = (index + 1) % frames_.size()) {
            {
                std::unique_lock lock(mutex_);
                changed_.wait(lock, [&] { return count_ < frames_.size() || stop_; });
                if (stop_) return;
            }
            const bool available = readFrame(frames_[index]);
            std::lock_guard lock(mutex_);
            if (!available) {
                eof_ = true;
                changed_.notify_one();
                return;
            }
            ++count_;
            changed_.notify_one();
        }
    } catch (...) {
        std::lock_guard lock(mutex_);
        error_ = std::current_exception();
        changed_.notify_one();
    }
}

} // namespace framaleon
