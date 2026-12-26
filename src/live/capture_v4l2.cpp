// SPDX-License-Identifier: GPL-3.0-or-later
// Capture on Linux: Video4Linux2 with memory-mapped buffers.
#include "live/capture.h"
#include "live/captured_picture.h"
#include "live/frame_converter.h"
#include "live/host_clock.h"

#include <linux/videodev2.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

namespace framaleon::live {

namespace {

constexpr int kDevices = 64;             // /dev/video0 to /dev/video63
constexpr uint32_t kBuffers = 4;
// USB cards do not report a lost signal; the frames just stop.
constexpr double kNoFramesPeriods = 5;   // this many frame times without one count as no signal
constexpr double kFirstFrameSec = 3;     // cards need a moment to start
constexpr double kReopenSec = 3;         // reopen the card this often while there is no signal
constexpr double kRestartSec = 0.25;     // after a longer pause the clock starts afresh
constexpr double kSearchSec = 0.5;       // how often to look for a missing card
constexpr uint32_t kType = V4L2_BUF_TYPE_VIDEO_CAPTURE;

int control(int fd, unsigned long request, void* argument) {
    int result;
    do result = ioctl(fd, request, argument);
    while (result < 0 && errno == EINTR);
    return result;
}

std::optional<PixelFormat> formatOf(uint32_t fourcc) {
    switch (fourcc) {
    case V4L2_PIX_FMT_NV12: return PixelFormat::Nv12;
    case V4L2_PIX_FMT_YUYV: return PixelFormat::Yuyv;
    case V4L2_PIX_FMT_UYVY: return PixelFormat::Uyvy;
    case V4L2_PIX_FMT_YUV420: return PixelFormat::Yuv420;
    case V4L2_PIX_FMT_MJPEG:
    case V4L2_PIX_FMT_JPEG: return PixelFormat::Mjpeg;
    default: return std::nullopt;
    }
}

// The rates of one size and format.
void addRates(int fd, uint32_t fourcc, PixelFormat format, uint32_t width, uint32_t height,
              std::vector<CaptureMode>& modes) {
    const auto add = [&](uint32_t numerator, uint32_t denominator) {   // of the frame time
        if (!numerator || !denominator) return;
        const CaptureMode mode{width, height, int(denominator), int(numerator), format};
        if (std::find(modes.begin(), modes.end(), mode) == modes.end()) modes.push_back(mode);
    };
    const size_t before = modes.size();
    v4l2_frmivalenum rate{};
    rate.pixel_format = fourcc;
    rate.width = width;
    rate.height = height;
    for (; control(fd, VIDIOC_ENUM_FRAMEINTERVALS, &rate) == 0; ++rate.index) {
        if (rate.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
            add(rate.discrete.numerator, rate.discrete.denominator);
            continue;
        }
        const double fastest = double(rate.stepwise.min.denominator) / std::max(1u, rate.stepwise.min.numerator);
        for (const auto& [numerator, denominator] : {std::pair{1u, 30u}, {1u, 50u}, {1001u, 60000u}, {1u, 60u}, {1u, 120u}}) {
            if (double(denominator) / numerator <= fastest * 1.001) add(numerator, denominator);
        }
        break;
    }
    if (modes.size() == before) add(1, 60);   // HDMI bridges name no rates: they run at the signal's
}

std::vector<CaptureMode> modesOf(int fd) {
    std::vector<CaptureMode> modes;
    v4l2_fmtdesc description{};
    description.type = kType;
    for (; control(fd, VIDIOC_ENUM_FMT, &description) == 0; ++description.index) {
        const auto format = formatOf(description.pixelformat);
        if (!format || (description.flags & V4L2_FMT_FLAG_EMULATED)) continue;
        v4l2_frmsizeenum size{};
        size.pixel_format = description.pixelformat;
        for (; control(fd, VIDIOC_ENUM_FRAMESIZES, &size) == 0; ++size.index) {
            if (size.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
                addRates(fd, size.pixel_format, *format, size.discrete.width, size.discrete.height, modes);
                continue;
            }
            for (const auto& [w, h] : {std::pair{1280u, 720u}, {1920u, 1080u}, {2560u, 1440u}, {3840u, 2160u}}) {
                if (w >= size.stepwise.min_width && w <= size.stepwise.max_width && h >= size.stepwise.min_height &&
                    h <= size.stepwise.max_height) {
                    addRates(fd, size.pixel_format, *format, w, h, modes);
                }
            }
            break;
        }
    }
    return modes;
}

// The name of the sound card in the same USB or PCI device.
std::string soundNameOf(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code error;
    const fs::path video = fs::canonical("/sys/class/video4linux/" + fs::path(path).filename().string() + "/device", error);
    if (error) return {};
    // Video and sound are two interfaces of one USB device. A PCI card has both itself.
    const bool usb = fs::exists(video / "bInterfaceNumber", error);
    const std::string device = (usb ? video.parent_path() : video).string() + "/";
    for (const auto& entry : fs::directory_iterator("/sys/class/sound", error)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("card", 0) != 0) continue;
        std::error_code missing;
        if (fs::canonical(entry.path(), missing).string().rfind(device, 0) != 0) continue;
        // " 1 [Card           ]: USB-Audio - The card's name"
        std::ifstream cards("/proc/asound/cards");
        for (std::string line; std::getline(cards, line);) {
            const auto dash = line.find(" - ");
            if (line.find("]:") != std::string::npos && dash != std::string::npos &&
                std::atoi(line.c_str()) == std::atoi(name.c_str() + 4)) {
                return line.substr(dash + 3);
            }
        }
    }
    return {};
}

// Returns -1 with errno set when this is no capture device.
int openDevice(const std::string& path, CaptureDevice& device) {
    const int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    v4l2_capability capability{};
    const bool known = control(fd, VIDIOC_QUERYCAP, &capability) == 0;
    const uint32_t caps = capability.capabilities & V4L2_CAP_DEVICE_CAPS ? capability.device_caps : capability.capabilities;
    if (known && caps & V4L2_CAP_VIDEO_CAPTURE && caps & V4L2_CAP_STREAMING) {
        device.id = path;
        device.name = reinterpret_cast<const char*>(capability.card);
        device.modes = modesOf(fd);
    }
    if (device.modes.empty()) {
        close(fd);
        errno = ENODEV;
        return -1;
    }
    return fd;
}

class V4l2Source : public CaptureSource {
public:
    V4l2Source(const CaptureSettings& settings, uint32_t width, uint32_t height)
        : width_(width), height_(height), settings_(settings), converter_(width, height, 3) {}
    ~V4l2Source() override {
        closeDevice();
    }

    bool read(Frame& frame, FrameStamp& stamp) override {
        while (!stopping_) {
            if (reopen_.exchange(false)) closeDevice();
            if (fd_ < 0 && (hostSeconds() < retryAt_ || !openAny())) {
                std::unique_lock lock(mutex_);
                changed_.wait_for(lock, std::chrono::duration<double>(kSearchSec), [&] { return stopping_ || reopen_; });
                continue;
            }
            pollfd ready{fd_, POLLIN | POLLPRI, 0};
            if (poll(&ready, 1, 50) < 0 && errno != EINTR) {
                lose(strerror(errno));
                continue;
            }
            if (ready.revents & POLLPRI && signalChanged()) {
                closeDevice();
                continue;
            }
            if (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                lose("unplugged");
                continue;
            }
            v4l2_buffer newest{};
            const int taken = ready.revents & POLLIN ? takeNewest(newest) : 0;
            if (taken < 0) {
                lose(errno == ENODEV ? "unplugged" : strerror(errno));
                continue;
            }
            const double now = hostSeconds();
            if (!taken) {
                checkSignal(now);
                continue;
            }
            const bool good = convert(newest, frame);
            const v4l2_buffer info = newest;
            if (control(fd_, VIDIOC_QBUF, &newest) < 0) {
                lose(errno == ENODEV ? "unplugged" : strerror(errno));
                continue;
            }
            if (!good) continue;
            stampFrame(info, now, stamp);
            lastFrame_ = now;
            setState(CaptureState::Running);
            return true;
        }
        return false;
    }

    void stop() override {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        changed_.notify_all();
    }

    double fps() const override {
        std::lock_guard lock(mutex_);
        return mode_.fps();
    }

    std::string description() const override {
        std::lock_guard lock(mutex_);
        return status_.device.empty() ? std::string("capture card") : status_.device + ", " + status_.mode;
    }

    CaptureStatus status() const override {
        std::lock_guard lock(mutex_);
        return status_;
    }

    void configure(const CaptureSettings& settings) override {
        std::lock_guard lock(mutex_);
        if (settings.device != settings_.device || settings.mode != settings_.mode) reopen_ = true;
        settings_ = settings;
        status_.colors = captureColors(settings_, mode_, driverColors_ ? &*driverColors_ : nullptr);
        changed_.notify_all();
    }

private:
    struct Buffer {
        void* data = MAP_FAILED;
        size_t bytes = 0;
    };

    void setState(CaptureState state) {
        std::lock_guard lock(mutex_);
        if (status_.state == state) return;
        status_.state = state;
        std::fprintf(stderr, "Framaleon live: %s: %s\n", status_.device.c_str(),
                     state == CaptureState::Running ? "receiving frames" : "no signal");
    }

    void checkSignal(double now) {
        const double limit = lastFrame_ > opened_ ? kNoFramesPeriods / fps() : kFirstFrameSec;
        if (now - std::max(lastFrame_, opened_) <= std::max(limit, 0.05)) return;
        setState(CaptureState::NoFrames);
        if (now - std::max(lastFrame_, opened_) > kReopenSec) closeDevice();
    }

    void lose(const std::string& why) {
        closeDevice();
        retryAt_ = hostSeconds() + kSearchSec;
        std::lock_guard lock(mutex_);
        std::fprintf(stderr, "Framaleon live: %s: %s\n", status_.device.c_str(), why.c_str());
        status_.state = CaptureState::Lost;
        status_.problem = why;
    }

    void closeDevice() {
        if (fd_ < 0) return;
        int type = kType;
        control(fd_, VIDIOC_STREAMOFF, &type);
        for (Buffer& buffer : buffers_) {
            if (buffer.data != MAP_FAILED) munmap(buffer.data, buffer.bytes);
        }
        buffers_.clear();
        close(fd_);
        fd_ = -1;
        restart_ = true;
    }

    // Opens the chosen card. Without a choice, the one that was in use, else the first.
    bool openAny() {
        CaptureSettings settings;
        std::string previous;
        {
            std::lock_guard lock(mutex_);
            settings = settings_;
            previous = status_.device;
        }
        CaptureState state = CaptureState::Lost;
        std::string problem = settings.device.empty() ? "no capture card found" : settings.device + " not found";
        for (const std::string& name : {settings.device.empty() ? previous : settings.device, std::string()}) {
            if (name.empty() && !settings.device.empty()) break;
            for (int i = 0; i < kDevices; ++i) {
                CaptureDevice device;
                const std::string path = "/dev/video" + std::to_string(i);
                const int fd = openDevice(path, device);
                if (fd < 0) {
                    if (errno == EACCES) {
                        state = CaptureState::Denied;
                        problem = "no permission to use " + path + " (add yourself to the video group)";
                    }
                    continue;
                }
                fd_ = fd;
                if (name.empty() || name == device.name || name == path) {
                    device.soundName = soundNameOf(path);
                    if (startDevice(device, settings)) return true;
                    problem = device.name + ": " + (errno == EBUSY ? "in use by another program" : strerror(errno));
                }
                closeDevice();
            }
        }
        std::lock_guard lock(mutex_);
        if (status_.problem != problem) std::fprintf(stderr, "Framaleon live: %s\n", problem.c_str());
        status_.state = state;
        status_.problem = problem;
        return false;
    }

    // Returns false with errno set.
    bool startDevice(const CaptureDevice& device, const CaptureSettings& settings) {
        // HDMI bridges want to be told the signal's timing first. USB cards have no such call.
        v4l2_dv_timings timings{};
        if (control(fd_, VIDIOC_QUERY_DV_TIMINGS, &timings) == 0) control(fd_, VIDIOC_S_DV_TIMINGS, &timings);
        ModeWish wish;
        parseModeWish(settings.mode, wish);
        CaptureMode mode = *chooseMode(device.modes, wish, width_, height_);

        v4l2_format format{};
        for (const uint32_t fourcc : {V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_YUYV, V4L2_PIX_FMT_UYVY, V4L2_PIX_FMT_YUV420,
                                      V4L2_PIX_FMT_MJPEG, V4L2_PIX_FMT_JPEG}) {
            if (formatOf(fourcc) != mode.format) continue;
            format = {};
            format.type = kType;
            format.fmt.pix.width = mode.width;
            format.fmt.pix.height = mode.height;
            format.fmt.pix.field = V4L2_FIELD_NONE;
            format.fmt.pix.pixelformat = fourcc;
            if (control(fd_, VIDIOC_S_FMT, &format) < 0) return false;
            if (formatOf(format.fmt.pix.pixelformat) == mode.format) break;
        }
        // The driver may have chosen something else.
        const auto chosen = formatOf(format.fmt.pix.pixelformat);
        if (!chosen || !format.fmt.pix.width || !format.fmt.pix.height) {
            errno = EINVAL;
            return false;
        }
        mode.format = *chosen;
        mode.width = format.fmt.pix.width;
        mode.height = format.fmt.pix.height;
        stride_ = format.fmt.pix.bytesperline;
        v4l2_streamparm rate{};
        rate.type = kType;
        rate.parm.capture.timeperframe.numerator = uint32_t(mode.fpsDenominator);
        rate.parm.capture.timeperframe.denominator = uint32_t(mode.fpsNumerator);
        const v4l2_fract& period = rate.parm.capture.timeperframe;
        if (control(fd_, VIDIOC_S_PARM, &rate) == 0 && period.numerator && period.denominator) {
            mode.fpsNumerator = int(period.denominator);
            mode.fpsDenominator = int(period.numerator);
        }

        v4l2_requestbuffers request{};
        request.count = kBuffers;
        request.type = kType;
        request.memory = V4L2_MEMORY_MMAP;
        if (control(fd_, VIDIOC_REQBUFS, &request) < 0) return false;
        for (uint32_t i = 0; i < request.count; ++i) {
            v4l2_buffer info{};
            info.type = kType;
            info.memory = V4L2_MEMORY_MMAP;
            info.index = i;
            if (control(fd_, VIDIOC_QUERYBUF, &info) < 0) return false;
            Buffer buffer{mmap(nullptr, info.length, PROT_READ, MAP_SHARED, fd_, off_t(info.m.offset)), info.length};
            buffers_.push_back(buffer);
            if (buffer.data == MAP_FAILED || control(fd_, VIDIOC_QBUF, &info) < 0) return false;
        }
        v4l2_event_subscription event{};   // HDMI bridges only
        event.type = V4L2_EVENT_SOURCE_CHANGE;
        control(fd_, VIDIOC_SUBSCRIBE_EVENT, &event);
        int type = kType;
        if (control(fd_, VIDIOC_STREAMON, &type) < 0) return false;

        opened_ = hostSeconds();
        std::lock_guard lock(mutex_);
        mode_ = mode;
        readDriverColors(format.fmt.pix);
        status_.device = device.name;
        status_.model = device.model.empty() ? device.name : device.model;
        status_.soundName = device.soundName;
        status_.mode = mode.name();
        status_.colors = captureColors(settings, mode, driverColors_ ? &*driverColors_ : nullptr);
        if (status_.state != CaptureState::NoFrames) status_.state = CaptureState::Waiting;
        status_.problem.clear();
        std::fprintf(stderr, "Framaleon live: %s (%s): %s, BT.%s %s range\n", device.name.c_str(), device.id.c_str(),
                     status_.mode.c_str(), status_.colors.bt709 ? "709" : "601", status_.colors.full ? "full" : "limited");
        return true;
    }

    // Called with mutex_ held. Takes only what the driver states outright.
    void readDriverColors(const v4l2_pix_format& format) {
        driverColors_.reset();
        if (format.ycbcr_enc == V4L2_YCBCR_ENC_DEFAULT && format.quantization == V4L2_QUANTIZATION_DEFAULT) return;
        CaptureColors colors{mode_.height >= 720, format.quantization == V4L2_QUANTIZATION_FULL_RANGE};
        if (format.ycbcr_enc != V4L2_YCBCR_ENC_DEFAULT) {
            colors.bt709 = format.ycbcr_enc == V4L2_YCBCR_ENC_709 || format.ycbcr_enc == V4L2_YCBCR_ENC_XV709;
        }
        driverColors_ = colors;
    }

    bool signalChanged() {
        v4l2_event event{};
        bool changed = false;
        while (control(fd_, VIDIOC_DQEVENT, &event) == 0) changed |= event.type == V4L2_EVENT_SOURCE_CHANGE;
        return changed;
    }

    // Takes every finished buffer and gives back all but the newest. Returns 1, 0 when there is none, or -1.
    int takeNewest(v4l2_buffer& newest) {
        bool have = false;
        for (;;) {
            v4l2_buffer buffer{};
            buffer.type = kType;
            buffer.memory = V4L2_MEMORY_MMAP;
            if (control(fd_, VIDIOC_DQBUF, &buffer) < 0) {
                // EIO: a frame was lost, but the stream goes on.
                return errno == EAGAIN || errno == EIO ? int(have) : -1;
            }
            const bool broken = buffer.flags & V4L2_BUF_FLAG_ERROR || !buffer.bytesused || buffer.index >= buffers_.size();
            if (!broken) std::swap(buffer, newest);
            if (broken || have) {
                if (control(fd_, VIDIOC_QBUF, &buffer) < 0) return -1;
                std::lock_guard lock(mutex_);
                ++status_.skipped;
            }
            have |= !broken;
        }
    }

    void stampFrame(const v4l2_buffer& buffer, double now, FrameStamp& stamp) {
        // The driver's time is when the frame began to arrive.
        double time = double(buffer.timestamp.tv_sec) + double(buffer.timestamp.tv_usec) * 1e-6;
        const bool monotonic = (buffer.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
        if (!monotonic || time > now || time <= lastTime_ || now - time > 0.5) time = now;
        if (now - lastFrame_ > kRestartSec) restart_ = true;
        // The counter is 32 bits wide. Some drivers do not count, so go by the time there.
        int64_t step = int64_t(uint32_t(buffer.sequence - lastSequence_));
        if (restart_) step = 1;
        else if (step == 0) step = std::max<int64_t>(1, std::llround((time - lastTime_) * fps()));
        sequence_ += step;
        if (step > 1) {
            std::lock_guard lock(mutex_);
            status_.missing += step - 1;
        }
        lastSequence_ = buffer.sequence;
        lastTime_ = time;
        stamp = {sequence_, time, restart_};
        restart_ = false;
    }

    bool convert(const v4l2_buffer& buffer, Frame& frame) {
        auto* const data = static_cast<uint8_t*>(buffers_[buffer.index].data);
        const AVFrame* const picture = picture_.read(mode_, status().colors, data, buffer.bytesused, int(stride_));
        if (!picture) return false;
        converter_.convert(*picture, frame);
        return true;
    }

    const uint32_t width_, height_;
    mutable std::mutex mutex_;   // guards settings_, status_, driverColors_, and mode_ outside the reading thread
    std::condition_variable changed_;
    CaptureSettings settings_;
    CaptureStatus status_;
    CaptureMode mode_;
    std::optional<CaptureColors> driverColors_;
    std::atomic<bool> stopping_{false}, reopen_{false};
    // The rest belongs to the reading thread.
    int fd_ = -1;
    std::vector<Buffer> buffers_;
    uint32_t stride_ = 0, lastSequence_ = 0;
    int64_t sequence_ = -1;
    bool restart_ = true;
    double opened_ = 0, lastFrame_ = 0, lastTime_ = 0, retryAt_ = 0;
    FrameConverter converter_;
    CapturedPicture picture_;
};

} // namespace

std::vector<CaptureDevice> listCaptureDevices() {
    std::vector<CaptureDevice> devices;
    for (int i = 0; i < kDevices; ++i) {
        CaptureDevice device;
        const int fd = openDevice("/dev/video" + std::to_string(i), device);
        if (fd < 0) continue;
        close(fd);
        device.soundName = soundNameOf(device.id);
        devices.push_back(std::move(device));
    }
    return devices;
}

std::unique_ptr<CaptureSource> openCapture(const CaptureSettings& settings, uint32_t width, uint32_t height) {
    return std::make_unique<V4l2Source>(settings, width, height);
}

} // namespace framaleon::live
