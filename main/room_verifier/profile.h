#pragma once

#include <cstddef>
#include <cstdint>

namespace tater_verifier {

constexpr char kAcousticSha256[] = "0a0073b52e073fc6791cea572c73fe6bf7e84c450153682ce800fddf277660cc";
constexpr char kBuiltinDetectorSha256[] = "ab1ca7bee7aca0f6f9555054e713d15199832e7e2dd53bdf07837fca768133f1";
constexpr size_t kMaxProfileBytes = 32 * 1024;
constexpr int kPdfCount = 324;
constexpr int kPhoneCount = 41;
constexpr int kPhoneFrames = 50;
constexpr int kMaxGroups = 2;
constexpr int kMaxRivals = 9;
constexpr int kMaxForms = 3;
constexpr int kMaxPhones = 44;
constexpr int kMaxFeatures = kMaxGroups * (5 + kMaxRivals);

struct Pronunciation {
    uint8_t count;
    uint8_t phones[kMaxPhones];
};

struct Phrase {
    uint8_t form_count;
    Pronunciation forms[kMaxForms];
};

struct DecoderGroup {
    uint8_t start_min;
    uint8_t start_max;
    uint8_t end_min;
    uint8_t end_max;
    uint8_t min_frames;
    uint8_t max_frames;
    uint8_t rival_count;
    uint8_t prefix_count;
    Phrase phrases[1 + kMaxRivals];
};

struct Profile {
    uint8_t group_count;
    uint8_t feature_count;
    uint8_t detector_window;
    float detector_threshold;
    double threshold;
    double bias;
    double weights[kMaxFeatures];
    DecoderGroup groups[kMaxGroups];
};

bool parse_profile(const uint8_t *data, size_t size, const char *detector_sha256, Profile *profile);

}  // namespace tater_verifier
