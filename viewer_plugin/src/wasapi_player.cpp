#include "viewer/wasapi_player.h"

#include <windows.h>
#include <mmreg.h>
#include <audioclient.h>
#include <avrt.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace viewer {

using Microsoft::WRL::ComPtr;

namespace {

constexpr REFERENCE_TIME kBufferDuration100Ns = 300'000; // 30 ms shared-mode ring buffer

WAVEFORMATEXTENSIBLE MakeFloatFormat(uint32_t sampleRate, uint32_t channels) noexcept {
    WAVEFORMATEXTENSIBLE fmt{};
    fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt.Format.nChannels = static_cast<WORD>(channels);
    fmt.Format.nSamplesPerSec = sampleRate;
    fmt.Format.wBitsPerSample = 32;
    fmt.Format.nBlockAlign = static_cast<WORD>(channels * sizeof(float));
    fmt.Format.nAvgBytesPerSec = sampleRate * fmt.Format.nBlockAlign;
    fmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt.Samples.wValidBitsPerSample = 32;
    fmt.dwChannelMask = (channels == 1) ? SPEAKER_FRONT_CENTER : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
    fmt.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return fmt;
}

bool IsFormatFloat32(const WAVEFORMATEX* fmt) noexcept {
    if (fmt == nullptr) {
        return false;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) {
        return true;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT && fmt->wBitsPerSample == 32;
    }
    return false;
}

// Samples a stereo/mono float pair at fractional frame position using linear interpolation.
void SampleFrameInterpolated(
    const ableton_core::AudioBuffer& buf,
    double framePos,
    float& outLeft,
    float& outRight) noexcept {
    if (buf.frameCount == 0 || buf.channels == 0) {
        outLeft = 0.0f;
        outRight = 0.0f;
        return;
    }

    const double maxIdx = static_cast<double>(buf.frameCount - 1);
    const double clamped = std::clamp(framePos, 0.0, maxIdx);
    const auto idx0 = static_cast<uint64_t>(clamped);
    const uint64_t idx1 = std::min<uint64_t>(idx0 + 1, buf.frameCount - 1);
    const float frac = static_cast<float>(clamped - static_cast<double>(idx0));

    const float* p0 = buf.samples.data() + static_cast<size_t>(idx0 * buf.channels);
    const float* p1 = buf.samples.data() + static_cast<size_t>(idx1 * buf.channels);

    if (buf.channels == 1) {
        const float v = p0[0] + (p1[0] - p0[0]) * frac;
        outLeft = v;
        outRight = v;
    } else {
        outLeft = p0[0] + (p1[0] - p0[0]) * frac;
        outRight = p0[1] + (p1[1] - p0[1]) * frac;
    }
}

} // namespace

WasapiPlayer::WasapiPlayer()
    : stopEvent_(::CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

WasapiPlayer::~WasapiPlayer() {
    Stop();
}

void WasapiPlayer::SetStateCallback(PlaybackStateCallback callback) {
    std::scoped_lock lock(controlMutex_);
    stateCallback_ = std::move(callback);
}

void WasapiPlayer::SetBuffer(std::shared_ptr<const ableton_core::AudioBuffer> buffer) {
    Stop();
    std::scoped_lock lock(controlMutex_);
    buffer_ = std::move(buffer);
    playheadFrame_.store(0, std::memory_order_release);
    regionStartFrame_.store(0, std::memory_order_release);
    regionEndFrame_.store(0, std::memory_order_release);
    seekRequested_.store(false, std::memory_order_release);
    outputClipped_.store(false, std::memory_order_release);
    lastLiveClipTickMs_.store(0, std::memory_order_release);
    clipSuppressUntilTickMs_.store(0, std::memory_order_release);
}

bool WasapiPlayer::Play() {
    std::shared_ptr<const ableton_core::AudioBuffer> localBuffer;
    {
        std::scoped_lock lock(controlMutex_);
        if (playing_.load(std::memory_order_acquire)) {
            return true;
        }
        if (!buffer_ || buffer_->frameCount == 0 || !stopEvent_) {
            return false;
        }
        localBuffer = buffer_;

        // Ensure any previously exited audio thread is joined before spawning a new one.
        if (audioThread_.joinable()) {
            audioThread_.join();
        }

        // If playhead reached the end of the file/region, rewind to region start automatically.
        const uint64_t rStart = regionStartFrame_.load(std::memory_order_acquire);
        const uint64_t rEndRaw = regionEndFrame_.load(std::memory_order_acquire);
        const uint64_t rEnd = (rEndRaw > rStart && rEndRaw <= localBuffer->frameCount)
            ? rEndRaw
            : localBuffer->frameCount;

        uint64_t cur = playheadFrame_.load(std::memory_order_acquire);
        if (cur < rStart || cur >= rEnd) {
            playheadFrame_.store(rStart, std::memory_order_release);
        }

        seekRequested_.store(false, std::memory_order_release);
        ::ResetEvent(stopEvent_.Get());
        playing_.store(true, std::memory_order_release);

        HANDLE stopHandle = stopEvent_.Get();
        audioThread_ = std::jthread([this, buf = std::move(localBuffer), stopHandle]() {
            AudioThreadMain(std::move(buf), stopHandle);
        });
    }

    NotifyStateChanged(true);
    return true;
}

void WasapiPlayer::Pause() {
    StopAudioThread();
}

void WasapiPlayer::Stop() {
    StopAudioThread();
    const uint64_t rStart = regionStartFrame_.load(std::memory_order_acquire);
    playheadFrame_.store(rStart, std::memory_order_release);
}

void WasapiPlayer::TogglePlayPause() {
    if (IsPlaying()) {
        Pause();
    } else {
        Play();
    }
}

void WasapiPlayer::SeekToFrame(uint64_t frame) {
    uint64_t clamped = frame;
    {
        std::scoped_lock lock(controlMutex_);
        if (buffer_ && buffer_->frameCount > 0) {
            clamped = std::min<uint64_t>(frame, buffer_->frameCount - 1);
        } else {
            clamped = 0;
        }
    }
    playheadFrame_.store(clamped, std::memory_order_release);
    seekTargetFrame_.store(clamped, std::memory_order_release);
    seekRequested_.store(true, std::memory_order_release);
}

void WasapiPlayer::SetLoopEnabled(bool enabled) noexcept {
    loopEnabled_.store(enabled, std::memory_order_release);
}

bool WasapiPlayer::IsLoopEnabled() const noexcept {
    return loopEnabled_.load(std::memory_order_acquire);
}

void WasapiPlayer::SetPlayRegion(uint64_t startFrame, uint64_t endFrame) noexcept {
    regionStartFrame_.store(startFrame, std::memory_order_release);
    regionEndFrame_.store(endFrame, std::memory_order_release);
}

void WasapiPlayer::SetGain(float linearGain) noexcept {
    gain_.store(std::clamp(linearGain, 0.0f, 16.0f), std::memory_order_release);
}

float WasapiPlayer::GetGain() const noexcept {
    return gain_.load(std::memory_order_acquire);
}

void WasapiPlayer::SetPan(float pan) noexcept {
    pan_.store(std::clamp(pan, -1.0f, 1.0f), std::memory_order_release);
}

float WasapiPlayer::GetPan() const noexcept {
    return pan_.load(std::memory_order_acquire);
}

void WasapiPlayer::SetPitchSemitones(float semitones) noexcept {
    pitchSemitones_.store(std::clamp(semitones, -12.0f, 12.0f), std::memory_order_release);
}

float WasapiPlayer::GetPitchSemitones() const noexcept {
    return pitchSemitones_.load(std::memory_order_acquire);
}

bool WasapiPlayer::HasOutputClipped() const noexcept {
    return outputClipped_.load(std::memory_order_acquire);
}

bool WasapiPlayer::IsLiveClipping() const noexcept {
    if (!playing_.load(std::memory_order_acquire)) {
        return false;
    }
    const uint64_t lastTick = lastLiveClipTickMs_.load(std::memory_order_acquire);
    if (lastTick == 0) {
        return false;
    }
    const uint64_t now = ::GetTickCount64();
    return (now >= lastTick) && ((now - lastTick) < 140ULL);
}

void WasapiPlayer::ClearClipHold() noexcept {
    outputClipped_.store(false, std::memory_order_release);
    lastLiveClipTickMs_.store(0, std::memory_order_release);
    clipSuppressUntilTickMs_.store(
        playing_.load(std::memory_order_acquire) ? (::GetTickCount64() + 35ULL) : 0ULL,
        std::memory_order_release);
}

bool WasapiPlayer::IsPlaying() const noexcept {
    return playing_.load(std::memory_order_acquire);
}

uint64_t WasapiPlayer::GetPlayheadFrame() const noexcept {
    return playheadFrame_.load(std::memory_order_acquire);
}

void WasapiPlayer::StopAudioThread() {
    std::jthread threadToJoin;
    bool wasPlaying = false;
    {
        std::scoped_lock lock(controlMutex_);
        wasPlaying = playing_.exchange(false, std::memory_order_acq_rel);
        lastLiveClipTickMs_.store(0, std::memory_order_release);
        if (stopEvent_) {
            ::SetEvent(stopEvent_.Get());
        }
        threadToJoin = std::move(audioThread_);
    }

    if (threadToJoin.joinable()) {
        threadToJoin.join();
    }

    if (wasPlaying) {
        NotifyStateChanged(false);
    }
}

void WasapiPlayer::NotifyStateChanged(bool playing) {
    PlaybackStateCallback cb;
    {
        std::scoped_lock lock(controlMutex_);
        cb = stateCallback_;
    }
    if (cb) {
        cb(playing);
    }
}

void WasapiPlayer::AudioThreadMain(
    std::shared_ptr<const ableton_core::AudioBuffer> buffer,
    HANDLE stopEventHandle) {
    ableton_core::CoInitGuard coInit(COINIT_MULTITHREADED);
    if (!coInit.Succeeded()) {
        playing_.store(false, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }

    // Elevate audio thread with MMCSS "Pro Audio" profile for low-jitter shared-mode callbacks.
    DWORD taskIndex = 0;
    ableton_core::AvrtTaskGuard avrtGuard(::AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex));

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = ::CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) {
        playing_.store(false, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }

    ComPtr<IMMDevice> device;
    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr)) {
        playing_.store(false, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }

    ComPtr<IAudioClient> audioClient;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf()));
    if (FAILED(hr)) {
        playing_.store(false, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }

    // Prefer initializing directly at the file's sample rate with Windows Shared-Mode AUTOCONVERTPCM.
    // If the driver rejects an unusual rate, fall back cleanly to the endpoint's native mix format.
    // Always open a stereo stream so mono samples pan cleanly across L/R audition outputs.
    constexpr uint32_t desiredChannels = 2u;
    WAVEFORMATEXTENSIBLE requestedFmt = MakeFloatFormat(buffer->sampleRate, desiredChannels);
    ableton_core::CoTaskMemPtr<WAVEFORMATEX> mixFmt;

    uint32_t outSampleRate = buffer->sampleRate;
    uint32_t outChannels = desiredChannels;
    bool outIsFloat32 = true;

    DWORD streamFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

    hr = audioClient->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        streamFlags,
        kBufferDuration100Ns,
        0,
        &requestedFmt.Format,
        nullptr);

    if (FAILED(hr)) {
        hr = audioClient->GetMixFormat(mixFmt.Put());
        if (FAILED(hr) || !mixFmt) {
            playing_.store(false, std::memory_order_release);
            NotifyStateChanged(false);
            return;
        }

        outSampleRate = mixFmt->nSamplesPerSec;
        outChannels = mixFmt->nChannels;
        outIsFloat32 = IsFormatFloat32(mixFmt.Get());

        if (!outIsFloat32) {
            // Ask Windows Audio Engine to convert our float32 stream to the endpoint format.
            WAVEFORMATEXTENSIBLE fallbackFloat = MakeFloatFormat(outSampleRate, std::min<uint32_t>(outChannels, 2u));
            outChannels = fallbackFloat.Format.nChannels;
            outIsFloat32 = true;
            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                streamFlags,
                kBufferDuration100Ns,
                0,
                &fallbackFloat.Format,
                nullptr);
        } else {
            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                kBufferDuration100Ns,
                0,
                mixFmt.Get(),
                nullptr);
        }

        if (FAILED(hr)) {
            playing_.store(false, std::memory_order_release);
            NotifyStateChanged(false);
            return;
        }
    }

    ableton_core::UniqueHandle bufferReadyEvent(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!bufferReadyEvent) {
        playing_.store(false, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }

    hr = audioClient->SetEventHandle(bufferReadyEvent.Get());
    if (FAILED(hr)) {
        playing_.store(false, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }

    UINT32 bufferFrameCount = 0;
    hr = audioClient->GetBufferSize(&bufferFrameCount);
    if (FAILED(hr) || bufferFrameCount == 0) {
        playing_.store(false, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }

    ComPtr<IAudioRenderClient> renderClient;
    hr = audioClient->GetService(IID_PPV_ARGS(&renderClient));
    if (FAILED(hr)) {
        playing_.store(false, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }

    const double srcStepPerOutFrame = static_cast<double>(buffer->sampleRate) / static_cast<double>(outSampleRate);
    double srcFramePos = static_cast<double>(playheadFrame_.load(std::memory_order_acquire));

    // Apply a 2 ms micro-fade-in on start/seek so non-zero-crossing starts never click.
    const uint32_t fadeInTotalFrames = std::max<uint32_t>(1u, (outSampleRate * 2u) / 1000u);
    uint32_t fadeInProgress = 0;

    // 0 dB-center cosine stereo balance pan law (exact 0.0 at hard L/R, 1.0/1.0 at center).
    auto computePanGains = [](float panVal, float& outL, float& outR) noexcept {
        constexpr float kHalfPi = std::numbers::pi_v<float> * 0.5f;
        const float p = std::clamp(panVal, -1.0f, 1.0f);
        if (p >= 1.0f) {
            outL = 0.0f;
            outR = 1.0f;
        } else if (p <= -1.0f) {
            outL = 1.0f;
            outR = 0.0f;
        } else if (p > 0.0f) {
            outL = std::cos(p * kHalfPi);
            outR = 1.0f;
        } else if (p < 0.0f) {
            outL = 1.0f;
            outR = std::cos(-p * kHalfPi);
        } else {
            outL = 1.0f;
            outR = 1.0f;
        }
    };

    // 5 ms one-pole parameter smoother so slider drags stay zipper-free.
    const float smoothAlpha = 1.0f - std::exp(-1.0f / (0.005f * static_cast<float>(std::max<uint32_t>(1u, outSampleRate))));
    float smoothedGain = gain_.load(std::memory_order_acquire);
    float smoothedPanL = 1.0f;
    float smoothedPanR = 1.0f;
    computePanGains(pan_.load(std::memory_order_acquire), smoothedPanL, smoothedPanR);

    bool finishedNatural = false;
    bool draining = false;
    uint64_t drainStartTick = 0;
    const uint64_t drainMaxMs =
        (static_cast<uint64_t>(bufferFrameCount) * 1000ULL) /
        std::max<uint32_t>(1u, outSampleRate) + 80ULL;

    auto fillRenderBuffer = [&](UINT32 framesToWrite) -> bool {
        if (framesToWrite == 0) {
            return true;
        }

        BYTE* rawOut = nullptr;
        const HRESULT getHr = renderClient->GetBuffer(framesToWrite, &rawOut);
        if (FAILED(getHr)) {
            return false;
        }

        auto* outFloat = reinterpret_cast<float*>(rawOut);

        if (seekRequested_.exchange(false, std::memory_order_acq_rel)) {
            srcFramePos = static_cast<double>(seekTargetFrame_.load(std::memory_order_acquire));
            fadeInProgress = 0;
        }

        const uint64_t rStart = regionStartFrame_.load(std::memory_order_acquire);
        const uint64_t rEndRaw = regionEndFrame_.load(std::memory_order_acquire);
        const uint64_t rEnd = (rEndRaw > rStart && rEndRaw <= buffer->frameCount)
            ? rEndRaw
            : buffer->frameCount;
        const bool loop = loopEnabled_.load(std::memory_order_acquire);
        const float targetGain = gain_.load(std::memory_order_acquire);
        float targetPanL = 1.0f;
        float targetPanR = 1.0f;
        computePanGains(pan_.load(std::memory_order_acquire), targetPanL, targetPanR);
        const float semitones = pitchSemitones_.load(std::memory_order_acquire);
        const double pitchRatio = (semitones == 0.0f) ? 1.0 : std::pow(2.0, static_cast<double>(semitones) / 12.0);
        const double stepFrames = srcStepPerOutFrame * pitchRatio;
        bool blockClipped = false;
        UINT32 writtenFrames = 0;

        for (UINT32 f = 0; f < framesToWrite; ++f) {
            if (srcFramePos >= static_cast<double>(rEnd)) {
                if (loop && rEnd > rStart) {
                    srcFramePos = static_cast<double>(rStart);
                    fadeInProgress = 0;
                } else {
                    draining = true;
                    finishedNatural = true;
                    drainStartTick = ::GetTickCount64();
                    break;
                }
            }

            float left = 0.0f;
            float right = 0.0f;
            SampleFrameInterpolated(*buffer, srcFramePos, left, right);

            smoothedGain += (targetGain - smoothedGain) * smoothAlpha;
            smoothedPanL += (targetPanL - smoothedPanL) * smoothAlpha;
            smoothedPanR += (targetPanR - smoothedPanR) * smoothAlpha;

            float env = smoothedGain;
            if (fadeInProgress < fadeInTotalFrames) {
                env *= static_cast<float>(fadeInProgress) / static_cast<float>(fadeInTotalFrames);
                ++fadeInProgress;
            }

            left *= env * smoothedPanL;
            right *= env * smoothedPanR;

            if (std::fabs(left) >= 0.999f || std::fabs(right) >= 0.999f) {
                blockClipped = true;
            }

            float* dst = outFloat + static_cast<size_t>(f) * outChannels;
            if (outChannels == 1) {
                dst[0] = 0.5f * (left + right);
            } else {
                dst[0] = left;
                dst[1] = right;
                for (uint32_t ch = 2; ch < outChannels; ++ch) {
                    dst[ch] = 0.0f;
                }
            }

            srcFramePos += stepFrames;
            ++writtenFrames;
        }

        if (blockClipped) {
            const uint64_t now = ::GetTickCount64();
            if (now >= clipSuppressUntilTickMs_.load(std::memory_order_acquire)) {
                outputClipped_.store(true, std::memory_order_release);
                lastLiveClipTickMs_.store(now, std::memory_order_release);
            }
        }

        const uint64_t clampedCursor = std::min<uint64_t>(
            static_cast<uint64_t>(std::max(0.0, srcFramePos)),
            buffer->frameCount);
        playheadFrame_.store(clampedCursor, std::memory_order_release);

        return SUCCEEDED(renderClient->ReleaseBuffer(writtenFrames, 0));
    };

    // Pre-fill initial buffer before starting the WASAPI stream.
    if (!fillRenderBuffer(bufferFrameCount)) {
        playing_.store(false, std::memory_order_release);
        lastLiveClipTickMs_.store(0, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }

    hr = audioClient->Start();
    if (FAILED(hr)) {
        playing_.store(false, std::memory_order_release);
        lastLiveClipTickMs_.store(0, std::memory_order_release);
        NotifyStateChanged(false);
        return;
    }
    if (draining) {
        drainStartTick = ::GetTickCount64();
    }

    HANDLE waitHandles[2] = {stopEventHandle, bufferReadyEvent.Get()};

    while (playing_.load(std::memory_order_acquire)) {
        const DWORD waitTimeoutMs = draining ? 10u : 200u;
        const DWORD waitResult = ::WaitForMultipleObjects(2, waitHandles, FALSE, waitTimeoutMs);
        if (waitResult == WAIT_OBJECT_0) {
            break; // Stop event signaled.
        }
        if (waitResult != WAIT_OBJECT_0 + 1 && waitResult != WAIT_TIMEOUT) {
            break;
        }

        UINT32 paddingFrames = 0;
        hr = audioClient->GetCurrentPadding(&paddingFrames);
        if (FAILED(hr)) {
            break; // e.g., AUDCLNT_E_DEVICE_INVALIDATED
        }

        if (draining) {
            if (seekRequested_.load(std::memory_order_acquire)) {
                draining = false;
                finishedNatural = false;
            } else {
                const uint64_t elapsedDrainMs = ::GetTickCount64() - drainStartTick;
                if (paddingFrames == 0 || elapsedDrainMs >= drainMaxMs) {
                    break;
                }
                continue;
            }
        }

        const UINT32 availableFrames = (bufferFrameCount > paddingFrames)
            ? (bufferFrameCount - paddingFrames)
            : 0;
        if (availableFrames > 0) {
            if (!fillRenderBuffer(availableFrames)) {
                break;
            }
        }
    }

    audioClient->Stop();
    lastLiveClipTickMs_.store(0, std::memory_order_release);

    if (finishedNatural) {
        const uint64_t rStart = regionStartFrame_.load(std::memory_order_acquire);
        playheadFrame_.store(rStart, std::memory_order_release);
    }

    const bool stillMarkedPlaying = playing_.exchange(false, std::memory_order_acq_rel);
    if (stillMarkedPlaying) {
        NotifyStateChanged(false);
    }
}

} // namespace viewer
