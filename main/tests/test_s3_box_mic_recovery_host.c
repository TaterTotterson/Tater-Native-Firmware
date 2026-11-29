#include "s3_box_mic_recovery.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    s3_box_mic_recovery_t s;
    // The failure seen on hardware: mute removes ADC power, unmute requires
    // initialization even though the ESP keeps receiving valid all-zero DMA.
    s3_box_mic_recovery_init(&s, false, true);
    assert(s3_box_mic_recovery_step(&s, false, 0) == S3_BOX_MIC_STREAM);
    assert(s3_box_mic_recovery_step(&s, true, 100) == S3_BOX_MIC_WAIT);
    assert(!s.codec_ready && s.hardware_muted);
    assert(s3_box_mic_recovery_step(&s, true, 10000) == S3_BOX_MIC_WAIT);
    assert(s.attempts == 0);
    assert(s3_box_mic_recovery_step(&s, false, 10001) == S3_BOX_MIC_WAIT);
    assert(s3_box_mic_recovery_step(&s, false, 10050) == S3_BOX_MIC_WAIT);
    assert(s3_box_mic_recovery_step(&s, false, 10051) == S3_BOX_MIC_REINITIALIZE);
    s3_box_mic_recovery_result(&s, true, 10080);
    assert(s3_box_mic_recovery_step(&s, false, 10279) == S3_BOX_MIC_WAIT);
    assert(s3_box_mic_recovery_step(&s, false, 10280) == S3_BOX_MIC_STREAM);
    assert(s.recoveries == 1 && s.failures == 0);

    // Booting with hardware mute on must not probe an unpowered codec or
    // repeatedly retry it. A short release followed by mute never restores it.
    s3_box_mic_recovery_init(&s, true, false);
    for (unsigned t = 0; t < 60000; t += 10)
        assert(s3_box_mic_recovery_step(&s, true, t) == S3_BOX_MIC_WAIT);
    assert(s3_box_mic_recovery_step(&s, false, 60000) == S3_BOX_MIC_WAIT);
    assert(s3_box_mic_recovery_step(&s, true, 60020) == S3_BOX_MIC_WAIT);
    assert(s.attempts == 0);
    assert(s3_box_mic_recovery_step(&s, false, 61000) == S3_BOX_MIC_WAIT);
    assert(s3_box_mic_recovery_step(&s, false, 61050) == S3_BOX_MIC_REINITIALIZE);
    s3_box_mic_recovery_result(&s, false, 61060);
    assert(s.failures == 1 && !s.codec_ready);
    assert(s3_box_mic_recovery_step(&s, false, 66049) == S3_BOX_MIC_WAIT);
    assert(s3_box_mic_recovery_step(&s, false, 66050) == S3_BOX_MIC_REINITIALIZE);
    s3_box_mic_recovery_result(&s, true, 66060);
    assert(s3_box_mic_recovery_step(&s, false, 66260) == S3_BOX_MIC_STREAM);

    // Exact digital zero for 2 seconds triggers recovery. Any real ADC noise
    // breaks that interval, so quiet rooms never meet the failure condition.
    s3_box_mic_recovery_init(&s, false, true);
    for (unsigned t = 0; t < 10000; t += 10) {
        s3_box_mic_recovery_note_frame(&s, t % 100 == 0, t);
        assert(s.codec_ready);
    }
    s3_box_mic_recovery_note_frame(&s, true, 10000);
    s3_box_mic_recovery_note_frame(&s, false, 10010);
    s3_box_mic_recovery_note_frame(&s, false, 12009);
    assert(s.codec_ready);
    s3_box_mic_recovery_note_frame(&s, false, 12010);
    assert(!s.codec_ready);
    assert(s3_box_mic_recovery_step(&s, false, 12010) == S3_BOX_MIC_REINITIALIZE);
    s3_box_mic_recovery_result(&s, true, 12020);
    s3_box_mic_recovery_note_frame(&s, false, 12220);
    s3_box_mic_recovery_note_frame(&s, false, 14220);
    assert(!s.codec_ready);
    assert(s3_box_mic_recovery_step(&s, false, 14220) == S3_BOX_MIC_WAIT);
    assert(s3_box_mic_recovery_step(&s, false, 17010) == S3_BOX_MIC_REINITIALIZE);
    // Hardware mute still wins over an exhausted watchdog retry delay.
    assert(s3_box_mic_recovery_step(&s, true, 22010) == S3_BOX_MIC_WAIT);
    puts("S3 Box microphone: hardware mute, power-loss recovery, settling, quiet audio, digital-zero recovery and retry limits passed");
    return 0;
}
