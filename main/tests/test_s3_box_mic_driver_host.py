"""Compile the actual BOX microphone boot/recovery glue with peripheral fakes."""
import os
from pathlib import Path
import subprocess
import tempfile

main = Path(__file__).resolve().parents[1]
source = (main / 'boards/s3_box/audio_s3_box.c').read_text()
def function(signature):
    start = source.index(signature)
    return source[start:source.index('\n}\n', start) + 3]
production = function('esp_err_t tater_audio_i2s_init(void)') + function('static s3_box_mic_action_t microphone_step(void)')
fakes = r'''
#include "s3_box_mic_recovery.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE -2
#define TATER_MIC_MUTE_STATUS 1
#define GPIO_MODE_INPUT 1
#define GPIO_PULLUP_ENABLE 1
#define GPIO_PULLDOWN_DISABLE 0
#define GPIO_INTR_DISABLE 0
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_RETURN_ON_ERROR(call,...) do {int err=(call);if(err)return err;}while(0)
typedef int esp_err_t;
typedef struct { uint64_t pin_bit_mask;int mode,pull_up_en,pull_down_en,intr_type; } gpio_config_t;
static s3_box_mic_recovery_t s_mic_recovery;
static int s_mic_last_error, level=1, mic_error, rx_error;
static int mic_inits, speaker_inits, rx_disables, rx_enables, stops, wake_resets;
static int s_rx_chan=17;
static uint64_t now_ms;
static bool active;
int i2c_init(void){return ESP_OK;}
int speaker_amp_init(void){return ESP_OK;}
int i2s_init_duplex(void){return ESP_OK;}
int gpio_config(const gpio_config_t *cfg){assert(cfg->pin_bit_mask==2 && cfg->mode==GPIO_MODE_INPUT);return ESP_OK;}
int gpio_get_level(int pin){assert(pin==1);return level;}
int es7210_init(void){assert(level==1);++mic_inits;return mic_error;}
int es8311_init(void){++speaker_inits;return ESP_OK;}
void tater_audio_aec_init(void){}
void tater_wake_engine_reset(void){++wake_resets;}
uint64_t esp_timer_get_time(void){return now_ms*1000;}
void publish_mic_status(int error){(void)error;}
void tater_protocol_send_log(const char *level_name,const char *message){(void)level_name;(void)message;}
bool tater_protocol_voice_active(void){return active;}
void tater_protocol_stop_voice(bool abort){assert(abort && active);active=false;++stops;}
int i2s_channel_disable(int channel){assert(channel==s_rx_chan);++rx_disables;return rx_error;}
int i2s_channel_enable(int channel){assert(channel==s_rx_chan);++rx_enables;return rx_error;}
'''
tests = r'''
int main(void){
 level=0; // boot with the physical switch powering down the ADC
 assert(tater_audio_i2s_init()==ESP_OK);
 assert(mic_inits==0 && speaker_inits==1 && s_mic_recovery.hardware_muted);
 now_ms=1000;assert(microphone_step()==S3_BOX_MIC_WAIT);assert(mic_inits==0);
 level=1;assert(microphone_step()==S3_BOX_MIC_WAIT);
 now_ms=1050;assert(microphone_step()==S3_BOX_MIC_WAIT);
 assert(mic_inits==1 && rx_disables==1 && rx_enables==1 && wake_resets==1);
 now_ms=1249;assert(microphone_step()==S3_BOX_MIC_WAIT);
 now_ms=1250;assert(microphone_step()==S3_BOX_MIC_STREAM);
 assert(s_mic_recovery.codec_ready && s_mic_recovery.recoveries==1);
 active=true;level=0;now_ms=1300;assert(microphone_step()==S3_BOX_MIC_WAIT);
 assert(stops==1 && !active);
 level=1;mic_error=ESP_FAIL;now_ms=2000;assert(microphone_step()==S3_BOX_MIC_WAIT);
 now_ms=2050;assert(microphone_step()==S3_BOX_MIC_WAIT);
 assert(mic_inits==2 && rx_disables==1 && s_mic_recovery.failures==1 && wake_resets==1);
 now_ms=7049;assert(microphone_step()==S3_BOX_MIC_WAIT);assert(mic_inits==2);
 mic_error=ESP_OK;now_ms=7050;assert(microphone_step()==S3_BOX_MIC_WAIT);
 assert(mic_inits==3 && rx_disables==2 && rx_enables==2);
 now_ms=7250;assert(microphone_step()==S3_BOX_MIC_STREAM);
 // Persistent all-zero data schedules the same real reinit path, not a reset
 // of the whole board or its speaker TX channel.
 s3_box_mic_recovery_note_frame(&s_mic_recovery,false,7250);
 s3_box_mic_recovery_note_frame(&s_mic_recovery,false,9250);
 now_ms=12050;assert(microphone_step()==S3_BOX_MIC_WAIT);
 assert(mic_inits==4 && rx_disables==3 && rx_enables==3 && speaker_inits==1);
 puts("S3 Box actual driver: powered-off boot, ADC reinitialization, RX-only flush, settling, retry cooldown and voice abort passed");
 return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='s3-box-mic-driver-') as work:
    path = Path(work) / 'driver.c'
    path.write_text(fakes + production + tests)
    executable = Path(work) / 'driver'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    '-I', str(main / 'boards/s3_box'), str(path), '-o', str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
