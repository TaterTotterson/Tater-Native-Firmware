# Tater Native firmware reference

Start with the [setup guide](../README.md) to install and pair a satellite.
This page covers command-line flashing, device behavior, and firmware builds.

[USB flashing](#flash-over-usb-from-the-command-line) ·
[Reset setup](#reset-setup-from-the-device) ·
[Voice and playback](#voice-and-playback) ·
[Board details](#board-details) · [Build and package](#build-and-package)

## Flash over USB from the command line

Run the flasher from the repository root with your board's serial port and
target. The script fetches the official manifest, verifies the image's SHA-256,
and flashes the factory image.

```sh
./scripts/flash_native_satellite_usb.py /dev/cu.usbmodem4101 --board voicepe
```

Replace the port with yours. The other target keys are `sat1` (also
`satellite1`), `respeaker_xvf3800`, `s3_box`, and `atom_echo`. For a local
factory image, pass `--image /path/to/firmware.factory.bin`. See the
[Atom Echo guide](../main/boards/atom_echo/README.md#build-and-flash) for its
4 MB local image and baud-rate example.

A factory image rewrites the full flash layout, including provisioning.
Plan to pair again, even when using `--no-erase`. Use an application-only
image to preserve provisioning on an already-flashed board.

```sh
./scripts/flash_native_satellite_usb.py /dev/cu.usbmodem4101 \
  --app-image .pio/build/sat1/firmware.bin
```

The controllers discover updates from the
[official release index](https://github.com/TaterTotterson/Tater-Native-Firmware/releases/latest/download/latest.json).
The OTA image contains the application. Factory images include the bootloader
and partition layout for USB installation or recovery.

## Reset setup from the device

Use your controller's setup-mode action if the satellite is online. To clear
the saved Wi-Fi and server settings on a disconnected board, use the
appropriate reset path.

| Device | Reset path |
| --- | --- |
| Board with a supported center/action button | Click 5 times, then hold the sixth press for 5 seconds. The LED shows a countdown before the device reboots into setup. |
| ReSpeaker XVF3800 | Toggle the mute switch 8 times within the reset window, then leave mute on for 5 seconds. USB recovery is also available. |
| ESP32-S3-BOX-3 | Use the controller's setup-mode action while connected or recover over USB. |

On ESP32-S3 boards that use GPIO0 for the center button, keep the button
released as you plug in or reset the board. Holding it during boot enters
the bootloader.

The setup page accepts the server URL shown by Tater or the Home Assistant
bridge. A bare hostname or IP address, a `ws://` or `wss://` URL, and the full
`/api/tater/satellite/v1/ws` endpoint are also supported. Once paired, the device
saves a permanent credential and reconnects to its saved Wi-Fi through outages.

For an unpaired bench test, set `TATER_NATIVE_SATELLITE_ALLOW_UNPAIRED=1` on
the controller. Use pairing for normal installs.

## Voice and playback

The four ESP32-S3 boards support WAV, MP3, FLAC, and Sendspin. They also support
custom WAV wake sounds, with local caching, and audio scenes that can mix a
foreground clip with a looping background. ReSpeaker retains the standard
wake cue in its 8 MB image. The original Atom Echo supports WAV and MP3 replies.
See [Atom Echo audio limits](../main/boards/atom_echo/README.md#audio-and-reduced-capabilities).

| Device | Wake during playback |
| --- | --- |
| Voice PE, Satellite1, ReSpeaker XVF3800 | Wake stays active during music via hardware echo cancellation. Enable barge-in to listen for wakes during replies and announcements. |
| ESP32-S3-BOX-3 | Playback-time wake is opt-in through barge-in. |
| Original Atom Echo | The microphone pauses during playback because it shares a clock pin with the speaker. |

Voice PE's volume dial and Satellite1's volume buttons synchronize settings with
the controller. Local timers keep counting when disconnected and clear on reboot.
The ESP32-S3 boards support up to eight named or unnamed timers, and a single
**“stop”** or a button press dismisses all currently ringing timers.

### Sendspin

Sendspin advertises `_sendspin._tcp` on port `8928` and uses 48 kHz, 16-bit
stereo PCM. Output-channel modes are `stereo`, `left`, `right`, and `mono`.
Tater assigns the two sides when creating a stereo pair and restores stereo
when a satellite leaves one.

Local replies, wake cues, timers, and diagnostic tones temporarily take over
the speaker. The satellite then becomes available to Sendspin again. Replies
addressed to a saved stereo pair and Music+TTS announcements use a single
Sendspin stream for synchronized playback. Each ESP32-S3 board uses its measured
fixed playback-pipeline compensation.

### Audio protocol examples

When a physical volume control changes the shared device volume, the satellite
emits a compact event so the server can persist and display the new value:

```json
{
  "type": "settings.changed",
  "payload": {
    "settings": {"volume_percent": 65},
    "source": "device"
  }
}
```

`audio.scene.start` is backward-compatible with the existing `play.url` path
and is advertised as audio scene capability version 1. The foreground is required. The optional background can loop.

```json
{
  "type": "audio.scene.start",
  "payload": {
    "scene_id": "morning-weather",
    "foreground": {
      "url": "https://example.test/weather.mp3",
      "kind": "tts",
      "volume_percent": 100
    },
    "background": {
      "url": "https://example.test/morning.flac",
      "loop": true,
      "volume_percent": 80
    },
    "ducking": {
      "target_percent": 35,
      "attack_ms": 150,
      "release_ms": 350
    },
    "finish": {
      "fade_ms": 500
    }
  }
}
```

The satellite emits `audio.scene.finished` with `scene_id` and `ok`, followed
by the legacy `playback.finished` event. `audio.scene.stop` stops the active
scene.

## Wake audio and Bluetooth

### Shared wake recordings

The four ESP32-S3 boards use wake-audio streaming version 2 (TWA2). With an
updated Tater or Home Assistant bridge, the same recording serves the optional
STT wake check and trainer collection. The 500–2000 ms verification window
goes first over the existing WebSocket. The trainer receives up to three
seconds of audio, after two seconds of continuous idle. Interleaving bounded
chunks gives live audio priority.

Voice turns, playback, Sendspin, alarms, OTA, and model downloads pause optional
training uploads. A pending recording expires after 60 seconds. Two transfer
slots allow a new STT check while a trainer capture is pending. Older controllers
use the original direct trainer upload and verification paths.

Atom Echo uses TWA1 with a 1.5-second verification clip. Echo and Linux
satellites can use TWA3 to send a verification range anchored to the detector
event within a longer recording. The controller negotiates the version each
device supports. STT runs on the controller in observe or enforce mode and
allows the turn through if verification times out or is unavailable.

### Bluetooth peripherals

The four ESP32-S3 boards provide on-demand BLE discovery and a GATT proxy,
including secure PIN pairing, reads, writes, and notifications. Opening the
settings page leaves scanning idle. Discovery times out and pauses during voice
activity. Active GATT connections keep the radio enabled until disconnected.
Saved bonds persist.

Use **Continuous Bluetooth scanning** in Tater's global satellite settings or
the bridge's **Voice Defaults** for broadcast-only sensors. Each capable
satellite can use the global setting or override it. Turning continuous scanning
off keeps manual discovery and active connections available. Voice service stays
available if Bluetooth fails to start.

## Board details

The four standard boards are ESP32-S3 targets. Voice PE, Satellite1, and S3 Box
have a 16 MB flash layout. ReSpeaker has an 8 MB layout with two OTA slots.
See [USB Ethernet and PoE](usb-ethernet.md) for the tested UCTRONICS adapter,
data-capable converter, port selection, and recovery steps.

| Device | Board-specific behavior |
| --- | --- |
| **Voice PE** | 12-LED ring, AIC3204 speaker path, and XMOS direction-of-arrival for directional listening. The embedded XMOS image and editable source are in the [XMOS guide](../main/boards/voice_pe/xmos/README.md). |
| **Satellite1** | 24-LED ring and four-microphone XMOS beamforming. USB-PD negotiation falls back to safe 5 V amplifier operation. Jack detection and controller settings can select Internal, AUX, or Both. AUX is line-level and needs powered speakers or an amplifier. See the [Sat1 board notes](../main/boards/sat1/README.md) and [XMOS guide](../main/boards/sat1/xmos/README.md). |
| **ReSpeaker XVF3800** | 12-LED ring, mute and speech detection from the XVF3800, and 48 kHz stereo capture downsampled into the wake and STT path. Device firmware and connection details are in the [ReSpeaker guide](../main/boards/respeaker_xvf3800/README.md). |
| **ESP32-S3-BOX-3** | 320×240 LCD with voice state, clock, volume, mute, and Tater stats. Supports screen brightness and night dimming. Local state and time remain available if Tater's display feed is unreachable. See the [S3 Box guide](../main/boards/s3_box/README.md). |
| **Original Atom Echo** | 4 MB flash and two 1792 KiB OTA slots. It streams downloaded models into a flash cache and shares a small workspace between the wake and boundary models. See the [Atom Echo guide](../main/boards/atom_echo/README.md). |

The LED and display settings cover brightness and state feedback. Directional
listening and reply effects use calibrated talker direction where supported.
S3 Box uses its display for feedback and has a separate
[Awareness notification guide](s3_box_notifications.md).

## Build and package

### Build with PlatformIO

From the repository root, build the default Voice PE target or select specific
targets. The same environment names are used for local upload.

```sh
platformio run
platformio run -e voicepe -e sat1 -e respeaker_xvf3800 -e s3_box -e atom_echo
platformio run -e voicepe -t upload --upload-port /dev/cu.usbmodem4101
platformio device monitor --port /dev/cu.usbmodem4101 --baud 115200
```

Images are written to `.pio/build/<environment>/firmware.bin` (app) and
`.pio/build/<environment>/firmware.factory.bin` (USB factory).

### Package local release assets

After building the target images, run the manifest packager.

```sh
./scripts/build_native_firmware_manifest.py --board all --skip-build
```

Single-board keys are `voicepe`, `satellite1`, `respeaker_xvf3800`, `s3_box`,
and `atom_echo`. The release workflow recognizes the scoped prefixes
`native-voicepe-*`, `native-satellite1-*`, `native-s3-box-*`, and
`native-atom-echo-*`. Other `native-*` tags build all targets. Scoped releases
carry forward the other boards' published versions, URLs, and checksums.

To reproduce a scoped release locally, download the published `latest.json`
and its referenced manifest, then pass both to the packager.

```sh
./scripts/build_native_firmware_manifest.py \
  --board voicepe --skip-build \
  --release-repo TaterTotterson/Tater-Native-Firmware \
  --release-tag native-voicepe-0.9.0 \
  --previous-latest /path/to/published/latest.json \
  --previous-manifest /path/to/published/manifest.json
```

Outputs under `release_assets/<version>/` include `latest.json`, the release
manifest, and each board's OTA and factory images.

### Source layout and new boards

```text
main/
  app_main.c           Shared startup
  tater_protocol.c     Native WebSocket protocol
  provisioning.c       Setup Wi-Fi and pairing
  native_settings.c    Live device settings
  wake_engine.cc       Wake, boundary, and verifier integration
  playback.c           Reply audio and tones
  sendspin_player.cpp  Synchronized playback
  audio_aec.c          Adaptive echo cancellation
  boards/              Board-specific hardware
scripts/               Build, release, and USB flashing tools
```

Follow the [board implementation guide](../main/boards/README.md) for a new
target. Validate USB flashing, pairing, wake and mic streaming, playback and
controls, OTA, and reconnection before adding it to the release workflow.
