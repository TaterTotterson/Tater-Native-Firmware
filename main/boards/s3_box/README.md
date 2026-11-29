# S3 Box microphone recovery

The BOX-3 hardware microphone mute signal is active-low on GPIO1. The physical
control cuts ES7210 power, so resuming I2S reads alone does not restore the ADC.
The audio task now waits for unmute, reinitializes the codec, flushes RX DMA,
resets wake features spanning the power gap, and discards a 200 ms settling interval. Speaker TX clocks and playback remain
running. Booting while hardware-muted defers microphone initialization.

The driver also detects two seconds of exact digital-zero data or read stalls.
Any real ADC sample breaks the silence interval. Recovery attempts have a
five-second retry limit and never run while hardware mute is active. Voice and
broadcast starts are rejected while hardware-muted. Software mute is retained
independently and is not cleared by the hardware button.

Status includes a `microphone` object with hardware mute, codec readiness,
recovery attempts, successful recoveries, failures and the latest error.

Reference: [Espressif BOX-3 board support](https://github.com/espressif/esp-bsp/blob/master/bsp/esp-box-3/include/bsp/esp-box-3.h)
identifies GPIO1 as mute status. [Meta's hardware-tested BOX-3 port](https://github.com/facebookincubator/muse-gadget-sdk/blob/main/esp32/devices/esp32-s3-box-3.md)
documents ADC power removal and reinitialization after unmute.

Host policy tests cover hardware mute/boot, debounce, settling, quiet noise,
continuous zero data and retry limits. Home touch/broadcast tests are separate.
On the connected BOX-3, the user confirmed physical mute/unmute recovery,
wake, and Home touch hold-to-broadcast on `0.8.5-rev2`. The installed build
was verified by firmware version and full ELF SHA-256. Booting while muted
and recovery failures were exercised with peripheral fakes in the host tests.
