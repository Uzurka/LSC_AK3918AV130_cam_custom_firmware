# ISP quality experiments (v1.6 development)

> The sections describing `/tmp/lsc-*-once` markers below are historical
> experiments. The consolidated policy at the end supersedes them.


Target: AK3918AV130 / GC20C3, stock APP 6.2802.78.158 and the
corresponding Anyka ISP driver. This is a diagnostic build, not a release.
No flash changes, new kernel module, extra ISP open or new background
polling loop are involved. The following optional DMA experiment requires
an explicit, one-use RAM marker and a process restart. Test on a locally
accessible camera.

## Findings from the supplied firmware

* The WB attribute is 2016 bytes; its selector at offset 8 is 0 for manual
  and 1 for auto, as established by the branches in `ak_isp_fast_awb_work`
  (the auto branch reaches `_calc_awb_gain`). Earlier source comments
  reversed these values.
* The original GC20C3 day profile has selector 1, the night profile selector
  0. The previous firmware zero-filled WB before applying the fixed gain
  triplet, overriding the calibrated WB tables. The corrected manual path
  reads the complete attribute and changes only the selector and triplet.
  The initial day setup uses actual manual WB, with the old gain triplet,
  as the comparison baseline. Day/night reloads restore stock attributes
  (including auto in the day profile). The explicit live override is not
  persisted. Night is not modified by the experiment.
* The 3DNR module's on-disk calibration is 7076 bytes (+4-byte
  module header), whereas the driver attribute is 7180 bytes. The stock
  `isp_set_attr` at 0x12de7c (6.2802.78.158) zeros the complete
  attribute and copies three contiguous segments of 4, 416 and 6656 bytes,
  leaving a 104-byte zero tail. The previous firmware passed the shorter
  allocation directly, and the first diagnostic patch's size check aborted
  initialization on the valid block. The corrected loader performs the
  same conversion as stock. The mocked module-loading test now uses the
  real layout's sizes rather than only testing the WB operations.
* The stock `isp_3D_NR_create` path sets the reference dimensions and
  calls `AK_ISP_mmap`, which reaches `isp_param_file_mmap` in the driver
  and allocates DMA/reference addresses. In the inspected driver the
  dimension-setting call (0x40044967) alone returns success without this
  allocation. The custom firmware does not map the ISP fd. This may leave
  temporal noise reduction without its previous-frame buffers. An existing
  log line saying `3D_NR_REF OK` is not proof of working temporal NR.
  At 1920x1080 the observed stock allocation calculation is
  width * height * 3 / 2 * 5 / 4 + 64, then page aligned (~3.89 MB).
  Do not add a blind mmap or change NR strength until the experiment below
  confirms the state on the running camera.

The new getter numbers and payload sizes were inspected in the provided
driver. See `ak_ioctls.h`. These sizes describe actual pointed-to data,
not the four-byte size encoded in the ioctl numbers. The diagnostics use
the existing ISP fd and serialize with day/night module loading.

## Live diagnostics (TCP tuning port 8091)

```sh
CAM=10.0.10.80
lsc_tune() {
    { printf '%s\n' "$*"; sleep 2; } |
        timeout 5 nc "$CAM" 8091
}
lsc_tune GET isp.quality | grep '^ISP '
```

The report shows the last loaded profile, configured block size and
nonzero bytes, FNV-1a hashes of loaded and readback attributes, SET result,
WB mode and manual gains, and raw prefixes/hashes of live statistics.
`match=no` on WB is normally expected after a manual/auto override;
other mismatches are diagnostic evidence, not proof of a fault.
`sent=1` indicates successful SET, not hardware activity.
`3DNR_REF mapped=0/0/0 lengths=0/0/0` would support the missing reference
buffer hypothesis. `AWB_RUN` and `AWB_STAT` remain raw until their runtime
field layout has been confirmed.

In daylight, with the camera actually in day mode:

```sh
lsc_tune SET isp.awb manual
lsc_tune GET isp.quality | grep '^ISP '
lsc_tune SET isp.awb auto
sleep 10
lsc_tune GET isp.quality | grep '^ISP '
```

Keep resolution, encoder and exposure settings unchanged, compare images
of a neutral white/grey surface under two different light sources, and
record diagnostics for each. The command rejects night and uninitialized
or missing calibration; it attempts rollback if the WB readback fails.
Return to manual with `SET isp.awb manual` if needed. The override is
lost on restart or profile reload. The existing tuning port is not an
authenticated management endpoint: use it only on a trusted network.

## Host regression test

From `src/ak_rtsp`:

```sh
cc -std=gnu99 -Wall -Wextra -Werror -pthread \
   tests/isp_quality_test.c -o /tmp/isp-quality-test
/tmp/isp-quality-test
```

This mocks the ioctl backend and checks preservation of calibration,
selector switching, night/invalid calibration guards, rollback attempts,
bounded report output and absence of SET calls during diagnostics.
It is not a hardware or full ARM build test.

To check a locally extracted GC20C3 calibration from this firmware family
without hardware access, optionally pass its path to the host test:

```sh
/tmp/isp-quality-test /path/to/isp_gc20c3.conf
```

This checks all profiles in the file through the mocked 24-module
loader, including the 3DNR conversion. No proprietary calibration bytes
are bundled with the regression test.

## Second experiment: 3DNR reference DMA

On the live camera the baseline report showed:

```text
ISP 3DNR_REF mapped=0/0/0 lengths=0/0/0
```

The corrected 3DNR calibration itself matched the driver readback.
The default stock size calculation for 1920x1080 gives 3888064 bytes
(3891200 bytes page-rounded on this 4 KiB-page kernel). The stock
`ak_vi_set_dev_attr` calls `isp_3D_NR_create` before setting video input
parameters; `AK_ISP_mmap` uses the existing ISP fd, offset 0,
`PROT_READ | PROT_WRITE`, `MAP_SHARED`. In the inspected driver,
`isp_param_file_mmap` allocates ION memory and passes three contiguous
address/length pairs to the reference-register setter. Its integer
division/rounding yields 2594132/648532/648532 bytes for the default VMA.

The experiment reproduces that allocation before VI setup/STREAMON,
refuses existing references, checks the exact independent GET readback
before capture starts and never reads or writes the mapped pages.
An unsuccessful request prevents capture in that instance; the marker
is consumed before the attempt so a supervisor restart goes back to the
non-mapped baseline. The mapping is retained until VI devices are closed;
the existing ISP fd's release path owns ION cleanup. No live remapping.

To opt in just once, from the camera's root shell after transferring and
bind-mounting the new test executable:

```sh
(umask 077; : > /tmp/lsc-isp-3dnr-once)
kill -TERM "$(pidof ak_rtsp)"
```

Use a new marker before each intentional experiment. A spontaneous
restart or a reboot will not enable this experiment again. Inspect
`GET isp.quality` before any A/B comparison:

```text
ISP 3DNR_DMA mapped=1 verified=1 bytes=3891200
ISP 3DNR_REF mapped=1/1/1 lengths=2594132/648532/648532
```

These are expected, not yet hardware-validated outputs. A matching
readback confirms reference setup, not necessarily visible denoising.
With the same lighting, AE, resolution, encoder and AWB mode, compare
still textures and motion in low light. Check memory/ION allocation,
stream continuity and day/night transitions. Do not release this
experimental code before the hardware tests pass.

The host regression test also mocks mmap/munmap and exercises
allocation failure, missing/invalid readback, duplicate allocation,
reference sizes, and cleanup. It cannot verify ION capacity or hardware
DMA activity.

## Third experiment: encoder bitrate

The live camera retained all three 3DNR references across day/night/day,
and the overflow counter remained at 31 over 60 seconds. This does not
establish long-term stability or a quantitative quality improvement.

The bitrate test changes only the VBR+ `max_kbps_vbrp` field of CREATE_ENC.
The stock-derived default remains 1536 kbit/s; the opt-in test values are
2304 and 3072. No live ioctl, QP/RC changes, new DMA allocation, geometry or
persistent configuration changes. The value reported by
`GET venc.max_kbps` is the requested ceiling, not driver readback or
measured throughput. Check the actual driver log and decoded video too.

Before an intentional daemon restart, from the camera root shell:

```sh
(umask 077; printf '2304\n' > /tmp/lsc-venc-bitrate-once)
(umask 077; : > /tmp/lsc-isp-3dnr-once)
kill -TERM "$(pidof ak_rtsp)"
```

The bitrate marker is consumed before hardware initialization. A
subsequent unexpected restart without markers returns to 1536 and the
non-mapped 3DNR baseline. Testing higher bitrates can still provoke
encoder/driver failure: use local, recoverable hardware only, not a
remote camera or an OTA install. Do not retry at 3072 if 2304 is unstable.
On each intentional restart re-arm the 3DNR marker and, when in day
mode, reapply the live AWB auto override. Compare otherwise identical
scenes, allow the encoder to settle and track new overflow messages,
RTSP decoding errors, uptime and memory. Reboot to remove the RAM-only
binary bind mount and markers.

Host regression (mock CREATE_ENC, no hardware access):

```sh
cc -std=gnu99 -Wall -Wextra -Werror tests/venc_bitrate_test.c -o /tmp/venc-bitrate-test
/tmp/venc-bitrate-test
```

The mock verifies the allowed ceilings, one-shot consumption, fallback
and rejection of malformed or untrusted markers. It also checks that
the complete CREATE_ENC payload differs from the baseline only at the
requested bitrate field. Actual ARM build and camera testing remain
necessary.

## Fourth experiment: VBR+ MaxQP

A 3072 kbit/s recording, 278 H.264 frames at declared 1080p15, contains
1543023 bytes of video packet data. All ten I slices start at QP 43;
268 P slices start at QP 38–43 (median 40). The PPS base is 26.
FFmpeg reports no decoding errors. The stream starts at 1.533 s and
its last packet ends at approximately 20.065 s, yielding ~666 kbit/s
video payload over the active span. The Matroska format summary reports
616 kbit/s including the leading timestamp gap.

Test only enc.qp2 (high-level VBR+ maxqp), at 36 instead of 43.
Keep both minqp values at 28, the entire driver-facing RC sub-struct
unchanged (including rc.maxqp=43), the bitrate ceiling at 3072, and
all other encoder parameters and ISP settings constant. If the driver
ignores this independent high-level override, do not infer that a
more extreme value will fix it. Inspect the driver/readback first.

Before an intentional daemon restart, on the local test camera:

```sh
(umask 077; printf '3072\n' > /tmp/lsc-venc-bitrate-once)
(umask 077; printf '36\n' > /tmp/lsc-venc-maxqp-once)
(umask 077; : > /tmp/lsc-isp-3dnr-once)
kill -TERM "$(pidof ak_rtsp)"
```

The maxqp marker accepts only 36 or 43 and is consumed before hardware
initialization. On a subsequent unintended restart it reverts to 43.
`GET venc.maxqp` reports the high-level requested value, never a
driver measurement. Record via the existing Frigate/go2rtc restream,
verify decoded video and inspect actual slice QPs. No OTA or flash.
An encoder fault is still possible; this is a local hardware experiment.

## Consolidated v1.6 candidate

The experimental binary with 3DNR DMA, 3072 kbit/s ceiling and MaxQP 36
was tested on the local entrance camera and the garage camera. On the
garage the operator reported image quality similar to stock. The new
candidate makes that combination the default; it still needs its own
hardware validation before publication/OTA. Day uses automatic WB
(selector 1), retaining the stock calibration; the night profile is
unchanged (manual neutral WB on the tested sensor). The requested
bitrate is a ceiling, not a constant stream bitrate. Only the two
verified high-level VBR+ fields change; the low-level RC payload and
DMA geometry are unchanged.

Optional root-only persistent config, read at process startup:

```sh
(umask 077; cat > /etc/config/image_quality.conf <<'EOF'
nr3d=1
awb_day=auto
max_kbps=3072
maxqp=36
EOF
chmod 600 /etc/config/image_quality.conf)
```

All keys are optional; missing keys inherit the preferred policy.
Allowed values: `nr3d=0|1`, `awb_day=manual|auto`,
`max_kbps=1536|2304|3072`, `maxqp=36|43`.
Only blank lines, comments beginning with #, and exact key=value
assignments are accepted. Duplicate, unsupported or malformed values,
untrusted file type/ownership/permissions, or an inaccessible config
directory cause the entire conservative profile to be selected:

```ini
nr3d=0
awb_day=manual
max_kbps=1536
maxqp=43
```

The previous RAM one-shot markers are no longer read. Changing this
file requires a process restart, and tuning commands cannot persist
or live-change DMA/encoder parameters. The existing day-only live AWB
override stays available until the next profile reload or restart.

### Startup guard

Before any non-conservative hardware initialization, the daemon
creates and syncs `/etc/config/.lsc-image-quality-pending` on CONFIG.
It removes and syncs the guard after 450 nonempty, range-checked
encoder frames have been successfully released, whether through the
idle drain or through an RTSP client (~30 seconds at nominal 15 fps).
No extra capture thread or hardware operation is added. This confirms
frame production, **not** decoding or image quality.

If the process dies or the camera reboots before then, the next
startup uses the conservative profile and leaves the guard in place.
Failure to arm/sync the guard also selects conservative settings.
An allocation/readback failure aborts initialization instead of
continuing with potentially invalid DMA. This is a startup guard,
not a general runtime watchdog or A/B firmware rollback. A fault after
the guard has cleared is not automatically attributed to these settings.

After investigating a failed initialization and confirming physical/recovery
access, root can explicitly retry the selected policy by removing the
guard and restarting the daemon. Do not clear it automatically in a
supervisor loop. Normal diagnostic `--grab-then-exit` and broken
`--no-isp-init` paths bypass the preferred profile/guard.

### Validate the consolidated binary

Use a RAM-only bind mount of the new binary on the local entrance
camera first, not an APP flash. The guard writes only a tiny file to
CONFIG during startup; no APP image is changed. Leave
`image_quality.conf` absent to exercise defaults. After frame production
check that the guard is gone, inspect `GET isp.quality`, `GET
venc.max_kbps` and `GET venc.maxqp`, confirm day/auto and night/manual
WB and verified 3DNR references across transitions, compare pictures,
and decode for at least 120 seconds through Frigate/go2rtc. Validate
the conservative configuration and failed-guard behavior separately
on recoverable hardware, then test a normal restart. Only then build
a release image and test signed OTA.

Host tests (from src/ak_rtsp; mock ISP/VENC, no hardware):

```sh
cc -std=gnu99 -Wall -Wextra -Werror tests/image_quality_test.c -o /tmp/image-quality-test
/tmp/image-quality-test
cc -std=gnu99 -Wall -Wextra -Werror tests/venc_bitrate_test.c -o /tmp/venc-bitrate-test
/tmp/venc-bitrate-test
cc -std=gnu99 -Wall -Wextra -Werror -pthread tests/isp_quality_test.c -o /tmp/isp-quality-test
/tmp/isp-quality-test
```
