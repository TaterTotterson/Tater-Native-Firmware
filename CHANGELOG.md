# Changelog

## 0.9.1

- **On-device verifier control.** Satellite1, Voice PE, ReSpeaker XVF3800 and ESP32-S3-BOX-3 can turn local wake verification on or off live from Tater or the Home Assistant bridge. It defaults to On when the active wake bundle includes a verifier.
- **TV Nearby follows your verifier settings.** STT runs when you select it. Choose On-device Off and STT On to use STT verification on its own.
- **Atom Echo 0.8.6.** The original M5Stack Atom Echo receives the STT wake-check change through its existing STT controls.
- **Controller updates.** Open Wake Verifier to apply either setting to all satellites or one at a time. [Tater 3.0.18](https://github.com/TaterTotterson/Tater/releases/tag/v3.0.18) · [Home Assistant bridge 1.4.46](https://github.com/TaterTotterson/Tater-Home-Assistant-Satellites/releases/tag/v1.4.46)

## 0.9.0

- **On-device wake verification.** Satellite1, Voice PE, ReSpeaker XVF3800 and ESP32-S3-BOX-3 can now check the wake phrase locally after microWakeWord triggers, helping block false wakes from similar phrases, TV audio and room noise.
- **Updated built-in Hey Tater.** The four verifier-capable boards ship the v13 microWakeWord detector, wake boundary and verifier profile together.
- **Trainer wake bundles.** The satellite uses a compatible verifier and boundary when the selected bundle provides them. Existing bundles continue to load. The verifier reports **Off** when the selected bundle has no verifier.
- **First-use setup.** These boards download and verify the shared acoustic files on first use, then reuse a local cache. Wake detection continues while the verifier is unavailable. The original M5Stack Atom Echo stays on 0.8.5 with its existing microWakeWord and boundary.
- **Tater and Home Assistant bridge.** Keep your offloaded STT wake check enabled until the satellite shows **Enforcing** under **On-device wake verification**. You can then turn off the offloaded STT check to verify wake words entirely on the satellite.

## S3 Box 0.8.5-rev3

- Add Echo-compatible Companion Display discovery and direct HTTP notification
  delivery, restoring Awareness Core display alerts on S3 Box.
- Reuse the existing alert cards, JPEG snapshot decoding and Face ID text.
  Bound request/image sizes, put service task stacks in PSRAM, retain voice and
  timer screen priority, and preserve the older controller polling feed.
- Report notification readiness, delivery/image counters and discovery replies.
  Add notification validation, TTL, discovery and LAN-address host regressions.
- Increase only S3 Box's socket limit to keep direct alerts, Sendspin and OTA
  available together; report HTTP counters and network socket usage.
- Verify Awareness discovery/image delivery and normal voice on the connected
  S3 Box, plus BLE scanning, text fallback, invalid/oversized requests and an
  OTA download/reboot with the receiver enabled. All 44 host scripts pass.

## S3 Box 0.8.5-rev2

- Read the BOX-3 hardware microphone mute signal. Reinitialize its ES7210 after unmute, discard settling frames, and permit boot while the microphone ADC is powered off.
- Recover from persistent all-zero microphone frames or read stalls with bounded retries. Hardware mute prevents recovery and new voice/broadcast sessions; existing software mute remains independent.
- Report microphone power/readiness and recovery counters. Retain the rev1 Home touch hold-to-broadcast controls.
- Verify physical mute/unmute recovery, wake and Home broadcast on the connected BOX-3; telemetry reported one successful recovery and zero failures. Host tests cover boot while muted and failure/retry paths.

## S3 Box 0.8.5-rev1

- Hold the front red Home touch circle for about 0.6 seconds to record an
  intercom broadcast; release it to send through Tater or the Home Assistant
  bridge. Ordinary screen touches do not start a broadcast.
- Read GT911 and TT21100 Home reports on the existing I2C bus and button task.
  Ignore a key held during startup and cancel recording after a touch read
  failure until the key is released.
- Add touch-reader and button-gesture host regressions. Verify a real broadcast
  on S3 Box hardware.
- Publish only the S3 Box revision. Preserve the other four boards' 0.8.5
  versions, artifact URLs, and hashes in the combined update manifest.

## 0.8.5

- Recover 4 KiB of internal RAM on USB Ethernet boots by placing the USB host
  event-task stack in PSRAM while retaining separate DMA transfer buffers.
- Safely clean up failed SPI DMA buffer setup without copying unreceived data
  or freeing borrowed buffers. Pad Satellite1's SPI scratch buffers for the SDK's
  word-rounded copies while preserving existing wire lengths.
- Honor downloaded wake sounds on ReSpeaker and original Atom Echo instead of
  allowing the reduced built-in sound catalog to replace `custom_url` selections.
- Limit S3 crash snapshots to the crashed task and seven peers for the 64 KiB
  partition, and store the full ELF hash for reliable firmware matching.
- Add SPI DMA failure/alignment and board-profile wake-sound regression coverage.
  Link the README to the Tater Wake Words library, and document S3 Box's setup
  reset options and the side USB-C port required for PoE Ethernet.

## 0.8.4

- Write remote wake-model and sound caches in bounded chunks so SPIFFS can
  reclaim deleted pages while replacing large files instead of needing a format.
- Reload the selected remote wake sound after model-cache recovery formats the
  shared cache; the next wake should not lose its acknowledgement sound.
- Add cache-write, partial-write and sound-recovery regressions. Validate remote
  wake models, remote sounds and actual trainer captures with BLE enabled on
  Voice PE and Satellite1. Includes the Bluetooth startup fixes from 0.8.3.

## 0.8.3

- Fix Bluetooth startup watchdog resets on Voice PE and Satellite1 by preparing
  controller memory before USB, Wi-Fi and Sendspin, while keeping the radio and
  host disabled until scanning or a proxy operation is requested.
- Reserve internal stacks for both Bluetooth workers so late startup and bond
  storage do not depend on fragmented RAM or flash operations from PSRAM stacks.
  Move LED/network-monitor stacks and ordinary allocations to PSRAM, retain
  audio receive buffers, and trim the Wi-Fi TX reserve. Reject unsafe startup
  without retries.
- Fix continuous scanning and advertisement forwarding without a manual
  discovery session. Preserve voice pauses, discovery expiry and opt-in defaults.
- Add scanner lifecycle, memory failure and advertisement host regressions.
- Report S3 boot heap checkpoints and the complete running firmware ELF hash
  so interrupted updates can be distinguished from successfully installed images.

## 0.8.2

- Restore opt-in continuous Bluetooth advertisement scanning, off by default,
  with voice-activity pauses and preserved manual discovery/GATT connections.
- Add capability-gated controller settings and disconnect cleanup. Room presence
  and movement tracking remain removed. Atom Echo retains its reduced no-BLE profile.
- Document original Atom Echo OTA and board-specific ESP32/4 MB USB recovery.
  Rebuild all five board images with the existing wake models and XMOS payloads.

## 0.8.1

- Publish the complete five-board 0.8.0 firmware update as 0.8.1 after correcting the Linux host regression checks; the refreshed Hey Tater models and all runtime changes below are included.
- Fix misleading indentation in the flash-store test fixture while retaining strict GCC warnings.
- Honor `IDF_PATH` in the Atom and shared wake-audio/recording test harnesses so release checks use the SDK installed by CI.

## 0.8.0

- **Native firmware 0.8.0** rebuilds Voice PE, Satellite1, ReSpeaker XVF3800, ESP32-S3-BOX-3 and the experimental original M5Stack Atom Echo. Voice PE and Satellite1 now use plain 0.8.0 board versions, without revision suffixes.
- Replace embedded Hey Tater and its matching boundary model with the new child/teen/adult training result. Set the built-in wake defaults to threshold 0.97/window 5, close-miss threshold 0.80 and boundary threshold 0.64.
- Add negotiated version 3 wake-audio streaming: send STT verification audio first from the original recording, then optional wake/close-miss training audio while idle. Bound transfers, cancel stale connections, and preserve legacy controller fallback.
- Add original Atom Echo support with its own ESP32/4 MB partition layout, hardware audio and LED/button controls, wake/push-to-talk activation, HTTPS model downloads, checksum-checked flash model storage and embedded fallback.
- Fit Atom wake and boundary inference into a shared workspace, use segmented audio history and queues, preserve command preroll/ordered boundary markers, and release inference/audio buffers around playback. Sendspin remains unavailable on this memory-constrained target.
- Extend board-aware USB flashing, release packaging, flash-size checks and host regressions for Atom and the shared wake-audio path.
- Retain the current XMOS payloads and direction-tracking improvements for Voice PE (1.3.4) and Satellite1 (1.2.0-dev.13), plus existing USB Ethernet support on the standard S3 images.
