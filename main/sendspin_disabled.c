#include "sendspin_player.h"

#include <string.h>

esp_err_t tater_sendspin_init(const tater_config_t *config) { (void)config; return ESP_OK; }
bool tater_sendspin_claim_native_audio(uint32_t timeout_ms) { (void)timeout_ms; return true; }
void tater_sendspin_release_native_audio(void) {}
bool tater_sendspin_begin_native_overlay(void) { return false; }
esp_err_t tater_sendspin_write_native_overlay(const int16_t *frames, size_t count, uint32_t timeout_ms)
{ (void)frames; (void)count; (void)timeout_ms; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t tater_sendspin_end_native_overlay(uint32_t timeout_ms) { (void)timeout_ms; return ESP_ERR_NOT_SUPPORTED; }
void tater_sendspin_abort_native_overlay(void) {}
void tater_sendspin_set_voice_duck(bool active) { (void)active; }
void tater_sendspin_set_volume(uint8_t volume) { (void)volume; }
bool tater_sendspin_set_output_channel_mode(const char *mode) { (void)mode; return false; }
const char *tater_sendspin_output_channel_mode(void) { return "mono"; }
bool tater_sendspin_is_playing(void) { return false; }
void tater_sendspin_stats_snapshot(tater_sendspin_stats_t *stats)
{ if (stats) memset(stats, 0, sizeof(*stats)); }
