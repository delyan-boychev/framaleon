// SPDX-License-Identifier: GPL-3.0-or-later
// Plays the source's sound, delayed to match the picture. Small errors, such as two clocks drifting apart, are
// corrected by playing slightly faster or slower, large ones by a jump.
#pragma once

#include "live/capture.h"
#include "live/clock_model.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct SDL_AudioStream;

namespace framaleon::live {

class Engine;

struct SoundSettings {
    std::string input;     // capture: a recording device's name; "" the card's own, "none" no sound
    std::string output;    // a playback device's name; "" the system's default
    float volume = 1;      // 0..1
    bool mute = false;
    double offsetMs = 0;   // plays the sound this much later (or earlier)
    bool operator==(const SoundSettings&) const = default;
};

constexpr int kSoundRate = 48000, kSoundChannels = 2;

// Not thread safe.
class SoundBuffer {
public:
    // Adds sound. Frames are numbered from 0.
    void write(const float* samples, size_t frames);
    // Leaves a gap up to this frame number.
    void skipTo(int64_t frame);
    // Reads the next frames. `wanted` is the frame that belongs at the start of `out`. What is not there is silent.
    void read(float* out, size_t frames, double wanted, double now);
    // The wanted frame has moved. Catches up by playing slightly faster or slower for a few seconds, or jumps if it is far.
    void realign() { realign_ = true; }
    void clear();

    int64_t written() const { return written_; }
    int64_t position() const { return position_; }        // the next frame to read
    double ratio() const { return gliding_ ? glide_ : loop_.ratio(); }   // how fast to play what read() gives
    double errorMs() const { return errorMs_; }           // how far behind the wanted frame the last read was
    int64_t jumps() const { return jumps_; }

private:
    void jumpTo(double wanted);

    static constexpr int64_t kFrames = 4 * kSoundRate;
    std::vector<float> ring_ = std::vector<float>(size_t(kFrames) * kSoundChannels);
    int64_t written_ = 0, position_ = 0;
    double errorMs_ = 0;
    int64_t jumps_ = 0;
    // The mean error over a second. A block's own error also holds how punctual the device was.
    double windowStart_ = -1, errorSum_ = 0;
    int errorCount_ = 0;
    bool settled_ = false;   // the first second after a jump has passed
    bool realign_ = false;
    bool gliding_ = false;
    double glide_ = 1;       // how fast to play until the wanted frame is reached
    float gain_ = 0;   // fades in after a jump
    int64_t before_ = 0;   // meanwhile the sound from before the jump goes on here and fades out
    float beforeGain_ = 0;
    SoundLoop loop_;
};

struct SoundStatus {
    std::string input, output;   // the devices in use
    std::string problem;         // why there is no sound, or ""
    std::string tried;           // the input opened last: reports leave names out
    std::string page;            // the page of the system's settings that helps, or ""
    bool playing = false;
    double errorMs = 0;
};

struct StreamDeleter {
    void operator()(SDL_AudioStream* stream) const;
};

class Sound {
public:
    // Without a file, records from a device. The log has one CSV row per block of sound played.
    Sound(Engine& engine, const SoundSettings& settings, const std::string& file, double start, const std::string& log);
    ~Sound();
    Sound(const Sound&) = delete;
    Sound& operator=(const Sound&) = delete;

    void configure(const SoundSettings& settings);
    SoundSettings settings() const;
    SoundStatus status() const;
    // A device came or went. SDL goes on listing a removed one while it is open, so only this tells.
    void deviceAdded();
    void deviceRemoved(uint32_t id);

    static std::vector<std::string> inputs();
    static std::vector<std::string> outputs();

private:
    void run();         // keeps the devices open
    void openInput(const std::string& name);
    void openOutput(const std::string& name);
    void readFile();
    void record(SDL_AudioStream* stream);
    void play(SDL_AudioStream* stream, int bytes);
    void setProblem(const std::string& problem, const std::string& page = {});
    std::string cardInput(const std::string& cardId, const std::string& cardName, bool recheck);

    Engine& engine_;
    const std::string file_;
    const double start_;
    mutable std::mutex mutex_;   // guards everything but the streams, which belong to the thread
    std::condition_variable changed_;
    bool stopping_ = false, recheck_ = false;
    bool inputGone_ = false, outputGone_ = false;
    SoundSettings settings_;
    SoundStatus status_;
    SoundBuffer buffer_;
    LineFit recorded_{LineFit::Config{1.0 / kSoundRate}};   // recording: when each frame arrived
    bool heard_ = false;       // recording: there was more than silence
    double shownDelay_ = 0;    // how far what is heard now lies behind the source
    double outputDelay_ = 0;   // from giving SDL a frame until it is heard, seconds
    std::vector<float> block_;
    std::ofstream log_;
    std::unique_ptr<SDL_AudioStream, StreamDeleter> input_, output_;
    uint32_t inputDevice_ = 0, outputDevice_ = 0;
    // Which input is the card's own. Belongs to the thread.
    std::string soundCard_;
    CardSound cardSound_;
    double lookedAt_ = 0, missingSince_ = 0, allowedAt_ = 0;
    bool blocked_ = false;   // the microphone is not allowed
    std::thread thread_, fileThread_;
};

// The recording device that belongs to a capture card, or "". The names come from different systems, so this looks for
// the card's name inside the device's.
std::string matchSoundDevice(const std::vector<std::string>& devices, const std::string& soundName,
                             const std::string& cardName);

} // namespace framaleon::live
