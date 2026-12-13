#include "WasapiExclusiveSink.h"
#include "NativeRenderGateProxy.h"
#include "../AudioErrors.h"

#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propsys.h>

#include <algorithm>
#include <cstring>
#include <new>

namespace ammod::audio_v2 {
namespace {

constexpr REFERENCE_TIME kReferenceTimePerSecond = 10000000;
constexpr REFERENCE_TIME kDefaultPeriod = 200000; // 20 ms
constexpr ULONGLONG kDeviceInUseRetryBudgetMs = 450;

class ScopedComInit final {
public:
    ScopedComInit() noexcept {
        hr_ = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized_ = (hr_ == S_OK || hr_ == S_FALSE);
    }
    ~ScopedComInit() {
        if (initialized_) CoUninitialize();
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

    HRESULT Result() const noexcept { return hr_; }
    bool Usable() const noexcept { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }

private:
    HRESULT hr_{E_FAIL};
    bool initialized_{};
};

void Release(IUnknown*& value) noexcept {
    if (value) value->Release();
    value = nullptr;
}

template <typename T>
void Release(T*& value) noexcept {
    if (value) value->Release();
    value = nullptr;
}

REFERENCE_TIME PeriodForFrames(std::uint32_t frames, std::uint32_t sampleRate) noexcept {
    if (!frames || !sampleRate) return kDefaultPeriod;
    return static_cast<REFERENCE_TIME>(
        (static_cast<std::uint64_t>(frames) * kReferenceTimePerSecond + sampleRate / 2u) /
        sampleRate);
}

} // namespace

WasapiExclusiveSink::~WasapiExclusiveSink() {
    Close();
}

bool WasapiExclusiveSink::IsRenderThreadAlive() const noexcept {
    return renderThread_ != nullptr && WaitForSingleObject(renderThread_, 0) == WAIT_TIMEOUT;
}

bool WasapiExclusiveSink::MatchesActiveFormatCandidate(
    const WasapiSinkConfig& config) const noexcept {
    if (activeFormat_.sampleRate != config.format.sampleRate ||
        activeFormat_.channels != config.format.channels ||
        activeFormat_.encoding != config.format.encoding ||
        config_.periodFrames != config.periodFrames) {
        return false;
    }
    const auto candidateCount = config.formatCandidateCount == 0
        ? 1u : config.formatCandidateCount;
    for (std::uint32_t index = 0; index < candidateCount && index < kMaxFormatCandidates; ++index) {
        const auto& candidate = config.formatCandidateCount == 0
            ? config.format : config.formatCandidates[index];
        if (activeFormat_.validBits == candidate.validBits &&
            activeFormat_.containerBits == candidate.containerBits) {
            return true;
        }
    }
    return false;
}

bool WasapiExclusiveSink::MatchesResolvedEndpoint(
    const std::wstring& requestedEndpointId) const noexcept {
    if (endpointId_.empty()) return false;
    if (!requestedEndpointId.empty()) {
        return endpointId_ == requestedEndpointId;
    }
    if (!enumerator_) return false;
    IMMDevice* defaultDevice{};
    if (FAILED(enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &defaultDevice)) ||
        !defaultDevice) {
        return false;
    }
    LPWSTR devId{};
    bool matches = false;
    if (SUCCEEDED(defaultDevice->GetId(&devId)) && devId) {
        matches = (endpointId_ == devId);
        CoTaskMemFree(devId);
    }
    defaultDevice->Release();
    return matches;
}

bool WasapiExclusiveSink::CanReuseRunning(const WasapiSinkConfig& config) const noexcept {
    return state_.load(std::memory_order_acquire) == WasapiSinkState::Running &&
        IsRenderThreadAlive() && client_ != nullptr && render_ != nullptr && device_ != nullptr &&
        MatchesActiveFormatCandidate(config) && MatchesResolvedEndpoint(config.endpointId);
}

void WasapiExclusiveSink::DetachSource() noexcept {
    sourceDetaching_.store(true, std::memory_order_seq_cst);
    source_.store(nullptr, std::memory_order_seq_cst);
    while (sourceReaderDepth_.load(std::memory_order_seq_cst) != 0) {
        if (sourceDrainedEvent_) {
            WaitForSingleObject(sourceDrainedEvent_, 2);
        } else {
            SwitchToThread();
        }
    }
    sourceDetaching_.store(false, std::memory_order_release);
}

HRESULT WasapiExclusiveSink::Open(const WasapiSinkConfig& config) noexcept {
    ScopedComInit comInit;
    if (!comInit.Usable()) {
        RecordError(comInit.Result());
        NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, comInit.Result());
        return comInit.Result();
    }

    const auto currentState = state_.load(std::memory_order_acquire);
    const bool threadValidForReuse =
        currentState == WasapiSinkState::Open ||
        (currentState == WasapiSinkState::Running && IsRenderThreadAlive());
    bool canReuse = threadValidForReuse &&
        client_ != nullptr && render_ != nullptr && device_ != nullptr &&
        MatchesActiveFormatCandidate(config) &&
        MatchesResolvedEndpoint(config.endpointId);

    if (canReuse) {
        // Do not mutate hardware/render-thread-read fields while Running.
        // Only update control-plane callback pointers and reset per-generation stats.
        config_.lifecycleContext = config.lifecycleContext;
        config_.onLifecycle = config.onLifecycle;
        NotifyLifecycle(WasapiSinkLifecycleEvent::OpenEnter, S_OK);
        submittedFrames_.store(0, std::memory_order_release);
        submittedBuffers_.store(0, std::memory_order_release);
        controlledSilenceFrames_.store(0, std::memory_order_release);
        sourceWaits_.store(0, std::memory_order_release);
        underruns_.store(0, std::memory_order_release);
        getBufferFailures_.store(0, std::memory_order_release);
        releaseBufferFailures_.store(0, std::memory_order_release);
        lastError_.store(S_OK, std::memory_order_release);
        endOfStreamSubmitted_.store(false, std::memory_order_release);
        if (currentState == WasapiSinkState::Open && client_) {
            const HRESULT resetHr = client_->Reset();
            if (FAILED(resetHr) && resetHr != AUDCLNT_E_NOT_INITIALIZED) {
                canReuse = false;
            }
        }
        if (canReuse) {
            NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, S_OK);
            return S_OK;
        }
    }

    Close();
    try {
        config_ = config;
    } catch (const std::bad_alloc&) {
        RecordError(E_OUTOFMEMORY);
        NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, E_OUTOFMEMORY);
        return E_OUTOFMEMORY;
    }
    activeFormat_ = config_.format;
    NotifyLifecycle(WasapiSinkLifecycleEvent::OpenEnter, S_OK);
    submittedFrames_.store(0, std::memory_order_release);
    submittedBuffers_.store(0, std::memory_order_release);
    controlledSilenceFrames_.store(0, std::memory_order_release);
    sourceWaits_.store(0, std::memory_order_release);
    underruns_.store(0, std::memory_order_release);
    getBufferFailures_.store(0, std::memory_order_release);
    releaseBufferFailures_.store(0, std::memory_order_release);
    lastError_.store(S_OK, std::memory_order_release);
    endOfStreamSubmitted_.store(false, std::memory_order_release);
    const auto candidateCount = config_.formatCandidateCount == 0
        ? 1u : config_.formatCandidateCount;
    if (candidateCount > kMaxFormatCandidates) {
        RecordError(E_INVALIDARG);
        NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, E_INVALIDARG);
        return E_INVALIDARG;
    }
    for (std::uint32_t index = 0; index < candidateCount; ++index) {
        const auto& candidate = config_.formatCandidateCount == 0
            ? config_.format : config_.formatCandidates[index];
        if (!IsValidFormat(candidate) ||
            candidate.sampleRate != config_.format.sampleRate ||
            candidate.channels != config_.format.channels) {
            RecordError(E_INVALIDARG);
            NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, E_INVALIDARG);
            return E_INVALIDARG;
        }
    }

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                  __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&enumerator_));
    if (SUCCEEDED(hr)) {
        if (config_.endpointId.empty()) {
            hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
        } else {
            hr = enumerator_->GetDevice(config_.endpointId.c_str(), &device_);
            if (FAILED(hr)) {
                // If custom endpoint cannot be opened (e.g. unplugged), fallback to default
                hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
            }
        }
        if (SUCCEEDED(hr) && device_) {
            try {
                LPWSTR devId{};
                if (SUCCEEDED(device_->GetId(&devId)) && devId) {
                    endpointId_ = devId;
                    CoTaskMemFree(devId);
                }
                IPropertyStore* props{};
                if (SUCCEEDED(device_->OpenPropertyStore(STGM_READ, &props)) && props) {
                    PROPVARIANT var;
                    PropVariantInit(&var);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) &&
                        var.vt == VT_LPWSTR && var.pwszVal) {
                        endpointName_ = var.pwszVal;
                    }
                    PropVariantClear(&var);
                    props->Release();
                }
            } catch (const std::bad_alloc&) {
                hr = E_OUTOFMEMORY;
            }
        }
    }
    if (SUCCEEDED(hr)) {
        // USB DACs and kernel audio endpoints often require 20-150ms to release
        // exclusive mode from the preceding track. Share one bounded retry budget
        // across activation and initialization so a genuinely busy device does not
        // stall the worker thread for multiple seconds.
        const ULONGLONG retryDeadline = GetTickCount64() + kDeviceInUseRetryBudgetMs;
        for (;;) {
            hr = ActivateClient(retryDeadline);
            if (SUCCEEDED(hr)) hr = InitializeClient(retryDeadline);
            if (hr != AUDCLNT_E_DEVICE_IN_USE || GetTickCount64() >= retryDeadline) break;
            Release(client_);
            Sleep(25);
        }
    }
    if (FAILED(hr)) {
        RecordError(hr);
        ReleaseInterfaces();
        NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, hr);
        return hr;
    }

    state_.store(WasapiSinkState::Open, std::memory_order_release);
    NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, S_OK);
    return S_OK;
}

HRESULT WasapiExclusiveSink::ActivateClient(ULONGLONG retryDeadline) noexcept {
    if (!device_) return E_UNEXPECTED;
    Release(render_);
    Release(client_);
    ScopedNativeProxyBypass bypass;
    HRESULT hr = E_FAIL;
    for (;;) {
        hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                               reinterpret_cast<void**>(&client_));
        if (hr != AUDCLNT_E_DEVICE_IN_USE || GetTickCount64() >= retryDeadline) break;
        Sleep(20);
    }
    return hr;
}

HRESULT WasapiExclusiveSink::InitializeClient(ULONGLONG retryDeadline) noexcept {
    NotifyLifecycle(WasapiSinkLifecycleEvent::InitializeEnter, S_OK);
    const auto finish = [this](HRESULT result) noexcept {
        NotifyLifecycle(WasapiSinkLifecycleEvent::InitializeExit, result);
        return result;
    };
    if (!client_) return finish(E_UNEXPECTED);
    // The retry shape follows the pinned Microsoft
    // RenderExclusiveEventDriven/WASAPIRenderer.cpp:42-103 and
    // PlayPcmWin/WasapiIODLL/WasapiUser.cpp:456-480 guidance: use the buffer
    // size returned by AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED, reactivate a fresh
    // client, and retry with a frame-derived periodicity. The format policy
    // and ownership checks around that lifecycle are project-owned.
    const auto attempts = std::max<std::uint32_t>(1u, config_.alignmentRetries + 1u);
    const auto candidateCount = config_.formatCandidateCount == 0
        ? 1u : config_.formatCandidateCount;
    bool initialized = false;
    for (std::uint32_t candidateIndex = 0;
         candidateIndex < candidateCount && !initialized; ++candidateIndex) {
        if (candidateIndex != 0) {
            const HRESULT activate = ActivateClient(retryDeadline);
            if (FAILED(activate)) return finish(activate);
        }
        activeFormat_ = config_.formatCandidateCount == 0
            ? config_.format : config_.formatCandidates[candidateIndex];
        config_.format = activeFormat_;
        if (!MakeWasapiFormat(activeFormat_, waveFormat_)) return finish(E_INVALIDARG);

        const auto requested = config_.periodFrames
            ? PeriodForFrames(config_.periodFrames, activeFormat_.sampleRate)
            : kDefaultPeriod;
        REFERENCE_TIME period = requested;
        bool unsupported = false;
        for (std::uint32_t attempt = 0; attempt < attempts; ++attempt) {
            HRESULT hr = S_OK;
            for (;;) {
                if (!client_) return finish(E_UNEXPECTED);
                hr = client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                                &waveFormat_.Format, nullptr);
                if (hr != AUDCLNT_E_DEVICE_IN_USE || GetTickCount64() >= retryDeadline) break;
                Sleep(20);
                const HRESULT reactivate = ActivateClient(retryDeadline);
                if (FAILED(reactivate)) return finish(reactivate);
            }
            if (hr == S_FALSE) hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
            if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT) {
                unsupported = true;
                break;
            }
            if (FAILED(hr)) return finish(hr);

            for (;;) {
                if (!client_) return finish(E_UNEXPECTED);
                hr = client_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
                    period, period, &waveFormat_.Format, nullptr);
                if (hr != AUDCLNT_E_DEVICE_IN_USE || GetTickCount64() >= retryDeadline) break;
                Sleep(20);
                const HRESULT reactivate = ActivateClient(retryDeadline);
                if (FAILED(reactivate)) return finish(reactivate);
            }
            if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT) {
                unsupported = true;
                break;
            }
            if (hr != AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
                if (FAILED(hr)) return finish(hr);
                initialized = true;
                break;
            }

            UINT32 alignedFrames{};
            hr = client_->GetBufferSize(&alignedFrames);
            if (FAILED(hr) || alignedFrames == 0) return finish(FAILED(hr) ? hr : E_FAIL);
            period = PeriodForFrames(alignedFrames, activeFormat_.sampleRate);
            if (attempt + 1u >= attempts) return finish(AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED);
            hr = ActivateClient(retryDeadline);
            if (FAILED(hr)) return finish(hr);
        }
        if (unsupported) continue;
    }
    if (!initialized) return finish(ammod::audio::kBitPerfectFormatUnavailable);

    HRESULT hr = client_->GetBufferSize(&bufferFrames_);
    if (FAILED(hr) || bufferFrames_ == 0) return finish(FAILED(hr) ? hr : E_FAIL);
    activeContainerBits_ = activeFormat_.containerBits;
    activeChannels_ = activeFormat_.channels;
    try {
        if (activeContainerBits_ == 32) {
            canonicalBuffer_.clear();
        } else {
            canonicalBuffer_.resize(static_cast<std::size_t>(bufferFrames_) * activeChannels_);
        }
    } catch (const std::bad_alloc&) {
        return finish(E_OUTOFMEMORY);
    }

    shutdownEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!shutdownEvent_) return finish(HRESULT_FROM_WIN32(GetLastError()));
    audioEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!audioEvent_) return finish(HRESULT_FROM_WIN32(GetLastError()));
    sourceDrainedEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!sourceDrainedEvent_) return finish(HRESULT_FROM_WIN32(GetLastError()));
    hr = client_->SetEventHandle(audioEvent_);
    if (FAILED(hr)) return finish(hr);
    return finish(client_->GetService(__uuidof(IAudioRenderClient),
                                      reinterpret_cast<void**>(&render_)));
}

HRESULT WasapiExclusiveSink::Start(IIntegerPcmSource& source) noexcept {
    NotifyLifecycle(WasapiSinkLifecycleEvent::StartEnter, S_OK);
    const auto finish = [this](HRESULT result) noexcept {
        NotifyLifecycle(WasapiSinkLifecycleEvent::StartExit, result);
        return result;
    };
    const auto currentState = state_.load(std::memory_order_acquire);
    if (currentState == WasapiSinkState::Running && IsRenderThreadAlive() && client_ && render_) {
        endOfStreamSubmitted_.store(false, std::memory_order_release);
        stopRequested_.store(false, std::memory_order_release);
        source_.store(&source, std::memory_order_seq_cst);
        return finish(S_OK);
    }
    if (currentState == WasapiSinkState::Running && !IsRenderThreadAlive()) {
        // Recover cleanly if a prior render thread exited unexpectedly.
        Stop();
    }
    if (state_.load(std::memory_order_acquire) != WasapiSinkState::Open || !client_ || !render_) {
        return finish(E_UNEXPECTED);
    }
    if (!shutdownEvent_ || !ResetEvent(shutdownEvent_)) {
        const auto error = HRESULT_FROM_WIN32(GetLastError());
        RecordError(error);
        state_.store(WasapiSinkState::Faulted, std::memory_order_release);
        return finish(error);
    }
    source_.store(&source, std::memory_order_seq_cst);
    stopRequested_.store(false, std::memory_order_release);
    endOfStreamSubmitted_.store(false, std::memory_order_release);

    // Prime one complete device buffer before Start. This keeps the first
    // render deterministic and makes short reads observable before cutover.
    const HRESULT prime = RenderOneBuffer();
    if (FAILED(prime)) {
        source_.store(nullptr, std::memory_order_seq_cst);
        state_.store(WasapiSinkState::Faulted, std::memory_order_release);
        return finish(prime);
    }

    renderThread_ = CreateThread(nullptr, 0, &WasapiExclusiveSink::RenderThreadThunk, this, 0, nullptr);
    if (!renderThread_) {
        const auto hr = HRESULT_FROM_WIN32(GetLastError());
        RecordError(hr);
        source_.store(nullptr, std::memory_order_seq_cst);
        state_.store(WasapiSinkState::Faulted, std::memory_order_release);
        return finish(hr);
    }

    HRESULT hr = client_->Start();
    if (FAILED(hr)) {
        RecordError(hr);
        stopRequested_.store(true, std::memory_order_release);
        SetEvent(shutdownEvent_);
        WaitForSingleObject(renderThread_, INFINITE);
        CloseHandle(renderThread_);
        renderThread_ = nullptr;
        source_.store(nullptr, std::memory_order_seq_cst);
        state_.store(WasapiSinkState::Faulted, std::memory_order_release);
        return finish(hr);
    }
    state_.store(WasapiSinkState::Running, std::memory_order_release);
    return finish(S_OK);
}

HRESULT WasapiExclusiveSink::RenderOneBuffer() noexcept {
    struct ScopedSourceReader final {
        WasapiExclusiveSink& sink;
        explicit ScopedSourceReader(WasapiExclusiveSink& s) noexcept : sink(s) {
            sink.sourceReaderDepth_.fetch_add(1, std::memory_order_seq_cst);
        }
        ~ScopedSourceReader() {
            if (sink.sourceReaderDepth_.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                sink.sourceDetaching_.load(std::memory_order_seq_cst) &&
                sink.sourceDrainedEvent_) {
                SetEvent(sink.sourceDrainedEvent_);
            }
        }
    } readerScope(*this);

    IIntegerPcmSource* src = source_.load(std::memory_order_seq_cst);
    if (!src || !src->CanProvide(bufferFrames_)) {
        sourceWaits_.fetch_add(1, std::memory_order_relaxed);
        BYTE* data = nullptr;
        HRESULT hr = render_->GetBuffer(bufferFrames_, &data);
        if (SUCCEEDED(hr) && data) {
            std::memset(data, 0, static_cast<std::size_t>(bufferFrames_) * waveFormat_.Format.nBlockAlign);
            (void)render_->ReleaseBuffer(bufferFrames_, AUDCLNT_BUFFERFLAGS_SILENT);
            controlledSilenceFrames_.fetch_add(bufferFrames_, std::memory_order_relaxed);
        }
        return S_OK;
    }
    BYTE* data = nullptr;
    HRESULT hr = render_->GetBuffer(bufferFrames_, &data);
    if (FAILED(hr)) {
        getBufferFailures_.fetch_add(1, std::memory_order_relaxed);
        RecordError(hr);
        return hr;
    }

    std::uint32_t written = 0;
    bool endOfStream = false;
    auto* canonical = activeContainerBits_ == 32
        ? reinterpret_cast<std::int32_t*>(data) : canonicalBuffer_.data();
    hr = src->Fill(canonical, bufferFrames_, written, endOfStream);
    if (SUCCEEDED(hr) && written <= bufferFrames_ && activeContainerBits_ != 32) {
        const auto sampleCount = static_cast<std::size_t>(written) * activeChannels_;
        if (!PackCanonicalPcm32(canonical, data, sampleCount, activeContainerBits_)) {
            hr = E_INVALIDARG;
        }
    }
    DWORD flags = 0;
    // CanProvide() is checked before GetBuffer, and the queue is single
    // consumer. A second would-block here therefore indicates a broken source
    // contract rather than a network wait; let the normal fail-closed branch
    // retire the generation instead of fabricating a partial buffer.
    if (FAILED(hr) || written > bufferFrames_ || written != bufferFrames_) {
        if (SUCCEEDED(hr) && written <= bufferFrames_ && endOfStream && written < bufferFrames_) {
            const auto remainder = static_cast<std::size_t>(bufferFrames_ - written) *
                                   waveFormat_.Format.nBlockAlign;
            std::memset(data + static_cast<std::size_t>(written) * waveFormat_.Format.nBlockAlign,
                        0, remainder);
            controlledSilenceFrames_.fetch_add(bufferFrames_ - written, std::memory_order_relaxed);
            written = bufferFrames_;
        } else {
            std::memset(data, 0, static_cast<std::size_t>(bufferFrames_) * waveFormat_.Format.nBlockAlign);
            flags = AUDCLNT_BUFFERFLAGS_SILENT;
            underruns_.fetch_add(1, std::memory_order_relaxed);
            const HRESULT failure = FAILED(hr) ? hr : AUDCLNT_E_BUFFER_ERROR;
            const HRESULT release = render_->ReleaseBuffer(bufferFrames_, flags);
            if (FAILED(release)) releaseBufferFailures_.fetch_add(1, std::memory_order_relaxed);
            RecordError(failure);
            stopRequested_.store(true, std::memory_order_release);
            state_.store(WasapiSinkState::Faulted, std::memory_order_release);
            return failure;
        }
    }

    hr = render_->ReleaseBuffer(bufferFrames_, flags);
    if (FAILED(hr)) {
        releaseBufferFailures_.fetch_add(1, std::memory_order_relaxed);
        RecordError(hr);
        stopRequested_.store(true, std::memory_order_release);
        state_.store(WasapiSinkState::Faulted, std::memory_order_release);
        return hr;
    }
    submittedFrames_.fetch_add(bufferFrames_, std::memory_order_relaxed);
    submittedBuffers_.fetch_add(1, std::memory_order_relaxed);
    if (endOfStream) {
        // Detach the completed source while keeping the render thread alive
        // streaming digital silence so a same-format successor track can reuse
        // this hardware session cleanly without hanging on a dead thread.
        IIntegerPcmSource* expected = src;
        source_.compare_exchange_strong(expected, nullptr, std::memory_order_seq_cst);
        endOfStreamSubmitted_.store(true, std::memory_order_release);
    }
    return S_OK;
}

DWORD WINAPI WasapiExclusiveSink::RenderThreadThunk(void* context) noexcept {
    return static_cast<WasapiExclusiveSink*>(context)->RenderThreadMain();
}

DWORD WasapiExclusiveSink::RenderThreadMain() noexcept {
    // The event/MMCSS/full-buffer loop is intentionally kept at the same
    // boundary as the pinned Microsoft sample/WASAPIRenderer.cpp:467-528 and
    // mpv/audio/out/ao_wasapi.c:87-145. Unlike those general players, this
    // source has already-mapped integer PCM and never calls a converter,
    // mixer, resampler or shared-mode fallback.
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitialize = apartment == S_OK || apartment == S_FALSE;
    HRESULT threadFailure = S_OK;
    DWORD mmcssIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssIndex);
    if (!mmcss) mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &mmcssIndex);
    if (mmcss) (void)AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_CRITICAL);

    if (SUCCEEDED(apartment) || apartment == RPC_E_CHANGED_MODE) {
        HANDLE handles[2] = {shutdownEvent_, audioEvent_};
        while (!stopRequested_.load(std::memory_order_acquire)) {
            const DWORD wait = WaitForMultipleObjects(
                2, handles, FALSE, 50u);
            if (wait == WAIT_OBJECT_0) break;
            if (wait == WAIT_TIMEOUT) continue;
            if (wait != WAIT_OBJECT_0 + 1) {
                threadFailure = wait == WAIT_FAILED
                    ? HRESULT_FROM_WIN32(GetLastError()) : E_UNEXPECTED;
                break;
            }
            const HRESULT render = RenderOneBuffer();
            if (FAILED(render)) {
                threadFailure = render;
                break;
            }
        }
    } else {
        threadFailure = apartment;
        stopRequested_.store(true, std::memory_order_release);
    }

    if (FAILED(threadFailure)) {
        RecordError(threadFailure);
        state_.store(WasapiSinkState::Faulted, std::memory_order_release);
    }

    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (uninitialize) CoUninitialize();
    return 0;
}

void WasapiExclusiveSink::Stop() noexcept {
    const auto current = state_.load(std::memory_order_acquire);
    if (current != WasapiSinkState::Running && !renderThread_) return;
    NotifyLifecycle(WasapiSinkLifecycleEvent::StopEnter, S_OK);
    HRESULT lifecycleResult = S_OK;
    stopRequested_.store(true, std::memory_order_release);
    if (shutdownEvent_) SetEvent(shutdownEvent_);
    if (client_) {
        const HRESULT stop = client_->Stop();
        if (FAILED(stop) && stop != AUDCLNT_E_NOT_INITIALIZED) {
            RecordError(stop);
            lifecycleResult = stop;
        }
    }
    if (renderThread_) {
        WaitForSingleObject(renderThread_, INFINITE);
        CloseHandle(renderThread_);
        renderThread_ = nullptr;
    }
    source_.store(nullptr, std::memory_order_seq_cst);
    if (client_ && current != WasapiSinkState::Faulted) {
        const HRESULT reset = client_->Reset();
        if (FAILED(reset) && reset != AUDCLNT_E_NOT_INITIALIZED) {
            RecordError(reset);
            if (SUCCEEDED(lifecycleResult)) lifecycleResult = reset;
        }
    }
    if (current != WasapiSinkState::Faulted) {
        state_.store(WasapiSinkState::Open, std::memory_order_release);
    }
    NotifyLifecycle(WasapiSinkLifecycleEvent::StopExit, lifecycleResult);
}

void WasapiExclusiveSink::Close() noexcept {
    if (state_.load(std::memory_order_acquire) == WasapiSinkState::Closed &&
        !renderThread_ && !client_ && !render_ && !device_ && !enumerator_ &&
        !shutdownEvent_ && !audioEvent_ && !sourceDrainedEvent_) {
        return;
    }
    ScopedComInit comInit;
    NotifyLifecycle(WasapiSinkLifecycleEvent::CloseEnter, S_OK);
    Stop();
    ReleaseInterfaces();
    source_.store(nullptr, std::memory_order_seq_cst);
    state_.store(WasapiSinkState::Closed, std::memory_order_release);
    NotifyLifecycle(WasapiSinkLifecycleEvent::CloseExit,
                    static_cast<HRESULT>(lastError_.load(std::memory_order_acquire)));
}

void WasapiExclusiveSink::ReleaseInterfaces() noexcept {
    Release(render_);
    Release(client_);
    if (shutdownEvent_) {
        CloseHandle(shutdownEvent_);
        shutdownEvent_ = nullptr;
    }
    if (audioEvent_) {
        CloseHandle(audioEvent_);
        audioEvent_ = nullptr;
    }
    if (sourceDrainedEvent_) {
        CloseHandle(sourceDrainedEvent_);
        sourceDrainedEvent_ = nullptr;
    }
    Release(device_);
    Release(enumerator_);
    endpointId_.clear();
    endpointName_.clear();
    std::fill(canonicalBuffer_.begin(), canonicalBuffer_.end(), 0);
    canonicalBuffer_.clear();
    bufferFrames_ = 0;
    activeContainerBits_ = 0;
    activeChannels_ = 0;
}

void WasapiExclusiveSink::RecordError(HRESULT error) noexcept {
    if (FAILED(error)) lastError_.store(error, std::memory_order_release);
}

void WasapiExclusiveSink::NotifyLifecycle(WasapiSinkLifecycleEvent event,
                                           HRESULT result) noexcept {
    if (config_.onLifecycle) config_.onLifecycle(config_.lifecycleContext, event, result);
}

WasapiSinkStats WasapiExclusiveSink::Stats() const noexcept {
    return WasapiSinkStats{
        submittedFrames_.load(std::memory_order_acquire),
        submittedBuffers_.load(std::memory_order_acquire),
        controlledSilenceFrames_.load(std::memory_order_acquire),
        sourceWaits_.load(std::memory_order_acquire),
        underruns_.load(std::memory_order_acquire),
        getBufferFailures_.load(std::memory_order_acquire),
        releaseBufferFailures_.load(std::memory_order_acquire),
        static_cast<HRESULT>(lastError_.load(std::memory_order_acquire)),
    };
}

} // namespace ammod::audio_v2
