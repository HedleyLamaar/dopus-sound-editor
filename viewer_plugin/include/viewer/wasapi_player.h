#pragma once

#include "ableton_core/audio_buffer.h"
#include "ableton_core/win32_raii.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace viewer {

// Event-driven WASAPI Shared-Mode audio engine running on a dedicated MMCSS "Pro Audio" thread.
// Designed so sample auditioning in Directory Opus never conflicts with Ableton Live's ASIO driver.
class WasapiPlayer {
public:
    using PlaybackStateCallback = std::function<void(bool isPlaying)>;

    WasapiPlayer();
    ~WasapiPlayer();

    WasapiPlayer(const WasapiPlayer&) = delete;
    WasapiPlayer& operator=(const WasapiPlayer&) = delete;

    void SetStateCallback(PlaybackStateCallback callback);

    // Replaces the active immutable audio buffer (stops any active playback cleanly first).
    void SetBuffer(std::shared_ptr<const ableton_core::AudioBuffer> buffer);

    // Transport controls (safe to call from the UI thread).
    bool Play();
    void Pause();
    void Stop();
    void TogglePlayPause();
    void SeekToFrame(uint64_t frame);

    void SetLoopEnabled(bool enabled) noexcept;
    [[nodiscard]] bool IsLoopEnabled() const noexcept;

    // Optional region bounds [startFrame, endFrame). Pass (0, 0) for full file.
    void SetPlayRegion(uint64_t startFrame, uint64_t endFrame) noexcept;

    void SetGain(float linearGain) noexcept;
    [[nodiscard]] float GetGain() const noexcept;

    // Stereo balance / pan in [-1.0, +1.0] (-1 = hard left, 0 = center, +1 = hard right).
    void SetPan(float pan) noexcept;
    [[nodiscard]] float GetPan() const noexcept;

    // Varispeed pitch transposition in semitones [-12.0, +12.0] (0 = native pitch/speed).
    void SetPitchSemitones(float semitones) noexcept;
    [[nodiscard]] float GetPitchSemitones() const noexcept;

    // Live clip-hold indicator (tracks whether audition output reached >= 0 dBFS).
    [[nodiscard]] bool HasOutputClipped() const noexcept;
    [[nodiscard]] bool IsLiveClipping() const noexcept;
    void ClearClipHold() noexcept;

    [[nodiscard]] bool IsPlaying() const noexcept;
    [[nodiscard]] uint64_t GetPlayheadFrame() const noexcept;

private:
    void StopAudioThread();
    void AudioThreadMain(
        std::shared_ptr<const ableton_core::AudioBuffer> buffer,
        HANDLE stopEventHandle);
    void NotifyStateChanged(bool playing);

    mutable std::mutex controlMutex_;
    std::shared_ptr<const ableton_core::AudioBuffer> buffer_;
    PlaybackStateCallback stateCallback_;

    ableton_core::UniqueHandle stopEvent_;
    std::jthread audioThread_;

    std::atomic<bool> playing_{false};
    std::atomic<bool> loopEnabled_{false};
    std::atomic<uint64_t> playheadFrame_{0};
    std::atomic<uint64_t> regionStartFrame_{0};
    std::atomic<uint64_t> regionEndFrame_{0};
    std::atomic<float> gain_{1.0f};
    std::atomic<float> pan_{0.0f};
    std::atomic<float> pitchSemitones_{0.0f};
    std::atomic<bool> outputClipped_{false};
    std::atomic<uint64_t> lastLiveClipTickMs_{0};
    std::atomic<uint64_t> clipSuppressUntilTickMs_{0};
    std::atomic<bool> seekRequested_{false};
    std::atomic<uint64_t> seekTargetFrame_{0};
};

} // namespace viewer
