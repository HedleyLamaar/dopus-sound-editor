#include "ableton_core/audio_dsp.h"
#include "ableton_core/win32_raii.h"

#include <windows.h>
#include <sndfile.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <numbers>
#include <vector>

namespace ableton_core {

namespace {

struct SndFileDeleter {
    void operator()(SNDFILE* sf) const noexcept {
        if (sf != nullptr) {
            ::sf_close(sf);
        }
    }
};

using UniqueSndFile = std::unique_ptr<SNDFILE, SndFileDeleter>;

std::wstring Utf8ToWide(const char* utf8) {
    if (utf8 == nullptr || *utf8 == '\0') {
        return {};
    }
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (len <= 1) {
        return {};
    }
    std::wstring result(static_cast<size_t>(len - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8, -1, result.data(), len);
    return result;
}

std::string WideToUtf8(std::wstring_view w) {
    if (w.empty()) {
        return {};
    }
    const int len = ::WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(len), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), result.data(), len, nullptr, nullptr);
    return result;
}

std::wstring FormatWin32Error(DWORD errCode) {
    LPWSTR buffer = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD length = ::FormatMessageW(
        flags,
        nullptr,
        errCode,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer),
        0,
        nullptr);
    std::wstring msg;
    if (length > 0 && buffer != nullptr) {
        msg.assign(buffer, length);
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
            msg.pop_back();
        }
        ::LocalFree(buffer);
    } else {
        msg = L"Win32 error " + std::to_wstring(errCode);
    }
    return msg;
}

std::wstring SanitizeFileStem(std::wstring_view name) {
    // Strip extension
    const size_t dot = name.find_last_of(L'.');
    std::wstring stem = (dot != std::wstring_view::npos && dot > 0)
        ? std::wstring(name.substr(0, dot))
        : std::wstring(name);

    for (wchar_t& ch : stem) {
        if (ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            ch = L'_';
        }
    }
    if (stem.empty()) {
        stem = L"sample";
    }
    if (stem.size() > 64) {
        stem.resize(64);
    }
    return stem;
}

std::wstring GetParentDir(std::wstring_view fullPath) {
    const size_t slash = fullPath.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) {
        return {};
    }
    return std::wstring(fullPath.substr(0, slash));
}

std::shared_ptr<AudioBuffer> FinalizeBuffer(
    const AudioBuffer& templateBuf,
    std::vector<float>&& samples,
    uint32_t channels,
    uint64_t frameCount) {
    auto out = std::make_shared<AudioBuffer>();
    out->filePath = templateBuf.filePath;
    out->fileName = templateBuf.fileName;
    out->formatLabel = templateBuf.formatLabel;
    out->sampleRate = templateBuf.sampleRate;
    out->channels = channels;
    out->frameCount = frameCount;
    out->fileSizeBytes = templateBuf.fileSizeBytes;
    out->samples = std::move(samples);
    out->markers = templateBuf.markers;
    out->markersFromFile = templateBuf.markersFromFile;

    float peak = 0.0f;
    for (float s : out->samples) {
        const float a = std::fabs(s);
        if (a > peak) {
            peak = a;
        }
    }

    out->peakLinear = peak;
    out->peakDbfs = (peak > 1e-7f) ? (20.0f * std::log10(peak)) : -144.0f;
    out->durationSeconds = (out->sampleRate > 0)
        ? static_cast<double>(frameCount) / static_cast<double>(out->sampleRate)
        : 0.0;
    out->pyramid.Build(out->samples, out->channels, out->frameCount);
    return out;
}

void NormalizeRange(uint64_t totalFrames, uint64_t& startFrame, uint64_t& endFrame) noexcept {
    if (endFrame == 0 || endFrame > totalFrames) {
        endFrame = totalFrames;
    }
    if (startFrame >= endFrame) {
        startFrame = 0;
        endFrame = totalFrames;
    }
}

float MonoSampleAt(const AudioBuffer& buf, uint64_t frame) noexcept {
    if (buf.channels == 1) {
        return buf.samples[static_cast<size_t>(frame)];
    }
    float sum = 0.0f;
    const size_t base = static_cast<size_t>(frame * buf.channels);
    for (uint32_t ch = 0; ch < buf.channels; ++ch) {
        sum += buf.samples[base + ch];
    }
    return sum / static_cast<float>(buf.channels);
}

void ApplyCosineFadesInPlace(
    std::vector<float>& interleaved,
    uint32_t channels,
    uint32_t sampleRate,
    uint64_t startFrame,
    uint64_t endFrame,
    float fadeMs) noexcept {
    if (endFrame <= startFrame || channels == 0 || sampleRate == 0) {
        return;
    }

    const uint64_t regionFrames = endFrame - startFrame;
    const uint64_t requestedFade = static_cast<uint64_t>(
        std::llround(static_cast<double>(sampleRate) * static_cast<double>(fadeMs) / 1000.0));
    const uint64_t fadeFrames = std::min<uint64_t>(requestedFade, regionFrames / 2);
    if (fadeFrames == 0) {
        return;
    }

    constexpr double kPi = std::numbers::pi;
    for (uint64_t i = 0; i < fadeFrames; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(fadeFrames);
        const float gain = static_cast<float>(0.5 * (1.0 - std::cos(kPi * t)));

        const size_t inBase = static_cast<size_t>((startFrame + i) * channels);
        const size_t outBase = static_cast<size_t>((endFrame - 1 - i) * channels);
        for (uint32_t ch = 0; ch < channels; ++ch) {
            interleaved[inBase + ch] *= gain;
            interleaved[outBase + ch] *= gain;
        }
    }
}

std::wstring GetTempBounceDirectory() {
    wchar_t tempPath[MAX_PATH]{};
    const DWORD len = ::GetTempPathW(MAX_PATH, tempPath);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    std::wstring dir(tempPath, len);
    if (!dir.empty() && dir.back() != L'\\') {
        dir.push_back(L'\\');
    }
    dir += L"DOpusAbletonSlices";
    ::CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

} // namespace

uint64_t SnapToZeroCrossing(
    const AudioBuffer& buf,
    uint64_t targetFrame,
    uint32_t searchRadiusFrames) noexcept {
    if (buf.frameCount < 2 || buf.channels == 0) {
        return 0;
    }

    targetFrame = std::min<uint64_t>(targetFrame, buf.frameCount - 1);
    const uint64_t minF = (targetFrame > searchRadiusFrames) ? (targetFrame - searchRadiusFrames) : 1;
    const uint64_t maxF = std::min<uint64_t>(targetFrame + searchRadiusFrames, buf.frameCount - 1);

    uint64_t bestCrossing = targetFrame;
    uint64_t bestCrossingDist = std::numeric_limits<uint64_t>::max();

    uint64_t minAbsFrame = targetFrame;
    float minAbsVal = std::fabs(MonoSampleAt(buf, targetFrame));

    for (uint64_t f = minF; f <= maxF; ++f) {
        const float prev = MonoSampleAt(buf, f - 1);
        const float curr = MonoSampleAt(buf, f);
        const float absCurr = std::fabs(curr);

        if (absCurr < minAbsVal) {
            minAbsVal = absCurr;
            minAbsFrame = f;
        }

        const bool crossed = (prev <= 0.0f && curr >= 0.0f) || (prev >= 0.0f && curr <= 0.0f);
        if (crossed) {
            const uint64_t candidate = (std::fabs(prev) < absCurr) ? (f - 1) : f;
            const uint64_t dist = (candidate >= targetFrame)
                ? (candidate - targetFrame)
                : (targetFrame - candidate);
            if (dist < bestCrossingDist) {
                bestCrossingDist = dist;
                bestCrossing = candidate;
            }
        }
    }

    if (bestCrossingDist != std::numeric_limits<uint64_t>::max()) {
        return bestCrossing;
    }
    return minAbsFrame;
}

bool SnapSelectionToAudioBounds(
    const AudioBuffer& buf,
    uint64_t& startFrame,
    uint64_t& endFrame,
    float thresholdDbfs,
    uint32_t zeroCrossRadiusFrames) noexcept {
    if (buf.frameCount < 2 || buf.channels == 0) {
        return false;
    }

    const uint64_t lo = std::min(startFrame, endFrame);
    const uint64_t hi = std::min<uint64_t>(std::max(startFrame, endFrame), buf.frameCount);
    if (hi <= lo + 8) {
        return false;
    }

    float maxPeak = 0.0f;
    for (uint64_t f = lo; f < hi; ++f) {
        const size_t base = static_cast<size_t>(f * buf.channels);
        for (uint32_t ch = 0; ch < buf.channels; ++ch) {
            maxPeak = std::max(maxPeak, std::fabs(buf.samples[base + ch]));
        }
    }
    if (maxPeak <= 1e-6f) {
        return false;
    }

    const float thresholdLin = std::pow(10.0f, std::clamp(thresholdDbfs, -84.0f, -6.0f) / 20.0f);
    const float effectiveThresh = (maxPeak >= thresholdLin) ? thresholdLin : (maxPeak * 0.1f);

    uint64_t firstActive = hi;
    for (uint64_t f = lo; f < hi; ++f) {
        const size_t base = static_cast<size_t>(f * buf.channels);
        bool active = false;
        for (uint32_t ch = 0; ch < buf.channels; ++ch) {
            if (std::fabs(buf.samples[base + ch]) >= effectiveThresh) {
                active = true;
                break;
            }
        }
        if (active) {
            firstActive = f;
            break;
        }
    }
    if (firstActive >= hi) {
        return false;
    }

    uint64_t lastActive = firstActive;
    for (uint64_t f = hi; f > firstActive; --f) {
        const uint64_t idx = f - 1;
        const size_t base = static_cast<size_t>(idx * buf.channels);
        bool active = false;
        for (uint32_t ch = 0; ch < buf.channels; ++ch) {
            if (std::fabs(buf.samples[base + ch]) >= effectiveThresh) {
                active = true;
                break;
            }
        }
        if (active) {
            lastActive = idx;
            break;
        }
    }
    if (lastActive < firstActive) {
        return false;
    }

    // Start edge: walk backward from onset if leading silence was trimmed so attack stays intact.
    uint64_t snappedStart = lo;
    if (firstActive > lo) {
        const uint64_t minWalk = (firstActive > zeroCrossRadiusFrames)
            ? std::max<uint64_t>(lo, firstActive - zeroCrossRadiusFrames)
            : lo;
        bool found = false;
        for (uint64_t f = firstActive; f > minWalk; --f) {
            const float prev = MonoSampleAt(buf, f - 1);
            const float curr = MonoSampleAt(buf, f);
            if (std::fabs(prev) <= 1e-6f) {
                snappedStart = f - 1;
                found = true;
                break;
            }
            if ((prev <= 0.0f && curr >= 0.0f) || (prev >= 0.0f && curr <= 0.0f)) {
                snappedStart = (std::fabs(prev) <= std::fabs(curr)) ? (f - 1) : f;
                found = true;
                break;
            }
        }
        if (!found) {
            snappedStart = std::clamp(
                SnapToZeroCrossing(buf, firstActive, zeroCrossRadiusFrames),
                lo,
                lastActive);
        }
    } else {
        snappedStart = SnapToZeroCrossing(buf, lo, zeroCrossRadiusFrames);
    }

    // End edge: walk forward from release tail if trailing silence was trimmed so tail stays intact.
    uint64_t snappedEnd = hi;
    if (lastActive + 1 < hi) {
        const uint64_t maxWalk = std::min<uint64_t>(hi - 1, lastActive + zeroCrossRadiusFrames);
        bool found = false;
        for (uint64_t f = lastActive + 1; f <= maxWalk; ++f) {
            const float prev = MonoSampleAt(buf, f - 1);
            const float curr = MonoSampleAt(buf, f);
            if (std::fabs(curr) <= 1e-6f) {
                snappedEnd = std::min<uint64_t>(hi, f + 1);
                found = true;
                break;
            }
            if ((prev <= 0.0f && curr >= 0.0f) || (prev >= 0.0f && curr <= 0.0f)) {
                const uint64_t cross = (std::fabs(prev) <= std::fabs(curr)) ? (f - 1) : f;
                snappedEnd = std::min<uint64_t>(hi, cross + 1);
                found = true;
                break;
            }
        }
        if (!found) {
            snappedEnd = std::min<uint64_t>(
                hi,
                SnapToZeroCrossing(buf, lastActive, zeroCrossRadiusFrames) + 1);
        }
    } else if (hi < buf.frameCount) {
        snappedEnd = SnapToZeroCrossing(buf, hi, zeroCrossRadiusFrames);
    } else {
        snappedEnd = hi;
    }

    if (snappedEnd <= snappedStart + 8) {
        return false;
    }

    startFrame = snappedStart;
    endFrame = snappedEnd;
    return true;
}

DspResult DspTrimToSelection(
    const AudioBuffer& buf,
    uint64_t startFrame,
    uint64_t endFrame) {
    if (buf.frameCount == 0 || endFrame <= startFrame || endFrame > buf.frameCount) {
        return {nullptr, L"Select a valid region before trimming."};
    }

    const uint64_t newFrames = endFrame - startFrame;
    const size_t startIdx = static_cast<size_t>(startFrame * buf.channels);
    const size_t endIdx = static_cast<size_t>(endFrame * buf.channels);

    std::vector<float> trimmed(buf.samples.begin() + startIdx, buf.samples.begin() + endIdx);
    auto out = FinalizeBuffer(buf, std::move(trimmed), buf.channels, newFrames);
    out->markers.clear();
    for (const auto& m : buf.markers) {
        if (m.frame >= startFrame && m.frame < endFrame) {
            out->markers.push_back(AudioMarker{m.frame - startFrame, m.label});
        }
    }
    return {std::move(out), std::format(L"Trimmed to {:.2f}s", static_cast<double>(newFrames) / buf.sampleRate)};
}

DspResult DspStripSilence(
    const AudioBuffer& buf,
    float thresholdDbfs,
    float padMs) {
    if (buf.frameCount == 0 || buf.channels == 0) {
        return {nullptr, L"No audio loaded."};
    }

    const float thresholdLin = std::pow(10.0f, thresholdDbfs / 20.0f);
    uint64_t firstActive = buf.frameCount;
    uint64_t lastActive = 0;

    for (uint64_t f = 0; f < buf.frameCount; ++f) {
        const size_t base = static_cast<size_t>(f * buf.channels);
        bool active = false;
        for (uint32_t ch = 0; ch < buf.channels; ++ch) {
            if (std::fabs(buf.samples[base + ch]) >= thresholdLin) {
                active = true;
                break;
            }
        }
        if (active) {
            if (firstActive == buf.frameCount) {
                firstActive = f;
            }
            lastActive = f;
        }
    }

    if (firstActive >= buf.frameCount || lastActive < firstActive) {
        return {nullptr, L"Audio is entirely below silence threshold."};
    }

    const uint64_t padFrames = static_cast<uint64_t>(
        std::llround(static_cast<double>(buf.sampleRate) * static_cast<double>(padMs) / 1000.0));
    uint64_t startFrame = (firstActive > padFrames) ? (firstActive - padFrames) : 0;
    uint64_t endFrame = std::min<uint64_t>(buf.frameCount, lastActive + 1 + padFrames);

    startFrame = SnapToZeroCrossing(buf, startFrame, 128);
    if (endFrame < buf.frameCount) {
        endFrame = std::min<uint64_t>(buf.frameCount, SnapToZeroCrossing(buf, endFrame - 1, 128) + 1);
    }

    if (startFrame == 0 && endFrame == buf.frameCount) {
        return {nullptr, L"No leading/trailing silence detected."};
    }

    auto res = DspTrimToSelection(buf, startFrame, endFrame);
    if (res.Ok()) {
        res.message = std::format(L"Stripped silence ({:.2f}s)", res.buffer->durationSeconds);
    }
    return res;
}

DspResult DspApplyGain(
    const AudioBuffer& buf,
    float gainDb,
    uint64_t startFrame,
    uint64_t endFrame) {
    if (buf.frameCount == 0 || buf.channels == 0) {
        return {nullptr, L"No audio loaded."};
    }

    const float clampedDb = std::clamp(gainDb, -48.0f, 48.0f);
    if (std::fabs(clampedDb) < 0.01f) {
        return {nullptr, L"Gain unchanged (0.0 dB)."};
    }

    NormalizeRange(buf.frameCount, startFrame, endFrame);

    const float gain = std::pow(10.0f, clampedDb / 20.0f);
    const size_t startIdx = static_cast<size_t>(startFrame * buf.channels);
    const size_t endIdx = static_cast<size_t>(endFrame * buf.channels);

    std::vector<float> outSamples = buf.samples;
    for (size_t i = startIdx; i < endIdx; ++i) {
        outSamples[i] = std::clamp(outSamples[i] * gain, -1.0f, 1.0f);
    }

    auto out = FinalizeBuffer(buf, std::move(outSamples), buf.channels, buf.frameCount);
    return {std::move(out), std::format(L"Applied gain {:+.1f} dB", clampedDb)};
}

DspResult DspNormalizePeak(
    const AudioBuffer& buf,
    float targetDbfs,
    uint64_t startFrame,
    uint64_t endFrame) {
    if (buf.frameCount == 0 || buf.channels == 0) {
        return {nullptr, L"No audio loaded."};
    }

    NormalizeRange(buf.frameCount, startFrame, endFrame);

    float peak = 0.0f;
    const size_t startIdx = static_cast<size_t>(startFrame * buf.channels);
    const size_t endIdx = static_cast<size_t>(endFrame * buf.channels);
    for (size_t i = startIdx; i < endIdx; ++i) {
        peak = std::max(peak, std::fabs(buf.samples[i]));
    }

    if (peak <= 1e-7f) {
        return {nullptr, L"Selected audio is silent; cannot normalize."};
    }

    const float targetLin = std::pow(10.0f, targetDbfs / 20.0f);
    const float gain = targetLin / peak;

    std::vector<float> outSamples = buf.samples;
    for (size_t i = startIdx; i < endIdx; ++i) {
        outSamples[i] = std::clamp(outSamples[i] * gain, -1.0f, 1.0f);
    }

    auto out = FinalizeBuffer(buf, std::move(outSamples), buf.channels, buf.frameCount);
    return {std::move(out), std::format(L"Normalized peak to {:+.1f} dBFS", targetDbfs)};
}

DspResult DspRemoveDcOffset(
    const AudioBuffer& buf,
    uint64_t startFrame,
    uint64_t endFrame) {
    if (buf.frameCount == 0 || buf.channels == 0) {
        return {nullptr, L"No audio loaded."};
    }

    NormalizeRange(buf.frameCount, startFrame, endFrame);
    const uint64_t count = endFrame - startFrame;
    if (count == 0) {
        return {nullptr, L"Empty range."};
    }

    std::vector<double> means(buf.channels, 0.0);
    for (uint64_t f = startFrame; f < endFrame; ++f) {
        const size_t base = static_cast<size_t>(f * buf.channels);
        for (uint32_t ch = 0; ch < buf.channels; ++ch) {
            means[ch] += static_cast<double>(buf.samples[base + ch]);
        }
    }
    for (double& m : means) {
        m /= static_cast<double>(count);
    }

    std::vector<float> outSamples = buf.samples;
    for (uint64_t f = startFrame; f < endFrame; ++f) {
        const size_t base = static_cast<size_t>(f * buf.channels);
        for (uint32_t ch = 0; ch < buf.channels; ++ch) {
            outSamples[base + ch] = std::clamp(
                outSamples[base + ch] - static_cast<float>(means[ch]),
                -1.0f,
                1.0f);
        }
    }

    auto out = FinalizeBuffer(buf, std::move(outSamples), buf.channels, buf.frameCount);
    return {std::move(out), L"Removed DC offset"};
}

DspResult DspSumToMono(const AudioBuffer& buf) {
    if (buf.frameCount == 0 || buf.channels == 0) {
        return {nullptr, L"No audio loaded."};
    }
    if (buf.channels == 1) {
        return {nullptr, L"Audio is already mono."};
    }

    std::vector<float> mono(static_cast<size_t>(buf.frameCount));
    const float invCh = 1.0f / static_cast<float>(buf.channels);
    for (uint64_t f = 0; f < buf.frameCount; ++f) {
        const size_t base = static_cast<size_t>(f * buf.channels);
        float sum = 0.0f;
        for (uint32_t ch = 0; ch < buf.channels; ++ch) {
            sum += buf.samples[base + ch];
        }
        mono[static_cast<size_t>(f)] = std::clamp(sum * invCh, -1.0f, 1.0f);
    }

    auto out = FinalizeBuffer(buf, std::move(mono), 1, buf.frameCount);
    return {std::move(out), L"Summed to mono"};
}

DspResult DspReverse(
    const AudioBuffer& buf,
    uint64_t startFrame,
    uint64_t endFrame) {
    if (buf.frameCount == 0 || buf.channels == 0) {
        return {nullptr, L"No audio loaded."};
    }

    NormalizeRange(buf.frameCount, startFrame, endFrame);
    std::vector<float> outSamples = buf.samples;

    uint64_t lo = startFrame;
    uint64_t hi = endFrame - 1;
    while (lo < hi) {
        const size_t loBase = static_cast<size_t>(lo * buf.channels);
        const size_t hiBase = static_cast<size_t>(hi * buf.channels);
        for (uint32_t ch = 0; ch < buf.channels; ++ch) {
            std::swap(outSamples[loBase + ch], outSamples[hiBase + ch]);
        }
        ++lo;
        --hi;
    }

    auto out = FinalizeBuffer(buf, std::move(outSamples), buf.channels, buf.frameCount);
    for (auto& m : out->markers) {
        if (m.frame >= startFrame && m.frame < endFrame) {
            m.frame = (endFrame - 1) - (m.frame - startFrame);
        }
    }
    std::sort(out->markers.begin(), out->markers.end(),
        [](const AudioMarker& a, const AudioMarker& b) noexcept {
            return a.frame < b.frame;
        });
    return {std::move(out), L"Reversed audio"};
}

DspResult DspApplyMicroFades(
    const AudioBuffer& buf,
    float fadeMs,
    uint64_t startFrame,
    uint64_t endFrame) {
    if (buf.frameCount == 0 || buf.channels == 0) {
        return {nullptr, L"No audio loaded."};
    }

    NormalizeRange(buf.frameCount, startFrame, endFrame);
    std::vector<float> outSamples = buf.samples;
    ApplyCosineFadesInPlace(outSamples, buf.channels, buf.sampleRate, startFrame, endFrame, fadeMs);

    auto out = FinalizeBuffer(buf, std::move(outSamples), buf.channels, buf.frameCount);
    return {std::move(out), std::format(L"Applied {:.1f} ms micro-fades", fadeMs)};
}

bool SaveAudioWavAtomic(
    const AudioBuffer& buf,
    std::wstring_view targetPath,
    std::wstring& outError,
    uint64_t startFrame,
    uint64_t endFrame,
    bool applyMicroFades) {
    if (buf.frameCount == 0 || buf.channels == 0 || targetPath.empty()) {
        outError = L"Invalid audio buffer or target path.";
        return false;
    }

    NormalizeRange(buf.frameCount, startFrame, endFrame);
    const uint64_t writeFrames = endFrame - startFrame;
    const size_t startIdx = static_cast<size_t>(startFrame * buf.channels);
    const size_t endIdx = static_cast<size_t>(endFrame * buf.channels);

    const float* dataPtr = buf.samples.data() + startIdx;
    std::vector<float> fadedCopy;
    if (applyMicroFades) {
        fadedCopy.assign(buf.samples.begin() + startIdx, buf.samples.begin() + endIdx);
        ApplyCosineFadesInPlace(fadedCopy, buf.channels, buf.sampleRate, 0, writeFrames, 2.5f);
        dataPtr = fadedCopy.data();
    }

    const std::wstring targetStr(targetPath);
    const std::wstring tempStr = std::format(L"{}.dopus_tmp_{}", targetStr, ::GetTickCount64());

    SF_INFO sfInfo{};
    sfInfo.samplerate = static_cast<int>(buf.sampleRate);
    sfInfo.channels = static_cast<int>(buf.channels);
    sfInfo.format = SF_FORMAT_WAV | SF_FORMAT_PCM_24;

    {
        UniqueSndFile sndFile(::sf_wchar_open(tempStr.c_str(), SFM_WRITE, &sfInfo));
        if (!sndFile) {
            outError = L"Failed to create WAV file: " + Utf8ToWide(::sf_strerror(nullptr));
            return false;
        }

        // Write RIFF 'cue ' + LIST/adtl/labl chunks for any markers inside [startFrame, endFrame).
        if (!buf.markers.empty()) {
            SF_CUES cues{};
            uint32_t outCount = 0;
            for (const auto& m : buf.markers) {
                if (outCount >= 100u) {
                    break;
                }
                if (m.frame < startFrame || m.frame >= endFrame) {
                    continue;
                }
                const uint64_t relFrame = m.frame - startFrame;
                if (relFrame > std::numeric_limits<uint32_t>::max()) {
                    continue;
                }
                SF_CUE_POINT& pt = cues.cue_points[outCount];
                pt.indx = static_cast<int32_t>(outCount + 1u);
                pt.position = static_cast<uint32_t>(relFrame);
                pt.fcc_chunk = 0x61746164; // 'data'
                pt.chunk_start = 0;
                pt.block_start = 0;
                pt.sample_offset = static_cast<uint32_t>(relFrame);

                const std::string utf8Label = WideToUtf8(m.label);
                const size_t copyLen = std::min<size_t>(utf8Label.size(), sizeof(pt.name) - 1);
                if (copyLen > 0) {
                    std::memcpy(pt.name, utf8Label.data(), copyLen);
                }
                pt.name[copyLen] = '\0';
                ++outCount;
            }

            if (outCount > 0) {
                cues.cue_count = outCount;
                ::sf_command(sndFile.get(), SFC_SET_CUE, &cues, sizeof(cues));
            }
        }

        const sf_count_t written = ::sf_writef_float(sndFile.get(), dataPtr, static_cast<sf_count_t>(writeFrames));
        if (written != static_cast<sf_count_t>(writeFrames)) {
            outError = L"Short write while saving WAV: " + Utf8ToWide(::sf_strerror(sndFile.get()));
            sndFile.reset();
            ::DeleteFileW(tempStr.c_str());
            return false;
        }
        ::sf_write_sync(sndFile.get());
        // Handle closes cleanly when leaving scope before atomic rename.
    }

    if (!::MoveFileExW(tempStr.c_str(), targetStr.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        outError = L"Failed to commit WAV file: " + FormatWin32Error(::GetLastError());
        ::DeleteFileW(tempStr.c_str());
        return false;
    }

    return true;
}

SplitStereoResult SplitStereoToDualMonoFiles(
    const AudioBuffer& buf,
    std::wstring_view targetDir) {
    SplitStereoResult res;
    if (buf.channels < 2 || buf.frameCount == 0) {
        res.errorMessage = L"Split L/R requires stereo audio.";
        return res;
    }

    std::wstring dir = targetDir.empty() ? GetParentDir(buf.filePath) : std::wstring(targetDir);
    if (dir.empty()) {
        res.errorMessage = L"Cannot determine destination directory.";
        return res;
    }

    const std::wstring stem = SanitizeFileStem(buf.fileName);
    res.leftPath = dir + L"\\" + stem + L"_L.wav";
    res.rightPath = dir + L"\\" + stem + L"_R.wav";

    std::vector<float> leftSamples(static_cast<size_t>(buf.frameCount));
    std::vector<float> rightSamples(static_cast<size_t>(buf.frameCount));

    for (uint64_t f = 0; f < buf.frameCount; ++f) {
        const size_t base = static_cast<size_t>(f * buf.channels);
        leftSamples[static_cast<size_t>(f)] = buf.samples[base];
        rightSamples[static_cast<size_t>(f)] = buf.samples[base + 1];
    }

    AudioBuffer leftBuf{};
    leftBuf.sampleRate = buf.sampleRate;
    leftBuf.channels = 1;
    leftBuf.frameCount = buf.frameCount;
    leftBuf.samples = std::move(leftSamples);

    AudioBuffer rightBuf{};
    rightBuf.sampleRate = buf.sampleRate;
    rightBuf.channels = 1;
    rightBuf.frameCount = buf.frameCount;
    rightBuf.samples = std::move(rightSamples);

    if (!SaveAudioWavAtomic(leftBuf, res.leftPath, res.errorMessage)) {
        return res;
    }
    if (!SaveAudioWavAtomic(rightBuf, res.rightPath, res.errorMessage)) {
        return res;
    }

    res.ok = true;
    return res;
}

MarkerSliceExportResult ExportSlicesFromMarkers(
    const AudioBuffer& buf,
    bool snapZeroCrossings,
    float fadeMs,
    std::wstring_view targetDir) {
    MarkerSliceExportResult res;
    if (buf.frameCount == 0 || buf.channels == 0 || buf.markers.empty()) {
        res.errorMessage = L"Place at least one marker before splitting at markers.";
        return res;
    }

    std::wstring dir = targetDir.empty() ? GetParentDir(buf.filePath) : std::wstring(targetDir);
    if (dir.empty()) {
        res.errorMessage = L"Cannot determine destination directory.";
        return res;
    }

    struct Boundary {
        uint64_t frame;
        std::wstring label;
    };

    std::vector<Boundary> bounds;
    bounds.push_back(Boundary{0, L"start"});

    auto sortedMarkers = buf.markers;
    std::sort(sortedMarkers.begin(), sortedMarkers.end(),
        [](const AudioMarker& a, const AudioMarker& b) noexcept {
            return a.frame < b.frame;
        });

    for (const auto& m : sortedMarkers) {
        uint64_t f = std::min<uint64_t>(m.frame, buf.frameCount - 1);
        if (snapZeroCrossings) {
            f = SnapToZeroCrossing(buf, f, 256);
        }
        if (f > bounds.back().frame + 8 && f + 8 < buf.frameCount) {
            bounds.push_back(Boundary{f, m.label});
        }
    }
    bounds.push_back(Boundary{buf.frameCount, L"end"});

    if (bounds.size() < 3) {
        res.errorMessage = L"Markers must sit inside the sample to create multiple slices.";
        return res;
    }

    const std::wstring stem = SanitizeFileStem(buf.fileName);
    const size_t segCount = bounds.size() - 1;

    for (size_t i = 0; i < segCount; ++i) {
        const uint64_t s0 = bounds[i].frame;
        const uint64_t s1 = bounds[i + 1].frame;
        if (s1 <= s0 + 8) {
            continue;
        }

        std::wstring tag = SanitizeFileStem(bounds[i].label);
        if (tag.size() > 24) {
            tag.resize(24);
        }
        const std::wstring slicePath = std::format(L"{}\\{}_m{:02}_{}.wav", dir, stem, i + 1, tag);

        AudioBuffer sliceBuf{};
        sliceBuf.sampleRate = buf.sampleRate;
        sliceBuf.channels = buf.channels;
        sliceBuf.frameCount = s1 - s0;
        const size_t idx0 = static_cast<size_t>(s0 * buf.channels);
        const size_t idx1 = static_cast<size_t>(s1 * buf.channels);
        sliceBuf.samples.assign(buf.samples.begin() + idx0, buf.samples.begin() + idx1);
        if (fadeMs > 0.0f) {
            ApplyCosineFadesInPlace(sliceBuf.samples, sliceBuf.channels, sliceBuf.sampleRate, 0, sliceBuf.frameCount, fadeMs);
        }

        std::wstring err;
        if (!SaveAudioWavAtomic(sliceBuf, slicePath, err, 0, sliceBuf.frameCount, false)) {
            res.errorMessage = err;
            return res;
        }
        res.exportedPaths.push_back(slicePath);
    }

    if (res.exportedPaths.empty()) {
        res.errorMessage = L"No valid slices produced from markers.";
        return res;
    }
    res.ok = true;
    return res;
}

std::wstring BounceSelectionToTempWav(
    const AudioBuffer& buf,
    uint64_t startFrame,
    uint64_t endFrame,
    bool applyMicroFades,
    std::wstring& outError,
    std::wstring_view tagSuffix) {
    if (buf.frameCount == 0 || buf.channels == 0) {
        outError = L"No audio loaded to bounce.";
        return {};
    }

    NormalizeRange(buf.frameCount, startFrame, endFrame);

    const std::wstring tempDir = GetTempBounceDirectory();
    if (tempDir.empty()) {
        outError = L"Failed to access temporary bounce directory.";
        return {};
    }

    const std::wstring stem = SanitizeFileStem(buf.fileName);
    const uint64_t startMs = (startFrame * 1000ULL) / std::max<uint32_t>(1u, buf.sampleRate);
    const uint64_t endMs = (endFrame * 1000ULL) / std::max<uint32_t>(1u, buf.sampleRate);

    std::wstring cleanTag;
    if (!tagSuffix.empty()) {
        cleanTag = SanitizeFileStem(tagSuffix);
        if (cleanTag.size() > 24) {
            cleanTag.resize(24);
        }
    }

    std::wstring outPath;
    if (startFrame == 0 && endFrame == buf.frameCount) {
        outPath = std::format(L"{}\\{}_processed.wav", tempDir, stem);
    } else if (!cleanTag.empty()) {
        outPath = std::format(L"{}\\{}_{}_{}ms-{}ms.wav", tempDir, stem, cleanTag, startMs, endMs);
    } else {
        outPath = std::format(L"{}\\{}_{}ms-{}ms.wav", tempDir, stem, startMs, endMs);
    }

    if (!SaveAudioWavAtomic(buf, outPath, outError, startFrame, endFrame, applyMicroFades)) {
        return {};
    }

    return outPath;
}

void CleanupOldTempBounces(uint32_t maxAgeHours) noexcept {
    const std::wstring tempDir = GetTempBounceDirectory();
    if (tempDir.empty()) {
        return;
    }

    FILETIME nowFt{};
    ::GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER nowUl{};
    nowUl.LowPart = nowFt.dwLowDateTime;
    nowUl.HighPart = nowFt.dwHighDateTime;

    const uint64_t maxAgeTicks = static_cast<uint64_t>(maxAgeHours) * 3600ULL * 10'000'000ULL;

    WIN32_FIND_DATAW findData{};
    const std::wstring pattern = tempDir + L"\\*.wav";
    HANDLE findHandle = ::FindFirstFileW(pattern.c_str(), &findData);
    if (findHandle == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        if ((findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        ULARGE_INTEGER fileUl{};
        fileUl.LowPart = findData.ftLastWriteTime.dwLowDateTime;
        fileUl.HighPart = findData.ftLastWriteTime.dwHighDateTime;

        if (nowUl.QuadPart > fileUl.QuadPart && (nowUl.QuadPart - fileUl.QuadPart) > maxAgeTicks) {
            const std::wstring full = tempDir + L"\\" + findData.cFileName;
            ::DeleteFileW(full.c_str());
        }
    } while (::FindNextFileW(findHandle, &findData));

    ::FindClose(findHandle);
}

} // namespace ableton_core
