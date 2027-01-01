# ISP quality experiments (v1.6 and v1.7 development)

> The sections describing `/tmp/lsc-*-once` markers below are historical
> experiments. The consolidated v1.6 policy and the v1.7 release policy
> below supersede these historical bench-build instructions.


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

## v1.7 development: tone mapping baseline

The current 24-module loader already submits WDR (0x0a), LCE (0x11),
RGB gamma (0x07), Y gamma (0x16) and contrast (0x0d) calibration
blocks on every day/night reload. A successful SET does not prove
that a module is enabled, or even that the driver uses all its fields.

The first diagnostic build extends `GET isp.quality` with
`WDR_CFG`, `LCE_CFG`, `RGB_GAMMA_CFG`, `Y_GAMMA_CFG` and
`CONTRAST_CFG` lines: payload byte length, count of nonzero bytes,
FNV-1a hash, original SET result and a 32-byte prefix. These are
snapshots of the calibration input **before** the existing ioctl,
not driver GET readbacks. No extra ioctls, enable-bit changes,
driver ABI guesses or extra file reads are introduced. A reload
clears previous snapshot metadata. `sent=0` means not attempted;
`sent=1` means SET returned 0; `sent=-1` means a nonzero return.
An unknown ISP profile may mean a failed/partial reload.

Collect these lines once for both day and night on a local bench
camera and compare the stock module layout to the exact driver
implementation before modifying any enable or strength fields.
Do not infer a boolean from arbitrary words in the prefix.
The existing v1.6 WB/NR/encoder policy stays unchanged.

Host test: `cc -std=gnu99 -Wall -Wextra -Werror -pthread tests/isp_quality_test.c -o /tmp/isp-quality-test && /tmp/isp-quality-test`
(from src/ak_rtsp). The mock checks the snapshots, failed SET and
reload handling, and that no additional ioctl is issued in the
module load or diagnostics. ARM build and bench tests are still required.

### Second diagnostic build: verified WDR/LCE readback

The GC20C3 camera's supplied kernel module (ELF build ID
`eb2f49536ddde3a5b609543517deb81748ff1259`) retains symbols.
Its inner dispatcher in .text at 0xc918 confirms:

| Attribute | SET | GET | Actual copy size |
|---|---|---|---:|
| WDR | 0x4004491b | 0x8004491c | 16936 |
| LCE | 0x8004498e | 0x8004498f | 1500 |

WDR GET reaches the handler at .text+0xdb1c; LCE GET reaches
.text+0x11414. Both allocate the full structure and copy to userspace.
Their named getters return cached attributes, not hardware registers.
Do not derive payload size or direction from the encoded ioctl alone.

The layout is u32 mode (0 selects manual, 1 selects environment tables),
one manual group, then 16 automatic environment groups. WDR groups
are 996 bytes and use two u16 control fields at group offsets 4 and 988
(`_set_wdr_attr`); LCE groups are 88 bytes, fields at offsets 0 and 2
(`_set_lce_attr`). Both fields affect processing control bits. The
environment selection is dynamic; an enabled table entry does not prove
that it is active at the instant of readback.

The supplied calibration has three profiles. In its day profile the
WDR automatic field masks are 03ff/03ff, while LCE is 0000/0000.
In its night profile WDR is 03ff/0000, LCE is 001f/0001.
These observations refer to calibration bytes only, not hardware state.
The loader's earlier WDR/LCE hashes match the day calibration.

`GET isp.quality` now appends WDR_GET/LCE_GET with full payload hashes,
comparison with the loaded calibration, mode, manual raw control fields,
16-bit masks (bit zero = first automatic group), and an indicator
whether all automatic fields are binary. GETs only run after a known
profile's successful full-sized calibration SET. An unsupported layout
is skipped; a short tone block is now rejected before the existing SET.
No new SET, persistent setting, or enable/strength change is introduced.
Buffer allocation is increased to the verified maximum 16936 bytes for
the diagnostic request only. Mock tests verify readback, masks, errors,
short-block rejection, and absence of additional SETs.

Validate on the entrance camera with a RAM-only bind mount, collecting
day and night `GET isp.quality` via the existing tuning endpoint before
designing any live overrides. Do not flash this experimental build.

### Third experimental build: volatile day-only tone A/B controls

Run only on the local bench camera (RAM bind mount, not an OTA).
Keep the default day and night calibration behavior unchanged on every
startup and profile reload. The readbacks from the bench matched the
calibration, in day and night, byte-for-byte according to the hashes.

`SET isp.lce on|off|stock` and `SET isp.wdr on|off|stock` are
temporary tuning commands. They require a ready day profile, successful
original SET, exact size, known day calibration fingerprints
(WDR f8ecb136, LCE a6d2bd38), automatic mode and binary control fields.

- LCE on: enable the main control field for automatic groups 0 through
  4 only, based on the range enabled by the night calibration. Keep the
  day tables, auxiliary flags, mode, manual group, and other groups.
  This is a conservative A/B experiment, not a proven optimal setting.
- WDR on: restore the stock active groups 0 through 9 and all original
  flags; do not activate uncalibrated groups 10 through 15.
- Off: clear both control fields in all 17 groups, preserving every
  other byte.
- Stock: restore the exact original profile payload, not a generated
  approximation of the calibration.

The profile loader retains the exact original bytes in RAM. The SET
path under the quality lock requires the complete driver GET to equal
the expected current attributes before changing anything. It verifies
the entire new payload after SET. Any failed SET or verification
attempts a restore of the last verified payload and verifies it again.
If the current state or rollback cannot be verified, further writes
are refused until a profile reload or restart. The diagnostic
`override=` field records the last verified command, not instantaneous
hardware register state. No changes are persisted, no new file
descriptor is opened, and no per-frame loop is added. Normal day/night
reload resets the overrides.

Compare fixed-framing, fixed-lighting snapshots and short clips using
the Frigate restream, beginning with both modules at stock. Test LCE
alone, restore stock, then WDR alone. Inspect highlights, shadows,
halo/ghosting and stability; do not assume cached flag changes prove
a visual improvement. Restore stock and automatic day/night after
testing. Host mock tests cover exact byte preservation, no-op behavior,
mode and fingerprint guards, all three failure paths, unknown-state
lockout and actual supplied calibration (optional local argument).
ARM compilation and CAM operation remain to be validated.

### Fourth diagnostic build: AE histogram readback

The bench comparison (same camera, approximately stable scene, compressed
snapshots several minutes apart) showed a clear WDR contribution: the
door's upper ROI averaged 10.4 with WDR off, 18.6 stock, and 21.6 with
stock WDR plus experimental LCE. The bright wall ROI fraction at luma
>=250 was 89.3%, 50.0%, and 48.5%, respectively. LCE also raised
high-frequency variation in flat wall regions. Preserve stock WDR and
leave LCE an experimental option rather than enabling it globally.

For exposure metering, the verified GC20C3 driver dispatch
(.text+0xce24 to .text+0x11530) uses `0x80044991` to allocate and
copy 0xc0c (3084) bytes, **not** 0xc0 as an old comment stated.
`ak_isp_vp_get_ae_stat_info` copies the same size, from the cached
statistics structure. The three named collectors `_get_raw_hist`,
`_get_rgb_hist`, `_get_yuv_hist` each write 256 successive u32
histogram counters and a u32 accumulator. The block offsets are
0x000, 0x404 and 0x808.

`GET isp.quality` performs one additional on-demand GET, only after
a successful known day/night calibration load with the expected WDR
and LCE sizes and fingerprints. The lines `ISP AE_HIST_RAW`,
`ISP AE_HIST_RGB`, and `ISP AE_HIST_YUV` contain:

- samples: sum of bin counts (not necessarily full-resolution pixels);
- mean_x10: mean bin index times ten;
- p05, p50, p95: cumulative percentiles in native bin units;
- dark_pm and bright_pm: per mille of counts in the first/last 16 bins;
- accumulator: the raw final u32 (do not assume its units);
- bins16_pm: sixteen aggregated histogram buckets, each in per mille
  (rounding means their sum need not equal exactly 1000).

The histograms are driver statistics, not statistics of the decoded
RTSP image; distribution, sampling and scaling must be measured on
hardware before treating these as exposure metering or clipping
percentages. The getters do not synchronize their snapshots to a
particular decoded frame. There is no new polling, exposure SET,
target or gain adjustment, file write, or persistent behavior change.

Host tests cover exact 3084-byte mock copy, three independent groups,
percentile calculation, maximum u32 count overflow safety, empty and
failed GET, bounded control replies, no new SET, and the known supplied
day/night calibrations. Bench validation with a fixed scene and variable
lighting is still needed. Compare the RAW and YUV histogram distributions
with the existing AE window and Frigate restream; never assume a bright
bin in the YUV histogram necessarily means sensor clipping.

### Fifth experimental build: luminance gamma A/B

The camera returned valid RAW/RGB/YUV histogram samples in both day and
night, with stock tone attributes and verified 3DNR. The day-sample AE
window held hardware exposure at 1694 lines; a large share of samples
fell in the darkest buckets. These observations motivate a tone-mapping
experiment, not a change to the sensor exposure target or a claim that
the sampled bins are decoded pixels.

The supplied GC20C3 Y gamma calibration (module 0x16) is 302 bytes.
The verified driver (.text+0xcb38 to .text+0x10cfc for SET,
.text+0xcd3c to .text+0x10da8 for GET) copies the full 0x12e bytes
for 0x40044975 / 0x80044976. In _set_y_gamma_attr at .text+0x27208,
128 u16 points at offsets 2..256 supply 10-bit hardware LUT values;
the low bit of the u16 at offset 290 is forwarded to bit 5 of the
processing control register at +140. The known day LUT has 129
monotonic values spanning 0..1023, raising low intensities relative
to a linear LUT. The control field is clear in both stock profiles.
The setter also blends the LUT internally; the GET returns cached
attributes, not the resulting live hardware LUT or register state.

`GET isp.quality` includes Y_GAMMA_GET on the known day/night
calibrations only (day hash ffde0292, night d98bd487). The report
contains the cached control field, sample curve indices (0, 16, 32,
64, 128), hash and override. The fingerprint is a layout gate,
not proof of the loaded driver identity.

`SET isp.y_gamma on|off|stock` is an explicit volatile day-only
experiment, requiring the exact observed day calibration, successful
original SET, valid monotonic curve and full current attribute
readback. ON changes just the u16 at offset 290 from 0 to 1.
OFF clears it; STOCK restores every byte of the original calibration.
All coefficients, WDR/LCE, AE, RGB gamma and night policy stay
unchanged. The existing verified-SET/rollback and unknown-state
lockout logic is reused. Profile reload/restart restores stock.

Before experimenting, capture the same fixed scene in verified day
mode with stock WDR/LCE, Y gamma stock then on, followed by a stock
restore. Use the Frigate restream and collect histogram and AE logs
after settling for each setting. A matching cache readback alone
does not establish an improved image. Check shadows, clipping,
noise, contrast and motion; do not make this default unless visual
and stability tests support it. If the readback becomes unverified,
reload the profile or restart. Do not flash this bench build.

Host tests exercise the exact changed field, preservation of all
other bytes, repeat no-op, unknown/malformed profile guards, short
module rejection, rollback, and real calibration profiles. No
proprietary LUT or driver binary is included in the patch. Full
ARM build and hardware validation remain necessary.

### Sixth experimental build: extended AE metering readback

The supplied driver's exposure setter copies 1824 bytes into its
cached exposure attributes. At exposure offset 296 it reads the
ordinary grid index; the selected 128-u16 grid begins at offset
300 + 256 * index. The register packing loops traverse eight entries
with a stride of 32 bytes per column, across sixteen columns, using
4-bit weights (driver .text+0x2c88c..0x2cb60). Both supplied day and
night configurations select grid zero; day weights range from 7 to 15
(sum 1328) and night weights from 3 to 15 (sum 732). Both are already
center-biased. These are calibration values, not verified live register
values; the relationship of array axes to the displayed orientation
must still be checked in a controlled scene.

The extended zonal attribute is separate from the 0x720-byte exposure
attribute. Dispatcher 0x8004499e (set) / 0x8004499f (get), at
.text+0x115c0 / .text+0x1166c, copies exactly 0x102 bytes.
`ak_isp_vp_get_ex_zweight_attr` copies cached 258 bytes without modifying
exposure. `ak_isp_vp_set_ex_zweight_attr` at .text+0x2cd24 interprets
128 u16 cells as zero/nonzero and reads a u16 at offset 256. For
nonnegative ordinary weights and a candidate blend t in 0..16, its
arithmetic is `(base * (16-t) + (cell != 0 ? 15*t : 0)) / 16`, with
integer truncation, minimum 1 and subsequent 4-bit register packing.
This describes the observed driver instructions, not a validated
public control range or automatic backlight algorithm. In particular,
a zero cache is not proof of disabled or uniform metering and replaying
cache bytes alone is not proof of identical effective hardware weights.

`GET isp.quality` now also reports `ISP AE_ZWEIGHT` (cached size, hash,
raw blend, count and range of mask elements) and `ISP AE_ZWEIGHT_MASK`
(rows in driver array order; 0=zero, 1=nonzero). It uses the same known
calibration gates as histogram readback. There is no new setter, no
extra GET_EXPOSURE tick or startup ioctl, no change to profile loading,
and no change to the original AE loop, WDR, AWB, or 3DNR. Collect the
cache in both profiles and across profile reloads before adding any
write experiment. Do not equate readback with live hardware registers.

Host mock tests cover the full ABI size, orientation/serialization,
nonboolean mask fields, max u16, failed GET, profile guards, no added
writes, and report capacity with the actual supplied calibration. No
vendor calibration or binary is included. This experimental build
requires an ARM build and live readback validation; no flash is needed.

### Seventh experimental build: fixed central AE metering

Live day and night readbacks showed an all-zero extended zone cache
(FNV-1a 97e0ebcd, blend 0). This does not establish the hardware
weights, but supplies the baseline for a reversible experiment.

`SET isp.ae_meter center|stock` is an explicit volatile day-only
control, unavailable with AEC_CUSTOM. CENTER sets 32 cells (rows 2..5,
columns 4..11) to 1, all others to zero, with blend 4/16. This is a
fixed symmetric central weighting, not automatic backlight detection.
It increases the relative importance of the center; the native AE
algorithm, exposure target and gain limits are not changed.

The setter requires a known day profile with verified WDR/LCE
calibration, successful ordinary exposure SET, and identical selected
grid/index fingerprint (a5dc3ff5) in the live exposure GET. It checks
the entire extended zone cache against the expected current state,
then verifies the full payload after SET. STOCK restores the observed
zero baseline. A failed operation attempts to restore its previous
payload; failed verification locks out further experiments. The
diagnostic reports override, cache match and calibration gate, not
live register verification. No extra periodic AE poll or startup SET
is added.

An attempted override is restored before day/night pipeline reload
or a runtime ordinary exposure SET, under the quality lock. If
restoration cannot be verified, the normal exposure reload proceeds,
but further metering experiments remain locked out until a restart.
A normal restart starts with no experimental override. Never flash
this bench build before validation.

Compare stock, center, then restored stock with identical framing and
lighting, preferably a bright off-center area and a darker central
subject. Capture through the existing Frigate restream after AE
settles, comparing histograms, exposure/gain stability, shadows and
highlight clipping. No improvement is assumed; a centered subject
may benefit at the cost of bright peripheral detail. Check day/night
reload and rollback separately. Host tests use the supplied calibration
and mock driver; the ARM build and real hardware remain to be tested.

### Eighth experimental build: near-constant-total wide metering

Live tests on Entrée (2027-01-01) verified the CENTER cache and STOCK
restoration. Under the initial dim scene, both had hw_exp=5797 and
AE lum=56. Under brighter side lighting, measured stable exposure was
2583 (stock), 2196 (center), then 2510 (stock restore). AE lum was
76..77, 61..62, then 73; sensor and ISP gain were 1x and no reversals
were observed in the sampled windows. RAW histogram counts were
736977, 609406, then 736987. The center image was slightly darker.
The exposure and histogram response is consistent with an effective
weight change, though scene drift and control-loop history prevent
definitive attribution. The weighted histograms cannot be treated as
unweighted pixel brightness.

In the fingerprint-gated day grid all 32 central weights are already
15. CENTER leaves them at 15 and lowers the peripheral weights.
The predicted sum (positive-grid arithmetic from the inspected driver)
changes from 1328 to 1076 (-19%). A new `wide` mode selects 96 cells,
all eight rows and columns 2..13, with the same blend 4/16. Its
predicted total is 1324 (-0.3% versus stock), with greater relative
weight on the central band. This is a geometric control experiment,
not an automatic backlight solution; actual displayed orientation
and effective hardware sampling area are still unverified.

Use `SET isp.ae_meter wide` after the verified day/stock baseline.
The existing readback, rollback, restore-on-reload and AEC_CUSTOM
guards are unchanged. Expected mask cache: 96 nonzero cells, blend 4.
Capture stock/wide/restored stock under unchanged lighting. Check AE
logs, histogram count and actual unweighted image regions. Do not
increase the blend or enable either mask in the default build on the
basis of these results. Host tests verify the two predicted weight
sums on the actual calibration, both mask payloads, switching, failed
switch rollback and restore before an ordinary exposure SET.


## v1.7: experimental exposure limits (driver-cache verified)

The existing `ae.exp_max`, `ae.stable_range`, `ae.hold_range` and
`ae.speed` controls now require the verified day profile, frame timing
initialization and stock metering. `GET ae.effective` reads the driver's
exposure cache and displays **max/min/step**, **stable/hold/speed**,
calibrated values and requested overrides, in that order for the four
slash-separated fields (max/stable/hold/speed). It does not report actual
shutter time or prove the sensor uses the requested limit.

The day calibration is max=2284, min=2, step=342, stable=4, hold=5,
speed=16; the night calibration is different. The ceiling may be lowered
as far as the calibrated minimum and anti-flicker step, but not raised
above calibration. Other experimental overrides are conservatively
bounded to 1..25. Zero restores the individual calibrated field, with
the other overrides preserved. No additional SET during normal startup.

```sh
lsc_tune GET ae.effective
lsc_tune SET isp.ae_meter stock
lsc_tune SET ae.exp_max 1026
lsc_tune GET ae.effective
lsc_tune SET ae.exp_max 0
lsc_tune GET ae.effective
```

These example values are for the known GC20C3 day calibration, not a
claim of measured shutter speed. A failed/mismatched ioctl causes an
error and rollback attempt. An unverified rollback or unexpected cache
locks further exposure tuning until profile reload/restart. All four
overrides are temporary, cleared on successful profile reload; the AE tick
enable switch remains independent. Night and software-AEC builds reject
experimental exposure writes. Compare actual footage and AE telemetry
before choosing any non-stock policy.


## v1.7.0 release policy and validation

The preferred v1.6.0 image-quality startup policy remains unchanged,
including the conservative startup fallback and existing configuration.
WDR retains the calibrated day/night settings; day LCE and Y gamma
retain their stock disabled flags. The AE metering mask and the four
exposure overrides start at stock. No experimental image-processing
setting is enabled globally and there is no new persistent tuning
configuration. The controls are available for deliberate live tests.

Entrée bench validation (2027-01-01, RAM-only test binary) confirmed:

- Driver readback and stock restoration for the tone and metering
  experiments. Visual A/B comparisons did not establish a universally
  superior non-stock profile.
- On day mode, `ae.exp_max=1026` was accepted with
  `ae.effective` reporting max=1026 and match=yes; setting it to 0
  restored max=2284 and requested=0/0/0/0.
- Switching from day with that override to night restored the calibrated
  night cache (3426/5/6/16); the same experimental write in night was
  rejected. Returning to day restored 2284/4/5/16 with no overrides,
  and automatic night mode was restored successfully.

These tests verify cache behavior and profile isolation, not physical
shutter time or a measured reduction in motion blur. The logged
`hw_exp` is separate telemetry and should not be directly equated to an
AE cache limit. Evaluate motion, shadow noise, highlight clipping and
stability individually on other cameras before selecting any new policy.

The historical "do not flash this bench build" warnings above apply to
the intermediate binaries. Build and verify the actual versioned release
separately, retain a recovery path, and test decoding through the existing
Frigate restream and a signed OTA upgrade on one camera before broader
deployment.
