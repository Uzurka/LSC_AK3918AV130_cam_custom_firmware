CC      = zig cc -target arm-linux-musleabi -mcpu=arm926ej_s
CFLAGS  = -std=gnu99 -mfloat-abi=soft -O2 -Wall -g \
          -I. \
          -I../smolrtsp/include \
          -I../smolrtsp/build/_deps/slice99-src \
          -I../smolrtsp/build/_deps/datatype99-src \
          -I../smolrtsp/build/_deps/interface99-src \
          -I../smolrtsp/build/_deps/metalang99-src/include \
          -DSMOLRTSP_WITH_H264
LDFLAGS = -pthread -static

TARGET     = ak_rtsp
TARGET_DBG = isp_dump
TARGET_HOOK = isp_hook.so
TARGET_TOOL = flash_tool
TARGET_DIV0 = patch_div0
TARGET_OTA = ota_worker
TARGET_BOOTSTRAP = stock_bootstrap
.DEFAULT_GOAL := all

# -----------------------------------------------------------------------
# Build versioning
#
# build_number.txt  — persists the counter across builds (not committed)
# version_info.h    — regenerated on every make by gen_version.ps1
#
# version.o has a FORCE dependency so it always recompiles. Its recipe
# calls gen_version.ps1 (pure PowerShell, no sh required) which:
#   1. increments build_number.txt
#   2. writes version_info.h with BUILD_NUMBER / BUILD_TIMESTAMP / GIT_HASH
# -----------------------------------------------------------------------
BUILD_NUM_FILE := build_number.txt

FORCE:
.PHONY: FORCE all clean upload firmware release check-deps

ASM_SRCS = arm_atomics.S
SRCS    = main.c \
          image_quality.c \
          isp.c \
          osd.c \
          vi.c \
          venc.c \
          audio.c \
          rtsp.c \
          ircut.c \
          ae.c \
          aec_custom.c \
          night.c \
          control.c \
          http.c \
          version.c \
          $(wildcard ../smolrtsp/src/*.c) \
          $(wildcard ../smolrtsp/src/types/*.c) \
          $(wildcard ../smolrtsp/src/writer/*.c) \
          $(wildcard ../smolrtsp/src/transport/*.c) \
          ../smolrtsp/src/nal/h264.c
CFLAGS += -Ivendor/monocypher/src \
          -Ivendor/monocypher/src/optional

SRCS += vendor/monocypher/src/monocypher.c \
        vendor/monocypher/src/optional/monocypher-ed25519.c

main.o rtsp.o image_quality.o: image_quality.h
main.o isp.o: isp.h
main.o venc.o: venc.h

http.o: ota_verify.h ota_public_key.h ota_install.h

OBJS    = $(SRCS:.c=.o) $(ASM_SRCS:.S=.o)
OTA_OBJS = ota_worker.o arm_atomics.o \
           vendor/monocypher/src/monocypher.o \
           vendor/monocypher/src/optional/monocypher-ed25519.o

# Fail before invoking the compiler if a fresh checkout lacks dependencies.
REQUIRED_DEPS = ../smolrtsp/include/smolrtsp.h \
                ../smolrtsp/build/_deps/slice99-src/slice99.h \
                ../smolrtsp/build/_deps/datatype99-src/datatype99.h \
                ../smolrtsp/build/_deps/interface99-src/interface99.h \
                ../smolrtsp/build/_deps/metalang99-src/include/metalang99.h \
                vendor/monocypher/src/monocypher.c \
                vendor/monocypher/src/monocypher.h \
                vendor/monocypher/src/optional/monocypher-ed25519.c \
                vendor/monocypher/src/optional/monocypher-ed25519.h
MISSING_DEPS = $(foreach f,$(REQUIRED_DEPS),$(if $(wildcard $(f)),,$(f)))

all: $(TARGET) $(TARGET_DBG) $(TARGET_HOOK) $(TARGET_TOOL) $(TARGET_DIV0) $(TARGET_OTA) $(TARGET_BOOTSTRAP)

check-deps:
	$(if $(strip $(MISSING_DEPS)),$(error Missing dependencies: $(MISSING_DEPS). See README building from source),@echo Build dependencies OK)

$(sort $(OBJS) $(OTA_OBJS)): | check-deps
ota_worker.o: ota_verify.h ota_public_key.h ota_install.h release_version.h

# -----------------------------------------------------------------------
# debug-dump — builds ak_rtsp with DEBUG_IOCTL_DUMP defined, so venc.c logs
# our own CREATE_ENC payload to /tmp/ak_rtsp_ioctl_dump.log in the same
# format isp_hook.c uses for stock's capture (see venc_dump.h). Not part of
# `all`/`$(TARGET)` — the normal build never defines DEBUG_IOCTL_DUMP.
# Forces a full object rebuild first (the macro changes venc.o's contents
# but make has no way to know that from timestamps alone).
# -----------------------------------------------------------------------
.PHONY: debug-dump
debug-dump:
	"$(MAKE)" clean
	"$(MAKE)" $(TARGET) $(TARGET_DBG) $(TARGET_HOOK) CFLAGS="$(CFLAGS) -DDEBUG_IOCTL_DUMP"

# -----------------------------------------------------------------------
# aec-custom — builds ak_rtsp with AEC_CUSTOM defined, swapping ae.c's
# on-chip-tick-only AE loop for aec_custom.c's software AEC loop.
# Compile-time only, not a runtime toggle. Not part of `all`/the normal build.
# -----------------------------------------------------------------------
.PHONY: aec-custom
aec-custom:
	"$(MAKE)" clean
	"$(MAKE)" $(TARGET) $(TARGET_DBG) $(TARGET_HOOK) $(TARGET_TOOL) $(TARGET_DIV0) CFLAGS="$(CFLAGS) -DAEC_CUSTOM"

# -----------------------------------------------------------------------
# aec-custom-nosuspend — DIAGNOSTIC ONLY, not for shipping. Same as
# aec-custom but skips the ISP_INNER_AE_SUSPEND call, to isolate whether
# AE_SUSPEND itself (vs. our own control loop) is responsible for the much
# heavier div0 flood observed with aec-custom.
# -----------------------------------------------------------------------
.PHONY: aec-custom-nosuspend
aec-custom-nosuspend:
	"$(MAKE)" clean
	"$(MAKE)" $(TARGET) $(TARGET_DBG) $(TARGET_HOOK) $(TARGET_TOOL) $(TARGET_DIV0) CFLAGS="$(CFLAGS) -DAEC_CUSTOM -DAEC_SKIP_SUSPEND"

$(TARGET_HOOK): isp_hook.c
	$(CC) -std=gnu99 -mfloat-abi=soft -O1 -fPIC -shared -nostdlib -ffreestanding \
	      -mcpu=arm926ej_s -o $@ $<

$(TARGET_DBG): isp_dump.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(TARGET_TOOL): flash_tool.c arm_atomics.S
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(TARGET_DIV0): patch_div0.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# ARMv5 requires the same atomic compatibility stubs as the main daemon.
$(TARGET_OTA): $(OTA_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# Standalone installer for cameras running stock firmware.
stock_bootstrap.o: ota_worker.c ota_verify.h ota_public_key.h ota_install.h release_version.h | check-deps
	$(CC) $(CFLAGS) -DLSC_OTA_STOCK_BOOTSTRAP -c -o $@ $<

$(TARGET_BOOTSTRAP): stock_bootstrap.o $(filter-out ota_worker.o,$(OTA_OBJS))
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

%.o: %.S
	$(CC) $(CFLAGS) -c -o $@ $<

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

# version.o — always rebuilt (FORCE). Calls gen_version.ps1 first to
# increment the counter and regenerate version_info.h, then compiles.
version.o: version.c FORCE
	pwsh -NoProfile -NonInteractive -File gen_version.ps1
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	-pwsh -NoProfile -NonInteractive -Command "$$ErrorActionPreference='SilentlyContinue'; Get-ChildItem -Path '.' -Filter '*.o' | Remove-Item -Force; Get-ChildItem -Path '../smolrtsp','vendor/monocypher' -Recurse -Filter '*.o' | Remove-Item -Force; Remove-Item -Force '$(TARGET)','$(TARGET_DBG)','$(TARGET_HOOK)','$(TARGET_TOOL)','$(TARGET_DIV0)','$(TARGET_OTA)','$(TARGET_BOOTSTRAP)','version_info.h'; exit 0"

# -----------------------------------------------------------------------
# firmware — builds the flashable, timestamped APP squashfs image
# (ak_rtsp_firmware_YYYYMMDD_HHMMSS.squashfs, written next to build_firmware.sh
# unless FW_DIR is overridden). Rebuilds ak_rtsp natively first, then shells
# out to WSL for build_firmware.sh (mksquashfs/unsquashfs aren't available on
# Windows). Requires an app_extracted/ dump of your own camera's APP
# partition — see docs/building_your_own_firmware.md for the full walkthrough
# and what PATCHED/FW_DIR should point at.
# -----------------------------------------------------------------------
# Optional machine-local settings, using WSL paths or paths relative to src/ak_rtsp.
# Do not commit build.local.mk (it may contain private local paths).
-include build.local.mk

APP_EXTRACTED ?=
FW_DIR ?=
BOOT_MP3 ?=
WIFI_MP3 ?=
OTA_SIGN_KEY ?=

# firmware: timestamped, unsigned image + SHA-256
# release: versioned image + SHA-256 + signed OTA manifest
# No camera or GitHub operations are performed.
firmware release: $(TARGET) $(TARGET_OTA) $(TARGET_TOOL) $(TARGET_BOOTSTRAP)
	wsl.exe --cd "$(CURDIR)" -- env "APP_EXTRACTED=$(APP_EXTRACTED)" "FW_DIR=$(FW_DIR)" "BOOT_MP3=$(BOOT_MP3)" "WIFI_MP3=$(WIFI_MP3)" "OTA_SIGN_KEY=$(OTA_SIGN_KEY)" "PACKAGE_MODE=$@" bash build_firmware.sh

# Upload binary + launch script to camera over FTP.
# CAMERA_IP is this project's own dev camera on its LAN — override it for yours,
# e.g. `make upload CAMERA_IP=192.168.1.50`. The root:admin credential assumes
# you've set up the /etc/config/passwd backdoor from
# docs/flash_partition_map_and_rootfs.md with that same password.
CAMERA_IP = 192.168.50.4
FLASH_SCRIPTS = ../../tools/flash_scripts
upload: $(TARGET) $(TARGET_DBG) $(TARGET_HOOK) $(TARGET_TOOL) $(TARGET_DIV0)
	curl -T $(TARGET) ftp://$(CAMERA_IP)/mnt/ --user root:admin
	curl -T $(TARGET_DBG) ftp://$(CAMERA_IP)/mnt/ --user root:admin
	curl -T $(TARGET_HOOK) ftp://$(CAMERA_IP)/mnt/ --user root:admin
	curl -T $(TARGET_TOOL) ftp://$(CAMERA_IP)/mnt/ --user root:admin
	curl -T $(TARGET_DIV0) ftp://$(CAMERA_IP)/mnt/ --user root:admin
	curl -T $(FLASH_SCRIPTS)/start_rtsp.sh ftp://$(CAMERA_IP)/mnt/ --user root:admin
	curl -T $(FLASH_SCRIPTS)/install_with_flash_tool.sh ftp://$(CAMERA_IP)/mnt/ --user root:admin
	curl -T $(FLASH_SCRIPTS)/quiet_and_flash_test.sh ftp://$(CAMERA_IP)/mnt/ --user root:admin

http.o: release_version.h
