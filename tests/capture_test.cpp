// SPDX-License-Identifier: GPL-3.0-or-later
// framaleon-capture-test: the live app's capture and sound code without a card. Run by tests/test_capture.py.
//
//   framaleon-capture-test                          the checks that need no video; exit status 0 when all pass
//   framaleon-capture-test COUNT W H [RANGE]        read COUNT frames from the first card and write them to stdout as
//                                                   NV12, with one line per frame and per change of state on stderr
#include "live/card_source.h"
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

    const auto largest = [](const std::vector<CaptureMode>& modes, const std::string& text) {
        return largestPicture(modes, text).height;
    };
    const std::vector<CaptureMode> qhd = {{2560, 1440, 60, 1, PixelFormat::Mjpeg},
                                          {2560, 1440, 30, 1, PixelFormat::Yuyv},
                                          {1920, 1080, 60, 1, PixelFormat::Yuyv},
                                          {1920, 1080, 120, 1, PixelFormat::Mjpeg}};
    check(largest(usb2, "") == 1080 && largest({usb2[2]}, "") == 720, "picture: no more than the card has");
    check(largest(usb3, "") == 1080, "picture: 4K at 30 fps does not count");
    check(largest(usb3, "3840x2160") == 2160 && largest(usb3, "3840x2160@30") == 2160, "picture: 4K when asked for");
    check(largest(qhd, "") == 1440, "picture: 1440p at 60 fps");
    check(largest(qhd, "yuyv") == 1080, "picture: a format that is slow at 1440p");
    check(largest(qhd, "@120") == 1080, "picture: a rate that 1440p does not have");
    check(!largestPicture({}, "").known(), "picture: not known without modes");

    const auto used = [](const char* choice, const PictureSize& source, const PictureSize& screen) {
        return usedPictureSize(pictureChoice(choice), source, screen).height;
    };
    const PictureSize none, hd{1280, 720}, fhd{1920, 1080}, wqhd{2560, 1440}, uhd{3840, 2160}, wide{3440, 1440};
    check(used("auto", uhd, uhd) == 2160 && used("auto", uhd, wqhd) == 1440 && used("auto", uhd, fhd) == 1080,
          "picture: Auto stops at the screen's size");
    check(used("auto", wqhd, uhd) == 1440 && used("auto", fhd, uhd) == 1080, "picture: Auto stops at the source's size");
    check(used("2160", uhd, fhd) == 1080 && used("2160", wqhd, uhd) == 1440, "picture: a choice that is too large");
    check(used("1080", uhd, uhd) == 1080 && used("", uhd, uhd) == 1080 && used("x", uhd, uhd) == 1080,
          "picture: 1080p unless asked for more");
    check(used("auto", uhd, wide) == 1440 && used("auto", fhd, {1366, 768}) == 1080, "picture: wide and small screens");
    check(used("auto", hd, uhd) == 720 && used("1080", hd, uhd) == 720 && used("720", fhd, fhd) == 720,
          "picture: 720p stays 720p");
    check(used("1080", {1600, 900}, uhd) == 1080 && used("auto", {3440, 1440}, uhd) == 2160,
          "picture: a size in between loses nothing");
    check(pictureOption("4k") == "2160" && pictureOption("Auto") == "auto" && pictureOption("720p") == "720" &&
              pictureOption("1280x720").empty() && pictureOption("").empty(), "picture: names on the command line");
    check(used("1440", none, none) == 1440, "picture: nothing known yet");

    // What Windows lists for a card that has YUYV and MJPEG.
    std::vector<CaptureMode> windows = {{1920, 1080, 60, 1, PixelFormat::Yuyv},  {1920, 1080, 60, 1, PixelFormat::Nv12},
                                        {1920, 1080, 60, 1, PixelFormat::Mjpeg}, {2560, 1440, 60, 1, PixelFormat::Nv12},
                                        {2560, 1440, 60, 1, PixelFormat::Mjpeg}, {1280, 720, 60, 1, PixelFormat::Yuyv},
                                        {1280, 720, 60, 1, PixelFormat::Nv12}};
    dropDecoded(windows);
    check(pick(windows, "") == "1920x1080@60 yuyv" && pick(windows, "nv12 1920x1080") == "1920x1080@60 yuyv",
          "mode: raw video comes before decoded MJPEG");
    check(pick(windows, "2560x1440") == "2560x1440@60 nv12" && pick(windows, "1280x720") == "1280x720@60 nv12" &&
              windows.size() == 6, "mode: NV12 stays where YUYV or MJPEG is missing");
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
    const std::vector<std::string> cyrillic = {"\u041c\u0438\u043a\u0440\u043e\u0444\u043e\u043d", "\u0417\u0432\u0443\u043a"};
    check(matchSoundDevice(cyrillic, cyrillic[1], "") == cyrillic[1] &&
              matchSoundDevice(cyrillic, "", "\u0417\u0432\u0443\u043a: 1") == cyrillic[1], "sound: names in any script");

    const auto choose = [](const std::vector<SoundInput>& inputs, const char* container, const char* model) {
        const SoundInput* const input = chooseSoundInput(inputs, container, model);
        return input ? input->name : std::string();
    };
    const SoundInput microphone{"Microphone", "", "ven_8086&dev_a0c8"}, card{"Card", "{1}", "vid_534d&pid_2109"},
        twin{"Twin", "{2}", "vid_534d&pid_2109"};
    SoundInput off = card;
    off.off = true;
    check(choose({microphone, twin, card}, "{1}", "vid_534d&pid_2109") == "Card", "sound: the input in the same device");
    check(choose({microphone, card}, "", "vid_534d&pid_2109") == "Card", "sound: else the only one of the same model");
    check(choose({microphone, twin, card}, "", "vid_534d&pid_2109").empty(), "sound: not one of two");
    check(choose({microphone, card}, "", "").empty() && choose({microphone}, "{1}", "vid_534d&pid_2109").empty(),
          "sound: never the microphone");
    check(chooseSoundInput({microphone, off}, "{1}", "")->off, "sound: found although it is turned off");
}

void kinds() {
    using enum DeviceKind;
    check(kindOf("HD Pro Webcam C920", "046d", true) == Webcam && kindOf("Integrated Camera: Integrated C", "", false) == Webcam &&
              kindOf("Elgato Facecam", "0fd9", true) == Webcam, "card: webcams are known by their names");
    check(kindOf("USB3. 0 capture", "", false) == Card && kindOf("Cam Link 4K", "0fd9", true) == Card &&
              kindOf("USB Video", "534d", true) == Card, "card: capture cards by their names and makers");
    check(kindOf("HD USB Camera", "1234", true) == Webcam && kindOf("USB Video", "1234", false) == Unknown,
          "card: anything else by its exposure and focus");

    const auto order = [](const char* chosen, const char* previous) {
        std::string text;
        for (const Search& search : searches(chosen, previous)) {
            text += search.name.empty() ? (search.kind == Card ? "card " : "unknown ") : search.name + " ";
        }
        return text;
    };
    check(order("Mine", "Last") == "Mine " && order("", "Last") == "Last card unknown " && order("", "") == "card unknown ",
          "card: a chosen one or nothing; else the last one, cards, unknown ones");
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
        check(buffer.jumps() <= 2, "sound: jumps only at the start, and glides at the change" + at, double(buffer.jumps()));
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

// A card without a system behind it, for what all systems share.
class TestCard : public CardSource {
public:
    TestCard() : CardSource({}, 1920, 1080) {}
    bool read(Frame&, FrameStamp&) override { return ready(); }
    using CardSource::gotFrame, CardSource::lose, CardSource::noFrame, CardSource::ready;

    std::vector<CaptureDevice> devices;
    std::string failure;   // of every card
    bool allowed = true;
    int tries = 0, closed = 0;

private:
    bool isOpen() const override { return open_; }
    bool openCard(Attempt& search) override {
        ++tries;
        if (!allowed) {
            search.denied("not allowed", "a page");
            return false;
        }
        for (const Search& step : search.steps) {
            for (const CaptureDevice& device : devices) {
                if (!search.wants(step, device)) continue;
                if (failure.empty()) {
                    useMode(modeFor(device, search.settings), {});
                    opened(device);
                    return open_ = true;
                }
                search.failed(device, failure);
            }
        }
        return false;
    }
    void closeCard() override {
        closed += open_;
        open_ = false;
    }
    bool open_ = false;
};

void sharedByAllSystems() {
    const std::vector<CaptureMode> modes = {{1920, 1080, 60, 1, PixelFormat::Nv12}};
    const auto device = [&](const char* name, const char* id, DeviceKind kind) {
        CaptureDevice made;
        made.name = name;
        made.id = id;
        made.modes = modes;
        made.kind = kind;
        return made;
    };
    TestCard card;
    card.devices = {device("Face camera", "1", DeviceKind::Webcam)};
    check(!card.ready() && card.status().state == CaptureState::Lost && card.status().problem == noCardText("Face camera"),
          "card: a webcam is left alone, and named");
    card.devices.push_back(device("Odd device", "2", DeviceKind::Unknown));
    card.devices.push_back(device("Game card", "3", DeviceKind::Card));
    card.failure = "in use";
    check(!card.ready() && card.status().problem == "Odd device: in use" && card.status().tried == "Odd device",
          "card: every device that fits is tried");
    card.allowed = false;
    check(!card.ready() && card.status().state == CaptureState::Denied && card.status().page == "a page",
          "card: refused, with the page that helps");
    const int tries = card.tries;
    card.ready();
    check(card.tries == tries, "card: a refused one is not tried all the time");
    card.allowed = true;
    card.failure.clear();
    CaptureSettings chosen;
    chosen.range = "full";
    chosen.device = "3";
    card.configure(chosen);
    const bool opened = card.ready();   // at once, without the wait for a refused one
    CaptureStatus status = card.status();
    check(opened && status.device == "Game card" && status.state == CaptureState::Waiting && status.problem.empty() &&
              status.page.empty() && status.colors.full, "card: a new choice opens it, and the message goes");
    chosen.range = "limited";
    card.configure(chosen);
    check(card.ready() && !card.closed && !card.status().colors.full, "card: other colours do not open it again");

    double now = hostSeconds();
    FrameStamp stamp = card.gotFrame(now - 0.01, now, now);
    check(stamp.restart && stamp.time == now - 0.01 && card.status().state == CaptureState::Running, "card: the first frame");
    stamp = card.gotFrame(now + 3.0 / 60 - 0.01, now + 3.0 / 60, now + 3.0 / 60);
    check(!stamp.restart && stamp.sequence == 3 && card.status().missing == 2, "card: lost frames are counted by the time",
          double(stamp.sequence));
    stamp = card.gotFrame(now + 4.0 / 60 - 0.01, now + 4.0 / 60, now + 4.0 / 60, 5);
    check(stamp.sequence == 8 && card.status().missing == 6, "card: or by the card's own counter", double(stamp.sequence));
    for (const double wrong : {std::nan(""), 0.0, now + 9, now - 9}) {
        now += 1.0 / 60;
        stamp = card.gotFrame(wrong, now + 0.1, now + 0.1);
        check(stamp.time == now + 0.1, "card: a wrong time from the driver is not used", wrong);
    }
    now += 0.1;
    card.noFrame(now + 0.05);
    check(card.status().state == CaptureState::Running, "card: one late frame is no lost signal");
    card.noFrame(now + 1);
    check(card.status().state == CaptureState::NoFrames && !card.closed, "card: no signal");
    card.noFrame(now + 4);
    check(card.closed == 1, "card: opened afresh when there is none for long");
    check(card.ready() && card.status().state == CaptureState::NoFrames, "card: still none until a frame comes");
    now = hostSeconds();
    check(card.gotFrame(now, now, now).restart && card.status().state == CaptureState::Running, "card: and then the clock restarts");
    card.lose("unplugged");
    status = card.status();
    check(status.state == CaptureState::Lost && status.problem == "unplugged" && status.page.empty(), "card: unplugged");
    // It opens, but stops before its first frame, again and again.
    while (!card.ready()) {}
    card.lose("broken");
    while (!card.ready()) {}
    check(card.status().problem == "broken" && card.status().state == CaptureState::Lost, "card: a message that stays");
    now = hostSeconds();
    card.gotFrame(now, now, now);
    check(card.status().problem.empty(), "card: until a frame comes");
    card.stop();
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
    kinds();
    sharedByAllSystems();
    soundSync();
    soundJump();
    std::printf("%d of %d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
