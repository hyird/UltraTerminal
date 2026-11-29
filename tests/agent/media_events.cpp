#include <atomic>
#include <chrono>
#include <iostream>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <utility>

#include <windows.h>

#include <wrl/client.h>

#include "platform/windows/media_encoder.transport.h"
#include "platform/windows/media_events.transport.h"

namespace {
using Microsoft::WRL::ComPtr;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class FakeMediaEvent final : public IMFMediaEvent {
  public:
    explicit FakeMediaEvent(MediaEventType type, HRESULT status = S_OK) : type_(type), status_(status) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** output) noexcept override {
        if (!output) {
            return E_POINTER;
        }
        *output = nullptr;
        if (id == __uuidof(IUnknown) || id == __uuidof(IMFAttributes) || id == __uuidof(IMFMediaEvent)) {
            *output = static_cast<IMFMediaEvent*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const auto remaining = --references_;
        if (!remaining) {
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetItem(REFGUID, PROPVARIANT*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetItemType(REFGUID, MF_ATTRIBUTE_TYPE*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CompareItem(REFGUID, REFPROPVARIANT, BOOL*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Compare(IMFAttributes*, MF_ATTRIBUTES_MATCH_TYPE, BOOL*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetUINT32(REFGUID, UINT32*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetUINT64(REFGUID, UINT64*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDouble(REFGUID, double*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetGUID(REFGUID, GUID*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetStringLength(REFGUID, UINT32*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetString(REFGUID, LPWSTR, UINT32, UINT32*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAllocatedString(REFGUID, LPWSTR*, UINT32*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBlobSize(REFGUID, UINT32*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBlob(REFGUID, UINT8*, UINT32, UINT32*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAllocatedBlob(REFGUID, UINT8**, UINT32*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetUnknown(REFGUID, REFIID, LPVOID*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetItem(REFGUID, REFPROPVARIANT) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DeleteItem(REFGUID) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DeleteAllItems() noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetUINT32(REFGUID, UINT32) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetUINT64(REFGUID, UINT64) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetDouble(REFGUID, double) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetGUID(REFGUID, REFGUID) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetString(REFGUID, LPCWSTR) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetBlob(REFGUID, const UINT8*, UINT32) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetUnknown(REFGUID, IUnknown*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockStore() noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockStore() noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCount(UINT32*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetItemByIndex(UINT32, GUID*, PROPVARIANT*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CopyAllItems(IMFAttributes*) noexcept override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE GetType(MediaEventType* pmet) noexcept override {
        if (!pmet) {
            return E_POINTER;
        }
        *pmet = type_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetExtendedType(GUID* pguidExtendedType) noexcept override {
        if (!pguidExtendedType) {
            return E_POINTER;
        }
        *pguidExtendedType = GUID_NULL;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStatus(HRESULT* phrStatus) noexcept override {
        if (!phrStatus) {
            return E_POINTER;
        }
        *phrStatus = status_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetValue(PROPVARIANT* pvValue) noexcept override {
        if (!pvValue) {
            return E_POINTER;
        }
        PropVariantInit(pvValue);
        return S_OK;
    }

  private:
    std::atomic<ULONG> references_{1};
    MediaEventType type_;
    HRESULT status_;
};

class FakeAsyncResult final : public IMFAsyncResult {
  public:
    explicit FakeAsyncResult(ComPtr<IMFMediaEvent> event) : event_(std::move(event)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** output) noexcept override {
        if (!output) {
            return E_POINTER;
        }
        *output = nullptr;
        if (id == __uuidof(IUnknown) || id == __uuidof(IMFAsyncResult)) {
            *output = static_cast<IMFAsyncResult*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const auto remaining = --references_;
        if (!remaining) {
            delete this;
        }
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE GetState(IUnknown** ppunkState) noexcept override {
        if (!ppunkState) {
            return E_POINTER;
        }
        *ppunkState = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetStatus() noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetStatus(HRESULT) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetObject(IUnknown** ppObject) noexcept override {
        if (!ppObject) {
            return E_POINTER;
        }
        *ppObject = event_.Get();
        if (*ppObject) {
            (*ppObject)->AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    IUnknown* STDMETHODCALLTYPE GetStateNoAddRef() noexcept override { return nullptr; }

    ComPtr<IMFMediaEvent> takeEvent() { return event_; }

  private:
    std::atomic<ULONG> references_{1};
    ComPtr<IMFMediaEvent> event_;
};

class FakeEventGenerator final : public IMFMediaEventGenerator, public IMFShutdown {
  public:
    explicit FakeEventGenerator(bool supportShutdown = true) : supportShutdown_(supportShutdown) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** output) noexcept override {
        if (!output) {
            return E_POINTER;
        }
        *output = nullptr;
        if (id == __uuidof(IUnknown) || id == __uuidof(IMFMediaEventGenerator)) {
            *output = static_cast<IMFMediaEventGenerator*>(this);
            AddRef();
            return S_OK;
        }
        if (supportShutdown_ && id == __uuidof(IMFShutdown)) {
            *output = static_cast<IMFShutdown*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const auto remaining = --references_;
        if (!remaining) {
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetEvent(DWORD, IMFMediaEvent**) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE BeginGetEvent(IMFAsyncCallback* callback, IUnknown*) noexcept override {
        if (!callback) {
            return E_POINTER;
        }
        ComPtr<IMFAsyncCallback> invokeNow;
        ComPtr<FakeAsyncResult> resultNow;
        {
            std::lock_guard lock(mutex_);
            if (!queued_.empty()) {
                invokeNow = callback;
                resultNow = std::move(queued_.front());
                queued_.pop();
            } else {
                pendingCallback_ = callback;
            }
        }
        if (invokeNow) {
            invokeNow->Invoke(resultNow.Get());
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EndGetEvent(IMFAsyncResult* completion, IMFMediaEvent** event) noexcept override {
        ++endGetEventCalls_;
        if (!completion || !event) {
            return E_POINTER;
        }
        ComPtr<IUnknown> object;
        const HRESULT hr = completion->GetObject(&object);
        if (FAILED(hr)) {
            return hr;
        }
        return object->QueryInterface(IID_PPV_ARGS(event));
    }
    HRESULT STDMETHODCALLTYPE QueueEvent(MediaEventType, REFGUID, HRESULT, const PROPVARIANT*) noexcept override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE Shutdown() noexcept override {
        ++shutdownCalls_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetShutdownStatus(MFSHUTDOWN_STATUS* status) noexcept override {
        if (!status) {
            return E_POINTER;
        }
        *status = shutdownCalls_ > 0 ? MFSHUTDOWN_COMPLETED : MFSHUTDOWN_INITIATED;
        return S_OK;
    }

    void deliver(MediaEventType type) {
        ComPtr<IMFMediaEvent> ev;
        ev.Attach(new FakeMediaEvent(type));
        ComPtr<FakeAsyncResult> res;
        res.Attach(new FakeAsyncResult(std::move(ev)));
        ComPtr<IMFAsyncCallback> cb;
        {
            std::lock_guard lock(mutex_);
            if (pendingCallback_) {
                cb = std::move(pendingCallback_);
            } else {
                queued_.push(std::move(res));
                return;
            }
        }
        cb->Invoke(res.Get());
    }

    ComPtr<IMFAsyncCallback> takePendingCallback() {
        std::lock_guard lock(mutex_);
        return std::move(pendingCallback_);
    }

    ULONG refCount() const noexcept { return references_.load(); }
    unsigned shutdownCalls() const noexcept { return shutdownCalls_.load(); }
    unsigned endGetEventCalls() const noexcept { return endGetEventCalls_.load(); }

  private:
    bool supportShutdown_;
    std::atomic<ULONG> references_{1};
    std::atomic<unsigned> shutdownCalls_{0};
    std::atomic<unsigned> endGetEventCalls_{0};
    std::mutex mutex_;
    ComPtr<IMFAsyncCallback> pendingCallback_;
    std::queue<ComPtr<FakeAsyncResult>> queued_;
};

void testNormalDelivery() {
    ComPtr<FakeEventGenerator> generator;
    generator.Attach(new FakeEventGenerator());
    ultraterimal::agent::MediaEvents events(generator.Get());

    generator->deliver(METransformNeedInput);
    generator->deliver(METransformHaveOutput);

    auto first = events.next(std::chrono::milliseconds(100));
    require(first.has_value(), "Expected first event");
    MediaEventType type = MEUnknown;
    require(SUCCEEDED((*first)->GetType(&type)) && type == METransformNeedInput, "Unexpected first event type");

    auto second = events.next(std::chrono::milliseconds(100));
    require(second.has_value(), "Expected second event");
    require(SUCCEEDED((*second)->GetType(&type)) && type == METransformHaveOutput, "Unexpected second event type");

    events.stop();
    require(generator->shutdownCalls() == 1, "Expected Shutdown() once on stop");
    require(generator->refCount() == 1, "Expected source references released on stop");
}

void testTimeoutReleasesSourceAndIgnoresLateCallback() {
    ComPtr<FakeEventGenerator> generator;
    generator.Attach(new FakeEventGenerator());
    ultraterimal::agent::MediaEvents events(generator.Get());

    auto pending = generator->takePendingCallback();
    require(pending != nullptr, "Expected BeginGetEvent to register callback");

    const auto timedOut = events.next(std::chrono::milliseconds(10));
    require(!timedOut && timedOut.error() == HRESULT_FROM_WIN32(ERROR_TIMEOUT), "Expected ERROR_TIMEOUT");
    require(generator->shutdownCalls() == 1, "Expected Shutdown() on timeout");
    require(generator->refCount() == 1, "Expected MediaEvents to release source reference immediately on timeout");

    const auto afterStop = events.next(std::chrono::milliseconds(0));
    require(!afterStop && afterStop.error() == MF_E_SHUTDOWN, "Expected MF_E_SHUTDOWN after timeout stop");

    ComPtr<IMFMediaEvent> lateEvent;
    lateEvent.Attach(new FakeMediaEvent(METransformHaveOutput));
    ComPtr<FakeAsyncResult> lateResult;
    lateResult.Attach(new FakeAsyncResult(std::move(lateEvent)));
    const auto beforeEndCalls = generator->endGetEventCalls();
    const HRESULT lateHr = pending->Invoke(lateResult.Get());
    require(lateHr == S_OK, "Late Invoke after stop must return S_OK");
    require(generator->endGetEventCalls() == beforeEndCalls, "Late Invoke after stop must not call EndGetEvent");
}

void testNoShutdownGenerator() {
    ComPtr<FakeEventGenerator> generator;
    generator.Attach(new FakeEventGenerator(false));
    ultraterimal::agent::MediaEvents events(generator.Get());

    generator->deliver(METransformNeedInput);
    auto ev = events.next(std::chrono::milliseconds(100));
    require(ev.has_value(), "Expected event from generator without IMFShutdown");
    MediaEventType type = MEUnknown;
    require(SUCCEEDED((*ev)->GetType(&type)) && type == METransformNeedInput, "Unexpected event type");

    events.stop();
    require(generator->shutdownCalls() == 0, "Generator without IMFShutdown must not be called");
    require(generator->refCount() == 1, "Generator without IMFShutdown must still drop refcount to 1");
}

void testComputeMediaRateTargets() {
    using ultraterimal::agent::computeMediaRateTargets;

    const auto normal = computeMediaRateTargets(16000000, 60, 60);
    require(normal.meanBitrate == 16000000, "Normal meanBitrate mismatch");
    require(normal.maxBitrate == 24000000, "Normal maxBitrate mismatch");
    require(normal.bufferSizeBytes == 1000000, "Normal bufferSizeBytes mismatch");

    const auto reducedFps = computeMediaRateTargets(16000000, 60, 30);
    require(reducedFps.meanBitrate == 32000000, "Reduced-FPS meanBitrate mismatch");
    require(reducedFps.maxBitrate == 48000000, "Reduced-FPS maxBitrate mismatch");
    require(reducedFps.bufferSizeBytes == 2000000, "Reduced-FPS bufferSizeBytes mismatch");

    const auto zeroFps = computeMediaRateTargets(1000000, 60, 0);
    require(zeroFps.meanBitrate == 60000000, "Zero-FPS guard meanBitrate mismatch");
    require(zeroFps.maxBitrate == 90000000, "Zero-FPS guard maxBitrate mismatch");
    require(zeroFps.bufferSizeBytes == 3750000, "Zero-FPS guard bufferSizeBytes mismatch");

    const auto lowClamp = computeMediaRateTargets(64000, 30, 60);
    require(lowClamp.meanBitrate == 64000, "Low clamp meanBitrate mismatch");
    require(lowClamp.maxBitrate == 96000, "Low clamp maxBitrate mismatch");
    require(lowClamp.bufferSizeBytes == 16384, "Low clamp bufferSizeBytes mismatch");

    const auto highClamp = computeMediaRateTargets(90000000, 60, 30);
    require(highClamp.meanBitrate == 100000000, "High clamp meanBitrate mismatch");
    require(highClamp.maxBitrate == 100000000, "High clamp maxBitrate mismatch");
    require(highClamp.bufferSizeBytes == 4194304, "High clamp bufferSizeBytes mismatch");
}
} // namespace

int main() {
    try {
        testNormalDelivery();
        testTimeoutReleasesSourceAndIgnoresLateCallback();
        testNoShutdownGenerator();
        testComputeMediaRateTargets();
        std::cout << "PASS: media events timeout cleanup, late callback safety, no-shutdown generator, rate targets\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
