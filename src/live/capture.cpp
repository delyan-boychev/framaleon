// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/capture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <stdexcept>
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

CaptureColors captureColors(const CaptureSettings& settings, const CaptureMode& mode, const CaptureColors* driver) {
    CaptureColors colors{mode.height >= 720, false};
    if (mode.format == PixelFormat::Mjpeg) colors = {false, true};
    else if (driver) colors = *driver;
    if (settings.matrix != "auto") colors.bt709 = settings.matrix == "709";
    if (settings.range != "auto") colors.full = settings.range == "full";
    return colors;
}

#if !defined(__linux__) && !defined(__APPLE__) && !defined(_WIN32)
std::vector<CaptureDevice> listCaptureDevices() { return {}; }

std::unique_ptr<CaptureSource> openCapture(const CaptureSettings&, uint32_t, uint32_t) {
    throw std::runtime_error("Capture cards are only supported on Linux, macOS and Windows");
}
#endif

} // namespace framaleon::live
