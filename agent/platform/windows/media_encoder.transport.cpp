#include "media_encoder.transport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <codecapi.h>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <mferror.h>
#include <mftransform.h>
#include <mutex>
#include <optional>
#include <queue>
#include <stdexcept>
#include <strmif.h>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "media_events.transport.h"
#include "media_runtime.transport.h"

namespace ultraterimal::agent {
namespace {
using Microsoft::WRL::ComPtr;
void require(HRESULT result) {
    if (FAILED(result)) {
        throw std::system_error(static_cast<int>(result), std::system_category(), "Hardware video operation");
    }
}
HRESULT codecValue(ICodecAPI& codec, const GUID& property, ULONG value) {
    VARIANT setting{};
    setting.vt = VT_UI4;
    setting.ulVal = value;
    return codec.SetValue(&property, &setting);
}
HRESULT codecBool(ICodecAPI& codec, const GUID& property, bool value) {
    VARIANT setting{};
    setting.vt = VT_BOOL;
    setting.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
    return codec.SetValue(&property, &setting);
}
void tryCodecValue(ICodecAPI& codec, const GUID& property, ULONG value) {
    if (SUCCEEDED(codec.IsSupported(&property))) {
        (void)codecValue(codec, property, value);
    }
}
void tryCodecBool(ICodecAPI& codec, const GUID& property, bool value) {
    if (SUCCEEDED(codec.IsSupported(&property))) {
        (void)codecBool(codec, property, value);
    }
}

// MF owns callbacks until tracked input samples are released. No callback
// touches the encoder or D3D context; only an independently owned atomic slot.
class SurfaceRelease final : public IMFAsyncCallback {
  public:
    explicit SurfaceRelease(std::shared_ptr<std::atomic_bool> available) : available_(std::move(available)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** output) noexcept override {
        if (!output) {
            return E_POINTER;
        }
        *output = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IMFAsyncCallback)) {
            return E_NOINTERFACE;
        }
        *output = static_cast<IMFAsyncCallback*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const auto remaining = --references_;
        if (!remaining) {
            delete this;
        }
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE GetParameters(DWORD*, DWORD*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult*) noexcept override {
        available_->store(true, std::memory_order_release);
        return S_OK;
    }

  private:
    std::atomic<ULONG> references_{1};
    std::shared_ptr<std::atomic_bool> available_;
};

// All COM/MF objects are created, used, and released on one dedicated MTA thread
// so blocking-pool migration never violates COM apartment or shutdown rules.
class MediaThread {
  public:
    MediaThread() {
        thread_ = std::thread([this] { run(); });
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [this] { return initialized_; });
    }
    ~MediaThread() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }
    MediaThread(const MediaThread&) = delete;
    MediaThread& operator=(const MediaThread&) = delete;

    HRESULT status() const noexcept { return status_; }

    template <typename Fn>
    auto invoke(Fn&& fn) -> std::invoke_result_t<Fn&, MediaRuntime&> {
        using Result = std::invoke_result_t<Fn&, MediaRuntime&>;
        auto task = std::make_shared<std::packaged_task<Result(MediaRuntime&)>>(std::forward<Fn>(fn));
        auto future = task->get_future();
        {
            std::lock_guard lock(mutex_);
            if (stopping_ || !runtime_) {
                throw std::runtime_error("Media encoder thread unavailable");
            }
            tasks_.push([task](MediaRuntime& runtime) { (*task)(runtime); });
        }
        ready_.notify_one();
        return future.get();
    }

  private:
    void run() {
        MediaRuntime runtime;
        {
            std::lock_guard lock(mutex_);
            runtime_ = &runtime;
            status_ = runtime.status;
            initialized_ = true;
        }
        ready_.notify_all();
        while (true) {
            std::function<void(MediaRuntime&)> task;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
                if (stopping_ && tasks_.empty()) {
                    runtime_ = nullptr;
                    break;
                }
                task = std::move(tasks_.front());
                tasks_.pop();
            }
            task(runtime);
        }
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::queue<std::function<void(MediaRuntime&)>> tasks_;
    bool initialized_ = false;
    bool stopping_ = false;
    MediaRuntime* runtime_ = nullptr;
    HRESULT status_ = E_FAIL;
    std::thread thread_;
};

struct Candidates {
    IMFActivate** items = nullptr;
    UINT32 count = 0;
    void reset() noexcept {
        for (UINT32 index = 0; index < count; ++index) {
            if (items[index]) {
                items[index]->Release();
            }
        }
        CoTaskMemFree(items);
        items = nullptr;
        count = 0;
    }
    ~Candidates() { reset(); }
};

HRESULT enumerateHardwareEncoders(const MediaRuntime& runtime, ID3D11Device* device,
                                  const MFT_REGISTER_TYPE_INFO& inputInfo,
                                  const MFT_REGISTER_TYPE_INFO& outputInfo,
                                  Candidates& candidates) {
    if (device && runtime.enumerate2 && runtime.createAttributes) {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        ComPtr<IMFAttributes> attributes;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) &&
            SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetDesc(&desc)) &&
            SUCCEEDED(runtime.createAttributes(&attributes, 1)) &&
            SUCCEEDED(attributes->SetBlob(MFT_ENUM_ADAPTER_LUID,
                                          reinterpret_cast<const UINT8*>(&desc.AdapterLuid),
                                          sizeof(desc.AdapterLuid)))) {
            const HRESULT hr = runtime.enumerate2(
                MFT_CATEGORY_VIDEO_ENCODER,
                MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                &inputInfo,
                &outputInfo,
                attributes.Get(),
                &candidates.items,
                &candidates.count);
            if (SUCCEEDED(hr) && candidates.count > 0) {
                return hr;
            }
            candidates.reset();
        }
    }
    return runtime.enumerate(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
        &inputInfo,
        &outputInfo,
        &candidates.items,
        &candidates.count);
}

class GpuSurfacePool {
  public:
    class AcquiredSurface {
      public:
        AcquiredSurface(std::shared_ptr<std::atomic_bool> available,
                        ComPtr<IMFMediaBuffer> buffer,
                        IMFAsyncCallback* released) noexcept
            : available_(std::move(available)),
              buffer_(std::move(buffer)),
              released_(released) {}
        AcquiredSurface(AcquiredSurface&& other) noexcept
            : available_(std::move(other.available_)),
              buffer_(std::move(other.buffer_)),
              released_(std::exchange(other.released_, nullptr)),
              committed_(std::exchange(other.committed_, true)) {}
        AcquiredSurface& operator=(AcquiredSurface&&) = delete;
        AcquiredSurface(const AcquiredSurface&) = delete;
        AcquiredSurface& operator=(const AcquiredSurface&) = delete;
        ~AcquiredSurface() {
            if (!committed_ && available_) {
                available_->store(true, std::memory_order_release);
            }
        }

        IMFMediaBuffer* buffer() const noexcept { return buffer_.Get(); }
        IMFAsyncCallback* released() const noexcept { return released_; }
        void commit() noexcept { committed_ = true; }

      private:
        std::shared_ptr<std::atomic_bool> available_;
        ComPtr<IMFMediaBuffer> buffer_;
        IMFAsyncCallback* released_ = nullptr;
        bool committed_ = false;
    };

    GpuSurfacePool(MediaRuntime& runtime, ComPtr<ID3D11Device> device, const MediaEncoderConfig& config)
        : config_(config), device_(std::move(device)) {
        if (!device_ || !runtime.prepareVideoSamples()) {
            require(E_NOTIMPL);
        }
        UINT token = 0;
        require(runtime.createDeviceManager(&token, &deviceManager_));
        require(deviceManager_->ResetDevice(device_.Get(), token));
        ComPtr<ID3D10Multithread> multithread;
        require(device_.As(&multithread));
        multithread->SetMultithreadProtected(TRUE);
        require(device_.As(&videoDevice_));
        ComPtr<ID3D11DeviceContext> context;
        device_->GetImmediateContext(&context);
        require(context.As(&videoContext_));

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = content.OutputFrameRate = {config_.framesPerSecond, 1};
        content.InputWidth = content.OutputWidth = config_.width;
        content.InputHeight = content.OutputHeight = config_.height;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        require(videoDevice_->CreateVideoProcessorEnumerator(&content, &processorEnumerator_));
        UINT inputSupport = 0, outputSupport = 0;
        require(processorEnumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &inputSupport));
        require(processorEnumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &outputSupport));
        if (!(inputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) || !(outputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
            require(E_NOTIMPL);
        }
        require(videoDevice_->CreateVideoProcessor(processorEnumerator_.Get(), 0, &processor_));
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputColor{}, outputColor{};
        inputColor.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        outputColor.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        // Full RGB -> BT.601 limited NV12, matching the CPU and stream metadata.
        videoContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &inputColor);
        videoContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &outputColor);
        videoContext_->VideoProcessorSetStreamFrameFormat(processor_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

        D3D11_TEXTURE2D_DESC description{};
        description.Width = config_.width;
        description.Height = config_.height;
        description.MipLevels = description.ArraySize = 1;
        description.Format = DXGI_FORMAT_NV12;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_RENDER_TARGET;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        for (auto& surface : surfaces_) {
            require(device_->CreateTexture2D(&description, nullptr, &surface.texture));
            require(videoDevice_->CreateVideoProcessorOutputView(surface.texture.Get(), processorEnumerator_.Get(), &view, &surface.view));
            auto callback = std::make_unique<SurfaceRelease>(surface.available);
            surface.released.Attach(callback.release());
        }
    }

    IMFDXGIDeviceManager* deviceManager() const noexcept { return deviceManager_.Get(); }

    std::expected<AcquiredSurface, HRESULT> acquire(MediaRuntime& runtime, ID3D11Texture2D* bgra) {
        if (!bgra) {
            return std::unexpected(E_INVALIDARG);
        }
        D3D11_TEXTURE2D_DESC description{};
        bgra->GetDesc(&description);
        ComPtr<ID3D11Device> sourceDevice;
        bgra->GetDevice(&sourceDevice);
        if (description.Width != config_.width || description.Height != config_.height || description.Format != DXGI_FORMAT_B8G8R8A8_UNORM || sourceDevice.Get() != device_.Get()) {
            return std::unexpected(E_INVALIDARG);
        }
        for (auto& surface : surfaces_) {
            if (!surface.available->exchange(false, std::memory_order_acquire)) {
                continue;
            }
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDescription{};
            inputDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11VideoProcessorInputView> view;
            HRESULT status = videoDevice_->CreateVideoProcessorInputView(bgra, processorEnumerator_.Get(), &inputDescription, &view);
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = view.Get();
            if (SUCCEEDED(status)) {
                status = videoContext_->VideoProcessorBlt(processor_.Get(), surface.view.Get(), 0, 1, &stream);
            }
            ComPtr<IMFMediaBuffer> buffer;
            if (SUCCEEDED(status)) {
                status = runtime.createSurfaceBuffer(__uuidof(ID3D11Texture2D), surface.texture.Get(), 0, FALSE, &buffer);
            }
            if (SUCCEEDED(status)) {
                status = buffer->SetCurrentLength(config_.width * config_.height * 3 / 2);
            }
            if (FAILED(status)) {
                surface.available->store(true, std::memory_order_release);
                return std::unexpected(status);
            }
            return AcquiredSurface(surface.available, std::move(buffer), surface.released.Get());
        }
        return std::unexpected(MF_E_NOTACCEPTING); // Bounded pool, never overwrite a live MFT input.
    }

  private:
    struct Surface {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11VideoProcessorOutputView> view;
        std::shared_ptr<std::atomic_bool> available = std::make_shared<std::atomic_bool>(true);
        ComPtr<IMFAsyncCallback> released;
    };

    MediaEncoderConfig config_;
    ComPtr<ID3D11Device> device_;
    ComPtr<IMFDXGIDeviceManager> deviceManager_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> processorEnumerator_;
    ComPtr<ID3D11VideoProcessor> processor_;
    std::array<Surface, 4> surfaces_;
};

struct ActivationOwner {
    ComPtr<IMFActivate> handle;
    ~ActivationOwner() {
        if (handle) {
            handle->ShutdownObject();
        }
    }
};

class MftPipeline {
  public:
    MftPipeline(MediaRuntime& runtime, IMFActivate& candidate, const MediaEncoderConfig& config, ComPtr<ID3D11Device> device)
        : config_(config), nominalFramesPerSecond_(config.framesPerSecond) {
        const GUID format = MFVideoFormat_H264;
        require(candidate.ActivateObject(IID_PPV_ARGS(&transform_)));
        activation_.handle = &candidate;
        ComPtr<IMFAttributes> attributes;
        require(transform_->GetAttributes(&attributes));
        require(attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE));
        require(attributes->SetUINT32(MF_LOW_LATENCY, TRUE));
        if (device) {
            UINT32 aware = 0;
            require(attributes->GetUINT32(MF_SA_D3D11_AWARE, &aware));
            if (!aware) {
                require(E_NOTIMPL);
            }
            gpuPool_ = std::make_unique<GpuSurfacePool>(runtime, std::move(device), config_);
            require(transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(gpuPool_->deviceManager())));
        }
        require(transform_.As(&codec_));
        require(codec_->IsSupported(&CODECAPI_AVEncVideoForceKeyFrame));
        if (SUCCEEDED(codec_->IsSupported(&CODECAPI_AVEncMPVDefaultBPictureCount))) {
            require(codecValue(*codec_.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0));
        }
        tryCodecBool(*codec_.Get(), CODECAPI_AVEncCommonLowLatency, true);
        if (SUCCEEDED(codec_->IsSupported(&CODECAPI_AVEncCommonRateControlMode))) {
            if (FAILED(codecValue(*codec_.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR))) {
                (void)codecValue(*codec_.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
            }
        }
        DWORD inputs = 0, outputs = 0;
        require(transform_->GetStreamCount(&inputs, &outputs));
        if (inputs != 1 || outputs != 1) {
            throw std::runtime_error("Unsupported hardware stream topology");
        }
        const auto ids = transform_->GetStreamIDs(1, &inputId_, 1, &outputId_);
        if (ids != E_NOTIMPL) {
            require(ids);
        }
        ComPtr<IMFMediaType> output, input;
        require(runtime.createType(&output));
        require(output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        require(output->SetGUID(MF_MT_SUBTYPE, format));
        require(output->SetUINT32(MF_MT_AVG_BITRATE, config_.bitrate));
        const auto profile = static_cast<UINT32>(eAVEncH264VProfile_Base);
        require(output->SetUINT32(MF_MT_MPEG2_PROFILE, profile));
        require(output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        require(output->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));
        require(output->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601));
        require(output->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
        require(output->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB));
        require(MFSetAttributeSize(output.Get(), MF_MT_FRAME_SIZE, config_.width, config_.height));
        require(MFSetAttributeRatio(output.Get(), MF_MT_FRAME_RATE, config_.framesPerSecond, 1));
        require(MFSetAttributeRatio(output.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
        require(transform_->SetOutputType(outputId_, output.Get(), 0));
        require(runtime.createType(&input));
        require(output->CopyAllItems(input.Get()));
        require(input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
        require(input->DeleteItem(MF_MT_AVG_BITRATE));
        require(input->DeleteItem(MF_MT_MPEG2_PROFILE));
        require(transform_->SetInputType(inputId_, input.Get(), 0));
        const auto targets = computeMediaRateTargets(config_.bitrate, nominalFramesPerSecond_, config_.framesPerSecond);
        tryCodecValue(*codec_.Get(), CODECAPI_AVEncCommonMeanBitRate, targets.meanBitrate);
        tryCodecValue(*codec_.Get(), CODECAPI_AVEncCommonMaxBitRate, targets.maxBitrate);
        tryCodecValue(*codec_.Get(), CODECAPI_AVEncCommonBufferSize, targets.bufferSizeBytes);
        tryCodecValue(*codec_.Get(), CODECAPI_AVEncMPVGOPSize, 3000);
        ComPtr<IMFMediaEventGenerator> source;
        require(transform_.As(&source));
        events_ = std::make_unique<MediaEvents>(source.Get());
        require(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
        require(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    }

    bool gpu() const noexcept { return gpuPool_ != nullptr; }

    std::expected<void, HRESULT> setRate(std::uint32_t framesPerSecond, std::uint32_t bitrate) {
        if (failed_ || !framesPerSecond || framesPerSecond > 120 || bitrate < 64000 || bitrate > 100000000) {
            return std::unexpected(E_INVALIDARG);
        }
        const auto nextTargets = computeMediaRateTargets(bitrate, nominalFramesPerSecond_, framesPerSecond);
        const auto previousTargets = computeMediaRateTargets(config_.bitrate, nominalFramesPerSecond_, config_.framesPerSecond);
        if (nextTargets.meanBitrate != previousTargets.meanBitrate) {
            const auto result = codecValue(*codec_.Get(), CODECAPI_AVEncCommonMeanBitRate, nextTargets.meanBitrate);
            if (FAILED(result)) {
                failed_ = true;
                return std::unexpected(result);
            }
            tryCodecValue(*codec_.Get(), CODECAPI_AVEncCommonMaxBitRate, nextTargets.maxBitrate);
            tryCodecValue(*codec_.Get(), CODECAPI_AVEncCommonBufferSize, nextTargets.bufferSizeBytes);
        }
        config_.framesPerSecond = framesPerSecond;
        config_.bitrate = bitrate;
        return {};
    }

    std::expected<MediaEncodedFrame, HRESULT> encodeBuffer(MediaRuntime& runtime, IMFMediaBuffer* buffer, std::uint64_t timestampMicroseconds, bool forceKeyFrame, GpuSurfacePool::AcquiredSurface* surface = nullptr) {
        if (failed_ || !buffer || timestampMicroseconds > static_cast<std::uint64_t>(std::numeric_limits<LONGLONG>::max()) / 10 ||
            (lastTimestamp_ && timestampMicroseconds <= *lastTimestamp_)) {
            return std::unexpected(E_INVALIDARG);
        }
        try {
            forceKeyFrame = forceKeyFrame || refreshRequired_;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
            while (!inputCredits_) {
                if (nextEvent(deadline) == METransformHaveOutput) {
                    require(E_UNEXPECTED);
                }
            }
            if (forceKeyFrame) {
                require(codecValue(*codec_.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1));
            }
            IMFAsyncCallback* released = surface ? surface->released() : nullptr;
            ComPtr<IMFSample> input;
            require(released ? runtime.createVideoSample(nullptr, &input) : runtime.createSample(&input));
            if (released) {
                ComPtr<IMFTrackedSample> tracked;
                require(input.As(&tracked));
                require(tracked->SetAllocator(released, nullptr));
            }
            BYTE* data = nullptr;
            require(input->AddBuffer(buffer));
            require(input->SetSampleTime(static_cast<LONGLONG>(timestampMicroseconds * 10)));
            require(input->SetSampleDuration(10000000 / config_.framesPerSecond));
            require(transform_->ProcessInput(inputId_, input.Get(), 0));
            if (surface) {
                surface->commit();
            }
            --inputCredits_;
            lastTimestamp_ = timestampMicroseconds;
            ComPtr<IMFSample> sample;
            for (int changes = 0; changes < 3; ++changes) {
                while (nextEvent(deadline) != METransformHaveOutput) {
                }
                MFT_OUTPUT_STREAM_INFO info{};
                require(transform_->GetOutputStreamInfo(outputId_, &info));
                const bool mftProvides = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                ComPtr<IMFSample> callerSample;
                if (!mftProvides) {
                    const auto outSize = std::max<DWORD>(info.cbSize, 1024u * 1024u);
                    bool reusable = false;
                    if (callerSample_ && callerOutBuffer_ && callerOutSize_ >= outSize) {
                        callerSample_->AddRef();
                        const ULONG sampleRefs = callerSample_->Release();
                        callerOutBuffer_->AddRef();
                        const ULONG bufferRefs = callerOutBuffer_->Release();
                        reusable = (sampleRefs == 1 && bufferRefs == 1);
                    }
                    if (!reusable) {
                        callerSample_.Reset();
                        callerOutBuffer_.Reset();
                        callerOutSize_ = 0;
                        require(runtime.createSample(&callerSample_));
                        require(runtime.createBuffer(outSize, &callerOutBuffer_));
                        require(callerSample_->AddBuffer(callerOutBuffer_.Get()));
                        callerOutSize_ = outSize;
                    } else {
                        require(callerOutBuffer_->SetCurrentLength(0));
                    }
                    callerSample = callerSample_;
                }
                MFT_OUTPUT_DATA_BUFFER output{};
                output.dwStreamID = outputId_;
                output.pSample = callerSample.Get();
                DWORD status = 0;
                const auto produced = transform_->ProcessOutput(0, 1, &output, &status);
                ComPtr<IMFCollection> eventsCollection;
                eventsCollection.Attach(output.pEvents);
                if (mftProvides) {
                    sample.Attach(output.pSample);
                } else if (output.pSample && output.pSample != callerSample.Get()) {
                    sample.Attach(output.pSample);
                } else {
                    sample = callerSample;
                }
                if (produced == MF_E_TRANSFORM_STREAM_CHANGE && changes < 2) {
                    sample.Reset();
                    ComPtr<IMFMediaType> negotiated;
                    require(transform_->GetOutputAvailableType(outputId_, 0, &negotiated));
                    require(transform_->SetOutputType(outputId_, negotiated.Get(), 0));
                    continue;
                }
                require(produced);
                break;
            }
            if (!sample) {
                require(E_UNEXPECTED);
            }
            LONGLONG sampleTime = 0;
            require(sample->GetSampleTime(&sampleTime));
            if (sampleTime != static_cast<LONGLONG>(timestampMicroseconds * 10)) {
                require(E_UNEXPECTED); // No reordered or delayed frame may masquerade as current pixels.
            }
            ComPtr<IMFMediaBuffer> encoded;
            require(sample->ConvertToContiguousBuffer(&encoded));
            DWORD length = 0;
            require(encoded->GetCurrentLength(&length));
            if (!length || length > 16 * 1024 * 1024) {
                require(E_UNEXPECTED);
            }
            MediaEncodedFrame frame{{}, timestampMicroseconds, false};
            require(encoded->Lock(&data, nullptr, nullptr));
            struct UnlockGuard {
                IMFMediaBuffer* buffer = nullptr;
                ~UnlockGuard() {
                    if (buffer) {
                        (void)buffer->Unlock();
                    }
                }
            } unlockGuard{encoded.Get()};
            frame.bytes.resize_and_overwrite(length, [data, length](char* dst, std::size_t) noexcept {
                std::memcpy(dst, data, length);
                return length;
            });
            unlockGuard.buffer = nullptr;
            require(encoded->Unlock());
            UINT32 clean = 0;
            sample->GetUINT32(MFSampleExtension_CleanPoint, &clean);
            frame.keyFrame = clean != 0;
            if (forceKeyFrame && !frame.keyFrame) {
                require(E_UNEXPECTED);
            }
            refreshRequired_ = false;
            return frame;
        } catch (const std::system_error& error) {
            failed_ = true;
            if (events_) {
                events_->stop();
            }
            return std::unexpected(static_cast<HRESULT>(error.code().value()));
        } catch (const std::exception&) {
            failed_ = true;
            if (events_) {
                events_->stop();
            }
            return std::unexpected(E_FAIL);
        }
    }

    std::expected<MediaEncodedFrame, HRESULT> encodeTexture(MediaRuntime& runtime, ID3D11Texture2D* bgra, std::uint64_t timestampMicroseconds, bool forceKeyFrame) {
        if (!gpuPool_ || failed_ || timestampMicroseconds > static_cast<std::uint64_t>(std::numeric_limits<LONGLONG>::max()) / 10 ||
            (lastTimestamp_ && timestampMicroseconds <= *lastTimestamp_)) {
            return std::unexpected(E_INVALIDARG);
        }
        auto acquired = gpuPool_->acquire(runtime, bgra);
        if (!acquired) {
            return std::unexpected(acquired.error());
        }
        return encodeBuffer(runtime, acquired->buffer(), timestampMicroseconds, forceKeyFrame, &*acquired);
    }

  private:
    MediaEventType nextEvent(std::chrono::steady_clock::time_point deadline) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            require(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        }
        auto received = events_->next(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
        require(received ? S_OK : received.error());
        HRESULT status = S_OK;
        require((*received)->GetStatus(&status));
        require(status);
        MediaEventType type;
        require((*received)->GetType(&type));
        if (type == METransformNeedInput) {
            if (++inputCredits_ > 16) {
                require(E_UNEXPECTED);
            }
        }
        return type;
    }

    // Declaration order preserves reverse destruction order:
    // events_ -> codec_ -> transform_ -> activation_ (ShutdownObject) -> gpuPool_.
    MediaEncoderConfig config_;
    std::uint32_t nominalFramesPerSecond_;
    std::unique_ptr<GpuSurfacePool> gpuPool_;
    ActivationOwner activation_;
    ComPtr<IMFTransform> transform_;
    ComPtr<ICodecAPI> codec_;
    ComPtr<IMFSample> callerSample_;
    ComPtr<IMFMediaBuffer> callerOutBuffer_;
    DWORD callerOutSize_ = 0;
    std::unique_ptr<MediaEvents> events_;
    DWORD inputId_ = 0, outputId_ = 0;
    unsigned inputCredits_ = 0;
    std::optional<std::uint64_t> lastTimestamp_;
    bool failed_ = false;
    bool refreshRequired_ = true;
};
} // namespace

MediaRateTargets computeMediaRateTargets(std::uint32_t bitrate, std::uint32_t nominalFramesPerSecond, std::uint32_t framesPerSecond) noexcept {
    const auto safeNominal = std::max<std::uint32_t>(1, nominalFramesPerSecond);
    const auto safeFps = std::max<std::uint32_t>(1, framesPerSecond);
    // MF_MT_FRAME_RATE is fixed while streaming and the MFT budgets bytes per
    // nominal picture. Scale its mean so every actual picture keeps bitrate / FPS.
    const auto mean = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(static_cast<std::uint64_t>(bitrate) * safeNominal / safeFps, 64000, 100000000));
    const auto peak = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(static_cast<std::uint64_t>(mean) * 3 / 2, mean, 100000000));
    const auto buffer = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(mean / 16, 16384, 4194304));
    return {mean, peak, buffer};
}

struct MediaEncoder::State {
    MediaThread thread;
    MediaEncoderConfig config;
    bool gpuActive = false;
    ComPtr<ID3D11Device> device;
    std::unique_ptr<MftPipeline> pipeline;
    ComPtr<IMFMediaBuffer> cpuInputBuffer;
    DWORD cpuInputBufferSize = 0;

    explicit State(MediaEncoderConfig settings, ID3D11Device* graphicsDevice) : config(settings), device(graphicsDevice) {
        if (settings.width < 16 || settings.height < 16 || settings.width % 2 || settings.height % 2 ||
            settings.width > 4096 || settings.height > 4096 || static_cast<std::uint64_t>(settings.width) * settings.height > 4096 * 2160 || !settings.framesPerSecond || settings.framesPerSecond > 120 ||
            settings.bitrate < 64000 || settings.bitrate > 100000000) {
            throw std::invalid_argument("Invalid hardware encoder configuration");
        }
        require(thread.status());
    }
    ~State() {
        try {
            thread.invoke([this](MediaRuntime&) {
                pipeline.reset();
                cpuInputBuffer.Reset();
                cpuInputBufferSize = 0;
                device.Reset();
            });
        } catch (...) {
        }
    }
    void initialize(MediaRuntime& runtime) {
        const MFT_REGISTER_TYPE_INFO inputInfo{MFMediaType_Video, MFVideoFormat_NV12};
        const MFT_REGISTER_TYPE_INFO outputInfo{MFMediaType_Video, MFVideoFormat_H264};
        Candidates candidates;
        require(enumerateHardwareEncoders(runtime, device.Get(), inputInfo, outputInfo, candidates));
        for (UINT32 index = 0; index < candidates.count; ++index) {
            if (!candidates.items[index]) {
                continue;
            }
            try {
                pipeline = std::make_unique<MftPipeline>(runtime, *candidates.items[index], config, device);
                gpuActive = pipeline->gpu();
                return;
            } catch (...) {
                pipeline.reset();
            }
        }
        throw std::runtime_error("No compatible hardware encoder available");
    }
};

MediaEncoder::MediaEncoder(MediaEncoderConfig config, ID3D11Device* device) : state_(std::make_unique<State>(config, device)) {
    state_->thread.invoke([this](MediaRuntime& runtime) { state_->initialize(runtime); });
}
MediaEncoder::~MediaEncoder() = default;
bool MediaEncoder::gpu() const { return state_->gpuActive; }
std::expected<void, HRESULT> MediaEncoder::setRate(std::uint32_t framesPerSecond, std::uint32_t bitrate) {
    return state_->thread.invoke([this, framesPerSecond, bitrate](MediaRuntime&) -> std::expected<void, HRESULT> {
        return state_->pipeline->setRate(framesPerSecond, bitrate);
    });
}
std::expected<MediaEncodedFrame, HRESULT> MediaEncoder::encode(std::span<const std::uint8_t> nv12, std::uint64_t timestampMicroseconds, bool forceKeyFrame) {
    return state_->thread.invoke([this, nv12, timestampMicroseconds, forceKeyFrame](MediaRuntime& runtime) -> std::expected<MediaEncodedFrame, HRESULT> {
        auto& state = *state_;
        if (nv12.size() != static_cast<std::size_t>(state.config.width) * state.config.height * 3 / 2 || state.gpuActive) {
            return std::unexpected(E_INVALIDARG);
        }
        const auto size = static_cast<DWORD>(nv12.size());
        bool reusable = false;
        if (state.cpuInputBuffer && state.cpuInputBufferSize == size) {
            state.cpuInputBuffer->AddRef();
            reusable = state.cpuInputBuffer->Release() == 1;
        }
        HRESULT status = S_OK;
        if (!reusable) {
            state.cpuInputBuffer.Reset();
            state.cpuInputBufferSize = 0;
            status = runtime.createBuffer(size, &state.cpuInputBuffer);
            if (SUCCEEDED(status)) {
                state.cpuInputBufferSize = size;
            }
        }
        BYTE* data = nullptr;
        if (SUCCEEDED(status)) {
            status = state.cpuInputBuffer->Lock(&data, nullptr, nullptr);
        }
        if (FAILED(status)) {
            return std::unexpected(status);
        }
        std::memcpy(data, nv12.data(), size);
        status = state.cpuInputBuffer->Unlock();
        if (SUCCEEDED(status)) {
            status = state.cpuInputBuffer->SetCurrentLength(size);
        }
        if (FAILED(status)) {
            return std::unexpected(status);
        }
        return state.pipeline->encodeBuffer(runtime, state.cpuInputBuffer.Get(), timestampMicroseconds, forceKeyFrame);
    });
}
std::expected<MediaEncodedFrame, HRESULT> MediaEncoder::encodeTexture(ID3D11Texture2D* bgra, std::uint64_t timestampMicroseconds, bool forceKeyFrame) {
    return state_->thread.invoke([this, bgra, timestampMicroseconds, forceKeyFrame](MediaRuntime& runtime) -> std::expected<MediaEncodedFrame, HRESULT> {
        return state_->pipeline->encodeTexture(runtime, bgra, timestampMicroseconds, forceKeyFrame);
    });
}
} // namespace ultraterimal::agent
