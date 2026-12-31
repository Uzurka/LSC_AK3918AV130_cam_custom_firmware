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
static unsigned writes;
static int ignore_next_set;
static int fail_next_get_after_set;
static int testing_module_loader;
static unsigned module_writes;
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
    testing_module_loader = 0;
    fclose(f);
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
        testing_module_loader = 1;
        module_writes = 0;
        assert(isp_send_modules(f, "real-profile") == 24);
        assert(module_writes == 30);
        testing_module_loader = 0;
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
    if (argc > 1) test_real_profiles(argv[1]);
    test_nr3_dma();
    puts("PASS: WB preservation, A/B switching, guards, rollback, read-only diagnostics, 24-module load");
    return 0;
}
