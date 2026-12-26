#include "ableton_core/audio_analysis.h"
#include "ableton_core/win32_raii.h"

#include <windows.h>
#include <sndfile.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <numbers>
#include <vector>

namespace ableton_core {

namespace {

// Krumhansl-Schmuckler major & minor key profiles (pitch classes C..B).
constexpr std::array<double, 12> kMajorProfile = {
    6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88
};
constexpr std::array<double, 12> kMinorProfile = {
    6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17
};

constexpr std::array<const wchar_t*, 12> kMajorNames = {
    L"C", L"Db", L"D", L"Eb", L"E", L"F", L"Gb", L"G", L"Ab", L"A", L"Bb", L"B"
};
constexpr std::array<const wchar_t*, 12> kMinorNames = {
    L"Cm", L"C#m", L"Dm", L"Ebm", L"Em", L"Fm", L"F#m", L"Gm", L"G#m", L"Am", L"Bbm", L"Bm"
};
constexpr std::array<const wchar_t*, 12> kMajorCamelot = {
    L"8B", L"3B", L"10B", L"5B", L"12B", L"7B", L"2B", L"9B", L"4B", L"11B", L"6B", L"1B"
};
constexpr std::array<const wchar_t*, 12> kMinorCamelot = {
    L"5A", L"12A", L"7A", L"2A", L"9A", L"4A", L"11A", L"6A", L"1A", L"8A", L"3A", L"10A"
};

struct Biquad {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    double a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    double Process(double x) noexcept {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

// ITU-R BS.1770-4 K-weighting stage 1 (high shelf) and stage 2 (high-pass RLB),
// parameterized for arbitrary sample rates via bilinear transform.
void InitKWeightingFilters(double sampleRate, Biquad& stage1, Biquad& stage2) noexcept {
    constexpr double kPi = std::numbers::pi;

    // Stage 1: pre-filter high shelf (f0=1681.974450955533, G=3.999843853973347, Q=0.7071752369554196)
    {
        const double f0 = 1681.974450955533;
        const double gainDb = 3.999843853973347;
        const double Q = 0.7071752369554196;
        const double K = std::tan(kPi * f0 / sampleRate);
        const double Vh = std::pow(10.0, gainDb / 20.0);
        const double Vb = std::pow(Vh, 0.4996667741545416);
        const double a0 = 1.0 + K / Q + K * K;
        stage1.b0 = (Vh + Vb * K / Q + K * K) / a0;
        stage1.b1 = 2.0 * (K * K - Vh) / a0;
        stage1.b2 = (Vh - Vb * K / Q + K * K) / a0;
        stage1.a1 = 2.0 * (K * K - 1.0) / a0;
        stage1.a2 = (1.0 - K / Q + K * K) / a0;
    }

    // Stage 2: RLB high-pass (f0=38.13547087602444, Q=0.5003270373238773)
    {
        const double f0 = 38.13547087602444;
        const double Q = 0.5003270373238773;
        const double K = std::tan(kPi * f0 / sampleRate);
        const double a0 = 1.0 + K / Q + K * K;
        stage2.b0 = 1.0 / a0;
        stage2.b1 = -2.0 / a0;
        stage2.b2 = 1.0 / a0;
        stage2.a1 = 2.0 * (K * K - 1.0) / a0;
        stage2.a2 = (1.0 - K / Q + K * K) / a0;
    }
}

double ComputeIntegratedLufs(const AudioBuffer& buf) {
    if (buf.frameCount == 0 || buf.channels == 0 || buf.sampleRate < 8000) {
        return -70.0;
    }

    const uint32_t chCount = std::min<uint32_t>(buf.channels, 6u);
    std::vector<Biquad> s1(chCount);
    std::vector<Biquad> s2(chCount);
    for (uint32_t ch = 0; ch < chCount; ++ch) {
        InitKWeightingFilters(static_cast<double>(buf.sampleRate), s1[ch], s2[ch]);
    }

    // Accumulate K-weighted energy in 100 ms sub-blocks (400 ms gating window = 4 sub-blocks, 75% overlap).
    const uint64_t hopFrames = std::max<uint64_t>(1, buf.sampleRate / 10);
    std::vector<double> subBlockEnergies;
    subBlockEnergies.reserve(static_cast<size_t>(buf.frameCount / hopFrames) + 2);

    double curEnergy = 0.0;
    uint64_t curCount = 0;

    for (uint64_t f = 0; f < buf.frameCount; ++f) {
        const size_t base = static_cast<size_t>(f * buf.channels);
        double frameSq = 0.0;
        for (uint32_t ch = 0; ch < chCount; ++ch) {
            double y = s1[ch].Process(static_cast<double>(buf.samples[base + ch]));
            y = s2[ch].Process(y);
            // Channel weighting: L/R/C = 1.0, surround = 1.41 (ignored for stereo/mono).
            const double w = (chCount >= 5 && ch >= 3) ? 1.41 : 1.0;
            frameSq += w * y * y;
        }
        curEnergy += frameSq;
        ++curCount;

        if (curCount >= hopFrames) {
            subBlockEnergies.push_back(curEnergy / static_cast<double>(curCount));
            curEnergy = 0.0;
            curCount = 0;
        }
    }

    if (curCount > 0 && subBlockEnergies.empty()) {
        const double meanSq = curEnergy / static_cast<double>(curCount);
        if (meanSq <= 1e-12) {
            return -70.0;
        }
        return std::max(-70.0, -0.691 + 10.0 * std::log10(meanSq));
    }

    if (subBlockEnergies.size() < 4) {
        double sum = 0.0;
        for (double e : subBlockEnergies) {
            sum += e;
        }
        const double meanSq = subBlockEnergies.empty() ? 0.0 : (sum / static_cast<double>(subBlockEnergies.size()));
        if (meanSq <= 1e-12) {
            return -70.0;
        }
        return std::max(-70.0, -0.691 + 10.0 * std::log10(meanSq));
    }

    // Build 400 ms blocks (4 consecutive 100 ms hops).
    std::vector<double> blocks;
    blocks.reserve(subBlockEnergies.size() - 3);
    constexpr double kAbsGateLin = 0.0000001172; // 10^((-70 + 0.691)/10)

    double absSum = 0.0;
    size_t absCount = 0;
    for (size_t i = 0; i + 3 < subBlockEnergies.size(); ++i) {
        const double b = 0.25 * (subBlockEnergies[i] + subBlockEnergies[i + 1] +
                                 subBlockEnergies[i + 2] + subBlockEnergies[i + 3]);
        blocks.push_back(b);
        if (b > kAbsGateLin) {
            absSum += b;
            ++absCount;
        }
    }

    if (absCount == 0) {
        return -70.0;
    }

    const double ungatedLufs = -0.691 + 10.0 * std::log10(absSum / static_cast<double>(absCount));
    const double relGateLufs = ungatedLufs - 10.0;
    const double relGateLin = std::pow(10.0, (relGateLufs + 0.691) / 10.0);

    double relSum = 0.0;
    size_t relCount = 0;
    for (double b : blocks) {
        if (b > kAbsGateLin && b > relGateLin) {
            relSum += b;
            ++relCount;
        }
    }

    if (relCount == 0) {
        return -70.0;
    }
    return std::max(-70.0, -0.691 + 10.0 * std::log10(relSum / static_cast<double>(relCount)));
}

double EstimateBpm(const AudioBuffer& buf) {
    // Skip very short one-shots (< 1.5s) where tempo estimation is meaningless.
    if (buf.durationSeconds < 1.5 || buf.sampleRate == 0) {
        return 0.0;
    }

    // Analyze up to the first 30 seconds for snappy folder indexing.
    const uint64_t maxFrames = std::min<uint64_t>(buf.frameCount, static_cast<uint64_t>(buf.sampleRate) * 30ULL);
    const uint32_t envHop = std::max<uint32_t>(128u, buf.sampleRate / 100u); // ~100 Hz envelope
    const double envRate = static_cast<double>(buf.sampleRate) / static_cast<double>(envHop);
    const size_t envLen = static_cast<size_t>(maxFrames / envHop);
    if (envLen < 120) {
        return 0.0;
    }

    std::vector<double> energy(envLen, 0.0);
    for (size_t i = 0; i < envLen; ++i) {
        const uint64_t f0 = static_cast<uint64_t>(i) * envHop;
        const uint64_t f1 = std::min<uint64_t>(f0 + envHop, maxFrames);
        double sumSq = 0.0;
        for (uint64_t f = f0; f < f1; ++f) {
            const size_t base = static_cast<size_t>(f * buf.channels);
            float mono = 0.0f;
            for (uint32_t ch = 0; ch < buf.channels; ++ch) {
                mono += buf.samples[base + ch];
            }
            mono /= static_cast<float>(buf.channels);
            sumSq += static_cast<double>(mono) * static_cast<double>(mono);
        }
        energy[i] = std::sqrt(sumSq / static_cast<double>(f1 - f0));
    }

    // Half-wave rectified onset flux.
    std::vector<double> onset(envLen, 0.0);
    for (size_t i = 1; i < envLen; ++i) {
        const double diff = energy[i] - energy[i - 1];
        onset[i] = (diff > 0.0) ? diff : 0.0;
    }

    // Autocorrelation over BPM range [70, 180] with gentle weighting toward ~124 BPM.
    const size_t minLag = std::max<size_t>(1, static_cast<size_t>(std::lround(envRate * 60.0 / 180.0)));
    const size_t maxLag = std::min<size_t>(envLen / 2, static_cast<size_t>(std::lround(envRate * 60.0 / 70.0)));
    if (minLag >= maxLag) {
        return 0.0;
    }

    double bestScore = 0.0;
    double bestBpm = 0.0;
    for (size_t lag = minLag; lag <= maxLag; ++lag) {
        double corr = 0.0;
        const size_t n = envLen - lag;
        for (size_t i = 0; i < n; ++i) {
            corr += onset[i] * onset[i + lag];
        }
        corr /= static_cast<double>(n);

        const double bpm = (envRate * 60.0) / static_cast<double>(lag);
        // Mild Gaussian prior centered around 122 BPM to resolve half/double-time ambiguity.
        const double logDist = std::log2(bpm / 122.0);
        const double weight = std::exp(-1.5 * logDist * logDist);
        const double score = corr * weight;

        if (score > bestScore) {
            bestScore = score;
            bestBpm = bpm;
        }
    }

    if (bestScore <= 1e-8) {
        return 0.0;
    }
    return std::round(bestBpm * 10.0) / 10.0;
}

void EstimateMusicalKey(const AudioBuffer& buf, std::wstring& outKey, std::wstring& outCamelot) {
    outKey.clear();
    outCamelot.clear();
    if (buf.frameCount < 2048 || buf.sampleRate < 8000) {
        return;
    }

    // Use up to 15 seconds across the middle/start of the file, downsampled to ~4096-sample windows.
    const uint64_t analyzeFrames = std::min<uint64_t>(buf.frameCount, static_cast<uint64_t>(buf.sampleRate) * 15ULL);
    const size_t windowSize = std::min<size_t>(4096, static_cast<size_t>(analyzeFrames));
    const size_t hop = windowSize;
    constexpr double kTwoPi = 2.0 * std::numbers::pi;

    std::array<double, 12> chroma{};
    std::vector<double> monoWin(windowSize);

    // Goertzel magnitudes for MIDI notes C2 (36) to B5 (83) -> 4 octaves.
    for (uint64_t start = 0; start + windowSize <= analyzeFrames; start += hop) {
        for (size_t i = 0; i < windowSize; ++i) {
            const size_t base = static_cast<size_t>((start + i) * buf.channels);
            float m = 0.0f;
            for (uint32_t ch = 0; ch < buf.channels; ++ch) {
                m += buf.samples[base + ch];
            }
            m /= static_cast<float>(buf.channels);
            // Hann window
            const double w = 0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(windowSize - 1)));
            monoWin[i] = static_cast<double>(m) * w;
        }

        for (int midi = 36; midi <= 83; ++midi) {
            const double freq = 440.0 * std::pow(2.0, (static_cast<double>(midi) - 69.0) / 12.0);
            if (freq >= 0.45 * static_cast<double>(buf.sampleRate)) {
                continue;
            }
            const double omega = kTwoPi * freq / static_cast<double>(buf.sampleRate);
            const double coeff = 2.0 * std::cos(omega);
            double q0 = 0.0, q1 = 0.0, q2 = 0.0;
            for (double s : monoWin) {
                q0 = coeff * q1 - q2 + s;
                q2 = q1;
                q1 = q0;
            }
            const double power = q1 * q1 + q2 * q2 - q1 * q2 * coeff;
            if (power > 0.0) {
                chroma[static_cast<size_t>(midi % 12)] += std::sqrt(power);
            }
        }
    }

    double totalChroma = 0.0;
    for (double v : chroma) {
        totalChroma += v;
    }
    if (totalChroma <= 1e-6) {
        return;
    }

    auto correlate = [&](const std::array<double, 12>& profile, int shift) -> double {
        double meanX = 0.0, meanY = 0.0;
        for (int i = 0; i < 12; ++i) {
            meanX += chroma[static_cast<size_t>((i + shift) % 12)];
            meanY += profile[static_cast<size_t>(i)];
        }
        meanX /= 12.0;
        meanY /= 12.0;

        double num = 0.0, denX = 0.0, denY = 0.0;
        for (int i = 0; i < 12; ++i) {
            const double dx = chroma[static_cast<size_t>((i + shift) % 12)] - meanX;
            const double dy = profile[static_cast<size_t>(i)] - meanY;
            num += dx * dy;
            denX += dx * dx;
            denY += dy * dy;
        }
        const double den = std::sqrt(denX * denY);
        return (den > 1e-12) ? (num / den) : -1.0;
    };

    double bestCorr = -2.0;
    int bestRoot = 0;
    bool bestIsMinor = false;

    for (int root = 0; root < 12; ++root) {
        const double majR = correlate(kMajorProfile, root);
        if (majR > bestCorr) {
            bestCorr = majR;
            bestRoot = root;
            bestIsMinor = false;
        }
        const double minR = correlate(kMinorProfile, root);
        if (minR > bestCorr) {
            bestCorr = minR;
            bestRoot = root;
            bestIsMinor = true;
        }
    }

    if (bestCorr < 0.25) {
        return; // Likely unpitched percussion / noise.
    }

    outKey = bestIsMinor ? kMinorNames[static_cast<size_t>(bestRoot)] : kMajorNames[static_cast<size_t>(bestRoot)];
    outCamelot = bestIsMinor ? kMinorCamelot[static_cast<size_t>(bestRoot)] : kMajorCamelot[static_cast<size_t>(bestRoot)];
}

uint32_t ProbeBitDepthFromFileNoLock(std::wstring_view filePath) noexcept {
    std::wstring pathStr(filePath);
    UniqueHandle handle(::CreateFileW(
        pathStr.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr));
    if (!handle) {
        return 0;
    }

    // Read only first 256 KB for header probe.
    std::vector<std::byte> header(256 * 1024);
    DWORD got = 0;
    if (!::ReadFile(handle.Get(), header.data(), static_cast<DWORD>(header.size()), &got, nullptr) || got == 0) {
        return 0;
    }
    header.resize(got);

    struct MemCtx {
        const std::byte* data;
        sf_count_t size;
        sf_count_t pos;
    } ctx{header.data(), static_cast<sf_count_t>(header.size()), 0};

    SF_VIRTUAL_IO vio{};
    vio.get_filelen = [](void* u) -> sf_count_t { return static_cast<MemCtx*>(u)->size; };
    vio.seek = [](sf_count_t off, int w, void* u) -> sf_count_t {
        auto* c = static_cast<MemCtx*>(u);
        sf_count_t t = (w == SEEK_SET) ? off : ((w == SEEK_CUR) ? c->pos + off : c->size + off);
        if (t < 0 || t > c->size) return -1;
        c->pos = t;
        return t;
    };
    vio.read = [](void* ptr, sf_count_t count, void* u) -> sf_count_t {
        auto* c = static_cast<MemCtx*>(u);
        const sf_count_t avail = c->size - c->pos;
        const sf_count_t n = std::min(count, avail);
        if (n > 0) {
            std::memcpy(ptr, c->data + c->pos, static_cast<size_t>(n));
            c->pos += n;
        }
        return n;
    };
    vio.write = [](const void*, sf_count_t, void*) -> sf_count_t { return 0; };
    vio.tell = [](void* u) -> sf_count_t { return static_cast<MemCtx*>(u)->pos; };

    SF_INFO info{};
    SNDFILE* sf = ::sf_open_virtual(&vio, SFM_READ, &info, &ctx);
    if (sf == nullptr) {
        return 0;
    }
    ::sf_close(sf);

    switch (info.format & SF_FORMAT_SUBMASK) {
        case SF_FORMAT_PCM_S8:
        case SF_FORMAT_PCM_U8:
            return 8;
        case SF_FORMAT_PCM_16:
            return 16;
        case SF_FORMAT_PCM_24:
            return 24;
        case SF_FORMAT_PCM_32:
        case SF_FORMAT_FLOAT:
            return 32;
        case SF_FORMAT_DOUBLE:
            return 64;
        default:
            return 0;
    }
}

} // namespace

bool HasAsdSidecar(std::wstring_view audioPath) noexcept {
    if (audioPath.empty()) {
        return false;
    }
    std::wstring asdPath(audioPath);
    asdPath += L".asd";
    const DWORD attrs = ::GetFileAttributesW(asdPath.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

bool QueryFileFingerprint(
    std::wstring_view filePath,
    uint64_t& outMtimeTicks,
    uint64_t& outSizeBytes) noexcept {
    std::wstring pathStr(filePath);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!::GetFileAttributesExW(pathStr.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    ULARGE_INTEGER mt{};
    mt.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    mt.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    outMtimeTicks = mt.QuadPart;

    ULARGE_INTEGER sz{};
    sz.LowPart = fad.nFileSizeLow;
    sz.HighPart = fad.nFileSizeHigh;
    outSizeBytes = sz.QuadPart;
    return true;
}

AudioAnalysisMetrics AnalyzeAudioBuffer(const AudioBuffer& buf, uint32_t bitDepthHint) {
    AudioAnalysisMetrics m;
    m.filePath = buf.filePath;
    QueryFileFingerprint(buf.filePath, m.mtimeTicks, m.sizeBytes);
    m.sampleRate = buf.sampleRate;
    m.bitDepth = bitDepthHint;
    m.channels = buf.channels;
    m.durationSeconds = buf.durationSeconds;
    m.peakDbfs = static_cast<double>(buf.peakDbfs);
    m.hasAsdSidecar = HasAsdSidecar(buf.filePath);

    m.integratedLufs = ComputeIntegratedLufs(buf);
    m.bpm = EstimateBpm(buf);
    EstimateMusicalKey(buf, m.musicalKey, m.camelotKey);
    return m;
}

bool AnalyzeAudioFileNoLock(
    std::wstring_view filePath,
    AudioAnalysisMetrics& outMetrics,
    std::wstring& outError) {
    const AudioLoadResult loadRes = LoadAudioFileNoLock(filePath);
    if (!loadRes.Ok()) {
        outError = loadRes.errorMessage.empty() ? L"Failed to decode audio file." : loadRes.errorMessage;
        return false;
    }
    const uint32_t bitDepth = ProbeBitDepthFromFileNoLock(filePath);
    outMetrics = AnalyzeAudioBuffer(*loadRes.buffer, bitDepth);
    return true;
}

} // namespace ableton_core
