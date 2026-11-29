#include "fake.h"
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ESP_LOGI(tag,...) ((void)(tag))
#define ESP_LOGW(tag,...) ((void)(tag))
#define ESP_ERROR_CHECK_WITHOUT_ABORT(x) ((void)(x))
#define TATER_STATE_PROVISIONING 1

typedef struct { const uint8_t *data, *end; } tater_wake_sound_asset_t;
static jmp_buf finish;
static unsigned tick, end_tick, scenario, starts, stops, aborts, resets;
static bool active;
esp_err_t tater_s3_box_touch_init(void) { return ESP_OK; }
const char *tater_s3_box_touch_controller(void) { return "GT911"; }
esp_err_t tater_s3_box_touch_read_home(bool *pressed)
{
    *pressed = tick>=5 && tick<55;
    if (scenario==1) *pressed=tick>=5 && tick<10;
    if (scenario==2) *pressed=tick<65;
    if (scenario==3 || scenario==4) {
        *pressed=(tick>=5 && tick<90) || (scenario==4 && tick>=100 && tick<150);
        if (tick>=55 && tick<58) return ESP_ERR_TIMEOUT;
    }
    if (scenario==5) *pressed=(tick>=5 && tick<9) || (tick>=14 && tick<18) ||
        (tick>=23 && tick<27) || (tick>=32 && tick<36) || (tick>=41 && tick<45) || (tick>=55 && tick<400);
    return ESP_OK;
}
void tater_protocol_send_log(const char *a,const char *b) { (void)a;(void)b; }
bool tater_protocol_timer_is_ringing(void) { return false; }
bool tater_protocol_timer_is_active(void) { return false; }
void tater_protocol_timer_stop_from_device(void) {}
bool tater_protocol_voice_active(void) { return active; }
void tater_protocol_start_voice(const char *wake,const char *source)
{ assert(!strcmp(wake,"push to intercom") && !strcmp(source,"center_button_hold")); starts++;active=true; }
void tater_protocol_stop_voice(bool abort) { assert(active);stops++;aborts+=abort;active=false; }
void tater_protocol_send_status(const char *s) { (void)s; }
bool tater_playback_is_playing(void) { return false; }
void tater_playback_stop(void) {}
bool tater_ota_is_running(void) { return scenario==6; }
bool tater_live_settings_push_to_talk_enabled(void) { return true; }
void tater_leds_clear_setup_reset_feedback(void) {}
void tater_leds_show_setup_reset_countdown(uint8_t a,uint8_t b) { (void)a;(void)b; }
void tater_leds_show_setup_reset_clicks(uint8_t a,uint8_t b) { (void)a;(void)b; }
void tater_leds_show_setup_reset_success(void) {}
void tater_leds_set_state(int state) { (void)state; }
const tater_wake_sound_asset_t *tater_wake_sound_asset_lookup(const char *s) { (void)s;return NULL; }
esp_err_t tater_playback_play_wav_data_local(const uint8_t *d,size_t n,const char *s) { (void)d;(void)n;(void)s;return ESP_OK; }
const char *esp_err_to_name(esp_err_t e) { (void)e;return "error"; }
esp_err_t tater_config_clear(void) { resets++;return ESP_OK; }
void esp_restart(void) { resets++; }
void vTaskDelay(unsigned ms) { assert(ms==20);if(++tick>=end_tick)longjmp(finish,1); }
int xTaskCreatePinnedToCore(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,void *handle,int core)
{ (void)fn;(void)name;(void)stack;(void)arg;(void)priority;(void)handle;(void)core;return 1; }
#include "button_under_test.c"
int main(void)
{
    for (scenario=0;scenario<8;scenario++) {
        tick=starts=stops=aborts=resets=0;end_tick=scenario==5 ? 450 : 180;active=scenario==7;
        if (!setjmp(finish)) button_task(NULL);
        assert(resets==0);
        if (scenario==0 || scenario==5) assert(starts==1 && stops==1 && aborts==0);
        if (scenario==1 || scenario==2 || scenario==6) assert(starts==0 && stops==0);
        if (scenario==3) assert(starts==1 && stops==1 && aborts==1);
        if (scenario==4) assert(starts==2 && stops==2 && aborts==1);
        if (scenario==7) assert(starts==0 && stops==1 && aborts==1);
    }
    puts("PASS actual S3 Home button task: hold/release broadcast, taps/boot holds ignored, I2C abort/rearm, no setup reset, OTA exclusion and active-voice cancel");
}
