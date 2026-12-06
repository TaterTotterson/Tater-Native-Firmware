<p align="center">
  <img src="images/tater-native-firmware-logo.png" alt="Tater Native Firmware" width="460"/>
</p>

# Tater Native Satellite Firmware

Turn a supported board into a voice satellite. Install the firmware once, then
manage pairing, wake words, and updates in either the [Tater app](https://github.com/TaterTotterson/Tater)
or the [Tater Satellites integration for Home Assistant](https://github.com/TaterTotterson/Tater-Home-Assistant-Satellites).
The Home Assistant integration connects the satellite to your Assist pipeline.

[Supported devices](#supported-devices) · [Install or update](#install-or-update) ·
[Pair your satellite](#pair-your-satellite) · [Wake words](#wake-words) ·
[Troubleshooting](#troubleshooting)

## Supported devices

| Device | Firmware target | Wake features |
| --- | --- | --- |
| Home Assistant Voice Preview Edition (Voice PE) | `voicepe` | microWakeWord, boundary, verifier |
| Satellite1 (Sat1), all public hardware revisions | `sat1` | microWakeWord, boundary, verifier |
| ReSpeaker XVF3800 | `respeaker_xvf3800` | microWakeWord, boundary, verifier |
| ESP32-S3-BOX-3 | `s3_box` | microWakeWord, boundary, verifier |
| Original M5Stack Atom Echo (experimental) | `atom_echo` | microWakeWord, boundary, push-to-talk |

Choose **Satellite1** for all public Sat1 revisions. The experimental Atom
image is for the original ESP32-PICO-D4 Atom Echo. See the
[Atom Echo guide](main/boards/atom_echo/README.md) for its controls, model limits,
and reduced audio features. Supported Amazon Echo devices have their own
[firmware and installation guide](https://github.com/TaterTotterson/Tater-Echo-Firmware).

## Install or update

| If you are… | Use… |
| --- | --- |
| Installing for the first time or recovering over USB | The matching **Factory** image in the [Tater USB flasher](https://taterassistant.com/usb-flasher/index.html). A factory flash erases saved settings, so pair the device afterward. |
| Updating an already-paired satellite | Its firmware update action in **Satellites** in Tater or **Firmware & Recovery** in the Home Assistant bridge. The over-the-air update keeps your settings. |
| Flashing from a terminal | The [USB command-line guide](docs/firmware-reference.md#flash-over-usb-from-the-command-line). |

For a USB install, connect the board with a USB data cable, select the exact
model, and flash. On Sat1, use the ESP32 USB port.

## Pair your satellite

1. Join the satellite's `Tater-Setup-XXXX` Wi-Fi network on your phone or
   computer. If its setup page doesn't open, visit <http://192.168.4.1>.
2. Get a pairing code from **Voice & devices → Satellites → Add Satellite** in
   Tater or **Tater Satellites → Add satellite** in Home Assistant.
3. Enter your Wi-Fi details, the server URL shown by your controller, the pairing
   code, and a name and room for the device. Save to reboot and connect.
4. Once the satellite appears online, try saying **“Hey Tater, turn on the
   lights.”**

You can change the name, room, and voice settings later from your controller.

## Wake words

Start with **Hey Tater**. To change phrases, choose a catalog model or enter the
HTTP(S) URL of a compatible Trainer `.wake-bundle.json` or legacy microWakeWord JSON.
For a GitHub-hosted model, use the raw JSON URL. Browse phrases or request a new
one at [Tater Wake Words](https://taterwakewords.com/).

| Feature | What it does |
| --- | --- |
| **microWakeWord** | Listens for the selected phrase on the satellite. |
| **Wake boundary** | Finds the end of the wake phrase so the first word of your command is kept when you speak without pausing. |
| **On-device verifier** | Checks a detected wake locally before opening a voice session. It helps reject sound-alikes, TV audio, and room noise. |

A compatible boundary or verifier is used automatically when included in the
selected bundle. Older bundles still work, and a bundle without a verifier
shows **Off** under **On-device wake verification**. On the four supported
ESP32-S3 boards, the built-in Hey Tater includes both models. The shared
acoustic files download on first use and are cached. Wake detection continues
while the verifier is getting ready.

If you already use the **STT wake check** in Tater or the Home Assistant bridge,
keep it enabled until your satellite shows **Enforcing** under **On-device wake
verification**. You can then turn it off to verify wakes entirely on the
satellite. The original Atom Echo can use the controller's STT check and offers
**Wake word**, **Push-to-talk**, or **Wake word and push-to-talk** in its setup
and device settings.

## What you can do

- **Voice and audio.** Use follow-up conversation, intercom, announcements, and
  wake sounds. The ESP32-S3 boards also support Sendspin for synchronized
  music, stereo pairs, and multi-room playback. Playback-time wake behavior
  varies by board. See the [audio reference](docs/firmware-reference.md#voice-and-playback).
- **Timers.** A ringing timer can be dismissed by saying **“stop”** or pressing
  the device button. Countdowns run on the satellite through network outages
  and clear on reboot.
- **Wired networking.** The four ESP32-S3 boards support a tested USB Ethernet
  and PoE adapter, with Wi-Fi as fallback. See the [adapter and setup guide](docs/usb-ethernet.md).
- **Bluetooth peripherals.** On the four ESP32-S3 boards, use **Scan for
  devices** in your controller. Enable **Continuous Bluetooth scanning** only
  when you need ongoing BLE sensor broadcasts. It defaults to off.
- **S3 Box display.** See voice state, timers, and supported Awareness alerts.
  Hold the Home touch circle to record an intercom broadcast, then release to
  send it. See [S3 Box notifications](docs/s3_box_notifications.md).

## Troubleshooting

| What you see | What to check |
| --- | --- |
| Setup Wi-Fi is connected but the page didn't open | Open <http://192.168.4.1> while still on `Tater-Setup-XXXX`. |
| The satellite doesn't appear after setup | Check the Wi-Fi details, use the controller URL reachable from the satellite, and generate a fresh pairing code. |
| You need to change saved network or server settings | Use the controller's setup-mode action while connected. For a disconnected device, see the [button reset and USB recovery steps](docs/firmware-reference.md#reset-setup-from-the-device). |
| The verifier shows **Off** | Check whether the active wake bundle includes a verifier and whether your board supports it. |

## Guides and releases

- [Firmware releases](https://github.com/TaterTotterson/Tater-Native-Firmware/releases) and [changelog](CHANGELOG.md)
- [Firmware reference](docs/firmware-reference.md) for USB commands, board and
  audio details, PlatformIO builds, and release packaging
- [Tater website](https://taterassistant.com/)

## Credits and license

The on-device wake verifier uses a compressed int8 adaptation of Michael Hansen
and Rhasspy's U.S. English Kaldi acoustic model. Tater supplies the speaker
adapter and phrase-specific verifier profiles.
[Upstream acoustic model](https://github.com/rhasspy/en-us_kaldi-rhasspy) ·
[Retained Rhasspy MIT license](main/room_verifier/LICENSE-Rhasspy.txt)

This project is licensed under the [GNU Affero General Public License v3.0](LICENSE).
The Tater name and logo are governed by the [Tater Trademark Policy](TRADEMARKS.md).
