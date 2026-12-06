#pragma once

#include <cstddef>
#include <cstdint>

namespace tater_room_verifier {

constexpr size_t kAcousticModelBytes = 506464;

// The legacy test partition can be mapped only from an internal-stack task.
const uint8_t *map_test_assets();
const uint8_t *load_cached_assets(uint8_t *buffer);
bool download_assets(uint8_t *buffer);
bool evict_cached_assets();

}  // namespace tater_room_verifier
