// SPDX-License-Identifier: GPL-3.0-or-later
// Decodes and scales like framaleon.py's FFmpeg command, without libavfilter. Files that need no scaling give the same
// bytes: tick n shows the last frame whose rounded timestamp is at most n; bicubic, limited-range BT.709, black bars.
#include "live/file_source.h"

#include "live/frame_converter.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <stdexcept>

namespace framaleon::live {

bool parseRate(const std::string& text, int& numerator, int& denominator) {
    unsigned n = 0, d = 1;
    char extra;
    const int fields = std::sscanf(text.c_str(), "%u/%u%c", &n, &d, &extra);
    if ((fields != 1 && fields != 2) || !n || !d) return false;
    const double fps = double(n) / d;
    if (!(fps >= 1 && fps <= 240)) return false;
    numerator = int(n);
    denominator = int(d);
    return true;
}

namespace {
std::string averror(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof(text));
    return text;
}

struct FrameDeleter {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;
} // namespace

struct FileSource::State {
    explicit State(const FileSourceOptions& options) : converter(options.width, options.height) {}

    FrameConverter converter;
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = nullptr;
    int stream = -1;
    AVRational inTb{}, outTb{};
    int64_t offset = 0;              // subtracted from timestamps (the file's start time, in inTb)
    // Up to two decoded frames with their time on the output grid.
    struct Pending {
        FramePtr frame;
        int64_t pts = 0;
        bool converted = false;
    };
    std::deque<Pending> pending;
    int64_t nextPts = 0;
    int64_t eofPts = AV_NOPTS_VALUE;   // on the output grid, once the decoder is drained
    int64_t lastPts = AV_NOPTS_VALUE, lastDuration = 0;   // in inTb
    int64_t limit = -1;              // -t: ticks before the end, or -1
    bool draining = false, drained = false;
    Frame converted;                 // the front frame, converted

    ~State() {
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        avformat_close_input(&format);
    }
};

FileSource::FileSource(const FileSourceOptions& options) : options_(options), state_(std::make_unique<State>(options)) {
    State& s = *state_;
    int result = avformat_open_input(&s.format, options.path.c_str(), nullptr, nullptr);
    if (result < 0) throw std::runtime_error("Could not open " + options.path + ": " + averror(result));
    if ((result = avformat_find_stream_info(s.format, nullptr)) < 0) {
        throw std::runtime_error("Could not read " + options.path + ": " + averror(result));
    }
    const AVCodec* decoder = nullptr;
    s.stream = av_find_best_stream(s.format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
    if (s.stream < 0 || !decoder) throw std::runtime_error("No decodable video stream in " + options.path);
    AVStream* stream = s.format->streams[s.stream];
    s.codec = avcodec_alloc_context3(decoder);
    avcodec_parameters_to_context(s.codec, stream->codecpar);
    s.codec->thread_count = std::max(1, options.threads);
    s.codec->pkt_timebase = stream->time_base;
    if ((result = avcodec_open2(s.codec, decoder, nullptr)) < 0) {
        throw std::runtime_error("Could not open the decoder: " + averror(result));
    }
    s.packet = av_packet_alloc();
    s.inTb = stream->time_base;
    s.outTb = AVRational{options.fpsDenominator, options.fpsNumerator};
    if (s.format->start_time != AV_NOPTS_VALUE) s.offset = av_rescale_q(s.format->start_time, AV_TIME_BASE_Q, s.inTb);
    if (options.start > 0) {
        const int64_t target = int64_t(options.start * AV_TIME_BASE) +
                               (s.format->start_time != AV_NOPTS_VALUE ? s.format->start_time : 0);
        avformat_seek_file(s.format, -1, INT64_MIN, target, target, 0);
        s.offset += av_rescale_q(int64_t(options.start * AV_TIME_BASE), AV_TIME_BASE_Q, s.inTb);
    }
    if (options.seconds > 0) {
        s.limit = av_rescale_q(int64_t(std::llround(options.seconds * 1e6)), AV_TIME_BASE_Q, s.outTb);
    }
    const AVCodecParameters* parameters = stream->codecpar;
    if (parameters->color_trc == AVCOL_TRC_SMPTE2084 || parameters->color_trc == AVCOL_TRC_ARIB_STD_B67) {
        std::fprintf(stderr, "Framaleon live: %s is HDR; it is shown without the tone mapping framaleon.py run "
                             "applies\n", options.path.c_str());
    }
    description_ = std::string(decoder->name) + " " + std::to_string(parameters->width) + "x" +
                   std::to_string(parameters->height);
}

FileSource::~FileSource() = default;

bool FileSource::read(Frame& frame, FrameStamp& stamp) {
    stamp = {};
    State& s = *state_;
    if (s.limit >= 0 && s.nextPts >= s.limit) return false;
    return pull(frame);
}

bool FileSource::pull(Frame& frame) {
    State& s = *state_;
    const auto toGrid = [&](int64_t pts) {
        return av_rescale_q_rnd(pts, s.inTb, s.outTb, AVRounding(AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX));
    };
    for (;;) {
        // Show the front frame until the next one's time comes.
        if (s.pending.size() >= 2 || (s.drained && !s.pending.empty())) {
            if (s.pending.size() >= 2 && s.pending[1].pts <= s.nextPts) {
                s.pending.pop_front();
                continue;
            }
            if (s.pending.size() == 1 && (s.eofPts == AV_NOPTS_VALUE || s.nextPts >= s.eofPts)) {
                s.pending.clear();
                return false;
            }
            State::Pending& front = s.pending.front();
            if (!front.converted) {
                s.converter.convert(*front.frame, s.converted);
                front.converted = true;
            }
            frame = s.converted;
            ++s.nextPts;
            return true;
        }
        if (s.drained) return false;
        FramePtr decoded(av_frame_alloc());
        int result = avcodec_receive_frame(s.codec, decoded.get());
        if (result == 0) {
            int64_t pts = decoded->best_effort_timestamp;
            if (pts == AV_NOPTS_VALUE) pts = s.lastPts == AV_NOPTS_VALUE ? 0 : s.lastPts + std::max<int64_t>(s.lastDuration, 1);
            else pts -= s.offset;
            s.lastPts = pts;
            s.lastDuration = decoded->duration > 0 ? decoded->duration : 0;
            if (options_.start > 0 && pts < 0) continue;   // before the seek point
            s.pending.push_back({std::move(decoded), toGrid(pts), false});
            continue;
        }
        if (result == AVERROR_EOF) {
            s.drained = true;
            if (s.lastPts != AV_NOPTS_VALUE) {
                int64_t duration = s.lastDuration;
                if (duration <= 0) {
                    const AVRational rate = s.format->streams[s.stream]->avg_frame_rate;
                    duration = rate.num ? std::max<int64_t>(1, av_rescale_q(1, av_inv_q(rate), s.inTb)) : 1;
                }
                s.eofPts = toGrid(s.lastPts + duration);
            }
            continue;
        }
        if (result != AVERROR(EAGAIN)) throw std::runtime_error("Decoding failed: " + averror(result));
        if (s.draining) throw std::runtime_error("Decoder stalled");
        for (;;) {
            result = av_read_frame(s.format, s.packet);
            if (result < 0) {
                avcodec_send_packet(s.codec, nullptr);
                s.draining = true;
                break;
            }
            if (s.packet->stream_index != s.stream) {
                av_packet_unref(s.packet);
                continue;
            }
            result = avcodec_send_packet(s.codec, s.packet);
            av_packet_unref(s.packet);
            if (result < 0 && result != AVERROR(EAGAIN)) throw std::runtime_error("Decoding failed: " + averror(result));
            break;
        }
    }
}

} // namespace framaleon::live
