/* Host-only test: synthetic ioctl backend, never accesses hardware.
 * Run from src/ak_rtsp:
 * cc -std=gnu99 -Wall -Wextra -Werror -pthread tests/isp_quality_test.c -o /tmp/isp-quality-test
 */
#include <assert.h>
/* Rename only the production file's mmap/munmap calls. The libc and
 * sanitizers still use their real implementations. */
#define mmap test_nr3_mmap
#define munmap test_nr3_munmap
#include "../isp.c"
#undef mmap
#undef munmap

int g_isp_fd = 3;
int g_subdev = 4;
static uint8_t fake_wb[WB_BYTES];
static uint8_t fake_wdr[WDR_BYTES], fake_lce[LCE_BYTES];
static uint8_t fake_y_gamma[Y_GAMMA_BYTES];
static uint8_t fake_ae_stat[AE_STAT_BYTES];
static uint8_t fake_ae_zweight[AE_ZWEIGHT_BYTES];
static unsigned ae_zweight_reads;
static int fail_ae_zweight;
static uint8_t fake_exposure[AE_EXPOSURE_BYTES];
static unsigned exposure_reads, exposure_writes, meter_writes;
static int fail_exposure_get, meter_fault, meter_fail_rollback;
static int exposure_fault, exposure_fail_rollback;

static unsigned ae_stat_reads;
static int fail_ae_stat;
static uint32_t fail_tone_get;
static unsigned tone_writes;
/* 1 = drop next SET; 2 = apply but fail SET, 3 = fail GET after SET,
 * 4 = corrupt the SET and refuse rollback. */
static int tone_fault;
static int tone_fail_rollback;
static unsigned writes;
static int ignore_next_set;
static int fail_next_get_after_set;
static int testing_module_loader;
static unsigned module_writes;
static uint32_t fail_module_cmd;
static unsigned total_ioctls;
static uint8_t expected_nr3[7180];
static uint32_t fake_ref[6];
static int fake_map_fail, fake_map_no_ref;
static unsigned fake_map_calls, fake_unmap_calls;
static uint8_t fake_map_token;
static const uint32_t good_ref[6] = {
    0x81000000, 2594132, 0, 648532, 0, 648532
};

void *test_nr3_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    assert(!addr && len == 3888064 && prot == (PROT_READ | PROT_WRITE));
    assert(flags == MAP_SHARED && fd == g_isp_fd && off == 0);
    ++fake_map_calls;
    if (fake_map_fail) { errno = ENOMEM; return MAP_FAILED; }
    if (!fake_map_no_ref) {
        memcpy(fake_ref, good_ref, sizeof(fake_ref));
        /* Build independent contiguous addresses using the expected sizes. */
        fake_ref[2] = fake_ref[0] + fake_ref[1];
        fake_ref[4] = fake_ref[2] + fake_ref[3];
    }
    return &fake_map_token;
}

int test_nr3_munmap(void *addr, size_t len)
{
    assert(addr == &fake_map_token && len == 3888064);
    ++fake_unmap_calls;
    memset(fake_ref, 0, sizeof(fake_ref));
    return 0;
}

int ioctl(int fd, unsigned long request, ...)
{
    ++total_ioctls;
    assert(fd == g_isp_fd && request == ISP_IOCTL_CMD);
    va_list ap;
    va_start(ap, request);
    struct isp_cmd_wrapper *w = va_arg(ap, struct isp_cmd_wrapper *);
    va_end(ap);
    assert(w->flag == 1 && w->payload);
    if (testing_module_loader) {
        ++module_writes;
        if ((uint32_t)w->inner_cmd == ISP_INNER_3D_NR)
            assert(!memcmp(w->payload, expected_nr3, sizeof(expected_nr3)));
        if (fail_module_cmd && (uint32_t)w->inner_cmd == fail_module_cmd) {
            errno = EIO;
            return -1;
        }
        if ((uint32_t)w->inner_cmd == ISP_INNER_EXPOSURE)
            memcpy(fake_exposure, w->payload, sizeof(fake_exposure));
        if ((uint32_t)w->inner_cmd == ISP_INNER_WDR)
            memcpy(fake_wdr, w->payload, sizeof(fake_wdr));
        if ((uint32_t)w->inner_cmd == ISP_INNER_LCE)
            memcpy(fake_lce, w->payload, sizeof(fake_lce));
        if ((uint32_t)w->inner_cmd == ISP_INNER_Y_GAMMA)
            memcpy(fake_y_gamma, w->payload, sizeof(fake_y_gamma));
        return 0;
    }
    if ((uint32_t)w->inner_cmd == ISP_INNER_GET_WB) {
        if (fail_next_get_after_set == 2) {
            fail_next_get_after_set = 0;
            errno = EIO;
            return -1;
        }
        memcpy(w->payload, fake_wb, sizeof(fake_wb));
        return 0;
    }
    if ((uint32_t)w->inner_cmd == ISP_INNER_SET_WB) {
        ++writes;
        if (ignore_next_set) ignore_next_set = 0;
        else memcpy(fake_wb, w->payload, sizeof(fake_wb));
        if (fail_next_get_after_set == 1) fail_next_get_after_set = 2;
        return 0;
    }
    for (size_t i = 1; i < QUALITY_BLOCKS; ++i) {
        if ((uint32_t)w->inner_cmd == g_quality_blocks[i].get_cmd) {
            memset(w->payload, 0x67, g_quality_blocks[i].size);
            return 0;
        }
    }
    switch (w->inner_cmd) {
    case ISP_INNER_WDR:
    case ISP_INNER_LCE:
    case ISP_INNER_Y_GAMMA: {
        uint8_t *dest = (uint32_t)w->inner_cmd == ISP_INNER_WDR ? fake_wdr :
                        (uint32_t)w->inner_cmd == ISP_INNER_LCE ? fake_lce : fake_y_gamma;
        size_t bytes = (uint32_t)w->inner_cmd == ISP_INNER_WDR ? sizeof(fake_wdr) :
                       (uint32_t)w->inner_cmd == ISP_INNER_LCE ? sizeof(fake_lce) : sizeof(fake_y_gamma);
        ++tone_writes;
        if (tone_fail_rollback) { errno = EIO; return -1; }
        int fault = tone_fault;
        tone_fault = 0;
        if (fault == 1) return 0;
        memcpy(dest, w->payload, bytes);
        if (fault == 2) { errno = EIO; return -1; }
        if (fault == 3)
            fail_tone_get = (uint32_t)w->inner_cmd == ISP_INNER_WDR ?
                ISP_INNER_GET_WDR : (uint32_t)w->inner_cmd == ISP_INNER_LCE ?
                ISP_INNER_GET_LCE : ISP_INNER_GET_Y_GAMMA;
        if (fault == 4) {
            dest[bytes - 1] ^= 1;
            tone_fail_rollback = 1;
        }
        break;
    }
    case ISP_INNER_GET_WDR:
    case ISP_INNER_GET_LCE:
    case ISP_INNER_GET_Y_GAMMA:
        if ((uint32_t)w->inner_cmd == fail_tone_get) {
            fail_tone_get = 0;
            errno = EIO; return -1;
        }
        if ((uint32_t)w->inner_cmd == ISP_INNER_GET_WDR)
            memcpy(w->payload, fake_wdr, sizeof(fake_wdr));
        else if ((uint32_t)w->inner_cmd == ISP_INNER_GET_LCE)
            memcpy(w->payload, fake_lce, sizeof(fake_lce));
        else
            memcpy(w->payload, fake_y_gamma, sizeof(fake_y_gamma));
        break;
    case ISP_INNER_GET_EXPOSURE:
        ++exposure_reads;
        if (fail_exposure_get) { errno = EIO; return -1; }
        memcpy(w->payload, fake_exposure, sizeof(fake_exposure));
        break;
    case ISP_INNER_SET_EXPOSURE: {
        ++exposure_writes;
        if (exposure_fail_rollback) { errno = EIO; return -1; }
        int fault = exposure_fault;
        exposure_fault = 0;
        if (fault == 1) return 0;
        memcpy(fake_exposure, w->payload, sizeof(fake_exposure));
        if (fault == 2) { errno = EIO; return -1; }
        if (fault == 3) {
            fake_exposure[g_ae_offsets[ISP_AE_EXP_MAX]] ^= 1;
            exposure_fail_rollback = 1;
        }
        break;
    }
    case ISP_INNER_SET_SENSOR_FPS:
        break;
    case ISP_INNER_SET_AE_ZWEIGHT: {
        ++meter_writes;
        if (meter_fail_rollback) { errno = EIO; return -1; }
        int fault = meter_fault;
        meter_fault = 0;
        if (fault == 1) return 0;
        memcpy(fake_ae_zweight, w->payload, sizeof(fake_ae_zweight));
        if (fault == 2) { errno = EIO; return -1; }
        if (fault == 3) {
            fake_ae_zweight[0] ^= 1;
            meter_fail_rollback = 1;
        }
        break;
    }
    case ISP_INNER_GET_AE_ZWEIGHT:
        ++ae_zweight_reads;
        if (fail_ae_zweight) { errno = EIO; return -1; }
        memcpy(w->payload, fake_ae_zweight, sizeof(fake_ae_zweight));
        break;
    case ISP_INNER_GET_AE_STAT:
        ++ae_stat_reads;
        if (fail_ae_stat) { errno = EIO; return -1; }
        memcpy(w->payload, fake_ae_stat, sizeof(fake_ae_stat));
        break;
    case ISP_INNER_GET_AWB_RUN_INFO: memset(w->payload, 0x11, 64); break;
    case ISP_INNER_GET_AWB_STAT: memset(w->payload, 0x22, 9376); break;
    case ISP_INNER_GET_3D_NR_STAT: memset(w->payload, 0x33, 1544); break;
    case ISP_INNER_GET_3D_NR_REF: memcpy(w->payload, fake_ref, sizeof(fake_ref)); break;
    case ISP_INNER_3D_NR_REF: {
        const uint32_t *dims = w->payload;
        assert(dims[0] == 1920 && dims[1] == 1080);
        ++writes;
        break;
    }
    case ISP_INNER_GET_3D_NR_SIZE: memset(w->payload, 0, 12); break;
    default: assert(!"unexpected ioctl");
    }
    return 0;
}

/* All 24 block lengths from the GC20C3 v7 layout. Synthetic content only.
 * Test the whole loader, not merely the WB getter/setter helpers. */
static void test_module_loader(void)
{
    static const uint16_t lengths[24] = {
        316, 212, 888, 4780, 7080, 144, 22, 1750,
        328, 180, 16940, 46608, 348, 108, 8, 14,
        212, 1504, 46, 7208, 1852, 42, 306, 2208
    };
    FILE *f = tmpfile();
    assert(f);
    for (uint16_t i = 0; i < 24; ++i) {
        uint16_t hdr[2] = {i, lengths[i]};
        assert(fwrite(hdr, sizeof(hdr), 1, f) == 1);
        for (size_t j = 0; j < (size_t)lengths[i] - 4; ++j) {
            uint8_t b = (uint8_t)(j % 251 + 1);
            if (i == 4) expected_nr3[j] = b;
            assert(fputc(b, f) != EOF);
        }
    }
    rewind(f);
    testing_module_loader = 1;
    module_writes = 0;
    assert(isp_send_modules(f, "synthetic-profile") == 24);
    assert(module_writes == 30);
    assert(quality_find(ISP_INNER_3D_NR)->sent == 1);
    assert(quality_find(ISP_INNER_3D_NR)->expected ==
           quality_hash(expected_nr3, sizeof(expected_nr3)));
    /* The existing writes are unchanged; the captured bytes must match
     * the synthetic file, with neither new SET nor GET per tone block. */
    const uint16_t tone_modules[] = {10, 17, 7, 22, 13};
    assert(sizeof(tone_modules) / sizeof(tone_modules[0]) == TONE_CAL_COUNT);
    for (size_t i = 0; i < TONE_CAL_COUNT; ++i) {
        struct tone_calibration *t = &g_tone_cal[i];
        size_t size = lengths[tone_modules[i]] - 4;
        uint8_t *expected = malloc(size);
        assert(expected);
        for (size_t j = 0; j < size; ++j)
            expected[j] = (uint8_t)(j % 251 + 1);
        assert(t->size == size && t->nonzero == size &&
               t->sent == 1 && t->result == 0 && t->error == 0);
        assert(t->hash == quality_hash(expected, size));
        assert(!memcmp(t->prefix, expected, sizeof(t->prefix)));
        free(expected);
    }
    testing_module_loader = 0;
    g_quality_profile = 0;
    isp_quality_set_ready(1);
    char report[4096];
    unsigned n = writes, ioctls = total_ioctls;
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(writes == n);
    assert(total_ioctls - ioctls == QUALITY_BLOCKS + 7);
    assert(strstr(report, "ISP WDR_CFG source=calibration size=16936"));
    assert(strstr(report, "ISP LCE_CFG source=calibration size=1500"));
    assert(strstr(report, "ISP Y_GAMMA_CFG source=calibration size=302"));
    assert(strstr(report, "raw=0102030405060708090a0b0c0d0e0f10"));
    assert(strstr(report, "ISP WDR_GET source=driver size=16936"));
    assert(strstr(report, "ISP LCE_GET source=driver size=1500"));

    /* Exercise the largest valid offsets, exact flag masks and mismatch
     * reporting without baking vendor calibration data into the test. */
    memset(fake_wdr, 0, sizeof(fake_wdr));
    memset(fake_lce, 0, sizeof(fake_lce));
    quality_put32(fake_wdr, 1);
    quality_put16(fake_wdr + 4 + 996 + 4, 1);
    quality_put16(fake_wdr + 4 + 16*996 + 988, 1);
    quality_put16(fake_lce + 4 + 0, 1);
    quality_put16(fake_lce + 4 + 16*88 + 2, 1);
    assert(isp_quality_report(report, sizeof(report)) == 0 && writes == n);
    assert(strstr(report, "match=no mode=1 (auto) manual_flags=0/0 auto_flags_4/988=0001/8000 auto_boolean=yes"));
    assert(strstr(report, "match=no mode=0 (manual) manual_flags=1/0 auto_flags_0/2=0000/8000 auto_boolean=yes"));
    quality_put16(fake_lce + 4 + 88, 2);
    assert(isp_quality_report(report, sizeof(report)) == 0 && writes == n);
    assert(strstr(report, "auto_flags_0/2=0000/8000 auto_boolean=no"));
    fail_tone_get = ISP_INNER_GET_WDR;
    assert(isp_quality_report(report, sizeof(report)) == 0 && writes == n);
    assert(strstr(report, "ISP WDR_GET error ret=-1"));
    assert(strstr(report, "ISP LCE_GET source=driver"));
    fail_tone_get = 0;
    tone_find(ISP_INNER_WDR)->size--;
    ioctls = total_ioctls;
    assert(isp_quality_report(report, sizeof(report)) == 0 && writes == n);
    assert(total_ioctls - ioctls == QUALITY_BLOCKS + 6);
    assert(strstr(report, "ISP WDR_GET skipped"));
    tone_find(ISP_INNER_WDR)->size++;
    g_quality_profile = -1;
    ioctls = total_ioctls;
    assert(isp_quality_report(report, sizeof(report)) == 0 && writes == n);
    assert(total_ioctls - ioctls == QUALITY_BLOCKS + 5);
    assert(strstr(report, "ISP WDR_GET skipped"));
    assert(strstr(report, "ISP LCE_GET skipped"));
    g_quality_profile = 0;
    isp_quality_set_ready(0);

    /* A failed original WDR SET is recorded without changing the loader's
     * existing handling of failed SETs or sending a second command. */
    rewind(f);
    testing_module_loader = 1;
    fail_module_cmd = ISP_INNER_WDR;
    module_writes = 0;
    assert(isp_send_modules(f, "synthetic-failed-wdr") == 24);
    assert(module_writes == 30);
    assert(tone_find(ISP_INNER_WDR)->sent == -1);
    assert(tone_find(ISP_INNER_WDR)->result == -1);
    assert(tone_find(ISP_INNER_WDR)->error == EIO);
    assert(tone_find(ISP_INNER_LCE)->sent == 1);
    fail_module_cmd = 0;
    /* Reload starting with an invalid/truncated file cannot expose
     * cached previous profile tone metadata. */
    FILE *empty = tmpfile();
    assert(empty);
    module_writes = 0;
    assert(isp_send_modules(empty, "synthetic-empty") == -1);
    assert(module_writes == 0);
    for (size_t i = 0; i < TONE_CAL_COUNT; ++i) {
        assert(g_tone_cal[i].sent == 0 && g_tone_cal[i].size == 0);
        assert(g_tone_cal[i].hash == 0);
    }
    fclose(empty);
    /* A short calibration block must not be passed to a kernel copy
     * that reads the full verified WDR/LCE struct. */
    for (unsigned k = 0; k < 3; ++k) {
        unsigned stop_mod = k == 0 ? 10 : k == 1 ? 17 : 22;
        FILE *short_conf = tmpfile();
        assert(short_conf);
        for (unsigned i = 0; i <= stop_mod; ++i) {
            uint16_t hdr[2] = {(uint16_t)i,
                (uint16_t)(lengths[i] - (i == stop_mod ? 1 : 0))};
            assert(fwrite(hdr, sizeof(hdr), 1, short_conf) == 1);
            for (size_t j = 0; j < (size_t)hdr[1] - 4; ++j)
                assert(fputc((int)(j % 251 + 1), short_conf) != EOF);
        }
        rewind(short_conf);
        module_writes = 0;
        assert(isp_send_modules(short_conf, "synthetic-short-tone") == -1);
        assert(module_writes == (k == 0 ? 12U : k == 1 ? 20U : 28U));
        assert(tone_find(k == 0 ? ISP_INNER_WDR : k == 1 ? ISP_INNER_LCE : ISP_INNER_Y_GAMMA)->sent == 0);
        fclose(short_conf);
    }
    testing_module_loader = 0;
    fclose(f);
    puts("PASS: tone snapshots, verified GET masks, failure/size guards, reload, no new SETs");
}

/* Use synthetic calibrated fields plus nonzero coefficient sentinels.
 * Production keeps its observed day hashes; test substitutes fixture hashes. */
static void tone_fixture(enum isp_tone_module module)
{
    struct tone_spec *spec = &g_tone_specs[module];
    uint8_t *fake = module == ISP_TONE_WDR ? fake_wdr : fake_lce;
    memset(fake, 0x5c, spec->bytes);
    quality_put32(fake, 1);
    for (unsigned j = 0; j <= 16; ++j) {
        uint8_t *group = fake + 4 + j * spec->stride;
        unsigned active = module == ISP_TONE_WDR && j >= 1 && j <= 10;
        quality_put16(group + spec->flag_a, active);
        quality_put16(group + spec->flag_b, active);
    }
    struct tone_calibration *cal = tone_find(spec->set_cmd);
    tone_capture(cal, fake, spec->bytes);
    cal->sent = 1;
    spec->day_hash = cal->hash;
}

static void test_tone_controls(void)
{
    uint32_t orig_hashes[TONE_SPEC_COUNT];
    for (size_t i = 0; i < TONE_SPEC_COUNT; ++i)
        orig_hashes[i] = g_tone_specs[i].day_hash;
    tone_reset();
    tone_fixture(ISP_TONE_WDR);
    tone_fixture(ISP_TONE_LCE);
    unsigned n = tone_writes;
    g_quality_profile = 0;
    isp_quality_set_ready(0);
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == -1);
    isp_quality_set_ready(1);
    g_quality_profile = 1;
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == -1);
    g_quality_profile = 0;
    struct tone_spec *lce = &g_tone_specs[ISP_TONE_LCE];
    struct tone_spec *wdr = &g_tone_specs[ISP_TONE_WDR];
    lce->day_hash ^= 1;
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == -1 && errno == ENOTSUP);
    lce->day_hash ^= 1;
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_UNKNOWN) == -1);
    assert(tone_writes == n);

    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == 0);
    assert(tone_writes == ++n);
    uint8_t expect_lce[LCE_BYTES];
    memcpy(expect_lce, lce->baseline, sizeof(expect_lce));
    for (unsigned j = 1; j <= 5; ++j)
        quality_put16(expect_lce + 4 + j * 88, 1);
    assert(!memcmp(fake_lce, expect_lce, sizeof(fake_lce)));
    assert(!memcmp(fake_wdr, wdr->baseline, sizeof(fake_wdr)));
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == 0 && tone_writes == n);
    char report[4096];
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(strstr(report, "auto_flags_0/2=001f/0000 auto_boolean=yes override=on"));
    assert(isp_set_tone_experimental(ISP_TONE_WDR, ISP_TONE_OFF) == 0);
    assert(tone_writes == ++n);
    uint8_t expect_wdr[WDR_BYTES];
    memcpy(expect_wdr, wdr->baseline, sizeof(expect_wdr));
    for (unsigned j = 0; j <= 16; ++j) {
        quality_put16(expect_wdr + 4 + j * 996 + 4, 0);
        quality_put16(expect_wdr + 4 + j * 996 + 988, 0);
    }
    assert(!memcmp(fake_wdr, expect_wdr, sizeof(fake_wdr)));
    assert(!memcmp(fake_lce, expect_lce, sizeof(fake_lce)));
    assert(isp_set_tone_experimental(ISP_TONE_WDR, ISP_TONE_ON) == 0);
    assert(tone_writes == ++n);
    assert(!memcmp(fake_wdr, wdr->baseline, sizeof(fake_wdr)));
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_STOCK) == 0);
    assert(tone_writes == ++n);
    assert(!memcmp(fake_lce, lce->baseline, sizeof(fake_lce)));

    for (int fault = 1; fault <= 3; ++fault) {
        tone_fault = fault;
        assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == -1);
        assert(tone_writes == (n += 2));
        assert(lce->override == ISP_TONE_STOCK);
        assert(!memcmp(fake_lce, lce->baseline, sizeof(fake_lce)));
    }
    tone_fault = 4;
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == -1);
    assert(tone_writes == (n += 2) && lce->override == ISP_TONE_UNKNOWN);
    tone_fail_rollback = 0;
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_STOCK) == -1);
    assert(tone_writes == n);
    tone_reset();
    tone_fixture(ISP_TONE_LCE);
    assert(lce->override == ISP_TONE_STOCK);
    fake_lce[100] ^= 1; /* Untracked change: refuse even a stock restore. */
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == -1);
    assert(tone_writes == n && lce->override == ISP_TONE_UNKNOWN);
    tone_reset();
    tone_fixture(ISP_TONE_LCE);
    quality_put16(lce->baseline + 4, 2);
    lce->day_hash = tone_find(ISP_INNER_LCE)->hash =
        quality_hash(lce->baseline, lce->bytes);
    assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == -1 && errno == ENOTSUP);
    assert(tone_writes == n);
    tone_reset();
    for (size_t i = 0; i < TONE_SPEC_COUNT; ++i)
        g_tone_specs[i].day_hash = orig_hashes[i];
    isp_quality_set_ready(0);
    puts("PASS: day-only tone overrides, exact preserved coefficients, rollback and unknown-state guard");
}

static void gamma_fixture(void)
{
    struct tone_spec *spec = &g_tone_specs[ISP_TONE_Y_GAMMA];
    memset(fake_y_gamma, 0x5c, sizeof(fake_y_gamma));
    for (unsigned i = 0; i < Y_GAMMA_POINTS; ++i)
        quality_put16(fake_y_gamma + 2*i, (uint16_t)(i*1023/128));
    quality_put16(fake_y_gamma + Y_GAMMA_FLAG_OFF, 0);
    struct tone_calibration *cal = tone_find(spec->set_cmd);
    tone_capture(cal, fake_y_gamma, sizeof(fake_y_gamma));
    cal->sent = 1;
    spec->day_hash = cal->hash;
}

static void test_y_gamma_controls(void)
{
    struct tone_spec *spec = &g_tone_specs[ISP_TONE_Y_GAMMA];
    uint32_t original_hash = spec->day_hash;
    tone_reset();
    gamma_fixture();
    g_quality_profile = 0;
    isp_quality_set_ready(0);
    unsigned n = tone_writes;
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == -1);
    isp_quality_set_ready(1);
    g_quality_profile = 1;
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == -1);
    g_quality_profile = 0;
    spec->day_hash ^= 1;
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == -1 && errno == ENOTSUP);
    spec->day_hash ^= 1;
    assert(tone_writes == n);

    uint8_t expected[Y_GAMMA_BYTES];
    memcpy(expected, spec->baseline, sizeof(expected));
    quality_put16(expected + Y_GAMMA_FLAG_OFF, 1);
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == 0);
    assert(tone_writes == ++n && !memcmp(fake_y_gamma, expected, sizeof(expected)));
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == 0 && tone_writes == n);
    char report[4096];
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(strstr(report, "ISP Y_GAMMA_GET source=driver size=302"));
    assert(strstr(report, "match=no flag290=1 curve_0_16_32_64_128="));
    assert(tone_writes == n);
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_STOCK) == 0);
    assert(tone_writes == ++n && !memcmp(fake_y_gamma, spec->baseline, sizeof(expected)));
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_OFF) == 0 && tone_writes == n);

    for (int fault = 1; fault <= 3; ++fault) {
        tone_fault = fault;
        assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == -1);
        assert(tone_writes == (n += 2));
        assert(!memcmp(fake_y_gamma, spec->baseline, sizeof(expected)));
    }
    tone_fault = 4;
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == -1);
    assert(tone_writes == (n += 2) && spec->override == ISP_TONE_UNKNOWN);
    tone_fail_rollback = 0;
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_STOCK) == -1);
    assert(tone_writes == n);
    tone_reset();
    gamma_fixture();
    fake_y_gamma[100] ^= 1;
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == -1);
    assert(tone_writes == n && spec->override == ISP_TONE_UNKNOWN);

    tone_reset();
    gamma_fixture();
    quality_put16(spec->baseline + 20, 1024);
    spec->day_hash = tone_find(ISP_INNER_Y_GAMMA)->hash =
        quality_hash(spec->baseline, spec->bytes);
    assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == -1 && errno == ENOTSUP);
    assert(tone_writes == n);
    tone_reset();
    spec->day_hash = original_hash;
    isp_quality_set_ready(0);
    puts("PASS: Y gamma exact one-field A/B, guards, no-op, rollback and unknown-state lockout");
}

static void test_ae_hist_readback(void)
{
    tone_reset();
    struct tone_calibration *wdr = tone_find(ISP_INNER_WDR);
    struct tone_calibration *lce = tone_find(ISP_INNER_LCE);
    wdr->size = WDR_BYTES; wdr->sent = 1; wdr->hash = UINT32_C(0xf8ecb136);
    lce->size = LCE_BYTES; lce->sent = 1; lce->hash = UINT32_C(0xa6d2bd38);
    memset(fake_ae_stat, 0, sizeof(fake_ae_stat));
    uint8_t *raw = fake_ae_stat;
    uint8_t *rgb = raw + AE_HIST_BLOCK_BYTES;
    uint8_t *yuv = rgb + AE_HIST_BLOCK_BYTES;
    quality_put32(raw, 5);
    quality_put32(raw + 128 * 4, 50);
    quality_put32(raw + 255 * 4, 45);
    quality_put32(raw + 256 * 4, 12345);
    quality_put32(rgb + 16 * 4, UINT32_MAX);
    quality_put32(rgb + 240 * 4, UINT32_MAX);
    quality_put32(yuv + 256 * 4, 7);

    char report[4096];
    unsigned n = writes, t = tone_writes, reads = ae_stat_reads;
    g_quality_profile = 0;
    isp_quality_set_ready(1);
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_stat_reads == ++reads && writes == n && tone_writes == t);
    assert(strstr(report, "ISP AE_HIST_RAW samples=100 mean_x10=1788 p05=0 p50=128 p95=255 dark_pm=50 bright_pm=450 accumulator=12345 bins16_pm=50,0,0,0,0,0,0,0,500,0,0,0,0,0,0,450"));
    assert(strstr(report, "ISP AE_HIST_RGB samples=8589934590 mean_x10=1280 p05=16 p50=16 p95=240 dark_pm=0 bright_pm=500"));
    assert(strstr(report, "ISP AE_HIST_YUV unavailable samples=0 accumulator=7"));
    quality_put32(yuv + 50 * 4, 1);
    quality_put32(yuv + 256 * 4, 50);
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_stat_reads == ++reads);
    assert(strstr(report, "ISP AE_HIST_YUV samples=1 mean_x10=500 p05=50 p50=50 p95=50 dark_pm=0 bright_pm=0 accumulator=50"));

    /* Every summary must fit control.c's 256-byte reply buffer, including
     * the largest allowed counter widths. */
    memset(fake_ae_stat, 0xff, sizeof(fake_ae_stat));
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_stat_reads == ++reads);
    assert(strstr(report, "samples=1099511627520 mean_x10=1275 p05=12 p50=127 p95=243"));
    for (char *line = strstr(report, "ISP AE_HIST_"); line && !strncmp(line, "ISP AE_HIST_", 12); ) {
        char *end = strchr(line, '\n');
        assert(end && end - line < 254);
        line = end + 1;
    }
    fail_ae_stat = 1;
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_stat_reads == ++reads);
    assert(strstr(report, "ISP AE_HIST GET error ret=-1"));
    fail_ae_stat = 0;
    lce->hash ^= 1;
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_stat_reads == reads);
    assert(strstr(report, "ISP AE_HIST skipped"));
    lce->hash ^= 1;
    g_quality_profile = 1; /* Day fingerprints in night must not pass. */
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_stat_reads == reads);
    wdr->hash = UINT32_C(0x07759a69);
    lce->hash = UINT32_C(0x0d3cdef0);
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_stat_reads == ++reads);
    g_quality_profile = -1;
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_stat_reads == reads);
    assert(writes == n && tone_writes == t);
    isp_quality_set_ready(0);
    tone_reset();
    puts("PASS: AE histogram full ABI, percentiles, zero/maximum counts, bounded reply, errors and read-only compatibility guards");
}

static void test_ae_zweight_readback(void)
{
    tone_reset();
    struct tone_calibration *wdr = tone_find(ISP_INNER_WDR);
    struct tone_calibration *lce = tone_find(ISP_INNER_LCE);
    wdr->sent = lce->sent = 1;
    wdr->size = WDR_BYTES;
    lce->size = LCE_BYTES;
    wdr->hash = UINT32_C(0xf8ecb136);
    lce->hash = UINT32_C(0xa6d2bd38);
    g_quality_profile = 0;
    isp_quality_set_ready(1);
    memset(fake_ae_zweight, 0, sizeof(fake_ae_zweight));
    char report[4096];
    unsigned reads = ae_zweight_reads, n = writes, t = tone_writes;
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_zweight_reads == ++reads);
    assert(strstr(report, "rows=8 cols=16 blend_raw=0 nonzero=0 min=0 max=0"));
    quality_put16(fake_ae_zweight, 1);
    quality_put16(fake_ae_zweight + 2 * 15, 2);
    quality_put16(fake_ae_zweight + 2 * 16, 3);
    quality_put16(fake_ae_zweight + 2 * 127, UINT16_MAX);
    quality_put16(fake_ae_zweight + 256, UINT16_MAX);
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_zweight_reads == ++reads);
    assert(strstr(report, "rows=8 cols=16 blend_raw=65535 nonzero=4 min=0 max=65535"));
    assert(strstr(report, "ISP AE_ZWEIGHT_MASK 1000000000000001/1000000000000000/0000000000000000/0000000000000000/0000000000000000/0000000000000000/0000000000000000/0000000000000001\n"));
    fail_ae_zweight = 1;
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_zweight_reads == ++reads);
    assert(strstr(report, "ISP AE_ZWEIGHT GET error"));
    assert(!strstr(report, "ISP AE_ZWEIGHT_MASK"));
    fail_ae_zweight = 0;
    lce->hash ^= 1;
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_zweight_reads == reads);
    assert(strstr(report, "ISP AE_ZWEIGHT skipped"));
    lce->hash ^= 1;
    g_quality_profile = 1;
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_zweight_reads == reads);
    wdr->hash = UINT32_C(0x07759a69);
    lce->hash = UINT32_C(0x0d3cdef0);
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(ae_zweight_reads == ++reads);
    assert(writes == n && tone_writes == t);
    isp_quality_set_ready(0);
    g_quality_profile = -1;
    tone_reset();
    puts("PASS: extended AE zone readback, 258-byte ABI, orientation, failures and profile gates; no writes");
}

/* Test the payload without hardware or a calibration fixture. */
static void test_meter_payload(void)
{
    uint8_t mask[AE_ZWEIGHT_BYTES];
    meter_build_payload(ISP_METER_STOCK, mask);
    assert(!quality_nonzero(mask, sizeof(mask)));
    meter_build_payload(ISP_METER_CENTER, mask);
    assert(quality_u16(mask + 256) == 4);
    unsigned n = 0;
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 16; ++x) {
            unsigned expected = y >= 2 && y < 6 && x >= 4 && x < 12;
            assert(quality_u16(mask + 2 * (y * 16 + x)) == expected);
            n += expected;
        }
    assert(n == 32);
    meter_build_payload(ISP_METER_WIDE, mask);
    assert(quality_u16(mask + 256) == 4);
    n = 0;
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 16; ++x) {
            unsigned expected = x >= 2 && x < 14;
            assert(quality_u16(mask + 2 * (y * 16 + x)) == expected);
            n += expected;
        }
    assert(n == 96);
    assert(isp_set_meter_experimental(ISP_METER_UNKNOWN) == -1 && errno == EINVAL);
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1);
    assert(isp_set_meter_experimental(ISP_METER_WIDE) == -1);
    puts("PASS: bounded symmetric 32/96-zone masks, fixed 4/16 blend, stock and invalid mode");
}

/* The supplied day calibration exercises the production fingerprint gate.
 * Mock cache writes only; no actual device or firmware binary needed. */
static void test_real_meter_controls(void)
{
    assert(g_quality_ready && g_quality_profile == 0 && g_meter_cal_verified);
    assert(quality_hash(fake_exposure + AE_GRID_INDEX_OFF, AE_GRID_BYTES) == AE_DAY_GRID_HASH);
    uint8_t original[AE_EXPOSURE_BYTES], center[AE_ZWEIGHT_BYTES], stock[AE_ZWEIGHT_BYTES], wide[AE_ZWEIGHT_BYTES];
    memcpy(original, fake_exposure, sizeof(original));
    meter_build_payload(ISP_METER_CENTER, center);
    meter_build_payload(ISP_METER_STOCK, stock);
    meter_build_payload(ISP_METER_WIDE, wide);
    /* Predict the driver's positive-grid arithmetic, independent of the
     * mocked ioctl. Check the near-preserved sum against real calibration. */
    unsigned base_sum = 0, center_sum = 0, wide_sum = 0;
    for (unsigned i = 0; i < AE_ZONE_COUNT; ++i) {
        unsigned base = quality_u16(original + AE_GRID_INDEX_OFF + 4 + 2*i);
        assert(base >= 1 && base <= 15);
        base_sum += base;
        center_sum += (12 * base + 60 * quality_u16(center + 2*i)) / 16;
        wide_sum += (12 * base + 60 * quality_u16(wide + 2*i)) / 16;
    }
    assert(base_sum == 1328 && center_sum == 1076 && wide_sum == 1324);
    memcpy(fake_ae_zweight, stock, sizeof(stock));
    g_meter_mode = ISP_METER_STOCK;
    g_meter_touched = 0;
    unsigned n = meter_writes, e = exposure_writes;
    assert(isp_set_meter_experimental(ISP_METER_STOCK) == 0 && meter_writes == n);
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == 0 && meter_writes == ++n);
    assert(!memcmp(fake_ae_zweight, center, sizeof(center)));
    assert(g_meter_mode == ISP_METER_CENTER && g_meter_touched);
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == 0 && meter_writes == n);
    char report[4096];
    unsigned reads = exposure_reads;
    assert(isp_quality_report(report, sizeof(report)) == 0 && exposure_reads == reads);
    assert(strstr(report, "blend_raw=4 nonzero=32 min=0 max=1"));
    assert(strstr(report, "ISP AE_METER override=center cache_match=yes day_grid_cal=verified"));
    assert(isp_set_meter_experimental(ISP_METER_WIDE) == 0 && meter_writes == ++n);
    assert(!memcmp(fake_ae_zweight, wide, sizeof(wide)));
    assert(g_meter_mode == ISP_METER_WIDE && g_meter_touched);
    assert(isp_set_meter_experimental(ISP_METER_WIDE) == 0 && meter_writes == n);
    assert(isp_quality_report(report, sizeof(report)) == 0 && exposure_reads == reads + 2);
    assert(strstr(report, "blend_raw=4 nonzero=96 min=0 max=1"));
    assert(strstr(report, "ISP AE_METER override=wide cache_match=yes day_grid_cal=verified"));
    /* Failed switch from WIDE to CENTER must restore WIDE, not stock. */
    meter_fault = 2;
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1 && errno == EIO);
    n += 2;
    assert(meter_writes == n && g_meter_mode == ISP_METER_WIDE && g_meter_touched);
    assert(!memcmp(fake_ae_zweight, wide, sizeof(wide)));
    assert(isp_set_meter_experimental(ISP_METER_STOCK) == 0 && meter_writes == ++n);
    assert(!memcmp(fake_ae_zweight, stock, sizeof(stock)) && !g_meter_touched);
    assert(!memcmp(fake_exposure, original, sizeof(original)) && exposure_writes == e);

    /* No writes when the live grid, calibration, or GET cannot be verified. */
    fake_exposure[AE_GRID_INDEX_OFF] ^= 1;
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1 && errno == ENOTSUP);
    fake_exposure[AE_GRID_INDEX_OFF] ^= 1;
    fake_exposure[AE_GRID_INDEX_OFF + 4] ^= 1;
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1 && errno == ENOTSUP);
    fake_exposure[AE_GRID_INDEX_OFF + 4] ^= 1;
    fail_exposure_get = 1;
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1);
    fail_exposure_get = 0;
    g_meter_cal_verified = 0;
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1 && errno == ENOTSUP);
    g_meter_cal_verified = 1;
    g_quality_profile = 1;
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1 && errno == EAGAIN);
    g_quality_profile = 0;
    assert(meter_writes == n);

    /* Roll back both silently dropped and partially successful SETs. */
    for (int fault = 1; fault <= 2; ++fault) {
        meter_fault = fault;
        assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1 && errno == EIO);
        n += 2;
        assert(meter_writes == n && g_meter_mode == ISP_METER_STOCK && !g_meter_touched);
        assert(!memcmp(fake_ae_zweight, stock, sizeof(stock)));
    }
    assert(isp_set_meter_experimental(ISP_METER_WIDE) == 0 && meter_writes == ++n);
    /* Existing runtime exposure SET triggers one verified restore first. */
    assert(isp_tunnel(ISP_INNER_SET_EXPOSURE, original) == 0);
    assert(exposure_writes == ++e && meter_writes == ++n);
    assert(g_meter_mode == ISP_METER_STOCK && !g_meter_touched);
    assert(!memcmp(fake_ae_zweight, stock, sizeof(stock)));
    assert(isp_tunnel(ISP_INNER_SET_EXPOSURE, original) == 0 && exposure_writes == ++e);
    assert(meter_writes == n); /* Stock path adds no writes. */
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == 0 && meter_writes == ++n);
    /* Same helper used by both profile reload entry points. */
    pthread_mutex_lock(&g_quality_lock);
    meter_restore_before_exposure_unlocked();
    pthread_mutex_unlock(&g_quality_lock);
    assert(meter_writes == ++n && !g_meter_touched && g_meter_mode == ISP_METER_STOCK);
    assert(!memcmp(fake_ae_zweight, stock, sizeof(stock)));

    /* Unknown external cache: never overwrite it. */
    fake_ae_zweight[1] = 1;
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1 && meter_writes == n);
    assert(g_meter_mode == ISP_METER_UNKNOWN && !g_meter_touched);
    assert(isp_set_meter_experimental(ISP_METER_STOCK) == -1 && meter_writes == n);
    meter_restore_before_exposure_unlocked();
    assert(meter_writes == n && fake_ae_zweight[1] == 1);
    /* Simulate a fresh process for the failed-rollback case. */
    memcpy(fake_ae_zweight, stock, sizeof(stock));
    g_meter_mode = ISP_METER_STOCK;
    meter_fault = 3;
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1);
    n += 2;
    assert(meter_writes == n && g_meter_mode == ISP_METER_UNKNOWN && g_meter_touched);
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == -1 && meter_writes == n);
    assert(isp_tunnel(ISP_INNER_SET_EXPOSURE, original) == 0 && exposure_writes == ++e);
    assert(meter_writes == ++n && g_meter_mode == ISP_METER_UNKNOWN);
    meter_fail_rollback = 0;
    meter_restore_before_exposure_unlocked();
    assert(meter_writes == ++n && g_meter_mode == ISP_METER_STOCK && !g_meter_touched);
    assert(!memcmp(fake_ae_zweight, stock, sizeof(stock)));
    puts("PASS: real day grid guard, center/wide/stock, rollback/lockout, restore before exposure, no new exposure writes");
}

/* Verified day calibration fixture, copied only by the mock loader.
 * No exposure writes on startup, invalid requests or read-only diagnostics. */
static void test_real_exposure_controls(void)
{
    assert(g_quality_ready && g_quality_profile == 0 && g_ae_stock_valid);
    assert(g_ae_stock[0] == 2284 && g_ae_stock_min == 2 && g_ae_stock_step == 342);
    assert(g_ae_stock[1] == 4 && g_ae_stock[2] == 5 && g_ae_stock[3] == 16);
    unsigned n = exposure_writes;
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == -1 && errno == EAGAIN);
    assert(isp_apply_conf_sensor_fps() == 0 && exposure_writes == n);
    uint8_t original[AE_EXPOSURE_BYTES], expected[AE_EXPOSURE_BYTES];
    memcpy(original, fake_exposure, sizeof(original));
    char report[256];
    assert(isp_ae_report(report, sizeof(report)) == 0 && exposure_writes == n);
    assert(strstr(report, "max=2284 min=2 step=342 stable=4 hold=5 speed=16"));
    assert(strstr(report, "stock=2284/4/5/16 requested=0/0/0/0 match=yes"));
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 0) == 0 && exposure_writes == n);
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1) == -1 && errno == ERANGE);
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 2285) == -1 && errno == ERANGE);
    assert(isp_ae_set_override(ISP_AE_SPEED, 26) == -1 && errno == ERANGE);
    assert(isp_ae_set_override(ISP_AE_FIELDS, 0) == -1 && errno == EINVAL);
    assert(exposure_writes == n);

    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == 0 && exposure_writes == ++n);
    memcpy(expected, original, sizeof(expected));
    quality_put32(expected + 28, 1026);
    assert(!memcmp(expected, fake_exposure, sizeof(expected)));
    assert(isp_ae_report(report, sizeof(report)) == 0);
    assert(strstr(report, "max=1026"));
    assert(strstr(report, "requested=1026/0/0/0 match=yes"));
    assert(isp_ae_set_override(ISP_AE_SPEED, 10) == 0 && exposure_writes == ++n);
    quality_put32(expected + 72, 10);
    assert(!memcmp(expected, fake_exposure, sizeof(expected)));
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 0) == 0 && exposure_writes == ++n);
    quality_put32(expected + 28, 2284);
    assert(!memcmp(expected, fake_exposure, sizeof(expected)));
    assert(isp_ae_set_override(ISP_AE_SPEED, 0) == 0 && exposure_writes == ++n);
    assert(!memcmp(original, fake_exposure, sizeof(original)));
    assert(isp_ae_set_override(ISP_AE_STABLE_RANGE, 10) == 0 && exposure_writes == ++n);
    assert(isp_ae_set_override(ISP_AE_HOLD_RANGE, 10) == 0 && exposure_writes == ++n);
    assert(isp_ae_set_override(ISP_AE_STABLE_RANGE, 0) == 0 && exposure_writes == ++n);
    assert(isp_ae_set_override(ISP_AE_HOLD_RANGE, 0) == 0 && exposure_writes == ++n);
    assert(!memcmp(original, fake_exposure, sizeof(original)));

    g_quality_profile = 1;
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == -1 && errno == EAGAIN);
    g_quality_profile = 0;
    assert(isp_set_meter_experimental(ISP_METER_CENTER) == 0);
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == -1 && errno == EBUSY);
    assert(isp_set_meter_experimental(ISP_METER_STOCK) == 0);
    fail_exposure_get = 1;
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == -1);
    fail_exposure_get = 0;
    assert(exposure_writes == n);

    /* A dropped or partial write must not become an OK or a requested value. */
    for (int fault = 1; fault <= 2; ++fault) {
        exposure_fault = fault;
        assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == -1 && errno == EIO);
        n += 2;
        assert(exposure_writes == n && !g_ae_unknown && !g_ae_requested[0]);
        assert(!memcmp(original, fake_exposure, sizeof(original)));
    }
    exposure_fault = 3;
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == -1 && errno == EIO);
    n += 2;
    assert(g_ae_unknown && exposure_writes == n);
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 0) == -1 && exposure_writes == n);
    exposure_fail_rollback = 0;
    assert(isp_ae_report(report, sizeof(report)) == 0 && strstr(report, "match=no"));

    /* A real profile loader clears the experiment and recaptures calibration.
     * Mimic its reset and the successful exact stock SET in the mock. */
    ae_cal_reset_unlocked();
    memcpy(fake_exposure, original, sizeof(original));
    ae_cal_capture_unlocked(original, 1);
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == -1 && errno == EAGAIN);
    assert(isp_apply_conf_sensor_fps() == 0);
    quality_put32(fake_exposure + 28, 2000);
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == -1 && g_ae_unknown);
    assert(exposure_writes == n);
    ae_cal_reset_unlocked();
    memcpy(fake_exposure, original, sizeof(original));
    ae_cal_capture_unlocked(original, 1);
    assert(isp_apply_conf_sensor_fps() == 0);
    assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == 0);
    /* Leave this active for the following (night) calibration reload. */
    puts("PASS: verified exposure limits, cache readback, per-field stock, invalid values, rollback/lockout");
}

/* Optional local check of the actual camera's sensor_isp.conf: no vendor
 * bytes embedded in the test. Exercises the same loader for each profile. */
static void test_real_profiles(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    unsigned profiles = 0;
    for (;;) {
        uint8_t header[ISP_CONF_HEADER_SIZE];
        size_t n = fread(header, 1, sizeof(header), f);
        if (!n) break;
        assert(n == sizeof(header));
        long start = ftell(f);
        for (int i = 0; i <= 4; ++i) {
            uint16_t hdr[2];
            assert(fread(hdr, sizeof(hdr), 1, f) == 1);
            assert(hdr[0] == i && hdr[1] >= 4);
            if (i == 4) {
                assert(hdr[1] == 7080);
                memset(expected_nr3, 0, sizeof(expected_nr3));
                assert(fread(expected_nr3, 1, 7076, f) == 7076);
            } else assert(fseek(f, hdr[1]-4, SEEK_CUR) == 0);
        }
        assert(fseek(f, start, SEEK_SET) == 0);
        ae_cal_reset_unlocked();
        testing_module_loader = 1;
        module_writes = 0;
        assert(isp_send_modules(f, "real-profile") == 24);
        assert(module_writes == 30);
        testing_module_loader = 0;
        if (profiles <= 1) {
            g_quality_profile = (int)profiles;
            isp_quality_set_ready(1);
            char report[4096];
            if (profiles == 1) {
                char exposure_report[256];
                assert(g_ae_stock[0] == 3426 && g_ae_requested[0] == 0 && !g_ae_unknown);
                assert(isp_apply_conf_sensor_fps() == 0);
                assert(isp_ae_report(exposure_report, sizeof(exposure_report)) == 0);
                assert(strstr(exposure_report, "profile=night max=3426"));
                assert(strstr(exposure_report, "requested=0/0/0/0 match=yes"));
                assert(isp_ae_set_override(ISP_AE_EXP_MAX, 1026) == -1 && errno == EAGAIN);
            }
            /* Independent synthetic nonempty histogram fixture. */
            memset(fake_ae_stat, 0, sizeof(fake_ae_stat));
            for (unsigned j = 0; j < 3; ++j)
                quality_put32(fake_ae_stat + j * AE_HIST_BLOCK_BYTES, 1);
            unsigned reads = ae_stat_reads, before = tone_writes;
            assert(isp_quality_report(report, sizeof(report)) == 0);
            assert(ae_stat_reads == reads + 1 && tone_writes == before);
            assert(strstr(report, "ISP AE_HIST_RAW samples="));
            assert(strstr(report, "ISP AE_HIST_YUV samples="));
            assert(strstr(report, "ISP AE_ZWEIGHT source=cache size=258"));
            assert(strstr(report, "ISP Y_GAMMA_GET source=driver size=302"));
            assert(strstr(report, "match=yes flag290=0"));
            /* Worst-case histogram totals and long numbers alongside
             * all original and new tone readbacks must fit 4096 bytes. */
            memset(fake_ae_stat, 0xff, sizeof(fake_ae_stat));
            assert(isp_quality_report(report, sizeof(report)) == 0);
            assert(strstr(report, "ISP 3DNR_SIZE"));
            memset(fake_ae_stat, 0, sizeof(fake_ae_stat));
            isp_quality_set_ready(0);
        }
        if (profiles == 0) {
            g_quality_profile = 0;
            isp_quality_set_ready(1);
            test_real_meter_controls();
            test_real_exposure_controls();
            assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_ON) == 0);
            assert(isp_set_tone_experimental(ISP_TONE_WDR, ISP_TONE_OFF) == 0);
            assert(isp_set_tone_experimental(ISP_TONE_WDR, ISP_TONE_STOCK) == 0);
            assert(isp_set_tone_experimental(ISP_TONE_LCE, ISP_TONE_STOCK) == 0);
            assert(!memcmp(fake_lce, g_lce_baseline, sizeof(fake_lce)));
            assert(!memcmp(fake_wdr, g_wdr_baseline, sizeof(fake_wdr)));
            uint8_t enabled[Y_GAMMA_BYTES];
            memcpy(enabled, g_y_gamma_baseline, sizeof(enabled));
            quality_put16(enabled + Y_GAMMA_FLAG_OFF, 1);
            assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_ON) == 0);
            assert(!memcmp(fake_y_gamma, enabled, sizeof(enabled)));
            assert(isp_set_tone_experimental(ISP_TONE_Y_GAMMA, ISP_TONE_STOCK) == 0);
            assert(!memcmp(fake_y_gamma, g_y_gamma_baseline, sizeof(fake_y_gamma)));
            isp_quality_set_ready(0);
        }
        assert(fseek(f, start, SEEK_SET) == 0);
        assert(isp_skip_subfile_data(f) == 0);
        ++profiles;
    }
    assert(profiles > 0);
    printf("PASS: %u real configuration profiles\n", profiles);
    fclose(f);
}

static void test_nr3_dma(void)
{
    g_quality_profile = 0;
    isp_quality_set_ready(0);
    quality_find(ISP_INNER_3D_NR)->sent = 1;

    fake_ref[0] = 1;
    assert(isp_3dnr_prepare_experimental() == -1 && errno == EBUSY);
    assert(fake_map_calls == 0);
    memset(fake_ref, 0, sizeof(fake_ref));

    fake_map_fail = 1;
    assert(isp_3dnr_prepare_experimental() == -1 && errno == ENOMEM);
    assert(fake_map_calls == 1 && g_nr3_map == MAP_FAILED);
    fake_map_fail = 0;

    fake_map_no_ref = 1;
    assert(isp_3dnr_prepare_experimental() == -1 && errno == EIO);
    assert(fake_map_calls == 2 && g_nr3_map != MAP_FAILED && !g_nr3_verified);
    isp_3dnr_release();
    assert(fake_unmap_calls == 1);
    fake_map_no_ref = 0;

    assert(isp_3dnr_prepare_experimental() == 0);
    assert(g_nr3_verified && g_nr3_page_len == 3891200);
    assert(fake_map_calls == 3);
    assert(isp_3dnr_validate_ref(fake_ref, g_nr3_page_len));
    ++fake_ref[2]; /* Wrong stride/address relationship must be rejected. */
    assert(!isp_3dnr_validate_ref(fake_ref, g_nr3_page_len));
    --fake_ref[2];
    assert(isp_3dnr_prepare_experimental() == -1 && fake_map_calls == 3);

    isp_quality_set_ready(1);
    char report[4096];
    unsigned n = writes;
    assert(isp_quality_report(report, sizeof(report)) == 0 && writes == n);
    assert(strstr(report, "ISP 3DNR_DMA mapped=1 verified=1 bytes=3891200"));
    assert(strstr(report, "ISP 3DNR_REF mapped=1/1/1 lengths=2594132/648532/648532"));
    isp_quality_set_ready(0);
    isp_3dnr_release();
    assert(fake_unmap_calls == 2 && g_nr3_map == MAP_FAILED);
    assert(!g_nr3_verified && g_nr3_page_len == 0);
    puts("PASS: optional DMA allocation, zero/invalid refs rejection, cleanup, read-only report");
}

int main(int argc, char **argv)
{
    char report[4096];
    uint8_t original[WB_BYTES], expected[WB_BYTES], before[WB_BYTES];
    memset(fake_wb, 0x5a, sizeof(fake_wb));
    quality_put32(fake_wb, 1);
    quality_put32(fake_wb + 4, 2);
    quality_put32(fake_wb + 8, 1);
    memcpy(original, fake_wb, sizeof(original));
    assert(isp_quality_report(report, sizeof(report)) == -1 && errno == EAGAIN);
    assert(isp_set_awb_experimental(1) == -1 && writes == 0);

    g_quality_profile = 0;
    for (size_t i = 0; i < QUALITY_BLOCKS; ++i)
        g_quality_blocks[i].sent = 1;
    g_quality_blocks[0].expected = quality_hash(original, sizeof(original));
    /* Boot policy may select calibrated day AWB before STREAMON; the
     * live control endpoint still cannot write before ready. */
    assert(isp_apply_day_wb_unlocked(1) == 0 && writes == 0);
    assert(isp_apply_day_wb_unlocked(0) == 0 && writes == 1);
    assert(quality_u32(fake_wb + 8) == 0);
    assert(isp_apply_day_wb_unlocked(1) == 0 && writes == 2);
    assert(quality_u32(fake_wb + 8) == 1);
    assert(isp_set_awb_experimental(0) == -1 && errno == EAGAIN);
    isp_quality_set_ready(1);
    assert(isp_set_wb_manual(460, 256, 504) == 0);
    memcpy(expected, original, sizeof(expected));
    quality_put32(expected + 8, 0);
    quality_put16(expected + 12, 460);
    quality_put16(expected + 14, 256);
    quality_put16(expected + 16, 504);
    assert(!memcmp(expected, fake_wb, sizeof(expected)));

    unsigned n = writes;
    assert(isp_quality_report(report, sizeof(report)) == 0);
    assert(writes == n);
    assert(strstr(report, "ISP profile=day"));
    assert(strstr(report, "ISP WB mode=0 (manual)"));
    assert(strstr(report, "table_nonzero=1992"));
    assert(strstr(report, "ISP 3DNR_REF mapped=0/0/0 lengths=0/0/0"));
    assert(isp_quality_report(report, 10) == -1 && errno == ENOSPC);
    assert(writes == n);

    assert(isp_set_awb_experimental(1) == 0);
    quality_put32(expected + 8, 1);
    assert(!memcmp(expected, fake_wb, sizeof(expected)));
    assert(isp_set_awb_experimental(0) == 0);
    quality_put32(expected + 8, 0);
    assert(!memcmp(expected, fake_wb, sizeof(expected)));

    n = writes;
    g_quality_profile = 1;
    assert(isp_set_awb_experimental(1) == -1 && writes == n);
    g_quality_profile = 0;
    g_quality_blocks[1].sent = -1;
    assert(isp_set_awb_experimental(1) == -1 && writes == n);
    g_quality_blocks[1].sent = 1;
    quality_put32(fake_wb, 999);
    assert(isp_set_awb_experimental(1) == -1 && writes == n);
    memcpy(fake_wb, expected, sizeof(expected));
    memset(fake_wb + AWB_TABLE_OFFSET, 0, WB_BYTES - AWB_TABLE_OFFSET);
    assert(isp_set_awb_experimental(1) == -1 && writes == n);

    memcpy(fake_wb, expected, sizeof(expected));
    memcpy(before, fake_wb, sizeof(before));
    ignore_next_set = 1;
    assert(isp_set_awb_experimental(1) == -1 && writes == n + 2);
    assert(!memcmp(before, fake_wb, sizeof(before)));
    n = writes;
    fail_next_get_after_set = 1;
    assert(isp_set_awb_experimental(1) == -1 && writes == n + 2);
    assert(!memcmp(before, fake_wb, sizeof(before)));
    test_module_loader();
    test_tone_controls();
    test_y_gamma_controls();
    test_ae_hist_readback();
    test_ae_zweight_readback();
    test_meter_payload();
    if (argc > 1) test_real_profiles(argv[1]);
    test_nr3_dma();
    puts("PASS: WB preservation, A/B switching, guards, rollback, read-only diagnostics, 24-module load");
    return 0;
}
