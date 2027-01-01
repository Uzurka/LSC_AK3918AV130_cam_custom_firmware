#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <inttypes.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "isp.h"

/* -------------------------------------------------------------------------
 * ISP sensor init — parse /tmp/sensor_isp.conf, program GC20C3 via I2C
 *
 * Two-step init:
 *  Step A — Sensor register table: parse the conf file, extract the sensor
 *            section, send ioctl 0x40085301 to /dev/v4l-subdev0.
 *            Without this the GC20C3 won't produce frames.
 *
 *  Step B — ISP image pipeline (24 modules, 0x00..0x17): implemented in
 *            isp_pipeline_init() below. Called after this function.
 *
 * First-test shortcut: run while anyka_ipc has already initialized the ISP
 * (factory RTSP mode), then kill it. ISP hardware registers persist in silicon
 * so isp_pipeline_init() can be skipped on that path.
 * ------------------------------------------------------------------------- */
int isp_load_sensor_conf(void)
{
    int i, ret = -1;
    uint16_t hdr[2];
    void *reg_table = NULL;

    FILE *f = fopen("/tmp/sensor_isp.conf", "rb");
    if (!f) { perror("isp: fopen /tmp/sensor_isp.conf"); return -1; }

    /* skip 512-byte text header (one subfile, mode=0) */
    if (fseek(f, ISP_CONF_HEADER_SIZE, SEEK_SET) != 0) {
        perror("isp: fseek"); goto out;
    }

    /* scan 24 ISP pipeline module blocks to reach the sensor section */
    for (i = 0; i < ISP_MODULE_COUNT; i++) {
        if (fread(hdr, sizeof(uint16_t), 2, f) != 2) {
            fprintf(stderr, "isp: short read at module %d\n", i); goto out;
        }
        /* hdr[0]=module_id (== i), hdr[1]=total block size including this 4-byte header */
        if (hdr[0] != i || hdr[1] < 4) {
            fprintf(stderr, "isp: bad module header %d: id=%u size=%u\n", i, hdr[0], hdr[1]);
            goto out;
        }
        if (fseek(f, hdr[1] - 4, SEEK_CUR) != 0) { goto out; }
    }

    /* sensor section: [u16 0x1c][u16 data_len][data_len bytes: 4-byte I2C reg entries] */
    if (fread(hdr, sizeof(uint16_t), 2, f) != 2 || hdr[0] != ISP_SENSOR_SECTION_ID) {
        fprintf(stderr, "isp: bad sensor section magic 0x%04x\n", hdr[0]); goto out;
    }

    reg_table = malloc(hdr[1]);
    if (!reg_table) { perror("isp: malloc sensor regs"); goto out; }

    if (fread(reg_table, 1, hdr[1], f) != hdr[1]) {
        perror("isp: fread sensor regs"); goto out;
    }

    struct isp_sensor_conf conf = {
        .reg_count = (uint32_t)hdr[1] >> 2,
        .reg_table = (uint32_t)(uintptr_t)reg_table,
    };
    ret = ioctl(g_subdev, ISP_SENSOR_INIT_IOCTL, &conf);
    if (ret < 0) perror("ISP_SENSOR_INIT_IOCTL");
    else printf("[ak_rtsp] GC20C3 sensor programmed: %u regs\n", conf.reg_count);

out:
    free(reg_table);
    fclose(f);
    return ret;
}

/* -------------------------------------------------------------------------
 * ISP image pipeline init — send all 24 module calibration blocks from
 * /tmp/sensor_isp.conf to the ISP hardware via the tunnel ioctl.
 *
 * File layout (starting at byte 512, after the text header):
 *   24 × [u16 module_id][u16 total_block_size][payload...]
 *   total_block_size includes the 4-byte [id][size] header itself.
 *
 * All payloads go through ioctl(isp_fd, ISP_IOCTL_CMD, isp_cmd_wrapper) with
 * the inner_cmd from ISP_INNER_* and payload pointing to block+4 (skipping the
 * 4-byte [id][size] header). Multi-call modules (0x03, 0x0b, 0x13, 0x14) send
 * additional calls at fixed byte offsets within the same block — these offsets
 * were confirmed from isp_set_attr decompilation in anyka_ipc.
 *
 * Reversed from:
 *   isp_module_init    @ 0x00129920 (24-module dispatch loop)
 *   AK_ISP_set_*_attr  @ 0x001456c8..0x00146280 (one function per inner cmd)
 * ------------------------------------------------------------------------- */
static const int g_isp_single_cmd[24] = {
    ISP_INNER_BLC,        /* 0x00 */
    ISP_INNER_LSC,        /* 0x01 */
    ISP_INNER_RAW_LUT,    /* 0x02 */
    0,                    /* 0x03 — NR, handled separately */
    ISP_INNER_3D_NR,      /* 0x04 */
    ISP_INNER_GB,         /* 0x05 */
    ISP_INNER_DEMO,       /* 0x06 */
    ISP_INNER_RGB_GAMMA,  /* 0x07 */
    ISP_INNER_CCM,        /* 0x08 */
    ISP_INNER_FCS,        /* 0x09 */
    ISP_INNER_WDR,        /* 0x0a */
    0,                    /* 0x0b — Sharp, handled separately */
    ISP_INNER_SATURATION, /* 0x0c */
    ISP_INNER_CONTRAST,   /* 0x0d */
    ISP_INNER_RGB2YUV,    /* 0x0e */
    ISP_INNER_EFFECT,     /* 0x0f */
    ISP_INNER_DPC,        /* 0x10 */
    ISP_INNER_LCE,        /* 0x11 */
    ISP_INNER_AF,         /* 0x12 */
    0,                    /* 0x13 — AWB, handled separately */
    0,                    /* 0x14 — AE,  handled separately */
    ISP_INNER_MISC,       /* 0x15 */
    ISP_INNER_Y_GAMMA,    /* 0x16 */
    ISP_INNER_HUE,        /* 0x17 */
};

/* Send all 24 module blocks starting at the file's CURRENT position (caller
 * has already seeked past whatever 512-byte subfile header precedes this
 * module-data region — day and night subfiles share this exact layout, see
 * isp_pipeline_init()/isp_pipeline_init_night()). Factored out so both
 * day and night loading share one implementation instead of two
 * hand-copied ones that could drift apart. On success, the file position
 * is left immediately after the 24th module (i.e. at the sensor-register
 * section's own [u16 0x1c][u16 len] header) so a caller can keep parsing
 * from there (e.g. to locate a subsequent subfile). */

/* Serialize quality diagnostics / WB writes with profile reloads, not the
 * per-frame AE polling path. Keep the existing ISP file descriptor throughout:
 * a second open/close of isp-param-0 can affect the driver/DMA lifecycle. */
static pthread_mutex_t g_quality_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_quality_ready;
static int g_quality_profile = -1;
static int g_day_awb_auto = 1;
static int isp_apply_day_wb_unlocked(int auto_mode);
static void meter_restore_before_exposure_unlocked(void);
static enum isp_meter_mode g_meter_mode = ISP_METER_STOCK;
static int g_meter_touched; /* Only restore a mask we attempted to write. */
static int g_meter_cal_verified;
#define AE_EXPOSURE_BYTES 0x720U
/* Four public exposure words (0x1c + word index * 4). Never change
 * exp_time_min, gain limits, exp_step or the calibration tables. */
static const unsigned g_ae_offsets[ISP_AE_FIELDS] = {28, 64, 68, 72};
static uint32_t g_ae_stock[ISP_AE_FIELDS], g_ae_requested[ISP_AE_FIELDS];
static uint32_t g_ae_stock_min, g_ae_stock_step;
static int g_ae_stock_valid, g_ae_fps_ready, g_ae_unknown;

#define AE_GRID_INDEX_OFF 296U
#define AE_ZONE_COLS 16U
#define AE_ZONE_ROWS 8U
#define AE_ZONE_COUNT (AE_ZONE_COLS * AE_ZONE_ROWS)
#define AE_ZWEIGHT_BYTES ((AE_ZONE_COUNT + 1U) * 2U)
#define AE_GRID_BYTES (4U + AE_ZONE_COUNT * 2U)
#define AE_DAY_GRID_HASH UINT32_C(0xa5dc3ff5)
#define AE_CENTER_BLEND 4U


/* Selected once before any device or thread starts. */
void isp_set_day_awb_policy(int auto_mode)
{
    g_day_awb_auto = auto_mode != 0;
}
#define WB_BYTES 2016U
#define AWB_TABLE_OFFSET 24U
#define WDR_BYTES 16936U
#define LCE_BYTES 1500U
#define Y_GAMMA_BYTES 302U
#define Y_GAMMA_POINTS 129U
#define Y_GAMMA_FLAG_OFF 290U
#define QUALITY_MAX_BYTES WDR_BYTES
static void *g_nr3_map = MAP_FAILED;
static size_t g_nr3_map_len;
static size_t g_nr3_page_len;
static int g_nr3_verified;

struct quality_block {
    const char *name;
    uint32_t set_cmd, get_cmd;
    size_t size;
    uint32_t expected;
    int sent;
};
static struct quality_block g_quality_blocks[] = {
    {"WB",        ISP_INNER_WB,        ISP_INNER_GET_WB,          WB_BYTES, 0, 0},
    {"AWB_EX",    ISP_INNER_AWB_EX,    ISP_INNER_GET_AWB_EX,      5124, 0, 0},
    {"AWB_CALIB", ISP_INNER_AWB_CALIB, ISP_INNER_GET_AWB_CALIB,      64, 0, 0},
    {"NR1",       ISP_INNER_NR1,       ISP_INNER_GET_NR1,         3064, 0, 0},
    {"NR2",       ISP_INNER_NR2,       ISP_INNER_GET_NR2,          992, 0, 0},
    {"UVNR",      ISP_INNER_UVNR,      ISP_INNER_GET_UVNR,         720, 0, 0},
    {"3DNR",      ISP_INNER_3D_NR,     ISP_INNER_GET_3D_NR,       7180, 0, 0},
};
#define QUALITY_BLOCKS (sizeof(g_quality_blocks)/sizeof(g_quality_blocks[0]))

static uint32_t quality_hash(const uint8_t *p, size_t n)
{
    uint32_t h = UINT32_C(2166136261);
    while (n--) { h ^= *p++; h *= UINT32_C(16777619); }
    return h;
}

static size_t quality_nonzero(const uint8_t *p, size_t n)
{
    size_t count = 0;
    while (n--) if (*p++) ++count;
    return count;
}

/* Read-only instrumentation of the existing tone/contrast SETs. These are
 * calibration-file bytes presented to the ioctl, not driver readback.
 * Never infer their on/off state from a nonzero payload or a successful
 * SET. Driver readback below is also cached attributes, not hardware. */
#define TONE_PREFIX_BYTES 32U
struct tone_calibration {
    const char *name;
    uint32_t cmd;
    size_t size, nonzero;
    uint32_t hash;
    int sent, result, error;
    uint8_t prefix[TONE_PREFIX_BYTES];
};
static struct tone_calibration g_tone_cal[] = {
    {.name = "WDR_CFG", .cmd = ISP_INNER_WDR},
    {.name = "LCE_CFG", .cmd = ISP_INNER_LCE},
    {.name = "RGB_GAMMA_CFG", .cmd = ISP_INNER_RGB_GAMMA},
    {.name = "Y_GAMMA_CFG", .cmd = ISP_INNER_Y_GAMMA},
    {.name = "CONTRAST_CFG", .cmd = ISP_INNER_CONTRAST},
};
#define TONE_CAL_COUNT (sizeof(g_tone_cal) / sizeof(g_tone_cal[0]))

/* Observed GC20C3 layout, with exact known day calibration fingerprints.
 * Retain immutable calibration bytes for byte-for-byte restoration, not
 * vendor payload constants. All access under the existing quality lock. */
static uint8_t g_wdr_baseline[WDR_BYTES], g_lce_baseline[LCE_BYTES];
static uint8_t g_y_gamma_baseline[Y_GAMMA_BYTES];
struct tone_spec {
    const char *name;
    uint32_t set_cmd, get_cmd;
    size_t bytes, stride, flag_a, flag_b;
    uint32_t day_hash;
    uint8_t *baseline;
    int baseline_valid;
    enum isp_tone_override override;
};
static struct tone_spec g_tone_specs[] = {
    [ISP_TONE_WDR] = {
        "WDR_GET", ISP_INNER_WDR, ISP_INNER_GET_WDR,
        WDR_BYTES, 996, 4, 988, UINT32_C(0xf8ecb136),
        g_wdr_baseline, 0, ISP_TONE_STOCK
    },
    [ISP_TONE_LCE] = {
        "LCE_GET", ISP_INNER_LCE, ISP_INNER_GET_LCE,
        LCE_BYTES, 88, 0, 2, UINT32_C(0xa6d2bd38),
        g_lce_baseline, 0, ISP_TONE_STOCK
    },
    [ISP_TONE_Y_GAMMA] = {
        "Y_GAMMA_GET", ISP_INNER_Y_GAMMA, ISP_INNER_GET_Y_GAMMA,
        Y_GAMMA_BYTES, 0, Y_GAMMA_FLAG_OFF, 0, UINT32_C(0xffde0292),
        g_y_gamma_baseline, 0, ISP_TONE_STOCK
    },
};
#define TONE_SPEC_COUNT (sizeof(g_tone_specs) / sizeof(g_tone_specs[0]))

static const char *tone_override_name(enum isp_tone_override value)
{
    switch (value) {
    case ISP_TONE_STOCK: return "stock";
    case ISP_TONE_ON: return "on";
    case ISP_TONE_OFF: return "off";
    default: return "unknown";
    }
}

static struct tone_calibration *tone_find(uint32_t cmd)
{
    for (size_t i = 0; i < TONE_CAL_COUNT; ++i)
        if (g_tone_cal[i].cmd == cmd) return &g_tone_cal[i];
    return NULL;
}

static void tone_reset(void)
{
    for (size_t i = 0; i < TONE_SPEC_COUNT; ++i) {
        g_tone_specs[i].baseline_valid = 0;
        g_tone_specs[i].override = ISP_TONE_STOCK;
    }
    for (size_t i = 0; i < TONE_CAL_COUNT; ++i) {
        struct tone_calibration *t = &g_tone_cal[i];
        t->size = t->nonzero = 0;
        t->hash = 0;
        t->sent = t->result = t->error = 0;
        memset(t->prefix, 0, sizeof(t->prefix));
    }
}

static void tone_capture(struct tone_calibration *t, const uint8_t *p, size_t n)
{
    t->size = n;
    t->nonzero = quality_nonzero(p, n);
    t->hash = quality_hash(p, n);
    memset(t->prefix, 0, sizeof(t->prefix));
    memcpy(t->prefix, p, n < sizeof(t->prefix) ? n : sizeof(t->prefix));
    for (size_t i = 0; i < TONE_SPEC_COUNT; ++i) {
        struct tone_spec *spec = &g_tone_specs[i];
        if (spec->set_cmd != t->cmd) continue;
        spec->baseline_valid = n == spec->bytes;
        if (spec->baseline_valid) memcpy(spec->baseline, p, n);
    }
}

static uint32_t quality_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint16_t quality_u16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void quality_put32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, sizeof(v));
}

static void quality_put16(uint8_t *p, uint16_t v)
{
    memcpy(p, &v, sizeof(v));
}

static void ae_cal_reset_unlocked(void)
{
    memset(g_ae_requested, 0, sizeof(g_ae_requested));
    g_ae_stock_valid = g_ae_fps_ready = g_ae_unknown = 0;
}

static void ae_cal_capture_unlocked(const uint8_t *p, int sent)
{
    for (unsigned i = 0; i < ISP_AE_FIELDS; ++i)
        g_ae_stock[i] = quality_u32(p + g_ae_offsets[i]);
    g_ae_stock_min = quality_u32(p + 32);
    g_ae_stock_step = quality_u32(p + 60);
    g_ae_stock_valid = sent && g_ae_stock_min > 0 &&
        g_ae_stock[ISP_AE_EXP_MAX] >= g_ae_stock_min &&
        g_ae_stock_step > 0 &&
        g_ae_stock[ISP_AE_EXP_MAX] >= g_ae_stock_step;
}

static struct quality_block *quality_find(uint32_t cmd)
{
    for (size_t i = 0; i < QUALITY_BLOCKS; ++i)
        if (g_quality_blocks[i].set_cmd == cmd) return &g_quality_blocks[i];
    return NULL;
}

/* Last FRAME_RATE struct sent from the conf (see isp.h). */
static uint32_t g_conf_frame_rate[6];

uint32_t isp_conf_fps(void) { return g_conf_frame_rate[0]; }

static int isp_send_modules(FILE *f, const char *log_prefix)
{
    int ret = 0;
    int mod;
    tone_reset();
    g_meter_cal_verified = 0;
    for (size_t i = 0; i < QUALITY_BLOCKS; ++i)
        g_quality_blocks[i].sent = 0;
    for (mod = 0; mod < ISP_MODULE_COUNT; mod++) {
        uint16_t hdr[2];
        if (fread(hdr, sizeof(uint16_t), 2, f) != 2) {
            fprintf(stderr, "%s: short read at module %d\n", log_prefix, mod);
            ret = -1; break;
        }
        if (hdr[0] != mod || hdr[1] < 4) {
            fprintf(stderr, "%s: bad block header mod %d id=%u size=%u\n",
                    log_prefix, mod, hdr[0], hdr[1]);
            ret = -1; break;
        }
        uint32_t block_size = hdr[1];
        uint8_t *block = malloc(block_size);
        if (!block) { perror("isp_send_modules: malloc"); ret = -1; break; }

        memcpy(block, hdr, 4);
        if ((uint32_t)fread(block + 4, 1, block_size - 4, f) != block_size - 4) {
            fprintf(stderr, "%s: short payload mod %d\n", log_prefix, mod);
            free(block); ret = -1; break;
        }

        struct isp_cmd_wrapper w;
        memset(&w, 0, sizeof(w));
        w.flag = 1;

#define ISP_SEND(cmd, off) do { \
    if (ret != 0) break; \
    struct quality_block *qb = quality_find((cmd)); \
    size_t payload_off = (off); \
    if (qb && (payload_off > block_size || qb->size > block_size - payload_off)) { \
        fprintf(stderr, "%s: mod 0x%02x truncated %s payload\n", log_prefix, mod, qb->name); \
        qb->sent = -1; \
        ret = -1; \
        break; \
    } \
    if ((uint32_t)(cmd) == ISP_INNER_EXPOSURE && \
        (payload_off > block_size || AE_EXPOSURE_BYTES > block_size - payload_off)) { \
        fprintf(stderr, "%s: truncated exposure payload\n", log_prefix); \
        ret = -1; break; \
    } \
    w.inner_cmd = (cmd); w.payload = block + payload_off; \
    struct tone_calibration *tc = tone_find((cmd)); \
    if (tc) tone_capture(tc, block + payload_off, block_size - payload_off); \
    if (((uint32_t)w.inner_cmd == ISP_INNER_WDR && block_size - payload_off < WDR_BYTES) || \
        ((uint32_t)w.inner_cmd == ISP_INNER_LCE && block_size - payload_off < LCE_BYTES) || \
        ((uint32_t)w.inner_cmd == ISP_INNER_Y_GAMMA && block_size - payload_off < Y_GAMMA_BYTES)) { \
        fprintf(stderr, "%s: truncated tone payload mod 0x%02x\n", log_prefix, mod); \
        tc->sent = 0; tc->result = -1; tc->error = EINVAL; \
        ret = -1; break; \
    } \
    int send_ret = ioctl(g_isp_fd, ISP_IOCTL_CMD, &w); \
    if ((uint32_t)(cmd) == ISP_INNER_EXPOSURE) \
        ae_cal_capture_unlocked(block + payload_off, send_ret == 0); \
    if ((uint32_t)(cmd) == ISP_INNER_EXPOSURE) \
        g_meter_cal_verified = send_ret == 0 && \
            quality_hash(block + payload_off + AE_GRID_INDEX_OFF, AE_GRID_BYTES) == AE_DAY_GRID_HASH; \
    if (tc) { \
        tc->sent = send_ret == 0 ? 1 : -1; \
        tc->result = send_ret; \
        tc->error = send_ret < 0 ? errno : 0; \
    } \
    if (send_ret < 0) \
        fprintf(stderr, "%s: mod 0x%02x cmd 0x%08x: %s\n", \
                log_prefix, mod, (cmd), strerror(errno)); \
    if (qb) { \
        qb->expected = quality_hash(block + payload_off, qb->size); \
        qb->sent = send_ret == 0 ? 1 : -1; \
    } \
} while (0)

        switch (mod) {
        case 0x03: /* NR: NR1@+4, NR2@+0xbfc, UVNR@+0xfdc */
            ISP_SEND(ISP_INNER_NR1,  4);
            ISP_SEND(ISP_INNER_NR2,  0xbfc);
            ISP_SEND(ISP_INNER_UVNR, 0xfdc);
            break;
        case 0x04: { /* 3DNR: on-disk calibration and driver ABI differ. */
            /* Stock isp_set_attr (6.2802.78.158, 0x12de7c) clears an
             * entire 0x1c0c-byte driver struct, then copies 4+416+6656
             * bytes from the configuration (offsets +4, +8, +424).
             * These are contiguous; the final 104 bytes remain zero.
             * The old direct pass read 104 bytes beyond the block, and
             * the first test's guard incorrectly aborted on the valid
             * 0x1ba8-byte on-disk block. Reproduce the conversion before
             * hashing or issuing the ioctl. Never read past the block. */
            enum { NR3_CONF_BYTES = 7076, NR3_DRIVER_BYTES = 7180 };
            if (block_size == 4 + NR3_CONF_BYTES) {
                uint8_t payload[NR3_DRIVER_BYTES] = {0};
                memcpy(payload, block + 4, NR3_CONF_BYTES);
                struct quality_block *qb = quality_find(ISP_INNER_3D_NR);
                w.inner_cmd = ISP_INNER_3D_NR;
                w.payload = payload;
                qb->expected = quality_hash(payload, sizeof(payload));
                int send_ret = ioctl(g_isp_fd, ISP_IOCTL_CMD, &w);
                qb->sent = send_ret == 0 ? 1 : -1;
                if (send_ret < 0)
                    fprintf(stderr, "%s: 3DNR converted SET: %s\n",
                            log_prefix, strerror(errno));
                else
                    printf("[ak_rtsp] %s: 3DNR calibration converted %u -> %u bytes\n",
                           log_prefix, (unsigned)NR3_CONF_BYTES,
                           (unsigned)NR3_DRIVER_BYTES);
            } else if (block_size == 4 + NR3_DRIVER_BYTES) {
                ISP_SEND(ISP_INNER_3D_NR, 4);
            } else {
                fprintf(stderr, "%s: unsupported 3DNR calibration size %u\n",
                        log_prefix, block_size);
                quality_find(ISP_INNER_3D_NR)->sent = -1;
                ret = -1;
            }
            break;
        }
        case 0x0b: /* Sharp: SHARP@+4, SHARP_EX@+0xb5fc */
            ISP_SEND(ISP_INNER_SHARP,    4);
            ISP_SEND(ISP_INNER_SHARP_EX, 0xb5fc);
            break;
        case 0x13: /* AWB: WB@+4, AWB_EX@+0x7e4, AWB_CALIB@+0x1be8 */
            ISP_SEND(ISP_INNER_WB,        4);
            ISP_SEND(ISP_INNER_AWB_EX,    0x7e4);
            ISP_SEND(ISP_INNER_AWB_CALIB, 0x1be8);
            break;
        case 0x14: /* AE: EXPOSURE@+4, FRAME_RATE@+0x724 (24 bytes) */
            ISP_SEND(ISP_INNER_EXPOSURE,   4);
            ISP_SEND(ISP_INNER_FRAME_RATE, 0x724);
            if (block_size >= 0x724 + sizeof(g_conf_frame_rate)) {
                memcpy(g_conf_frame_rate, block + 0x724, sizeof(g_conf_frame_rate));
                printf("[ak_rtsp] %s: AE frame rate from conf: "
                       "%u fps/%u lines -> %u fps/%u lines (gain %u/%u)\n",
                       log_prefix,
                       g_conf_frame_rate[0], g_conf_frame_rate[1],
                       g_conf_frame_rate[3], g_conf_frame_rate[4],
                       g_conf_frame_rate[2], g_conf_frame_rate[5]);
            }
            break;
        default:
            ISP_SEND(g_isp_single_cmd[mod], 4);
            break;
        }

#undef ISP_SEND
        free(block);
        if (ret != 0) break;
    }
    return (ret == 0) ? mod : -1;
}

static int isp_pipeline_init_unlocked(void)
{
    tone_reset();
    FILE *f = fopen(SENSOR_ISP_CONF, "rb");
    if (!f) { perror("isp_pipeline: fopen"); return -1; }

    if (fseek(f, ISP_CONF_HEADER_SIZE, SEEK_SET) != 0) {
        perror("isp_pipeline: fseek"); fclose(f); return -1;
    }

    int mods_sent = isp_send_modules(f, "isp_pipeline");
    fclose(f);
    if (mods_sent < 0) return -1;
    printf("[ak_rtsp] ISP pipeline init OK (%d modules)\n", mods_sent);
    return 0;
}

/* Skip forward over one already-loaded subfile's module data + sensor
 * register section, landing the file position at the START of whatever
 * follows (either EOF or the next subfile's own 512-byte header). Does not
 * send anything — pure bookkeeping, used to locate the night subfile within
 * sensor_isp.conf without hardcoding a byte offset (module/register sizes
 * are read from the file itself, so this stays correct even if a firmware
 * update changes any module's calibration data size). */
static int isp_skip_subfile_data(FILE *f)
{
    for (int mod = 0; mod < ISP_MODULE_COUNT; mod++) {
        uint16_t hdr[2];
        if (fread(hdr, sizeof(uint16_t), 2, f) != 2) return -1;
        if (hdr[0] != mod || hdr[1] < 4) return -1;
        if (fseek(f, hdr[1] - 4, SEEK_CUR) != 0) return -1;
    }
    uint16_t reg_hdr[2];
    if (fread(reg_hdr, sizeof(uint16_t), 2, f) != 2) return -1;
    if (reg_hdr[0] != 0x1c) return -1;
    if (fseek(f, reg_hdr[1], SEEK_CUR) != 0) return -1;
    return 0;
}

/* Night ISP pipeline init — sensor_isp.conf (isp_gc20c3.conf on the camera)
 * is not a single profile: it's 1-5 concatenated "subfiles", each a
 * 512-byte header (declaring, among other things, a `mode` byte at header
 * offset 31: 0=day, 1=night, 2..4=usr_define_1..3) followed by the exact
 * same 24-module + sensor-register-section layout isp_pipeline_init()
 * already parses for day. Confirmed by walking the real on-camera
 * isp_gc20c3.conf byte-for-byte (2026-07-05): subfile 1 at offset 0 has
 * mode=0 dated 2025-12-9; subfile 2 at offset 94156 has **mode=1, dated
 * 2025-11-10** — a completely separate, real night calibration (different
 * WDR/NR/gamma/CCM/sharpness tables, not just different WB/exposure) that
 * anyka_ipc's own isp_switch()/isp_switch_mode() load and apply via
 * isp_cfg_file_load() when switching modes, and that `ak_rtsp` had never
 * read before this — `night.c` only ever replicated 3 fields (IR-cut,
 * frame-rate/VTS, WB gains) because that's all Ghidra's isp_switch_mode
 * trace had turned up; the actual per-mode *data* this whole time was
 * sitting in the same file `isp_pipeline_init()` already opens, just past
 * the day subfile's data.
 *
 * This walks forward from the day subfile (module data + sensor-register
 * section, sizes read from the file itself, not hardcoded) to find the
 * next subfile's header, validates its `mode` byte is really 1, then sends
 * its 24 modules the same way isp_pipeline_init() does for day. Does NOT
 * reprogram the sensor's own I2C register table (isp_load_sensor_conf()) —
 * the day and night subfiles share the same sensor_id and there's no
 * evidence anyka_ipc reprograms sensor registers on a day/night switch,
 * only the ISP-side calibration. */
static int isp_pipeline_init_night_unlocked(void)
{
    tone_reset();
    FILE *f = fopen(SENSOR_ISP_CONF, "rb");
    if (!f) { perror("isp_pipeline_night: fopen"); return -1; }

    if (fseek(f, ISP_CONF_HEADER_SIZE, SEEK_SET) != 0) {
        perror("isp_pipeline_night: fseek"); fclose(f); return -1;
    }
    if (isp_skip_subfile_data(f) != 0) {
        fprintf(stderr, "isp_pipeline_night: failed walking past day subfile\n");
        fclose(f); return -1;
    }

    long subfile2_off = ftell(f);
    uint8_t header[ISP_CONF_HEADER_SIZE];
    if (fread(header, 1, sizeof(header), f) != sizeof(header)) {
        fprintf(stderr, "isp_pipeline_night: no second subfile in %s (mode=1/night not present)\n",
                SENSOR_ISP_CONF);
        fclose(f); return -1;
    }
    uint32_t main_version = *(uint32_t *)(header + 0);
    uint8_t  mode         = header[31];
    if (main_version != 7 || mode != 1) {
        fprintf(stderr, "isp_pipeline_night: subfile at offset %ld has main_version=%u mode=%u, "
                "expected version=7 mode=1 — refusing to send unverified data\n",
                subfile2_off, main_version, mode);
        fclose(f); return -1;
    }

    int mods_sent = isp_send_modules(f, "isp_pipeline_night");
    fclose(f);
    if (mods_sent < 0) return -1;
    printf("[ak_rtsp] ISP NIGHT pipeline init OK (%d modules, subfile offset %ld)\n",
           mods_sent, subfile2_off);
    return 0;
}

int isp_pipeline_init(void)
{
    pthread_mutex_lock(&g_quality_lock);
    meter_restore_before_exposure_unlocked();
    ae_cal_reset_unlocked();
    int ret = isp_pipeline_init_unlocked();
    g_quality_profile = ret == 0 ? 0 : -1;
    if (ret == 0) {
        if (isp_apply_day_wb_unlocked(g_day_awb_auto) != 0)
            fprintf(stderr, "[isp] day WB policy not verified: %s\n", strerror(errno));
        else
            printf("[isp] day WB policy verified (%s)\n", g_day_awb_auto ? "auto" : "manual");
    }
    pthread_mutex_unlock(&g_quality_lock);
    return ret;
}

int isp_pipeline_init_night(void)
{
    pthread_mutex_lock(&g_quality_lock);
    meter_restore_before_exposure_unlocked();
    ae_cal_reset_unlocked();
    int ret = isp_pipeline_init_night_unlocked();
    g_quality_profile = ret == 0 ? 1 : -1;
    pthread_mutex_unlock(&g_quality_lock);
    return ret;
}

/* Re-apply AWB_EX (ISP_INNER_AWB_EX, 0x40044973) from sensor_isp.conf.
 *
 * AWB_EX payload is 5124 bytes (0x1404) at offset +0x7e4 within module 0x13's
 * block. Passing any smaller buffer (16 or 256 bytes) causes EFAULT because the
 * ISP kernel driver calls copy_from_user(dst, payload_ptr, 0x1404).
 *
 * Called from ae_setup() after isp_pipeline_init() has already sent it once.
 * We re-send here with the runtime AWB_EX values that anyka_ipc also re-applies
 * after WB init (ae_dump_3.log line 25). */
int isp_reapply_awb_ex(void)
{
    FILE *f = fopen(SENSOR_ISP_CONF, "rb");
    if (!f) { perror("isp_reapply_awb_ex: fopen"); return -1; }

    if (fseek(f, ISP_CONF_HEADER_SIZE, SEEK_SET) != 0) {
        perror("isp_reapply_awb_ex: fseek"); fclose(f); return -1;
    }

    int ret = -1;
    for (int mod = 0; mod < ISP_MODULE_COUNT; mod++) {
        uint16_t hdr[2];
        if (fread(hdr, sizeof(uint16_t), 2, f) != 2) break;
        if (hdr[0] != mod || hdr[1] < 4) break;
        uint32_t block_size = hdr[1];

        if (mod != 0x13) {
            fseek(f, block_size - 4, SEEK_CUR);
            continue;
        }

        /* Found module 0x13 (AWB). Load full block. */
        if (block_size < 0x7e4 + 0x1404) break;
        uint8_t *block = malloc(block_size);
        if (!block) { perror("isp_reapply_awb_ex: malloc"); break; }
        memcpy(block, hdr, 4);
        if ((uint32_t)fread(block + 4, 1, block_size - 4, f) != block_size - 4) {
            fprintf(stderr, "isp_reapply_awb_ex: short read\n");
            free(block); break;
        }

        struct isp_cmd_wrapper w;
        memset(&w, 0, sizeof(w));
        w.flag      = 1;
        w.inner_cmd = ISP_INNER_AWB_EX;
        w.payload   = block + 0x7e4;  /* AWB_EX at +0x7e4 within block */
        ret = ioctl(g_isp_fd, ISP_IOCTL_CMD, &w);
        if (ret < 0)
            fprintf(stderr, "isp_reapply_awb_ex: ioctl failed: %s\n", strerror(errno));
        else
            printf("[ae] AWB_EX OK (5124 bytes from sensor_isp.conf offset +0x7e4)\n");
        free(block);
        break;
    }

    fclose(f);
    return ret;
}

int isp_apply_conf_sensor_fps(void)
{
    pthread_mutex_lock(&g_quality_lock);
    uint32_t fps = g_conf_frame_rate[0];
    int ret = -1;
    g_ae_fps_ready = 0;
    if (fps != 0) {
        uint32_t payload[8] = { fps, 0, 0, fps };
        ret = isp_tunnel(ISP_INNER_SET_SENSOR_FPS, payload);
        g_ae_fps_ready = ret == 0;
    } else {
        errno = EINVAL;
    }
    int saved_errno = errno;
    pthread_mutex_unlock(&g_quality_lock);
    errno = saved_errno;
    return ret;
}

int isp_tunnel(uint32_t inner_cmd, void *payload)
{
    struct isp_cmd_wrapper w;
    memset(&w, 0, sizeof(w));
    w.flag      = 1;
    w.inner_cmd = inner_cmd;
    w.payload   = payload;
    /* The existing AE/brightness tuning can rewrite the base zone registers.
     * Serialize that SET with the experiment, restoring its cache first.
     * Profile loaders already hold this lock and use the direct ioctl. The
     * native per-frame GET path is left unchanged. */
    if (inner_cmd == ISP_INNER_SET_EXPOSURE) {
        pthread_mutex_lock(&g_quality_lock);
        meter_restore_before_exposure_unlocked();
        int ret = ioctl(g_isp_fd, ISP_IOCTL_CMD, &w);
        int saved_errno = errno;
        pthread_mutex_unlock(&g_quality_lock);
        errno = saved_errno;
        return ret;
    }
    return ioctl(g_isp_fd, ISP_IOCTL_CMD, &w);
}

/* Confirm the three DMA regions are present, contiguous and have the
 * exact sizes the inspected driver derives from the page-rounded VMA.
 * No dereference of the driver physical addresses or the mmap'ed pages. */
static int isp_3dnr_validate_ref(const uint32_t ref[6], size_t page_len)
{
    if (page_len == 0 || page_len > UINT32_MAX / 2U) return 0;
    uint64_t hi = (((uint64_t)page_len * 2U) * UINT64_C(0xaaaaaaab)) >> 32;
    uint32_t first = (uint32_t)((hi >> 3) << 2);
    uint32_t aux = (uint32_t)((hi >> 5) << 2);
    if (!first || !aux || (uint64_t)first + 2U * (uint64_t)aux > page_len ||
        !ref[0] || !ref[2] || !ref[4] ||
        ref[1] != first || ref[3] != aux || ref[5] != aux)
        return 0;
    return (uint64_t)ref[0] + first == ref[2] &&
           (uint64_t)ref[2] + aux == ref[4] &&
           (uint64_t)ref[4] + aux <= (uint64_t)UINT32_MAX + 1U;
}

/* Startup only: same existing ISP fd, same offset and mmap arguments as
 * AK_ISP_mmap. Stock isp_3D_NR_create's default allocation (when the
 * optional size override is zero) is w*h*3/2*5/4+64. The inspected
 * driver allocates ION memory and sets the three reference registers
 * during mmap itself. Do not initialize/inspect the mapped pages, nor
 * allocate while a stream is active: failure is not safe to ignore.
 * Restrict this experiment to the known GC20C3 1920x1080 pipeline. */
int isp_3dnr_prepare_experimental(void)
{
    uint32_t ref[6] = {0};
    uint32_t dims[2] = {ENC_WIDTH, ENC_HEIGHT};
    if (g_isp_fd < 0 || g_quality_ready || g_quality_profile != 0 ||
        g_nr3_map != MAP_FAILED || dims[0] != 1920 || dims[1] != 1080 ||
        quality_find(ISP_INNER_3D_NR)->sent != 1) {
        errno = EINVAL;
        return -1;
    }
    long page = sysconf(_SC_PAGESIZE);
    if (page != 4096) { errno = EINVAL; return -1; }
    size_t len = (size_t)dims[0] * dims[1] * 3 / 2 * 5 / 4 + 64;
    size_t page_len = (len + (size_t)page - 1) & ~((size_t)page - 1);

    if (isp_tunnel(ISP_INNER_GET_3D_NR_REF, ref) != 0) return -1;
    for (size_t i = 0; i < 6; ++i) {
        if (ref[i] != 0) {
            fprintf(stderr, "[isp-3dnr] refusing to replace existing references\n");
            errno = EBUSY;
            return -1;
        }
    }
    if (isp_tunnel(ISP_INNER_3D_NR_REF, dims) != 0) return -1;

    printf("[isp-3dnr] requesting %zu bytes (%zu page-rounded) via ISP mmap\n",
           len, page_len);
    g_nr3_map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, g_isp_fd, 0);
    if (g_nr3_map == MAP_FAILED) return -1;

    /* Some driver failure paths return from mmap as if successful. Require
     * independent GET confirmation before STREAMON. Leave the mapping
     * in place until the shutdown path closes the VI and ISP devices. */
    g_nr3_map_len = len;
    g_nr3_page_len = page_len;
    memset(ref, 0, sizeof(ref));
    if (isp_tunnel(ISP_INNER_GET_3D_NR_REF, ref) != 0 ||
        !isp_3dnr_validate_ref(ref, page_len)) {
        fprintf(stderr, "[isp-3dnr] invalid reference readback; aborting startup\n");
        errno = EIO;
        return -1;
    }

    g_nr3_verified = 1;
    printf("[isp-3dnr] references verified: %" PRIu32 "/%" PRIu32 "/%" PRIu32 " bytes\n",
           ref[1], ref[3], ref[5]);
    return 0;
}

/* Called after capture is stopped and VI fds closed, before closing the
 * existing ISP fd. isp_param_file_release owns ION buffer destruction. */
void isp_3dnr_release(void)
{
    if (g_nr3_map != MAP_FAILED) {
        if (munmap(g_nr3_map, g_nr3_map_len) != 0)
            perror("[isp-3dnr] munmap");
        g_nr3_map = MAP_FAILED;
        g_nr3_map_len = 0;
        g_nr3_page_len = 0;
        g_nr3_verified = 0;
    }
}

/* Keep all stock AWB tables, private words and black-level offsets.
 * The former zero-filled SET_WB erased 1992 bytes of calibration (including
 * AWB thresholds); even manual WB must be a read-modify-write. */
int isp_set_wb_manual(uint16_t r_gain, uint16_t g_gain, uint16_t b_gain)
{
    uint8_t wb[WB_BYTES];
    int ret;
    pthread_mutex_lock(&g_quality_lock);
    memset(wb, 0, sizeof(wb));
    ret = isp_tunnel(ISP_INNER_GET_WB, wb);
    if (ret == 0) {
        if (quality_u32(wb) != 1 || quality_u32(wb + 4) != 2) {
            errno = EINVAL;
            ret = -1;
        } else {
            quality_put32(wb + 8, 0);
            quality_put16(wb + 12, r_gain);
            quality_put16(wb + 14, g_gain);
            quality_put16(wb + 16, b_gain);
            ret = isp_tunnel(ISP_INNER_SET_WB, wb);
        }
    }
    pthread_mutex_unlock(&g_quality_lock);
    return ret;
}

void isp_quality_set_ready(int ready)
{
    pthread_mutex_lock(&g_quality_lock);
    g_quality_ready = ready;
    pthread_mutex_unlock(&g_quality_lock);
}

/* Stock driver ak_isp_fast_awb_work branches on WB+8: type 0
 * applies the manual triplet directly, type 1 reaches _calc_awb_gain.
 * Older source comments had these values reversed. Keep the complete
 * profile and only change this selector. Caller holds the quality lock. */
static int isp_apply_day_wb_unlocked(int auto_mode)
{
    uint8_t wb[WB_BYTES], previous[WB_BYTES], check[WB_BYTES];
    int ret = -1, saved_errno = EAGAIN;
    if (auto_mode != 0 && auto_mode != 1) { errno = EINVAL; return -1; }

    if (g_quality_profile != 0) goto done;
    if (g_quality_blocks[0].sent != 1 || g_quality_blocks[1].sent != 1 ||
        g_quality_blocks[2].sent != 1) goto done;
    memset(wb, 0, sizeof(wb));
    errno = 0;
    if (isp_tunnel(ISP_INNER_GET_WB, wb) != 0) {
        saved_errno = errno ? errno : EIO; goto done;
    }
    if (quality_u32(wb) != 1 || quality_u32(wb + 4) != 2 ||
        quality_u32(wb + 8) > 1 ||
        !quality_nonzero(wb + AWB_TABLE_OFFSET, sizeof(wb) - AWB_TABLE_OFFSET)) {
        saved_errno = EINVAL; goto done;
    }
    memcpy(previous, wb, sizeof(wb));
    quality_put32(wb + 8, auto_mode ? 1 : 0);
    if (!auto_mode) {
        quality_put16(wb + 12, 460);
        quality_put16(wb + 14, 256);
        quality_put16(wb + 16, 504);
    }
    if (!memcmp(previous, wb, sizeof(wb))) return 0;
    errno = 0;
    if (isp_tunnel(ISP_INNER_SET_WB, wb) != 0) {
        saved_errno = errno ? errno : EIO; goto done;
    }
    memset(check, 0, sizeof(check));
    if (isp_tunnel(ISP_INNER_GET_WB, check) != 0 ||
        quality_u32(check) != 1 || quality_u32(check + 4) != 2 ||
        quality_u32(check + 8) != (uint32_t)(auto_mode ? 1 : 0) ||
        memcmp(check + AWB_TABLE_OFFSET, wb + AWB_TABLE_OFFSET,
               sizeof(wb) - AWB_TABLE_OFFSET) != 0 ||
        (!auto_mode && (quality_u16(check + 12) != 460 ||
                        quality_u16(check + 14) != 256 ||
                        quality_u16(check + 16) != 504))) {
        /* Best effort restore after an ambiguous result. */
        if (isp_tunnel(ISP_INNER_SET_WB, previous) != 0)
            fprintf(stderr, "[isp] AWB rollback failed; reload day profile or restart\n");
        saved_errno = EIO; goto done;
    }
    ret = 0;
done:
    if (ret != 0) errno = saved_errno;
    return ret;
}

/* Existing live A/B override remains day-only and temporary. */
int isp_set_awb_experimental(int auto_mode)
{
    int ret;
    pthread_mutex_lock(&g_quality_lock);
    if (!g_quality_ready) { errno = EAGAIN; ret = -1; }
    else ret = isp_apply_day_wb_unlocked(auto_mode);
    pthread_mutex_unlock(&g_quality_lock);
    return ret;
}

/* Never modify coefficients, mode, or uncalibrated WDR tables. Group
 * 0 is manual; groups 1..16 are the automatic environment groups.
 * Y gamma has a separate flat 302-byte layout, not environment groups.
 * _set_y_gamma_attr (.text+0x27208 in the inspected driver) programs
 * 128 10-bit points from u16 offsets +2..256. At +290 it masks bit 0
 * and copies it into register +140 bit 5. Only that calibrated control
 * field is changed; preserve the curve and every other field verbatim. */
static void tone_build_payload(const struct tone_spec *spec,
                               enum isp_tone_override requested, uint8_t *out)
{
    memcpy(out, spec->baseline, spec->bytes);
    if (spec->set_cmd == ISP_INNER_Y_GAMMA) {
        if (requested != ISP_TONE_STOCK)
            quality_put16(out + Y_GAMMA_FLAG_OFF, requested == ISP_TONE_ON);
        return;
    }
    for (unsigned j = 0; j <= 16; ++j) {
        uint8_t *group = out + 4 + j * spec->stride;
        if (requested == ISP_TONE_OFF) {
            quality_put16(group + spec->flag_a, 0);
            quality_put16(group + spec->flag_b, 0);
        } else if (requested == ISP_TONE_ON &&
                   spec->set_cmd == ISP_INNER_LCE && j >= 1 && j <= 5) {
            /* Use only the first five auto groups, the same active main
             * flag range observed in the night calibration. The day
             * coefficients and auxiliary flag remain unchanged. */
            quality_put16(group + spec->flag_a, 1);
        }
    }
}

/* Verify the complete cached attribute before and after each change.
 * A driver SET failure may already have modified its state: restore and
 * verify the previous payload in either failure case. */
static int tone_get_exact(const struct tone_spec *spec, uint8_t *check,
                          const uint8_t *expected)
{
    memset(check, 0, spec->bytes);
    errno = 0;
    if (isp_tunnel(spec->get_cmd, check) != 0) {
        if (!errno) errno = EIO;
        return -1;
    }
    if (memcmp(check, expected, spec->bytes)) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static int tone_override_unlocked(struct tone_spec *spec,
                                  enum isp_tone_override requested)
{
    const struct tone_calibration *cal = tone_find(spec->set_cmd);
    if (!g_quality_ready || g_isp_fd < 0 || g_quality_profile != 0) {
        errno = EAGAIN; return -1;
    }
    if (spec->override == ISP_TONE_UNKNOWN) {
        errno = EIO; return -1;
    }
    if (!cal || cal->sent != 1 || cal->size != spec->bytes ||
        !spec->baseline_valid || cal->hash != spec->day_hash ||
        quality_hash(spec->baseline, spec->bytes) != spec->day_hash) {
        errno = ENOTSUP; return -1;
    }
    if (spec->set_cmd == ISP_INNER_Y_GAMMA) {
        /* Only the known day calibration with a monotonic 10-bit LUT
         * and the originally clear control bit is a candidate. */
        if (quality_u16(spec->baseline + Y_GAMMA_FLAG_OFF) != 0 ||
            quality_u16(spec->baseline) != 0 ||
            quality_u16(spec->baseline + 2*(Y_GAMMA_POINTS - 1)) != 1023) {
            errno = ENOTSUP; return -1;
        }
        for (unsigned j = 1; j < Y_GAMMA_POINTS; ++j) {
            unsigned prev = quality_u16(spec->baseline + 2*(j - 1));
            unsigned cur = quality_u16(spec->baseline + 2*j);
            if (cur < prev || cur > 1023) {
                errno = ENOTSUP; return -1;
            }
        }
    } else {
        if (quality_u32(spec->baseline) != 1) {
            errno = ENOTSUP; return -1;
        }
        for (unsigned j = 0; j <= 16; ++j) {
            const uint8_t *group = spec->baseline + 4 + j * spec->stride;
            if (quality_u16(group + spec->flag_a) > 1 ||
                quality_u16(group + spec->flag_b) > 1) {
                errno = ENOTSUP; return -1;
            }
        }
    }

    uint8_t *mem = malloc(3 * spec->bytes);
    if (!mem) return -1;
    uint8_t *previous = mem;
    uint8_t *expected = mem + spec->bytes;
    uint8_t *check = mem + 2 * spec->bytes;
    int ret = -1, saved_errno = EIO;
    tone_build_payload(spec, spec->override, previous);
    tone_build_payload(spec, requested, expected);
    if (tone_get_exact(spec, check, previous) != 0) {
        saved_errno = errno;
        spec->override = ISP_TONE_UNKNOWN;
        fprintf(stderr, "[isp] %s current attributes unverified; reload profile or restart\n",
                spec->name);
        goto done;
    }
    if (memcmp(previous, expected, spec->bytes) != 0) {
        errno = 0;
        if (isp_tunnel(spec->set_cmd, expected) != 0 ||
            tone_get_exact(spec, check, expected) != 0) {
            int restored = isp_tunnel(spec->set_cmd, previous) == 0;
            if (tone_get_exact(spec, check, previous) != 0 || !restored) {
                spec->override = ISP_TONE_UNKNOWN;
                fprintf(stderr, "[isp] %s rollback unverified; reload profile or restart\n",
                        spec->name);
            }
            goto done;
        }
    }
    spec->override = requested;
    ret = 0;
done:
    free(mem);
    if (ret != 0) errno = saved_errno;
    return ret;
}

int isp_set_tone_experimental(enum isp_tone_module module,
                              enum isp_tone_override requested)
{
    if ((unsigned)module >= TONE_SPEC_COUNT ||
        (unsigned)requested >= ISP_TONE_UNKNOWN) {
        errno = EINVAL; return -1;
    }
    pthread_mutex_lock(&g_quality_lock);
    int ret = tone_override_unlocked(&g_tone_specs[module], requested);
    int saved_errno = errno;
    pthread_mutex_unlock(&g_quality_lock);
    if (ret != 0) errno = saved_errno;
    return ret;
}

/* Diagnostic output bounded in caller memory. No file writes, no ISP SET,
 * no extra fd, no mmap, no continuous new polling loop. */
static void quality_append(char *out, size_t cap, size_t *used, const char *fmt, ...)
{
    if (*used >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *used, cap - *used, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *used) *used = cap;
    else *used += (size_t)n;
}

/* Verified on ak_isp.ko (build ID
 * eb2f49536ddde3a5b609543517deb81748ff1259). The tunnel recognizes
 * WDR GET 0x8004491c (0x4228 bytes) and LCE GET 0x8004498f (0x5dc).
 * Getters copy cached attributes, NOT the currently programmed registers.
 * Both blocks have a u32 mode followed by one manual group and 16
 * automatic environment groups (WDR 996 bytes; LCE 88 bytes).
 * _set_wdr_attr reads u16s at +4 and +988 within a group; _set_lce_attr
 * reads +0 and +2. These feed separate processing control bits.
 * Show raw flag values/masks, not a fictional live hardware state.
 * Bit 0 in each mask corresponds to automatic group 0. */
static void tone_readback(char *out, size_t cap, size_t *used, uint8_t *buf)
{
    for (size_t i = 0; i < TONE_SPEC_COUNT; ++i) {
        const struct tone_spec *spec = &g_tone_specs[i];
        const struct tone_calibration *t = tone_find(spec->set_cmd);
        /* Do not probe a different calibration ABI or incomplete load. */
        if (g_quality_profile < 0 || !t || t->sent != 1 ||
            t->size != spec->bytes ||
            (spec->set_cmd == ISP_INNER_Y_GAMMA &&
             (g_quality_profile > 1 ||
              t->hash != (g_quality_profile == 0 ? spec->day_hash : UINT32_C(0xd98bd487))))) {
            quality_append(out, cap, used,
                           "ISP %s skipped (calibration unavailable or layout mismatch)\n",
                           spec->name);
            continue;
        }
        memset(buf, 0, spec->bytes);
        errno = 0;
        int ret = isp_tunnel(spec->get_cmd, buf);
        int error = errno;
        if (ret != 0) {
            quality_append(out, cap, used, "ISP %s error ret=%d errno=%d\n",
                           spec->name, ret, error);
            continue;
        }
        uint32_t hash = quality_hash(buf, spec->bytes);
        if (spec->set_cmd == ISP_INNER_Y_GAMMA) {
            quality_append(out, cap, used,
                           "ISP %s source=driver size=%zu hash=%08" PRIx32
                           " match=%s flag290=%u curve_0_16_32_64_128=%u/%u/%u/%u/%u override=%s\n",
                           spec->name, spec->bytes, hash,
                           hash == t->hash ? "yes" : "no",
                           quality_u16(buf + Y_GAMMA_FLAG_OFF),
                           quality_u16(buf), quality_u16(buf + 32),
                           quality_u16(buf + 64), quality_u16(buf + 128),
                           quality_u16(buf + 256),
                           tone_override_name(spec->override));
            continue;
        }
        uint32_t mode = quality_u32(buf);
        unsigned mask_a = 0, mask_b = 0;
        int flags_valid = 1;
        for (unsigned j = 0; j < 16; ++j) {
            const uint8_t *group = buf + 4 + (j + 1U)*spec->stride;
            unsigned a = quality_u16(group + spec->flag_a);
            unsigned b = quality_u16(group + spec->flag_b);
            if (a > 1 || b > 1) flags_valid = 0;
            if (a == 1) mask_a |= 1U << j;
            if (b == 1) mask_b |= 1U << j;
        }
        quality_append(out, cap, used,
                       "ISP %s source=driver size=%zu hash=%08" PRIx32
                       " match=%s mode=%" PRIu32 " (%s) manual_flags=%u/%u"
                       " auto_flags_%zu/%zu=%04x/%04x auto_boolean=%s override=%s\n",
                       spec->name, spec->bytes, hash,
                       hash == t->hash ? "yes" : "no", mode,
                       mode == 0 ? "manual" : mode == 1 ? "auto" : "unknown",
                       quality_u16(buf + 4 + spec->flag_a),
                       quality_u16(buf + 4 + spec->flag_b),
                       spec->flag_a, spec->flag_b, mask_a, mask_b,
                       flags_valid ? "yes" : "no",
                       tone_override_name(spec->override));
    }
}

/* 0x80044991 dispatch in the verified GC20C3 driver copies 0xc0c
 * bytes (not 0xc0). The named _get_raw_hist, _get_rgb_hist and
 * _get_yuv_hist routines each fill 256 successive u32s and an
 * accumulator in a 0x404-byte block. These are ISP statistics, not
 * the histogram of the decoded RTSP frame. Do not equate counts with
 * full-resolution pixels or the accumulator with a computed mean.
 *
 * Snapshot only on demand; the kernel can update statistics between
 * frames. Use 64-bit arithmetic for even the largest possible counts. */
#define AE_HIST_BINS 256U
#define AE_HIST_BLOCK_BYTES ((AE_HIST_BINS + 1U) * 4U)
#define AE_STAT_BYTES (3U * AE_HIST_BLOCK_BYTES)
_Static_assert(AE_STAT_BYTES == 0xc0c, "AE stat ABI size");
_Static_assert(QUALITY_MAX_BYTES >= AE_STAT_BYTES, "AE stat scratch capacity");

static void ae_hist_summary(char *out, size_t cap, size_t *used,
                            const char *name, const uint8_t *hist)
{
    uint64_t total = 0, weighted = 0, buckets[16] = {0};
    for (unsigned i = 0; i < AE_HIST_BINS; ++i) {
        uint32_t count = quality_u32(hist + i * 4);
        total += count;
        weighted += (uint64_t)count * i;
        buckets[i / 16] += count;
    }
    uint32_t accumulator = quality_u32(hist + AE_HIST_BINS * 4);
    if (!total) {
        quality_append(out, cap, used,
                       "ISP AE_HIST_%s unavailable samples=0 accumulator=%" PRIu32 "\n",
                       name, accumulator);
        return;
    }
    const unsigned thresholds[] = {5, 50, 95};
    unsigned percentile[3] = {255, 255, 255};
    uint64_t cumulative = 0;
    unsigned next = 0;
    for (unsigned i = 0; i < AE_HIST_BINS && next < 3; ++i) {
        cumulative += quality_u32(hist + i * 4);
        while (next < 3 && cumulative * 100 >= total * thresholds[next])
            percentile[next++] = i;
    }
    quality_append(out, cap, used,
                   "ISP AE_HIST_%s samples=%" PRIu64 " mean_x10=%u"
                   " p05=%u p50=%u p95=%u dark_pm=%u bright_pm=%u"
                   " accumulator=%" PRIu32 " bins16_pm=",
                   name, total, (unsigned)((weighted * 10 + total / 2) / total),
                   percentile[0], percentile[1], percentile[2],
                   (unsigned)((buckets[0] * 1000 + total / 2) / total),
                   (unsigned)((buckets[15] * 1000 + total / 2) / total),
                   accumulator);
    for (unsigned i = 0; i < 16; ++i)
        quality_append(out, cap, used, "%s%u", i ? "," : "",
                       (unsigned)((buckets[i] * 1000 + total / 2) / total));
    quality_append(out, cap, used, "\n");
}

/* These sent calibration fingerprints are a layout gate, not evidence
 * that a different driver image with the same calibration is compatible. */
static int ae_diagnostic_profile_verified(void)
{
    const struct tone_calibration *wdr = tone_find(ISP_INNER_WDR);
    const struct tone_calibration *lce = tone_find(ISP_INNER_LCE);
    return (g_quality_profile == 0 || g_quality_profile == 1) &&
        wdr && lce && wdr->sent == 1 && lce->sent == 1 &&
        wdr->size == WDR_BYTES && lce->size == LCE_BYTES &&
        wdr->hash == (g_quality_profile == 0 ? UINT32_C(0xf8ecb136) : UINT32_C(0x07759a69)) &&
        lce->hash == (g_quality_profile == 0 ? UINT32_C(0xa6d2bd38) : UINT32_C(0x0d3cdef0));
}

static void ae_hist_readback(char *out, size_t cap, size_t *used, uint8_t *buf)
{
    if (!ae_diagnostic_profile_verified()) {
        quality_append(out, cap, used, "ISP AE_HIST skipped (unverified calibration)\n");
        return;
    }
    memset(buf, 0, AE_STAT_BYTES);
    errno = 0;
    int ret = isp_tunnel(ISP_INNER_GET_AE_STAT, buf);
    if (ret != 0) {
        quality_append(out, cap, used, "ISP AE_HIST GET error ret=%d errno=%d\n",
                       ret, errno);
        return;
    }
    static const char *const names[] = {"RAW", "RGB", "YUV"};
    for (unsigned i = 0; i < 3; ++i)
        ae_hist_summary(out, cap, used, names[i], buf + i * AE_HIST_BLOCK_BYTES);
}

/* Extended zone getter/SET copy exactly 258 bytes of cached attributes.
 * It is not a readback of hardware registers. The stock weights are a
 * separate table in the exposure attribute. No autonomous mask changes,
 * no new exposure polling, and no new SET on ordinary stock startup. */
_Static_assert(AE_ZWEIGHT_BYTES == 258, "AE extended zone ABI size");
_Static_assert(QUALITY_MAX_BYTES >= AE_ZWEIGHT_BYTES, "AE zone scratch capacity");
_Static_assert(AE_GRID_INDEX_OFF + AE_GRID_BYTES <= AE_EXPOSURE_BYTES,
               "AE grid within exposure ABI");

static const char *meter_mode_name(enum isp_meter_mode mode)
{
    switch (mode) {
    case ISP_METER_STOCK: return "stock";
    case ISP_METER_CENTER: return "center";
    case ISP_METER_WIDE: return "wide";
    default: return "unknown";
    }
}

static void meter_build_payload(enum isp_meter_mode mode, uint8_t out[AE_ZWEIGHT_BYTES])
{
    memset(out, 0, AE_ZWEIGHT_BYTES);
    if (mode != ISP_METER_CENTER && mode != ISP_METER_WIDE) return;
    /* Both masks use fixed blend 4/16. CENTER leaves the already saturated
     * 32 central weights unchanged while reducing total weight (1328 to
     * 1076). WIDE keeps a 12-column band across all eight rows, with almost
     * the stock total (1324) for the fingerprint-gated day grid. This
     * separates spatial weighting from the large change in total weight.
     * Array coordinates, not a verified displayed-screen orientation. */
    unsigned y0 = mode == ISP_METER_WIDE ? 0 : 2;
    unsigned y1 = mode == ISP_METER_WIDE ? AE_ZONE_ROWS : 6;
    unsigned x0 = mode == ISP_METER_WIDE ? 2 : 4;
    unsigned x1 = mode == ISP_METER_WIDE ? 14 : 12;
    for (unsigned y = y0; y < y1; ++y)
        for (unsigned x = x0; x < x1; ++x)
            quality_put16(out + 2 * (y * AE_ZONE_COLS + x), 1);
    quality_put16(out + 2 * AE_ZONE_COUNT, AE_CENTER_BLEND);
}

static int meter_day_grid_verified_unlocked(void)
{
    if (g_quality_profile != 0 || !ae_diagnostic_profile_verified() ||
        !g_meter_cal_verified || g_isp_fd < 0) {
        errno = ENOTSUP; return -1;
    }
    /* One explicit read on a manual experiment (or restoration), not
     * another polling loop. The inspected GET copies the exposure cache.
     * Validate the actual selected-grid index and every weight before SET;
     * the known day table is positive and fits the 4-bit register fields.
     * Therefore the zero mask, blend 0 reconstructs its exact weights. */
    uint8_t exposure[AE_EXPOSURE_BYTES] = {0};
    if (isp_tunnel(ISP_INNER_GET_EXPOSURE, exposure) != 0) return -1;
    if (quality_u32(exposure + AE_GRID_INDEX_OFF) != 0 ||
        quality_hash(exposure + AE_GRID_INDEX_OFF, AE_GRID_BYTES) != AE_DAY_GRID_HASH) {
        errno = ENOTSUP; return -1;
    }
    return 0;
}

static int meter_get_exact(const uint8_t expected[AE_ZWEIGHT_BYTES])
{
    uint8_t check[AE_ZWEIGHT_BYTES] = {0};
    if (isp_tunnel(ISP_INNER_GET_AE_ZWEIGHT, check) != 0) return -1;
    if (memcmp(check, expected, sizeof(check))) { errno = EIO; return -1; }
    return 0;
}

static int meter_write_exact(uint8_t payload[AE_ZWEIGHT_BYTES])
{
    if (isp_tunnel(ISP_INNER_SET_AE_ZWEIGHT, payload) != 0) return -1;
    return meter_get_exact(payload);
}

/* Caller holds g_quality_lock. Never block ordinary exposure/profile
 * reload if the experimental cleanup fails: the ordinary exposure SET
 * programs the base grid independently, but the mask cache may be stale.
 * Lock out more experiments until verified cleanup or restart. */
static void meter_restore_before_exposure_unlocked(void)
{
    if (!g_meter_touched) return;
    uint8_t stock[AE_ZWEIGHT_BYTES];
    meter_build_payload(ISP_METER_STOCK, stock);
    if (meter_day_grid_verified_unlocked() == 0 && meter_write_exact(stock) == 0) {
        g_meter_touched = 0;
        g_meter_mode = ISP_METER_STOCK;
    } else {
        g_meter_mode = ISP_METER_UNKNOWN;
        fprintf(stderr, "[isp] AE meter cleanup unverified; reload base grid or restart\n");
    }
}

static int meter_override_unlocked(enum isp_meter_mode requested)
{
#ifdef AEC_CUSTOM
    /* Software AE may write exposure continuously; not an A/B candidate. */
    (void)requested;
    errno = ENOTSUP; return -1;
#else
    if (!g_quality_ready || g_quality_profile != 0) { errno = EAGAIN; return -1; }
    if (g_meter_mode == ISP_METER_UNKNOWN) { errno = EIO; return -1; }
    if (meter_day_grid_verified_unlocked() != 0) return -1;
    uint8_t previous[AE_ZWEIGHT_BYTES], next[AE_ZWEIGHT_BYTES];
    meter_build_payload(g_meter_mode, previous);
    meter_build_payload(requested, next);
    if (meter_get_exact(previous) != 0) {
        g_meter_mode = ISP_METER_UNKNOWN;
        return -1; /* Do not overwrite an unexpected external cache. */
    }
    if (requested == g_meter_mode) return 0;
    g_meter_touched = 1;
    if (meter_write_exact(next) != 0) {
        if (meter_write_exact(previous) != 0) {
            g_meter_mode = ISP_METER_UNKNOWN;
            fprintf(stderr, "[isp] AE meter rollback unverified; restart\n");
        } else {
            g_meter_touched = g_meter_mode != ISP_METER_STOCK;
        }
        errno = EIO; return -1;
    }
    g_meter_mode = requested;
    g_meter_touched = requested != ISP_METER_STOCK;
    return 0;
#endif
}

int isp_set_meter_experimental(enum isp_meter_mode requested)
{
    if ((unsigned)requested >= ISP_METER_UNKNOWN) { errno = EINVAL; return -1; }
    pthread_mutex_lock(&g_quality_lock);
    int ret = meter_override_unlocked(requested);
    int saved_errno = errno;
    pthread_mutex_unlock(&g_quality_lock);
    if (ret != 0) errno = saved_errno;
    return ret;
}

/* Exposure writes are serialized with the calibration load and metering
 * control. Native per-frame GETs keep their existing timing. */
void isp_ae_get_requested(uint32_t out[ISP_AE_FIELDS])
{
    pthread_mutex_lock(&g_quality_lock);
    memcpy(out, g_ae_requested, sizeof(g_ae_requested));
    pthread_mutex_unlock(&g_quality_lock);
}

static void ae_values_unlocked(const uint8_t *p, uint32_t out[ISP_AE_FIELDS])
{
    for (unsigned i = 0; i < ISP_AE_FIELDS; ++i)
        out[i] = quality_u32(p + g_ae_offsets[i]);
}

static void ae_expected_unlocked(uint32_t out[ISP_AE_FIELDS])
{
    for (unsigned i = 0; i < ISP_AE_FIELDS; ++i)
        out[i] = g_ae_requested[i] ? g_ae_requested[i] : g_ae_stock[i];
}

static int ae_read_unlocked(uint8_t buf[AE_EXPOSURE_BYTES])
{
    memset(buf, 0, AE_EXPOSURE_BYTES);
    int ret = isp_tunnel(ISP_INNER_GET_EXPOSURE, buf);
    if (ret > 0) { errno = EIO; return -1; }
    return ret;
}

#ifndef AEC_CUSTOM
static int ae_write_exact_unlocked(uint8_t buf[AE_EXPOSURE_BYTES],
                                   const uint32_t expected[ISP_AE_FIELDS])
{
    for (unsigned i = 0; i < ISP_AE_FIELDS; ++i)
        quality_put32(buf + g_ae_offsets[i], expected[i]);
    /* Do not recursively acquire g_quality_lock through isp_tunnel's SET.
     * The caller has already verified that the meter is stock. */
    struct isp_cmd_wrapper w = {0};
    w.flag = 1;
    w.inner_cmd = ISP_INNER_SET_EXPOSURE;
    w.payload = buf;
    if (ioctl(g_isp_fd, ISP_IOCTL_CMD, &w) != 0) return -1;
    if (ae_read_unlocked(buf) != 0) return -1;
    uint32_t actual[ISP_AE_FIELDS];
    ae_values_unlocked(buf, actual);
    if (memcmp(actual, expected, sizeof(actual)) ||
        quality_u32(buf + 32) != g_ae_stock_min ||
        quality_u32(buf + 60) != g_ae_stock_step) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static int ae_override_unlocked(enum isp_ae_field field, uint32_t value)
{
    if (!g_quality_ready || g_quality_profile != 0 || !g_ae_fps_ready) {
        errno = EAGAIN; return -1;
    }
    if (g_ae_unknown) { errno = EIO; return -1; }
    if (!g_ae_stock_valid || !g_meter_cal_verified ||
        !ae_diagnostic_profile_verified() || g_isp_fd < 0) {
        errno = ENOTSUP; return -1;
    }
    /* A full EXPOSURE SET can overwrite the experimental zone weights.
     * Require stock instead of silently cancelling a concurrent A/B test. */
    if (g_meter_mode != ISP_METER_STOCK || g_meter_touched) {
        errno = EBUSY; return -1;
    }
    if (field == ISP_AE_EXP_MAX) {
        if (value && (value < g_ae_stock_min || value < g_ae_stock_step ||
                      value > g_ae_stock[ISP_AE_EXP_MAX])) {
            errno = ERANGE; return -1;
        }
    } else if (value > 25) {
        /* Conservative experimental range (existing tests used 10..25). */
        errno = ERANGE; return -1;
    }
    uint8_t buf[AE_EXPOSURE_BYTES];
    if (ae_read_unlocked(buf) != 0) return -1;
    if (quality_u32(buf + AE_GRID_INDEX_OFF) != 0 ||
        quality_hash(buf + AE_GRID_INDEX_OFF, AE_GRID_BYTES) != AE_DAY_GRID_HASH ||
        quality_u32(buf + 32) != g_ae_stock_min ||
        quality_u32(buf + 60) != g_ae_stock_step) {
        errno = ENOTSUP; return -1;
    }
    uint8_t stock_meter[AE_ZWEIGHT_BYTES];
    meter_build_payload(ISP_METER_STOCK, stock_meter);
    if (meter_get_exact(stock_meter) != 0) return -1;
    uint32_t previous[ISP_AE_FIELDS], next[ISP_AE_FIELDS], actual[ISP_AE_FIELDS];
    ae_expected_unlocked(previous);
    ae_values_unlocked(buf, actual);
    if (memcmp(actual, previous, sizeof(actual))) {
        /* Driver timing or another writer changed the cache. Do not guess. */
        g_ae_unknown = 1;
        errno = EIO; return -1;
    }
    memcpy(next, previous, sizeof(next));
    next[field] = value ? value : g_ae_stock[field];
    if (memcmp(next, previous, sizeof(next)) &&
        ae_write_exact_unlocked(buf, next) != 0) {
        /* Re-read rather than replay old dynamic/private AE state. Only
         * restore the four tracked words; a failed rollback locks out SETs. */
        if (ae_read_unlocked(buf) != 0 ||
            ae_write_exact_unlocked(buf, previous) != 0) {
            g_ae_unknown = 1;
            fprintf(stderr, "[isp] AE override rollback unverified; reload profile or restart\n");
        }
        errno = EIO; return -1;
    }
    g_ae_requested[field] = value;
    return 0;
}
#endif

int isp_ae_set_override(enum isp_ae_field field, uint32_t value)
{
    if ((unsigned)field >= ISP_AE_FIELDS) { errno = EINVAL; return -1; }
#ifdef AEC_CUSTOM
    (void)value;
    errno = ENOTSUP; return -1;
#else
    pthread_mutex_lock(&g_quality_lock);
    int ret = ae_override_unlocked(field, value);
    int saved_errno = errno;
    pthread_mutex_unlock(&g_quality_lock);
    errno = saved_errno;
    return ret;
#endif
}

int isp_ae_report(char *out, size_t cap)
{
    pthread_mutex_lock(&g_quality_lock);
    int ret = -1;
    if (!g_quality_ready || g_quality_profile < 0 || !g_ae_fps_ready) {
        errno = EAGAIN; goto done;
    }
    if (!g_ae_stock_valid || !ae_diagnostic_profile_verified()) {
        errno = ENOTSUP; goto done;
    }
    uint8_t buf[AE_EXPOSURE_BYTES];
    if (ae_read_unlocked(buf) != 0) goto done;
    uint32_t actual[ISP_AE_FIELDS], expected[ISP_AE_FIELDS];
    ae_values_unlocked(buf, actual);
    ae_expected_unlocked(expected);
    int match = !g_ae_unknown && !memcmp(actual, expected, sizeof(actual)) &&
        quality_u32(buf + 32) == g_ae_stock_min &&
        quality_u32(buf + 60) == g_ae_stock_step;
    int n = snprintf(out, cap,
        "ae.effective source=driver_cache profile=%s max=%u min=%u step=%u stable=%u hold=%u speed=%u stock=%u/%u/%u/%u requested=%u/%u/%u/%u match=%s",
        g_quality_profile == 0 ? "day" : "night",
        actual[0], quality_u32(buf + 32), quality_u32(buf + 60),
        actual[1], actual[2], actual[3],
        g_ae_stock[0], g_ae_stock[1], g_ae_stock[2], g_ae_stock[3],
        g_ae_requested[0], g_ae_requested[1], g_ae_requested[2], g_ae_requested[3],
        match ? "yes" : "no");
    if (n < 0 || (size_t)n >= cap) { errno = ENOSPC; goto done; }
    ret = 0;
done:
    {
        int saved_errno = errno;
        pthread_mutex_unlock(&g_quality_lock);
        errno = saved_errno;
    }
    return ret;
}

static void ae_zweight_readback(char *out, size_t cap, size_t *used, uint8_t *buf)
{
    if (!ae_diagnostic_profile_verified()) {
        quality_append(out, cap, used, "ISP AE_ZWEIGHT skipped (unverified calibration)\n");
        return;
    }
    memset(buf, 0, AE_ZWEIGHT_BYTES);
    errno = 0;
    int ret = isp_tunnel(ISP_INNER_GET_AE_ZWEIGHT, buf);
    if (ret != 0) {
        quality_append(out, cap, used, "ISP AE_ZWEIGHT GET error ret=%d errno=%d\n", ret, errno);
        return;
    }
    unsigned nonzero = 0, min = UINT16_MAX, max = 0;
    char mask[AE_ZONE_COUNT + AE_ZONE_ROWS];
    size_t off = 0;
    for (unsigned y = 0; y < AE_ZONE_ROWS; ++y) {
        if (y) mask[off++] = '/';
        for (unsigned x = 0; x < AE_ZONE_COLS; ++x) {
            unsigned v = quality_u16(buf + 2 * (y * AE_ZONE_COLS + x));
            if (v) ++nonzero;
            if (v < min) min = v;
            if (v > max) max = v;
            mask[off++] = v ? '1' : '0';
        }
    }
    mask[off] = 0;
    /* Separate summary and mask to keep both lines below the control
     * reply limit; mask is in driver array order, not proven screen axes. */
    quality_append(out, cap, used,
                   "ISP AE_ZWEIGHT source=cache size=%u hash=%08" PRIx32
                   " rows=%u cols=%u blend_raw=%u nonzero=%u min=%u max=%u\n",
                   AE_ZWEIGHT_BYTES, quality_hash(buf, AE_ZWEIGHT_BYTES),
                   AE_ZONE_ROWS, AE_ZONE_COLS, quality_u16(buf + 2 * AE_ZONE_COUNT),
                   nonzero, min, max);
    quality_append(out, cap, used, "ISP AE_ZWEIGHT_MASK %s\n", mask);
    uint8_t expected[AE_ZWEIGHT_BYTES];
    meter_build_payload(g_meter_mode, expected);
    quality_append(out, cap, used, "ISP AE_METER override=%s cache_match=%s day_grid_cal=%s\n",
                   meter_mode_name(g_meter_mode),
                   g_meter_mode == ISP_METER_UNKNOWN ? "unknown" :
                   memcmp(buf, expected, sizeof(expected)) ? "no" : "yes",
                   g_meter_cal_verified ? "verified" : "no");
}

int isp_quality_report(char *out, size_t cap)
{
    if (!out || cap == 0) { errno = EINVAL; return -1; }
    size_t used = 0;
    out[0] = 0;
    pthread_mutex_lock(&g_quality_lock);
    if (!g_quality_ready || g_isp_fd < 0) {
        pthread_mutex_unlock(&g_quality_lock);
        errno = EAGAIN; return -1;
    }
    uint8_t *buf = malloc(QUALITY_MAX_BYTES);
    if (!buf) { pthread_mutex_unlock(&g_quality_lock); return -1; }

    quality_append(out, cap, &used, "ISP profile=%s\n",
                   g_quality_profile == 0 ? "day" : g_quality_profile == 1 ? "night" : "unknown");
    quality_append(out, cap, &used, "ISP 3DNR_DMA mapped=%d verified=%d bytes=%zu\n",
                   g_nr3_map != MAP_FAILED, g_nr3_verified, g_nr3_page_len);
    for (size_t i = 0; i < QUALITY_BLOCKS; ++i) {
        const struct quality_block *b = &g_quality_blocks[i];
        memset(buf, 0, b->size);
        errno = 0;
        int ret = isp_tunnel(b->get_cmd, buf);
        if (ret != 0) {
            quality_append(out, cap, &used, "ISP %s GET error ret=%d errno=%d\n",
                           b->name, ret, errno);
            continue;
        }
        uint32_t hash = quality_hash(buf, b->size);
        quality_append(out, cap, &used,
                       "ISP %s size=%zu nonzero=%zu hash=%08" PRIx32 " conf=%08" PRIx32 " sent=%d match=%s\n",
                       b->name, b->size, quality_nonzero(buf, b->size), hash,
                       b->expected, b->sent, b->sent != 1 ? "unknown" :
                       hash == b->expected ? "yes" : "no");
        if (b->get_cmd == ISP_INNER_GET_WB)
            quality_append(out, cap, &used,
                           "ISP WB mode=%" PRIu32 " (%s) header=%" PRIu32 "/%" PRIu32
                           " manual_rgb=%u/%u/%u table_nonzero=%zu\n",
                           quality_u32(buf+8), quality_u32(buf+8) == 1 ? "auto" :
                           quality_u32(buf+8) == 0 ? "manual" : "unknown",
                           quality_u32(buf), quality_u32(buf+4),
                           quality_u16(buf+12), quality_u16(buf+14), quality_u16(buf+16),
                           quality_nonzero(buf+AWB_TABLE_OFFSET, b->size-AWB_TABLE_OFFSET));
    }
    for (size_t i = 0; i < TONE_CAL_COUNT; ++i) {
        const struct tone_calibration *t = &g_tone_cal[i];
        if (!t->sent) {
            quality_append(out, cap, &used, "ISP %s source=calibration sent=0\n",
                           t->name);
            continue;
        }
        quality_append(out, cap, &used,
                       "ISP %s source=calibration size=%zu nonzero=%zu hash=%08" PRIx32
                       " sent=%d ret=%d errno=%d raw=",
                       t->name, t->size, t->nonzero, t->hash,
                       t->sent, t->result, t->error);
        size_t n = t->size < sizeof(t->prefix) ? t->size : sizeof(t->prefix);
        for (size_t j = 0; j < n; ++j)
            quality_append(out, cap, &used, "%02x", t->prefix[j]);
        quality_append(out, cap, &used, "\n");
    }
    tone_readback(out, cap, &used, buf);
    ae_hist_readback(out, cap, &used, buf);
    ae_zweight_readback(out, cap, &used, buf);
    static const struct { const char *name; uint32_t cmd; size_t size; } stats[] = {
        {"AWB_RUN",  ISP_INNER_GET_AWB_RUN_INFO, 64},
        {"AWB_STAT", ISP_INNER_GET_AWB_STAT, 9376},
        {"3DNR_STAT", ISP_INNER_GET_3D_NR_STAT, 1544},
        {"3DNR_REF", ISP_INNER_GET_3D_NR_REF, 24},
        {"3DNR_SIZE", ISP_INNER_GET_3D_NR_SIZE, 12},
    };
    for (size_t i = 0; i < sizeof(stats)/sizeof(stats[0]); ++i) {
        memset(buf, 0, stats[i].size);
        errno = 0;
        int ret = isp_tunnel(stats[i].cmd, buf);
        if (ret != 0) {
            quality_append(out, cap, &used, "ISP %s GET error ret=%d errno=%d\n",
                           stats[i].name, ret, errno);
            continue;
        }
        if (stats[i].cmd == ISP_INNER_GET_3D_NR_REF) {
            /* The 24-byte getter returns three address/length pairs.
             * Report only presence and lengths, never physical addresses. */
            quality_append(out, cap, &used, "ISP 3DNR_REF mapped=%d/%d/%d lengths=%" PRIu32 "/%" PRIu32 "/%" PRIu32 "\n",
                           quality_u32(buf)!=0, quality_u32(buf+8)!=0, quality_u32(buf+16)!=0,
                           quality_u32(buf+4), quality_u32(buf+12), quality_u32(buf+20));
        } else {
            quality_append(out, cap, &used,
                           "ISP %s nonzero=%zu hash=%08" PRIx32 " raw=",
                           stats[i].name, quality_nonzero(buf, stats[i].size),
                           quality_hash(buf, stats[i].size));
            size_t n = stats[i].size < 64 ? stats[i].size : 64;
            for (size_t j = 0; j < n; ++j)
                quality_append(out, cap, &used, "%02x", buf[j]);
            quality_append(out, cap, &used, "\n");
        }
    }
    free(buf);
    pthread_mutex_unlock(&g_quality_lock);
    if (used >= cap) { errno = ENOSPC; return -1; }
    return 0;
}

/* Saturation/contrast live tuning — GET-modify-SET on the small "effect"
 * struct (ISP_INNER_EFFECT/ISP_INNER_GET_EFFECT, module 0x0f).
 *
 * Confirmed via Ghidra (anyka_ipc's isp_set_effect @ 0x127e40, dispatched
 * from ak_vpss_effect_set — NOTE the dispatch type number is NOT the same
 * as isp_set_effect's own textual case order; ht_video_codec_set_brightness
 * calls type 1, set_saturation calls type 2, set_contrast calls type 3 —
 * verify against ak_vpss_effect_set's actual callers, not just which `case`
 * appears first when reading the decompile, which is exactly the mistake
 * that shipped a mislabeled "brightness" here once already, see git
 * history):
 *
 *   - Saturation (type 2), offset+4, signed 16-bit: anyka_ipc reads the
 *     CURRENT hardware value once to recover the untouched baseline
 *     (current - our last-applied delta), then writes baseline+new_delta
 *     with asymmetric scaling (negative deltas added 1:1, positive deltas
 *     scaled x3), clamped to [0,254].
 *   - Contrast (type 3), BOTH halves of offset+0 (a different word from
 *     saturation): couples a "low" 16-bit field (offset+0) and a "high"
 *     16-bit field (offset+2) via a delta-splitting formula — the same
 *     one-time baseline-cache pattern, but the delta is clamped first
 *     against the low field's [0,255] range, then AGAIN against the high
 *     field's [-128,127] range (recomputing the delta if the high field
 *     would overflow), then both fields are updated together with a
 *     rounding correction (-1 on the low field when the low+delta sum is
 *     odd). Transcribed directly from the decompiled arithmetic below,
 *     including the two-stage clamp and rounding correction — this is not
 *     a simplification, every step matches a real instruction in
 *     isp_set_effect's case 3 block (verified against disassembly for the
 *     signed-divide-by-2 rounding direction, which matches plain C `/2` on
 *     ARM for this specific idiom — add-sign-then-ASR is the standard
 *     round-toward-zero pattern GCC/clang also emit for `x/2`).
 *
 * Both effects share ONE 10-byte baseline cache in real anyka_ipc
 * (`g_yuv_effect_attr`, filled once ever by whichever of saturation/
 * contrast/brightness fires first) — we use separate per-field caches
 * instead since each of our setters is independent and only reads what it
 * needs; functionally equivalent since the struct only changes via these
 * specific writes.
 *
 * Buffer is 64 bytes (generously larger than the 10-byte stack scratch
 * anyka_ipc's own call site uses) so a GET->modify->SET round-trip can't
 * truncate whatever the kernel's real struct size actually is — same
 * defensive sizing pattern as ae.c's 0x720-byte exposure-attr buffer.
 *
 * Brightness (type 1) is NOT here — see isp_set_brightness() further down,
 * a separate, much riskier mechanism (the live AE exposure-attr struct, not
 * this small effect struct). Sharpness (type 4) is in isp_set_sharpness()
 * further down too (a ~46KB blob rescale, not a small struct at all). */
#define EFFECT_BUF_SIZE 64

static int     g_saturation_baseline_valid = 0;
static int16_t g_saturation_baseline = 0;

int isp_set_saturation(int value /* -50..50 */)
{
    uint8_t buf[EFFECT_BUF_SIZE];
    memset(buf, 0, sizeof(buf));
    if (isp_tunnel(ISP_INNER_GET_EFFECT, buf) != 0) return -1;
    int16_t *field = (int16_t *)(buf + 4);
    if (!g_saturation_baseline_valid) {
        g_saturation_baseline = *field;
        g_saturation_baseline_valid = 1;
    }
    int target = (value < 0) ? (g_saturation_baseline + value)
                              : (g_saturation_baseline + value * 3);
    if (target > 254) target = 254;
    if (target < 0)   target = 0;
    *field = (int16_t)target;
    return isp_tunnel(ISP_INNER_EFFECT, buf);
}

static int      g_contrast_baseline_valid = 0;
static uint16_t g_contrast_baseline_lo = 0; /* offset+0, unsigned per the decompile's uVar26 */
static int16_t  g_contrast_baseline_hi = 0; /* offset+2, signed per the decompile's iVar8 */

int isp_set_contrast(int value /* -50..50 */)
{
    uint8_t buf[EFFECT_BUF_SIZE];
    memset(buf, 0, sizeof(buf));
    if (isp_tunnel(ISP_INNER_GET_EFFECT, buf) != 0) return -1;

    if (!g_contrast_baseline_valid) {
        g_contrast_baseline_lo = *(uint16_t *)(buf + 0);
        g_contrast_baseline_hi = *(int16_t  *)(buf + 2);
        g_contrast_baseline_valid = 1;
    }
    int bl = g_contrast_baseline_lo;
    int bh = g_contrast_baseline_hi;

    /* Stage 1: clamp the delta so bl+delta stays in [0,255]. */
    int delta = value;
    if (bl + value < 0)          delta = -bl;
    else if (bl + value >= 256)  delta = 255 - bl;

    /* Stage 2: re-clamp the SAME delta if bh-2*delta would overflow the
     * high field's signed byte-ish range [-128,127] — this can override
     * stage 1's result, exactly as the decompile does (recomputed from bh,
     * not composed with stage 1's clamp). */
    int hi_check = bh - delta * 2;
    if (hi_check < -128)      delta = (bh + 128) / 2;
    else if (hi_check > 127)  delta = (bh - 127) / 2;

    int sum = bl + delta;
    int16_t lo_out = (int16_t)sum;
    if ((sum & 1) != 0 && delta != 0) lo_out = (int16_t)(lo_out - 1);
    int16_t hi_out = (int16_t)(bh - delta * 2);

    *(int16_t *)(buf + 0) = lo_out;
    *(int16_t *)(buf + 2) = hi_out;
    return isp_tunnel(ISP_INNER_EFFECT, buf);
}

/* Brightness live tuning — a completely different mechanism from saturation/
 * contrast: `ht_video_codec_set_brightness` calls `ak_vpss_effect_set(dev, 1,
 * value)` — TYPE 1, which dispatches to a SEPARATE function (internally
 * named "set_brightness", confirmed via its own error-log string, @ 0x126758
 * in anyka_ipc) that reads/writes the LIVE 0x720-byte exposure-attr struct —
 * the SAME struct ae.c's AE thread polls continuously via GET_EXPOSURE — not
 * the small effect struct saturation/contrast use.
 *
 * Verified at the DISASSEMBLY level, not just decompiled C: Ghidra's
 * decompiler badly conflated two different source offsets here (0x13c vs
 * 0x3c relative to a cached copy of the struct's "public" section), enough
 * that a decompile-only reading would have been wrong in a second way beyond
 * the type-0-vs-type-1 mixup already documented above. Confirmed via real
 * ARM load/store instructions:
 *   - A single "primary" target value at absolute struct offset 0x58,
 *     whose BASELINE is read from a DIFFERENT, seemingly-permanent
 *     reference field at offset 0x158 (anyka_ipc never appears to write
 *     0x158 itself — it looks like a static "factory default target"
 *     baked in from sensor_isp.conf, while 0x58 is the "active target" the
 *     running AE algorithm actually consults).
 *   - A 14-entry int32 table at offsets 0x5c..0x90, whose baseline is EACH
 *     ENTRY'S OWN pre-modification value (same self-referential
 *     baseline-once pattern as saturation/contrast) — read and written at
 *     the exact same 14 locations.
 *   - Both are updated as baseline+delta clamped to >=0 (a bitwise
 *     "AND NOT (arithmetic-shift-right-31)" idiom = clamp-negative-to-zero).
 *   - A `(new_primary * <some other field>) / <unidentified>` computation
 *     also appears in the original function but is NOT replicated here:
 *     traced its result to a dead stack slot never read again before the
 *     function returns — confirmed it cannot affect anything sent to
 *     hardware, so omitting it changes nothing observable.
 *
 * SAFETY: ae.c's steady-state loop only ever calls GET_EXPOSURE (read-only,
 * per its own design), never writes back, so
 * there's no write-write race with it. The only real concurrent-access risk
 * would be two of our OWN isp.c setters (or two brightness calls) racing on
 * the same GET-modify-SET sequence — not possible today since control.c
 * handles one client command at a time on a single thread. If that
 * threading model ever changes, this needs a mutex around the sequence. */
#define EXPO_BUF_SIZE               0x720
#define BRIGHTNESS_PRIMARY_OFF      0x58   /* active target, written every call */
#define BRIGHTNESS_PRIMARY_REF_OFF  0x158  /* permanent reference, read-only baseline source */
#define BRIGHTNESS_TABLE_OFF        0x5c   /* 14-entry table, self-referential baseline */
#define BRIGHTNESS_TABLE_COUNT      14

static int     g_brightness_baseline_valid = 0;
static int32_t g_brightness_primary_baseline;
static int32_t g_brightness_table_baseline[BRIGHTNESS_TABLE_COUNT];

static int32_t clamp_nonneg(int32_t v) { return v < 0 ? 0 : v; }

int isp_set_brightness(int value /* -50..50 */)
{
    pthread_mutex_lock(&g_quality_lock);
    meter_restore_before_exposure_unlocked();
    int ret = -1;
    uint8_t buf[EXPO_BUF_SIZE];
    memset(buf, 0, sizeof(buf));
    if (isp_tunnel(ISP_INNER_GET_EXPOSURE, buf) != 0) goto done;

    if (!g_brightness_baseline_valid) {
        g_brightness_primary_baseline = *(int32_t *)(buf + BRIGHTNESS_PRIMARY_REF_OFF);
        for (int i = 0; i < BRIGHTNESS_TABLE_COUNT; i++)
            g_brightness_table_baseline[i] = *(int32_t *)(buf + BRIGHTNESS_TABLE_OFF + i * 4);
        g_brightness_baseline_valid = 1;
    }

    *(int32_t *)(buf + BRIGHTNESS_PRIMARY_OFF) =
        clamp_nonneg(g_brightness_primary_baseline + value);
    for (int i = 0; i < BRIGHTNESS_TABLE_COUNT; i++)
        *(int32_t *)(buf + BRIGHTNESS_TABLE_OFF + i * 4) =
            clamp_nonneg(g_brightness_table_baseline[i] + value);

    struct isp_cmd_wrapper w = {0};
    w.flag = 1;
    w.inner_cmd = ISP_INNER_SET_EXPOSURE;
    w.payload = buf;
    ret = ioctl(g_isp_fd, ISP_IOCTL_CMD, &w);
done:
    {
        int saved_errno = errno;
        pthread_mutex_unlock(&g_quality_lock);
        errno = saved_errno;
    }
    return ret;
}

/* Sharpness live tuning — isp_set_effect type 4, verified via disassembly
 * at anyka_ipc's isp_set_effect case 4 (jump-table-confirmed address
 * 0x12808c — see the jump-table dump used to validate all 6 case addresses
 * directly from raw bytes, since decompiled case *order* on this function
 * already proved unreliable once for case 0 vs 1 above).
 *
 * Unlike saturation/contrast/brightness, this doesn't touch a handful of
 * fields — it rescales almost the entire ~46KB (0xb5f8-byte) sharpness
 * attribute blob (module 0x0b) from a cached pristine baseline, using 4
 * scale factors derived from the 0-100 UI value (v100 = value+50):
 *   iVar7  = (v100 * 1024) / 50   (0..2048, 1024 = neutral, drives the main
 *                                  edge-detection kernel below)
 *   iVar8  = (v100 * 16)   / 50   (0..32,   16   = neutral)
 *   iVar9  = (v100 * 255)  / 50   (0..510,  255  = neutral)
 *   iVar10 = ((50-value) * 255) / 50   (inverse of iVar9: 510..0, 255 = neutral)
 *
 * Implemented here (verified field-by-field against the decompile's
 * unambiguous final write-statement list, not the interleaved intermediate
 * computations — several of those looked like genuine cross-field
 * dependencies on a first read and turned out to be compiler-reused dead
 * registers once traced to their actual write target):
 *   - The main 256-entry x2 edge-detection kernel (offsets 0x678 and
 *     0x878, signed 16-bit): each entry = (baseline * iVar7 * 64) >> 16,
 *     clamped to [-256,255]. This is the dominant "how sharp" control.
 *   - 20 individual scalar fields, each `clamp(baseline * factor >> shift,
 *     max)` with implicit min 0 (these are gain-table entries, always
 *     non-negative by construction):
 *       iVar8, >>4,  clamp 255->15: offsets 0x642, 0x650, 0x65e, 0x668
 *       iVar9, >>8,  clamp 255:     offsets 0x64a, 0x64e, 0x658, 0x65c,
 *                                   0x662, 0x666, 0x66c, 0x670
 *       iVar10,>>8,  clamp 255:     offsets 0x648, 0x64c, 0x656, 0x65a,
 *                                   0x660, 0x664, 0x66a, 0x66e
 *
 * NOT implemented: a repeated 16-group sub-block (stride 0xab4, offsets
 * 0x112c+/0x132c+ each holding another 256-entry kernel plus ~13 more
 * scalar fields, same 4 scale factors and clamp rules) — these are
 * per-lighting-condition ("gain bucket") sharpening tables, a secondary
 * refinement layered on top of the primary kernel above, not the dominant
 * visual effect. Left as a known gap rather than risk further transcription
 * errors on ~200 more field writes in one pass — revisit if the slider
 * turns out to need finer control than the primary kernel alone provides.
 *
 * Baseline blob is fetched fresh via GET_SHARP on first call and cached —
 * same one-time-baseline-then-rescale-from-it pattern as anyka_ipc's own
 * g_sharp_attr cache, so repeated slider drags always rescale from the
 * pristine original rather than compounding onto an already-rescaled
 * buffer. */
#define SHARP_BUF_SIZE 0xb5f8

static int      g_sharp_baseline_valid = 0;
static uint8_t *g_sharp_baseline = NULL; /* calloc'd once, kept for process lifetime */

static int16_t sharp_kernel_scale(int16_t baseline, int32_t iVar7)
{
    int32_t product = (int32_t)iVar7 * baseline * 64;
    int32_t shifted = product >> 16;
    if (shifted >= 0x100) return 0xff;
    if (shifted < -0x100) return (int16_t)-0x100;
    return (int16_t)shifted;
}

static uint16_t sharp_field_scale(uint16_t baseline, int32_t factor, int shift, int32_t max)
{
    int32_t v = ((int32_t)baseline * factor) >> shift;
    return (uint16_t)(v > max ? max : v);
}

int isp_set_sharpness(int value /* -50..50 */)
{
    if (!g_sharp_baseline_valid) {
        g_sharp_baseline = calloc(1, SHARP_BUF_SIZE);
        if (!g_sharp_baseline) return -1;
        if (isp_tunnel(ISP_INNER_GET_SHARP, g_sharp_baseline) != 0) {
            free(g_sharp_baseline);
            g_sharp_baseline = NULL;
            return -1;
        }
        g_sharp_baseline_valid = 1;
    }

    uint8_t *buf = malloc(SHARP_BUF_SIZE);
    if (!buf) return -1;
    memcpy(buf, g_sharp_baseline, SHARP_BUF_SIZE);

    int32_t v100   = value + 50;               /* 0..100 */
    int32_t ivar7  = (v100 * 1024) / 50;        /* 0..2048, 1024 = neutral */
    int32_t ivar8  = (v100 * 16)   / 50;        /* 0..32,   16   = neutral */
    int32_t ivar9  = (v100 * 255)  / 50;        /* 0..510,  255  = neutral */
    int32_t ivar10 = ((50 - value) * 255) / 50; /* 510..0,  255  = neutral */

    int16_t *kernel_a = (int16_t *)(buf + 0x678);
    int16_t *kernel_b = (int16_t *)(buf + 0x878);
    int16_t *base_a   = (int16_t *)(g_sharp_baseline + 0x678);
    int16_t *base_b   = (int16_t *)(g_sharp_baseline + 0x878);
    for (int i = 0; i < 256; i++) {
        kernel_a[i] = sharp_kernel_scale(base_a[i], ivar7);
        kernel_b[i] = sharp_kernel_scale(base_b[i], ivar7);
    }

    static const int iVar8_offs[] = { 0x642, 0x650, 0x65e, 0x668 };
    for (size_t i = 0; i < sizeof(iVar8_offs)/sizeof(iVar8_offs[0]); i++) {
        int off = iVar8_offs[i];
        *(uint16_t *)(buf + off) = sharp_field_scale(*(uint16_t *)(g_sharp_baseline + off), ivar8, 4, 15);
    }

    static const int iVar9_offs[] = { 0x64a, 0x64e, 0x658, 0x65c, 0x662, 0x666, 0x66c, 0x670 };
    for (size_t i = 0; i < sizeof(iVar9_offs)/sizeof(iVar9_offs[0]); i++) {
        int off = iVar9_offs[i];
        *(uint16_t *)(buf + off) = sharp_field_scale(*(uint16_t *)(g_sharp_baseline + off), ivar9, 8, 255);
    }

    static const int iVar10_offs[] = { 0x648, 0x64c, 0x656, 0x65a, 0x660, 0x664, 0x66a, 0x66e };
    for (size_t i = 0; i < sizeof(iVar10_offs)/sizeof(iVar10_offs[0]); i++) {
        int off = iVar10_offs[i];
        *(uint16_t *)(buf + off) = sharp_field_scale(*(uint16_t *)(g_sharp_baseline + off), ivar10, 8, 255);
    }

    int ret = isp_tunnel(ISP_INNER_SHARP, buf);
    free(buf);
    return ret;
}

/* Forget all cached picture-control baselines (saturation/contrast/
 * brightness/sharpness). Call this after any full ISP pipeline reload
 * (isp_pipeline_init()/isp_pipeline_init_night()) — those resend the
 * hardware's raw calibration defaults, which invalidates whatever "original
 * untouched value" each isp_set_*() cached on its first call. Without this,
 * a day/night transition after the user has touched a Picture slider would
 * compute new deltas against a stale baseline instead of the freshly
 * reloaded one. Doesn't undo any currently-applied slider value — the next
 * isp_set_*() call for a given control will just re-cache its baseline and
 * carry on from there. */
void isp_reset_picture_baselines(void)
{
    g_saturation_baseline_valid = 0;
    g_contrast_baseline_valid   = 0;
    g_brightness_baseline_valid = 0;
    g_sharp_baseline_valid      = 0;
    free(g_sharp_baseline);
    g_sharp_baseline = NULL;
}
