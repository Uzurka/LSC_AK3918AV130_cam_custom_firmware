/* Host-only test: no device is opened or ioctl sent to real hardware.
 * cc -std=gnu99 -Wall -Wextra -Werror tests/venc_bitrate_test.c -o /tmp/venc-bitrate-test
 */
#include <assert.h>
#include <stdarg.h>
#include <stdlib.h>
#include "../venc.c"

int g_venc_fd = -1;
int g_chn0_fd = 22;
void *g_venc_virt;
uint32_t g_venc_phys;
static struct venc_create_enc_req captured;
static unsigned create_calls;

int ioctl(int fd, unsigned long request, ...)
{
    assert(fd == g_chn0_fd && request == VENC_IOCTL_CREATE_ENC);
    va_list ap;
    va_start(ap, request);
    memcpy(&captured, va_arg(ap, struct venc_create_enc_req *), sizeof(captured));
    va_end(ap);
    ++create_calls;
    return 0;
}

int main(void)
{
    assert(venc_get_max_kbps() == 1536);
    assert(venc_get_maxqp() == 43);
    assert(venc_create_encoder() == 0 && create_calls == 1);
    struct venc_create_enc_req baseline = captured;
    assert(baseline.enc.max_kbps_vbrp == 1536);
    assert(baseline.enc.qp2 == 43);
    assert(baseline.enc.rc_mode == VENC_RC_VBRP);
    assert(baseline.rc.minqp == 28 && baseline.rc.maxqp == 43);

    const unsigned rates[] = {1536, 2304, 3072};
    const unsigned qps[] = {36, 43};
    for (unsigned i = 0; i < sizeof(rates)/sizeof(rates[0]); ++i) {
        for (unsigned j = 0; j < sizeof(qps)/sizeof(qps[0]); ++j) {
            venc_select_quality(rates[i], qps[j]);
            assert(venc_get_max_kbps() == rates[i]);
            assert(venc_get_maxqp() == qps[j]);
            assert(venc_create_encoder() == 0);
            assert(captured.enc.max_kbps_vbrp == rates[i]);
            assert(captured.enc.qp2 == qps[j]);
            assert(captured.enc.qp_or_kbps == 28 && captured.rc.maxqp == 43);
            captured.enc.max_kbps_vbrp = 1536;
            captured.enc.qp2 = 43;
            assert(!memcmp(&captured, &baseline, sizeof(baseline)));
        }
    }
    venc_select_quality(4096, 28);
    assert(venc_get_max_kbps() == 1536 && venc_get_maxqp() == 43);
    assert(venc_create_encoder() == 0);
    assert(!memcmp(&captured, &baseline, sizeof(baseline)));
    puts("PASS: VENC policy only changes the two verified high-level VBR+ fields");
    return 0;
}
