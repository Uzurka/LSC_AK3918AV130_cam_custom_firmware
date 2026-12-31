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

/* Selected once before any device or thread starts. */
void isp_set_day_awb_policy(int auto_mode)
{
    g_day_awb_auto = auto_mode != 0;
}
#define WB_BYTES 2016U
#define AWB_TABLE_OFFSET 24U
#define QUALITY_MAX_BYTES 9376U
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
    w.inner_cmd = (cmd); w.payload = block + payload_off; \
    int send_ret = ioctl(g_isp_fd, ISP_IOCTL_CMD, &w); \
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
    uint32_t fps = g_conf_frame_rate[0];
    if (fps == 0) return -1;
    /* Same {fps,0,0,fps} payload as before, in a zero-padded buffer so the
     * driver can never read past it. */
    uint32_t s[8] = { fps, 0, 0, fps };
    return isp_tunnel(ISP_INNER_SET_SENSOR_FPS, s);
}

int isp_tunnel(uint32_t inner_cmd, void *payload)
{
    struct isp_cmd_wrapper w;
    memset(&w, 0, sizeof(w));
    w.flag      = 1;
    w.inner_cmd = inner_cmd;
    w.payload   = payload;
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
    uint8_t buf[EXPO_BUF_SIZE];
    memset(buf, 0, sizeof(buf));
    if (isp_tunnel(ISP_INNER_GET_EXPOSURE, buf) != 0) return -1;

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

    return isp_tunnel(ISP_INNER_SET_EXPOSURE, buf);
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
