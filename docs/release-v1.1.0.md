# Release v1.1.0

## New features

- Authenticated HTTP REST API for day/night mode control.
- Automatic generation of a persistent, device-specific HTTP bearer token.
- Configurable HTTP listening port.
- Optional automatic release of manual IR override when ambient light changes.
- Independent threshold for light detection in forced night mode.
- Persistent configuration of the automatic release policy.
- Optional root password provisioning through an SD card.
- SHA-512 password hashing for provisioned root credentials.

## Improvements

- Independent tracking of requested, actual and automatic day/night states.
- Backward compatibility with the existing TCP control protocol.
- Firmware build automatically refreshes managed scripts.
- Manual IR override remains sticky by default.
- Existing credentials are preserved unless SD provisioning is explicitly requested.

## HTTP API

Enable HTTP by creating /etc/config/http.conf:

    enabled=1
    port=8080

Restart the camera. A missing token will be generated automatically
when HTTP is explicitly enabled.

The token is stored in /etc/config/http.token.

Available endpoints:

- GET /api/night
- POST /api/night

POST accepts a JSON mode property: auto, day or night.

All API requests require an Authorization: Bearer header.

## Automatic IR override release

Create /etc/config/night.conf:

    night.release_on_light=1
    night.forced_night_hw_exp=1000

Set night.release_on_light=0 to retain the original behavior.

Exposure thresholds may require calibration for individual cameras
and lighting conditions.

## Optional root password provisioning

Create lsc-provision.conf at the root of the SD card:

    provision_root=1
    root_password=YOUR_PASSWORD

If explicitly requested without a password, the development
default is telnet.

Provisioning is performed once. Existing passwords are otherwise
preserved, including during firmware upgrades.

Remove the provisioning file from the SD card after successful
commissioning. Use a strong device-specific password.

## Security

HTTP, Telnet and FTP are unencrypted. The firmware and its control
interfaces are intended for trusted local networks or encrypted
VPN access, not direct internet exposure.

## Validation

Tested on an AK3918AV130 camera:
- Firmware installation and reboot.
- 1080p RTSP video with PCM audio.
- HTTP authentication and status retrieval.
- Persistent HTTP token and IR configuration.
- Root authentication after SD provisioning.
