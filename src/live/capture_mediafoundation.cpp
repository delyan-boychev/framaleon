// SPDX-License-Identifier: GPL-3.0-or-later
// Capture on Windows: a Media Foundation source reader, which calls back with each frame.
#include "live/captured_picture.h"
#include "live/card_source.h"
#include "live/frame_converter.h"
#include "live/host_clock.h"

#include <windows.h>
#include <devicetopology.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <roapi.h>
#include <strmif.h>
#include <windows.security.authorization.appcapabilityaccess.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include <initguid.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

namespace framaleon::live {

namespace {

using Microsoft::WRL::ComPtr;

constexpr DWORD kVideo = DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

std::string utf8(const wchar_t* text) {
    const int bytes = text ? WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr) : 0;
    if (bytes <= 1) return {};
    std::string out(size_t(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
    out.pop_back();
    return out;
}

// Starts COM at the first call, so that no thread has to do it itself.
bool com() {
    static const bool ready = [] {
        CO_MTA_USAGE_COOKIE cookie;
        return SUCCEEDED(CoIncrementMTAUsage(&cookie));
    }();
    return ready;
}

// Starts Media Foundation at the first call. Windows N comes without it, so it is loaded only when needed.
bool mediaFoundation() {
    static const bool ready = [] {
        if (!LoadLibraryW(L"mfplat.dll") || !LoadLibraryW(L"mf.dll") || !LoadLibraryW(L"mfreadwrite.dll")) return false;
        return com() && SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    }();
    return ready;
}

// What the privacy settings say. Windows before version 1903 has no such call.
Access accessTo(const wchar_t* capability) {
    namespace Windows = ABI::Windows::Security::Authorization::AppCapabilityAccess;
    using Microsoft::WRL::Wrappers::HStringReference;
    ComPtr<Windows::IAppCapabilityStatics> factory;
    ComPtr<Windows::IAppCapability> found;
    Windows::AppCapabilityAccessStatus status{};
    if (!com() ||
        FAILED(RoGetActivationFactory(
            HStringReference(RuntimeClass_Windows_Security_Authorization_AppCapabilityAccess_AppCapability).Get(),
            IID_PPV_ARGS(&factory))) ||
        FAILED(factory->Create(HStringReference(capability, unsigned(wcslen(capability))).Get(), &found)) ||
        FAILED(found->CheckAccess(&status))) {
        return Access::Unknown;
    }
    switch (status) {
    case Windows::AppCapabilityAccessStatus_Allowed: return Access::Allowed;
    case Windows::AppCapabilityAccessStatus_UserPromptRequired: return Access::Asking;
    case Windows::AppCapabilityAccessStatus_DeniedByUser:
    case Windows::AppCapabilityAccessStatus_DeniedBySystem: return Access::Denied;
    default: return Access::Unknown;
    }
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

// Names the device that a picture or sound interface is part of. Everything built into the computer shares one container
// that says nothing, and so do the cards inside it.
std::string containerText(const GUID& container) {
    static constexpr GUID kBuiltIn = {0, 0, 0, {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}};
    wchar_t text[40] = {};
    if (container == GUID{} || container == kBuiltIn) return {};
    StringFromGUID2(container, text, 40);
    return utf8(text);
}

// The maker's and the product's number in a device's path, such as "vid_534d&pid_2109" (USB) or "ven_12ab&dev_0380" (PCI).
std::string modelIn(std::string path) {
    for (char& c : path) c = char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    constexpr size_t kLength = 17;
    for (const auto& [maker, product] : {std::pair{"vid_", "&pid_"}, {"ven_", "&dev_"}}) {
        const size_t at = path.find(maker);
        if (at != std::string::npos && path.compare(at + 8, 5, product) == 0) return path.substr(at, kLength);
    }
    return {};
}

std::string containerOf(const wchar_t* link) {
    GUID container{};
    wchar_t instance[MAX_DEVICE_ID_LEN] = {};
    ULONG bytes = sizeof instance;
    DEVPROPTYPE type = 0;
    DEVINST node = 0;
    if (CM_Get_Device_Interface_PropertyW(link, &DEVPKEY_Device_InstanceId, &type, reinterpret_cast<BYTE*>(instance), &bytes,
                                          0) != CR_SUCCESS ||
        CM_Locate_DevNodeW(&node, instance, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
        return {};
    }
    bytes = sizeof container;
    if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_ContainerId, &type, reinterpret_cast<BYTE*>(&container), &bytes, 0) !=
        CR_SUCCESS) {
        return {};
    }
    return containerText(container);
}

// The path of the device behind a sound input.
std::string pathOf(IMMDevice* input) {
    ComPtr<IDeviceTopology> topology;
    ComPtr<IConnector> connector;
    wchar_t* path = nullptr;
    if (FAILED(input->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(topology.GetAddressOf()))) ||
        FAILED(topology->GetConnector(0, &connector)) || FAILED(connector->GetDeviceIdConnectedTo(&path))) {
        return {};
    }
    const std::string out = utf8(path);
    CoTaskMemFree(path);
    return out;
}

std::vector<SoundInput> soundInputs() {
    std::vector<SoundInput> found;
    ComPtr<IMMDeviceEnumerator> all;
    ComPtr<IMMDeviceCollection> inputs;
    UINT count = 0;
    if (!com() || FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&all))) ||
        FAILED(all->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE | DEVICE_STATE_DISABLED, &inputs)) ||
        FAILED(inputs->GetCount(&count))) {
        return found;
    }
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> input;
        ComPtr<IPropertyStore> properties;
        DWORD state = 0;
        if (FAILED(inputs->Item(i, &input)) || FAILED(input->OpenPropertyStore(STGM_READ, &properties)) ||
            FAILED(input->GetState(&state))) {
            continue;
        }
        PROPVARIANT container, text;
        PropVariantInit(&container);
        PropVariantInit(&text);
        properties->GetValue(PKEY_Device_ContainerId, &container);
        properties->GetValue(PKEY_Device_FriendlyName, &text);
        if (text.vt == VT_LPWSTR) {
            found.push_back({utf8(text.pwszVal), container.vt == VT_CLSID ? containerText(*container.puuid) : std::string(),
                             modelIn(pathOf(input.Get())), state != DEVICE_STATE_ACTIVE});
        }
        PropVariantClear(&container);
        PropVariantClear(&text);
    }
    return found;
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
        dropDecoded(modes);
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
struct Known {
    std::vector<CaptureMode> modes;
    bool camera = false;   // its exposure or focus can be set
};
std::mutex knownMutex;
std::map<std::string, Known> knownCards;   // by the card's id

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
    std::erase_if(knownCards, [&](const auto& known) {
        return std::none_of(cards.begin(), cards.end(), [&](const auto& card) { return idOf(card.Get()) == known.first; });
    });
    return cards;
}

// Whether the exposure or the focus can be set. Capture cards have neither.
bool hasLens(IMFMediaSource* source) {
    ComPtr<IAMCameraControl> settings;
    if (!source || FAILED(source->QueryInterface(IID_PPV_ARGS(&settings)))) return false;
    for (const long property : {long(CameraControl_Exposure), long(CameraControl_Focus)}) {
        long low = 0, high = 0, step = 0, usual = 0, flags = 0;
        if (SUCCEEDED(settings->GetRange(property, &low, &high, &step, &usual, &flags)) && high > low) return true;
    }
    return false;
}

HRESULT describe(IMFActivate* card, CaptureDevice& device) {
    device = {};
    device.id = idOf(card);
    device.name = textOf(card, MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
    const std::string model = modelIn(device.id);
    const std::string maker = model.rfind("vid_", 0) == 0 ? model.substr(4, 4) : std::string();
    const bool builtIn = !maker.empty() && containerOf(std::filesystem::path(device.id).c_str()).empty();
    device.kind = kindOf(device.name, maker, builtIn);
    std::lock_guard lock(knownMutex);
    auto known = knownCards.find(device.id);
    HRESULT result = S_OK;
    if (known == knownCards.end()) {
        Card opened;
        result = opened.open(card, [](HRESULT, LONGLONG, IMFSample*) {});
        Known found;
        if (SUCCEEDED(result)) found = {opened.modes(), hasLens(opened.source.Get())};
        opened.close(card);
        if (found.modes.empty()) return result;
        known = knownCards.emplace(device.id, std::move(found)).first;
    }
    device.modes = known->second.modes;
    device.kind = kindOf(device.name, maker, builtIn || known->second.camera);
    return result;
}

class MfSource : public CardSource {
public:
    MfSource(const CaptureSettings& settings, uint32_t width, uint32_t height)
        : CardSource(settings, width, height), converter_(width, height, 3) {}
    ~MfSource() override { closeCard(); }

    bool read(Frame& frame, FrameStamp& stamp) override {
        while (!stopping_) {
            if (!ready()) continue;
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
                stamp = stampOf(sample.Get(), arrival, now);
                return true;
            }
            if (FAILED(failure)) lose(problemText(failure));
            else noFrame(now);
        }
        return false;
    }

private:
    bool isOpen() const override { return activate_; }

    void closeCard() override {
        if (!activate_) return;
        card_.close(activate_.Get());
        activate_.Reset();
        std::lock_guard lock(mutex_);
        newest_.Reset();
        failure_ = S_OK;
    }

    bool openCard(Attempt& search) override {
        if (!mediaFoundation()) {
            search.denied("this Windows has no Media Foundation (install the Media Feature Pack)");
            return false;
        }
        const auto cards = findCards();
        if (!cards.empty() && status().problem.empty() && cameraAccess() == Access::Asking) {
            Attempt asking = search;
            asking.denied("Windows asks whether the camera may be used. The capture card counts as one");
            say(asking);   // opening the card waits for the answer
        }
        for (const auto& step : search.steps) {
            for (const auto& card : cards) {
                CaptureDevice device;
                HRESULT result = describe(card.Get(), device);
                if (!search.wants(step, device)) continue;
                if (SUCCEEDED(result)) {
                    if (device.modes.empty()) continue;
                    result = startDevice(card.Get(), device, search.settings);
                    if (SUCCEEDED(result)) return true;
                }
                if (result != E_ACCESSDENIED) {
                    search.failed(device, problemText(result));
                } else if (cameraAccess() == Access::Allowed) {
                    search.denied("the capture card is blocked, although Windows allows it. An antivirus program with webcam "
                                  "protection may do that", kCameraPage);
                } else {
                    search.denied("Windows does not let this app use the camera, and a capture card counts as one. Turn on "
                                  "camera access for desktop apps; the picture then starts by itself", kCameraPage);
                }
            }
        }
        return false;
    }

    HRESULT startDevice(IMFActivate* activate, const CaptureDevice& device, const CaptureSettings& settings) {
        const CaptureMode mode = modeFor(device, settings);
        activate_ = activate;
        ComPtr<IMFMediaType> type;
        HRESULT result = card_.open(activate, [this](HRESULT error, LONGLONG, IMFSample* sample) { take(error, sample); });
        if (SUCCEEDED(result)) {
            type = card_.typeOf(mode);
            result = type ? card_.reader->SetCurrentMediaType(kVideo, nullptr, type.Get()) : MF_E_INVALIDMEDIATYPE;
        }
        if (SUCCEEDED(result)) {
            stride_ = int(MFGetAttributeUINT32(type.Get(), MF_MT_DEFAULT_STRIDE, 0));
            useMode(mode, driverColors(type.Get(), mode));
        }
        if (SUCCEEDED(result)) result = card_.reader->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (SUCCEEDED(result)) result = card_.reader->SetStreamSelection(kVideo, TRUE);
        if (SUCCEEDED(result)) result = card_.frames->start(card_.reader.Get());
        if (FAILED(result)) {
            closeCard();
            return result;
        }

        opened(device);
        return S_OK;
    }

    // Only what the driver states outright.
    static std::optional<CaptureColors> driverColors(IMFMediaType* type, const CaptureMode& mode) {
        const UINT32 matrix = MFGetAttributeUINT32(type, MF_MT_YUV_MATRIX, MFVideoTransferMatrix_Unknown);
        const UINT32 range = MFGetAttributeUINT32(type, MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_Unknown);
        if (matrix == MFVideoTransferMatrix_Unknown && range == MFNominalRange_Unknown) return {};
        CaptureColors colors{mode.height >= 720, range == MFNominalRange_0_255};
        if (matrix != MFVideoTransferMatrix_Unknown) colors.bt709 = matrix == MFVideoTransferMatrix_BT709;
        return colors;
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

    FrameStamp stampOf(IMFSample* sample, double arrival, double now) {
        // The driver's time is on the performance counter, as hostSeconds() is, in units of 100 ns. Windows does not count
        // the frames.
        UINT64 taken = 0;
        if (FAILED(sample->GetUINT64(MFSampleExtension_DeviceTimestamp, &taken))) taken = 0;
        return gotFrame(double(taken) * 1e-7, arrival, now);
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

    // mutex_ guards these three.
    ComPtr<IMFSample> newest_;
    double arrival_ = 0;       // when newest_ came
    HRESULT failure_ = S_OK;   // why Windows stopped the card
    // The rest belongs to the reading thread.
    ComPtr<IMFActivate> activate_;
    Card card_;
    int stride_ = 0;
    FrameConverter converter_;
    CapturedPicture picture_;
};

} // namespace

std::vector<CaptureDevice> listCaptureDevices() {
    std::vector<CaptureDevice> devices;
    for (const auto& card : findCards()) {
        CaptureDevice device;
        if (FAILED(describe(card.Get(), device)) || device.modes.empty()) continue;
        device.soundName = findCardSound(device.id).name;
        devices.push_back(std::move(device));
    }
    return devices;
}

CardSound findCardSound(const std::string& cardId) {
    const std::vector<SoundInput> inputs = soundInputs();
    const SoundInput* const input = chooseSoundInput(inputs, containerOf(std::filesystem::path(cardId).c_str()), modelIn(cardId));
    return input ? CardSound{input->name, input->off} : CardSound{};
}

Access cameraAccess() { return accessTo(L"webcam"); }
Access microphoneAccess() { return accessTo(L"microphone"); }

std::unique_ptr<CaptureSource> openCapture(const CaptureSettings& settings, uint32_t width, uint32_t height) {
    return std::make_unique<MfSource>(settings, width, height);
}

} // namespace framaleon::live
