#pragma once

#include <stdint.h>
#include <stddef.h>

/* Load the GC20C3 sensor I2C register table from /tmp/sensor_isp.conf and
 * program it into the sensor via ioctl on /dev/v4l-subdev0. */
int isp_load_sensor_conf(void);

/* Program all 24 ISP image-pipeline modules from /tmp/sensor_isp.conf via
 * the tunnel ioctl on /dev/isp-param-0. */
int isp_pipeline_init(void);

/* Program the NIGHT ISP calibration — a real, separate 24-module subfile
 * (mode=1) found concatenated after the day subfile inside the same
 * sensor_isp.conf, not a separate file. See isp.c's comment above
 * isp_pipeline_init_night() for the full discovery trail. Call this
 * instead of isp_pipeline_init() when entering night mode; call
 * isp_pipeline_init() again to restore day. Returns -1 (and logs, without
 * sending anything) if the second subfile isn't present or doesn't
 * validate as mode=1 — never sends unverified data. */
int isp_pipeline_init_night(void);

/* FRAME_RATE struct (6 x u32, 24 bytes) of the AE block (module 0x14,
 * +0x724) last sent by isp_pipeline_init()/isp_pipeline_init_night():
 * {high_light_fps, high_light_max_exp_time, to_low_light_gain,
 *  low_light_fps,  low_light_max_exp_time,  to_high_light_gain}.
 * isp_conf_fps() returns its first field (0 if no subfile loaded yet). */
uint32_t isp_conf_fps(void);

/* Program the sensor fps from that conf struct, like stock anyka_ipc's
 * init_fps_info() does right after loading the AE block. */
int isp_apply_conf_sensor_fps(void);

/* Re-send the AWB_EX sub-payload (5124 bytes at module-0x13 block offset +0x7e4)
 * from sensor_isp.conf. Needed in ae_setup() because 256-byte stub buffers
 * cause EFAULT — the kernel reads all 5124 bytes via copy_from_user. */
int isp_reapply_awb_ex(void);

/* Shared ISP tunnel call — wraps ioctl(g_isp_fd, ISP_IOCTL_CMD, {flag=1,
 * inner_cmd, payload}). Used by ae.c and night.c for runtime AE/WB/frame-rate
 * control (isp.c's own pipeline-init code uses the ISP_SEND macro directly
 * since it iterates over module blocks with computed offsets). */
int isp_tunnel(uint32_t inner_cmd, void *payload);

/* Set manual white balance gains (256 = 1.0x). Used at startup (day WB) and
 * by night.c when switching day/night (night mode uses neutral gains since
 * color is meaningless under IR illumination). */
int isp_set_wb_manual(uint16_t r_gain, uint16_t g_gain, uint16_t b_gain);

/* Live-tunable picture controls (-50..50, matching anyka_ipc's own UI
 * slider range). All GET-modify-SET against real hardware, verified via
 * Ghidra disassembly (not just decompiled C, which proved unreliable for
 * exact field offsets/case numbers in this area — see isp.c's comments on
 * each function for the full trace and what's verified vs. what's a known
 * gap):
 *   - saturation/contrast: small "effect" struct (module 0x0f).
 *   - brightness: the LIVE 0x720-byte exposure-attr struct ae.c's AE
 *     thread also polls — a different, riskier mechanism than the other
 *     three; see isp_set_brightness()'s comment for the safety reasoning.
 *   - sharpness: rescales most of a ~46KB blob (module 0x0b) from a cached
 *     baseline; a secondary 16-group sub-block is a known, documented gap
 *     (not the dominant visual effect). */
int isp_set_saturation(int value);
int isp_set_contrast(int value);
int isp_set_brightness(int value);
int isp_set_sharpness(int value);

/* Forget cached picture-control baselines — call after any full pipeline
 * reload (isp_pipeline_init()/isp_pipeline_init_night()) so a subsequent
 * slider move computes its delta against the freshly-loaded calibration,
 * not a stale one captured before the reload. See isp.c for detail. */
void isp_reset_picture_baselines(void);

/* Startup-only day WB policy; applied on every day profile load.
 * Night keeps the calibrated stock night profile. */
void isp_set_day_awb_policy(int auto_mode);

/* Quality diagnostics and temporary day-only manual/auto A/B test.
 * Only active after the video pipeline is ready; profile reload restores policy. */
void isp_quality_set_ready(int ready);
int isp_quality_report(char *out, size_t cap);
int isp_set_awb_experimental(int auto_mode);

/* Experimental, volatile day-only tone mapping controls. ON restores the
 * calibrated WDR groups, enables the first five LCE main flags, or
 * enables the calibrated Y gamma control bit.
 * STOCK restores the exact calibration; OFF clears the control field(s).
 * Unknown profiles/ABI or unverified readbacks refuse further writes. */
enum isp_tone_module { ISP_TONE_WDR, ISP_TONE_LCE, ISP_TONE_Y_GAMMA };
enum isp_tone_override {
    ISP_TONE_STOCK, ISP_TONE_ON, ISP_TONE_OFF, ISP_TONE_UNKNOWN
};
int isp_set_tone_experimental(enum isp_tone_module module,
                              enum isp_tone_override requested);

/* Day-only metering A/B: calibrated stock or fixed central mask, with
 * conservative blending, verified cache and restore before AE reload. */
enum isp_meter_mode { ISP_METER_STOCK, ISP_METER_CENTER, ISP_METER_WIDE, ISP_METER_UNKNOWN };
int isp_set_meter_experimental(enum isp_meter_mode mode);

/* Exposure tuning, bounded to the verified day profile. Values of zero
 * restore the calibrated field. Readback is the driver cache, not shutter time. */
enum isp_ae_field {
    ISP_AE_EXP_MAX, ISP_AE_STABLE_RANGE, ISP_AE_HOLD_RANGE, ISP_AE_SPEED,
    ISP_AE_FIELDS
};
void isp_ae_get_requested(uint32_t out[ISP_AE_FIELDS]);
int isp_ae_set_override(enum isp_ae_field field, uint32_t value);
int isp_ae_report(char *out, size_t cap);

/* Startup-only 3DNR DMA experiment. No live remapping. */
int isp_3dnr_prepare_experimental(void);
void isp_3dnr_release(void);
