#include "ableton_core/spectrogram.h"
#include "ableton_core/audio_analysis.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <numbers>
#include <vector>

namespace ableton_core {

namespace {

constexpr size_t kFftSize = 1024;
constexpr size_t kHalfBins = kFftSize / 2;

void FftInPlace(std::vector<std::complex<double>>& a) noexcept {
    const size_t n = a.size();
    // Bit-reversal permutation
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(a[i], a[j]);
        }
    }

    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    for (size_t len = 2; len <= n; len <<= 1) {
        const double angle = -kTwoPi / static_cast<double>(len);
        const std::complex<double> wLen(std::cos(angle), std::sin(angle));
        const size_t half = len >> 1;

        for (size_t i = 0; i < n; i += len) {
            std::complex<double> w(1.0, 0.0);
            for (size_t j = 0; j < half; ++j) {
                const std::complex<double> u = a[i + j];
                const std::complex<double> v = a[i + j + half] * w;
                a[i + j] = u + v;
                a[i + j + half] = u - v;
                w *= wLen;
            }
        }
    }
}

// 4-point Catmull-Rom cubic interpolation for 4x true-peak estimation.
float CubicSample(float xm1, float x0, float x1, float x2, float t) noexcept {
    const float c0 = x0;
    const float c1 = 0.5f * (x1 - xm1);
    const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
    const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

float MonoFrameAt(const AudioBuffer& buf, uint64_t frame) noexcept {
    const size_t base = static_cast<size_t>(frame * buf.channels);
    if (buf.channels == 1) {
        return buf.samples[base];
    }
    float sum = 0.0f;
    for (uint32_t ch = 0; ch < buf.channels; ++ch) {
        sum += buf.samples[base + ch];
    }
    return sum / static_cast<float>(buf.channels);
}

// Maps normalized intensity [0, 1] onto an Inferno/Magma-inspired RGB color ramp.
void MagmaColor(float t, uint8_t& outR, uint8_t& outG, uint8_t& outB) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    struct Stop {
        float pos;
        float r;
        float g;
        float b;
    };
    constexpr std::array<Stop, 6> kStops = {{
        {0.00f,  10.0f,  10.0f,  20.0f},
        {0.22f,  46.0f,  16.0f,  98.0f},
        {0.45f, 130.0f,  32.0f, 118.0f},
        {0.68f, 212.0f,  72.0f,  66.0f},
        {0.86f, 250.0f, 158.0f,  24.0f},
        {1.00f, 252.0f, 245.0f, 175.0f}
    }};

    size_t idx = 0;
    while (idx + 2 < kStops.size() && t > kStops[idx + 1].pos) {
        ++idx;
    }
    const Stop& a = kStops[idx];
    const Stop& b = kStops[idx + 1];
    const float span = std::max(1e-5f, b.pos - a.pos);
    const float f = std::clamp((t - a.pos) / span, 0.0f, 1.0f);

    outR = static_cast<uint8_t>(std::lround(a.r + (b.r - a.r) * f));
    outG = static_cast<uint8_t>(std::lround(a.g + (b.g - a.g) * f));
    outB = static_cast<uint8_t>(std::lround(a.b + (b.b - a.b) * f));
}

} // namespace

BufferLoudnessStats ComputeBufferLoudnessStats(const AudioBuffer& buf) {
    BufferLoudnessStats stats{};
    if (buf.frameCount == 0 || buf.channels == 0 || buf.samples.empty()) {
        return stats;
    }

    // RMS and 4x cubic-interpolated True-Peak (inter-sample overs)
    double sumSq = 0.0;
    float truePeak = buf.peakLinear;
    const uint64_t n = buf.frameCount;
    const uint32_t chCount = buf.channels;

    for (uint64_t f = 0; f < n; ++f) {
        const size_t base = static_cast<size_t>(f * chCount);
        for (uint32_t ch = 0; ch < chCount; ++ch) {
            const float s = buf.samples[base + ch];
            sumSq += static_cast<double>(s) * static_cast<double>(s);
            const float a = std::fabs(s);
            if (a > truePeak) {
                truePeak = a;
            }
        }
    }

    if (n >= 4) {
        // Sub-sample check at 0.25, 0.5, 0.75 between adjacent samples per channel.
        // Step by 1 frame for short clips; always covers full buffer accurately up to 10M frames.
        const uint64_t step = (n > 10'000'000ULL) ? (n / 10'000'000ULL) : 1ULL;
        for (uint32_t ch = 0; ch < chCount; ++ch) {
            for (uint64_t f = 1; f + 2 < n; f += step) {
                const float xm1 = buf.samples[static_cast<size_t>((f - 1) * chCount + ch)];
                const float x0  = buf.samples[static_cast<size_t>(f * chCount + ch)];
                const float x1  = buf.samples[static_cast<size_t>((f + 1) * chCount + ch)];
                const float x2  = buf.samples[static_cast<size_t>((f + 2) * chCount + ch)];

                const float s25 = std::fabs(CubicSample(xm1, x0, x1, x2, 0.25f));
                const float s50 = std::fabs(CubicSample(xm1, x0, x1, x2, 0.50f));
                const float s75 = std::fabs(CubicSample(xm1, x0, x1, x2, 0.75f));
                const float localMax = std::max({s25, s50, s75});
                if (localMax > truePeak) {
                    truePeak = localMax;
                }
            }
        }
    }

    const double totalSamples = static_cast<double>(n) * static_cast<double>(chCount);
    const double rmsLin = std::sqrt(sumSq / std::max(1.0, totalSamples));

    stats.rmsDbfs = (rmsLin > 1e-7) ? (20.0 * std::log10(rmsLin)) : -144.0;
    stats.peakDbfs = (buf.peakLinear > 1e-7f) ? (20.0 * std::log10(static_cast<double>(buf.peakLinear))) : -144.0;
    stats.truePeakDbtp = (truePeak > 1e-7f) ? (20.0 * std::log10(static_cast<double>(truePeak))) : -144.0;
    stats.clipped = (buf.peakLinear >= 0.999f) || (stats.truePeakDbtp >= 0.0);

    // Reuse existing EBU R128 / ITU-R BS.1770-4 integrated LUFS analyzer.
    const AudioAnalysisMetrics analysis = AnalyzeAudioBuffer(buf, 0);
    stats.integratedLufs = analysis.integratedLufs;
    return stats;
}

SpectrogramData ComputeSpectrogramHeatmap(
    const AudioBuffer& buf,
    uint32_t maxCols,
    uint32_t heightBins,
    uint8_t alpha) {
    SpectrogramData out;
    if (buf.frameCount == 0 || buf.channels == 0 || buf.sampleRate == 0 ||
        maxCols == 0 || heightBins == 0) {
        return out;
    }

    const uint32_t cols = std::max<uint32_t>(
        8u,
        std::min<uint32_t>(maxCols, static_cast<uint32_t>(std::max<uint64_t>(8ULL, buf.frameCount / 16ULL))));
    out.widthCols = cols;
    out.heightBins = heightBins;
    out.bgraPixels.resize(static_cast<size_t>(cols) * static_cast<size_t>(heightBins) * 4u);

    // Precompute Hann window
    std::vector<double> window(kFftSize);
    double winSum = 0.0;
    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    for (size_t i = 0; i < kFftSize; ++i) {
        const double w = 0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(kFftSize - 1)));
        window[i] = w;
        winSum += w;
    }
    const double normScale = 2.0 / std::max(1.0, winSum);

    // Precompute log-frequency bin mapping [30 Hz .. Nyquist]
    const double sr = static_cast<double>(buf.sampleRate);
    const double minFreq = 30.0;
    const double maxFreq = std::max(minFreq * 2.0, sr * 0.5);
    const double logMin = std::log(minFreq);
    const double logMax = std::log(maxFreq);

    std::vector<size_t> rowLo(heightBins);
    std::vector<size_t> rowHi(heightBins);
    for (uint32_t row = 0; row < heightBins; ++row) {
        // row 0 = top (highest freq), row heightBins-1 = bottom (lowest freq)
        const double t0 = static_cast<double>(heightBins - 1 - row) / static_cast<double>(heightBins);
        const double t1 = static_cast<double>(heightBins - row) / static_cast<double>(heightBins);
        const double f0 = std::exp(logMin + t0 * (logMax - logMin));
        const double f1 = std::exp(logMin + t1 * (logMax - logMin));
        const size_t b0 = std::clamp<size_t>(
            static_cast<size_t>(f0 * static_cast<double>(kFftSize) / sr), 1u, kHalfBins - 1u);
        const size_t b1 = std::clamp<size_t>(
            static_cast<size_t>(std::ceil(f1 * static_cast<double>(kFftSize) / sr)), b0 + 1u, kHalfBins);
        rowLo[row] = b0;
        rowHi[row] = b1;
    }

    std::vector<std::complex<double>> fftBuf(kFftSize);
    std::vector<float> magDb(kHalfBins);

    constexpr float kFloorDb = -84.0f;
    constexpr float kCeilDb = -4.0f;

    for (uint32_t col = 0; col < cols; ++col) {
        const double frac = (cols > 1) ? static_cast<double>(col) / static_cast<double>(cols - 1) : 0.0;
        const int64_t centerFrame = static_cast<int64_t>(std::llround(frac * static_cast<double>(buf.frameCount - 1)));
        const int64_t startFrame = centerFrame - static_cast<int64_t>(kFftSize / 2);

        for (size_t i = 0; i < kFftSize; ++i) {
            const int64_t f = startFrame + static_cast<int64_t>(i);
            const double sample = (f >= 0 && static_cast<uint64_t>(f) < buf.frameCount)
                ? static_cast<double>(MonoFrameAt(buf, static_cast<uint64_t>(f)))
                : 0.0;
            fftBuf[i] = std::complex<double>(sample * window[i], 0.0);
        }

        FftInPlace(fftBuf);

        for (size_t b = 1; b < kHalfBins; ++b) {
            const double mag = std::abs(fftBuf[b]) * normScale;
            magDb[b] = (mag > 1e-6) ? static_cast<float>(20.0 * std::log10(mag)) : -120.0f;
        }

        for (uint32_t row = 0; row < heightBins; ++row) {
            float maxVal = -120.0f;
            for (size_t b = rowLo[row]; b < rowHi[row]; ++b) {
                if (magDb[b] > maxVal) {
                    maxVal = magDb[b];
                }
            }
            const float norm = std::clamp((maxVal - kFloorDb) / (kCeilDb - kFloorDb), 0.0f, 1.0f);
            // Gentle gamma curve so subtle low-end rumble and room tone stay visible.
            const float boosted = std::pow(norm, 0.85f);

            uint8_t r = 0, g = 0, b = 0;
            MagmaColor(boosted, r, g, b);

            const size_t pxIdx = (static_cast<size_t>(row) * static_cast<size_t>(cols) + col) * 4u;
            // Premultiplied BGRA (D2D1_ALPHA_MODE_PREMULTIPLIED)
            const float aScale = static_cast<float>(alpha) / 255.0f;
            out.bgraPixels[pxIdx + 0] = static_cast<uint8_t>(std::lround(b * aScale));
            out.bgraPixels[pxIdx + 1] = static_cast<uint8_t>(std::lround(g * aScale));
            out.bgraPixels[pxIdx + 2] = static_cast<uint8_t>(std::lround(r * aScale));
            out.bgraPixels[pxIdx + 3] = alpha;
        }
    }

    return out;
}

} // namespace ableton_core
