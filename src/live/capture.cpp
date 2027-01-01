// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/capture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <stdexcept>   // NOLINT(misc-include-cleaner): for systems without capture cards
#include <tuple>

namespace framaleon::live {

const char* pixelFormatName(PixelFormat format) {
    switch (format) {
    case PixelFormat::Nv12: return "nv12";
    case PixelFormat::Yuyv: return "yuyv";
    case PixelFormat::Uyvy: return "uyvy";
    case PixelFormat::Yuv420: return "yuv420";
    case PixelFormat::Mjpeg: return "mjpeg";
    }
    return "";
}

std::string CaptureMode::name() const {
    char text[64];
    const double rate = fps();
    std::snprintf(text, sizeof text, std::abs(rate - std::round(rate)) < 0.005 ? "%ux%u@%.0f %s" : "%ux%u@%.2f %s", width,
                  height, rate, pixelFormatName(format));
    return text;
}

bool parseModeWish(const std::string& text, ModeWish& wish) {
    wish = {};
    std::string spaced;
    for (char c : text) {
        if (c == '@') spaced += ' ';
        spaced += char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    }
    std::istringstream words(spaced);
    for (std::string word; words >> word;) {
        char extra;
        if (word[0] == '@') {
            if (std::sscanf(word.c_str(), "@%lf%c", &wish.fps, &extra) != 1 || !(wish.fps > 0)) return false;
        } else if (word[0] >= '1' && word[0] <= '9') {
            if (std::sscanf(word.c_str(), "%ux%u%c", &wish.width, &wish.height, &extra) != 2 || !wish.height) return false;
        } else {
            bool known = false;
            for (int f = 0; f <= int(PixelFormat::Mjpeg); ++f) known |= word == pixelFormatName(PixelFormat(f));
            if (!known) return false;
            wish.format = word;
        }
    }
    return true;
}

const CaptureMode* chooseMode(const std::vector<CaptureMode>& modes, const ModeWish& wish, uint32_t width,
                              uint32_t height) {
    if (wish.width) {
        width = wish.width;
        height = wish.height;
    }
    const double fps = wish.fps > 0 ? wish.fps : 60;
    // The first difference decides. The rate counts more than the format, and both more than extra pixels.
    const auto cost = [&](const CaptureMode& mode) {
        const double area = double(mode.width) * mode.height, wanted = double(width) * height;
        return std::tuple(wish.width && (mode.width != width || mode.height != height),
                          !wish.format.empty() && wish.format != pixelFormatName(mode.format),
                          mode.width < width || mode.height < height,
                          std::llround(std::abs(mode.fps() - fps)), std::abs(std::log(area / wanted)),
                          int(mode.format), std::abs(mode.fps() - fps));
    };
    const auto best = std::min_element(modes.begin(), modes.end(), [&](const CaptureMode& a, const CaptureMode& b) {
        return cost(a) < cost(b);
    });
    return best == modes.end() ? nullptr : &*best;
}

PictureSize largestPicture(const std::vector<CaptureMode>& modes, const std::string& chosenMode) {
    ModeWish wish;
    parseModeWish(chosenMode, wish);
    const double fps = wish.fps > 0 ? wish.fps : 60;
    PictureSize largest;
    for (size_t i = 1; i < kPictureChoices.size(); ++i) {   // without Auto
        const PictureSize& wanted = kPictureChoices[i].size;
        const CaptureMode* const mode = chooseMode(modes, wish, wanted.width, wanted.height);
        if (!mode) return {};
        const PictureSize size{mode->width, mode->height};
        const bool fast = mode->fps() > 0.8 * fps;   // 50 fps is enough where 60 was asked for
        if (size.holds(largest) && (fast || !largest.known())) largest = size;
    }
    return largest;
}

void dropDecoded(std::vector<CaptureMode>& modes) {
    const std::vector<CaptureMode> all = modes;
    std::erase_if(modes, [&](const CaptureMode& mode) {
        const auto has = [&](PixelFormat format) {
            CaptureMode other = mode;
            other.format = format;
            return std::find(all.begin(), all.end(), other) != all.end();
        };
        return mode.format == PixelFormat::Nv12 && has(PixelFormat::Mjpeg) && has(PixelFormat::Yuyv);
    });
}

CaptureColors captureColors(const CaptureSettings& settings, const CaptureMode& mode, const CaptureColors* driver) {
    CaptureColors colors{mode.height >= 720, false};
    if (mode.format == PixelFormat::Mjpeg) colors = {false, true};
    else if (driver) colors = *driver;
    if (settings.matrix != "auto") colors.bt709 = settings.matrix == "709";
    if (settings.range != "auto") colors.full = settings.range == "full";
    return colors;
}

DeviceKind kindOf(const std::string& name, const std::string& maker, bool camera) {
    std::string lower;
    for (char c : name) lower += char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    const auto has = [&](const char* word) { return lower.find(word) != std::string::npos; };
    for (const char* word : {"webcam", "facetime", "integrated", "built-in", "virtual cam", "facecam", "streamcam", "lifecam",
                             "live streamer cam", "kiyo", "brio"}) {
        if (has(word)) return DeviceKind::Webcam;
    }
    for (const char* word : {"capture", "hdmi", "cam link"}) {
        if (has(word)) return DeviceKind::Card;
    }
    // MacroSilicon (most cheap cards), Elgato, AVerMedia, Hauppauge, Magewell, ezcap, EVGA, Genki, Epiphan.
    for (const char* card : {"534d", "345f", "0fd9", "07ca", "2040", "2935", "32ed", "3842", "298f", "2b77"}) {
        if (maker == card) return DeviceKind::Card;
    }
    return camera ? DeviceKind::Webcam : DeviceKind::Unknown;
}

std::string noCardText(const std::string& webcam) {
    if (webcam.empty()) return "no capture card found";
    return "no capture card found. " + webcam + " looks like a webcam, so it is only used if you choose it";
}

std::vector<Search> searches(const std::string& chosen, const std::string& previous) {
    if (!chosen.empty()) return {{chosen}};
    std::vector<Search> found;
    if (!previous.empty()) found.push_back({previous});
    found.push_back({"", DeviceKind::Card});
    found.push_back({"", DeviceKind::Unknown});
    return found;
}

const SoundInput* chooseSoundInput(const std::vector<SoundInput>& inputs, const std::string& container,
                                   const std::string& model) {
    for (const bool off : {false, true}) {
        for (const SoundInput& input : inputs) {
            if (input.off == off && !container.empty() && input.container == container) return &input;
        }
        const auto sameModel = [&](const SoundInput& input) {
            return input.off == off && !model.empty() && input.model == model;
        };
        // With two cards of one model, nothing tells whose sound it is.
        if (std::count_if(inputs.begin(), inputs.end(), sameModel) == 1) {
            return &*std::find_if(inputs.begin(), inputs.end(), sameModel);
        }
    }
    return nullptr;
}

#if !defined(__APPLE__) && !defined(_WIN32)
Access cameraAccess() { return Access::Unknown; }
Access microphoneAccess() { return Access::Unknown; }
#endif

#if !defined(__linux__) && !defined(__APPLE__) && !defined(_WIN32)
std::vector<CaptureDevice> listCaptureDevices() { return {}; }

CardSound findCardSound(const std::string&) { return {}; }

std::unique_ptr<CaptureSource> openCapture(const CaptureSettings&, uint32_t, uint32_t) {
    throw std::runtime_error("Capture cards are only supported on Linux, macOS and Windows");
}
#endif

} // namespace framaleon::live
