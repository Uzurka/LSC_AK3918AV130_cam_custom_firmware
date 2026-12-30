#!/bin/bash
# Assembles the patched APP squashfs tree and builds the flashable, padded
# firmware image. Invoked by `make firmware` (via WSL, for mksquashfs/
# unsquashfs) after ak_rtsp itself has been rebuilt natively on Windows.
#
# This script does NOT ship a stock APP partition dump -- that's your
# camera's proprietary Tuya firmware and can't be redistributed. You must
# supply your own unsquashed dump as app_extracted/ (see
# docs/building_your_own_firmware.md for how to get one). This script:
#   1. copies app_extracted/ to app_patched/ (skip if app_patched/ already
#      exists -- so re-runs don't clobber manual edits you've made to it)
#   2. applies the de-Tuyafication patch (deletes anyka_ipc, installs
#      ak_rtsp_wrapper.sh + ak_rtsp, points _ht_process.ini's process_0 at
#      the wrapper) using the templates in
#      ../../tools/firmware_patch_templates/
#   3. rebuilds the squashfs, round-trip verifies it, and pads it to the
#      exact partition size via pad_build.sh
#
# Env vars (all optional):
#   APP_EXTRACTED  - path to your unsquashed stock APP dump (default: ./app_extracted)
#   FW_DIR         - output directory (default: this script's directory)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TEMPLATES="$SCRIPT_DIR/../../tools/firmware_patch_templates"

APP_EXTRACTED="${APP_EXTRACTED:-$SCRIPT_DIR/app_extracted}"
FW_DIR="${FW_DIR:-$SCRIPT_DIR}"
BINARY="$SCRIPT_DIR/ak_rtsp"

if [ ! -d "$APP_EXTRACTED" ]; then
    echo "FATAL: $APP_EXTRACTED not found." >&2
    echo "This must be your own unsquashed dump of the camera's stock APP" >&2
    echo "partition (mtdblock7) -- it is NOT included in this repo since it's" >&2
    echo "the vendor's proprietary firmware. See docs/building_your_own_firmware.md" >&2
    echo "for how to dump and unsquash your own, or set APP_EXTRACTED to point" >&2
    echo "at an existing extraction." >&2
    exit 1
fi

STOCK_VERSION="$(tr -d '\r\n' < "$APP_EXTRACTED/share/VERSION")"
case "$STOCK_VERSION" in
    6.2802.61.133|6.2802.78.158) ;;
    *) echo "FATAL: unsupported stock APP version: $STOCK_VERSION" >&2; exit 1 ;;
esac
echo "Stock APP version: $STOCK_VERSION"

mkdir -p "$FW_DIR"
FW_DIR="$(cd "$FW_DIR" && pwd)"
PATCHED="$FW_DIR/app_patched"
# Refuse to accidentally mix the two stock releases in a reused build tree.
BASE_MARKER="$FW_DIR/.lsc-stock-version"
if [ -d "$PATCHED" ]; then
    if [ "$(tr -d '\r\n' < "$PATCHED/share/VERSION")" != "$STOCK_VERSION" ]; then
        echo "FATAL: app_patched uses a different stock version; choose a fresh FW_DIR." >&2
        exit 1
    fi
    if [ -f "$BASE_MARKER" ] && [ "$(cat "$BASE_MARKER")" != "$STOCK_VERSION" ]; then
        echo "FATAL: FW_DIR belongs to another stock version." >&2
        exit 1
    fi
    if [ "$STOCK_VERSION" = 6.2802.78.158 ] && [ ! -f "$BASE_MARKER" ]; then
        echo "FATAL: choose a fresh FW_DIR for the new base." >&2
        exit 1
    fi
fi

if [ ! -d "$PATCHED" ]; then
    echo "Creating app_patched/ from $APP_EXTRACTED..."
    cp -a "$APP_EXTRACTED" "$PATCHED"

    echo "Applying de-Tuyafication patch..."
    rm -f "$PATCHED/bin/anyka_ipc"
    cp "$TEMPLATES/_ht_process.ini" "$PATCHED/local/_ht_process.ini"
    printf "%s\n" "$STOCK_VERSION" > "$BASE_MARKER"
else
    echo "app_patched/ already exists, re-using it."
fi

echo "Updating firmware-managed scripts..."
install -m 0755 "$TEMPLATES/ak_rtsp_wrapper.sh" \
    "$PATCHED/sbin/ak_rtsp_wrapper.sh"

install -m 0755 "$TEMPLATES/lsc_root_provision.sh" \
    "$PATCHED/sbin/lsc_root_provision.sh"

if [ "$STOCK_VERSION" = 6.2802.78.158 ]; then
    python3 "$SCRIPT_DIR/patch_stock_variant.py" "$APP_EXTRACTED" "$PATCHED"
fi

echo "Copying freshly built ak_rtsp binary into app_patched/bin/..."
cp "$BINARY" "$PATCHED/bin/ak_rtsp"
install -m 755 "$SCRIPT_DIR/ota_worker" "$PATCHED/sbin/ota_worker"

# Convert the user's own stock prompt at build time (not redistributed in
# source control). Keep the firmware free of MP3 decoder dependencies.
BOOT_MP3="${BOOT_MP3:-$APP_EXTRACTED/share/hutong_sound1.mp3}"
BOOT_ALAW="$PATCHED/share/lsc-boot.alaw"
if [ -s "$BOOT_MP3" ]; then
    echo "Converting stock boot sound (G.711 A-law, 8 kHz mono)..."
    command -v ffmpeg >/dev/null || {
        echo "FATAL: ffmpeg is required to convert the boot sound" >&2
        exit 1
    }
    mkdir -p "$PATCHED/share"
    ffmpeg -nostdin -hide_banner -loglevel error -y \
        -i "$BOOT_MP3" -ar 8000 -ac 1 -c:a pcm_alaw \
        -f alaw "$BOOT_ALAW"
    BOOT_SIZE=$(wc -c < "$BOOT_ALAW")
    if [ "$BOOT_SIZE" -lt 480 ] || [ "$BOOT_SIZE" -gt 16384 ]; then
        echo "FATAL: unexpected boot sound size: $BOOT_SIZE bytes" >&2
        exit 1
    fi
    chmod 644 "$BOOT_ALAW"
else
    echo "WARNING: stock boot sound missing; firmware will start silently."
    rm -f "$BOOT_ALAW"
fi

# Optional, user-supplied Wi-Fi prompt. Do not bundle third-party audio
# in source control. The caller chooses WIFI_MP3 when building an image.
WIFI_MP3="${WIFI_MP3:-}"
WIFI_ALAW="$PATCHED/share/lsc-wifi.alaw"
if [ -n "$WIFI_MP3" ]; then
    if [ ! -s "$WIFI_MP3" ]; then
        echo "FATAL: Wi-Fi sound not found: $WIFI_MP3" >&2
        exit 1
    fi
    echo "Converting Wi-Fi sound (G.711 A-law, 8 kHz mono)..."
    command -v ffmpeg >/dev/null || {
        echo "FATAL: ffmpeg is required to convert the Wi-Fi sound" >&2
        exit 1
    }
    mkdir -p "$PATCHED/share"
    ffmpeg -nostdin -hide_banner -loglevel error -y \
        -i "$WIFI_MP3" -ar 8000 -ac 1 -c:a pcm_alaw \
        -f alaw "$WIFI_ALAW"
    WIFI_SIZE=$(wc -c < "$WIFI_ALAW")
    if [ "$WIFI_SIZE" -lt 480 ] || [ "$WIFI_SIZE" -gt 16384 ]; then
        echo "FATAL: unexpected Wi-Fi sound size: $WIFI_SIZE bytes" >&2
        exit 1
    fi
    chmod 644 "$WIFI_ALAW"
else
    rm -f "$WIFI_ALAW"
fi

cd "$FW_DIR"
rm -f new_app_gzip.squashfs
mksquashfs app_patched new_app_gzip.squashfs -comp gzip -b 131072 -all-root -noappend -p "bin/ak_rtsp m 0755 0 0" -p "sbin/ota_worker m 0755 0 0"

echo "Round-trip verifying..."
RT_CHECK="$(mktemp -d)"
trap 'rm -rf "$RT_CHECK"' EXIT
unsquashfs -d "$RT_CHECK/tree" new_app_gzip.squashfs >/dev/null
if ! diff <(cd app_patched && find . -type f -exec md5sum {} \; | sort) \
          <(cd "$RT_CHECK/tree" && find . -type f -exec md5sum {} \; | sort); then
    echo "FATAL: round-trip verification mismatch, aborting." >&2
    exit 1
fi
rm -rf "$RT_CHECK"
trap - EXIT
echo "Round-trip verify OK."

if [ -n "${PACKAGE_MODE:-}" ]; then
    python3 "$SCRIPT_DIR/package_firmware.py" "$PACKAGE_MODE" "$FW_DIR/new_app_gzip.squashfs"
else
    # Retain the original direct bash build_firmware.sh workflow.
    bash "$SCRIPT_DIR/../../tools/flash_scripts/pad_build.sh" "$FW_DIR/new_app_gzip.squashfs"
fi
