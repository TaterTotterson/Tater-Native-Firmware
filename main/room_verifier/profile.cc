#include "profile.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <strings.h>

#include "cJSON.h"

namespace tater_verifier {
namespace {

bool valid_depth(const uint8_t *data, size_t size)
{
    // Trainer validation metrics contain nested objects. Bound parser stack use
    // before passing user-supplied profiles to cJSON.
    constexpr int kMaxDepth = 16;
    int depth = 0;
    bool quoted = false;
    for (size_t i = 0; i < size; ++i) {
        const uint8_t byte = data[i];
        if (quoted && byte == '\\') {
            ++i;
        } else if (byte == '"') {
            quoted = !quoted;
        } else if (!quoted) {
            if ((byte == '{' || byte == '[') && ++depth > kMaxDepth) return false;
            if ((byte == '}' || byte == ']') && --depth < 0) return false;
        }
    }
    return !quoted && depth == 0;
}

const cJSON *get(const cJSON *object, const char *name)
{
    return cJSON_GetObjectItemCaseSensitive(object, name);
}

bool equals(const cJSON *object, const char *name, const char *value)
{
    const cJSON *item = get(object, name);
    return cJSON_IsString(item) && item->valuestring && std::strcmp(item->valuestring, value) == 0;
}

bool integer(const cJSON *item, int minimum, int maximum, uint8_t *value)
{
    if (!cJSON_IsNumber(item) || !std::isfinite(item->valuedouble)
        || item->valuedouble < minimum || item->valuedouble > maximum
        || item->valuedouble != item->valueint) {
        return false;
    }
    *value = static_cast<uint8_t>(item->valueint);
    return true;
}

bool number(const cJSON *item, double minimum, double maximum, double *value)
{
    if (!cJSON_IsNumber(item) || !std::isfinite(item->valuedouble)
        || item->valuedouble < minimum || item->valuedouble > maximum) {
        return false;
    }
    *value = item->valuedouble;
    return true;
}

bool parse_phrase(const cJSON *item, int max_frames, Phrase *phrase)
{
    if (!cJSON_IsArray(item)) return false;
    for (const cJSON *form = item->child; form; form = form->next) {
        if (phrase->form_count == kMaxForms || !cJSON_IsArray(form)) return false;
        auto &path = phrase->forms[phrase->form_count];
        for (const cJSON *phone = form->child; phone; phone = phone->next) {
            if (path.count >= std::min(kMaxPhones, max_frames)
                || !integer(phone, 0, kPhoneCount - 1, &path.phones[path.count])) {
                return false;
            }
            ++path.count;
        }
        if (!path.count) return false;
        ++phrase->form_count;
    }
    return phrase->form_count != 0;
}

bool parse_group(const cJSON *item, DecoderGroup *group)
{
    if (!equals(item, "margin_mode", "sat1")
        || !integer(get(item, "start_min"), 0, kPhoneFrames - 1, &group->start_min)
        || !integer(get(item, "start_max"), group->start_min, kPhoneFrames - 1, &group->start_max)
        || !integer(get(item, "end_min"), 35, kPhoneFrames, &group->end_min)
        || !integer(get(item, "end_max"), group->end_min, kPhoneFrames, &group->end_max)
        || !integer(get(item, "min_frames"), 1, kPhoneFrames, &group->min_frames)
        || !integer(get(item, "max_frames"), group->min_frames, kPhoneFrames, &group->max_frames)
        || group->end_max < group->start_min + group->min_frames
        || group->end_min > group->start_max + group->max_frames
        || !parse_phrase(get(item, "target"), group->max_frames, &group->phrases[0])) {
        return false;
    }
    const cJSON *rivals = get(item, "rivals");
    if (!cJSON_IsArray(rivals)) return false;
    for (const cJSON *rival = rivals->child; rival; rival = rival->next) {
        if (group->rival_count == kMaxRivals
            || !parse_phrase(rival, group->max_frames, &group->phrases[group->rival_count + 1])) {
            return false;
        }
        ++group->rival_count;
    }
    if (!group->rival_count) return false;

    // Reuse any leading phonemes common to all alternatives at each start.
    const auto &first = group->phrases[0].forms[0];
    group->prefix_count = first.count;
    for (int i = 0; i <= group->rival_count; ++i) {
        const auto &phrase = group->phrases[i];
        for (int j = 0; j < phrase.form_count; ++j) {
            const auto &path = phrase.forms[j];
            int end = std::min(group->prefix_count, path.count);
            int prefix = 0;
            while (prefix < end && path.phones[prefix] == first.phones[prefix]) ++prefix;
            group->prefix_count = static_cast<uint8_t>(prefix);
        }
    }
    return true;
}

}  // namespace

bool parse_profile(const uint8_t *data, size_t size, const char *detector_sha256, Profile *profile)
{
    if (!data || size == 0 || size > kMaxProfileBytes || !detector_sha256 || !profile
        || !valid_depth(data, size)) return false;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithLength(reinterpret_cast<const char*>(data), size), cJSON_Delete);
    const cJSON *detector = get(root.get(), "detector_sha256");
    uint8_t version = 0;
    const cJSON *rate = get(root.get(), "sample_rate");
    const cJSON *window = get(root.get(), "window_samples");
    const cJSON *policy = get(root.get(), "detector_policy");
    double detector_threshold = 0.0;
    std::memset(profile, 0, sizeof(*profile));
    if (!equals(root.get(), "type", "phone_path_verifier")
        || !integer(get(root.get(), "version"), 1, 1, &version)
        || !equals(root.get(), "acoustic_sha256", kAcousticSha256)
        || std::strlen(detector_sha256) != 64 || !cJSON_IsString(detector)
        || !detector->valuestring || strcasecmp(detector->valuestring, detector_sha256) != 0
        || !cJSON_IsNumber(rate) || rate->valuedouble != 16000
        || !cJSON_IsNumber(window) || window->valuedouble != 24000
        || !equals(policy, "environment", "balanced")
        || !integer(get(policy, "sliding_window"), 1, 10, &profile->detector_window)
        || !number(get(policy, "threshold"), 0.01, 1.0, &detector_threshold)
        || !number(get(root.get(), "threshold"), -200000, 200000, &profile->threshold)
        || !number(get(root.get(), "score_bias"), -10000, 10000, &profile->bias)) {
        return false;
    }
    profile->detector_threshold = static_cast<float>(detector_threshold);

    const cJSON *decoder = get(root.get(), "decoder");
    const cJSON *weights = get(root.get(), "score_weights");
    if (!cJSON_IsArray(decoder) || !cJSON_IsArray(weights)) return false;
    for (const cJSON *group = decoder->child; group; group = group->next) {
        if (profile->group_count == kMaxGroups || !parse_group(group, &profile->groups[profile->group_count])) {
            return false;
        }
        profile->feature_count += 5 + profile->groups[profile->group_count++].rival_count;
    }
    if (!profile->group_count || cJSON_GetArraySize(weights) != profile->feature_count) return false;
    for (int i = 0; i < profile->feature_count; ++i) {
        if (!number(cJSON_GetArrayItem(weights, i), -10000, 10000, &profile->weights[i])) return false;
    }
    return true;
}

}  // namespace tater_verifier
