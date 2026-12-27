// SPDX-License-Identifier: GPL-3.0-or-later
// A capture card for the test on Windows: it takes the place of the two Media Foundation functions that find and open
// cards. FAKE_V4L2 and FAKE_V4L2_FAULTS describe it as for fake_v4l2.c, plus two faults. "busy=N": the first N times it is
// opened, it stops at once because another program uses it. "denied=N": the first N times, Windows does not allow it.
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using namespace Microsoft::WRL;
using Com = RuntimeClassFlags<ClassicCom>;

constexpr double kFps = 60;

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

int fault(const char* name) {
    const char* const faults = std::getenv("FAKE_V4L2_FAULTS");
    const char* const found = faults ? std::strstr(faults, name) : nullptr;
    return found ? std::atoi(found + std::strlen(name) + 1) : 0;
}

struct FakeCard {
    char fourcc[5] = {};
    unsigned width = 0, height = 0;
    std::vector<std::vector<char>> frames;
    int badEvery = fault("bad"), shortEvery = fault("short"), silentAfter = fault("silent");
    int unplugAfter = fault("unplug"), busy = fault("busy"), denied = fault("denied");
    int total = 0;   // frames since the program began
    double goneUntil = 0, silentUntil = 0;

    FakeCard() {
        char path[512];
        const char* const spec = std::getenv("FAKE_V4L2");
        if (!spec || std::sscanf(spec, "%4[^:]:%ux%u:%511s", fourcc, &width, &height, path) != 4) return;
        FILE* const in = std::fopen(path, "rb");
        if (!in) return;
        std::vector<char> data;
        char block[65536];
        for (size_t bytes; (bytes = std::fread(block, 1, sizeof block, in)) > 0;) data.insert(data.end(), block, block + bytes);
        std::fclose(in);
        if (!std::strcmp(fourcc, "MJPG")) {   // a new picture begins at every FF D8 FF
            size_t begin = 0;
            for (size_t i = 1; i <= data.size(); ++i) {
                if (i < data.size() && (i + 2 >= data.size() || std::memcmp(&data[i], "\xff\xd8\xff", 3))) continue;
                frames.emplace_back(data.begin() + ptrdiff_t(begin), data.begin() + ptrdiff_t(i));
                begin = i;
            }
        } else {
            const size_t bytes = size_t(width) * height * (std::strcmp(fourcc, "NV12") ? 4 : 3) / 2;
            for (size_t i = 0; i + bytes <= data.size(); i += bytes) {
                frames.emplace_back(data.begin() + ptrdiff_t(i), data.begin() + ptrdiff_t(i + bytes));
            }
        }
    }
};

FakeCard& card() {
    static FakeCard card;
    return card;
}

HRESULT makeType(DWORD index, IMFMediaType** out) {
    if (index > 1) return MF_E_NO_MORE_TYPES;
    GUID kind = MFVideoFormat_NV12;
    std::memcpy(&kind.Data1, card().fourcc, 4);
    if (!std::strcmp(card().fourcc, "YUYV")) kind = MFVideoFormat_YUY2;
    ComPtr<IMFMediaType> type;
    MFCreateMediaType(&type);
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    type->SetGUID(MF_MT_SUBTYPE, kind);
    MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, card().width, card().height);
    MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, index ? UINT32(kFps) : 30, 1);
    *out = type.Detach();
    return S_OK;
}

// Only here to be shut down.
class Source : public RuntimeClass<Com, IMFMediaSource> {
public:
    STDMETHODIMP GetEvent(DWORD, IMFMediaEvent**) override { return E_NOTIMPL; }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback*, IUnknown*) override { return E_NOTIMPL; }
    STDMETHODIMP EndGetEvent(IMFAsyncResult*, IMFMediaEvent**) override { return E_NOTIMPL; }
    STDMETHODIMP QueueEvent(MediaEventType, REFGUID, HRESULT, const PROPVARIANT*) override { return E_NOTIMPL; }
    STDMETHODIMP GetCharacteristics(DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor**) override { return E_NOTIMPL; }
    STDMETHODIMP Start(IMFPresentationDescriptor*, const GUID*, const PROPVARIANT*) override { return E_NOTIMPL; }
    STDMETHODIMP Stop() override { return E_NOTIMPL; }
    STDMETHODIMP Pause() override { return E_NOTIMPL; }
    STDMETHODIMP Shutdown() override { return S_OK; }
};

// Calls back from its own thread, as Windows does.
class Reader : public RuntimeClass<Com, IMFSourceReader> {
public:
    explicit Reader(IMFSourceReaderCallback* callback) : callback_(callback), thread_([this] { run(); }) {}
    ~Reader() override {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
        thread_.join();
    }

    STDMETHODIMP GetStreamSelection(DWORD, BOOL*) override { return E_NOTIMPL; }
    STDMETHODIMP SetStreamSelection(DWORD, BOOL) override { return S_OK; }
    STDMETHODIMP GetNativeMediaType(DWORD, DWORD index, IMFMediaType** type) override { return makeType(index, type); }
    STDMETHODIMP GetCurrentMediaType(DWORD, IMFMediaType**) override { return E_NOTIMPL; }
    STDMETHODIMP SetCurrentMediaType(DWORD, DWORD*, IMFMediaType*) override { return S_OK; }
    STDMETHODIMP SetCurrentPosition(REFGUID, REFPROPVARIANT) override { return E_NOTIMPL; }
    STDMETHODIMP Flush(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP GetServiceForStream(DWORD, REFGUID, REFIID, void**) override { return E_NOTIMPL; }
    STDMETHODIMP GetPresentationAttribute(DWORD, REFGUID, PROPVARIANT*) override { return E_NOTIMPL; }

    STDMETHODIMP ReadSample(DWORD, DWORD, DWORD*, DWORD*, LONGLONG*, IMFSample**) override {
        std::lock_guard lock(mutex_);
        wanted_ = true;
        changed_.notify_all();
        return S_OK;
    }

private:
    void run() {
        const double started = now() + 0.1;
        bool silent = false;
        for (int64_t number = 0;; ++number) {
            const double time = started + double(number) / kFps;
            std::unique_lock lock(mutex_);
            changed_.wait_for(lock, std::chrono::duration<double>(time - now()), [&] { return stopping_; });
            if (stopping_) return;
            FakeCard& fake = card();
            if (fake.busy) {
                --fake.busy;
                return answer(lock, MF_E_HW_MFT_FAILED_START_STREAMING, nullptr);
            }
            if (fake.unplugAfter && fake.total >= fake.unplugAfter) {
                fake.unplugAfter = 0;
                fake.goneUntil = now() + 1;
                return answer(lock, MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED, nullptr);
            }
            if (fake.silentAfter && fake.total >= fake.silentAfter) {
                fake.silentAfter = 0;
                fake.silentUntil = now() + 1;
            }
            silent = now() < fake.silentUntil;
            if (silent || !wanted_) continue;
            const std::vector<char>& frame = fake.frames[size_t(fake.total) % fake.frames.size()];
            ++fake.total;
            // Windows has no mark for a damaged frame. One without a picture is the nearest thing.
            size_t bytes = frame.size();
            if (fake.badEvery && fake.total % fake.badEvery == 0) bytes = 0;
            if (fake.shortEvery && fake.total % fake.shortEvery == 0) bytes /= 2;
            ComPtr<IMFMediaBuffer> buffer;
            ComPtr<IMFSample> sample;
            BYTE* data = nullptr;
            MFCreateMemoryBuffer(DWORD(frame.size()), &buffer);
            buffer->Lock(&data, nullptr, nullptr);
            std::memcpy(data, frame.data(), bytes);
            buffer->Unlock();
            buffer->SetCurrentLength(DWORD(bytes));
            MFCreateSample(&sample);
            sample->AddBuffer(buffer.Get());
            sample->SetUINT64(MFSampleExtension_DeviceTimestamp, UINT64(time * 1e7));
            answer(lock, S_OK, sample.Get());
        }
    }

    void answer(std::unique_lock<std::mutex>& lock, HRESULT result, IMFSample* sample) {
        wanted_ = false;
        lock.unlock();
        callback_->OnReadSample(result, 0, 0, 0, sample);
    }

    ComPtr<IMFSourceReaderCallback> callback_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool wanted_ = false, stopping_ = false;
    std::thread thread_;
};

} // namespace

STDAPI MFEnumDeviceSources(IMFAttributes*, IMFActivate*** devices, UINT32* count) {
    // An activation object of the real library needs a real device, so this one is built on a plain one.
    class Activate : public RuntimeClass<Com, IMFActivate> {
    public:
        Activate() { MFCreateAttributes(&values_, 2); }
        STDMETHODIMP ActivateObject(REFIID type, void** object) override {
            if (now() < card().goneUntil) return MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED;
            if (card().denied) {
                --card().denied;
                return E_ACCESSDENIED;
            }
            return Make<Source>().CopyTo(type, object);
        }
        STDMETHODIMP ShutdownObject() override { return S_OK; }
        STDMETHODIMP DetachObject() override { return S_OK; }

        STDMETHODIMP GetItem(REFGUID k, PROPVARIANT* v) override { return values_->GetItem(k, v); }
        STDMETHODIMP GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* v) override { return values_->GetItemType(k, v); }
        STDMETHODIMP CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r) override { return values_->CompareItem(k, v, r); }
        STDMETHODIMP Compare(IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE t, BOOL* r) override { return values_->Compare(o, t, r); }
        STDMETHODIMP GetUINT32(REFGUID k, UINT32* v) override { return values_->GetUINT32(k, v); }
        STDMETHODIMP GetUINT64(REFGUID k, UINT64* v) override { return values_->GetUINT64(k, v); }
        STDMETHODIMP GetDouble(REFGUID k, double* v) override { return values_->GetDouble(k, v); }
        STDMETHODIMP GetGUID(REFGUID k, GUID* v) override { return values_->GetGUID(k, v); }
        STDMETHODIMP GetStringLength(REFGUID k, UINT32* v) override { return values_->GetStringLength(k, v); }
        STDMETHODIMP GetString(REFGUID k, LPWSTR v, UINT32 n, UINT32* l) override { return values_->GetString(k, v, n, l); }
        STDMETHODIMP GetAllocatedString(REFGUID k, LPWSTR* v, UINT32* l) override { return values_->GetAllocatedString(k, v, l); }
        STDMETHODIMP GetBlobSize(REFGUID k, UINT32* v) override { return values_->GetBlobSize(k, v); }
        STDMETHODIMP GetBlob(REFGUID k, UINT8* v, UINT32 n, UINT32* l) override { return values_->GetBlob(k, v, n, l); }
        STDMETHODIMP GetAllocatedBlob(REFGUID k, UINT8** v, UINT32* l) override { return values_->GetAllocatedBlob(k, v, l); }
        STDMETHODIMP GetUnknown(REFGUID k, REFIID t, LPVOID* v) override { return values_->GetUnknown(k, t, v); }
        STDMETHODIMP SetItem(REFGUID k, REFPROPVARIANT v) override { return values_->SetItem(k, v); }
        STDMETHODIMP DeleteItem(REFGUID k) override { return values_->DeleteItem(k); }
        STDMETHODIMP DeleteAllItems() override { return values_->DeleteAllItems(); }
        STDMETHODIMP SetUINT32(REFGUID k, UINT32 v) override { return values_->SetUINT32(k, v); }
        STDMETHODIMP SetUINT64(REFGUID k, UINT64 v) override { return values_->SetUINT64(k, v); }
        STDMETHODIMP SetDouble(REFGUID k, double v) override { return values_->SetDouble(k, v); }
        STDMETHODIMP SetGUID(REFGUID k, REFGUID v) override { return values_->SetGUID(k, v); }
        STDMETHODIMP SetString(REFGUID k, LPCWSTR v) override { return values_->SetString(k, v); }
        STDMETHODIMP SetBlob(REFGUID k, const UINT8* v, UINT32 n) override { return values_->SetBlob(k, v, n); }
        STDMETHODIMP SetUnknown(REFGUID k, IUnknown* v) override { return values_->SetUnknown(k, v); }
        STDMETHODIMP LockStore() override { return values_->LockStore(); }
        STDMETHODIMP UnlockStore() override { return values_->UnlockStore(); }
        STDMETHODIMP GetCount(UINT32* v) override { return values_->GetCount(v); }
        STDMETHODIMP GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override { return values_->GetItemByIndex(i, k, v); }
        STDMETHODIMP CopyAllItems(IMFAttributes* o) override { return values_->CopyAllItems(o); }

    private:
        ComPtr<IMFAttributes> values_;
    };

    *count = !card().frames.empty() && now() >= card().goneUntil;
    *devices = static_cast<IMFActivate**>(CoTaskMemAlloc(sizeof(IMFActivate*)));
    if (!*count) return S_OK;
    ComPtr<Activate> device = Make<Activate>();
    device->SetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, L"Fake card");
    device->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, L"\\\\?\\fake#card");
    **devices = device.Detach();
    return S_OK;
}

STDAPI MFCreateSourceReaderFromMediaSource(IMFMediaSource*, IMFAttributes* options, IMFSourceReader** reader) {
    ComPtr<IMFSourceReaderCallback> callback;
    const HRESULT result = options->GetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, IID_PPV_ARGS(&callback));
    if (FAILED(result)) return result;
    return Make<Reader>(callback.Get()).CopyTo(reader);
}
