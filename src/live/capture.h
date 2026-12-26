// SPDX-License-Identifier: GPL-3.0-or-later
// Capture cards: their modes, and a source that reads one. It survives a lost signal and an unplugged card.
// Implemented per system in capture_v4l2.cpp, capture_avfoundation.mm and capture_mediafoundation.cpp.
#pragma once

#include "live/video_source.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace framaleon::live {

// In order of preference.
enum class PixelFormat { Nv12, Yuyv, Uyvy, Yuv420, Mjpeg };
const char* pixelFormatName(PixelFormat format);   // "nv12", "yuyv", ...

struct CaptureMode {
    uint32_t width = 0, height = 0;
    int fpsNumerator = 60, fpsDenominator = 1;
    PixelFormat format = PixelFormat::Nv12;
    double fps() const { return double(fpsNumerator) / fpsDenominator; }
    std::string name() const;   // "1920x1080@60 nv12"
    bool operator==(const CaptureMode&) const = default;
};

struct CaptureDevice {
    std::string id;     // what the system calls it (Linux: /dev/video0); may change when it is plugged in again
    std::string name;   // the card's own name
    std::string model;  // for reports: macOS names some devices after their owner. Empty: the name
    std::vector<CaptureMode> modes;
    std::string soundName;   // the sound card that belongs to it, or ""
};

// Every capture device with a mode Framaleon can read.
std::vector<CaptureDevice> listCaptureDevices();

// What the user asked for: any of a size, a rate and a format, such as "1920x1080@120 mjpeg", "@50" or "nv12".
struct ModeWish {
    uint32_t width = 0, height = 0;
    double fps = 0;
    std::string format;
};
bool parseModeWish(const std::string& text, ModeWish& wish);

// Picks a mode: what was asked for, else the processing size at up to 60 fps, uncompressed where the card can.
// Returns null when `modes` is empty.
const CaptureMode* chooseMode(const std::vector<CaptureMode>& modes, const ModeWish& wish, uint32_t width,
                              uint32_t height);

struct CaptureSettings {
    std::string device;            // a name or an id; "" the first card
    std::string mode;              // a ModeWish; "" automatic
    std::string matrix = "auto";   // auto, 709 or 601
    std::string range = "auto";    // auto, limited or full
    bool operator==(const CaptureSettings&) const = default;
};

// How a card's colours are coded. Raw video rarely says, so auto takes what the driver states, else BT.709 limited from
// 720 lines up. MJPEG is BT.601 full by its standard.
struct CaptureColors {
    bool bt709 = true, full = false;
    bool operator==(const CaptureColors&) const = default;
};
CaptureColors captureColors(const CaptureSettings& settings, const CaptureMode& mode, const CaptureColors* driver);

enum class CaptureState {
    Waiting,    // opened, no frame yet
    Running,
    NoFrames,   // no signal
    Lost,       // unplugged, or not found
    Denied,     // no permission to use it
};

struct CaptureStatus {
    CaptureState state = CaptureState::Waiting;
    std::string device, soundName;   // the card in use, by name
    std::string model;               // CaptureDevice::model, or its name
    std::string mode;                // its mode's name
    CaptureColors colors;
    int64_t skipped = 0;    // frames passed over to stay at the newest one
    int64_t missing = 0;    // frames the card counted but did not deliver
    std::string problem;    // why the card cannot be used, or ""
};

class CaptureSource : public VideoSource {
public:
    virtual CaptureStatus status() const = 0;
    // Reopens the card when the device or mode changed.
    virtual void configure(const CaptureSettings& settings) = 0;
};

// Throws std::runtime_error on systems without capture support.
std::unique_ptr<CaptureSource> openCapture(const CaptureSettings& settings, uint32_t width, uint32_t height);

} // namespace framaleon::live
