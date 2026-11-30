#include "audio_capture.transport.h"

// clang-format off
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <wrl/client.h>
// clang-format on

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include "features/desktop/audio.protocol.h"

namespace ultraterimal::agent {
namespace {

using Microsoft::WRL::ComPtr;

class NotificationClient final : public IMMNotificationClient {
  public:
    explicit NotificationClient(HANDLE sourceEvent) noexcept {
        if (sourceEvent) {
            (void)DuplicateHandle(GetCurrentProcess(), sourceEvent, GetCurrentProcess(), &changedEvent_, 0, FALSE, DUPLICATE_SAME_ACCESS);
        }
    }
    ~NotificationClient() {
        if (changedEvent_) {
            CloseHandle(changedEvent_);
            changedEvent_ = nullptr;
        }
    }

    void setWatchedEndpointId(std::wstring id) {
        std::lock_guard lock(mutex_);
        watchedId_ = std::move(id);
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const ULONG remaining = --refCount_;
        if (remaining == 0) {
            delete this;
        }
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) noexcept override {
        if (!object) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *object = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR deviceId, DWORD) noexcept override {
        bool relevant = true;
        if (deviceId) {
            std::lock_guard lock(mutex_);
            if (!watchedId_.empty()) {
                relevant = (watchedId_ == deviceId);
            }
        }
        if (relevant && changedEvent_) {
            SetEvent(changedEvent_);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR deviceId) noexcept override {
        return OnDeviceStateChanged(deviceId, 0);
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) noexcept override {
        if (flow == eRender && role == eConsole && changedEvent_) {
            SetEvent(changedEvent_);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) noexcept override { return S_OK; }

  private:
    std::atomic<ULONG> refCount_{1};
    HANDLE changedEvent_ = nullptr;
    std::mutex mutex_;
    std::wstring watchedId_;
};

bool parseWaveFormat(const WAVEFORMATEX* wave, AudioPcmFormat& out) noexcept {
    if (!wave || wave->nSamplesPerSec == 0 || wave->nChannels == 0 || wave->nChannels > 16) {
        return false;
    }
    out.sampleRate = wave->nSamplesPerSec;
    out.channels = wave->nChannels;
    if (wave->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wave->wBitsPerSample == 32 && wave->nBlockAlign == wave->nChannels * 4) {
        out.bitsPerSample = 32;
        out.isFloat = true;
        return true;
    }
    if (wave->wFormatTag == WAVE_FORMAT_PCM && wave->wBitsPerSample == 16 && wave->nBlockAlign == wave->nChannels * 2) {
        out.bitsPerSample = 16;
        out.isFloat = false;
        return true;
    }
    if (wave->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wave->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wave);
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && wave->wBitsPerSample == 32 && wave->nBlockAlign == wave->nChannels * 4) {
            out.bitsPerSample = 32;
            out.isFloat = true;
            return true;
        }
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) && wave->wBitsPerSample == 16 && wave->nBlockAlign == wave->nChannels * 2) {
            out.bitsPerSample = 16;
            out.isFloat = false;
            return true;
        }
    }
    return false;
}

} // namespace

struct WindowsAudioCapture::State {
    HANDLE changedEvent = nullptr;
    HANDLE sampleReadyEvent = nullptr;
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<NotificationClient> notifications;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    AudioPcmFormat format{};
    AudioResampler resampler;
    bool started = false;
    bool eventCallbackActive = false;

    State() {
        changedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        sampleReadyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ensureEnumerator();
    }

    ~State() {
        closeEndpoint();
        if (enumerator && notifications) {
            (void)enumerator->UnregisterEndpointNotificationCallback(notifications.Get());
        }
        notifications.Reset();
        enumerator.Reset();
        if (sampleReadyEvent) {
            CloseHandle(sampleReadyEvent);
            sampleReadyEvent = nullptr;
        }
        if (changedEvent) {
            CloseHandle(changedEvent);
            changedEvent = nullptr;
        }
    }

    bool ensureEnumerator() {
        if (enumerator) {
            return true;
        }
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) || !enumerator) {
            enumerator.Reset();
            return false;
        }
        if (changedEvent) {
            notifications.Attach(new NotificationClient(changedEvent));
            if (FAILED(enumerator->RegisterEndpointNotificationCallback(notifications.Get()))) {
                notifications.Reset();
            }
        }
        return true;
    }

    void closeEndpoint() noexcept {
        if (client && started) {
            (void)client->Stop();
        }
        started = false;
        eventCallbackActive = false;
        resampler.reset();
        if (notifications) {
            notifications->setWatchedEndpointId({});
        }
        capture.Reset();
        client.Reset();
        device.Reset();
    }
};

WindowsAudioCapture::WindowsAudioCapture() : state_(std::make_unique<State>()) {}
WindowsAudioCapture::~WindowsAudioCapture() = default;

bool WindowsAudioCapture::openDefaultEndpoint() {
    closeEndpoint();
    if (!state_->ensureEnumerator()) {
        return false;
    }
    ComPtr<IMMDevice> device;
    if (FAILED(state_->enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) || !device) {
        return false;
    }
    ComPtr<IAudioClient> client;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()))) || !client) {
        return false;
    }

    WAVEFORMATEXTENSIBLE desired{};
    desired.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    desired.Format.nChannels = static_cast<WORD>(kAudioChannels);
    desired.Format.nSamplesPerSec = kAudioSampleRate;
    desired.Format.wBitsPerSample = 32;
    desired.Format.nBlockAlign = static_cast<WORD>(kAudioChannels * 4);
    desired.Format.nAvgBytesPerSec = kAudioSampleRate * desired.Format.nBlockAlign;
    desired.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    desired.Samples.wValidBitsPerSample = 32;
    desired.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    desired.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    constexpr REFERENCE_TIME kBufferDuration = 400000; // 40 ms
    const auto initializeClient = [&](DWORD baseFlags, const WAVEFORMATEX* fmt) -> bool {
        if (state_->sampleReadyEvent) {
            HRESULT eventHr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, baseFlags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, kBufferDuration, 0, fmt, nullptr);
            if (SUCCEEDED(eventHr)) {
                if (SUCCEEDED(client->SetEventHandle(state_->sampleReadyEvent))) {
                    state_->eventCallbackActive = true;
                    return true;
                }
            }
            client.Reset();
            if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()))) || !client) {
                return false;
            }
        }
        state_->eventCallbackActive = false;
        return SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, baseFlags, kBufferDuration, 0, fmt, nullptr));
    };

    AudioPcmFormat format{};
    const DWORD convertFlags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (initializeClient(convertFlags, &desired.Format)) {
        format = {kAudioSampleRate, static_cast<std::uint16_t>(kAudioChannels), 32, true};
    } else {
        if (!client) {
            return false;
        }
        WAVEFORMATEX* mixFormat = nullptr;
        if (FAILED(client->GetMixFormat(&mixFormat)) || !mixFormat) {
            return false;
        }
        struct MixGuard {
            WAVEFORMATEX* ptr;
            ~MixGuard() { CoTaskMemFree(ptr); }
        } mixGuard{mixFormat};
        if (!parseWaveFormat(mixFormat, format)) {
            return false;
        }
        if (!initializeClient(AUDCLNT_STREAMFLAGS_LOOPBACK, mixFormat)) {
            return false;
        }
    }

    ComPtr<IAudioCaptureClient> capture;
    if (FAILED(client->GetService(IID_PPV_ARGS(&capture))) || !capture) {
        return false;
    }
    if (FAILED(client->Start())) {
        return false;
    }
    if (state_->notifications) {
        LPWSTR rawId = nullptr;
        if (SUCCEEDED(device->GetId(&rawId)) && rawId) {
            struct IdGuard {
                LPWSTR ptr;
                ~IdGuard() { CoTaskMemFree(ptr); }
            } idGuard{rawId};
            state_->notifications->setWatchedEndpointId(rawId);
        }
    }
    state_->resampler.reset();
    state_->device = std::move(device);
    state_->client = std::move(client);
    state_->capture = std::move(capture);
    state_->format = format;
    state_->started = true;
    return true;
}

bool WindowsAudioCapture::readAvailable(std::vector<float>& outStereo48k) {
    if (!state_->capture) {
        return false;
    }
    for (;;) {
        UINT32 packetFrames = 0;
        HRESULT hr = state_->capture->GetNextPacketSize(&packetFrames);
        if (FAILED(hr)) {
            return false;
        }
        if (packetFrames == 0) {
            return true;
        }
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        hr = state_->capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) {
            return true;
        }
        if (FAILED(hr)) {
            return false;
        }
        struct ReleaseGuard {
            IAudioCaptureClient* capture;
            UINT32 frames;
            ~ReleaseGuard() { (void)capture->ReleaseBuffer(frames); }
        } guard{state_->capture.Get(), frames};
        if (frames > 0) {
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                state_->resampler.processSilence(frames, state_->format.sampleRate, outStereo48k);
            } else {
                const std::size_t frameStride = static_cast<std::size_t>(state_->format.channels) * (state_->format.bitsPerSample / 8);
                const std::size_t bytes = static_cast<std::size_t>(frames) * frameStride;
                if (!state_->resampler.process({data, bytes}, state_->format, outStereo48k)) {
                    return false;
                }
            }
        }
    }
}

void WindowsAudioCapture::closeEndpoint() noexcept { state_->closeEndpoint(); }
bool WindowsAudioCapture::isOpen() const noexcept { return state_->capture != nullptr; }
void* WindowsAudioCapture::deviceChangeHandle() const noexcept { return state_->changedEvent; }
void* WindowsAudioCapture::sampleReadyHandle() const noexcept { return state_->eventCallbackActive ? state_->sampleReadyEvent : nullptr; }
void WindowsAudioCapture::resetDeviceChangeEvent() noexcept {
    if (state_->changedEvent) {
        ResetEvent(state_->changedEvent);
    }
}

} // namespace ultraterimal::agent
