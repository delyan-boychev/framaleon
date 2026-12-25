// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/sound.h"

#include "live/engine.h"
#include "live/host_clock.h"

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
        if (avformat_open_input(&format_, path.c_str(), nullptr, nullptr) < 0) return;
        if (avformat_find_stream_info(format_, nullptr) < 0) return;
        const AVCodec* decoder = nullptr;
        stream_ = av_find_best_stream(format_, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
        if (stream_ < 0 || !decoder) return;
        for (unsigned i = 0; i < format_->nb_streams; ++i) {
            if (int(i) != stream_) format_->streams[i]->discard = AVDISCARD_ALL;
        }
        codec_ = avcodec_alloc_context3(decoder);
        avcodec_parameters_to_context(codec_, format_->streams[stream_]->codecpar);
        codec_->pkt_timebase = format_->streams[stream_]->time_base;
        if (avcodec_open2(codec_, decoder, nullptr) < 0) return;
        const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&resampler_, &stereo, AV_SAMPLE_FMT_FLT, kSoundRate, &codec_->ch_layout,
                                codec_->sample_fmt, codec_->sample_rate, 0, nullptr) < 0 || swr_init(resampler_) < 0) {
            return;
        }
        packet_ = av_packet_alloc();
        frame_ = av_frame_alloc();
        good_ = packet_ && frame_;
    }
    ~SoundFile() {
        av_frame_free(&frame_);
        av_packet_free(&packet_);
        swr_free(&resampler_);
        avcodec_free_context(&codec_);
        avformat_close_input(&format_);
    }
    SoundFile(const SoundFile&) = delete;
    SoundFile& operator=(const SoundFile&) = delete;

    bool good() const { return good_; }

    void seek(double seconds) {
        start_ = seconds;
        if (seconds <= 0) return;
        const int64_t target = int64_t(seconds * AV_TIME_BASE) + fileStart();
        avformat_seek_file(format_, -1, INT64_MIN, target, target, 0);
    }

    // The next piece of sound and its time from the start. Returns false at the end.
    bool read(std::vector<float>& samples, double& time) {
        for (;;) {
            const int result = avcodec_receive_frame(codec_, frame_);
            if (result == 0) {
                const int64_t pts = frame_->best_effort_timestamp;
                if (pts != AV_NOPTS_VALUE) {
                    next_ = double(pts) * av_q2d(codec_->pkt_timebase) - double(fileStart()) / AV_TIME_BASE - start_;
                }
                time = next_ - double(swr_get_delay(resampler_, 1000000)) * 1e-6;
                next_ += double(frame_->nb_samples) / frame_->sample_rate;
                samples.resize(size_t(swr_get_out_samples(resampler_, frame_->nb_samples)) * kSoundChannels);
                auto* out = reinterpret_cast<uint8_t*>(samples.data());
                const int frames = swr_convert(resampler_, &out, int(samples.size()) / kSoundChannels,
                                               const_cast<const uint8_t**>(frame_->extended_data), frame_->nb_samples);
                samples.resize(size_t(std::max(0, frames)) * kSoundChannels);
                return true;
            }
            if (result != AVERROR(EAGAIN)) return false;
            if (av_read_frame(format_, packet_) < 0) {
                avcodec_send_packet(codec_, nullptr);
                continue;
            }
            if (packet_->stream_index == stream_) avcodec_send_packet(codec_, packet_);
            av_packet_unref(packet_);
        }
    }

private:
    int64_t fileStart() const { return format_->start_time != AV_NOPTS_VALUE ? format_->start_time : 0; }

    AVFormatContext* format_ = nullptr;
    AVCodecContext* codec_ = nullptr;
    SwrContext* resampler_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVFrame* frame_ = nullptr;
    int stream_ = -1;
    bool good_ = false;
    double start_ = 0, next_ = 0;
};

} // namespace

std::vector<std::string> Sound::inputs() { return namesOf(SDL_GetAudioRecordingDevices); }
std::vector<std::string> Sound::outputs() { return namesOf(SDL_GetAudioPlaybackDevices); }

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

void Sound::setProblem(const std::string& problem) {
    std::lock_guard lock(mutex_);
    if (status_.problem == problem) return;
    status_.problem = problem;
    if (!problem.empty()) std::fprintf(stderr, "Framaleon live: sound: %s\n", problem.c_str());
}

void Sound::run() {
    std::string inputName, outputName;   // as chosen when they were opened
    for (;;) {
        SoundSettings settings;
        bool hasSound = false, inputGone = false, outputGone = false;
        {
            std::unique_lock lock(mutex_);
            changed_.wait_for(lock, std::chrono::duration<double>(kCheckSec), [&] { return stopping_ || recheck_; });
            if (stopping_) break;
            recheck_ = false;
            settings = settings_;
            inputGone = std::exchange(inputGone_, false);
            outputGone = std::exchange(outputGone_, false);
            hasSound = file_.empty() || status_.input == file_;
        }
        if (file_.empty()) {
            std::string wanted = settings.input;
            const CaptureStatus card = engine_.captureStatus();
            if (wanted.empty()) wanted = matchSoundDevice(inputs(), card.soundName, card.device);
            if (input_ && (wanted != inputName || inputGone)) {
                SDL_DestroyAudioStream(input_);
                input_ = nullptr;
            }
            if (!input_ && !wanted.empty() && wanted != "none") {
                inputName = wanted;
                openInput(wanted);
            }
            hasSound = input_ != nullptr;
            if (wanted.empty() && !card.device.empty()) setProblem("the card's sound was not found; choose where it comes from");
            else if (wanted.empty() || wanted == "none") setProblem("");
        }
        if (output_ && (!hasSound || settings.output != outputName || outputGone)) {
            SDL_DestroyAudioStream(output_);
            output_ = nullptr;
        }
        if (!output_ && hasSound) {
            outputName = settings.output;
            openOutput(settings.output);
        }
        if (output_) SDL_SetAudioStreamGain(output_, settings.mute ? 0.0f : std::clamp(settings.volume, 0.0f, 1.0f));
        std::lock_guard lock(mutex_);
        status_.playing = output_ != nullptr;
        if (!input_ && file_.empty()) status_.input.clear();
        if (!output_) status_.output.clear();
    }
    // No callback runs once its stream is gone.
    if (input_) SDL_DestroyAudioStream(input_);
    if (output_) SDL_DestroyAudioStream(output_);
}

void Sound::openInput(const std::string& name) {
    const SDL_AudioDeviceID device = idOf(SDL_GetAudioRecordingDevices, name);
    if (!device) return setProblem(name + " not found");
    {
        std::lock_guard lock(mutex_);
        inputDevice_ = device;
        buffer_.clear();
        recorded_.reset(1.0 / kSoundRate);
    }
    input_ = SDL_OpenAudioDeviceStream(inputDevice_, &kSpec, [](void* self, SDL_AudioStream* stream, int, int) {
        static_cast<Sound*>(self)->record(stream);
    }, this);
    if (!input_ || !SDL_ResumeAudioStreamDevice(input_)) {
        setProblem(name + ": " + SDL_GetError());
        if (input_) SDL_DestroyAudioStream(input_);
        input_ = nullptr;
        return;
    }
    setProblem("");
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
    output_ = SDL_OpenAudioDeviceStream(wanted, &kSpec, [](void* self, SDL_AudioStream* stream, int bytes, int) {
        static_cast<Sound*>(self)->play(stream, bytes);
    }, this);
    if (!output_) return setProblem(std::string("no output: ") + SDL_GetError());
    // SDL does not say how long the device takes. Two blocks are usual: one playing and one waiting.
    SDL_AudioSpec spec{};
    int block = 0;
    const SDL_AudioDeviceID device = SDL_GetAudioStreamDevice(output_);
    SDL_GetAudioDeviceFormat(device, &spec, &block);
    const char* const actual = SDL_GetAudioDeviceName(device);
    {
        std::lock_guard lock(mutex_);
        outputDelay_ = spec.freq > 0 ? 2.0 * block / spec.freq : 0.01;
        status_.output = actual ? actual : name;
        std::fprintf(stderr, "Framaleon live: sound to %s (%d Hz, blocks of %d)\n", status_.output.c_str(), spec.freq, block);
    }
    setProblem("");
    SDL_ResumeAudioStreamDevice(output_);
}

void Sound::record(SDL_AudioStream* stream) {
    const double now = hostSeconds();
    float samples[1024 * kSoundChannels];
    std::lock_guard lock(mutex_);
    for (int bytes; (bytes = SDL_GetAudioStreamData(stream, samples, sizeof samples)) > 0;) {
        buffer_.write(samples, size_t(bytes / kFrameBytes));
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
