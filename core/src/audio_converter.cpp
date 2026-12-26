#include "ableton_core/audio_converter.h"
#include "ableton_core/win32_raii.h"

#include <windows.h>
#include <sndfile.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cwctype>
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

std::wstring ToLowerCopy(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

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

bool FileExistsW(const std::wstring& path) noexcept {
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

uint64_t GetFileSizeBytesW(const std::wstring& path) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return 0;
    }
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
}

std::wstring FormatSizeShort(uint64_t bytes) {
    if (bytes >= 1024ULL * 1024ULL) {
        return std::format(L"{:.2f} MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    }
    if (bytes >= 1024ULL) {
        return std::format(L"{:.1f} KB", static_cast<double>(bytes) / 1024.0);
    }
    return std::format(L"{} B", bytes);
}

// Clamps sample rate to valid MPEG Layer III rates when converting to MP3.
uint32_t ResolveOutputSampleRate(uint32_t srcRate, uint32_t requestedRate, ConvertFormat format) noexcept {
    uint32_t rate = (requestedRate > 0) ? requestedRate : srcRate;
    if (rate == 0) {
        rate = 44100;
    }

    if (format == ConvertFormat::Mp3) {
        // MPEG-1/2/2.5 Layer III supported sample rates in LAME
        constexpr uint32_t kMp3Rates[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
        for (uint32_t valid : kMp3Rates) {
            if (rate == valid) {
                return rate;
            }
        }
        if (rate > 48000) {
            // Preserve integer ratio cleanly for common studio rates (88.2/176.4 -> 44.1, 96/192 -> 48)
            return (rate % 44100 == 0) ? 44100u : 48000u;
        }
        // Pick closest valid MP3 rate
        uint32_t best = 44100;
        uint32_t bestDiff = std::numeric_limits<uint32_t>::max();
        for (uint32_t valid : kMp3Rates) {
            const uint32_t diff = (rate > valid) ? (rate - valid) : (valid - rate);
            if (diff < bestDiff) {
                bestDiff = diff;
                best = valid;
            }
        }
        return best;
    }

    // FLAC and OGG Vorbis cap gracefully at 192 kHz for wide compatibility.
    if ((format == ConvertFormat::Flac || format == ConvertFormat::Ogg) && rate > 192000) {
        return 192000;
    }
    return rate;
}

int PcmSubformat(PcmBitDepth depth, bool allowFloat) noexcept {
    switch (depth) {
        case PcmBitDepth::Int16:
            return SF_FORMAT_PCM_16;
        case PcmBitDepth::Int24:
            return SF_FORMAT_PCM_24;
        case PcmBitDepth::Int32:
            return allowFloat ? SF_FORMAT_PCM_32 : SF_FORMAT_PCM_24;
        case PcmBitDepth::Float32:
            return allowFloat ? SF_FORMAT_FLOAT : SF_FORMAT_PCM_24;
    }
    return SF_FORMAT_PCM_24;
}

int BuildSndFileFormat(const ConvertOptions& options) noexcept {
    switch (options.format) {
        case ConvertFormat::Wav:
            return SF_FORMAT_WAV | PcmSubformat(options.bitDepth, true);
        case ConvertFormat::Aiff:
            return SF_FORMAT_AIFF | PcmSubformat(options.bitDepth, true);
        case ConvertFormat::Flac:
            return SF_FORMAT_FLAC | PcmSubformat(options.bitDepth, false);
        case ConvertFormat::Mp3:
#if defined(SF_FORMAT_MPEG) && defined(SF_FORMAT_MPEG_LAYER_III)
            return SF_FORMAT_MPEG | SF_FORMAT_MPEG_LAYER_III;
#else
            return 0;
#endif
        case ConvertFormat::Ogg:
            return SF_FORMAT_OGG | SF_FORMAT_VORBIS;
    }
    return SF_FORMAT_WAV | SF_FORMAT_PCM_24;
}

// Convert channel layout while preserving energy balance.
std::vector<float> ConvertChannels(
    const float* src,
    uint64_t frames,
    uint32_t srcChannels,
    uint32_t& outChannels,
    ChannelMode mode) {
    if (mode == ChannelMode::Keep ||
        (mode == ChannelMode::Mono && srcChannels == 1) ||
        (mode == ChannelMode::Stereo && srcChannels == 2)) {
        outChannels = srcChannels;
        return std::vector<float>(src, src + static_cast<size_t>(frames * srcChannels));
    }

    if (mode == ChannelMode::Mono) {
        outChannels = 1;
        std::vector<float> out(static_cast<size_t>(frames), 0.0f);
        const float inv = 1.0f / static_cast<float>(srcChannels);
        for (uint64_t f = 0; f < frames; ++f) {
            float sum = 0.0f;
            const size_t base = static_cast<size_t>(f * srcChannels);
            for (uint32_t ch = 0; ch < srcChannels; ++ch) {
                sum += src[base + ch];
            }
            out[static_cast<size_t>(f)] = sum * inv;
        }
        return out;
    }

    // ChannelMode::Stereo
    outChannels = 2;
    std::vector<float> out(static_cast<size_t>(frames * 2), 0.0f);
    if (srcChannels == 1) {
        for (uint64_t f = 0; f < frames; ++f) {
            const float s = src[static_cast<size_t>(f)];
            out[static_cast<size_t>(f * 2)] = s;
            out[static_cast<size_t>(f * 2 + 1)] = s;
        }
    } else {
        // Multi-channel (>2): copy front L/R directly.
        for (uint64_t f = 0; f < frames; ++f) {
            const size_t base = static_cast<size_t>(f * srcChannels);
            out[static_cast<size_t>(f * 2)] = src[base];
            out[static_cast<size_t>(f * 2 + 1)] = src[base + 1];
        }
    }
    return out;
}

// Anti-aliased Blackman-Harris windowed-sinc resampler.
// Supports arbitrary up/down ratios with clean stop-band rejection.
std::vector<float> ResampleWindowedSinc(
    const std::vector<float>& input,
    uint32_t channels,
    uint32_t srcRate,
    uint32_t dstRate,
    uint64_t& outFrames,
    const std::atomic<bool>* cancelFlag,
    bool& outCancelled) {
    outCancelled = false;
    if (srcRate == 0 || dstRate == 0 || channels == 0) {
        outFrames = 0;
        return {};
    }
    const uint64_t srcFrames = static_cast<uint64_t>(input.size() / channels);
    if (srcFrames == 0) {
        outFrames = 0;
        return {};
    }
    if (srcRate == dstRate) {
        outFrames = srcFrames;
        return input;
    }

    const double ratio = static_cast<double>(dstRate) / static_cast<double>(srcRate);
    outFrames = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(static_cast<double>(srcFrames) * ratio)));

    std::vector<float> output(static_cast<size_t>(outFrames * channels), 0.0f);

    // Cutoff scales down when downsampling to prevent aliasing.
    const double cutoff = std::min(1.0, ratio) * 0.94;
    constexpr int kHalfTaps = 12; // 24-tap kernel scaled by 1/cutoff when downsampling
    const double halfWidth = static_cast<double>(kHalfTaps) / cutoff;
    const int iHalfWidth = static_cast<int>(std::ceil(halfWidth));
    constexpr double kPi = std::numbers::pi_v<double>;

    auto blackmanHarris = [](double u) noexcept -> double {
        // u in [-1, 1]
        const double x = 0.5 * (u + 1.0); // [0, 1]
        return 0.35875
             - 0.48829 * std::cos(2.0 * kPi * x)
             + 0.14128 * std::cos(4.0 * kPi * x)
             - 0.01168 * std::cos(6.0 * kPi * x);
    };

    const double invRatio = static_cast<double>(srcRate) / static_cast<double>(dstRate);
    const int64_t maxIdx = static_cast<int64_t>(srcFrames) - 1;

    std::vector<double> accum(channels, 0.0);

    for (uint64_t dstF = 0; dstF < outFrames; ++dstF) {
        if ((dstF & 0x3FFFu) == 0 && cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
            outCancelled = true;
            return {};
        }

        const double srcPos = static_cast<double>(dstF) * invRatio;
        const int64_t center = static_cast<int64_t>(std::floor(srcPos));

        std::fill(accum.begin(), accum.end(), 0.0);
        double weightSum = 0.0;

        for (int k = -iHalfWidth + 1; k <= iHalfWidth; ++k) {
            const int64_t idx = center + k;
            if (idx < 0 || idx > maxIdx) {
                continue;
            }
            const double dx = srcPos - static_cast<double>(idx);
            const double u = dx / halfWidth;
            if (std::fabs(u) >= 1.0) {
                continue;
            }
            const double sArg = dx * cutoff * kPi;
            const double sinc = (std::fabs(sArg) < 1e-8) ? 1.0 : (std::sin(sArg) / sArg);
            const double w = sinc * blackmanHarris(u);
            weightSum += w;

            const size_t base = static_cast<size_t>(idx) * channels;
            for (uint32_t ch = 0; ch < channels; ++ch) {
                accum[ch] += static_cast<double>(input[base + ch]) * w;
            }
        }

        const size_t outBase = static_cast<size_t>(dstF) * channels;
        if (weightSum > 1e-12) {
            const double invW = 1.0 / weightSum;
            for (uint32_t ch = 0; ch < channels; ++ch) {
                output[outBase + ch] = static_cast<float>(accum[ch] * invW);
            }
        }
    }

    return output;
}

void ApplyPeakNormalizeInPlace(std::vector<float>& samples, float targetDbfs) noexcept {
    float peak = 0.0f;
    for (float s : samples) {
        const float a = std::fabs(s);
        if (a > peak) {
            peak = a;
        }
    }
    if (peak <= 1e-7f) {
        return;
    }
    const float targetLinear = std::pow(10.0f, std::clamp(targetDbfs, -24.0f, 0.0f) / 20.0f);
    const float gain = targetLinear / peak;
    for (float& s : samples) {
        s *= gain;
    }
}

void ApplyFormatCompressionCommands(SNDFILE* sf, const ConvertOptions& options) noexcept {
    if (sf == nullptr) {
        return;
    }

    if (options.format == ConvertFormat::Flac) {
#ifdef SFC_SET_COMPRESSION_LEVEL
        const int lvl = std::clamp(options.flacCompressionLevel, 0, 8);
        double norm = static_cast<double>(lvl) / 8.0; // 0.0 = fastest/level 0, 1.0 = smallest/level 8
        ::sf_command(sf, SFC_SET_COMPRESSION_LEVEL, &norm, sizeof(norm));
#endif
    } else if (options.format == ConvertFormat::Ogg) {
        double q = std::clamp(static_cast<double>(options.oggQuality), 0.1, 1.0); // 0.0 lowest, 1.0 highest
#ifdef SFC_SET_VBR_ENCODING_QUALITY
        if (::sf_command(sf, SFC_SET_VBR_ENCODING_QUALITY, &q, sizeof(q)) != SF_TRUE) {
#ifdef SFC_SET_COMPRESSION_LEVEL
            double invQ = 1.0 - q;
            ::sf_command(sf, SFC_SET_COMPRESSION_LEVEL, &invQ, sizeof(invQ));
#endif
        }
#elif defined(SFC_SET_COMPRESSION_LEVEL)
        double invQ = 1.0 - q;
        ::sf_command(sf, SFC_SET_COMPRESSION_LEVEL, &invQ, sizeof(invQ));
#endif
    } else if (options.format == ConvertFormat::Mp3) {
#if defined(SFC_SET_BITRATE_MODE) && defined(SF_BITRATE_MODE_CONSTANT) && defined(SF_BITRATE_MODE_VARIABLE)
        int mode = (options.mp3BitrateMode == Mp3BitrateMode::Cbr)
            ? SF_BITRATE_MODE_CONSTANT
            : SF_BITRATE_MODE_VARIABLE;
        ::sf_command(sf, SFC_SET_BITRATE_MODE, &mode, sizeof(mode));
#endif
#ifdef SFC_SET_COMPRESSION_LEVEL
        double comp = 0.0;
        if (options.mp3BitrateMode == Mp3BitrateMode::Cbr) {
            // libsndfile maps 0.0 -> max bitrate (320 kbps), 1.0 -> min bitrate (32 kbps)
            const double kbps = std::clamp(static_cast<double>(options.mp3BitrateKbps), 32.0, 320.0);
            comp = std::clamp((320.0 - kbps) / (320.0 - 32.0), 0.0, 1.0);
        } else {
            // VBR quality 0 (highest) -> 0.0, 9 (smallest) -> 1.0
            const int v = std::clamp(options.mp3VbrQuality, 0, 9);
            comp = static_cast<double>(v) / 9.0;
        }
        ::sf_command(sf, SFC_SET_COMPRESSION_LEVEL, &comp, sizeof(comp));
#endif
    }
}

void WriteWavCueMarkers(
    SNDFILE* sf,
    const std::vector<AudioMarker>& markers,
    uint64_t selStartFrame,
    uint64_t selEndFrame,
    uint32_t srcRate,
    uint32_t dstRate) noexcept {
    if (sf == nullptr || markers.empty() || srcRate == 0 || dstRate == 0) {
        return;
    }

    const double rateScale = static_cast<double>(dstRate) / static_cast<double>(srcRate);
    SF_CUES cues{};
    uint32_t outCount = 0;
    for (const auto& m : markers) {
        if (outCount >= 100u) {
            break;
        }
        if (m.frame < selStartFrame || m.frame >= selEndFrame) {
            continue;
        }
        const auto scaledFrame = static_cast<uint64_t>(std::llround(static_cast<double>(m.frame - selStartFrame) * rateScale));
        if (scaledFrame > std::numeric_limits<uint32_t>::max()) {
            continue;
        }

        SF_CUE_POINT& pt = cues.cue_points[outCount];
        pt.indx = static_cast<int32_t>(outCount + 1u);
        pt.position = static_cast<uint32_t>(scaledFrame);
        pt.fcc_chunk = 0x61746164; // 'data'
        pt.chunk_start = 0;
        pt.block_start = 0;
        pt.sample_offset = static_cast<uint32_t>(scaledFrame);

        const std::string utf8Label = WideToUtf8(m.label);
        const size_t copyLen = std::min<size_t>(utf8Label.size(), sizeof(pt.name) - 1);
        if (copyLen > 0) {
            std::memcpy(pt.name, utf8Label.data(), copyLen);
        }
        pt.name[copyLen] = '\0';
        ++outCount;
    }

    if (outCount > 0) {
        cues.cue_count = static_cast<int>(outCount);
        ::sf_command(sf, SFC_SET_CUE, &cues, sizeof(cues));
    }
}

} // namespace

const wchar_t* ConvertFormatExtension(ConvertFormat fmt) noexcept {
    switch (fmt) {
        case ConvertFormat::Wav:  return L".wav";
        case ConvertFormat::Flac: return L".flac";
        case ConvertFormat::Aiff: return L".aiff";
        case ConvertFormat::Mp3:  return L".mp3";
        case ConvertFormat::Ogg:  return L".ogg";
    }
    return L".wav";
}

const wchar_t* ConvertFormatDisplayName(ConvertFormat fmt) noexcept {
    switch (fmt) {
        case ConvertFormat::Wav:  return L"WAV";
        case ConvertFormat::Flac: return L"FLAC";
        case ConvertFormat::Aiff: return L"AIFF";
        case ConvertFormat::Mp3:  return L"MP3";
        case ConvertFormat::Ogg:  return L"OGG";
    }
    return L"WAV";
}

ConvertFormat DetectFormatFromExtension(std::wstring_view path) noexcept {
    const size_t dot = path.find_last_of(L'.');
    const size_t slash = path.find_last_of(L"\\/");
    if (dot == std::wstring_view::npos || (slash != std::wstring_view::npos && dot < slash)) {
        return ConvertFormat::Wav;
    }
    const std::wstring ext = ToLowerCopy(path.substr(dot));
    if (ext == L".flac") {
        return ConvertFormat::Flac;
    }
    if (ext == L".aiff" || ext == L".aif" || ext == L".aifc") {
        return ConvertFormat::Aiff;
    }
    if (ext == L".mp3") {
        return ConvertFormat::Mp3;
    }
    if (ext == L".ogg" || ext == L".oga") {
        return ConvertFormat::Ogg;
    }
    return ConvertFormat::Wav;
}

std::wstring BuildDefaultConvertedPath(
    std::wstring_view sourcePath,
    ConvertFormat targetFormat,
    bool avoidCollision) {
    if (sourcePath.empty()) {
        return {};
    }

    const size_t slash = sourcePath.find_last_of(L"\\/");
    const size_t dot = sourcePath.find_last_of(L'.');
    const bool hasExt = (dot != std::wstring_view::npos) && (slash == std::wstring_view::npos || dot > slash);
    const std::wstring base = hasExt ? std::wstring(sourcePath.substr(0, dot)) : std::wstring(sourcePath);
    const std::wstring ext = ConvertFormatExtension(targetFormat);

    std::wstring candidate = base + ext;
    if (avoidCollision && ToLowerCopy(candidate) == ToLowerCopy(sourcePath)) {
        candidate = base + L"_converted" + ext;
    }
    return candidate;
}

ConvertResult ConvertAudioFileAtomic(
    const AudioBuffer& buf,
    const ConvertOptions& options,
    const BpmKeyMetadata* optionalTags,
    const std::atomic<bool>* cancelFlag) {
    ConvertResult res{};

    if (buf.frameCount == 0 || buf.channels == 0 || buf.sampleRate == 0) {
        res.message = L"No audio loaded to convert.";
        return res;
    }
    if (options.outputPath.empty()) {
        res.message = L"Output file path is empty.";
        return res;
    }

    if (!options.overwriteExisting && FileExistsW(options.outputPath)) {
        res.message = L"Target file already exists (enable Overwrite or choose a new name).";
        return res;
    }

    // Determine source frame slice.
    uint64_t startFrame = 0;
    uint64_t endFrame = buf.frameCount;
    if (options.useSelectionOnly && options.selEndFrame > options.selStartFrame) {
        startFrame = std::min(options.selStartFrame, buf.frameCount - 1);
        endFrame = std::clamp(options.selEndFrame, startFrame + 1, buf.frameCount);
    }
    const uint64_t sliceFrames = endFrame - startFrame;
    const size_t startSampleIdx = static_cast<size_t>(startFrame * buf.channels);

    // 1. Channel layout conversion
    uint32_t outChannels = buf.channels;
    std::vector<float> work = ConvertChannels(
        buf.samples.data() + startSampleIdx,
        sliceFrames,
        buf.channels,
        outChannels,
        options.channelMode);

    if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
        res.cancelled = true;
        res.message = L"Conversion cancelled.";
        return res;
    }

    // 2. Resampling (with MP3/FLAC/OGG rate clamping when Keep is selected)
    const uint32_t dstRate = ResolveOutputSampleRate(buf.sampleRate, options.targetSampleRate, options.format);
    uint64_t outFrames = sliceFrames;
    bool resampledCancel = false;
    if (dstRate != buf.sampleRate) {
        work = ResampleWindowedSinc(work, outChannels, buf.sampleRate, dstRate, outFrames, cancelFlag, resampledCancel);
        if (resampledCancel) {
            res.cancelled = true;
            res.message = L"Conversion cancelled.";
            return res;
        }
    }

    // 3. Optional peak normalization
    if (options.normalize) {
        ApplyPeakNormalizeInPlace(work, options.normalizeTargetDbfs);
    }

    // Ensure soft clipping safeguard for integer/lossy encoders when slightly over 0 dBFS.
    if (options.format != ConvertFormat::Wav && options.format != ConvertFormat::Aiff) {
        for (float& s : work) {
            s = std::clamp(s, -1.0f, 1.0f);
        }
    } else if (options.bitDepth != PcmBitDepth::Float32) {
        for (float& s : work) {
            s = std::clamp(s, -1.0f, 1.0f);
        }
    }

    // 4. Configure libsndfile format & write to unique temp file
    const int sfFormat = BuildSndFileFormat(options);
    if (sfFormat == 0) {
        res.message = L"Selected format is not enabled in this libsndfile build.";
        return res;
    }

    SF_INFO sfInfo{};
    sfInfo.samplerate = static_cast<int>(dstRate);
    sfInfo.channels = static_cast<int>(outChannels);
    sfInfo.format = sfFormat;

    if (!::sf_format_check(&sfInfo)) {
        res.message = std::format(
            L"{} does not support {} Hz / {} ch with selected settings.",
            ConvertFormatDisplayName(options.format),
            dstRate,
            outChannels);
        return res;
    }

    // Ensure destination parent directory exists.
    const size_t lastSlash = options.outputPath.find_last_of(L"\\/");
    if (lastSlash != std::wstring::npos && lastSlash > 2) {
        const std::wstring parentDir = options.outputPath.substr(0, lastSlash);
        ::CreateDirectoryW(parentDir.c_str(), nullptr);
    }

    const std::wstring tempPath = std::format(L"{}.dopus_conv_{}", options.outputPath, ::GetTickCount64());
    {
        UniqueSndFile sndFile(::sf_wchar_open(tempPath.c_str(), SFM_WRITE, &sfInfo));
        if (!sndFile) {
            res.message = L"Encoder open failed: " + Utf8ToWide(::sf_strerror(nullptr));
            return res;
        }

        ApplyFormatCompressionCommands(sndFile.get(), options);

        // Ensure float samples in [-1, 1] are properly scaled/clipped by libsndfile for PCM outputs.
        ::sf_command(sndFile.get(), SFC_SET_CLIPPING, nullptr, SF_TRUE);

        if (options.format == ConvertFormat::Wav && options.preserveMarkers && !buf.markers.empty()) {
            WriteWavCueMarkers(sndFile.get(), buf.markers, startFrame, endFrame, buf.sampleRate, dstRate);
        }

        constexpr uint64_t kChunkFrames = 8192;
        uint64_t writtenTotal = 0;
        while (writtenTotal < outFrames) {
            if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
                sndFile.reset();
                ::DeleteFileW(tempPath.c_str());
                res.cancelled = true;
                res.message = L"Conversion cancelled.";
                return res;
            }
            const uint64_t remaining = outFrames - writtenTotal;
            const uint64_t toWrite = std::min(kChunkFrames, remaining);
            const sf_count_t w = ::sf_writef_float(
                sndFile.get(),
                work.data() + static_cast<size_t>(writtenTotal * outChannels),
                static_cast<sf_count_t>(toWrite));
            if (w <= 0) {
                const std::wstring err = Utf8ToWide(::sf_strerror(sndFile.get()));
                sndFile.reset();
                ::DeleteFileW(tempPath.c_str());
                res.message = L"Encoding failed: " + err;
                return res;
            }
            writtenTotal += static_cast<uint64_t>(w);
        }
    }

    // 5. Commit atomically (temp file -> final output path)
    if (!::MoveFileExW(tempPath.c_str(), options.outputPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = ::GetLastError();
        ::DeleteFileW(tempPath.c_str());
        res.message = L"Failed to save converted file: " + FormatWin32Error(err);
        return res;
    }

    // 6. Optional BPM/Key metadata preservation (lossless tag chunk write; OGG skipped gracefully)
    if (options.preserveBpmKeyTags && optionalTags != nullptr &&
        (optionalTags->bpm > 0.0 || !optionalTags->musicalKey.empty())) {
        (void)WriteBpmKeyMetadataNoLock(options.outputPath, *optionalTags);
    }

    res.ok = true;
    res.outputPath = options.outputPath;
    res.outputBytes = GetFileSizeBytesW(options.outputPath);
    res.finalSampleRate = dstRate;
    res.finalChannels = outChannels;

    const bool autoClampedRate = (options.targetSampleRate == 0 && dstRate != buf.sampleRate);
    res.message = std::format(
        L"Converted -> {} ({:.1f} kHz, {}{})",
        ConvertFormatDisplayName(options.format),
        static_cast<double>(dstRate) / 1000.0,
        FormatSizeShort(res.outputBytes),
        autoClampedRate ? L", rate clamped for codec" : L"");
    return res;
}

} // namespace ableton_core
