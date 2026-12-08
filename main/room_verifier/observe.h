#pragma once

#include <cstdint>

#include "cJSON.h"
#include "profile.h"

namespace tater_room_verifier {

enum class Result { NotApplicable, Pending, Accept, Reject, Unavailable };

void start();
void select_builtin(bool enabled);
// Ownership transfers to the verifier. Selection and check run on the wake task.
void select_profile(tater_verifier::Profile *profile, const char *wake_word);
bool detector_policy(float *threshold, uint8_t *window);
Result check(uint64_t trigger_end_sample);
Result result();
void record_timeout();
void add_status(cJSON *wake, bool enabled);

}  // namespace tater_room_verifier
