<div align="center">
  <a href="https://taterassistant.com">
    <img src="images/tater-native-firmware-logo.png" alt="Tater Native Firmware" width="460"/>
  </a>
</div>
<p align="center">
  <a href="https://taterassistant.com">
    <img alt="Visit Tater Assistant" src="https://img.shields.io/badge/Tater%20Assistant-Visit%20Website-F28C28?style=for-the-badge&logo=googlechrome&logoColor=white" />
  </a>
  <a href="https://taterwakewords.com/">
    <img alt="Tater Wake Words: browse or request a wake word" src="https://img.shields.io/badge/Tater%20Wake%20Words-Browse%20and%20Request-F28C28?style=for-the-badge&amp;logo=googlechrome&amp;logoColor=white" />
  </a>
</p>
<p align="center">
  <a href="https://taterassistant.com/usb-flasher/index.html">
    <img alt="Open the Tater USB Firmware Flasher" height="42" src="https://img.shields.io/badge/USB%20Firmware%20Flasher-Flash%20Your%20Satellite-F28C28?style=for-the-badge&logo=espressif&logoColor=white" />
  </a>
</p>

# Tater Native Satellite Firmware

Native firmware for voice satellites managed through Tater or the Home Assistant bridge.

The goal is to make satellites behave like dedicated Tater appliances instead
of configurable ESPHome nodes:

- no YAML
- no firmware editing by the user
- setup and settings managed from Tater or the Home Assistant bridge
- official release images for supported hardware
- the connected controller handles the intelligence; firmware handles the hardware

Wake-word models now live in the
[Tater Wake Words](https://github.com/TaterTotterson/Tater-Wake-Words) repo.
Use that repo to browse shared microWakeWord packages or request/build new
custom wake words for Tater Native satellites.

## Home Assistant

Home Assistant users can connect this same native firmware directly to Home
Assistant with the
[Tater Satellite integration](https://github.com/TaterTotterson/Tater-Home-Assistant-Satellites).
The integration provides satellite pairing, voice settings, wake-word changes,
trainer linking, firmware/OTA updates, and Home Assistant Assist pipeline
support without requiring a separate firmware build.

For the complete Tater Assistant experience, connect the satellites to
[Tater](https://github.com/TaterTotterson/Tater) instead.

## Features

### Supported Hardware

- Voice PE: `voicepe`
- Satellite1 / Sat1, including Public Batch #1 Beta.1/rev4.1 and later:
  `sat1` build environment, `satellite1` release key
- ReSpeaker XVF3800: `respeaker_xvf3800`
- ESP32-S3-BOX-3 Display: `s3_box`
- Original M5Stack Atom Echo (ESP32-PICO-D4): experimental `atom_echo`

The four standard targets are ESP32-S3 native firmware images that connect directly to Tater
over the native satellite WebSocket protocol. ReSpeaker XVF3800 uses an 8MB
flash layout; Voice PE, Sat1, and S3 Box use the 16MB layout. Sat1 uses one
firmware target across all public hardware revisions, with guarded USB-PD
negotiation and a safe 5V amplifier fallback.

The original **Atom Echo** uses a separate ESP32 image with 4 MB flash and no
PSRAM. Its reduced profile includes local **Hey Tater**, remote wake bundles,
automatic use of a matching bundled boundary model, push-to-talk, voice replies, a single status LED, pairing,
settings, trainer wake/close-miss collection, STT wake verification, basic timers,
and two 1792 KiB OTA slots. WAV and MP3 playback use
small buffers. Sendspin, FLAC, layered audio scenes, Bluetooth proxy, USB
Ethernet and downloaded wake sounds are excluded.
Remote models stream into a flash cache rather than occupying heap memory.
The microphone pauses during playback because its PDM clock shares GPIO33
with the speaker. Playback-time wake detection and barge-in are unavailable.

Build with `platformio run -e atom_echo`. This target is for the original Atom
Echo, **not Atom EchoS3R**. See [Atom Echo bring-up and controls](main/boards/atom_echo/README.md).

### Shared wake recordings

Voice PE, Satellite1, ReSpeaker XVF3800 and S3 Box advertise wake-audio
transport version 2. With an updated Tater or Home Assistant bridge controller,
one immutable recording serves both STT verification and trainer collection.
The configured verification window (500–2000 ms) is sent first over the existing
WebSocket. Remaining trainer audio retains the full recording, up to three
seconds, and waits for two seconds of continuous idle before transfer.

Each chunk is a separate bounded WebSocket message so live microphone audio
can take priority between chunks. Voice turns, playback, Sendspin, alarms, OTA
and model downloads pause optional training. An unfinished recording expires
after 60 seconds. There are two transfer slots so a pending trainer recording
cannot prevent a new STT check; only one trainer capture is in flight.
No separate trainer HTTP client or upload task is needed on the device.

The larger boards retain their audio buffers, model workspaces, capture lengths
and audio features. Old controllers automatically use the original direct
trainer-upload and verification paths. Atom Echo retains its version 1 transport
and bounded 1.5-second clips. STT always runs in the controller, with its existing
Observe, Enforce and fail-open timeout behavior.

### USB Ethernet and PoE

Native firmware **0.8.1** ships the new child/teen/adult Hey Tater model and
matching boundary model across all native boards. Voice PE and Satellite1 no
longer use revision suffixes. Voice PE retains XMOS **1.3.4**; Satellite1 retains
XMOS **1.2.0-dev.13**. The release also includes the experimental original Atom
Echo target and prioritized wake-audio streaming. See [release highlights](RELEASE_HIGHLIGHTS.md)
for all changes and device limits.

Native firmware **0.7.0** includes USB Ethernet in all four standard images:
**SAT1**, **Voice PE**, **ReSpeaker XVF3800**, and **ESP32-S3-BOX-3**.

The tested powered adapter is the
[UCTRONICS B0B9ZLVGJ4 (U6113)](https://www.amazon.com/dp/B0B9ZLVGJ4),
the same adapter used with Tater Echo Firmware.

Use a **data-capable Micro-USB female → USB-C male converter** between this
adapter and the board's ESP32 USB port (not SAT1's XMOS USB port). Connect the
adapter to a compatible PoE switch/injector, then cold boot the board through
it. The adapter supplies 5 V power and USB Ethernet data. Saved Wi-Fi remains
available as fallback; Ethernet takes priority after DHCP succeeds.

Other powered adapters **may** work if they expose the same USB `0bda:8152`
identity and RTL8152 CDC-ECM configuration 2, but have not been tested. Other USB
chipsets and power-only PoE splitters are not supported by this firmware.
More wattage or a USB-C plug alone does not establish compatibility. Use a
supply suitable for the board and speaker volume; this 5 V setup does not
provide SAT1's higher-voltage amplifier modes.

Tater **3.0.8** displays the current network and wake readiness on each satellite's
normal refresh. USB serial is preserved when booting directly on a computer;
Ethernet requires a new boot through the adapter. Read the
[setup, recovery, compatibility, and test details](docs/usb-ethernet.md).

### Provisioning And Pairing

- First boot setup AP: `Tater-Setup-XXXX`
- Local setup page at `http://192.168.4.1`
- Captive DNS for phone/computer auto-popup where supported
- Wi-Fi SSID/password setup
- Tater server URL setup
- Add Satellite pairing code setup
- Device name and room setup
- Live name and room changes from Tater, the HA bridge, or HA's device editor
  through the updated bridge. Changes persist together in NVS without resetting
  Wi-Fi, pairing, or the hardware-derived device ID.
- Persistent device credential saved after pairing
- Unpaired native satellites rejected by Tater by default
- Saved Wi-Fi credentials are preserved through temporary outages
- Wi-Fi reconnects indefinitely with capped exponential backoff and jitter
- Setup mode can also be triggered from Tater
- Physical setup reset gesture on boards with a center/action button: 5 quick
  clicks, then hold the sixth press for 5 seconds

### Voice And Audio

**Speak without pausing:** a matching wake-boundary model helps preserve the
start of commands spoken immediately after the wake word, such as
“Hey Tater, turn on the lights.”

**On-device wake verification:** SAT1, Voice PE, ReSpeaker XVF3800, and S3 Box
include the tested Hey Tater detector, boundary, and verifier. A matching verifier
in a custom wake bundle is used when the bundle server serves its profile. The
satellite checks the phrase after microWakeWord triggers. The boundary still
handles the start of the command.

The shared acoustic model is downloaded on first use and cached when storage
allows. Wake detection continues while the verifier is unavailable. Devices with the SAT1 or Voice PE test partition can reuse its model.
The four boards keep their existing OTA layouts. Check `wake_engine.room_verifier`
for the verifier's readiness and score. When local verification is active, the
offloaded STT wake check in Tater or Home Assistant is optional. Atom Echo
continues to support microWakeWord and the wake boundary.

Supported [Linux satellites](https://github.com/TaterTotterson/Tater-Linux-Satellite),
[Echo satellites](https://github.com/TaterTotterson/Tater-Echo-Firmware),
and [SAT1 RPi satellites](https://github.com/TaterTotterson/Tater-SAT1-RPi)
offer dual mode with MWW + OWW or MWW + NWW. Both detectors must agree on
the same wake phrase.

- Local embedded `hey_tater` microWakeWord model
- Embedded alarm-only `stop` model that is active only while a timer rings
- Custom microWakeWord `.json` and `.tflite` URL support with persistent cache
- Wake sensitivity and environment settings adjust detection. A matching
  verifier profile supplies the base threshold and sliding window.
- Optional low-latency Tater STT wake verification in observe or enforce mode,
  with fail-open handling if verification is unavailable or times out
- Wake verification uses an allocation-free timeout deadline, so limited
  internal RAM cannot bypass enforcement by preventing a timeout task from starting
- A `tv_nearby` profile that uses a more permissive first-stage candidate and
  automatically verifies it before opening a voice session
- Optional good-wake and close-miss raw PCM upload hooks for the trainer
- Continued-chat mic reopen
- On Voice PE, Satellite1, and ReSpeaker XVF3800, wake-word listening remains
  active during uninterrupted music through their hardware-AEC microphone
  paths. Replies and announcements are monitored only when barge-in is enabled,
  preventing the satellite's own speech from waking it
- On S3 Box, playback-time wake remains opt-in through barge-in until its
  firmware AEC path is ready for production use
- Firmware-side adaptive AEC with live strength and delay settings
- Server-driven playback from Tater or the Home Assistant bridge
- WAV streaming playback
- MP3 streaming decode/playback
- FLAC streaming decode/playback
- Compressed-stream jitter buffering for MP3/FLAC
- Versioned audio scenes with a foreground stream, optional looping background,
  configurable source volumes, duck level, attack/release, and fade-out
- Sendspin player support for synchronized music, stereo groups, and multi-room
  announcements from Tater, Home Assistant, and Music Assistant
- Native Tater TTS and tool audio preempt Sendspin cleanly, then return the
  speaker to Sendspin when the native clip finishes
- Embedded on-device wake sounds
- ReSpeaker XVF3800 keeps the standard wake cue in its constrained 8 MB image;
  omitted catalog choices fall back to that cue
- Custom wake-sound WAV URL support with persistent cache
- Server-driven `play.tone` support for diagnostics
- Per-device volume setting
- Two-way hardware volume synchronization for Satellite1 buttons and the Voice
  PE encoder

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
and is advertised as audio scene capability version 1. The foreground is
required; the background is optional and may loop:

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

### Sendspin Playback

Each satellite advertises a Sendspin v1 player at `_sendspin._tcp` on port
`8928`, with PCM at 48 kHz, 16-bit stereo. Sendspin owns synchronized
music, stereo routing, playback timing, buffering, and played-frame feedback;
the retired Tater `media.session.*` and `audio.clock.sync` protocol is no longer
advertised or linked into the firmware.

The player has persistent `stereo`, `left`, `right`, and `mono` output-channel
modes. Tater assigns `left` and `right` when a satellite belongs to a saved
stereo pair and restores `stereo` when it leaves the pair. Channel selection is
performed after Sendspin decoding and before the shared output-volume stage, so
both members receive the same synchronized stereo timeline and render only
their assigned side.

Every native target retains its measured fixed hardware-pipeline compensation.
The optional per-player adjustable-delay command is not advertised while its
controller behavior is stabilized; this prevents the playback regression
without changing the timing defaults for same-model groups.

Voice replies targeted to one satellite, interactive TTS, wake cues, timers,
and diagnostic tones remain native. Starting one of those clips asks the
active Sendspin source to release the speaker, plays the native audio, and
makes the satellite available to Sendspin again afterward. A reply targeted to
a saved stereo pair, or a Tater Music+TTS announcement that must play on both
members, is rendered as one stream and sent through Sendspin so both satellites
follow the same timeline.

### LEDs, Buttons, And Device UI

- Tater-driven LED state machine
- Default orange-red system animations
- Setup mode animation stays white
- Listening, thinking, tool-call, replying, speaking, timer, OTA, provisioning,
  Wi-Fi, connecting, disconnected, and error states
- Per-device LED color, true 0-100% brightness, and animation settings
- Stable, low-glow disconnected state without random idle LED flashes
- Directional listening animation from XMOS DoA where available, with adaptive
  speech/noise gating, confidence filtering, a brief direction hold, and a
  neutral listening state when no active talker is detected
- Sound-reactive voice-ring replies aim toward the direction observed most
  often during the preceding listening turn
- Tool-call visual hold until the final response
- Display targets render Tater state, clock/date, assistant name, volume/mute,
  and Tater-provided status/stat cards instead of LED-ring animations
- Short press stops playback or timer ringing
- Hold starts push-to-talk/intercom behavior handled by Tater
- Physical setup reset click progress, countdown, and success feedback

### Timers And Intercom Hooks

- Up to eight concurrent, optionally named timers owned entirely by the
  satellite
- Volatile monotonic countdowns that continue through Tater and Wi-Fi
  disconnects and intentionally clear when the satellite reboots
- Original embedded zen chime with a quiet speech-detection gap
- Local `stop` wake word while ringing, without an STT or network round trip
- Saying `stop` or pressing the device button dismisses every timer currently
  ringing while later timers continue counting
- Live start, list, cancel, and snooze commands; Tater does not persist or
  restore satellite timer state
- Timer LEDs only while ringing, with a 15-minute automatic alarm cutoff
- Native intercom/push-to-talk hooks through the same satellite transport
- Broadcast/intercom routing is handled by Tater so room targeting can happen on
  the server side
- On-demand BLE discovery and an Echo-compatible GATT proxy on all four board
  families, including Voice PE. By default the radio and host start only for an explicit
  device scan or a device operation; discovery times out and pauses during listening,
  thinking, and playback. One active connection, such as Meshtastic, keeps the
  radio enabled until disconnected. Saved bonds remain in NVS and do not start
  scanning. The proxy supports services, reads, writes, notifications, and secure
  six-digit PIN pairing. Bluetooth and Wi-Fi share airtime; enabling Bluetooth
  does not disconnect Wi-Fi. Broadcast-only sensors need opt-in continuous scanning.
  Discovery trees and request buffers use PSRAM, while the Bluetooth host and
  proxy retain reserved internal stacks for flash/NVS operations. Controller memory
  is allocated before USB, Wi-Fi and Sendspin, with the radio disabled, so a late
  BLE request cannot exhaust the controller's required internal DMA memory.
  Ordinary heap allocations prefer PSRAM. Failed radio startup leaves voice
  service available.

Continuous Bluetooth scanning is **off by default**. In Tater's global satellite
settings or the Home Assistant bridge's Voice Defaults, enable **Continuous
Bluetooth scanning** to receive ongoing BLE sensor broadcasts. Each capable
satellite can choose **Use global setting**, **On**, or **Off**. Scanning pauses
during voice activity. Turning it off preserves active GATT connections and
manual discovery. This does not restore Tater room presence or movement tracking;
HA integrations can consume the forwarded advertisements independently.

### Board-Specific Hardware

Voice PE:

- 12 LED ring
- AIC3204 speaker path
- XMOS DoA telemetry
- XMOS firmware auto-update to `1.3.2` when the installed version differs
- Editable XMOS source included under `main/boards/voice_pe/xmos/source/`

Satellite1 / Sat1:

- 24 LED ring
- 48 kHz microphone capture downsampled into the 16 kHz wake/STT path
- Shared-duplex I2S speaker playback
- PCM5122/TAS2780 speaker path setup using the default 5 V USB-C supply and
  fixed TAS2780 power mode 0
- Four-microphone XMOS DoA estimation with noise calibration, confidence
  filtering, continuous talker tracking, playback omni fallback,
  fractional-delay beamforming,
  per-microphone gain calibration, unhealthy-microphone fallback, and expanded
  firmware/diagnostic reporting
- XMOS firmware auto-update to `1.1.1` when the installed version differs
- Lab-only four-channel raw USB microphone capture image for independent mic
  measurement; this diagnostic image is not embedded in normal Sat1 firmware
- Automatic 3.5 mm jack detection plus live Internal, AUX, or Both output
  selection in Tater or the HA bridge; AUX is line-level and expects powered
  speakers or an external amplifier

ReSpeaker XVF3800:

- 12 LED ring driven through the XVF3800 I2C control interface
- 48 kHz stereo I2S slave capture from the XVF3800, downsampled into the 16 kHz
  wake/STT path
- Shared-duplex I2S playback back into the XVF3800 speaker/line-out path
- XVF3800 DoA and speech-detector telemetry for stable directional listening
  LEDs that ignore silent/noise-only direction updates
- XVF3800 firmware auto-update to the included `1.0.7` I2S host firmware when
  the installed version differs
- Mute state bridged through the XVF3800 control interface
- 8MB flash layout with two OTA app slots

ESP32-S3-BOX-3 Display:

- 320x240 LCD with Tater-themed display UI
- Tater assistant name, online state, voice state, clock, date, volume, mute,
  and configured display stats
- Per-device PWM screen brightness plus optional local-time night dimming with
  separate start, restore, and night-brightness settings
- Display feed polling from Tater with room/profile targeting
- 48 kHz stereo I2S microphone capture downsampled into the 16 kHz wake/STT path
- Shared-duplex I2S speaker playback
- Display-backed setup reset, volume, mute, timer, OTA, provisioning, and voice
  state feedback
- 16MB flash layout with two OTA app slots

### Current Limits

- M4A/AAC and OGG/Vorbis are intentionally not included until there is a real
  need for them.
- A Sat1 boot that must install or recover XMOS `1.1.1` can take about 20
  seconds before the satellite connects. Later boots verify the version and
  skip reflashing.
- S3 Box display feed depends on Tater being reachable; the display falls back
  to local state/clock placeholders when server-fed stats are unavailable.

## How To Set Up

### Option 1: OTA From Tater

Use this when a satellite is already paired and connected.

1. Open Tater.
2. Go to Satellites.
3. Open the target satellite.
4. Choose the firmware update action.
5. Tater downloads the native OTA image from the firmware release manifest and
   sends an `ota.url` command to the satellite.
6. The satellite enters the OTA LED state, downloads the image, flashes it, and
   reboots.

Tater reads the official release index from:

```text
https://github.com/TaterTotterson/Tater-Native-Firmware/releases/latest/download/latest.json
```

### Option 2: Flash Over USB From Tater

Use this for first flash, recovery, or a satellite that cannot reach OTA.

1. Plug the satellite into USB.
2. Open Tater.
3. Go to the firmware/USB flashing UI.
4. Pick the supported native firmware target.
5. Flash the factory image.
6. After reboot, provision the device from the setup AP.

The factory image erases and writes the full flash layout. OTA images are only
for already-running native firmware.

### Option 3: Flash Over USB From The Command Line

The repo includes a browser-free USB flashing script. It reads the native
firmware manifest, verifies SHA-256, erases flash by default, writes the factory
image, and reboots the board.

Voice PE:

```sh
./scripts/flash_native_satellite_usb.py /dev/cu.usbmodem4101 --board voicepe
```

Satellite1 / Sat1:

```sh
./scripts/flash_native_satellite_usb.py /dev/cu.usbmodem4101 --board sat1
```

ReSpeaker XVF3800:

```sh
./scripts/flash_native_satellite_usb.py /dev/cu.usbmodem4101 --board respeaker_xvf3800
```

ESP32-S3-BOX-3 Display:

```sh
./scripts/flash_native_satellite_usb.py /dev/cu.usbmodem4101 --board s3_box
```

Factory images rewrite the full boot/partition/app layout and the device will
need provisioning afterward. For local development on an already-provisioned
device, flash the app image instead:

```sh
./scripts/flash_native_satellite_usb.py /dev/cu.usbmodem4101 --app-image .pio/build/sat1/firmware.bin
```

`--app-image` writes the app slots only and leaves Wi-Fi/pairing setup data in
place. `--no-erase` does not protect setup data when writing a factory image at
`0x0`.

### First Boot Provisioning

If no Wi-Fi credentials are saved, the satellite starts setup mode.

1. Connect your phone or computer to the setup Wi-Fi network:

```text
Tater-Setup-XXXX
```

2. The captive portal should open automatically. If it does not, open:

```text
http://192.168.4.1
```

3. In Tater, open **Voice & devices → Satellites → Add Satellite**. In Home
   Assistant, open **Tater Satellites → Add satellite** in the bridge instead.
4. Enter the pairing code from your chosen controller into the setup page.
5. Fill in:

- Wi-Fi SSID
- Wi-Fi password
- Server URL shown by Tater or the HA bridge; for Tater, for example `http://192.168.1.20:8501`
- pairing code
- device name
- room

The server field also accepts a bare hostname/IP address, `ws://` or `wss://`,
and the full `/api/tater/satellite/v1/ws` endpoint. The firmware normalizes
these forms automatically.

6. Save. The satellite reboots, joins Wi-Fi, pairs with Tater, and appears in
   the Satellites page.

When pairing succeeds, Tater returns a permanent device credential during
`hello.ack`. The firmware saves that credential and uses it for future
WebSocket connections.

### Setup Reset From The Device

Use this if the saved Wi-Fi/server settings are wrong on a board with a
center/action button.

1. Click the center/action button 5 times quickly.
2. On the sixth press, hold for 5 seconds.
3. The LED ring shows a countdown.
4. The satellite plays the embedded `short-definite-fart` wake sound.
5. Saved provisioning is cleared and the device reboots into setup mode.

Do not hold the center button while plugging in or resetting the board. On these
ESP32-S3 boards, GPIO0 is also a bootloader strap pin.

For ReSpeaker XVF3800, the mute switch can also trigger setup reset: toggle it
8 times within the reset window, then leave mute on for 5 seconds. Tater setup
reset and USB recovery remain available.

S3 Box does not currently implement the physical setup-reset gesture. Use
Tater's setup-mode command while connected, or USB recovery when disconnected.

On S3 Box, hold the red Home touch circle on the front for about 0.6 seconds
to start recording an intercom broadcast. Release it to send through Tater or
the Home Assistant bridge. Ordinary screen touches do not start a broadcast.

### S3 Box Awareness Alerts

S3 Box **0.8.5-rev3** receives Awareness Core's **Displays** alerts through the
same Companion Display discovery and direct notification protocol as the Echos.
Alerts show titles, text, JPEG snapshots and Face ID details in the existing
cards. Voice and timer screens keep their priority. See the
[notification receiver documentation](docs/s3_box_notifications.md) for limits
and diagnostics.

### Bench Testing Unpaired Devices

Unpaired native satellites are rejected by default. For bench testing only, set:

```sh
TATER_NATIVE_SATELLITE_ALLOW_UNPAIRED=1
```

Do not use that setting for normal installs.

## Advanced Build Info

### Repository Layout

```text
main/
  app_main.c                  Shared app startup
  tater_protocol.c            Native WebSocket protocol
  playback.c                  WAV/MP3/FLAC playback and tones
  sendspin_player.cpp         Sendspin discovery, timing, decode, and I2S bridge
  wake_engine.cc              microWakeWord integration
  native_settings.c           Live settings from Tater or the HA bridge
  audio_aec.c                 Firmware-side adaptive AEC
  provisioning.c              Setup AP, captive DNS, setup web UI
  boards/
    voice_pe/                 Voice PE board implementation
    sat1/                     Satellite1 board implementation
    respeaker_xvf3800/        ReSpeaker XVF3800 board implementation
    s3_box/                   ESP32-S3-BOX-3 display board implementation
scripts/
  build_native_firmware_manifest.py
  flash_native_satellite_usb.py
  render_release_notes.py
```

Board folders hold only physical hardware differences. Shared behavior such as
Wi-Fi, provisioning, WebSocket protocol, OTA, settings, wake assets, wake engine,
playback, AEC, timers, and logs stays in the shared root.

### Build With PlatformIO

Build the default target:

```sh
cd /Users/ahphooey/Scripts/Tater-Native-Firmware
platformio run
```

Build all supported targets:

```sh
platformio run -e voicepe -e sat1 -e respeaker_xvf3800 -e s3_box
```

Build outputs:

```text
.pio/build/voicepe/firmware.bin
.pio/build/voicepe/firmware.factory.bin
.pio/build/sat1/firmware.bin
.pio/build/sat1/firmware.factory.bin
.pio/build/respeaker_xvf3800/firmware.bin
.pio/build/respeaker_xvf3800/firmware.factory.bin
.pio/build/s3_box/firmware.bin
.pio/build/s3_box/firmware.factory.bin
```

Flash from source with PlatformIO:

```sh
platformio run -e voicepe -t upload --upload-port /dev/cu.usbmodem4101
platformio device monitor --port /dev/cu.usbmodem4101 --baud 115200
```

For Sat1, ReSpeaker XVF3800, or S3 Box, use `-e sat1`,
`-e respeaker_xvf3800`, or `-e s3_box`.

### Package Local Release Assets

After a successful build:

```sh
./scripts/build_native_firmware_manifest.py --board all --skip-build
```

Use `--board voicepe`, `--board satellite1`, `--board respeaker_xvf3800`, or
`--board s3_box` to package a single board.

For a public single-board release, use a `native-satellite1-*` tag for Satellite1,
`native-voicepe-*` for Voice PE, `native-atom-echo-*` for Atom Echo, or
`native-s3-box-*` for S3 Box. The release workflow builds only the matching
target and carries forward the other boards' published versions, URLs and
checksums into the combined manifest. Other `native-*` tags
build all boards. A tag push publishes the GitHub release and updates `latest`.
The normal `sat1` target includes XMOS 1.2.0-dev.13; capture/bench
instrumentation is excluded.

To prepare the same scoped assets locally, download the currently published
`latest.json` and the manifest it references, then run:

```sh
./scripts/build_native_firmware_manifest.py \
  --board voicepe --skip-build \
  --release-repo TaterTotterson/Tater-Native-Firmware \
  --release-tag native-voicepe-0.8.1 \
  --previous-latest /path/to/published/latest.json \
  --previous-manifest /path/to/published/native-satellite1-0.7.0-r4-manifest.json
```

Public single-board packaging requires both previous files so an update cannot
silently remove unaffected boards from the shared OTA/USB-flasher manifest.

This writes local release-style assets under `release_assets/<version>/`:

- `latest.json`
- `native-x.y.z-manifest.json`
- `native-<board>-x.y.z-<board>-ota.bin`
- `native-<board>-x.y.z-<board>-factory.bin`

Tater OTA uses the GitHub Release `ota` artifacts. USB recovery and first flash
use the GitHub Release `factory` artifacts, or a local factory image passed
directly to the USB flash script.

### Voice PE XMOS Firmware

The embedded Voice PE XMOS update image lives at:

```text
main/boards/voice_pe/xmos/ffva_v1.3.4-vod_upgrade.bin
```

The editable source used to build that image is included at:

```text
main/boards/voice_pe/xmos/source/
```

Read `main/boards/voice_pe/xmos/README.md` before rebuilding or bumping the
XMOS firmware version.

### Add A New Satellite Board

1. Create `main/boards/<board>/`.
2. Add a board header with pins, sample rates, IDs, capabilities, and firmware
   version.
3. Add board-specific audio, LED, button, display, codec, or power-management
   implementations behind the shared interfaces.
4. Add a PlatformIO environment.
5. Add the board to `scripts/build_native_firmware_manifest.py`.
6. Add it to the release workflow when it is ready for official builds.
7. Test USB flashing, setup mode, pairing, wake word, mic streaming, playback,
   LEDs, OTA, and reconnect behavior before publishing.

## License and trademarks

The on-device wake verifier uses a compressed int8 adaptation of Michael Hansen
and Rhasspy's U.S. English Kaldi acoustic model. Tater supplies the speaker
adapter and phrase-specific verifier profiles.
[Upstream acoustic model](https://github.com/rhasspy/en-us_kaldi-rhasspy) ·
[Retained Rhasspy MIT license](main/room_verifier/LICENSE-Rhasspy.txt)

This project is licensed under the [GNU Affero General Public License v3.0](LICENSE).

The Tater name and logo are governed by the [Tater Trademark Policy](TRADEMARKS.md).\n

The controller's TWA3 extension also accepts explicit detector-anchored
verification and trainer ranges from Echo/Linux satellites. Native ESP32-S3
boards continue to use TWA2 and Atom Echo uses TWA1; they retain their current
clip lengths and immediate detection snapshots. Tater/bridge updates preserve
all three wire versions and negotiate each device's supported version.
