// SPDX-License-Identifier: GPL-3.0-or-later
// framaleon-capture-test: the live app's capture and sound code without a card. Run by tests/test_capture.py.
//
//   framaleon-capture-test                          the checks that need no video; exit status 0 when all pass
//   framaleon-capture-test COUNT W H [RANGE]        read COUNT frames from the first card and write them to stdout as
//                                                   NV12, with one line per frame and per change of state on stderr
#include "live/capture.h"
#include "live/host_clock.h"
#include "live/pacing.h"
#include "live/sound.h"
#include "platform.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <random>
#include <string>
#include <vector>

using namespace framaleon;
using namespace framaleon::live;

namespace {

int failures = 0, checks = 0;

void check(bool ok, const std::string& what, double value = 0) {
    ++checks;
    failures += !ok;
    std::printf("%s %-78s %g\n", ok ? "ok  " : "FAIL", what.c_str(), value);
}

void modes() {
    ModeWish wish;
    check(parseModeWish("1920x1080@120 MJPEG", wish) && wish.width == 1920 && wish.height == 1080 && wish.fps == 120 &&
              wish.format == "mjpeg", "mode: size, rate and format");
    check(parseModeWish("@59.94", wish) && !wish.width && wish.fps == 59.94, "mode: a rate alone");
    check(parseModeWish("", wish) && !parseModeWish("1920", wish) && !parseModeWish("@x", wish) &&
              !parseModeWish("h264", wish), "mode: mistakes are refused");

    const auto pick = [](const std::vector<CaptureMode>& modes, const std::string& text) {
        ModeWish wanted;
        parseModeWish(text, wanted);
        return chooseMode(modes, wanted, 1920, 1080)->name();
    };
    const std::vector<CaptureMode> usb2 = {{1920, 1080, 5, 1, PixelFormat::Yuyv},
                                           {1920, 1080, 60, 1, PixelFormat::Mjpeg},
                                           {1280, 720, 60, 1, PixelFormat::Mjpeg},
                                           {640, 480, 60, 1, PixelFormat::Yuyv}};
    check(pick(usb2, "") == "1920x1080@60 mjpeg", "mode: a full rate comes before raw video");
    const std::vector<CaptureMode> usb3 = {{3840, 2160, 30, 1, PixelFormat::Nv12},
                                           {1920, 1080, 120, 1, PixelFormat::Nv12},
                                           {1920, 1080, 60, 1, PixelFormat::Mjpeg},
                                           {1920, 1080, 60, 1, PixelFormat::Yuyv},
                                           {1920, 1080, 60, 1, PixelFormat::Nv12},
                                           {1920, 1080, 50, 1, PixelFormat::Nv12}};
    check(pick(usb3, "") == "1920x1080@60 nv12", "mode: 60 fps NV12 at the processing size");
    check(pick(usb3, "@120") == "1920x1080@120 nv12", "mode: 120 fps when asked for");
    check(pick(usb3, "@50") == "1920x1080@50 nv12", "mode: 50 fps when asked for");
    check(pick(usb3, "3840x2160") == "3840x2160@30 nv12", "mode: 4K when asked for");
    check(pick(usb3, "yuyv") == "1920x1080@60 yuyv", "mode: a format when asked for");
    check(chooseMode({}, {}, 1920, 1080) == nullptr, "mode: none to choose from");
}

void colors() {
    const CaptureMode hd{1920, 1080, 60, 1, PixelFormat::Nv12}, sd{720, 576, 50, 1, PixelFormat::Yuyv},
        jpeg{1920, 1080, 60, 1, PixelFormat::Mjpeg};
    const CaptureColors driver{false, true};
    CaptureSettings settings;
    check(captureColors(settings, hd, nullptr) == CaptureColors{true, false}, "colours: HD is BT.709 limited");
    check(captureColors(settings, sd, nullptr) == CaptureColors{false, false}, "colours: SD is BT.601 limited");
    check(captureColors(settings, jpeg, nullptr) == CaptureColors{false, true}, "colours: MJPEG is BT.601 full");
    check(captureColors(settings, hd, &driver) == driver, "colours: the driver knows better");
    settings.matrix = "709";
    settings.range = "limited";
    check(captureColors(settings, jpeg, &driver) == CaptureColors{true, false}, "colours: the setting wins");
}

// One refresh per frame, with the frame's boundary drifting slowly past the refresh and some noise.
void slips() {
    for (const double ppm : {300.0, -300.0}) {
        std::mt19937 random(1);
        std::normal_distribution<double> noise(0, 0.02);
        int64_t shown = -1;
        int repeats = 0, skips = 0;
        for (int i = 0; i < 20000; ++i) {
            const double position = 10.5 + i * (1 + ppm * 1e-6) + noise(random);
            const int64_t next = shown < 0 ? int64_t(position) : followFrames(position, shown);
            if (i) {
                repeats += next == shown;
                skips += next == shown + 2;
            }
            shown = next;
        }
        check(repeats + skips == 6, "pacing: one slip per frame of drift, at " + std::to_string(int(ppm)) + " ppm",
              repeats + skips);
    }
}

void soundNames() {
    const std::vector<std::string> devices = {"Built-in Audio Analog Stereo", "USB3.0 Capture Digital Stereo (IEC958)"};
    check(matchSoundDevice(devices, "USB3. 0 capture", "USB3. 0 capture: USB3. 0 captur") == devices[1],
          "sound: the card's own input is found");
    check(matchSoundDevice(devices, "", "USB3. 0 capture: USB3. 0 captur") == devices[1], "sound: also by the card's name");
    check(matchSoundDevice(devices, "", "Other card").empty() && matchSoundDevice(devices, "", "").empty(),
          "sound: never someone else's");
}

// Plays through a device whose clock is off, in blocks that come unevenly, with SDL's whole-hertz playback rates.
void soundSync() {
    for (const double ppm : {0.0, 150.0, -400.0}) {
        SoundBuffer buffer;
        std::mt19937 random(2);
        std::uniform_real_distribution<double> jitter(0, 0.004);
        std::vector<float> in(480 * kSoundChannels, 0.5f), out(256 * kSoundChannels);
        double time = 0, worst = 0, low = 1e9, high = 0, played = 0;
        const double delay = 0.06;
        for (double shift = 0; time < 120;) {
            const double now = time + jitter(random);
            while (double(buffer.written()) < now * kSoundRate) buffer.write(in.data(), 480);
            if (time > 60 && shift == 0) {   // the display delay is raised by 8 ms
                shift = 0.008;
                buffer.realign();
            }
            buffer.read(out.data(), 256, (now - delay - shift) * kSoundRate, now);
            const double rate = std::floor(kSoundRate * buffer.ratio());
            time += 256 / (rate * (1 + ppm * 1e-6));
            const bool settled = (time > 5 && time < 60) || time > 61.5;
            if (settled) {
                const double truth = (time - delay - shift) * kSoundRate - double(buffer.position());
                worst = std::max(worst, std::abs(truth / 48 + 2));   // the blocks come 2 ms late on average
                played += out[0] == 0.5f;
                if (time > 30 && time < 60) {
                    low = std::min(low, buffer.ratio());
                    high = std::max(high, buffer.ratio());
                }
            }
        }
        const std::string at = ", device off by " + std::to_string(int(ppm)) + " ppm";
        check(worst < 4, "sound: stays with the picture (ms)" + at, worst);
        check((high - low) * 1e6 < 120, "sound: the speed holds still (ppm)" + at, (high - low) * 1e6);
        check(played > 20000, "sound: no gaps" + at, played);
        check(buffer.jumps() <= 4, "sound: jumps only at the start and at the change" + at, double(buffer.jumps()));
    }
}

// A tone, and the display delay is raised by 8 ms in the middle.
void soundJump() {
    SoundBuffer buffer;
    std::vector<float> in(480 * kSoundChannels), out(256 * kSoundChannels), played;
    const auto tone = [](int64_t frame) {
        return 0.5f * float(std::sin(double(frame) * 2 * std::numbers::pi * 220 / kSoundRate));
    };
    for (int block = 0; block < 400; ++block) {
        const double now = block * 256.0 / kSoundRate;
        while (double(buffer.written()) < (now + 0.01) * kSoundRate) {
            for (size_t i = 0; i < in.size(); ++i) in[i] = tone(buffer.written() + int64_t(i) / kSoundChannels);
            buffer.write(in.data(), 480);
        }
        if (block == 300) buffer.realign();
        buffer.read(out.data(), 256, (now - (block < 300 ? 0.06 : 0.068)) * kSoundRate, now);
        for (size_t i = 0; block >= 200 && i < 256; ++i) played.push_back(out[i * kSoundChannels]);
    }
    // How sharply the sound bends, before the change and around it.
    double usual = 0, change = 0;
    for (size_t i = 2; i < played.size(); ++i) {
        const double bend = std::abs(played[i] - 2 * played[i - 1] + played[i - 2]);
        double& most = i < 90 * 256 ? usual : change;
        most = std::max(most, bend);
    }
    // Blending two tones of this loudness over 5 ms bends the sound by up to 1/240 more. A cut bends it by up to 1.
    check(usual > 0 && change < usual + 1.0 / 240, "sound: no click when the display delay changes", change);
}

int readFrames(int argc, char** argv) {
    const int count = std::atoi(argv[1]);
    CaptureSettings settings;
    if (argc > 4) settings.range = argv[4];
    const auto source = openCapture(settings, uint32_t(std::atoi(argv[2])), uint32_t(std::atoi(argv[3])));
    Frame frame;
    FrameStamp stamp;
    for (int i = 0; i < count && source->read(frame, stamp); ++i) {
        std::fprintf(stderr, "frame %lld %.6f %d %.6f\n", (long long)stamp.sequence, stamp.time, int(stamp.restart),
                     hostSeconds());
        std::fwrite(frame.data(), 1, frame.size(), stdout);
    }
    const CaptureStatus status = source->status();
    std::fprintf(stderr, "status %s | %s | missing %lld\n", status.device.c_str(), status.mode.c_str(),
                 (long long)status.missing);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    useBinaryPipes();
    writeMessagesAtOnce();
    if (argc >= 4) return readFrames(argc, argv);
    modes();
    colors();
    slips();
    soundNames();
    soundSync();
    soundJump();
    std::printf("%d of %d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
