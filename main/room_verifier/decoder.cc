#include "profile.h"
#include "decoder_data.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace tater_verifier {
namespace {
constexpr float kUnavailable = -10000.0f;

struct Span {
    int first;
    int last;
    float score;
};

using PhoneCosts = float[kPhoneCount][kPhoneFrames + 1];

void run_pronunciation(const PhoneCosts& sum, const uint8_t *phones, int count,
        int start, int limit, const float* initial, float* output) {
    constexpr int kPad = 10;
    float first[kPhoneFrames + 1];
    float second[kPhoneFrames + 1];
    float values[kPhoneFrames + kPad + 1];
    float long_values[kPhoneFrames + kPad + 1];
    float* prior = first;
    float* next = second;
    std::copy(initial, initial + limit + 1, prior);
    std::fill(values + start, values + start + kPad, kUnavailable);
    std::fill(long_values + start, long_values + start + kPad, kUnavailable);

    for (int position = 0; position < count; ++position) {
        const float* phone = sum[phones[position]];
        next[start] = kUnavailable;
        for (int i = start; i < limit; ++i) {
            const float value = prior[i] - phone[i];
            values[i + kPad] = value;
            long_values[i + kPad] = value + 0.3f * i;
        }
        for (int end = start + 1; end <= limit; ++end) {
            const float* recent = values + end + kPad;
            const float* older = long_values + end + kPad;
            const float recent_a = std::max(recent[-1], recent[-2]);
            const float recent_b = std::max(recent[-3], recent[-4]);
            const float recent_c = std::max(recent[-5], recent[-6]);
            const float recent_best = std::max(std::max(recent_a, recent_b), recent_c);
            const float older_a = std::max(older[-7], older[-8]);
            const float older_b = std::max(older[-9], older[-10]);
            const float older_best = std::max(older_a, older_b) - 0.3f * (end - 6);
            next[end] = std::max(kUnavailable, std::max(recent_best, older_best) + phone[end]);
        }
        std::swap(prior, next);
    }
    std::copy(prior + start, prior + limit + 1, output + start);
}

void initialize(const PhoneCosts& sum, const DecoderGroup& group, int start, int limit, float* output) {
    std::fill(output, output + limit + 1, kUnavailable);
    output[start] = 0.0f;
    if (group.prefix_count) {
        run_pronunciation(sum, group.phrases[0].forms[0].phones, group.prefix_count,
                          start, limit, output, output);
    }
}

void score_forms(const PhoneCosts& sum, const Phrase& phrase, int prefix_count, int start, int limit,
        int first_end, const float* initial, float* out) {
    const auto& first = phrase.forms[0];
    run_pronunciation(sum, first.phones + prefix_count, first.count - prefix_count,
                      start, limit, initial, out);
    for (int form = 1; form < phrase.form_count; ++form) {
        const auto& word = phrase.forms[form];
        float alternate[kPhoneFrames + 1];
        run_pronunciation(sum, word.phones + prefix_count, word.count - prefix_count,
                          start, limit, initial, alternate);
        for (int e = first_end; e <= limit; ++e) {
            out[e] = std::max(out[e], alternate[e]);
        }
    }
}

void features_for_span(const PhoneCosts& sum, const DecoderGroup& group, float* output) {
    Span target{group.start_min, group.end_min, kUnavailable};
    for (int start = group.start_min; start <= group.start_max; ++start) {
        const int limit = std::min<int>(group.end_max, start + group.max_frames);
        const int earliest = std::max<int>(group.end_min, start + group.min_frames);
        if (earliest > limit) continue;
        float initial[kPhoneFrames + 1];
        float paths[kPhoneFrames + 1];
        initialize(sum, group, start, limit, initial);
        score_forms(sum, group.phrases[0], group.prefix_count, start, limit, earliest, initial, paths);
        for (int finish = earliest; finish <= limit; ++finish) {
            const float score = paths[finish] / static_cast<float>(finish - start);
            // Stable ties keep the first start/end pair, as in the ESP32 reference.
            if (score > target.score + 3.e-7f) {
                target = {start, finish, score};
            }
        }
    }

    float best_shared = kUnavailable;
    float best_independent = kUnavailable;
    for (int start = group.start_min; start <= group.start_max; ++start) {
        const int limit = std::min<int>(group.end_max, start + group.max_frames);
        const int earliest = std::max<int>(group.end_min, start + group.min_frames);
        if (earliest > limit) continue;
        float initial[kPhoneFrames + 1];
        float paths[kPhoneFrames + 1];
        initialize(sum, group, start, limit, initial);
        for (int rival = 0; rival < group.rival_count; ++rival) {
            score_forms(sum, group.phrases[1 + rival], group.prefix_count,
                        start, limit, earliest, initial, paths);
            for (int finish = earliest; finish <= limit; ++finish) {
                const float score = paths[finish] / static_cast<float>(finish - start);
                best_independent = std::max(best_independent, score);
                if (start == target.first && finish == target.last) {
                    best_shared = std::max(best_shared, score);
                    output[5 + rival] = target.score - score;
                }
            }
        }
    }
    output[0] = target.score;
    output[1] = std::clamp(target.score - best_shared, -8.0f, 8.0f);
    output[2] = static_cast<float>(target.first) / kPhoneFrames;
    output[3] = static_cast<float>(target.last) / kPhoneFrames;
    output[4] = target.score - best_independent;
}

void phoneme_costs(const int8_t* output, float scale, PhoneCosts& sum) {
    float exponent[256];
    for (int difference = 0; difference < 256; ++difference) {
        exponent[difference] = std::exp(-scale * static_cast<float>(difference));
    }
    for (int phone = 0; phone < kPhoneCount; ++phone) {
        sum[phone][0] = 0.0f;
    }
    for (int frame = 0; frame < kPhoneFrames; ++frame) {
        const int8_t* row = output + frame * kPdfCount;
        const int8_t peak = *std::max_element(row, row + kPdfCount);
        float logarithm[kPhoneCount];
        float best = -std::numeric_limits<float>::infinity();
        for (int phone = 0; phone < kPhoneCount; ++phone) {
            float mass = 0.0f;
            for (int pos = kPhoneOffsets[phone]; pos < kPhoneOffsets[phone + 1]; ++pos) {
                const int difference = static_cast<int>(peak) - row[kPdfIndex[pos]];
                mass += exponent[difference];
            }
            logarithm[phone] = std::log(mass);
            best = std::max(best, logarithm[phone]);
        }
        for (int phone = 0; phone < kPhoneCount; ++phone) {
            sum[phone][frame + 1] = sum[phone][frame] + (logarithm[phone] - best);
        }
    }
}
}  // namespace

double score(const Profile& profile, const int8_t* output, float output_scale,
        float* diagnostic, PhoneCosts& costs) {
    phoneme_costs(output, output_scale, costs);
    float features[kMaxFeatures]{};
    int offset = 0;
    for (int index = 0; index < profile.group_count; ++index) {
        const auto& group = profile.groups[index];
        features_for_span(costs, group, features + offset);
        offset += 5 + group.rival_count;
    }
    if (diagnostic) {
        std::copy(features, features + profile.feature_count, diagnostic);
    }
    double result = profile.bias;
    for (int i = 0; i < profile.feature_count; ++i) {
        result += profile.weights[i] * static_cast<double>(features[i]);
    }
    return result;
}
}  // namespace tater_verifier

double tater_phone_score_with_workspace(const tater_verifier::Profile& profile,
        const int8_t* output, float output_scale, float* diagnostic, float* workspace) {
    auto& costs = *reinterpret_cast<tater_verifier::PhoneCosts*>(workspace);
    return tater_verifier::score(profile, output, output_scale, diagnostic, costs);
}
