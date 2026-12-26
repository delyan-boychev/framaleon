// SPDX-License-Identifier: GPL-3.0-or-later
// Capture on macOS: AVFoundation. macOS decodes MJPEG itself and hands every format over as NV12.
#include "live/capture.h"
#include "live/frame_converter.h"
#include "live/host_clock.h"

#define AVMediaType FFmpegMediaType   // both libraries have one
extern "C" {
#include <libavutil/frame.h>
}
#undef AVMediaType

#import <AVFoundation/AVFoundation.h>
#include <CoreAudio/CoreAudio.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

// Hands on each frame, or null for one that macOS dropped.
@interface FramaleonFrames : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(copy) void (^taken)(CMSampleBufferRef);
@end

@implementation FramaleonFrames
- (void)captureOutput:(AVCaptureOutput*)__unused output
    didOutputSampleBuffer:(CMSampleBufferRef)sample
           fromConnection:(AVCaptureConnection*)__unused connection {
    self.taken(sample);
}
- (void)captureOutput:(AVCaptureOutput*)__unused output
    didDropSampleBuffer:(CMSampleBufferRef)__unused sample
         fromConnection:(AVCaptureConnection*)__unused connection {
    self.taken(nullptr);
}
@end

namespace framaleon::live {

namespace {

// The same times as on Linux (capture_v4l2.cpp).
constexpr double kNoFramesPeriods = 5;   // this many frame times without one count as no signal
constexpr double kFirstFrameSec = 3;     // cards need a moment to start
constexpr double kReopenSec = 3;         // reopen the card this often while there is no signal
constexpr double kRestartSec = 0.25;     // after a longer pause the clock starts afresh
constexpr double kSearchSec = 0.5;       // how often to look for a missing card

std::string text(NSString* string) { return string ? string.UTF8String : ""; }

std::optional<PixelFormat> formatOf(AVCaptureDeviceFormat* format) {
    // macOS offers a card's MJPEG as NV12 and notes what it was.
    const auto packed = (__bridge NSNumber*)CMFormatDescriptionGetExtension(
        format.formatDescription, CFSTR("com.apple.cmio.format_extension.decompressed_from_format_type"));
    const FourCharCode type = CMFormatDescriptionGetMediaSubType(format.formatDescription);
    switch (packed ? packed.unsignedIntValue : type) {
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange: return PixelFormat::Nv12;
    case kCVPixelFormatType_422YpCbCr8_yuvs: return PixelFormat::Yuyv;
    case kCVPixelFormatType_422YpCbCr8: return PixelFormat::Uyvy;
    case kCMVideoCodecType_JPEG:
    case kCMVideoCodecType_JPEG_OpenDML: return PixelFormat::Mjpeg;
    default: return std::nullopt;
    }
}

bool isFullRange(AVCaptureDeviceFormat* format) {
    return CMFormatDescriptionGetMediaSubType(format.formatDescription) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

// The rates of one format, each with its frame time.
std::vector<std::pair<CaptureMode, CMTime>> modesOf(AVCaptureDeviceFormat* format) {
    std::vector<std::pair<CaptureMode, CMTime>> modes;
    const auto pixels = formatOf(format);
    if (!pixels) return modes;
    const CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
    const auto add = [&](int numerator, int denominator, CMTime time) {
        modes.push_back({{uint32_t(size.width), uint32_t(size.height), numerator, denominator, *pixels}, time});
    };
    for (AVFrameRateRange* range in format.videoSupportedFrameRateRanges) {
        const double fastest = range.maxFrameRate;
        if (fastest - range.minFrameRate > 0.01) {
            for (const auto& [numerator, denominator] : {std::pair{30, 1}, {50, 1}, {60000, 1001}, {60, 1}, {120, 1}}) {
                const double rate = double(numerator) / denominator;
                if (rate >= range.minFrameRate && rate <= fastest) add(numerator, denominator, CMTimeMake(denominator, numerator));
            }
            continue;
        }
        // macOS gives 60.00024 for 60, and 59.94 is 60000/1001.
        const int whole = int(std::lround(fastest)), ntsc = int(std::lround(fastest * 1.001));
        if (std::abs(fastest - whole) < 0.005) add(whole, 1, range.minFrameDuration);
        else if (std::abs(fastest * 1.001 - ntsc) < 0.005) add(ntsc * 1000, 1001, range.minFrameDuration);
        else add(int(std::lround(fastest * 1000)), 1000, range.minFrameDuration);
    }
    return modes;
}

// USB and other external devices. The iPhone counts as one too, but it is nobody's capture card.
NSArray<AVCaptureDevice*>* findCards() {
    AVCaptureDeviceDiscoverySession* found =
        [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:@[ AVCaptureDeviceTypeExternal ]
                                                               mediaType:AVMediaTypeVideo
                                                                position:AVCaptureDevicePositionUnspecified];
    NSMutableArray<AVCaptureDevice*>* cards = [NSMutableArray array];
    for (AVCaptureDevice* device in found.devices) {
        if (!device.continuityCamera) [cards addObject:device];
    }
    return cards;
}

NSString* soundText(AudioObjectID device, AudioObjectPropertySelector what) {
    const AudioObjectPropertyAddress address{what, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CFStringRef value = nullptr;
    UInt32 bytes = sizeof value;
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &bytes, &value) != noErr) return nil;
    return CFBridgingRelease(value);
}

// The name of the sound input in the same device.
std::string soundNameOf(AVCaptureDevice* card) {
    for (AVCaptureDevice* linked in card.linkedDevices) {
        if ([linked hasMediaType:AVMediaTypeAudio]) return text(linked.localizedName);
    }
    // USB cards are not linked. Their sound's id is "AppleUSBAudioEngine:maker:product:serial or place:number".
    AudioObjectPropertyAddress address{kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
                                       kAudioObjectPropertyElementMain};
    UInt32 bytes = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, nullptr, &bytes) != noErr) return {};
    std::vector<AudioObjectID> devices(bytes / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &bytes, devices.data()) != noErr) return {};
    devices.resize(bytes / sizeof(AudioObjectID));
    // The picture's id is the place, then four digits each for maker and product: 0x200000345f2130.
    const std::string id = text(card.uniqueID);
    NSString* const place = id.size() > 10 ? [NSString stringWithFormat:@":%s:", id.substr(2, id.size() - 10).c_str()] : @"::";
    NSString* const product = [NSString stringWithFormat:@":%@:", card.localizedName];
    std::string name;
    for (const AudioObjectID device : devices) {
        address = {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain};
        if (AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &bytes) != noErr || !bytes) continue;
        NSString* const sound = soundText(device, kAudioDevicePropertyDeviceUID);
        if (![sound hasPrefix:@"AppleUSBAudioEngine:"] || ![sound containsString:product]) continue;
        const bool samePlace = [sound rangeOfString:place options:NSCaseInsensitiveSearch].location != NSNotFound;
        if (name.empty() || samePlace) name = text(soundText(device, kAudioObjectPropertyName));
        if (samePlace) break;
    }
    return name;
}

CaptureDevice describe(AVCaptureDevice* card) {
    CaptureDevice device;
    device.id = text(card.uniqueID);
    device.name = text(card.localizedName);
    device.model = text(card.modelID);
    for (AVCaptureDeviceFormat* format in card.formats) {
        for (const auto& [mode, time] : modesOf(format)) {
            if (std::find(device.modes.begin(), device.modes.end(), mode) == device.modes.end()) device.modes.push_back(mode);
        }
    }
    return device;
}

// Whether macOS lets us use the camera or the microphone. Asks the user once.
AVAuthorizationStatus permission(AVMediaType kind) {
    const AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:kind];
    if (status == AVAuthorizationStatusNotDetermined) {
        [AVCaptureDevice requestAccessForMediaType:kind completionHandler:^(BOOL) {}];
    }
    return status;
}

class AvSource : public CaptureSource {
public:
    AvSource(const CaptureSettings& settings, uint32_t width, uint32_t height)
        : width_(width), height_(height), settings_(settings), converter_(width, height, 3) {
        picture_ = av_frame_alloc();
        if (!picture_) throw std::bad_alloc();
    }
    ~AvSource() override {
        @autoreleasepool {
            closeDevice();
        }
        av_frame_free(&picture_);
    }

    bool read(Frame& frame, FrameStamp& stamp) override {
        while (!stopping_) {
            @autoreleasepool {
                if (reopen_.exchange(false)) closeDevice();
                if (!session_ && (hostSeconds() < retryAt_ || !openAny())) {
                    std::unique_lock lock(mutex_);
                    changed_.wait_for(lock, std::chrono::duration<double>(kSearchSec), [&] { return stopping_ || reopen_; });
                    continue;
                }
                CMSampleBufferRef sample = nullptr;
                std::string failure;
                {
                    std::unique_lock lock(mutex_);
                    changed_.wait_for(lock, std::chrono::milliseconds(50),
                                      [&] { return stopping_ || reopen_ || newest_ || !failure_.empty(); });
                    sample = std::exchange(newest_, nullptr);
                    failure = std::exchange(failure_, {});
                }
                const double now = hostSeconds();
                const bool good = sample && convert(sample, frame);
                if (good) stampFrame(sample, now, stamp);
                if (sample) CFRelease(sample);
                if (good) {
                    lastFrame_ = now;
                    setState(CaptureState::Running);
                    return true;
                }
                if (!device_.connected) lose("unplugged");
                else if (!failure.empty()) lose(failure);
                else checkSignal(now);
            }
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
        // MJPEG's range is macOS's work, see startDevice().
        const bool decodes = mode_.format == PixelFormat::Mjpeg && settings.range != settings_.range;
        if (settings.device != settings_.device || settings.mode != settings_.mode || decodes) reopen_ = true;
        settings_ = settings;
        status_.colors = colorsOf(mode_);
        changed_.notify_all();
    }

private:
    // Called with mutex_ held. The stated colours count for MJPEG too: macOS has already converted it.
    CaptureColors colorsOf(CaptureMode mode) const {
        if (mode.format == PixelFormat::Mjpeg) mode.format = PixelFormat::Nv12;
        return captureColors(settings_, mode, driverColors_ ? &*driverColors_ : nullptr);
    }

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
        if (!session_) return;
        [NSNotificationCenter.defaultCenter removeObserver:observer_];
        [output_ setSampleBufferDelegate:nil queue:nil];
        [session_ stopRunning];
        dispatch_sync(queue_, ^{});   // the last frame may still be on its way
        [device_ unlockForConfiguration];
        session_ = nil;
        output_ = nil;
        frames_ = nil;
        observer_ = nil;
        device_ = nil;
        restart_ = true;
        std::lock_guard lock(mutex_);
        if (newest_) CFRelease(newest_);
        newest_ = nullptr;
        failure_.clear();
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
        // One question at a time, and the sound's before the card opens: the sound starts with the picture.
        const AVAuthorizationStatus camera = permission(AVMediaTypeVideo);
        if (camera == AVAuthorizationStatusNotDetermined ||
            (camera == AVAuthorizationStatusAuthorized && permission(AVMediaTypeAudio) == AVAuthorizationStatusNotDetermined)) {
            return report(CaptureState::Denied, "macOS asks whether the camera and the microphone may be used. "
                                                "The capture card counts as both");
        }
        if (camera != AVAuthorizationStatusAuthorized) {
            return report(CaptureState::Denied, "no permission to use the capture card (allow it in System Settings > "
                                                "Privacy & Security > Camera, then start again)");
        }
        std::string problem = settings.device.empty() ? "no capture card found" : settings.device + " not found";
        NSArray<AVCaptureDevice*>* const cards = findCards();
        for (const std::string& name : {settings.device.empty() ? previous : settings.device, std::string()}) {
            if (name.empty() && !settings.device.empty()) break;
            for (AVCaptureDevice* card in cards) {
                CaptureDevice device = describe(card);
                if (device.modes.empty() || !(name.empty() || name == device.name || name == device.id)) continue;
                device.soundName = soundNameOf(card);
                const std::string failure = startDevice(card, device, settings);
                if (failure.empty()) return true;
                problem = device.name + ": " + failure;
            }
        }
        return report(CaptureState::Lost, problem);
    }

    bool report(CaptureState state, const std::string& problem) {
        std::lock_guard lock(mutex_);
        if (status_.problem != problem) std::fprintf(stderr, "Framaleon live: %s\n", problem.c_str());
        status_.state = state;
        status_.problem = problem;
        return false;
    }

    // Returns what went wrong, or "".
    std::string startDevice(AVCaptureDevice* card, const CaptureDevice& device, const CaptureSettings& settings) {
        ModeWish wish;
        parseModeWish(settings.mode, wish);
        const CaptureMode mode = *chooseMode(device.modes, wish, width_, height_);
        AVCaptureDeviceFormat* format = nil;
        CMTime period = kCMTimeInvalid;
        for (AVCaptureDeviceFormat* candidate in card.formats) {
            for (const auto& [offered, time] : modesOf(candidate)) {
                if (format || !(offered == mode)) continue;
                format = candidate;
                period = time;
            }
        }
        NSError* error = nil;
        AVCaptureDeviceInput* const input = [AVCaptureDeviceInput deviceInputWithDevice:card error:&error];
        if (!input) return text(error.localizedDescription);
        // Held while the card runs, or macOS and other programs may change the format.
        if (![card lockForConfiguration:&error]) return "in use by another program";

        {
            std::lock_guard lock(mutex_);
            mode_ = mode;
            readDriverColors(format);
            status_.colors = colorsOf(mode);
        }
        // MJPEG comes squeezed from full to limited range. When it was limited already, full range leaves it alone.
        const bool jpeg = mode.format == PixelFormat::Mjpeg;
        const bool untouched = isFullRange(format) || (jpeg && settings.range == "limited");
        session_ = [AVCaptureSession new];
        output_ = [AVCaptureVideoDataOutput new];
        output_.videoSettings = @{
            (id)kCVPixelBufferPixelFormatTypeKey : @(untouched ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                                               : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
        };
        frames_ = [FramaleonFrames new];
        frames_.taken = ^(CMSampleBufferRef sample) { take(sample); };
        [output_ setSampleBufferDelegate:frames_ queue:queue_];
        observer_ = [NSNotificationCenter.defaultCenter
            addObserverForName:AVCaptureSessionRuntimeErrorNotification
                        object:session_
                         queue:nil
                    usingBlock:^(NSNotification* note) {
                        NSError* const cause = note.userInfo[AVCaptureSessionErrorKey];
                        std::lock_guard lock(mutex_);
                        failure_ = cause ? text(cause.localizedDescription) : "stopped by macOS";
                        changed_.notify_all();
                    }];
        device_ = card;
        std::string problem;
        @try {
            [session_ beginConfiguration];
            const bool fits = [session_ canAddInput:input] && [session_ canAddOutput:output_];
            if (fits) {
                [session_ addInput:input];
                [session_ addOutput:output_];
            }
            [session_ commitConfiguration];
            if (fits) {
                card.activeFormat = format;
                card.activeVideoMinFrameDuration = period;
                card.activeVideoMaxFrameDuration = period;
                [session_ startRunning];
            }
            if (!session_.running) problem = "could not be started";
        } @catch (NSException* exception) {
            problem = text(exception.reason);
        }
        if (!problem.empty()) {
            closeDevice();
            return problem;
        }

        opened_ = hostSeconds();
        std::lock_guard lock(mutex_);
        status_.device = device.name;
        status_.model = device.model.empty() ? device.name : device.model;
        status_.soundName = device.soundName;
        status_.mode = mode.name();
        if (status_.state != CaptureState::NoFrames) status_.state = CaptureState::Waiting;
        status_.problem.clear();
        std::fprintf(stderr, "Framaleon live: %s (%s): %s, BT.%s %s range\n", device.name.c_str(), device.id.c_str(),
                     status_.mode.c_str(), status_.colors.bt709 ? "709" : "601",
                     status_.colors.full ? "full" : "limited");
        return {};
    }

    // Called with mutex_ held. Takes only what macOS states outright.
    void readDriverColors(AVCaptureDeviceFormat* format) {
        driverColors_.reset();
        const auto matrix = (__bridge NSString*)CMFormatDescriptionGetExtension(
            format.formatDescription, kCMFormatDescriptionExtension_YCbCrMatrix);
        if (!matrix && !isFullRange(format)) return;
        CaptureColors colors{mode_.height >= 720, isFullRange(format)};
        if (matrix) colors.bt709 = [matrix isEqualToString:(__bridge NSString*)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2];
        driverColors_ = colors;
    }

    // On the camera's queue: keeps only the newest frame.
    void take(CMSampleBufferRef sample) {
        std::lock_guard lock(mutex_);
        if (!sample || newest_) ++status_.skipped;
        if (!sample) return;
        if (newest_) CFRelease(newest_);
        newest_ = (CMSampleBufferRef)CFRetain(sample);
        changed_.notify_all();
    }

    void stampFrame(CMSampleBufferRef sample, double now, FrameStamp& stamp) {
        // When the frame began to arrive, on a clock that stops while the Mac sleeps.
        const CMTime taken = CMSyncConvertTime(CMSampleBufferGetPresentationTimeStamp(sample), session_.synchronizationClock,
                                               CMClockGetHostTimeClock());
        double time = CMTimeGetSeconds(taken) + awakeClockOffset();
        if (!(time <= now && time > lastTime_ && now - time <= 0.5)) time = now;
        if (now - lastFrame_ > kRestartSec) restart_ = true;
        // macOS does not count the frames, so go by the time.
        const int64_t step = restart_ ? 1 : std::max<int64_t>(1, std::llround((time - lastTime_) * fps()));
        sequence_ += step;
        if (step > 1) {
            std::lock_guard lock(mutex_);
            status_.missing += step - 1;
        }
        lastTime_ = time;
        stamp = {sequence_, time, restart_};
        restart_ = false;
    }

    bool convert(CMSampleBufferRef sample, Frame& frame) {
        const CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
        if (!pixels || CVPixelBufferGetPlaneCount(pixels) != 2 ||
            CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            return false;
        }
        av_frame_unref(picture_);
        picture_->format = AV_PIX_FMT_NV12;
        picture_->width = int(CVPixelBufferGetWidth(pixels));
        picture_->height = int(CVPixelBufferGetHeight(pixels));
        for (size_t plane = 0; plane < 2; ++plane) {
            picture_->data[plane] = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixels, plane));
            picture_->linesize[plane] = int(CVPixelBufferGetBytesPerRowOfPlane(pixels, plane));
        }
        CaptureColors colors;
        {
            std::lock_guard lock(mutex_);
            colors = status_.colors;
            if (mode_.format == PixelFormat::Mjpeg) colors.full = false;   // see startDevice()
        }
        picture_->colorspace = colors.bt709 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
        picture_->color_range = colors.full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        converter_.convert(*picture_, frame);
        CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
        return true;
    }

    const uint32_t width_, height_;
    mutable std::mutex mutex_;   // guards everything down to failure_, and mode_ outside the reading thread
    std::condition_variable changed_;
    CaptureSettings settings_;
    CaptureStatus status_;
    CaptureMode mode_;
    std::optional<CaptureColors> driverColors_;
    CMSampleBufferRef newest_ = nullptr;
    std::string failure_;   // why macOS stopped the session
    std::atomic<bool> stopping_{false}, reopen_{false};
    // The rest belongs to the reading thread.
    const dispatch_queue_t queue_ = dispatch_queue_create(
        "framaleon.capture", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    AVCaptureDevice* device_ = nil;
    AVCaptureSession* session_ = nil;
    AVCaptureVideoDataOutput* output_ = nil;
    FramaleonFrames* frames_ = nil;
    id observer_ = nil;
    int64_t sequence_ = -1;
    bool restart_ = true;
    double opened_ = 0, lastFrame_ = 0, lastTime_ = 0, retryAt_ = 0;
    FrameConverter converter_;
    AVFrame* picture_ = nullptr;
};

} // namespace

std::vector<CaptureDevice> listCaptureDevices() {
    std::vector<CaptureDevice> devices;
    @autoreleasepool {
        for (AVCaptureDevice* card in findCards()) {
            CaptureDevice device = describe(card);
            if (device.modes.empty()) continue;
            device.soundName = soundNameOf(card);
            devices.push_back(std::move(device));
        }
    }
    return devices;
}

std::unique_ptr<CaptureSource> openCapture(const CaptureSettings& settings, uint32_t width, uint32_t height) {
    return std::make_unique<AvSource>(settings, width, height);
}

} // namespace framaleon::live
