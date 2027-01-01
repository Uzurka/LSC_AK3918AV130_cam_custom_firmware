# LSC Smart Connect — Custom Firmware (AK3918AV130)

[![Release](https://img.shields.io/github/v/release/Uzurka/LSC_AK3918AV130_cam_custom_firmware)](https://github.com/Uzurka/LSC_AK3918AV130_cam_custom_firmware/releases/latest)
[![License](https://img.shields.io/github/license/Uzurka/LSC_AK3918AV130_cam_custom_firmware)](LICENSE)
[![SoC](https://img.shields.io/badge/SoC-Anyka%20AK3918AV130-orange.svg)]()
[![Video](https://img.shields.io/badge/video-1080p%20H.264-green.svg)]()
[![Audio](https://img.shields.io/badge/audio-two--way-red.svg)]()
[![OTA](https://img.shields.io/badge/OTA-signed-brightgreen.svg)](#ota-firmware-updates)
[![Home Assistant](https://img.shields.io/badge/Home%20Assistant-custom%20integration-41BDF5?logo=homeassistant)](https://github.com/Uzurka/ha-lsc-AK3918AV130)
[![Upstream](https://img.shields.io/badge/upstream-FluxAlchemist-blue.svg)](https://github.com/FluxAlchemist/LSC_AK3918AV130_cam_custom_firmware)

Cloud-independent application firmware for the **LSC Smart Connect Smart Indoor IP Camera 1080p HD**, sold by Action (model `3215672.2`, SKU `SI B26101`), based on the Anyka AK3918AV130 SoC.

The firmware replaces the stock Tuya cloud application with a lightweight native RTSP server, `ak_rtsp`, for local video surveillance and home automation. It retains the original kernel and hardware drivers and replaces the APP partition only.

This repository is an independently maintained fork of [FluxAlchemist's original project](https://github.com/FluxAlchemist/LSC_AK3918AV130_cam_custom_firmware). The upstream project established the hardware reverse engineering and native RTSP firmware foundation that made cloud-independent operation possible.

This fork builds on that work with hardware OSD, RTSP reliability improvements, two-way audio, local management, Home Assistant integration and signed OTA firmware updates. Many thanks to FluxAlchemist for the original research and implementation.

![Camera front and PCB](images/1.jpg)

**Latest stable release:** [GitHub Releases](https://github.com/Uzurka/LSC_AK3918AV130_cam_custom_firmware/releases/latest) · Signed OTA updates available since v1.4.0.

**Home Assistant integration:** [ha-lsc-AK3918AV130](https://github.com/Uzurka/ha-lsc-AK3918AV130) — companion custom integration using the firmware’s local REST API.

## Features

| Feature | Description |
|---|---|
| Local streaming | Native RTSP server on TCP port 554, with no Tuya cloud dependency |
| Video | Hardware-encoded 1920 × 1080 H.264, VBR+ rate control |
| Image quality | Calibrated automatic day white balance, verified temporal noise reduction (3DNR), and guarded experimental ISP tuning |
| H.264 compatibility | Cached SPS/PPS in SDP and stream initialization on IDR frames |
| Hardware OSD | Transparent date/time and Wi-Fi signal overlay, refreshed every second using triple-buffered DMA |
| Time synchronization | Configurable NTP server and POSIX timezone |
| Night vision | Automatic day/night switching, manual override, optional return to automatic mode on light changes and 5-second switching cooldown |
| Audio | 8 kHz mono linear PCM capture and G.711 RTSP speaker backchannel |
| Intercom | Bidirectional audio with half-duplex echo suppression enabled by default |
| Tuning | Local TCP interface (port 8091) for ISP, exposure, night mode and audio controls |
| HTTP API | Optional bearer-token authenticated local management API |
| OTA updates | Signed firmware updates distributed through GitHub Releases (since v1.4.0) |
| Firmware integrity | SHA-256 checksums and signed OTA manifests |
| Home Assistant | Dedicated [custom integration](https://github.com/Uzurka/ha-lsc-AK3918AV130) for local REST API management and firmware updates |
| Audio notifications | Configurable boot and Wi-Fi connection sounds |
| Integrations | Frigate, go2rtc, Home Assistant and RTSP-compatible clients |
| Deployment | Chunked 4 KiB MTD flash writer with immediate read-back verification and retry |

The RTSP application is written in C and uses [OpenIPC's SmolRTSP](https://github.com/OpenIPC/smolrtsp). It interfaces directly with the Anyka ISP, video encoder and PCM character devices rather than relying on the stock cloud application's userspace SDK.

## Supported hardware

| Component | Specification |
|---|---|
| Retail model | LSC Smart Connect Smart Indoor IP Camera 1080p HD (Action) |
| Model / SKU | `3215672.2` / `SI B26101` |
| PCB revision | `IPC280KG2-GNA-MAIN-V1.0` (circular PCB, 2025-08-28) |
| SoC | Anyka AK3918AV130 (ARM926EJ-S) |
| Image sensor | GalaxyCore GC20C3 (2 MP, I²C) |
| Flash | 8 MiB SPI NOR |
| Wi-Fi | Altobeam ATBM6012BX / ATBM6x3x USB Wi-Fi |
| Power | USB-C, 5 V |

**Only the described hardware revision is supported.** Other LSC cameras, including models with rectangular PCBs and AK3918EV200 or Goke SoCs, may have incompatible flash layouts and hardware interfaces.

See [Hardware & UART](docs/hardware_and_uart.md) for identification, board photographs and recovery access.

## Before you flash — mandatory checks

> [!WARNING]
> Flashing may render your camera unusable. Always make a complete stock firmware backup, confirm the exact hardware revision and partition layout, and have a working recovery procedure before writing to flash. Never power-cycle the camera if write verification fails.
>
> This firmware has not been formally security-audited. Keep RTSP, Telnet and the tuning interface on a trusted or isolated network; do not expose them directly to the Internet.

The prebuilt image is based on a specific stock APP partition. Even a camera with the same model number may ship with a different firmware version. **Do not flash the prebuilt release unless the stock APP dump matches the reference checksums below.**

### 1. Check the partition layout

On the camera, before any flash operation:

```sh
cat /proc/mtd
```

The supported layout is:

```text
dev:    size   erasesize  name
mtd0: 00032000 00001000 "UBOOT"
mtd1: 00001000 00001000 "ENV"
mtd2: 00001000 00001000 "ENVBK"
mtd3: 00010000 00001000 "DTB"
mtd4: 00180000 00001000 "KERNEL"
mtd5: 000fc000 00001000 "ROOTFS"
mtd6: 00040000 00001000 "CONFIG"
mtd7: 00500000 00001000 "APP"
```

### 2. Back up the entire original firmware

Obtain authorized shell access using the [hardware and UART guide](docs/hardware_and_uart.md). Insert a FAT32 microSD card with sufficient space, mount it if necessary and verify that it is mounted at `/mnt` before continuing.

```sh
mount -t vfat /dev/mmcblk0p1 /mnt
df -h /mnt
```

Use a new backup directory. Do not overwrite an existing stock backup.

```sh
(
    set -e
    mkdir /mnt/original_firmware
    for i in 0 1 2 3 4 5 6 7; do
        dd if="/dev/mtdblock$i" of="/mnt/original_firmware/mtdblock$i.bin" bs=64k
    done
    sync
)
```

Check that all eight dumps are present, that their sizes agree with the partition map, and copy them off the camera onto a separate device. Keep the CONFIG partition and the other original dumps private: they may contain device-specific settings and credentials.

### 3. Verify stock firmware compatibility

Reference for the original, unmodified APP partition:

| Property | Expected value |
|---|---|
| Dump | `mtdblock7.bin` |
| Partition | APP (`/dev/mtd7`) |
| Size | 5,242,880 bytes (5 MiB) |
| MD5 | `edbcdd5092ba7f7c9293cdd1a2295bd9` |
| SHA-256 | `45287071ff1b726fd2dd282df457cb4a63142ee6a79578e1971acd59aa59da90` |

On your PC, from the directory containing the original dumps:

```bash
stat -c '%s bytes' mtdblock7.bin
md5sum mtdblock7.bin
sha256sum mtdblock7.bin
```

Both checksums and the size must match. These are **stock firmware checksums**, not the checksums of the custom release.

If the stock dump differs, stop. Investigate the differences and consider [building from your own dump](docs/building_your_own_firmware.md) rather than flashing the supplied image. A matching checksum is necessary for this prebuilt image but does not by itself establish full hardware compatibility.

For upgrades from an earlier release of this fork, use the original stock APP backup for this comparison, not the currently installed custom APP image. Preserve your existing CONFIG backup. The release writes only the APP partition; existing settings in `/etc/config` are retained.

## Initial installation (manual flash)

Use this procedure for the initial installation from stock firmware. For compatible cameras already running this fork with OTA enabled, see [OTA firmware updates](#ota-firmware-updates).

### 1. Download and verify the release

Download the two assets from [v1.4.0](https://github.com/Uzurka/LSC_AK3918AV130_cam_custom_firmware/releases/tag/v1.4.0):

- `ak_rtsp_firmware_v1.4.0.squashfs`
- `ak_rtsp_firmware_v1.4.0.squashfs.sha256`

On your PC, in the download directory:

```bash
sha256sum -c ak_rtsp_firmware_v1.4.0.squashfs.sha256
stat -c '%s bytes' ak_rtsp_firmware_v1.4.0.squashfs
md5sum ak_rtsp_firmware_v1.4.0.squashfs
```

The SHA-256 verification must report `OK`; the image must be exactly 5,242,880 bytes. Record the MD5 printed on your PC to compare with the transferred file on the camera.

### 2. Prepare the microSD card

Copy the verified image, the ARM `flash_tool` binary (see [Building from source](#building-from-source)), and the recovery tools from `tools/flash_scripts/` onto the FAT32 card. Retain the stock firmware backup on your PC even if a copy is also on the card.

This example flashes an explicitly named image using the raw MTD device. The legacy `install_with_flash_tool.sh` selects timestamp-named images under `/mnt/custom_firmware/`; it does not necessarily recognize version-named release assets. Do not rely on its automatic selection for this release.

### 3. Verify the transferred image and flash

On the authorized camera shell, with the SD card mounted at `/mnt`:

```sh
ls -l /dev/mtd7
cat /proc/mtd
chmod +x /mnt/flash_tool
md5sum /mnt/ak_rtsp_firmware_v1.4.0.squashfs
stat -c '%s bytes' /mnt/ak_rtsp_firmware_v1.4.0.squashfs
```

Confirm the image MD5 and size against the values above. Confirm that `/dev/mtd7` is the character device for the APP partition. Verify that the recovery tools and original backup are available before continuing.

```sh
/mnt/flash_tool /mnt/ak_rtsp_firmware_v1.4.0.squashfs /dev/mtd7
echo "Exit code: $?"
```

The verified flasher erases, writes and reads back the raw flash in 4 KiB chunks. Do not substitute a plain `dd` write to `/dev/mtdblock7`; the upstream project documented write corruption under SPI-NOR/DMA contention.

Proceed only if the tool reports successful verification of every chunk and returns exit code 0. If it reports a failure, **do not disconnect power**. Investigate and restore your known-good backup as described in the [flashing and recovery documentation](docs/firmware_building_and_flashing.md).

### 4. Power-cycle and validate

After successful verification, unplug and reconnect USB-C power manually. The software reboot command is not reliable on all supported units.

Connect to the camera and check:

```sh
pidof ak_rtsp
md5sum /usr/bin/ak_rtsp
date
ps | grep '[n]tpd'
```

To verify the installed binary, compare its checksum with the MD5 of `bin/ak_rtsp` extracted from the verified release image.

Allow time for network initialization and NTP synchronization. Use the RTSP and tuning interfaces below to check video, audio, OSD and day/night behavior.

## OTA firmware updates

Starting with v1.4.0, this fork supports signed over-the-air (OTA) firmware updates distributed through [GitHub Releases](https://github.com/Uzurka/LSC_AK3918AV130_cam_custom_firmware/releases/latest).

A signed OTA release includes three assets (v1.4.0 shown as an example):

| Asset | Purpose |
|---|---|
| `ak_rtsp_firmware_v1.4.0.squashfs` | APP partition image |
| `ak_rtsp_firmware_v1.4.0.squashfs.sha256` | SHA-256 checksum for image verification |
| `ak_rtsp_firmware_v1.4.0.squashfs.manifest.signed` | Signed OTA manifest |

OTA is intended for compatible cameras already running an OTA-capable version of this fork. It is not a replacement for the initial installation from stock firmware. Enable OTA on each camera before attempting an update, and retain the original stock firmware backup and a working recovery procedure.

The signed manifest provides authenticity verification in addition to the image integrity check. Do not bypass signature or compatibility checks. Use only releases intended for this hardware revision.

The dedicated Home Assistant integration, [ha-lsc-AK3918AV130](https://github.com/Uzurka/ha-lsc-AK3918AV130), supports firmware version reporting and updates on compatible cameras. Use the update entity when available and follow the instructions for the installed firmware and integration versions.

> [!WARNING]
> Ensure stable power and network connectivity before starting an update. Do not interrupt power during a flash operation. If an update fails, investigate before retrying or power-cycling; use the documented recovery procedure when necessary.

The exact OTA commissioning procedure and configuration depend on the installed firmware version. Consult the corresponding release notes before enabling OTA.

## RTSP streaming

The camera exposes a single native H.264 stream with linear PCM audio. The root path is sufficient; named paths such as `/live` and `/main_ch` are equivalent.

```text
rtsp://<camera-ip>:554/
```

Example using FFplay on your PC (replace the example address):

```bash
ffplay -rtsp_transport tcp rtsp://192.168.1.50:554/
```

The video is 1920 × 1080; frame rate can vary with exposure and lighting. The microphone uses L16, 8 kHz, mono, 16-bit. Compatible clients can request the RTSP backchannel to send G.711 A-law or μ-law audio to the camera speaker.

Use a restreamer such as go2rtc for multiple consumers instead of assuming that the embedded server can handle arbitrary concurrent sessions.

## OSD and time configuration

The firmware wrapper enables the hardware OSD at boot. It draws the overlay directly through the Anyka ISP before hardware H.264 encoding, without software video transcoding.

Since v1.2.0, the default layout displays the date and time, four Wi-Fi quality bars, a percentage and RSSI in dBm on one line. The timestamp is refreshed once per second; signal information is read from the `wlan0` entry in `/proc/net/wireless` at most once every five seconds. The percentage is the driver's link-quality value normalized from 0–70 to 0–100%, not the RSSI converted to a percentage or a measure of throughput. Unavailable readings are shown as placeholders (hollow bars, `--%` and `--dBm` in the combined mode).

The optional persistent configuration files are:

| File | Purpose | Example contents |
|---|---|---|
| `/etc/config/TZ` | POSIX timezone string | `CET-1CEST,M3.5.0/2,M10.5.0/3` |
| `/etc/config/ntp.conf` | NTP settings | `NTP_ENABLED=1` and `NTP_SERVER=192.168.1.1` on separate lines |
| `/etc/config/osd.conf` | OSD enable, Wi-Fi format and layout | See the configuration below |

A reachable local NTP server is recommended for an isolated camera network. The wrapper defaults to `pool.ntp.org` if no NTP server is specified. The default timezone is Central European time with daylight saving.

### Wi-Fi overlay configuration

The following settings are the firmware defaults. They can be overridden in `/etc/config/osd.conf` on the camera:

```sh
AK_OSD_ENABLE=1
AK_OSD_WIFI_FORMAT=all
AK_OSD_WIFI_LAYOUT=wide
```

| `AK_OSD_WIFI_FORMAT` | Display |
|---|---|
| `all` (default) | Four bars, percentage and dBm |
| `bars` | Four Wi-Fi quality bars |
| `percent` | Link quality as a percentage |
| `dbm` | Signal level in dBm |
| `off` | Original timestamp only |

| `AK_OSD_WIFI_LAYOUT` | Geometry |
|---|---|
| `wide` (default) | 512 × 32 pixels when Wi-Fi is enabled; single-line combined mode |
| `compact` | 320 × 32 pixels; combined mode uses two smaller rows |

With Wi-Fi disabled, the original 320 × 32 region is used regardless of the layout. The wide region uses 24 KiB of triple-buffered DMA memory compared with 15 KiB for the compact region. If the wide layout is not suitable for your camera, select `compact`; `off` restores the timestamp-only overlay. To disable the OSD entirely, set `AK_OSD_ENABLE=0`.

Configuration is read at application startup: restart the camera after changing the file. Existing explicit settings are preserved on an APP upgrade and take priority over the new defaults. Keep shell configuration files trusted: the wrapper sources the NTP and OSD configuration. The timestamp is hidden until the system clock is valid.

See [OSD reverse engineering notes](docs/osd_reverse_engineering.md) for the hardware implementation and DMA safety considerations.

The firmware also supports explicit root-account commissioning via a physical SD provisioning file, introduced in the previous release. An ordinary APP upgrade does not reset the root password. Do not leave a provisioning file containing credentials on the SD card after commissioning.


## RTSP/TCP reliability

Since v1.3.1, the firmware uses a dedicated writer for
interleaved RTP media over TCP.

- Handles partial TCP writes and temporary socket backpressure.
- Retries incomplete RTP transmissions with bounded waits.
- Closes stalled connections instead of corrupting the stream.
- Fixes startup H.264 corruption caused by incomplete RTP writes.
- Keeps the existing RTSP control writer unchanged.
- No changes to video encoding, bitrate, resolution or GOP.

## Audio notifications

Since v1.3.0, the firmware supports boot and Wi-Fi connection sounds
through the built-in speaker.

- Boot and Wi-Fi connection notifications enabled by default.
- Wi-Fi notification requires successful WPA authentication and an IPv4 address.
- Each notification is played at most once per system boot.
- Talkback takes priority over notification playback.
- Custom audio files are converted to G.711 A-law at build time.

Persistent configuration in `/etc/config/sound.conf`:

```ini
AK_SOUND_BOOT=1
AK_SOUND_WIFI_CONNECTED=1
AK_SOUND_BOOT_FILE=/usr/share/lsc-boot.alaw
AK_SOUND_WIFI_FILE=/usr/share/lsc-wifi.alaw
```

To build a firmware image with your own sounds:

```bash
BOOT_MP3=/path/to/boot.mp3 WIFI_MP3=/path/to/wifi.mp3 bash build_firmware.sh
```

Audio notifications use 8 kHz mono G.711 A-law and are limited to
2.048 seconds per sound.

## Live tuning and night vision

The local TCP tuning interface listens on port 8091. Example commands from a PC:

```bash
printf 'LIST\n' | timeout 3 nc 192.168.1.50 8091
printf 'GET night.state\n' | timeout 3 nc 192.168.1.50 8091
printf 'GET night.mode\n' | timeout 3 nc 192.168.1.50 8091
```

Force illumination/night vision or return to automatic mode:

```bash
printf 'SET night.mode night\n' | timeout 3 nc 192.168.1.50 8091
printf 'SET night.mode day\n'   | timeout 3 nc 192.168.1.50 8091
printf 'SET night.mode auto\n'  | timeout 3 nc 192.168.1.50 8091
```

`night.state` reports the actual active day/night state; `night.mode` reports the requested operating mode. For home automation, explicitly restore `auto` after a temporary override (for example with an automation timer), or enable the optional light-change release policy. The 5-second anti-flap cooldown is not an override timer.

To persist the optional light-change policy, configure `/etc/config/night.conf` before restarting the camera:

```ini
night.release_on_light=1
night.forced_night_hw_exp=1000
```

The policy is disabled by default. Thresholds may need adjustment for the scene; a forced night mode uses a separate threshold because infrared illumination changes exposure readings. Manual mode remains runtime-only.

Relevant defaults:

| Setting | Default |
|---|---|
| `night.lock_ms` | 5000 |
| `night.release_on_light` | 0 (manual override is retained) |
| `night.forced_night_hw_exp` | 1000 |
| `talk.duplex` | 0 (half-duplex) |
| `venc.minqp` | 28 (read-only) |
| `venc.maxqp` | 36 (requested, read-only) |
| VBR+ maximum bitrate | 3072 kbps (requested) |

Live tuning changes are runtime-only; use the supported persistent configuration files for startup settings. The control socket can stay open to stream logs after sending a reply, so a netcat timeout does not necessarily mean the command failed. Inspect the returned response.

The preferred image-quality settings introduced in v1.6.0 are retained in
v1.7.0: verified 3DNR reference buffers, automatic day white balance,
and VBR+ at a requested maximum of 3072 kbps with QP 28–36.
The startup guard and optional `/etc/config/image_quality.conf` can select
different settings, including the conservative fallback (1536 kbps,
QP 28–43, manual day WB and no 3DNR mapping).

### Experimental ISP tuning (v1.7.0)

The default tone mapping and exposure calibration are unchanged from v1.6.0.
The new controls are opt-in, volatile and guarded by verified day-profile
readback; they are not new globally enabled image enhancements.

| Control | Values / purpose |
|---|---|
| `GET isp.quality` | ISP readback including WDR, LCE, Y gamma and AE diagnostics |
| `SET isp.wdr` | `stock\|on\|off` (on restores stock enabled groups) |
| `SET isp.lce` | `stock\|on\|off` |
| `SET isp.y_gamma` | `stock\|on\|off` |
| `SET isp.ae_meter` | `stock\|center\|wide` |
| `GET ae.effective` | Driver-cached exposure limits and requested overrides |
| `SET ae.exp_max`, `ae.stable_range`, `ae.hold_range`, `ae.speed` | Bounded day-only overrides with stock metering; 0 restores the calibrated field |

For the pipe-separated choices above, use just one value per SET. Exposure
cache readback is not a measurement of actual shutter time. The experimental
overrides reset on the applicable profile reload or daemon restart. Restore
each setting to stock after testing and restore automatic night mode.
See [ISP quality experiments](docs/isp_quality_experiments.md) for the
calibration gates, rollback behavior, limitations and reproducible tests.

### Local HTTP API

The optional REST API provides a Home Assistant-friendly alternative to the TCP tuning socket and is used by [ha-lsc-AK3918AV130](https://github.com/Uzurka/ha-lsc-AK3918AV130). To enable it with automatic token generation, use `/etc/config/http.conf`:

```ini
enabled=1
port=8080
```

On startup, a token is generated if needed and stored in `/etc/config/http.token`. Keep this token private; restart does not replace an existing valid token.

- `GET /api/night` reads the requested mode, actual state and tuning status.
- `POST /api/night` accepts a JSON body such as `{"mode":"auto"}`.
- Both require the `Authorization: Bearer <token>` header.

The API uses plain HTTP, not HTTPS. Keep it confined to trusted network paths; do not expose it directly to the Internet. The original TCP tuning interface remains available independently.

## Frigate and go2rtc

Frigate can ingest one RTSP connection from the camera, share it through its bundled go2rtc, and perform motion/object detection. Video can be copied without transcoding; converting the audio to Opus or AAC improves compatibility with browser players.

Example configuration adapted from the tested integration (replace the IP addresses; merge into your existing Frigate configuration rather than overwriting it):

```yaml
go2rtc:
  webrtc:
    candidates:
      - 192.168.1.10:8555
  streams:
    camera_lsc:
      - rtsp://192.168.1.50:554/
      - "ffmpeg:camera_lsc#audio=opus"
      - "ffmpeg:camera_lsc#audio=aac"
    camera_lsc_hd:
      - "ffmpeg:camera_lsc#video=copy#audio=aac"

cameras:
  camera_lsc:
    enabled: true
    live:
      streams:
        HD AAC: camera_lsc_hd
        Original: camera_lsc
    ffmpeg:
      inputs:
        - path: rtsp://127.0.0.1:8554/camera_lsc
          input_args: preset-rtsp-restream
          roles:
            - detect
    detect:
      enabled: true
      width: 640
      height: 360
      fps: 5
    motion:
      enabled: true
    objects:
      track:
        - person
        - cat
        - dog
    record:
      enabled: false
```

The 640 × 360 detection stream is a resized copy for analysis; it does not limit the native live stream to that resolution. Recording is intentionally disabled in this example. Configure MQTT separately for Home Assistant integration and select hardware acceleration appropriate to your server, if available.

For two-way audio, use the original `camera_lsc` stream with WebRTC, which preserves the camera's backchannel. `camera_lsc_hd` is an optional AAC playback alternative, not a second connection directly to the camera and not intended for talkback.

When running Frigate in a container, publish TCP 8554 if another system needs the RTSP restream and TCP/UDP 8555 for WebRTC clients, as appropriate for your network. Restrict access to the relevant clients. Use a valid HTTPS certificate for browser microphone permissions and secure WebSocket connections.

## Home Assistant

### Dedicated camera integration

The companion custom integration is maintained in a separate repository:

**[ha-lsc-AK3918AV130](https://github.com/Uzurka/ha-lsc-AK3918AV130)**

It communicates directly with the camera’s local REST API, without relying on the Tuya cloud or Frigate for camera management.

- Local night-vision management.
- Firmware version reporting.
- Signed OTA firmware updates on compatible cameras with OTA enabled.

Enable the [local HTTP API](#local-http-api) on each camera and use its bearer token when configuring the integration. Refer to the [integration repository](https://github.com/Uzurka/ha-lsc-AK3918AV130) for installation instructions, configuration and supported entities.

The management integration complements the RTSP/go2rtc streaming setup below; it does not replace the video transport.

### Frigate-based streaming and talkback

For a central Frigate deployment, use the [Frigate Home Assistant integration](https://github.com/blakeblackshear/frigate-hass-integration) and configure its MQTT connection. Home Assistant and Frigate must be able to reach each other's required services.

A single camera card can provide both surveillance and talkback using the original stream. Example for [Advanced Camera Card](https://github.com/dermotduffy/advanced-camera-card):

```yaml
type: custom:advanced-camera-card
cameras:
  - engine: frigate
    id: lsc_salon
    title: LSC Camera
    frigate:
      camera_name: camera_lsc
    live_provider: go2rtc
    go2rtc:
      stream: camera_lsc
      modes:
        - webrtc
      metadata_fetch_timeout_seconds: 10
```

The card needs a working Frigate integration, a compatible browser and connectivity to the advertised WebRTC candidate. A separate go2rtc add-on on Home Assistant is not required for this topology. If live playback is unstable, test the native RTSP feed and the optional AAC stream independently.

For night-vision automations, the direct TCP tuning interface is independent of Frigate. Use the camera's actual `night.state` to report the switch state and explicitly send `SET night.mode auto` when a temporary override expires.

### Suggested network layout

```text
LSC camera (isolated LAN) <-- RTSP TCP 554 -- Frigate / go2rtc
          ^                                      |
          |                                      +-- MQTT --> Home Assistant broker
          |                                      |
   TCP 8091 from HA                     live streams / API
                                                 |
                                         Home Assistant / browser
```

Restrict the camera's management ports to trusted hosts. Allow only the minimum routes needed for RTSP, tuning and NTP. The browser may need direct access to Frigate's advertised WebRTC TCP/UDP 8555 candidate, not merely access to the Home Assistant frontend. Keep the internal go2rtc API and unauthenticated service ports private.

## Known limitations

- Brief artifacts may occur at RTSP reconnect or decoder initialization. The preferred VBR+ settings request 3072 kbps and QP 28–36; actual bitrate and frame quality depend on the scene and driver.
- ISP tuning and image quality may still differ from the stock Tuya firmware. Day AWB and 3DNR are enabled in the preferred profile; experimental tone mapping and exposure overrides remain opt-in and are not proven improvements across all scenes.
- Full-duplex acoustic echo cancellation is not implemented. Half-duplex suppresses microphone audio during speaker activity and for a short tail. Acoustic feedback is possible when the viewer's device is close to the camera.
- The playback loopback probe is experimental and disabled by default; it is not an implemented echo canceller.
- NTP synchronization can take time after a cold boot.
- Other hardware revisions, firmware versions and long-term operation across all conditions are not exhaustively tested.
- This is not a formally security-audited firmware or a complete open replacement of all vendor boot components. Do not expose its services publicly.

The upstream project provides illustrative image comparisons (these are historical examples, not benchmarks of the current release):

| Scene | Stock Tuya | Custom firmware (upstream) |
|---|:---:|:---:|
| Static | ![Stock static](images/video_out/anyka_stable.png) | ![Custom static](images/video_out/ours_stable.png) |
| Motion | ![Stock motion](images/video_out/anyka_movement.png) | ![Custom motion](images/video_out/ours_movement.png) |

## Building from source

The known working workflow uses GNU Make and Zig natively in Windows PowerShell for ARM cross-compilation, and WSL/Ubuntu for SquashFS packaging. Other build environments may work but have not been comprehensively tested.

### 1. SmolRTSP dependencies

The Makefile builds SmolRTSP directly from the source tree expected at `src/smolrtsp/`, next to `src/ak_rtsp/`.

From the repository root in WSL:

```bash
cd src
git clone https://github.com/OpenIPC/smolrtsp.git
cd smolrtsp
cmake -S . -B build
```

The CMake configure step populates the header-only dependencies in `build/_deps/`; a full standalone SmolRTSP build is not required. The upstream README documented the following dependency versions: slice99 v0.7.8, metalang99 v1.13.5, datatype99 v1.6.5 and interface99 v1.0.2. If the SmolRTSP project changes, check its dependency declarations and API compatibility. Exact reproducibility also depends on the SmolRTSP and Zig versions used.

### 2. Cross-compile the application and flash tool

Install native GNU Make and Zig on Windows. Verify that `make` and `zig` are available on the PowerShell PATH.

From the repository root in PowerShell:

```powershell
cd src/ak_rtsp
make clean
make CC="zig cc -target arm-linux-musleabi -mcpu=arm926ej_s -static"
```

Build the verified flasher separately if needed:

```powershell
zig cc -target arm-linux-musleabi -mcpu=arm926ej_s -static -O2 flash_tool.c -o flash_tool
```

### 3. Package the firmware

Follow [Building Your Own Firmware From Your Own Dump](docs/building_your_own_firmware.md) to prepare the original extracted APP filesystem. Do not use another camera's unrelated stock filesystem.

From `src/ak_rtsp/` inside WSL:

```bash
bash build_firmware.sh
```

The build script reuses an existing `app_patched/` directory and refreshes the firmware-managed scripts and compiled binary. Verify that it contains the intended files derived from your stock dump. Do not include stock partition dumps, credentials or per-camera configuration in source commits.

Check the produced image before any flash:

```bash
FW=$(ls -t ak_rtsp_firmware_????????_??????.squashfs | head -n1)
echo "$FW"
stat -c '%s bytes' "$FW"
sha256sum "$FW"
unsquashfs -cat "$FW" bin/ak_rtsp | md5sum
md5sum ak_rtsp
unsquashfs -cat "$FW" sbin/ak_rtsp_wrapper.sh |
    grep -E 'AK_OSD_(ENABLE|WIFI_FORMAT|WIFI_LAYOUT)|ntpd|TZ='
```

The image must be exactly 5 MiB, the embedded binary must match the freshly compiled binary, and the wrapper must contain the intended OSD and NTP configuration.

### Serial console and hardware tools

The upstream Windows .NET serial console remains available:

```powershell
cd tools/hardware_debug/serial_console_dotnet
dotnet run -c Release
```

Refer to the serial console documentation below for prerequisites.

## Repository layout and documentation

| Path | Purpose |
|---|---|
| `src/ak_rtsp/` | Native C RTSP application, ISP/VENC, audio, OSD, night mode and control code; flash tool and build script |
| `tools/firmware_patch_templates/` | Stock APP process list patches and application startup wrapper |
| `tools/flash_scripts/` | Installation, padding and stock firmware restoration scripts |
| `tools/hardware_debug/` | ESP32 UART/U-Boot bridge and Windows serial console |
| `docs/` | Hardware, reverse engineering and build documentation |
| `images/` | Hardware photographs and reference screenshots |

- [Hardware & UART connection](docs/hardware_and_uart.md)
- [Flash layout & de-Tuyafication](docs/flash_partition_map_and_rootfs.md)
- [Firmware packaging, flashing & recovery](docs/firmware_building_and_flashing.md)
- [Camera ISP, audio and pipeline architecture](docs/camera_and_audio_pipeline.md)
- [Hardware OSD reverse engineering](docs/osd_reverse_engineering.md)
- [Serial console & live tuning](docs/serial_console_and_camera_tuning.md)
- [ISP quality experiments](docs/isp_quality_experiments.md)
- [Building from your own original firmware](docs/building_your_own_firmware.md)

Parts of the technical documentation were inherited from upstream and may describe earlier implementation stages. Consult the current source and release notes for changes specific to this fork.

## Reverse engineering approach

The original upstream project established hardware behavior using UART access, stock ioctl traces, Ghidra analysis and repeated comparison with real hardware behavior. The application-layer approach avoids replacing the original boot loader, kernel and root filesystem.

This fork builds on that work. Hardware OSD support was developed by analyzing the Anyka ISP interfaces, stock parameter structures and palette, with experiments on physical cameras. The implementation uses ION/DMA buffers and deliberately retains memory if the hardware may still reference it during shutdown, rather than freeing it unsafely.

Additional work focused on H.264 parameter-set caching, IDR-based stream initialization, day/night controls, audio handling and integration with local network services.

## Credits & acknowledgements

### Original project

Special thanks to **[FluxAlchemist](https://github.com/FluxAlchemist)**, the original author of the [LSC AK3918AV130 custom firmware](https://github.com/FluxAlchemist/LSC_AK3918AV130_cam_custom_firmware).

The original reverse engineering, hardware research, documentation and firmware implementation made this fork possible.

### Fork development and maintenance

**[Uzurka](https://github.com/Uzurka)** — continued development, hardware testing, maintenance and release management, including:

- Hardware OSD and Wi-Fi signal overlay improvements
- RTSP/H.264 streaming reliability improvements
- Audio handling, talkback and audio notifications
- Night-vision controls and local HTTP API
- Dedicated Home Assistant REST API integration ([ha-lsc-AK3918AV130](https://github.com/Uzurka/ha-lsc-AK3918AV130))
- Signed OTA firmware updates

### Third-party projects and research

- **[OpenIPC / SmolRTSP](https://github.com/OpenIPC/smolrtsp)** — lightweight RTSP library.
- **[VGerris](https://github.com/VGerris/Anyka_ak3918_hacking_journey)** — reference work on earlier Anyka generations.
- **[Lawliet95](https://github.com/Lawliet95/ANYKA-Tuya-Hacking-Journey-AK3918v200EN080-v200)** — reference work on earlier Anyka generations.

This fork is independently maintained and is not an official upstream release or an official LSC, Action or Tuya product.

## AI disclosure

Development of this fork involved significant assistance from OpenAI's ChatGPT, including analysis of ARM disassembly and hardware ioctls, C implementation and debugging, OSD and DMA management, RTSP/H.264 improvements, audio handling, OTA development, build/deployment procedures and technical documentation.

Compilation, flashing, testing and functional validation were performed by the maintainer on physical LSC cameras. AI-assisted contributions may contain bugs or limitations despite hardware testing. This project has not undergone a formal security audit. The maintainer remains responsible for development decisions, code integration, testing and releases.

## License and disclaimer

See [LICENSE](LICENSE) for the source-code license. The custom APP image also retains components derived from the stock firmware; their respective licenses may differ. Verify redistribution rights before publicly distributing firmware containing vendor components.

This project is provided without warranty. Flash and modify your own equipment at your own risk.
