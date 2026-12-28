#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Hardware On-Screen Display (OSD) Subsystem for Anyka AK3918AV130.
 *
 * Uses the hardware Post-Processing (PP) unit via ISP tunnel ioctl to overlay
 * graphics directly onto video frames before hardware H.264 encoding (VENC).
 * Zero CPU overhead during encoding; no software frame transcoding.
 */

/*
 * Initialize the hardware OSD subsystem (timestamp and optional Wi-Fi).
 *
 * Checks if experimental OSD is enabled (disabled by default, can be enabled
 * via environment variable AK_OSD_ENABLE=1 or calling osd_set_enabled(1)).
 * AK_OSD_WIFI_FORMAT=off|bars|percent|dbm|all (default all) adds a Wi-Fi
 * indicator sampled from /proc/net/wireless every five seconds.
 * AK_OSD_WIFI_LAYOUT=compact|wide (default wide) selects a 320 or 512
 * pixel width before DMA allocation. With Wi-Fi off, width is always 320.
 * If enabled:
 *   1. Opens /dev/ion and allocates contiguous DMA memory (triple-buffered).
 *   2. Maps DMA buffer to userspace via exported dma-buf fd.
 *   3. Fills the 3 buffers with a 320x32 or 512x32 timestamp/Wi-Fi overlay.
 *   4. Performs DMA-BUF cache sync (aborts init if sync fails before hardware activation).
 *   5. Programs the 16-color AYUV palette to the ISP PP block.
 *   6. Sends ISP_SUB_CMD_OSD_CTRL (0x40045003) to configure and activate the region.
 *   7. Sends ISP_SUB_CMD_OSD_BUF (0x40045004) to set the active display buffer.
 *
 * If any step fails, returns -1 and leaves RTSP streaming unaffected.
 * DMA memory is only released if the hardware never referenced it.
 */
int osd_init(void);

void osd_tick(void);

/*
 * Disable the hardware OSD region in the ISP Post-Processing (PP) block.
 *
 * Sends ISP_SUB_CMD_OSD_CTRL with enable=0 while g_isp_fd is still valid.
 * MUST be called before stopping the video pipeline or releasing DMA memory.
 * Returns 0 on success, -1 on ioctl failure.
 */
int osd_disable(void);

/*
 * Confirm that hardware PP DMA has ceased all reads.
 * Called by close_devices() only after:
 *   1. osd_disable() succeeded.
 *   2. VI_IOCTL_STREAMOFF succeeded on capture channels.
 *   3. Frame period delay has elapsed to drain any in-flight DMA cycle.
 * Clears the g_osd_hw_referenced barrier so osd_release() can safely free memory.
 */
void osd_confirm_idle(void);

/*
 * Release the DMA memory allocated for OSD.
 *
 * CRITICAL HARDWARE SAFETY:
 * Only frees DMA buffers if the hardware PP block is confirmed NOT to reference them
 * (i.e. osd_disable succeeded and the video pipeline has stopped / drained).
 * If hardware may still reference the buffer, memory is purposefully retained
 * (leak of ~15-24 KiB) to protect the kernel from bus errors and memory corruption.
 */
void osd_release(void);

/* Check if OSD was requested/enabled */
int osd_is_enabled(void);

/* Enable or disable experimental OSD */
void osd_set_enabled(int enable);

#ifdef __cplusplus
}
#endif
