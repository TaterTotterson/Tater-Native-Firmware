#include "room_verifier/profile.h"
#include "room_verifier/verifier_api.h"

#include <array>
#include <cassert>
#include <cmath>
#include <fstream>
#include <iterator>
#include <string>

using namespace tater_verifier;

bool parse(const std::string& json, Profile *profile, const char *detector = kBuiltinDetectorSha256)
{
    return parse_profile(reinterpret_cast<const uint8_t *>(json.data()), json.size(), detector, profile);
}

double score(const Profile& profile)
{
    std::array<int8_t, kPhoneFrames * kPdfCount> logits;
    for (int i = 0; i < static_cast<int>(logits.size()); ++i) logits[i] = (i * 13 + i / 7) % 113 - 67;
    std::array<float, kPhoneCount * (kPhoneFrames + 1)> workspace;
    return tater_phone_score_with_workspace(profile, logits.data(), 0.04f, nullptr, workspace.data());
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::ifstream input(argv[1]);
    const std::string builtin((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    Profile profile;
    assert(parse(builtin, &profile));
    assert(profile.group_count == 2 && profile.feature_count == 28);
    assert(profile.groups[0].prefix_count == 2);
    assert(profile.detector_window == 5 && std::abs(profile.detector_threshold - 0.95f) < 1e-6);
    assert(std::abs(profile.threshold - (-1.1621791063970428)) < 1e-9);
    // The expected scores below come from the Trainer's Python decoder on these logits.
    assert(std::abs(score(profile) - 1.2321003793149359) < 2e-4);
    assert(!parse(builtin, &profile, kAcousticSha256));
    assert(!parse(builtin.substr(0, builtin.size() / 2), &profile));
    assert(!parse(std::string(kMaxProfileBytes + 1, ' '), &profile));

    const std::string custom = std::string(R"({"type":"phone_path_verifier","version":1,
        "acoustic_sha256":")") + kAcousticSha256 + R"(","detector_sha256":")" + kBuiltinDetectorSha256 + R"(",
        "sample_rate":16000,"window_samples":24000,"threshold":0.5,"score_bias":0.075,
        "detector_policy":{"environment":"balanced","threshold":0.93,"sliding_window":6},
        "decoder":[{"target":[[4,5,17,24,25],[4,5,16,24,25],[4,4,17,24,25]],
            "rivals":[[[4,5,6,7],[4,5,7,8]],[[4,5,20,21,22,23]]],
            "start_min":7,"start_max":37,"end_min":36,"end_max":48,
            "min_frames":8,"max_frames":34,"margin_mode":"sat1"}],
        "score_weights":[1,2,3,4,5,6,7]})";
    assert(parse(custom, &profile));
    assert(profile.group_count == 1 && profile.feature_count == 7 && profile.detector_window == 6);
    assert(profile.groups[0].prefix_count == 1 && profile.groups[0].phrases[0].form_count == 3);
    assert(std::abs(score(profile) - 6.325121798366308) < 2e-4);

    std::string invalid = custom;
    invalid.replace(invalid.find("17,24,25"), 8, "41,24,25");
    assert(!parse(invalid, &profile));
    invalid = custom;
    invalid.replace(invalid.find("1,2,3,4,5,6,7"), 13, "1,2,3");
    assert(!parse(invalid, &profile));
}
