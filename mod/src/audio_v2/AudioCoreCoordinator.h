#pragma once

#include "AudioCoreGate.h"
#include "AppleOutputGate.h"
#include "BitPerfectVerifier.h"
#include "PcmQueue.h"
#include "QueuedPcmSource.h"
#include "WasapiExclusiveSink.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <windows.h>

namespace ammod::audio_v2 {

struct AudioCoreCoordinatorConfig final {
    WasapiSinkConfig sink{};
    std::size_t queueCapacity{8};
    std::uint64_t mediaGeneration{1};
    PcmMappingPolicy mappingPolicy{PcmMappingPolicy::ExactSourceInteger};
    bool verifyBitPerfect{};
};

struct AudioCoreCoordinatorStats final {
    std::uint64_t capturedFrames{};
    std::uint64_t droppedFrames{};
    QueuedPcmSourceStats source{};
};

// Owns the Apple-facing generation boundary around the reusable endpoint
// sink. Enable/Disable/OpenEndpoint/Start run on the coordinator thread. The
// P0 push methods are the only methods intended for Apple's decoder callback;
// they use a preallocated queue and never wait or allocate.
class AudioCoreCoordinator final {
public:
    AudioCoreCoordinator() noexcept;
    ~AudioCoreCoordinator();

    AudioCoreCoordinator(const AudioCoreCoordinator&) = delete;
    AudioCoreCoordinator& operator=(const AudioCoreCoordinator&) = delete;

    HRESULT Enable(const AudioCoreCoordinatorConfig& config) noexcept;
    void Disable(bool keepSinkRunning = false) noexcept;

    bool PushP0Interleaved(std::uint64_t firstFrame,
                           const float* interleaved,
                           std::uint32_t frames,
                           bool discontinuity,
                           bool endOfStream) noexcept;
    bool PushP0Planar(std::uint64_t firstFrame,
                      const float* left,
                      const float* right,
                      std::uint32_t frames,
                      bool discontinuity,
                      bool endOfStream) noexcept;

    // Opening is allowed only while the generation is Capturing and at least
    // one P0 block has been prebuffered. Native output is still not suppressed
    // until Start succeeds and CommitCutover runs.
    HRESULT OpenEndpoint() noexcept;
    HRESULT Start() noexcept;
    void PauseEndpoint() noexcept;
    HRESULT ResumeEndpoint() noexcept;
    void CloseEndpoint() noexcept { sink_.Close(); }

    bool ShouldSuppressNative() const noexcept;
    bool IsEnabled() const noexcept { return gate_.UiEnabled(); }
    AudioCoreGatePhase Phase() const noexcept { return gate_.Phase(); }
    const PcmFormat& Format() const noexcept {
        return config_.sink.format;
    }
    const std::wstring& EndpointId() const noexcept { return sink_.EndpointId(); }
    const std::wstring& EndpointName() const noexcept { return sink_.EndpointName(); }
    std::uint64_t MediaGeneration() const noexcept { return config_.mediaGeneration; }
    const AudioCoreCoordinatorStats Stats() const noexcept;
    const WasapiExclusiveSink& Sink() const noexcept { return sink_; }
    WasapiSinkState SinkState() const noexcept { return sink_.State(); }
    std::size_t BufferedBlocks() const noexcept {
        return queueActive_.load(std::memory_order_acquire) && queue_ ? queue_->Size() : 0;
    }
    std::size_t BufferedFrames() const noexcept {
        return queueActive_.load(std::memory_order_acquire) && queue_ ? queue_->QueuedFrames() : 0;
    }
    std::size_t AvailableFrames() const noexcept {
        return source_ ? source_->AvailableFrames() : 0;
    }
    bool SealEndOfStream() noexcept {
        if (!queue_ || !queueActive_.load(std::memory_order_acquire)) return false;
        queue_->SealEndOfStream();
        return true;
    }
    bool EndOfStreamSubmitted() const noexcept { return sink_.EndOfStreamSubmitted(); }

private:
    bool PushResult(bool pushed, std::uint32_t frames) noexcept;

    AudioCoreGate gate_{};
    AppleOutputGate outputGate_;
    AudioCoreCoordinatorConfig config_{};
    AudioCoreGateToken token_{};
    std::unique_ptr<PcmQueue> queue_;
    std::size_t queueCapacity_{};
    std::atomic<bool> queueActive_{};
    std::optional<QueuedPcmSource> source_;
    BitPerfectVerifier verifier_{};
    WasapiExclusiveSink sink_{};
    std::uint64_t nextSequence_{};
    std::atomic<std::uint64_t> capturedFrames_{};
    std::atomic<std::uint64_t> droppedFrames_{};
};

} // namespace ammod::audio_v2
