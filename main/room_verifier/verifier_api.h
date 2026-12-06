#pragma once
#include <cstdint>

#include "profile.h"

namespace tater_verifier {
constexpr int kPcmSamples = 24000;
constexpr int kMfccValues = 148 * 40;
constexpr int kInputChunks = 3;
constexpr int kMfccChunkBytes = 76 * 40;
constexpr int kAdaptationChunkBytes = 250;
constexpr uint32_t kAdaptationBlobBytes = 3 * 120 * 250;
extern const int8_t* kAdapterWeight;
}  // namespace tater_verifier

extern "C" void tater_mfcc(const int16_t* pcm, float* coefficients);
extern "C" void tater_make_chunk(const float* coefficients, int chunk, int8_t* feature, int8_t* adapt);
double tater_phone_score_with_workspace(const tater_verifier::Profile& profile,
    const int8_t* output, float output_scale, float* diagnostic, float* workspace);
