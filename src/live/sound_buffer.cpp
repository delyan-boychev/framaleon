// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/sound.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace framaleon::live {

namespace {
constexpr double kWindowSec = 1.0, kSettleSec = 0.002, kGlideSec = 0.010;
constexpr double kGlide = 0.006, kGlideMostSec = 0.030, kGlideDoneSec = 0.001;   // a tenth of a semitone, for 5 s at most
} // namespace

void SoundBuffer::write(const float* samples, size_t frames) {
    for (size_t i = 0; i < frames; ++i, ++written_) {
        float* const to = &ring_[size_t(written_ % kFrames) * kSoundChannels];
        for (int c = 0; c < kSoundChannels; ++c) to[c] = samples[i * kSoundChannels + size_t(c)];
    }
}

void SoundBuffer::skipTo(int64_t frame) {
    if (frame - written_ >= kFrames) written_ = frame - kFrames;
    const float silence[kSoundChannels] = {};
    while (written_ < frame) write(silence, 1);
}

void SoundBuffer::jumpTo(double wanted) {
    if (gain_ > beforeGain_) {   // the louder one, if the last jump has not faded yet
        before_ = position_;
        beforeGain_ = gain_;
    }
    position_ = std::llround(wanted);
    gain_ = 0;
    ++jumps_;
    windowStart_ = -1;
}

void SoundBuffer::read(float* out, size_t frames, double wanted, double now) {
    double error = (wanted - double(position_)) / kSoundRate;
    if (std::exchange(realign_, false)) {
        gliding_ = jumps_ > 0 && std::abs(error) <= kGlideMostSec;
        if (!gliding_) {
            settled_ = false;
            jumpTo(wanted);
            error = (wanted - double(position_)) / kSoundRate;
        }
    }
    if (gliding_) {
        glide_ = error > 0 ? 1 + kGlide : 1 - kGlide;
        gliding_ = std::abs(error) > kGlideDoneSec && std::abs(error) <= 2 * kGlideMostSec;
        errorMs_ = error * 1e3;
        windowStart_ = -1;
        if (!gliding_) loop_.arrived();
    } else if (loop_.add(error, now)) {
        settled_ = false;
        jumpTo(wanted);
    } else {
        errorMs_ = error * 1e3;
        if (windowStart_ < 0) {
            windowStart_ = now;
            errorSum_ = errorCount_ = 0;
        }
        errorSum_ += error;
        ++errorCount_;
        if (now - windowStart_ >= kWindowSec) {
            // Jump once more when the first second shows a rest. Later, glide for errors that would take too long.
            const double mean = errorSum_ / errorCount_;
            if (settled_) gliding_ = std::abs(mean) > kGlideSec;
            else if (std::abs(mean) > kSettleSec) jumpTo(double(position_) + mean * kSoundRate);
            settled_ = true;
            windowStart_ = -1;
        }
    }
    constexpr float kFade = 1.0f / (0.005f * kSoundRate);
    const int64_t oldest = std::max<int64_t>(0, written_ - kFrames);
    const auto there = [&](int64_t frame) { return frame >= oldest && frame < written_; };
    const auto at = [&](int64_t frame) { return &ring_[size_t(there(frame) ? frame % kFrames : 0) * kSoundChannels]; };
    for (size_t i = 0; i < frames; ++i, ++position_, ++before_) {
        gain_ = there(position_) ? std::min(1.0f, gain_ + kFade) : 0.0f;
        beforeGain_ = there(before_) ? std::max(0.0f, beforeGain_ - kFade) : 0.0f;
        const float *const after = at(position_), *const before = at(before_);
        for (int c = 0; c < kSoundChannels; ++c) {
            out[i * kSoundChannels + size_t(c)] = gain_ * after[c] + beforeGain_ * before[c];
        }
    }
}

void SoundBuffer::clear() {
    written_ = position_ = before_ = 0;
    gain_ = beforeGain_ = 0;
    windowStart_ = -1;
    settled_ = gliding_ = false;
    loop_ = {};
}

std::string matchSoundDevice(const std::vector<std::string>& devices, const std::string& soundName,
                             const std::string& cardName) {
    if (!soundName.empty() && std::find(devices.begin(), devices.end(), soundName) != devices.end()) return soundName;
    // Letters and digits only, in any script. V4L2 repeats names as "Name: Name" and cuts them short.
    const auto plain = [](const std::string& text) {
        std::string out;
        for (char c : text) {
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c & 0x80) out += c;
        }
        return out;
    };
    for (const std::string& name : {soundName, cardName}) {
        const std::string wanted = plain(name.substr(0, name.find(':')));
        if (wanted.empty()) continue;
        for (const std::string& device : devices) {
            if (plain(device).find(wanted) != std::string::npos) return device;
        }
    }
    return {};
}

} // namespace framaleon::live
