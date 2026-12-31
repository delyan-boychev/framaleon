// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/sound.h"

#include "live/engine.h"
#include "live/host_clock.h"
#include "live/media_ptr.h"

#include <SDL3/SDL.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace framaleon::live {

namespace {

constexpr double kCheckSec = 0.5;       // how often to look whether a device came or went
constexpr double kLookSec = 2;          // how often to look for the card's sound, and whether it is allowed
constexpr double kPatienceSec = 5;      // the system may find a card's sound some seconds after its picture
constexpr double kAheadSec = 1.0;       // how far ahead to decode a file
constexpr double kStepSec = 0.003;      // a larger step in the delay was asked for, by a setting
const char* const kBlockFrames = "256"; // asked of the devices; many use larger blocks anyway

using DeviceList = SDL_AudioDeviceID* (*)(int*);

std::vector<std::pair<SDL_AudioDeviceID, std::string>> devicesOf(DeviceList list) {
    std::vector<std::pair<SDL_AudioDeviceID, std::string>> found;
    int count = 0;
    SDL_AudioDeviceID* const ids = list(&count);
    for (int i = 0; i < count; ++i) {
        if (const char* name = SDL_GetAudioDeviceName(ids[i])) found.emplace_back(ids[i], name);
    }
    SDL_free(ids);
    return found;
}

std::vector<std::string> namesOf(DeviceList list) {
    std::vector<std::string> names;
    for (const auto& [id, name] : devicesOf(list)) names.push_back(name);
    return names;
}

SDL_AudioDeviceID idOf(DeviceList list, const std::string& name) {
    for (const auto& [id, other] : devicesOf(list)) {
        if (other == name) return id;
    }
    return 0;
}

const SDL_AudioSpec kSpec{SDL_AUDIO_F32, kSoundChannels, kSoundRate};
constexpr int kFrameBytes = kSoundChannels * int(sizeof(float));

// Decodes a file's sound to kSpec.
class SoundFile {
public:
    explicit SoundFile(const std::string& path) {
        AVFormatContext* format = nullptr;
        if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0) return;
        format_.reset(format);
        if (avformat_find_stream_info(format_.get(), nullptr) < 0) return;
        const AVCodec* decoder = nullptr;
        stream_ = av_find_best_stream(format_.get(), AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
        if (stream_ < 0 || !decoder) return;
        for (unsigned i = 0; i < format_->nb_streams; ++i) {
            if (int(i) != stream_) format_->streams[i]->discard = AVDISCARD_ALL;
        }
        codec_.reset(avcodec_alloc_context3(decoder));
        avcodec_parameters_to_context(codec_.get(), format_->streams[stream_]->codecpar);
        codec_->pkt_timebase = format_->streams[stream_]->time_base;
        if (avcodec_open2(codec_.get(), decoder, nullptr) < 0) return;
        const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        SwrContext* resampler = nullptr;
        const int result = swr_alloc_set_opts2(&resampler, &stereo, AV_SAMPLE_FMT_FLT, kSoundRate, &codec_->ch_layout,
                                               codec_->sample_fmt, codec_->sample_rate, 0, nullptr);
        resampler_.reset(resampler);
        good_ = result >= 0 && swr_init(resampler) >= 0;
    }

    bool good() const { return good_; }

    void seek(double seconds) {
        start_ = seconds;
        if (seconds <= 0) return;
        const int64_t target = int64_t(seconds * AV_TIME_BASE) + fileStart();
        avformat_seek_file(format_.get(), -1, INT64_MIN, target, target, 0);
    }

    // The next piece of sound and its time from the start. Returns false at the end.
    bool read(std::vector<float>& samples, double& time) {
        for (;;) {
            const int result = avcodec_receive_frame(codec_.get(), frame_.get());
            if (result == 0) {
                const int64_t pts = frame_->best_effort_timestamp;
                if (pts != AV_NOPTS_VALUE) {
                    next_ = double(pts) * av_q2d(codec_->pkt_timebase) - double(fileStart()) / AV_TIME_BASE - start_;
                }
                time = next_ - double(swr_get_delay(resampler_.get(), 1000000)) * 1e-6;
                next_ += double(frame_->nb_samples) / frame_->sample_rate;
                samples.resize(size_t(swr_get_out_samples(resampler_.get(), frame_->nb_samples)) * kSoundChannels);
                auto* out = reinterpret_cast<uint8_t*>(samples.data());
                const int frames = swr_convert(resampler_.get(), &out, int(samples.size()) / kSoundChannels,
                                               const_cast<const uint8_t**>(frame_->extended_data), frame_->nb_samples);
                samples.resize(size_t(std::max(0, frames)) * kSoundChannels);
                return true;
            }
            if (result != AVERROR(EAGAIN)) return false;
            if (av_read_frame(format_.get(), packet_.get()) < 0) {
                avcodec_send_packet(codec_.get(), nullptr);
                continue;
            }
            if (packet_->stream_index == stream_) avcodec_send_packet(codec_.get(), packet_.get());
            av_packet_unref(packet_.get());
        }
    }

private:
    int64_t fileStart() const { return format_->start_time != AV_NOPTS_VALUE ? format_->start_time : 0; }

    MediaPtr<AVFormatContext> format_;
    MediaPtr<AVCodecContext> codec_;
    MediaPtr<SwrContext> resampler_;
    MediaPtr<AVPacket> packet_ = newPacket();
    MediaPtr<AVFrame> frame_ = newFrame();
    int stream_ = -1;
    bool good_ = false;
    double start_ = 0, next_ = 0;
};

} // namespace

std::vector<std::string> Sound::inputs() { return namesOf(SDL_GetAudioRecordingDevices); }
std::vector<std::string> Sound::outputs() { return namesOf(SDL_GetAudioPlaybackDevices); }

void StreamDeleter::operator()(SDL_AudioStream* stream) const { SDL_DestroyAudioStream(stream); }

Sound::Sound(Engine& engine, const SoundSettings& settings, const std::string& file, double start,
             const std::string& log)
    : engine_(engine), file_(file), start_(start), settings_(settings) {
    if (!log.empty()) {
        log_.open(log);
        if (!log_) throw std::runtime_error("Could not open " + log);
        log_ << "heard_s,frame,frames,wanted_s,error_ms,ratio\n";
        log_.precision(12);
    }
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, kBlockFrames);
    thread_ = std::thread([this] { run(); });
    if (!file_.empty()) fileThread_ = std::thread([this] { readFile(); });
}

Sound::~Sound() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_all();
    if (fileThread_.joinable()) fileThread_.join();
    if (thread_.joinable()) thread_.join();
}

void Sound::configure(const SoundSettings& settings) {
    std::lock_guard lock(mutex_);
    if (settings == settings_) return;
    settings_ = settings;
    recheck_ = true;
    changed_.notify_all();
}

SoundSettings Sound::settings() const {
    std::lock_guard lock(mutex_);
    return settings_;
}

SoundStatus Sound::status() const {
    std::lock_guard lock(mutex_);
    SoundStatus status = status_;
    status.errorMs = buffer_.errorMs();
    return status;
}

void Sound::deviceAdded() {
    std::lock_guard lock(mutex_);
    recheck_ = true;
    changed_.notify_all();
}

void Sound::deviceRemoved(uint32_t id) {
    std::lock_guard lock(mutex_);
    if (id == inputDevice_) inputGone_ = true;
    if (id == outputDevice_) outputGone_ = true;
    recheck_ = true;
    changed_.notify_all();
}

void Sound::setProblem(const std::string& problem, const std::string& page) {
    std::lock_guard lock(mutex_);
    if (status_.problem == problem) return;
    status_.problem = problem;
    status_.page = page;
    if (!problem.empty()) std::fprintf(stderr, "Framaleon live: sound: %s\n", problem.c_str());
}

// The recording device that belongs to the card, or "".
std::string Sound::cardInput(const std::string& cardId, const std::string& cardName, bool recheck) {
    const double now = hostSeconds();
    if (cardId != soundCard_) {
        soundCard_ = cardId;
        missingSince_ = now;
        recheck = true;
    }
    if (recheck || (!input_ && now - lookedAt_ >= kLookSec)) {
        lookedAt_ = now;
        cardSound_ = findCardSound(cardId);
    }
    return cardSound_.off ? std::string() : matchSoundDevice(inputs(), cardSound_.name, cardName);
}

void Sound::run() {
    std::string inputName, outputName;   // as chosen when they were opened
    for (;;) {
        SoundSettings settings;
        bool hasSound = false, inputGone = false, outputGone = false, recheck = false, heard = false;
        {
            std::unique_lock lock(mutex_);
            changed_.wait_for(lock, std::chrono::duration<double>(kCheckSec), [&] { return stopping_ || recheck_; });
            if (stopping_) break;
            recheck = std::exchange(recheck_, false);
            heard = heard_;
            settings = settings_;
            inputGone = std::exchange(inputGone_, false);
            outputGone = std::exchange(outputGone_, false);
            hasSound = file_.empty() || status_.input == file_;
        }
        if (file_.empty()) {
            std::string wanted = settings.input;
            const CaptureStatus card = engine_.captureStatus();
            const bool own = wanted.empty();
            if (own && !card.device.empty()) wanted = cardInput(card.id, card.device, recheck);
            const double now = hostSeconds();
            // Without the permission, opening the device fails, or it records silence.
            const bool wasBlocked = blocked_;
            if (heard || wanted.empty() || wanted == "none") {
                blocked_ = false;
            } else if (now - allowedAt_ >= kLookSec) {
                allowedAt_ = now;
                blocked_ = microphoneAccess() == Access::Denied;
            }
            if (input_ && (wanted != inputName || inputGone || (wasBlocked && !blocked_ && !heard))) {
                input_.reset();
            }
            if (!input_ && !wanted.empty() && wanted != "none") {
                inputName = wanted;
                openInput(wanted);
            }
            hasSound = input_ != nullptr;
            if (!wanted.empty()) missingSince_ = now;
            if (blocked_) {
                setProblem("the system does not let this app use the microphone, and a card's sound counts as one", kMicrophonePage);
            } else if (wanted.empty() && cardSound_.off) {
                setProblem("the card's sound is turned off in the system's sound settings", kSoundPage);
            } else if (wanted.empty() && !card.device.empty() && now - missingSince_ >= kPatienceSec) {
                setProblem("the card's sound was not found. Choose it under From. If it is not listed, check that the card's "
                           "driver installed its sound too");
            } else if (wanted.empty() || wanted == "none" || (wasBlocked && input_)) {
                setProblem("");
            }
        }
        if (output_ && (!hasSound || settings.output != outputName || outputGone)) {
            output_.reset();
        }
        if (!output_ && hasSound) {
            outputName = settings.output;
            openOutput(settings.output);
        }
        if (output_) SDL_SetAudioStreamGain(output_.get(), settings.mute ? 0.0f : std::clamp(settings.volume, 0.0f, 1.0f));
        std::lock_guard lock(mutex_);
        status_.playing = output_ != nullptr;
        if (!input_ && file_.empty()) status_.input.clear();
        if (!output_) status_.output.clear();
    }
    // No callback runs once its stream is gone.
    input_.reset();
    output_.reset();
    SDL_CleanupTLS();   // SDL cannot do it for a thread that is not its own
}

void Sound::openInput(const std::string& name) {
    const SDL_AudioDeviceID device = idOf(SDL_GetAudioRecordingDevices, name);
    {
        std::lock_guard lock(mutex_);
        status_.tried = name;
    }
    if (!device) return setProblem(name + " not found");
    {
        std::lock_guard lock(mutex_);
        inputDevice_ = device;
        heard_ = false;
        buffer_.clear();
        recorded_.reset(1.0 / kSoundRate);
    }
    input_.reset(SDL_OpenAudioDeviceStream(inputDevice_, &kSpec, [](void* self, SDL_AudioStream* stream, int, int) {
        static_cast<Sound*>(self)->record(stream);
    }, this));
    if (!input_ || !SDL_ResumeAudioStreamDevice(input_.get())) {
        if (!blocked_) setProblem(name + ": " + SDL_GetError());
        input_.reset();
        return;
    }
    if (!blocked_) setProblem("");
    std::lock_guard lock(mutex_);
    status_.input = name;
    std::fprintf(stderr, "Framaleon live: sound from %s\n", name.c_str());
}

void Sound::openOutput(const std::string& name) {
    const SDL_AudioDeviceID wanted = name.empty() ? SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK
                                                  : idOf(SDL_GetAudioPlaybackDevices, name);
    if (!wanted) return setProblem(name + " not found");
    {
        std::lock_guard lock(mutex_);
        outputDevice_ = wanted;
    }
    output_.reset(SDL_OpenAudioDeviceStream(wanted, &kSpec, [](void* self, SDL_AudioStream* stream, int bytes, int) {
        static_cast<Sound*>(self)->play(stream, bytes);
    }, this));
    if (!output_) return setProblem(std::string("no output: ") + SDL_GetError());
    // SDL does not say how long the device takes. Two blocks are usual: one playing and one waiting.
    SDL_AudioSpec spec{};
    int block = 0;
    const SDL_AudioDeviceID device = SDL_GetAudioStreamDevice(output_.get());
    SDL_GetAudioDeviceFormat(device, &spec, &block);
    const char* const actual = SDL_GetAudioDeviceName(device);
    {
        std::lock_guard lock(mutex_);
        outputDelay_ = spec.freq > 0 ? 2.0 * block / spec.freq : 0.01;
        status_.output = actual ? actual : name;
        std::fprintf(stderr, "Framaleon live: sound to %s (%d Hz, blocks of %d)\n", status_.output.c_str(), spec.freq, block);
    }
    if (!blocked_) setProblem("");
    SDL_ResumeAudioStreamDevice(output_.get());
}

void Sound::record(SDL_AudioStream* stream) {
    const double now = hostSeconds();
    float samples[1024 * kSoundChannels];
    std::lock_guard lock(mutex_);
    for (int bytes; (bytes = SDL_GetAudioStreamData(stream, samples, sizeof samples)) > 0;) {
        buffer_.write(samples, size_t(bytes / kFrameBytes));
        heard_ = heard_ || std::any_of(samples, samples + size_t(bytes) / sizeof(float), [](float s) { return s != 0; });
    }
    recorded_.add(buffer_.written(), now);
}

void Sound::play(SDL_AudioStream* stream, int bytes) {
    if (bytes <= 0) return;
    const size_t frames = size_t((bytes + kFrameBytes - 1) / kFrameBytes);
    const double waiting = double(SDL_GetAudioStreamQueued(stream)) / kFrameBytes / kSoundRate;
    const double now = hostSeconds();
    std::lock_guard lock(mutex_);
    block_.assign(frames * kSoundChannels, 0.0f);
    const double heard = now + waiting + outputDelay_;
    double source = 0;
    if (engine_.shownAt(heard - settings_.offsetMs / 1e3, source) && (!file_.empty() || recorded_.valid())) {
        if (std::abs(heard - source - shownDelay_) > kStepSec) buffer_.realign();
        shownDelay_ = heard - source;
        const double wanted = file_.empty() ? recorded_.indexAt(source) : source * kSoundRate;
        buffer_.read(block_.data(), frames, wanted, now);
        SDL_SetAudioStreamFrequencyRatio(stream, float(buffer_.ratio()));
        if (log_.is_open()) {
            log_ << heard << ',' << buffer_.position() - int64_t(frames) << ',' << frames << ',' << source << ','
                 << buffer_.errorMs() << ',' << buffer_.ratio() << '\n';
        }
    }
    SDL_PutAudioStreamData(stream, block_.data(), int(frames) * kFrameBytes);
}

void Sound::readFile() {
    std::vector<float> samples;
    for (int lap = 0;; ++lap) {
        SoundFile file(file_);
        if (!file.good()) return;   // the file has no sound
        file.seek(start_);
        {
            std::lock_guard lock(mutex_);
            status_.input = file_;
        }
        // With --loop, the next round starts when the picture's does.
        double begins = 0;
        while (!engine_.lapStart(lap, begins)) {
            std::unique_lock lock(mutex_);
            if (changed_.wait_for(lock, std::chrono::milliseconds(20), [&] { return stopping_; })) return;
        }
        for (double time = 0; file.read(samples, time);) {
            const int64_t at = std::llround((begins + time) * kSoundRate);
            std::unique_lock lock(mutex_);
            while (!stopping_ && buffer_.written() >= buffer_.position() + int64_t(kAheadSec * kSoundRate)) {
                changed_.wait_for(lock, std::chrono::milliseconds(50));
            }
            if (stopping_) return;
            // Drop what lies before the start or was played already, and fill gaps.
            const int64_t early = std::clamp<int64_t>(buffer_.written() - at, 0, int64_t(samples.size()) / kSoundChannels);
            if (at > buffer_.written() + 32) buffer_.skipTo(at);
            buffer_.write(samples.data() + early * kSoundChannels, samples.size() / kSoundChannels - size_t(early));
        }
    }
}

} // namespace framaleon::live
