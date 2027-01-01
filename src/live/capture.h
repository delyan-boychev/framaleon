// SPDX-License-Identifier: GPL-3.0-or-later
// Capture cards: their modes, and a source that reads one. It survives a lost signal and an unplugged card.
// Implemented per system in capture_v4l2.cpp, capture_avfoundation.mm and capture_mediafoundation.cpp.
#pragma once

#include "live/picture_size.h"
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

// Webcams look much like capture cards to the system. Automatic takes a card first, then an unknown device, never a webcam.
enum class DeviceKind { Card, Unknown, Webcam };

struct CaptureDevice {
    std::string id;     // what the system calls it (Linux: /dev/video0); may change when it is plugged in again
    std::string name;   // the card's own name
    std::string model;  // for reports: macOS names some devices after their owner. Empty: the name
    std::vector<CaptureMode> modes;
    std::string soundName;   // the sound card that belongs to it, or ""
    DeviceKind kind = DeviceKind::Unknown;
};

// Every capture device with a mode Framaleon can read.
std::vector<CaptureDevice> listCaptureDevices();

// maker: its USB number, such as "534d", or "". camera: it is part of the computer, or its exposure or focus can be set.
DeviceKind kindOf(const std::string& name, const std::string& maker, bool camera);
std::string noCardText(const std::string& webcam);   // with the name of a webcam that was passed over, or ""

// What to look for, in this order: the chosen card, or the last one, then any card and any unknown device.
struct Search {
    std::string name;   // or "": any of this kind
    DeviceKind kind = DeviceKind::Card;
};
std::vector<Search> searches(const std::string& chosen, const std::string& previous);

// Whether the system lets this app use a camera or a microphone. macOS and Windows treat a capture card as both.
enum class Access { Allowed, Denied, Asking, Unknown };
Access cameraAccess();
Access microphoneAccess();

// A sound input, and what tells which device it is part of.
struct SoundInput {
    std::string name;
    std::string container;   // the same for all parts of one device, or ""
    std::string model;       // the maker's and the product's number, or ""
    bool off = false;        // turned off in the system's settings
};
// The input that belongs to a card, or null: the one in the same device, else the only one of the same model.
const SoundInput* chooseSoundInput(const std::vector<SoundInput>& inputs, const std::string& container,
                                   const std::string& model);

struct CardSound {
    std::string name;   // "" when the card has none, or the system has not found it yet
    bool off = false;
};
CardSound findCardSound(const std::string& cardId);

// Pages of the system's settings, for SDL_OpenURL.
#ifdef _WIN32
constexpr const char* kCameraPage = "ms-settings:privacy-webcam";
constexpr const char* kMicrophonePage = "ms-settings:privacy-microphone";
constexpr const char* kSoundPage = "ms-settings:sound";
#else
constexpr const char* kCameraPage = "x-apple.systempreferences:com.apple.preference.security?Privacy_Camera";
constexpr const char* kMicrophonePage = "x-apple.systempreferences:com.apple.preference.security?Privacy_Microphone";
constexpr const char* kSoundPage = "x-apple.systempreferences:com.apple.preference.sound";
#endif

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

// Windows lists an NV12 mode beside every MJPEG one, which is that picture decoded. A card may also have an NV12 mode of
// its own, and the two look the same. Leaves out those that the card has in YUYV as well, which is never worse.
void dropDecoded(std::vector<CaptureMode>& modes);

struct CaptureSettings {
    std::string device;            // a name or an id; "" the first card
    std::string mode;              // a ModeWish; "" automatic
    std::string matrix = "auto";   // auto, 709 or 601
    std::string range = "auto";    // auto, limited or full
    bool operator==(const CaptureSettings&) const = default;
};

// The largest picture that chooseMode() finds without losing frame rate. Not known without modes.
PictureSize largestPicture(const std::vector<CaptureMode>& modes, const std::string& chosenMode);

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
    std::string device, id;          // the card in use: CaptureDevice::name and id
    std::string model;               // CaptureDevice::model, or its name
    std::string mode;                // its mode's name
    PictureSize largest;             // largestPicture() of the card
    CaptureColors colors;
    int64_t skipped = 0;    // frames passed over to stay at the newest one
    int64_t missing = 0;    // frames the card counted but did not deliver
    std::string problem;    // why the card cannot be used, or ""
    std::string tried;      // the device named in the problem, or "": reports leave names out
    std::string page;       // the page of the system's settings that helps, or ""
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
