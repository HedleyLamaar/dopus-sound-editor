#include "ableton_core/audio_buffer.h"
#include "ableton_core/win32_raii.h"

#include <windows.h>
#include <shlwapi.h>
#include <sndfile.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cwctype>
#include <limits>
#include <memory>

namespace ableton_core {

namespace {

constexpr std::array<uint32_t, 4> kMipBlockSizes = {64, 256, 1024, 4096};

struct SndFileDeleter {
    void operator()(SNDFILE* sf) const noexcept {
        if (sf != nullptr) {
            ::sf_close(sf);
        }
    }
};

using UniqueSndFile = std::unique_ptr<SNDFILE, SndFileDeleter>;

struct MemoryReadContext {
    const std::byte* data = nullptr;
    sf_count_t size = 0;
    sf_count_t offset = 0;
};

sf_count_t VirtualGetFileLen(void* userData) noexcept {
    const auto* ctx = static_cast<const MemoryReadContext*>(userData);
    return ctx->size;
}

sf_count_t VirtualSeek(sf_count_t offset, int whence, void* userData) noexcept {
    auto* ctx = static_cast<MemoryReadContext*>(userData);
    sf_count_t target = ctx->offset;
    switch (whence) {
        case SEEK_SET:
            target = offset;
            break;
        case SEEK_CUR:
            target = ctx->offset + offset;
            break;
        case SEEK_END:
            target = ctx->size + offset;
            break;
        default:
            return -1;
    }
    if (target < 0 || target > ctx->size) {
        return -1;
    }
    ctx->offset = target;
    return ctx->offset;
}

sf_count_t VirtualRead(void* ptr, sf_count_t count, void* userData) noexcept {
    auto* ctx = static_cast<MemoryReadContext*>(userData);
    if (count <= 0 || ctx->offset >= ctx->size) {
        return 0;
    }
    const sf_count_t available = ctx->size - ctx->offset;
    const sf_count_t toRead = std::min(count, available);
    std::memcpy(ptr, ctx->data + ctx->offset, static_cast<size_t>(toRead));
    ctx->offset += toRead;
    return toRead;
}

sf_count_t VirtualWrite(const void*, sf_count_t, void*) noexcept {
    return 0;
}

sf_count_t VirtualTell(void* userData) noexcept {
    const auto* ctx = static_cast<const MemoryReadContext*>(userData);
    return ctx->offset;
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

std::wstring ExtractFileName(std::wstring_view path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring_view::npos) {
        return std::wstring(path);
    }
    return std::wstring(path.substr(pos + 1));
}

std::wstring DescribeSndFileFormat(int format) {
    const int major = format & SF_FORMAT_TYPEMASK;
    const int sub = format & SF_FORMAT_SUBMASK;

    std::wstring majorStr;
    switch (major) {
        case SF_FORMAT_WAV:
        case SF_FORMAT_WAVEX:
        case SF_FORMAT_RF64:
            majorStr = L"WAV";
            break;
        case SF_FORMAT_FLAC:
            majorStr = L"FLAC";
            break;
        case SF_FORMAT_AIFF:
            majorStr = L"AIFF";
            break;
        case SF_FORMAT_MPEG:
            majorStr = L"MP3";
            break;
        case SF_FORMAT_OGG:
            majorStr = L"OGG";
            break;
        default:
            majorStr = L"AUDIO";
            break;
    }

    std::wstring subStr;
    switch (sub) {
        case SF_FORMAT_PCM_S8:
        case SF_FORMAT_PCM_U8:
            subStr = L"8-bit";
            break;
        case SF_FORMAT_PCM_16:
            subStr = L"16-bit";
            break;
        case SF_FORMAT_PCM_24:
            subStr = L"24-bit";
            break;
        case SF_FORMAT_PCM_32:
            subStr = L"32-bit PCM";
            break;
        case SF_FORMAT_FLOAT:
            subStr = L"32-bit Float";
            break;
        case SF_FORMAT_DOUBLE:
            subStr = L"64-bit Float";
            break;
        case SF_FORMAT_MPEG_LAYER_III:
            subStr = L"Layer III";
            break;
        case SF_FORMAT_MPEG_LAYER_II:
            subStr = L"Layer II";
            break;
        default:
            break;
    }

    if (subStr.empty()) {
        return majorStr;
    }
    return majorStr + L" " + subStr;
}

bool IsCancelled(const std::atomic<bool>* cancelFlag) noexcept {
    return cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire);
}

} // namespace

void WaveformPyramid::Build(
    const std::vector<float>& interleavedSamples,
    uint32_t numChannels,
    uint64_t numFrames) {
    channels = numChannels;
    totalFrames = numFrames;
    levels.clear();

    if (numChannels == 0 || numFrames == 0 || interleavedSamples.empty()) {
        return;
    }

    // Build Level 0 directly from raw interleaved PCM samples.
    {
        WaveformMipLevel base;
        base.framesPerBin = kMipBlockSizes[0];
        base.binCount = static_cast<uint32_t>((numFrames + base.framesPerBin - 1) / base.framesPerBin);
        base.bins.resize(static_cast<size_t>(numChannels) * base.binCount);

        for (uint32_t bin = 0; bin < base.binCount; ++bin) {
            const uint64_t startFrame = static_cast<uint64_t>(bin) * base.framesPerBin;
            const uint64_t endFrame = std::min<uint64_t>(startFrame + base.framesPerBin, numFrames);
            const uint64_t count = endFrame - startFrame;

            for (uint32_t ch = 0; ch < numChannels; ++ch) {
                float minV = 1.0f;
                float maxV = -1.0f;
                double sumSq = 0.0;

                for (uint64_t f = startFrame; f < endFrame; ++f) {
                    const float s = interleavedSamples[static_cast<size_t>(f * numChannels + ch)];
                    minV = std::min(minV, s);
                    maxV = std::max(maxV, s);
                    sumSq += static_cast<double>(s) * static_cast<double>(s);
                }

                PeakBin& out = base.bins[static_cast<size_t>(ch) * base.binCount + bin];
                out.minVal = (count > 0) ? minV : 0.0f;
                out.maxVal = (count > 0) ? maxV : 0.0f;
                out.rms = (count > 0) ? static_cast<float>(std::sqrt(sumSq / static_cast<double>(count))) : 0.0f;
            }
        }
        levels.push_back(std::move(base));
    }

    // Downsample subsequent mip levels 4x each from the previous level.
    for (size_t idx = 1; idx < kMipBlockSizes.size(); ++idx) {
        const WaveformMipLevel& prev = levels.back();
        if (prev.binCount <= 1) {
            break;
        }

        const uint32_t factor = kMipBlockSizes[idx] / prev.framesPerBin;
        WaveformMipLevel next;
        next.framesPerBin = kMipBlockSizes[idx];
        next.binCount = (prev.binCount + factor - 1) / factor;
        next.bins.resize(static_cast<size_t>(numChannels) * next.binCount);

        for (uint32_t ch = 0; ch < numChannels; ++ch) {
            for (uint32_t bin = 0; bin < next.binCount; ++bin) {
                const uint32_t srcStart = bin * factor;
                const uint32_t srcEnd = std::min<uint32_t>(srcStart + factor, prev.binCount);
                const uint32_t srcCount = srcEnd - srcStart;

                float minV = 1.0f;
                float maxV = -1.0f;
                double sumRmsSq = 0.0;

                for (uint32_t sBin = srcStart; sBin < srcEnd; ++sBin) {
                    const PeakBin& pb = prev.At(ch, sBin);
                    minV = std::min(minV, pb.minVal);
                    maxV = std::max(maxV, pb.maxVal);
                    sumRmsSq += static_cast<double>(pb.rms) * static_cast<double>(pb.rms);
                }

                PeakBin& out = next.bins[static_cast<size_t>(ch) * next.binCount + bin];
                out.minVal = minV;
                out.maxVal = maxV;
                out.rms = (srcCount > 0)
                    ? static_cast<float>(std::sqrt(sumRmsSq / static_cast<double>(srcCount)))
                    : 0.0f;
            }
        }

        levels.push_back(std::move(next));
    }
}

PeakBin WaveformPyramid::QueryRange(
    const std::vector<float>& interleavedSamples,
    uint32_t channel,
    uint64_t startFrame,
    uint64_t endFrame) const noexcept {
    if (channels == 0 || totalFrames == 0 || channel >= channels) {
        return {};
    }

    startFrame = std::min(startFrame, totalFrames - 1);
    endFrame = std::clamp(endFrame, startFrame + 1, totalFrames);
    const uint64_t span = endFrame - startFrame;

    // Pick the coarsest mip level whose bin size fits inside the requested pixel span.
    const WaveformMipLevel* chosen = nullptr;
    for (auto it = levels.rbegin(); it != levels.rend(); ++it) {
        if (span >= it->framesPerBin * 2ULL) {
            chosen = &(*it);
            break;
        }
    }

    if (chosen == nullptr) {
        float minV = 1.0f;
        float maxV = -1.0f;
        double sumSq = 0.0;
        for (uint64_t f = startFrame; f < endFrame; ++f) {
            const float s = interleavedSamples[static_cast<size_t>(f * channels + channel)];
            minV = std::min(minV, s);
            maxV = std::max(maxV, s);
            sumSq += static_cast<double>(s) * static_cast<double>(s);
        }
        return PeakBin{
            minV,
            maxV,
            static_cast<float>(std::sqrt(sumSq / static_cast<double>(span)))
        };
    }

    const uint32_t firstBin = static_cast<uint32_t>(startFrame / chosen->framesPerBin);
    const uint32_t lastBin = std::min<uint32_t>(
        static_cast<uint32_t>((endFrame + chosen->framesPerBin - 1) / chosen->framesPerBin),
        chosen->binCount);

    float minV = 1.0f;
    float maxV = -1.0f;
    double sumRmsSq = 0.0;
    uint32_t count = 0;

    for (uint32_t b = firstBin; b < lastBin; ++b) {
        const PeakBin& pb = chosen->At(channel, b);
        minV = std::min(minV, pb.minVal);
        maxV = std::max(maxV, pb.maxVal);
        sumRmsSq += static_cast<double>(pb.rms) * static_cast<double>(pb.rms);
        ++count;
    }

    if (count == 0) {
        return {};
    }

    return PeakBin{
        minV,
        maxV,
        static_cast<float>(std::sqrt(sumRmsSq / static_cast<double>(count)))
    };
}

bool IsSupportedAudioExtension(std::wstring_view path) noexcept {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) {
        return false;
    }

    std::wstring ext;
    ext.reserve(path.size() - dot);
    for (wchar_t ch : path.substr(dot)) {
        ext.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }

    return ext == L".wav" || ext == L".wave" || ext == L".flac" ||
           ext == L".aiff" || ext == L".aif" || ext == L".aifc" ||
           ext == L".mp3" || ext == L".ogg" || ext == L".oga";
}

bool IsWavExtension(std::wstring_view path) noexcept {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) {
        return false;
    }

    std::wstring ext;
    ext.reserve(path.size() - dot);
    for (wchar_t ch : path.substr(dot)) {
        ext.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }

    return ext == L".wav" || ext == L".wave";
}

AudioLoadResult LoadAudioFileNoLock(
    std::wstring_view path,
    const std::atomic<bool>* cancelFlag,
    uint64_t maxFileBytes) {
    AudioLoadResult result;
    if (path.empty()) {
        result.errorMessage = L"Empty file path.";
        return result;
    }

    std::wstring pathStr(path);

    // 1. Read the entire file into memory using full sharing flags, then close the handle IMMEDIATELY.
    //    This guarantees Directory Opus / Ableton Live 12 never encounters a locked file handle.
    std::vector<std::byte> rawBytes;
    {
        UniqueHandle fileHandle(::CreateFileW(
            pathStr.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr));

        if (!fileHandle) {
            result.errorMessage = L"Failed to open audio file: " + FormatWin32Error(::GetLastError());
            return result;
        }

        LARGE_INTEGER fileSize{};
        if (!::GetFileSizeEx(fileHandle.Get(), &fileSize) || fileSize.QuadPart <= 0) {
            result.errorMessage = L"Audio file is empty or unreadable.";
            return result;
        }

        const auto totalBytes = static_cast<uint64_t>(fileSize.QuadPart);
        if (totalBytes > maxFileBytes) {
            result.errorMessage = L"Audio file exceeds the configured in-memory preview limit (512 MB).";
            return result;
        }

        rawBytes.resize(static_cast<size_t>(totalBytes));
        uint64_t totalRead = 0;
        constexpr DWORD kChunkBytes = 1024 * 1024; // 1 MiB read chunks

        while (totalRead < totalBytes) {
            if (IsCancelled(cancelFlag)) {
                result.cancelled = true;
                return result;
            }

            const DWORD toRead = static_cast<DWORD>(std::min<uint64_t>(kChunkBytes, totalBytes - totalRead));
            DWORD bytesRead = 0;
            if (!::ReadFile(fileHandle.Get(), rawBytes.data() + totalRead, toRead, &bytesRead, nullptr)) {
                result.errorMessage = L"Failed reading audio file: " + FormatWin32Error(::GetLastError());
                return result;
            }
            if (bytesRead == 0) {
                break;
            }
            totalRead += bytesRead;
        }
        rawBytes.resize(static_cast<size_t>(totalRead));
        // fileHandle closes here when leaving scope — zero disk lock from this point onward!
    }

    if (IsCancelled(cancelFlag)) {
        result.cancelled = true;
        return result;
    }

    // 2. Decode from memory using libsndfile's SF_VIRTUAL_IO.
    MemoryReadContext memCtx{
        rawBytes.data(),
        static_cast<sf_count_t>(rawBytes.size()),
        0
    };

    SF_VIRTUAL_IO virtualIo{};
    virtualIo.get_filelen = &VirtualGetFileLen;
    virtualIo.seek = &VirtualSeek;
    virtualIo.read = &VirtualRead;
    virtualIo.write = &VirtualWrite;
    virtualIo.tell = &VirtualTell;

    SF_INFO sfInfo{};
    UniqueSndFile sndFile(::sf_open_virtual(&virtualIo, SFM_READ, &sfInfo, &memCtx));
    if (!sndFile) {
        result.errorMessage = L"Unsupported or corrupt audio file: " + Utf8ToWide(::sf_strerror(nullptr));
        return result;
    }

    if (sfInfo.samplerate <= 0 || sfInfo.channels <= 0 || sfInfo.channels > 16) {
        result.errorMessage = L"Invalid audio stream parameters.";
        return result;
    }

    // Ensure floating-point normalization is active for integer PCM sources.
    ::sf_command(sndFile.get(), SFC_SET_NORM_FLOAT, nullptr, SF_TRUE);

    auto buffer = std::make_shared<AudioBuffer>();
    buffer->filePath = std::move(pathStr);
    buffer->fileName = ExtractFileName(buffer->filePath);
    buffer->formatLabel = DescribeSndFileFormat(sfInfo.format);
    buffer->sampleRate = static_cast<uint32_t>(sfInfo.samplerate);
    buffer->channels = static_cast<uint32_t>(sfInfo.channels);

    constexpr sf_count_t kDecodeChunkFrames = 16384;
    std::vector<float> chunk(static_cast<size_t>(kDecodeChunkFrames) * buffer->channels);

    if (sfInfo.frames > 0 && sfInfo.frames < 100'000'000) {
        buffer->samples.reserve(static_cast<size_t>(sfInfo.frames) * buffer->channels);
    }

    float peak = 0.0f;
    uint64_t framesDecoded = 0;

    while (true) {
        if (IsCancelled(cancelFlag)) {
            result.cancelled = true;
            return result;
        }

        const sf_count_t got = ::sf_readf_float(sndFile.get(), chunk.data(), kDecodeChunkFrames);
        if (got <= 0) {
            break;
        }

        const size_t sampleCount = static_cast<size_t>(got) * buffer->channels;
        for (size_t i = 0; i < sampleCount; ++i) {
            const float absVal = std::fabs(chunk[i]);
            if (absVal > peak) {
                peak = absVal;
            }
        }

        buffer->samples.insert(buffer->samples.end(), chunk.begin(), chunk.begin() + sampleCount);
        framesDecoded += static_cast<uint64_t>(got);
    }

    if (framesDecoded == 0) {
        result.errorMessage = L"Audio file contains zero decodable frames.";
        return result;
    }

    buffer->frameCount = framesDecoded;
    buffer->fileSizeBytes = static_cast<uint64_t>(rawBytes.size());
    buffer->peakLinear = peak;
    buffer->peakDbfs = (peak > 1e-7f) ? (20.0f * std::log10(peak)) : -144.0f;
    buffer->durationSeconds = static_cast<double>(framesDecoded) / static_cast<double>(buffer->sampleRate);

    // Extract embedded cue/marker chunks (RIFF 'cue ' + LIST/adtl/labl on WAV/AIFF) if present.
    {
        uint32_t cueCount = 0;
        if (::sf_command(sndFile.get(), SFC_GET_CUE_COUNT, &cueCount, sizeof(cueCount)) == SF_TRUE && cueCount > 0) {
            SF_CUES cues{};
            if (::sf_command(sndFile.get(), SFC_GET_CUE, &cues, sizeof(cues)) == SF_TRUE) {
                const uint32_t safeCount = std::min<uint32_t>(cues.cue_count, 100u);
                buffer->markers.reserve(safeCount);
                for (uint32_t i = 0; i < safeCount; ++i) {
                    const SF_CUE_POINT& pt = cues.cue_points[i];
                    uint64_t rawFrame = static_cast<uint64_t>(pt.sample_offset);
                    if (rawFrame == 0 && pt.position > 0) {
                        rawFrame = static_cast<uint64_t>(pt.position);
                    }
                    const uint64_t clampedFrame = std::min<uint64_t>(rawFrame, framesDecoded - 1);

                    char nameBuf[sizeof(pt.name) + 1]{};
                    std::memcpy(nameBuf, pt.name, sizeof(pt.name));
                    nameBuf[sizeof(pt.name)] = '\0';

                    AudioMarker m;
                    m.frame = clampedFrame;
                    m.label = Utf8ToWide(nameBuf);
                    if (m.label.empty()) {
                        m.label = L"M" + std::to_wstring(i + 1);
                    }
                    buffer->markers.push_back(std::move(m));
                }

                std::sort(buffer->markers.begin(), buffer->markers.end(),
                    [](const AudioMarker& a, const AudioMarker& b) noexcept {
                        return a.frame < b.frame;
                    });
                buffer->markersFromFile = !buffer->markers.empty();
            }
        }
    }

    if (IsCancelled(cancelFlag)) {
        result.cancelled = true;
        return result;
    }

    buffer->pyramid.Build(buffer->samples, buffer->channels, buffer->frameCount);

    result.buffer = std::move(buffer);
    return result;
}

} // namespace ableton_core
