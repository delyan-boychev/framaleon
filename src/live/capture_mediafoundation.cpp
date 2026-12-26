// SPDX-License-Identifier: GPL-3.0-or-later
// Capture on Windows: a Media Foundation source reader, which calls back with each frame.
#include "live/capture.h"
#include "live/captured_picture.h"
#include "live/frame_converter.h"
#include "live/host_clock.h"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <initguid.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace framaleon::live {

namespace {

using Microsoft::WRL::ComPtr;

// The same times as on Linux (capture_v4l2.cpp).
constexpr double kNoFramesPeriods = 5;   // this many frame times without one count as no signal
constexpr double kFirstFrameSec = 3;     // cards need a moment to start
constexpr double kReopenSec = 3;         // reopen the card this often while there is no signal
constexpr double kRestartSec = 0.25;     // after a longer pause the clock starts afresh
constexpr double kSearchSec = 0.5;       // how often to look for a missing card
constexpr DWORD kVideo = DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

std::string utf8(const wchar_t* text) {
    const int bytes = text ? WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr) : 0;
    if (bytes <= 1) return {};
    std::string out(size_t(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
    out.pop_back();
    return out;
}

// Starts Media Foundation at the first call. Windows N comes without it, so it is loaded only when needed.
bool mediaFoundation() {
    static const bool ready = [] {
        if (!LoadLibraryW(L"mfplat.dll") || !LoadLibraryW(L"mf.dll") || !LoadLibraryW(L"mfreadwrite.dll")) return false;
        CO_MTA_USAGE_COOKIE cookie;   // so that no thread has to start COM itself
        return SUCCEEDED(CoIncrementMTAUsage(&cookie)) && SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    }();
    return ready;
}

std::string problemText(HRESULT result) {
    switch (result) {
    case MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED: return "unplugged";
    case MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED:
    case MF_E_VIDEO_DEVICE_LOCKED:
    case MF_E_HW_MFT_FAILED_START_STREAMING:
    case HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION):
    case HRESULT_FROM_WIN32(ERROR_BUSY): return "in use by another program";
    default: break;
    }
    char text[32];
    std::snprintf(text, sizeof text, "error 0x%08lX", (unsigned long)result);
    return text;
}

std::optional<PixelFormat> formatOf(const GUID& type) {
    if (type == MFVideoFormat_NV12) return PixelFormat::Nv12;
    if (type == MFVideoFormat_YUY2) return PixelFormat::Yuyv;
    if (type == MFVideoFormat_UYVY) return PixelFormat::Uyvy;
    if (type == MFVideoFormat_I420 || type == MFVideoFormat_IYUV) return PixelFormat::Yuv420;
    if (type == MFVideoFormat_MJPG) return PixelFormat::Mjpeg;
    return std::nullopt;
}

std::optional<CaptureMode> modeOf(IMFMediaType* type) {
    GUID kind{};
    CaptureMode mode;
    UINT32 numerator = 0, denominator = 0;
    if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &kind)) ||
        FAILED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &mode.width, &mode.height)) ||
        FAILED(MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &numerator, &denominator))) {
        return std::nullopt;
    }
    const UINT32 lines = MFGetAttributeUINT32(type, MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    const bool interlaced = lines != MFVideoInterlace_Unknown && lines != MFVideoInterlace_Progressive &&
                            lines != MFVideoInterlace_MixedInterlaceOrProgressive;
    const auto format = formatOf(kind);
    if (!format || interlaced || !mode.width || !mode.height || !numerator || !denominator) return std::nullopt;
    mode.format = *format;
    mode.fpsNumerator = int(numerator);
    mode.fpsDenominator = int(denominator);
    return mode;
}

std::string textOf(IMFActivate* card, const GUID& key) {
    wchar_t* text = nullptr;
    UINT32 length = 0;
    if (FAILED(card->GetAllocatedString(key, &text, &length))) return {};
    const std::string out = utf8(text);
    CoTaskMemFree(text);
    return out;
}

// The device a picture or sound interface belongs to. Everything built into a laptop shares one that says nothing.
bool usable(const GUID& container) {
    static constexpr GUID kBuiltIn = {0, 0, 0, {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}};
    return container != GUID{} && container != kBuiltIn;
}

GUID containerOf(IMFActivate* card) {
    GUID container{};
    wchar_t* link = nullptr;
    UINT32 length = 0;
    if (FAILED(card->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &length))) return {};
    wchar_t instance[MAX_DEVICE_ID_LEN] = {};
    ULONG bytes = sizeof instance;
    DEVPROPTYPE type = 0;
    DEVINST node = 0;
    if (CM_Get_Device_Interface_PropertyW(link, &DEVPKEY_Device_InstanceId, &type, reinterpret_cast<BYTE*>(instance), &bytes,
                                          0) == CR_SUCCESS &&
        CM_Locate_DevNodeW(&node, instance, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
        bytes = sizeof container;
        if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_ContainerId, &type, reinterpret_cast<BYTE*>(&container), &bytes,
                                     0) != CR_SUCCESS) {
            container = {};
        }
    }
    CoTaskMemFree(link);
    return container;
}

// The name of the sound input in the same device.
std::string soundNameOf(IMFActivate* card) {
    const GUID wanted = containerOf(card);
    ComPtr<IMMDeviceEnumerator> all;
    ComPtr<IMMDeviceCollection> inputs;
    UINT count = 0;
    if (!usable(wanted) ||
        FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&all))) ||
        FAILED(all->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &inputs)) || FAILED(inputs->GetCount(&count))) {
        return {};
    }
    std::string name;
    for (UINT i = 0; i < count && name.empty(); ++i) {
        ComPtr<IMMDevice> input;
        ComPtr<IPropertyStore> properties;
        if (FAILED(inputs->Item(i, &input)) || FAILED(input->OpenPropertyStore(STGM_READ, &properties))) continue;
        PROPVARIANT container, text;
        PropVariantInit(&container);
        PropVariantInit(&text);
        properties->GetValue(PKEY_Device_ContainerId, &container);
        properties->GetValue(PKEY_Device_FriendlyName, &text);
        if (container.vt == VT_CLSID && *container.puuid == wanted && text.vt == VT_LPWSTR) name = utf8(text.pwszVal);
        PropVariantClear(&container);
        PropVariantClear(&text);
    }
    return name;
}

using Taken = std::function<void(HRESULT, LONGLONG, IMFSample*)>;

// Hands on each frame and asks for the next one, until close().
class Frames : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                  IMFSourceReaderCallback> {
public:
    explicit Frames(Taken taken) : taken_(std::move(taken)) {}

    HRESULT start(IMFSourceReader* reader) {
        std::lock_guard lock(mutex_);
        reader_ = reader;
        return reader->ReadSample(kVideo, 0, nullptr, nullptr, nullptr, nullptr);
    }

    // No frame is handed on after this returns.
    void close() {
        std::lock_guard lock(mutex_);
        reader_ = nullptr;
    }

    STDMETHODIMP OnReadSample(HRESULT result, DWORD, DWORD flags, LONGLONG time, IMFSample* sample) override {
        std::lock_guard lock(mutex_);
        if (!reader_) return S_OK;
        if (SUCCEEDED(result) && flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) result = E_FAIL;
        if (SUCCEEDED(result)) result = reader_->ReadSample(kVideo, 0, nullptr, nullptr, nullptr, nullptr);
        if (sample || FAILED(result)) taken_(result, time, sample);
        return S_OK;
    }
    STDMETHODIMP OnFlush(DWORD) override { return S_OK; }
    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

private:
    std::mutex mutex_;
    IMFSourceReader* reader_ = nullptr;
    const Taken taken_;
};

// An opened card. Not streaming yet.
struct Card {
    ComPtr<IMFMediaSource> source;
    ComPtr<IMFSourceReader> reader;
    ComPtr<Frames> frames;

    HRESULT open(IMFActivate* card, Taken taken) {
        frames = Microsoft::WRL::Make<Frames>(std::move(taken));
        ComPtr<IMFAttributes> options;
        HRESULT result = card->ActivateObject(IID_PPV_ARGS(&source));
        if (SUCCEEDED(result)) result = MFCreateAttributes(&options, 3);
        if (SUCCEEDED(result)) result = options->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, frames.Get());
        if (SUCCEEDED(result)) result = options->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, TRUE);
        if (SUCCEEDED(result)) result = options->SetUINT32(MF_LOW_LATENCY, TRUE);
        if (SUCCEEDED(result)) result = MFCreateSourceReaderFromMediaSource(source.Get(), options.Get(), &reader);
        return result;
    }

    void close(IMFActivate* card) {
        if (frames) frames->close();
        reader.Reset();
        if (source) source->Shutdown();
        source.Reset();
        if (card) card->ShutdownObject();
        frames.Reset();
    }

    std::vector<CaptureMode> modes() const {
        std::vector<CaptureMode> modes;
        ComPtr<IMFMediaType> type;
        for (DWORD i = 0; SUCCEEDED(reader->GetNativeMediaType(kVideo, i, type.ReleaseAndGetAddressOf())); ++i) {
            const auto mode = modeOf(type.Get());
            if (mode && std::find(modes.begin(), modes.end(), *mode) == modes.end()) modes.push_back(*mode);
        }
        return modes;
    }

    ComPtr<IMFMediaType> typeOf(const CaptureMode& mode) const {
        ComPtr<IMFMediaType> type;
        for (DWORD i = 0; SUCCEEDED(reader->GetNativeMediaType(kVideo, i, type.ReleaseAndGetAddressOf())); ++i) {
            if (modeOf(type.Get()) == mode) return type;
        }
        return nullptr;
    }
};

std::string idOf(IMFActivate* card) { return textOf(card, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK); }

// Asking for a card's modes opens it, so they are asked for only once while it is plugged in.
std::mutex knownMutex;
std::map<std::string, std::vector<CaptureMode>> knownModes;   // by the card's id

std::vector<ComPtr<IMFActivate>> findCards() {
    std::vector<ComPtr<IMFActivate>> cards;
    ComPtr<IMFAttributes> wanted;
    IMFActivate** found = nullptr;
    UINT32 count = 0;
    if (!mediaFoundation() || FAILED(MFCreateAttributes(&wanted, 1)) ||
        FAILED(wanted->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) ||
        FAILED(MFEnumDeviceSources(wanted.Get(), &found, &count))) {
        return cards;
    }
    for (UINT32 i = 0; i < count; ++i) cards.emplace_back().Attach(found[i]);
    CoTaskMemFree(found);
    std::lock_guard lock(knownMutex);
    std::erase_if(knownModes, [&](const auto& known) {
        return std::none_of(cards.begin(), cards.end(), [&](const auto& card) { return idOf(card.Get()) == known.first; });
    });
    return cards;
}

HRESULT describe(IMFActivate* card, CaptureDevice& device) {
    device = {};
    device.id = idOf(card);
    device.name = textOf(card, MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
    device.soundName = soundNameOf(card);
    std::lock_guard lock(knownMutex);
    if (const auto known = knownModes.find(device.id); known != knownModes.end()) {
        device.modes = known->second;
        return S_OK;
    }
    Card opened;
    const HRESULT result = opened.open(card, [](HRESULT, LONGLONG, IMFSample*) {});
    if (SUCCEEDED(result)) device.modes = opened.modes();
    opened.close(card);
    if (!device.modes.empty()) knownModes[device.id] = device.modes;
    return result;
}

class MfSource : public CaptureSource {
public:
    MfSource(const CaptureSettings& settings, uint32_t width, uint32_t height)
        : width_(width), height_(height), settings_(settings), converter_(width, height, 3) {}
    ~MfSource() override { closeDevice(); }

    bool read(Frame& frame, FrameStamp& stamp) override {
        while (!stopping_) {
            if (reopen_.exchange(false)) closeDevice();
            if (!activate_ && (hostSeconds() < retryAt_ || !openAny())) {
                std::unique_lock lock(mutex_);
                changed_.wait_for(lock, std::chrono::duration<double>(kSearchSec), [&] { return stopping_ || reopen_; });
                continue;
            }
            ComPtr<IMFSample> sample;
            double arrival = 0;
            HRESULT failure = S_OK;
            {
                std::unique_lock lock(mutex_);
                changed_.wait_for(lock, std::chrono::milliseconds(50),
                                  [&] { return stopping_ || reopen_ || newest_ || FAILED(failure_); });
                sample = std::move(newest_);
                arrival = arrival_;
                failure = failure_;
            }
            const double now = hostSeconds();
            if (sample && convert(sample.Get(), frame)) {
                stampFrame(sample.Get(), arrival, now, stamp);
                lastFrame_ = now;
                failing_ = false;
                setState(CaptureState::Running);
                return true;
            }
            if (FAILED(failure)) lose(problemText(failure));
            else checkSignal(now);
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
    void setState(CaptureState state) {
        std::lock_guard lock(mutex_);
        if (status_.state == state) return;
        status_.state = state;
        status_.problem.clear();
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
        if (!failing_) std::fprintf(stderr, "Framaleon live: %s: %s\n", status_.device.c_str(), why.c_str());
        failing_ = lastFrame_ < opened_;
        status_.state = CaptureState::Lost;
        status_.problem = why;
    }

    void closeDevice() {
        if (!activate_) return;
        card_.close(activate_.Get());
        activate_.Reset();
        restart_ = true;
        std::lock_guard lock(mutex_);
        newest_.Reset();
        failure_ = S_OK;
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
        if (!mediaFoundation()) {
            return report(CaptureState::Denied, "this Windows has no Media Foundation (install the Media Feature Pack)");
        }
        CaptureState state = CaptureState::Lost;
        std::string problem = settings.device.empty() ? "no capture card found" : settings.device + " not found";
        const auto cards = findCards();
        for (const std::string& name : {settings.device.empty() ? previous : settings.device, std::string()}) {
            if (name.empty() && !settings.device.empty()) break;
            for (const auto& card : cards) {
                CaptureDevice device;
                HRESULT result = describe(card.Get(), device);
                if (!(name.empty() || name == device.name || name == device.id)) continue;
                if (SUCCEEDED(result)) {
                    if (device.modes.empty()) continue;
                    result = startDevice(card.Get(), device, settings);
                    if (SUCCEEDED(result)) return true;
                }
                if (result == E_ACCESSDENIED) state = CaptureState::Denied;
                problem = result == E_ACCESSDENIED ? "no permission to use the capture card (allow desktop apps in Settings > "
                                                     "Privacy & security > Camera)"
                                                   : device.name + ": " + problemText(result);
            }
        }
        return report(state, problem);
    }

    bool report(CaptureState state, const std::string& problem) {
        std::lock_guard lock(mutex_);
        if (status_.problem != problem) std::fprintf(stderr, "Framaleon live: %s\n", problem.c_str());
        status_.state = state;
        status_.problem = problem;
        return false;
    }

    HRESULT startDevice(IMFActivate* activate, const CaptureDevice& device, const CaptureSettings& settings) {
        ModeWish wish;
        parseModeWish(settings.mode, wish);
        const CaptureMode mode = *chooseMode(device.modes, wish, width_, height_);
        activate_ = activate;
        ComPtr<IMFMediaType> type;
        HRESULT result = card_.open(activate, [this](HRESULT error, LONGLONG, IMFSample* sample) { take(error, sample); });
        if (SUCCEEDED(result)) {
            type = card_.typeOf(mode);
            result = type ? card_.reader->SetCurrentMediaType(kVideo, nullptr, type.Get()) : MF_E_INVALIDMEDIATYPE;
        }
        if (SUCCEEDED(result)) {
            std::lock_guard lock(mutex_);
            mode_ = mode;
            stride_ = int(MFGetAttributeUINT32(type.Get(), MF_MT_DEFAULT_STRIDE, 0));
            readDriverColors(type.Get());
            status_.colors = captureColors(settings_, mode, driverColors_ ? &*driverColors_ : nullptr);
        }
        if (SUCCEEDED(result)) result = card_.reader->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (SUCCEEDED(result)) result = card_.reader->SetStreamSelection(kVideo, TRUE);
        if (SUCCEEDED(result)) result = card_.frames->start(card_.reader.Get());
        if (FAILED(result)) {
            closeDevice();
            return result;
        }

        opened_ = hostSeconds();
        std::lock_guard lock(mutex_);
        status_.device = device.name;
        status_.model = device.model.empty() ? device.name : device.model;
        status_.soundName = device.soundName;
        status_.mode = mode.name();
        if (failing_) return S_OK;   // the message stays until a frame comes
        if (status_.state != CaptureState::NoFrames) status_.state = CaptureState::Waiting;
        status_.problem.clear();
        std::fprintf(stderr, "Framaleon live: %s (%s): %s, BT.%s %s range\n", device.name.c_str(), device.id.c_str(),
                     status_.mode.c_str(), status_.colors.bt709 ? "709" : "601",
                     status_.colors.full ? "full" : "limited");
        return S_OK;
    }

    // Called with mutex_ held. Takes only what the driver states outright.
    void readDriverColors(IMFMediaType* type) {
        driverColors_.reset();
        const UINT32 matrix = MFGetAttributeUINT32(type, MF_MT_YUV_MATRIX, MFVideoTransferMatrix_Unknown);
        const UINT32 range = MFGetAttributeUINT32(type, MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_Unknown);
        if (matrix == MFVideoTransferMatrix_Unknown && range == MFNominalRange_Unknown) return;
        CaptureColors colors{mode_.height >= 720, range == MFNominalRange_0_255};
        if (matrix != MFVideoTransferMatrix_Unknown) colors.bt709 = matrix == MFVideoTransferMatrix_BT709;
        driverColors_ = colors;
    }

    // On a thread of Media Foundation's: keeps only the newest frame.
    void take(HRESULT error, IMFSample* sample) {
        std::lock_guard lock(mutex_);
        if (sample) {
            if (newest_) ++status_.skipped;
            newest_ = sample;
            arrival_ = hostSeconds();
        }
        if (FAILED(error)) failure_ = error;
        changed_.notify_all();
    }

    void stampFrame(IMFSample* sample, double arrival, double now, FrameStamp& stamp) {
        // The driver's time is on the performance counter, as hostSeconds() is, in units of 100 ns.
        UINT64 taken = 0;
        double time = SUCCEEDED(sample->GetUINT64(MFSampleExtension_DeviceTimestamp, &taken)) ? double(taken) * 1e-7 : arrival;
        if (time > now || time <= lastTime_ || now - time > 0.5) time = arrival;
        if (now - lastFrame_ > kRestartSec) restart_ = true;
        // Windows does not count the frames, so go by the time.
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

    bool convert(IMFSample* sample, Frame& frame) {
        ComPtr<IMFMediaBuffer> buffer;
        BYTE* data = nullptr;
        DWORD bytes = 0;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || FAILED(buffer->Lock(&data, nullptr, &bytes))) return false;
        const AVFrame* const picture = picture_.read(mode_, status().colors, data, bytes, stride_);
        if (picture) converter_.convert(*picture, frame);
        buffer->Unlock();
        return picture;
    }

    const uint32_t width_, height_;
    mutable std::mutex mutex_;   // guards everything down to failure_, and mode_ outside the reading thread
    std::condition_variable changed_;
    CaptureSettings settings_;
    CaptureStatus status_;
    CaptureMode mode_;
    std::optional<CaptureColors> driverColors_;
    ComPtr<IMFSample> newest_;
    double arrival_ = 0;       // when newest_ came
    HRESULT failure_ = S_OK;   // why Windows stopped the card
    std::atomic<bool> stopping_{false}, reopen_{false};
    // The rest belongs to the reading thread.
    ComPtr<IMFActivate> activate_;
    Card card_;
    int stride_ = 0;
    int64_t sequence_ = -1;
    bool restart_ = true;
    bool failing_ = false;   // the card opens, but stops before its first frame
    double opened_ = 0, lastFrame_ = 0, lastTime_ = 0, retryAt_ = 0;
    FrameConverter converter_;
    CapturedPicture picture_;
};

} // namespace

std::vector<CaptureDevice> listCaptureDevices() {
    std::vector<CaptureDevice> devices;
    for (const auto& card : findCards()) {
        CaptureDevice device;
        if (SUCCEEDED(describe(card.Get(), device)) && !device.modes.empty()) devices.push_back(std::move(device));
    }
    return devices;
}

std::unique_ptr<CaptureSource> openCapture(const CaptureSettings& settings, uint32_t width, uint32_t height) {
    return std::make_unique<MfSource>(settings, width, height);
}

} // namespace framaleon::live
