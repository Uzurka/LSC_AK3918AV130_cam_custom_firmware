#!/bin/sh
# ak_rtsp_wrapper.sh — process_0's actual entry point in the de-Tuyafied
# firmware (see _ht_process.ini in this same directory). Runs as a direct
# child of the stock /usr/bin/watchdog, exactly where anyka_ipc used to run,
# on a clean boot where sensor_driver.sh has already insmod'd ak_isp/
# sensor_gc20c3/ak_venc_adapter/ak_venc_bridge/ak_pcm and copied
# /tmp/sensor_isp.conf.
#
# See docs/building_your_own_firmware.md for how this fits into the patched
# APP squashfs tree.
PATH=$PATH:/bin:/sbin:/usr/bin:/usr/sbin

# --- Manual WiFi bring-up ---
# ethernet.sh's wifi_driver.sh install() deliberately SKIPS starting
# wpa_supplicant and assigning an IP whenever /tmp/_ak39_factory.ini exists
# (its own factory/production-test gate). If you keep _ak39_factory.ini on
# the SD card (e.g. as a quick fallback path to stock factory-demo RTSP),
# ethernet.sh will skip WiFi bring-up entirely — so we do it ourselves here
# instead. Plain DHCP only. Guarded by a running-check so a watchdog respawn
# of this script after a crash doesn't spawn a second wpa_supplicant/udhcpc.
WPA_CONF=/etc/config/wpa_supplicant.conf
if [ -f "$WPA_CONF" ] && ! ps | grep -v grep | grep -q wpa_supplicant; then
    echo "ak_rtsp_wrapper: starting wpa_supplicant + udhcpc"
    wpa_supplicant -Dnl80211 -i wlan0 -c "$WPA_CONF" -B
    udhcpc -i wlan0 -x hostname:IPCamera &
    touch /tmp/connect_type_wifi
fi

# --- Timezone configuration ---
TZ='CET-1CEST,M3.5.0/2,M10.5.0/3'

if [ -s /etc/config/TZ ]; then
    TZ=$(cat /etc/config/TZ)
fi

export TZ

# --- Network time synchronization ---
# Start asynchronously so RTSP does not depend on network availability.
NTP_ENABLED=1
NTP_SERVER=pool.ntp.org

if [ -f /etc/config/ntp.conf ]; then
    . /etc/config/ntp.conf
fi

if [ "$NTP_ENABLED" = "1" ] && ! ps | grep -q '[b]usybox ntpd' >/dev/null 2>&1; then
    echo "ak_rtsp_wrapper: starting NTP ($NTP_SERVER)"
    busybox ntpd -n -p "$NTP_SERVER" &
fi

# --- Hardware timestamp ---
AK_OSD_ENABLE=1
AK_OSD_WIFI_FORMAT=all
AK_OSD_WIFI_LAYOUT=wide

if [ -f /etc/config/osd.conf ]; then
    . /etc/config/osd.conf
fi

export AK_OSD_ENABLE AK_OSD_WIFI_FORMAT AK_OSD_WIFI_LAYOUT

# Optional physical SD commissioning, never block RTSP on failure.
if [ -x /usr/sbin/lsc_root_provision.sh ]; then
    /usr/sbin/lsc_root_provision.sh || echo "ak_rtsp_wrapper: root provisioning failed; continuing"
fi

# --- Boot and Wi-Fi sounds ---
AK_SOUND_BOOT=1
AK_SOUND_BOOT_FILE=/usr/share/lsc-boot.alaw
AK_SOUND_WIFI_CONNECTED=1
AK_SOUND_WIFI_FILE=/usr/share/lsc-wifi.alaw

if [ -f /etc/config/sound.conf ]; then
    . /etc/config/sound.conf
fi

export AK_SOUND_BOOT AK_SOUND_BOOT_FILE
export AK_SOUND_WIFI_CONNECTED AK_SOUND_WIFI_FILE

# Watch for the first successful WPA association with an IPv4 address.
# Keep the marker across watchdog respawns, but never across a reboot.
# This runs separately from ak_rtsp: no command or network polling on the
# camera's audio/RTSP threads.
WIFI_SOUND_READY=/tmp/.lsc_wifi_ready
WIFI_SOUND_PLAYED=/tmp/.lsc_wifi_sound_played
wifi_sound_wait()
{
    while kill -0 "$1" 2>/dev/null; do
        [ -f "$WIFI_SOUND_READY" ] && return
        wifi_status=$(wpa_cli -i wlan0 status 2>/dev/null) || wifi_status=
        if printf '%s\n' "$wifi_status" | awk -F= '
            $1 == "wpa_state" && $2 == "COMPLETED" { ready=1 }
            $1 == "ip_address" && $2 ~ /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/ &&
                $2 != "0.0.0.0" { addr=1 }
            END { exit !(ready && addr) }
        '; then
            (umask 077; : > "$WIFI_SOUND_READY")
            return
        fi
        sleep 1
    done
}

WIFI_SOUND_PID=
if [ "$AK_SOUND_WIFI_CONNECTED" = "1" ] &&
   [ -r "$AK_SOUND_WIFI_FILE" ] &&
   [ ! -f "$WIFI_SOUND_READY" ] &&
   [ ! -f "$WIFI_SOUND_PLAYED" ] &&
   command -v wpa_cli >/dev/null 2>&1; then
    wifi_sound_wait "$$" &
    WIFI_SOUND_PID=$!
fi

/usr/bin/ak_rtsp
RET=$?
if [ -n "$WIFI_SOUND_PID" ]; then
    kill "$WIFI_SOUND_PID" 2>/dev/null || :
    wait "$WIFI_SOUND_PID" 2>/dev/null || :
fi
exit $RET
