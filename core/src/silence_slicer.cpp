#include "ableton_core/silence_slicer.h"
#include "ableton_core/audio_dsp.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <string>

namespace ableton_core {

namespace {

std::wstring GetParentDir(std::wstring_view fullPath) {
    const size_t slash = fullPath.find_last_of(L"\\/");
    return (slash == std::wstring_view::npos) ? std::wstring{} : std::wstring(fullPath.substr(0, slash));
}

std::wstring ExtractSanitizedStem(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring_view name = (slash == std::wstring_view::npos) ? path : path.substr(slash + 1);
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
        stem = L"slice";
    }
    return stem;
}

bool FrameAboveThreshold(const AudioBuffer& buf, uint64_t frame, float thresholdLin) noexcept {
    const size_t base = static_cast<size_t>(frame * buf.channels);
    for (uint32_t ch = 0; ch < buf.channels; ++ch) {
        if (std::fabs(buf.samples[base + ch]) >= thresholdLin) {
            return true;
        }
    }
    return false;
}

} // namespace

std::vector<SliceRegion> DetectSilenceSlices(
    const AudioBuffer& buf,
    const SliceOptions& opts) {
    std::vector<SliceRegion> slices;
    if (buf.frameCount == 0 || buf.channels == 0 || buf.sampleRate == 0) {
        return slices;
    }

    const float thresholdLin = std::pow(10.0f, opts.thresholdDbfs / 20.0f);
    const uint64_t minSilenceFrames = static_cast<uint64_t>(
        std::llround(static_cast<double>(buf.sampleRate) * std::max(1.0f, opts.minSilenceMs) / 1000.0));
    const uint64_t minSliceFrames = static_cast<uint64_t>(
        std::llround(static_cast<double>(buf.sampleRate) * std::max(1.0f, opts.minSliceMs) / 1000.0));
    const uint64_t padFrames = static_cast<uint64_t>(
        std::llround(static_cast<double>(buf.sampleRate) * std::max(0.0f, opts.padMs) / 1000.0));

    bool inRegion = false;
    uint64_t regionStart = 0;
    uint64_t lastActiveFrame = 0;
    uint64_t silentRun = 0;

    auto commitRegion = [&](uint64_t rawStart, uint64_t rawEndExclusive) {
        if (rawEndExclusive <= rawStart) {
            return;
        }
        if ((rawEndExclusive - rawStart) < minSliceFrames) {
            return;
        }
        uint64_t s = (rawStart > padFrames) ? (rawStart - padFrames) : 0;
        uint64_t e = std::min<uint64_t>(buf.frameCount, rawEndExclusive + padFrames);
        if (opts.snapZeroCrossings) {
            s = SnapToZeroCrossing(buf, s, 256);
            if (e > 0 && e < buf.frameCount) {
                e = std::min<uint64_t>(buf.frameCount, SnapToZeroCrossing(buf, e - 1, 256) + 1);
            }
        }
        if (e > s + 16) {
            if (!slices.empty() && s < slices.back().endFrame) {
                s = slices.back().endFrame;
            }
            if (e > s + 16) {
                slices.push_back(SliceRegion{s, e});
            }
        }
    };

    for (uint64_t f = 0; f < buf.frameCount; ++f) {
        const bool active = FrameAboveThreshold(buf, f, thresholdLin);
        if (active) {
            if (!inRegion) {
                inRegion = true;
                regionStart = f;
            }
            lastActiveFrame = f;
            silentRun = 0;
        } else if (inRegion) {
            ++silentRun;
            if (silentRun >= minSilenceFrames) {
                commitRegion(regionStart, lastActiveFrame + 1);
                inRegion = false;
                silentRun = 0;
            }
        }
    }

    if (inRegion) {
        commitRegion(regionStart, lastActiveFrame + 1);
    }

    return slices;
}

SliceExportResult BatchSliceFileBySilence(
    std::wstring_view inputFile,
    const SliceOptions& opts) {
    SliceExportResult result;

    const AudioLoadResult loadRes = LoadAudioFileNoLock(inputFile);
    if (!loadRes.Ok()) {
        result.errorMessage = loadRes.errorMessage.empty()
            ? L"Failed to decode input audio file."
            : loadRes.errorMessage;
        return result;
    }

    const auto& buf = *loadRes.buffer;
    const std::vector<SliceRegion> regions = DetectSilenceSlices(buf, opts);
    if (regions.empty()) {
        result.errorMessage = L"No audio slices detected above the configured silence threshold.";
        return result;
    }

    std::wstring outDir = opts.outputDir.empty() ? GetParentDir(inputFile) : opts.outputDir;
    if (outDir.empty()) {
        result.errorMessage = L"Could not determine output directory.";
        return result;
    }
    ::CreateDirectoryW(outDir.c_str(), nullptr);

    const std::wstring stem = ExtractSanitizedStem(inputFile);
    for (size_t i = 0; i < regions.size(); ++i) {
        const std::wstring outPath = std::format(L"{}\\{}_{:03}.wav", outDir, stem, i + 1);
        std::wstring err;
        if (!SaveAudioWavAtomic(buf, outPath, err, regions[i].startFrame, regions[i].endFrame, opts.applyMicroFades)) {
            result.errorMessage = err;
            return result;
        }
        result.exportedPaths.push_back(outPath);
    }

    result.ok = true;
    return result;
}

} // namespace ableton_core
