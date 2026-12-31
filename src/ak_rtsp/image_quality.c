#include "image_quality.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define QUALITY_CONFIG_DIR "/etc/config"
#define QUALITY_CONFIG_FILE "image_quality.conf"
#define QUALITY_PENDING_FILE ".lsc-image-quality-pending"
#define QUALITY_GOOD_FRAMES 450U

static const struct image_quality preferred = {1, 1, 3072, 36};
static const struct image_quality fallback = {0, 0, 1536, 43};
static int guard_dir = -1;
static unsigned good_frames;

/* All or nothing: no shell expansion, duplicates or arbitrary numeric values.
 * Absent keys inherit the preferred policy. A malformed file selects the
 * entire conservative policy, not a partially applied configuration. */
static int parse_config(char *buf, struct image_quality *out)
{
    struct image_quality q = preferred;
    unsigned seen = 0;
    char *p = buf;
    while (*p) {
        char *end = strchr(p, '\n');
        if (end) *end = '\0';
        size_t len = strlen(p);
        if (len && p[len - 1] == '\r') p[--len] = '\0';
        unsigned key = 0;
        if (*p == '\0' || *p == '#') {
            /* Blank/comment line. */
        } else if (!strncmp(p, "nr3d=", 5)) {
            key = 1;
            if (!strcmp(p + 5, "1")) q.nr3d = 1;
            else if (!strcmp(p + 5, "0")) q.nr3d = 0;
            else return -1;
        } else if (!strncmp(p, "awb_day=", 8)) {
            key = 2;
            if (!strcmp(p + 8, "auto")) q.awb_day = 1;
            else if (!strcmp(p + 8, "manual")) q.awb_day = 0;
            else return -1;
        } else if (!strncmp(p, "max_kbps=", 9)) {
            key = 4;
            if (!strcmp(p + 9, "1536")) q.max_kbps = 1536;
            else if (!strcmp(p + 9, "2304")) q.max_kbps = 2304;
            else if (!strcmp(p + 9, "3072")) q.max_kbps = 3072;
            else return -1;
        } else if (!strncmp(p, "maxqp=", 6)) {
            key = 8;
            if (!strcmp(p + 6, "36")) q.maxqp = 36;
            else if (!strcmp(p + 6, "43")) q.maxqp = 43;
            else return -1;
        } else return -1;
        if (seen & key) return -1;
        seen |= key;
        if (!end) break;
        p = end + 1;
    }
    *out = q;
    return 0;
}

static int read_config(int dir, uid_t owner, struct image_quality *out)
{
    char buf[1025];
    struct stat st;
    int fd = openat(dir, QUALITY_CONFIG_FILE,
                    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) { *out = preferred; return 0; }
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != owner || st.st_nlink != 1 || (st.st_mode & 0077) ||
        st.st_size < 0 || st.st_size > 1024) {
        close(fd);
        return -1;
    }
    size_t used = 0;
    while (used < sizeof(buf)) {
        ssize_t n = read(fd, buf + used, sizeof(buf) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(fd); return -1; }
        if (!n) break;
        used += (size_t)n;
    }
    close(fd);
    if (used != (size_t)st.st_size || used >= sizeof(buf) ||
        memchr(buf, '\0', used)) return -1;
    buf[used] = '\0';
    return parse_config(buf, out);
}

static int is_conservative(struct image_quality q)
{
    return !q.nr3d && !q.awb_day && q.max_kbps == 1536 && q.maxqp == 43;
}

/* Durable guard on CONFIG (not APP). Existing guard means no retry, including
 * after a watchdog reboot; only the operator may clear a failed guard.
 * No riskier initialization unless the guard is created and synced first. */
static struct image_quality start_in_dir(const char *path, uid_t owner)
{
    struct image_quality q;
    struct stat st;
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) {
        perror("[quality] config directory unavailable; conservative profile");
        return fallback;
    }
    if (fstatat(dir, QUALITY_PENDING_FILE, &st, AT_SYMLINK_NOFOLLOW) == 0 ||
        errno != ENOENT) {
        fprintf(stderr, "[quality] startup guard present/unreadable; conservative profile\n");
        close(dir);
        return fallback;
    }
    if (read_config(dir, owner, &q) != 0) {
        fprintf(stderr, "[quality] invalid image_quality.conf; conservative profile\n");
        close(dir);
        return fallback;
    }
    if (is_conservative(q)) {
        close(dir);
        return q;
    }

    int fd = openat(dir, QUALITY_PENDING_FILE,
                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        perror("[quality] cannot arm startup guard; conservative profile");
        close(dir);
        return fallback;
    }
    /* The existence of even an empty file is the latch. Do not remove it
     * on any error: the driver must never be retried automatically. */
    int synced = fsync(fd);
    int closed = close(fd);
    if (synced != 0 || closed != 0 || fsync(dir) != 0) {
        fprintf(stderr, "[quality] cannot sync startup guard; conservative profile\n");
        close(dir);
        return fallback;
    }
    guard_dir = dir;
    good_frames = 0;
    return q;
}

struct image_quality image_quality_start(void)
{
    struct image_quality q = start_in_dir(QUALITY_CONFIG_DIR, 0);
    printf("[quality] nr3d=%u awb_day=%s max_kbps=%u maxqp=%u\n",
           q.nr3d, q.awb_day ? "auto" : "manual", q.max_kbps, q.maxqp);
    return q;
}

void image_quality_frame_ok(void)
{
    if (guard_dir < 0 || ++good_frames < QUALITY_GOOD_FRAMES) return;
    if (unlinkat(guard_dir, QUALITY_PENDING_FILE, 0) != 0 ||
        fsync(guard_dir) != 0)
        perror("[quality] could not clear/sync startup guard");
    else
        printf("[quality] startup guard cleared after %u valid encoder frames\n",
               good_frames);
    close(guard_dir);
    guard_dir = -1;
}
