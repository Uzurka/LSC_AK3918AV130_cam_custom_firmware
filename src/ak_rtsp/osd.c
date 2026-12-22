#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "isp.h"
#include "osd.h"
#include "ak_time.h"

#define DEV_ION "/dev/ion"

/* OSD Geometry for timestamp */
#define OSD_WIDTH          320
#define OSD_HEIGHT          32
#define OSD_POS_X           32
#define OSD_POS_Y           32
#define OSD_BPP_MODE         2   /* 2 = 4-bpp (16 colors, 2 pixels per byte) */

/*
 * Hardware region alpha scaling (4-bit field, 0..15).
 * Disassembly of ak_osd_set_alpha @ 0x120980 confirms anyka_ipc converts
 * user percentage 0..100 via: hw_alpha = (percent * 15) / 100.
 * 15 = 100% opaque (pure palette-controlled blending).
 */
#define OSD_ALPHA_GLOBAL    2

/* Pitch = 320 * 4 / 8 = 160 bytes per line */
#define OSD_LINE_PITCH     ((OSD_WIDTH * 4) / 8)
#define OSD_SLICE_SIZE     (OSD_LINE_PITCH * OSD_HEIGHT)   /* 5120 bytes */
#define OSD_TOTAL_SIZE     (OSD_SLICE_SIZE * 3)            /* 15360 bytes (triple buffer) */

/* Palette indices */
#define COLOR_IDX_TRANSPARENT  0
#define COLOR_IDX_BLACK        2
#define COLOR_IDX_WHITE        1
#define COLOR_IDX_RED          3

/* Stock palette encoding: A:Y:U:V */
#define MAKE_AYUV(a, y, u, v) \
    (((uint32_t)(a) << 24) | ((uint32_t)(y) << 16) | ((uint32_t)(u) << 8) | (uint32_t)(v))

/* State machine flags */
static int      g_osd_enabled       = 0;  /* 1 if requested by user/config */
static int      g_ion_allocated     = 0;  /* 1 strictly while ION memory is allocated */
static int      g_osd_hw_referenced = 0;  /* 1 if hardware PP holds physical DMA address */
static int      g_osd_hw_active     = 0;  /* 1 if hardware region is currently actively displayed */

static int      g_ion_fd            = -1;
static int      g_dma_buf_fd        = -1;
static int32_t  g_ion_handle        = 0;
static void    *g_osd_vaddr         = NULL;
static uint32_t g_osd_paddr         = 0;

int osd_is_enabled(void)
{
    return g_osd_enabled;
}

void osd_set_enabled(int enable)
{
    g_osd_enabled = enable ? 1 : 0;
}

/*
 * Sync CPU writes to DMA memory using the 16-byte Anyka DMA-BUF ioctl.
 * Returns 0 on success, -1 on ioctl failure.
 */
static int osd_dma_sync(int fd, uint32_t offset, uint32_t len)
{
    if (fd < 0) return -1;
    struct dma_buf_sync_ak sync_req;
    memset(&sync_req, 0, sizeof(sync_req));
    sync_req.flags  = 15; /* Anyka BSP sync flags observed in anyka_ipc */
    sync_req.offset = offset;
    sync_req.length = len;
    if (ioctl(fd, DMA_BUF_IOCTL_SYNC_AK, &sync_req) < 0) {
        fprintf(stderr, "[ak_osd] DMA_BUF_IOCTL_SYNC_AK failed: ret=%d errno=%d (%s)\n",
                -1, errno, strerror(errno));
        fflush(stderr);
        return -1;
    }
    return 0;
}

/*
 * Draw a timestamp into a single slice buffer:
 * - 2-pixel black border (Color index 1)
 * - White interior (Color index 2)
 * In 4-bpp mode, each byte holds 2 pixels.
 * Double-pixel byte values:
 *   Black (1, 1) = (1 << 4) | 1 = 0x11
 *   White (2, 2) = (2 << 4) | 2 = 0x22
 */

/* Compact 5x7 bitmap font, scaled to 10x28 pixels. */
static const uint8_t osd_font[13][7] = {
    {14,17,19,21,25,17,14}, /* 0 */
    {4,12,4,4,4,4,14},     /* 1 */
    {14,17,1,2,4,8,31},    /* 2 */
    {30,1,1,14,1,1,30},    /* 3 */
    {2,6,10,18,31,2,2},    /* 4 */
    {31,16,16,30,1,1,30},  /* 5 */
    {14,16,16,30,17,17,14},/* 6 */
    {31,1,2,4,8,8,8},      /* 7 */
    {14,17,17,14,17,17,14},/* 8 */
    {14,17,17,15,1,1,14},  /* 9 */
    {1,1,2,4,8,16,16},     /* / */
    {0,4,4,0,4,4,0},      /* : */
    {0,0,0,0,0,0,0}       /* space */
};

static struct ak_osd_ctrl_req g_osd_ctrl;
static uint32_t g_osd_last_paddr;
static long long g_osd_last_tick = -1;
static int g_osd_refresh_failed = 0;

static unsigned osd_glyph(char c)
{
    if (c >= '0' && c <= '9')
        return (unsigned)(c - '0');
    if (c == '/') return 10;
    if (c == ':') return 11;
    return 12;
}

static void osd_put_pixel(uint8_t *slice, int x, int y,
                          uint8_t color)
{
    if (x < 0 || x >= OSD_WIDTH ||
        y < 0 || y >= OSD_HEIGHT)
        return;

    uint8_t *p = slice + y * OSD_LINE_PITCH + x / 2;

    if (x & 1)
        *p = (*p & 0xf0) | (color & 0x0f);
    else
        *p = (*p & 0x0f) | ((color & 0x0f) << 4);
}

static void osd_draw_timestamp(uint8_t *slice)
{
    memset(slice, 0, OSD_SLICE_SIZE);

    uint32_t now = ak_real_sec();

    /* Hide timestamp until the system clock is valid. */
    if (now < 1735689600U)
        return;

    time_t epoch = (time_t)now;
    struct tm tm_local;
    char stamp[32];

    if (!localtime_r(&epoch, &tm_local))
        return;

    if (!strftime(stamp, sizeof(stamp),
                  "%d/%m/%Y %H:%M:%S", &tm_local))
        return;

    /*
     * Two rendering passes:
     *   0: black outline
     *   1: white glyph
     */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; stamp[i] && i < 19; i++) {
            unsigned glyph = osd_glyph(stamp[i]);

            for (int gy = 0; gy < 7; gy++) {
                for (int gx = 0; gx < 5; gx++) {
                    if (!(osd_font[glyph][gy] &
                          (1U << (4 - gx))))
                        continue;

                    for (int sy = 0; sy < 4; sy++) {
                        for (int sx = 0; sx < 2; sx++) {
                            int x = 8 + i * 16 + gx * 2 + sx;
                            int y = 2 + gy * 4 + sy;

                            if (pass == 0) {
                                for (int dy = -1; dy <= 1; dy++)
                                    for (int dx = -1; dx <= 1; dx++)
                                        osd_put_pixel(slice,
                                            x + dx, y + dy,
                                            COLOR_IDX_BLACK);
                            } else {
                                osd_put_pixel(slice, x, y,
                                              COLOR_IDX_WHITE);
                            }
                        }
                    }
                }
            }
        }
    }
}

void osd_tick(void)
{
    if (!g_osd_hw_active || !g_ion_allocated ||
        !g_osd_vaddr || g_osd_refresh_failed)
        return;

    long long now = ak_mono_ms();

    if (g_osd_last_tick >= 0 &&
        now >= g_osd_last_tick &&
        now - g_osd_last_tick < 1000)
        return;

    g_osd_last_tick = now;

    struct ak_osd_buf_req get_req = {0};

    get_req.cmd        = ISP_SUB_CMD_OSD_GET_BUF;
    get_req.channel_id = g_osd_ctrl.channel_id;
    get_req.region_id  = g_osd_ctrl.region_id;

    int ret = isp_tunnel(ISP_INNER_OSD_USER_PARAMS, &get_req);

    uint32_t base_vaddr = (uint32_t)(uintptr_t)g_osd_vaddr;
    uint32_t poff = get_req.paddr - g_osd_paddr;
    uint32_t voff = get_req.vaddr - base_vaddr;

    if (ret != 0 ||
        get_req.paddr < g_osd_paddr ||
        get_req.vaddr < base_vaddr ||
        poff > OSD_TOTAL_SIZE - OSD_SLICE_SIZE ||
        voff > OSD_TOTAL_SIZE - OSD_SLICE_SIZE ||
        poff != voff ||
        poff % OSD_SLICE_SIZE != 0) {

        fprintf(stderr, "[ak_osd] Invalid DMA buffer pair\n");
        goto fail;
    }

    /*
     * Do not overwrite the last submitted buffer.
     * The first GET_BUF can return the initial active slice.
     */
    if (get_req.paddr != g_osd_last_paddr) {
        uint8_t *slice = (uint8_t *)g_osd_vaddr + poff;

        osd_draw_timestamp(slice);

        if (osd_dma_sync(g_dma_buf_fd, poff,
                         OSD_SLICE_SIZE) < 0)
            goto fail;
    }

    struct ak_osd_ctrl_req buf_req = g_osd_ctrl;

    buf_req.cmd            = ISP_SUB_CMD_OSD_BUF;
    buf_req.total_buf_size = OSD_SLICE_SIZE;
    buf_req.paddr          = get_req.paddr;
    buf_req.vaddr          = get_req.vaddr;

    ret = isp_tunnel(ISP_INNER_OSD_USER_PARAMS, &buf_req);

    if (ret != 0)
        goto fail;

    g_osd_last_paddr = get_req.paddr;
    return;

fail:
    fprintf(stderr, "[ak_osd] Timestamp refresh failed\n");
    fflush(stderr);
    g_osd_refresh_failed = 1;
    osd_disable();
}

int osd_init(void)
{
    int is_probe_mode = 0;

    /*
     * Mode selection via AK_OSD_ENABLE environment variable:
     * - not set or 0 / false: disabled by default
     * - "probe": safe probe mode (ION alloc, mmap, drawing, sync, release without touching PP)
     * - "1" or "true": full hardware overlay of timestamp
     */
    const char *env_enable = getenv("AK_OSD_ENABLE");
    if (env_enable) {
        if (!strcmp(env_enable, "probe")) {
            is_probe_mode = 1;
            g_osd_enabled = 1;
        } else if (atoi(env_enable) != 0 || !strcmp(env_enable, "true") || !strcmp(env_enable, "1")) {
            g_osd_enabled = 1;
        }
    }

    if (!g_osd_enabled) {
        printf("[ak_osd] Hardware OSD is disabled by default (set AK_OSD_ENABLE=1 or AK_OSD_ENABLE=probe to test)\n");
        fflush(stdout);
        return 0;
    }

    if (is_probe_mode) {
        printf("[ak_osd] Running in SAFE PROBE MODE: DMA test only, hardware PP will NOT be touched.\n");
    } else {
        printf("[ak_osd] Initializing hardware OSD (dynamic timestamp)...\n");
    }
    fflush(stdout);

    /* Step 1: Open /dev/ion */
    g_ion_fd = open(DEV_ION, O_RDWR);
    if (g_ion_fd < 0) {
        fprintf(stderr, "[ak_osd] Failed to open %s: errno=%d (%s)\n",
                DEV_ION, errno, strerror(errno));
        fflush(stderr);
        return -1;
    }
    printf("[ak_osd] %s opened (fd=%d)\n", DEV_ION, g_ion_fd);
    fflush(stdout);

    /* Step 2: Allocate contiguous DMA memory via ION_IOC_ALLOC (28 bytes) */
    struct ak_ion_alloc_data alloc_data;
    memset(&alloc_data, 0, sizeof(alloc_data));
    alloc_data.len          = OSD_TOTAL_SIZE;
    alloc_data.align        = 32;       /* 32-byte cacheline alignment */
    alloc_data.heap_id_mask = 0xff;     /* Any heap */
    alloc_data.flags        = 4;        /* 4 = Non-cached write-combine (verified in anyka_ipc) */

    int ret = ioctl(g_ion_fd, ION_IOC_ALLOC, &alloc_data);
    if (ret < 0) {
        fprintf(stderr, "[ak_osd] ION_IOC_ALLOC failed: ret=%d errno=%d (%s)\n",
                ret, errno, strerror(errno));
        fflush(stderr);
        close(g_ion_fd);
        g_ion_fd = -1;
        return -1;
    }

    g_ion_handle    = alloc_data.handle;
    g_osd_paddr     = alloc_data.paddr;
    g_ion_allocated = 1; /* Explicit allocation flag */

    printf("[ak_osd] ION_IOC_ALLOC success: handle=%d paddr=0x%08x kaddr=0x%08x size=%u\n",
           g_ion_handle, g_osd_paddr, alloc_data.kaddr, (unsigned)alloc_data.len);
    fflush(stdout);

    if (g_osd_paddr == 0) {
        fprintf(stderr, "[ak_osd] Error: Kernel returned physical address 0x00000000\n");
        fflush(stderr);
        osd_release();
        return -1;
    }

    /* Step 3: Export ION handle to dma-buf fd via ION_IOC_SHARE */
    struct ak_ion_fd_data share_data;
    memset(&share_data, 0, sizeof(share_data));
    share_data.handle = g_ion_handle;
    share_data.fd     = -1;

    ret = ioctl(g_ion_fd, ION_IOC_SHARE, &share_data);
    if (ret < 0 || share_data.fd < 0) {
        fprintf(stderr, "[ak_osd] ION_IOC_SHARE failed: ret=%d fd=%d errno=%d (%s)\n",
                ret, share_data.fd, errno, strerror(errno));
        fflush(stderr);
        osd_release();
        return -1;
    }
    g_dma_buf_fd = share_data.fd;
    printf("[ak_osd] ION_IOC_SHARE success: dma-buf fd=%d\n", g_dma_buf_fd);
    fflush(stdout);

    /* Step 4: Map buffer to userspace */
    g_osd_vaddr = mmap(NULL, OSD_TOTAL_SIZE, PROT_READ | PROT_WRITE,
                       MAP_SHARED, g_dma_buf_fd, 0);
    if (g_osd_vaddr == MAP_FAILED || !g_osd_vaddr) {
        fprintf(stderr, "[ak_osd] mmap failed: errno=%d (%s)\n",
                errno, strerror(errno));
        fflush(stderr);
        g_osd_vaddr = NULL;
        osd_release();
        return -1;
    }
    printf("[ak_osd] OSD DMA mmap success: vaddr=%p len=%u\n",
           g_osd_vaddr, (unsigned)OSD_TOTAL_SIZE);
    fflush(stdout);

    /* Step 5: Initialize all 3 slice buffers with the timestamp */
    for (int s = 0; s < 3; s++) {
        uint8_t *slice = (uint8_t *)g_osd_vaddr + s * OSD_SLICE_SIZE;
        osd_draw_timestamp(slice);
    }

    /* Step 6: DMA-BUF cache sync before hardware activation */
    if (osd_dma_sync(g_dma_buf_fd, 0, OSD_TOTAL_SIZE) < 0) {
        fprintf(stderr, "[ak_osd] Initial DMA sync failed, aborting OSD activation\n");
        fflush(stderr);
        osd_release();
        return -1;
    }
    printf("[ak_osd] Timestamp drawn and DMA synced\n");
    fflush(stdout);

    /*
     * PROBE MODE EXIT:
     * If running in probe mode, we stop here. We have confirmed ION allocation,
     * exported dma-buf fd, mmap, drawing and sync. We safely release memory
     * WITHOUT touching the ISP/PP hardware, and allow RTSP streaming to proceed.
     */
    if (is_probe_mode) {
        printf("[ak_osd] PROBE MODE SUCCESS: DMA pipeline verified cleanly!\n");
        printf("[ak_osd] PROBE MODE: Releasing buffers without touching hardware PP.\n");
        fflush(stdout);
        osd_release();
        return 0;
    }

    /* Step 7: Program hardware palette (0x4005490a) */
    struct ak_osd_palette_req pal_req;
    memset(&pal_req, 0, sizeof(pal_req));
    pal_req.cmd             = ISP_SUB_CMD_OSD_PALETTE;
    static const uint32_t stock_palette[16] = {
        0x00000000, 0xFFFF7F7F, 0xFF007F7F, 0xFF266AC0,
        0xFF71408A, 0xFF4B554A, 0xFF599540, 0xFF0EC075,
        0xFF34AAB5, 0xFF786085, 0xFF2C8AA0, 0xFF68D535,
        0xFF34AA5A, 0xFF43E9AB, 0xFF4B55A5, 0xFF008080
    };

    memcpy(pal_req.colors, stock_palette, sizeof(stock_palette));
    pal_req.table_type      = 0;                             /* 0 = OSD palette */

    ret = isp_tunnel(ISP_INNER_OSD_USER_PARAMS, &pal_req);
    printf("[ak_osd] ISP_SUB_CMD_OSD_PALETTE (0x4005490a): ret=%d errno=%d (%s)\n",
           ret, (ret < 0 ? errno : 0), (ret < 0 ? strerror(errno) : "OK"));
    fflush(stdout);

    if (ret < 0) {
        fprintf(stderr, "[ak_osd] Failed to program OSD palette\n");
        fflush(stderr);
        osd_release();
        return -1;
    }

    /* Step 8: Configure OSD Region 0 on Channel 0 (0x40045003) */
    struct ak_osd_ctrl_req ctrl_req;
    memset(&ctrl_req, 0, sizeof(ctrl_req));
    ctrl_req.cmd            = ISP_SUB_CMD_OSD_CTRL;
    ctrl_req.channel_id     = 0;                /* Main 1080p channel */
    ctrl_req.region_id      = 0;                /* Region 0 */
    ctrl_req.enable         = 1;                /* Enable display */
    ctrl_req.total_buf_size = OSD_TOTAL_SIZE;   /* 15360 (kernel divides by 3) */
    ctrl_req.start_x        = OSD_POS_X;        /* 32 */
    ctrl_req.start_y        = OSD_POS_Y;        /* 32 */
    ctrl_req.width          = OSD_WIDTH;        /* 320 */
    ctrl_req.height         = OSD_HEIGHT;       /* 32 */
    ctrl_req.alpha          = OSD_ALPHA_GLOBAL; /* Alpha 2 observed in stock firmware */
    ctrl_req.color_format   = OSD_BPP_MODE;     /* 2 = 4-bpp */
    ctrl_req.paddr         = g_osd_paddr;      /* Physical base of DMA allocation */
    ctrl_req.vaddr         = (uint32_t)(uintptr_t)g_osd_vaddr; /* User-space virtual base of DMA allocation */

    ret = isp_tunnel(ISP_INNER_OSD_USER_PARAMS, &ctrl_req);
    printf("[ak_osd] ISP_SUB_CMD_OSD_CTRL (0x40045003): ret=%d errno=%d (%s)\n",
           ret, (ret < 0 ? errno : 0), (ret < 0 ? strerror(errno) : "OK"));
    fflush(stdout);

    if (ret < 0) {
        fprintf(stderr, "[ak_osd] Failed to configure OSD region 0\n");
        fflush(stderr);
        /*
         * Safety barrier: hardware may have partially recorded paddr.
         * Mark referenced, attempt disable, but DO NOT free memory immediately while VI runs.
         * Retaining the DMA allocation in RAM prevents the kernel from touching freed memory.
         */
        g_osd_hw_referenced = 1;
        osd_disable();
        fprintf(stderr, "[ak_osd] Region disabled, DMA memory kept allocated until full pipeline stop for safety.\n");
        fflush(stderr);
        return -1;
    }

    /* SET_CTRL returned successfully; hardware state not yet verified */
    g_osd_hw_referenced = 1;
    g_osd_hw_active     = 1;


    /* Step 9: Submit initial buffer using stock SET_BUF layout. */
    struct ak_osd_ctrl_req buf_req = ctrl_req;

    buf_req.cmd            = ISP_SUB_CMD_OSD_BUF;
    buf_req.total_buf_size = OSD_SLICE_SIZE;
    buf_req.paddr          = g_osd_paddr;
    buf_req.vaddr          = (uint32_t)(uintptr_t)g_osd_vaddr;

    ret = isp_tunnel(ISP_INNER_OSD_USER_PARAMS, &buf_req);

    printf("[ak_osd] Initial SET_BUF: ret=%d size=%u\n",
           ret, (unsigned)buf_req.total_buf_size);
    fflush(stdout);

    if (ret != 0) {
        osd_disable();
        return -1;
    }

    /* Step 10: Enable periodic timestamp refresh. */
    g_osd_ctrl = ctrl_req;
    g_osd_last_paddr = g_osd_paddr;
    g_osd_last_tick = -1;
    g_osd_refresh_failed = 0;

    printf("[ak_osd] Dynamic timestamp enabled (1 Hz)\n");
    fflush(stdout);

    printf("[ak_osd] OSD configuration submitted successfully (320x32 @ %d,%d, paddr=0x%08x)\n",
           OSD_POS_X, OSD_POS_Y, g_osd_paddr);
    fflush(stdout);
    return 0;
}

int osd_disable(void)
{
    /* If hardware was never referenced, nothing to disable */
    if (!g_osd_hw_referenced && !g_osd_hw_active) {
        return 0;
    }

    printf("[ak_osd] Disabling hardware OSD region...\n");
    fflush(stdout);

    /*
     * Build disable request matching anyka_ipc stock firmware behavior
     * (set_osd_to_isp @ 0x11e8c0..0x11e8dc):
     * Retain valid dimensions, geometry and physical addresses with enable=0 and alpha=0,
     * preventing any division-by-zero or wild pointer evaluations in kernel node_pp_set_osd_ctrl.
     */
    struct ak_osd_ctrl_req disable_req;
    memset(&disable_req, 0, sizeof(disable_req));
    disable_req.cmd            = ISP_SUB_CMD_OSD_CTRL;
    disable_req.channel_id     = 0;
    disable_req.region_id      = 0;
    disable_req.enable         = 0;                /* Disable overlay bit */
    disable_req.total_buf_size = OSD_TOTAL_SIZE;   /* Preserve valid size */
    disable_req.start_x        = OSD_POS_X;        /* Preserve valid geometry */
    disable_req.start_y        = OSD_POS_Y;
    disable_req.width          = OSD_WIDTH;
    disable_req.height         = OSD_HEIGHT;
    disable_req.alpha          = 0;                /* Alpha = 0 */
    disable_req.color_format   = OSD_BPP_MODE;
    disable_req.paddr         = g_osd_paddr;      /* Preserve valid paddr */
    disable_req.vaddr         = (uint32_t)(uintptr_t)g_osd_vaddr;

    int ret = isp_tunnel(ISP_INNER_OSD_USER_PARAMS, &disable_req);
    printf("[ak_osd] Disable OSD region ret=%d errno=%d\n",
           ret, (ret < 0 ? errno : 0));
    fflush(stdout);

    if (ret == 0) {
        g_osd_hw_active = 0;
        /*
         * Note: g_osd_hw_referenced remains 1 until close_devices confirms
         * that VI capture has stopped (STREAMOFF) and in-flight DMA has drained.
         */
        return 0;
    }

    fprintf(stderr, "[ak_osd] WARNING: osd_disable failed! Hardware may still reference DMA memory.\n");
    fflush(stderr);
    return -1;
}

void osd_confirm_idle(void)
{
    g_osd_hw_referenced = 0;
    g_osd_hw_active     = 0;
    printf("[ak_osd] Hardware confirmed idle (DMA barrier cleared)\n");
    fflush(stdout);
}

void osd_release(void)
{
    if (!g_ion_allocated) {
        return;
    }

    /*
     * CRITICAL SAFETY BARRIER:
     * Never release memory if the hardware PP block may still be reading it.
     */
    if (g_osd_hw_referenced) {
        fprintf(stderr, "[ak_osd] CRITICAL SAFETY: DMA memory is still referenced by hardware!\n"
                        "[ak_osd] Refusing to free DMA buffer (paddr=0x%08x) to prevent kernel crash.\n",
                g_osd_paddr);
        fflush(stderr);
        return;
    }

    printf("[ak_osd] Releasing OSD DMA resources...\n");
    fflush(stdout);

    /* 1. Unmap virtual address */
    if (g_osd_vaddr) {
        munmap(g_osd_vaddr, OSD_TOTAL_SIZE);
        g_osd_vaddr = NULL;
        printf("[ak_osd] Unmapped virtual memory\n");
        fflush(stdout);
    }

    /* 2. Close exported dma-buf fd */
    if (g_dma_buf_fd >= 0) {
        close(g_dma_buf_fd);
        g_dma_buf_fd = -1;
        printf("[ak_osd] Closed dma-buf fd\n");
        fflush(stdout);
    }

    /* 3. Free ION handle using explicit g_ion_allocated tracking */
    if (g_ion_fd >= 0 && g_ion_allocated) {
        struct ak_ion_handle_data free_data;
        memset(&free_data, 0, sizeof(free_data));
        free_data.handle = g_ion_handle;
        int ret = ioctl(g_ion_fd, ION_IOC_FREE, &free_data);
        printf("[ak_osd] ION_IOC_FREE handle=%d ret=%d errno=%d\n",
               g_ion_handle, ret, (ret < 0 ? errno : 0));
        fflush(stdout);
        g_ion_handle = 0;
    }

    /* 4. Close /dev/ion */
    if (g_ion_fd >= 0) {
        close(g_ion_fd);
        g_ion_fd = -1;
        printf("[ak_osd] Closed %s\n", DEV_ION);
        fflush(stdout);
    }

    g_ion_allocated = 0;
    g_osd_paddr     = 0;
    printf("[ak_osd] OSD DMA release complete\n");
    fflush(stdout);
}
