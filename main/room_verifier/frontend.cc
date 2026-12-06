#include "frontend_data.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace tater_verifier {
namespace {
constexpr int kFftLength = 512;
constexpr int kFrameCount = 148;
constexpr int kFrameSamples = 400;
constexpr int kHop = 160;
constexpr int kChannels = 40;

void spectrum(const int16_t* audio, float* power) {
    constexpr unsigned kComplexLength = kFftLength / 2;
    float real[kComplexLength]{};
    float imaginary[kComplexLength]{};
    int32_t sum = 0;
    for (int i = 0; i < kFrameSamples; ++i) {
        sum += audio[i];
    }
    const float mean = static_cast<float>(sum) / kFrameSamples;
    float last = static_cast<float>(audio[0]) - mean;
    unsigned reversed = 0;
    for (int i = 0; i < kFrameSamples; i += 2) {
        const float even = static_cast<float>(audio[i]) - mean;
        const float odd = static_cast<float>(audio[i + 1]) - mean;
        real[reversed] = (even - 0.97f * last) * kPoveyWindow[i];
        imaginary[reversed] = (odd - 0.97f * even) * kPoveyWindow[i + 1];
        last = odd;
        unsigned mask = kComplexLength >> 1;
        while ((reversed & mask) != 0) {
            reversed ^= mask;
            mask >>= 1;
        }
        reversed |= mask;
    }
    for (int step = 2; step <= static_cast<int>(kComplexLength); step *= 2) {
        const int half = step / 2;
        const int stride = kFftLength / step;
        for (int start = 0; start < static_cast<int>(kComplexLength); start += step) {
            for (int i = 0; i < half; ++i) {
                const int first = start + i;
                const int second = first + half;
                const float cs = kFftCos[i * stride];
                const float sn = kFftSin[i * stride];
                const float r = real[second] * cs - imaginary[second] * sn;
                const float im = real[second] * sn + imaginary[second] * cs;
                real[second] = real[first] - r;
                imaginary[second] = imaginary[first] - im;
                real[first] += r;
                imaginary[first] += im;
            }
        }
    }

    // The transform packs odd and even real samples into a half-size complex FFT.
    // Recover the real-input spectrum using the conjugate of the mirrored bin.
    for (unsigned i = 0; i < kComplexLength; ++i) {
        const unsigned mirror = (kComplexLength - i) & (kComplexLength - 1);
        const float er = 0.5f * (real[i] + real[mirror]);
        const float ei = 0.5f * (imaginary[i] - imaginary[mirror]);
        const float orr = 0.5f * (imaginary[i] + imaginary[mirror]);
        const float oi = 0.5f * (real[mirror] - real[i]);
        const float r = er + kFftCos[i] * orr - kFftSin[i] * oi;
        const float im = ei + kFftCos[i] * oi + kFftSin[i] * orr;
        power[i] = r * r + im * im;
    }
}

void cepstrum(const int16_t* audio, float* coefficients) {
    float power[kFftLength / 2];
    spectrum(audio, power);
    float log_mel[kChannels];
    for (int band = 0; band < kChannels; ++band) {
        float energy = 0.0f;
        const float* weight = kMelWeights + kMelIndex[band];
        for (int i = kMelStart[band]; i < kMelEnd[band]; ++i) {
            energy += *weight++ * power[i];
        }
        log_mel[band] = std::log(std::max(energy, std::numeric_limits<float>::epsilon()));
    }
    for (int band = 0; band < kChannels; ++band) {
        float dot = 0.0f;
        for (int i = 0; i < kChannels; ++i) {
            dot += kCepstrum[band * kChannels + i] * log_mel[i];
        }
        coefficients[band] = dot;
    }
}

int8_t quantize(float value, const float* scale_and_zero) {
    const float q = value / scale_and_zero[0] + scale_and_zero[1];
    return static_cast<int8_t>(std::clamp(std::nearbyint(q), -128.0f, 127.0f));
}

void adaptation(const float* mfcc, int chunk, int8_t* output) {
    constexpr int kInputFeatures = 120;
    constexpr int kOutputFeatures = 250;
    constexpr int kChunkEnds[3]{51, 102, 148};
    const int end = kChunkEnds[chunk];
    float input[kInputFeatures];
    for (int channel = 0; channel < kChannels; ++channel) {
        float sum = 0.0f;
        float square = 0.0f;
        float diff_sum = 0.0f;
        float diff_square = 0.0f;
        float last = mfcc[channel];
        for (int i = 0; i < end; ++i) {
            const float now = mfcc[i * kChannels + channel];
            sum += now;
            square += now * now;
            const float diff = now - last;
            diff_sum += diff;
            diff_square += diff * diff;
            last = now;
        }
        const float mean = sum / end;
        const float variance = std::max(0.0f, square / end - mean * mean);
        const float diff_mean = diff_sum / (end - 1);
        const float diff_variance = std::max(0.0f, diff_square / (end - 1) - diff_mean * diff_mean);
        input[channel] = mean;
        input[channel + kChannels] = std::log(std::sqrt(variance) + 0.15f);
        input[channel + kChannels * 2] = std::log(std::sqrt(diff_variance) + 0.15f);
    }
    for (int i = 0; i < kOutputFeatures; ++i) {
        float dot = 0.0f;
        const int row = chunk * kOutputFeatures + i;
        const int8_t* w = kAdapterWeight + row * kInputFeatures;
        for (int j = 0; j < kInputFeatures; ++j) {
            dot += static_cast<float>(w[j]) * input[j];
        }
        const float value = dot * kAdapterScale[row] + kAdapterOffset[row];
        output[i] = quantize(value, kAdapterQuantization);
    }
}
}  // namespace
}  // namespace tater_verifier

extern "C" void tater_mfcc(const int16_t* pcm, float* coefficients) {
    using namespace tater_verifier;
    for (int i = 0; i < kFrameCount; ++i) {
        cepstrum(pcm + i * kHop, coefficients + i * kChannels);
    }
}

extern "C" void tater_make_chunk(const float* coefficients, int chunk, int8_t* feature, int8_t* adapt) {
    using namespace tater_verifier;
    for (int frame = 0; frame < 76; ++frame) {
        const int input = std::clamp(chunk * 51 + frame - 15, 0, kFrameCount - 1);
        for (int i = 0; i < kChannels; ++i) {
            const float x = (coefficients[input * kChannels + i] - kMfccMean[i]) / kMfccStd[i];
            feature[frame * kChannels + i] = quantize(x, kMfccQuantization);
        }
    }
    adaptation(coefficients, chunk, adapt);
}
