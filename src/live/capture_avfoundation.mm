// SPDX-License-Identifier: GPL-3.0-or-later
// Capture on macOS: AVFoundation. macOS decodes MJPEG itself and hands every format over as NV12.
#include "live/card_source.h"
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
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <optional>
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
    // The id ends with four digits each for maker and product: 0x200000345f2130.
    device.kind = kindOf(device.name, device.id.size() > 10 ? device.id.substr(device.id.size() - 8, 4) : std::string(), false);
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

Access access(AVMediaType kind) {
    switch ([AVCaptureDevice authorizationStatusForMediaType:kind]) {
    case AVAuthorizationStatusAuthorized: return Access::Allowed;
    case AVAuthorizationStatusNotDetermined: return Access::Asking;
    default: return Access::Denied;
    }
}

class AvSource : public CardSource {
public:
    AvSource(const CaptureSettings& settings, uint32_t width, uint32_t height)
        : CardSource(settings, width, height), converter_(width, height, 3) {}
    ~AvSource() override {
        @autoreleasepool {
            closeCard();
        }
    }

    bool read(Frame& frame, FrameStamp& stamp) override {
        while (!stopping_) {
            @autoreleasepool {
                if (!ready()) continue;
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
                if (good) stamp = stampOf(sample, now);
                if (sample) CFRelease(sample);
                if (good) return true;
                if (!device_.connected) lose("unplugged");
                else if (!failure.empty()) lose(failure);
                else noFrame(now);
            }
        }
        return false;
    }

private:
    // The stated colours count for MJPEG too: macOS has already converted it.
    CaptureColors colorsOf(const CaptureMode& mode) const override {
        CaptureMode raw = mode;
        if (raw.format == PixelFormat::Mjpeg) raw.format = PixelFormat::Nv12;
        return CardSource::colorsOf(raw);
    }

    // MJPEG's range is macOS's work, see startDevice().
    bool mustReopen(const CaptureSettings& next) const override {
        return CardSource::mustReopen(next) || (mode_.format == PixelFormat::Mjpeg && next.range != settings_.range);
    }

    bool isOpen() const override { return session_ != nil; }

    void closeCard() override {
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
        std::lock_guard lock(mutex_);
        if (newest_) CFRelease(newest_);
        newest_ = nullptr;
        failure_.clear();
    }

    bool openCard(Attempt& search) override {
        // One question at a time, and the sound's before the card opens: the sound starts with the picture.
        const AVAuthorizationStatus camera = permission(AVMediaTypeVideo);
        if (camera == AVAuthorizationStatusNotDetermined ||
            (camera == AVAuthorizationStatusAuthorized && permission(AVMediaTypeAudio) == AVAuthorizationStatusNotDetermined)) {
            search.denied("macOS asks whether the camera and the microphone may be used. The capture card counts as both");
            return false;
        }
        if (camera != AVAuthorizationStatusAuthorized) {
            search.denied("no permission to use the capture card (allow it in System Settings > Privacy & Security > Camera, "
                          "then start again)", kCameraPage);
            return false;
        }
        NSArray<AVCaptureDevice*>* const cards = findCards();
        for (const auto& step : search.steps) {
            for (AVCaptureDevice* card in cards) {
                const CaptureDevice device = describe(card);
                if (device.modes.empty() || !search.wants(step, device)) continue;
                const std::string failure = startDevice(card, device, search.settings);
                if (failure.empty()) return true;
                search.failed(device, failure);
            }
        }
        return false;
    }

    // Returns what went wrong, or "".
    std::string startDevice(AVCaptureDevice* card, const CaptureDevice& device, const CaptureSettings& settings) {
        const CaptureMode mode = modeFor(device, settings);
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

        useMode(mode, driverColors(format, mode));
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
            closeCard();
            return problem;
        }

        opened(device);
        return {};
    }

    // Only what macOS states outright.
    static std::optional<CaptureColors> driverColors(AVCaptureDeviceFormat* format, const CaptureMode& mode) {
        const auto matrix = (__bridge NSString*)CMFormatDescriptionGetExtension(
            format.formatDescription, kCMFormatDescriptionExtension_YCbCrMatrix);
        if (!matrix && !isFullRange(format)) return {};
        CaptureColors colors{mode.height >= 720, isFullRange(format)};
        if (matrix) colors.bt709 = [matrix isEqualToString:(__bridge NSString*)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2];
        return colors;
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

    FrameStamp stampOf(CMSampleBufferRef sample, double now) {
        // When the frame began to arrive, on a clock that stops while the Mac sleeps. macOS does not count the frames.
        const CMTime taken = CMSyncConvertTime(CMSampleBufferGetPresentationTimeStamp(sample), session_.synchronizationClock,
                                               CMClockGetHostTimeClock());
        return gotFrame(CMTimeGetSeconds(taken) + awakeClockOffset(), now, now);
    }

    bool convert(CMSampleBufferRef sample, Frame& frame) {
        const CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
        if (!pixels || CVPixelBufferGetPlaneCount(pixels) != 2 ||
            CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            return false;
        }
        av_frame_unref(picture_.get());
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

    // mutex_ guards these two.
    CMSampleBufferRef newest_ = nullptr;
    std::string failure_;   // why macOS stopped the session
    // The rest belongs to the reading thread.
    const dispatch_queue_t queue_ = dispatch_queue_create(
        "framaleon.capture", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    AVCaptureDevice* device_ = nil;
    AVCaptureSession* session_ = nil;
    AVCaptureVideoDataOutput* output_ = nil;
    FramaleonFrames* frames_ = nil;
    id observer_ = nil;
    FrameConverter converter_;
    const MediaPtr<AVFrame> picture_ = newFrame();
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

CardSound findCardSound(const std::string& cardId) {
    @autoreleasepool {
        AVCaptureDevice* const card = [AVCaptureDevice deviceWithUniqueID:[NSString stringWithUTF8String:cardId.c_str()]];
        return {card ? soundNameOf(card) : std::string()};
    }
}

Access cameraAccess() { return access(AVMediaTypeVideo); }
Access microphoneAccess() { return access(AVMediaTypeAudio); }

std::unique_ptr<CaptureSource> openCapture(const CaptureSettings& settings, uint32_t width, uint32_t height) {
    return std::make_unique<AvSource>(settings, width, height);
}

} // namespace framaleon::live
