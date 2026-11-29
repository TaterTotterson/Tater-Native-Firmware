# Original M5Stack Atom Echo

Experimental native target for the ESP32-PICO-D4 Atom Echo: 240 MHz, 4 MB
flash, 520 KiB total on-chip SRAM, no PSRAM. The ESP-IDF application has less
usable data RAM than that total. Atom EchoS3R requires a different target.

## Build and flash

```sh
platformio run -e atom_echo
python3 scripts/flash_native_satellite_usb.py /dev/cu.usbserial-YOUR_DEVICE \
  --image .pio/build/atom_echo/firmware.factory.bin --flash-size 4MB --baud 115200
```

The factory image contains the ESP32 bootloader at `0x1000`. OTA slots are
`0x10000` and `0x1d0000`, each `0x1c0000` bytes (1792 KiB). The remaining
flash contains NVS, OTA metadata, the cache, and crash storage. The packager
rejects an oversized Atom application. Never flash an ESP32-S3 image here.

## Controls

The setup page offers **Wake word and push-to-talk**, **Wake word**, and
**Push-to-talk**. Activation mode is also accepted in a native `settings`
payload and persists in NVS:

```json
{"activation_mode":"both"}
```

Activation values are `both` (default), `wake_word`, and `push_to_talk`.
Updated Tater and Home Assistant bridge controllers expose these choices in
the Atom's device settings.
Activation mode changes apply live and survive a reboot. The controllers
adopt setup-page choices on first contact rather than replacing them with
their own defaults; explicit controller choices then persist per device.
In either button-enabled mode, hold the button to start an ordinary assistant
request, speak, then release to send. A press stops an alarm or current
playback first. The existing five-click, then five-second hold setup gesture
is retained. GPIO39 has an external pull-up; its internal pull-up is disabled.

Local **Hey Tater** and its matching boundary model are embedded. Remote
microWakeWord JSON bundles are supported over HTTP or HTTPS, including the
Tater server's wake-package proxy. A bundle's matching boundary model is used
automatically when present. A bundle without one runs wake detection alone;
the embedded boundary model is never attached to an unrelated downloaded wake
model. There is no boundary toggle.

Models stream directly into a 384 KiB flash cache, with a 188 KiB limit per
model. Declared sizes and SHA-256 hashes are checked before activation. Cached
models are checked again on boot. Unsupported or invalid models are rejected;
the embedded wake model remains a fallback. Downloaded models must support
the existing microWakeWord feature and tensor contract and actually fit the
40 KiB inference workspace. A bundle's larger arena hint does not guarantee
that the model fits this device.

Wake and boundary inference share one 40 KiB tensor arena. The boundary
interpreter temporarily replaces the wake interpreter after detection. Its
two-second PCM history uses sixty-four 1000-byte blocks to avoid needing a contiguous
64 KiB allocation. Ownership transfers to the network sender without copying
the history; saved speech drains before live audio, with an ordered boundary
marker. Ten-millisecond microphone reads share twenty-millisecond queue slots.
The live sender catches up at up to twice real time when queued audio remains.
A 12-slot idle queue stays at its original address; a separate 20-slot extension
is available during capture and is freed before playback or wake restoration.
Shrinking requires no new allocation, preserving space for the model arena.
The model workspace and history are freed during ordinary playback. Wake
restores after decoder cleanup, allocating the workspace before the smaller
history blocks. The boundary worker has a reserved stack and status reports
remain small enough for the original ESP32's heap. If no usable endpoint is
found, the firmware sends a detection marker instead.

While the setup AP is active, the microphone and local models run in USB
diagnostic mode. Say “Hey Tater” and inspect the serial log at 115200 baud.
No voice is sent to a controller before pairing. Model loading alone does
not establish acoustic detection quality; test wake phrases, immediate
commands, button sessions, replies, and reconnects on the physical device.

## Wake collection and verification

Updated Tater and Home Assistant bridge controllers support the same wake
capture, close-miss capture, and STT verification settings as the larger
satellites. The Atom streams at most 1.5 seconds of PCM from its existing
history in small WebSocket chunks. It does not allocate a second audio clip
or open a separate trainer connection. Before handing history to the voice
sender, it waits for the clip transfer to finish, including bundles without a
boundary model. The controller relays captures to the
configured trainer and runs its existing STT wake check independently, in
parallel with boundary estimation. One clip can serve both purposes.

The controller must negotiate `wake_audio_streaming_version: 1` before these
features activate. Older controllers leave them disabled. This target always
uses a 1500 ms verification window to preserve more phrase context. Close misses use a 300 ms confirmation
delay to retain the phrase in the smaller history. Close misses have a ten-second
cooldown; captures allow one upload in flight. An expired history window or failed transfer
is discarded; verification preserves the existing fail-open timeout behavior.
Observe mode records STT results, while enforce mode gates assistant activation.
PCM frames are paced and socket writes allow a brief controller stall. A failed
transfer is counted and a broken WebSocket reconnects normally.

## Validation

Host regressions cover activation persistence, remote model updates, flash
cache bounds and integrity failures, segmented history, ordered PCM/boundary
delivery, cancellation, and model ownership during playback. Physical testing
on 2026-11-27 verified GitHub HTTPS and Tater-proxied V9 bundles, a LAN bundle
without a boundary model, bad-checksum rejection with embedded fallback, and
loading the matched model pair from flash after reboot. Each V9 model is
137,984 bytes and uses 39,020 bytes of the shared 40 KiB inference workspace.
With collection and verification disabled, the no-boundary bundle disabled
boundary inference and released its audio history.
Two complete wake/MP3-reply/listening cycles passed without boundary.
Boundary estimates reported no failures, and models restored from cache after
each completed boundary turn.
A follow-up congestion fix packed microphone reads into full queue slots,
added bounded catch-up pacing, and preserved the idle queue's allocation.
Six full boundary/wake/MP3-reply/listening turns then passed with zero dropped
audio chunks and queue peaks of 6–9 slots.
Wake-only sessions also returned to listening without allocation errors or a
model re-download, followed by a complete voice reply.
Idle internal heap was about
10–14 KiB with boundary history and 74 KiB without it. The Atom and Voice PE
builds, 35 host suites, and 11 release-packaging tests passed. A no-boundary
bundle also completed a trainer upload and MP3 reply after adding the bounded
wait before history ownership transfers. Streamed wake
and close-miss captures on the final image reached the real trainer as 24,000-sample PCM clips
with device identity and probability metadata. Subsequent reply turns restored
the shared model arena and audio history without allocation failures. The first
turn during controller startup dropped three audio chunks; the next two complete
reply turns dropped none. STT request delivery and timeout fail-open were tested.
With a 1500 ms server wait, the selected Voxtral STT engine accepted “Hey Tater”
and rejected “Hey Taylor” without starting an assistant session. Some synthetic
“Hey Tater” trials were misheard as “Hey Peter,” and one later STT request timed
out even with the longer wait. Verification accuracy and latency still depend
on the selected controller STT engine; the timeout remains fail-open. The Atom returned
to listening after rejection. One boundary replay exceeded the history window
and used the detection-marker fallback while still completing the voice reply.
The original ESP32 remains an experimental target; these checks do not establish
long-term acoustic accuracy or reliability in every environment.

## Audio and reduced capabilities

The SPM1423 PDM microphone uses GPIO33 (clock) and GPIO23 (data), at 16 kHz.
The NS4168 speaker uses GPIO19 (BCLK), GPIO33 (LRCLK), and GPIO22 (data),
with 16-bit stereo frames at 16 kHz. I2S0 is released and recreated when
switching directions so the two clock modes cannot drive GPIO33 together.
The SK6812 status LED uses GPIO27; the button uses GPIO39.

Retained: Wi-Fi setup, native pairing and settings, microphone streaming,
WAV/MP3 replies, volume, a status LED, basic timers, and OTA.

Excluded: Sendspin, audio scenes/background mixing, FLAC, BLE proxy/scanning,
USB Ethernet, AEC, barge-in, wake during playback, and custom
wake sound downloads. The capability handshake reports the reduced
profile. Shared ESP32-S3 targets retain their normal features and buffers.

## Controller firmware updates

Tater and the Home Assistant bridge recognize `atom-echo` as the `atom_echo`
release target and use its app-only OTA image from the native release manifest.
Normal Wi-Fi OTA preserves Wi-Fi, pairing and saved settings. The controllers
check release artifact size and SHA-256 and use their normal OTA progress and
reconnect/version verification. Atom EchoS3R is a different target.

The Atom uses ESP32, 4 MB flash, and 0x1c0000-byte app slots at 0x10000 and
0x1d0000. USB recovery metadata and image limits use this layout rather than
the larger ESP32-S3 layout. OTA support in source requires the matching Tater
or bridge update plus a published Atom release; a physical Atom OTA regression
has not been performed as part of this controller integration check.
