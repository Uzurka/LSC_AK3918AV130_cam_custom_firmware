/* Host-only test: temporary directory in place of camera CONFIG. */
#include <assert.h>
#include <stdlib.h>
#include "../image_quality.c"

static void put(const char *path, const char *value, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    assert(write(fd, value, strlen(value)) == (ssize_t)strlen(value));
    assert(fchmod(fd, mode) == 0 && close(fd) == 0);
}

static void same(struct image_quality a, struct image_quality b)
{
    assert(a.nr3d == b.nr3d && a.awb_day == b.awb_day &&
           a.max_kbps == b.max_kbps && a.maxqp == b.maxqp);
}

int main(void)
{
    char dir[] = "/tmp/lsc-image-quality-XXXXXX";
    char config[160], pending[160], other[160];
    assert(mkdtemp(dir));
    snprintf(config, sizeof(config), "%s/%s", dir, QUALITY_CONFIG_FILE);
    snprintf(pending, sizeof(pending), "%s/%s", dir, QUALITY_PENDING_FILE);
    snprintf(other, sizeof(other), "%s/other", dir);
    uid_t owner = geteuid();

    same(start_in_dir(dir, owner), preferred);
    assert(access(pending, F_OK) == 0 && guard_dir >= 0);
    /* Simulate process death before the first 450 frames. */
    close(guard_dir);
    guard_dir = -1;
    same(start_in_dir(dir, owner), fallback);
    assert(access(pending, F_OK) == 0 && guard_dir < 0);
    assert(unlink(pending) == 0);
    same(start_in_dir(dir, owner), preferred);
    for (unsigned i = 0; i < QUALITY_GOOD_FRAMES - 1; ++i)
        image_quality_frame_ok();
    assert(access(pending, F_OK) == 0);
    image_quality_frame_ok();
    assert(access(pending, F_OK) != 0 && guard_dir < 0);

    put(config, "# local profile\r\nnr3d=0\nawb_day=auto\nmax_kbps=2304\nmaxqp=43\n", 0600);
    struct image_quality custom = {0, 1, 2304, 43};
    same(start_in_dir(dir, owner), custom);
    for (unsigned i = 0; i < QUALITY_GOOD_FRAMES; ++i) image_quality_frame_ok();
    assert(unlink(config) == 0);
    put(config, "nr3d=0\nawb_day=manual\nmax_kbps=1536\nmaxqp=43\n", 0600);
    same(start_in_dir(dir, owner), fallback);
    assert(guard_dir < 0 && access(pending, F_OK) != 0);
    assert(unlink(config) == 0);

    const char *bad[] = {
        "nr3d=2", "maxqp=32", "max_kbps=4096", "awb_day=night",
        "nr3d=1\nnr3d=0", "nr3d=1\nunknown=1", "maxqp=36x", "max_kbps= 3072",
        "nr3d=1\nmaxqp=36; reboot", "export nr3d=1"
    };
    for (unsigned i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
        put(config, bad[i], 0600);
        same(start_in_dir(dir, owner), fallback);
        assert(guard_dir < 0 && access(pending, F_OK) != 0);
        assert(unlink(config) == 0);
    }
    put(config, "nr3d=1\n", 0644);
    same(start_in_dir(dir, owner), fallback);
    assert(unlink(config) == 0);
    put(other, "nr3d=1\n", 0600);
    assert(symlink(other, config) == 0);
    same(start_in_dir(dir, owner), fallback);
    assert(unlink(config) == 0);
    assert(link(other, config) == 0);
    same(start_in_dir(dir, owner), fallback);
    assert(unlink(config) == 0 && unlink(other) == 0);
    assert(mkfifo(config, 0600) == 0);
    same(start_in_dir(dir, owner), fallback);
    assert(unlink(config) == 0);
    assert(symlink("missing", pending) == 0);
    same(start_in_dir(dir, owner), fallback);
    assert(unlink(pending) == 0);
    assert(rmdir(dir) == 0);
    same(start_in_dir(dir, owner), fallback);
    puts("PASS: strict config, durable startup latch, 450-frame completion and fallback");
    return 0;
}
