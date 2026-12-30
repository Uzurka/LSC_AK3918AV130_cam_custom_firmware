#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <linux/watchdog.h>
#include "ota_install.h"
#include <netinet/in.h>

#include "http.h"
#include "night.h"
#include "ae.h"
#include "ak_time.h"
#include "ota_verify.h"
#include "release_version.h"

/* One bounded request per connection. No generic command execution, static
 * files, CORS, chunked bodies, or persistent HTTP sessions. Plain HTTP is
 * intended for a trusted LAN or an encrypted tunnel, never direct WAN. */
#ifndef HTTP_PORT
#define HTTP_PORT 8080
#endif
#ifndef HTTP_TOKEN_PATH
#define HTTP_TOKEN_PATH "/etc/config/http.token"
#endif
#ifndef HTTP_CONFIG_PATH
#define HTTP_CONFIG_PATH "/etc/config/http.conf"
#endif
#define TOKEN_LEN 64
#define RNG_WAIT_MS 120000
#define HEADER_MAX 4096
#define BODY_MAX 128
#define REQUEST_MS 3000
#define WRITE_MS 1000

/* OTA phase 1: receive only. No flash device access, reboot or installer.
 * The APP image is exactly 5 MiB including padding. Keep staging on RAM,
 * never CONFIG. A later installer must verify a signed manifest and image. */
#ifndef OTA_DIR
#define OTA_DIR "/tmp/lsc-ota"
#endif
#define OTA_IMAGE "firmware.squashfs"
#define OTA_PART "firmware.part"
#define OTA_MANIFEST "manifest.signed"
#define OTA_SIZE (5u * 1024u * 1024u)
#define OTA_RESERVE (4u * 1024u * 1024u)
#define OTA_TOTAL_MS 120000
#define OTA_IDLE_MS 5000

static char g_token[TOKEN_LEN + 1];
static pthread_mutex_t g_http_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_http_tid;
static int g_http_running;
static int g_http_started;
static int g_listener = -1;
static unsigned int g_port = HTTP_PORT;
static int g_ota_staging;
static int g_ota_install;
static pid_t g_ota_child = -1;
/* Accessed only by the single HTTP worker. Reset on daemon restart.
 * A future installer must reverify the exact image independently. */
static char g_ota_version[OTA_VERSION_MAX];
static struct stat g_ota_verified_file;

static char *trim_config(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' ||
                       end[-1] == '\r' || end[-1] == '\n')) --end;
    *end = '\0';
    return s;
}

/* Return 0 for legacy token-only activation, 1 for explicit config,
 * -1 for malformed/inaccessible config (fail closed). */
static int load_config(int *enabled)
{
    *enabled = 0;
    g_port = HTTP_PORT;
    g_ota_staging = 0;
    g_ota_install = 0;
    g_ota_version[0] = '\0';
    FILE *f = fopen(HTTP_CONFIG_PATH, "r");
    if (!f) {
        if (errno == ENOENT) return 0;
        perror("[http] open config");
        return -1;
    }
    char line[128];
    int have_enabled = 0, have_port = 0, have_ota = 0, have_install = 0;
    int valid = 1;
    while (fgets(line, sizeof(line), f)) {
        if (!strchr(line, '\n') && !feof(f)) { valid = 0; break; }
        char *comment = strchr(line, '#');
        if (comment) *comment = '\0';
        char *key = trim_config(line);
        if (!*key) continue;
        char *value = strchr(key, '=');
        if (!value) { valid = 0; break; }
        *value++ = '\0';
        key = trim_config(key);
        value = trim_config(value);
        if (!strcmp(key, "enabled") && !have_enabled &&
            (!strcmp(value, "0") || !strcmp(value, "1"))) {
            *enabled = value[0] == '1';
            have_enabled = 1;
        } else if (!strcmp(key, "port") && !have_port) {
            char *end;
            errno = 0;
            unsigned long v = strtoul(value, &end, 10);
            if (value[0] < '0' || value[0] > '9' || *end ||
                errno == ERANGE || v < 1024 || v > 65535) {
                valid = 0;
                break;
            }
            g_port = (unsigned int)v;
            have_port = 1;
        } else if (!strcmp(key, "ota_staging") && !have_ota &&
                   (!strcmp(value, "0") || !strcmp(value, "1"))) {
            g_ota_staging = value[0] == '1';
            have_ota = 1;
        } else if (!strcmp(key, "ota_install") && !have_install &&
                   (!strcmp(value, "0") || !strcmp(value, "1"))) {
            g_ota_install = value[0] == '1';
            have_install = 1;
        } else {
            valid = 0;
            break;
        }
    }
    if (ferror(f)) valid = 0;
    fclose(f);
    if (!valid || !have_enabled || (g_ota_install && !g_ota_staging)) {
        fprintf(stderr, "[http] invalid config, API disabled\n");
        return -1;
    }
    return 1;
}

static int load_token(void)
{
    char buf[TOKEN_LEN + 3];
    /* Reject symlinks and non-regular files (including FIFOs). */
    int fd = open(HTTP_TOKEN_PATH, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) return 0; /* deliberately disabled */
        perror("[http] open token file");
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 077) ||
        st.st_size < TOKEN_LEN || st.st_size > TOKEN_LEN + 2) {
        fprintf(stderr, "[http] token file must be a private regular file owned by the service user (mode 0600)\n");
        close(fd);
        return -1;
    }
    size_t n = 0;
    while (n < sizeof(buf)) {
        ssize_t r = read(fd, buf + n, sizeof(buf) - n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { close(fd); return -1; }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fd);
    if (n && buf[n - 1] == '\n') --n;
    if (n && buf[n - 1] == '\r') --n;
    if (n != TOKEN_LEN) {
        fprintf(stderr, "[http] token must be 64 hexadecimal characters\n");
        return -1;
    }
    for (size_t i = 0; i < TOKEN_LEN; ++i) {
        char c = buf[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F'))) {
            fprintf(stderr, "[http] token must be 64 hexadecimal characters\n");
            return -1;
        }
    }
    memcpy(g_token, buf, TOKEN_LEN);
    g_token[TOKEN_LEN] = '\0';
    return 1;
}

static int authorized(const char *v)
{
    if (!v || strncasecmp(v, "Bearer ", 7) != 0 || strlen(v + 7) != TOKEN_LEN)
        return 0;
    unsigned int diff = 0;
    for (size_t i = 0; i < TOKEN_LEN; ++i)
        diff |= (unsigned char)v[7 + i] ^ (unsigned char)g_token[i];
    return diff == 0;
}

static int nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 ? fcntl(fd, F_SETFL, flags | O_NONBLOCK) : -1;
}

static int wait_fd(int fd, short events, long long deadline)
{
    for (;;) {
        long long remain = deadline - ak_mono_ms();
        if (remain <= 0) return 0;
        struct pollfd p = { .fd = fd, .events = events };
        int n = poll(&p, 1, (int)remain);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n;
        if (p.revents & events) return 1;
        return -1;
    }
}

static int send_all(int fd, const char *data, size_t n, long long deadline)
{
    while (n) {
        if (wait_fd(fd, POLLOUT, deadline) != 1) return -1;
        ssize_t s = send(fd, data, n, MSG_NOSIGNAL);
        if (s < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (s <= 0) return -1;
        data += s;
        n -= (size_t)s;
    }
    return 0;
}

static void respond(int fd, int code, const char *reason, const char *extra,
                    const char *body)
{
    char header[512];
    size_t len = strlen(body);
    int n = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Connection: close\r\n"
        "%s\r\n", code, reason, len, extra ? extra : "");
    if (n <= 0 || (size_t)n >= sizeof(header)) return;
    long long deadline = ak_mono_ms() + WRITE_MS;
    if (send_all(fd, header, (size_t)n, deadline) == 0)
        send_all(fd, body, len, deadline);
}

static void bad_request(int fd)
{
    respond(fd, 400, "Bad Request", NULL, "{\"error\":\"bad_request\"}\n");
}

static int recv_more(int fd, char *buf, size_t *used, size_t cap, long long deadline)
{
    while (*used < cap) {
        if (wait_fd(fd, POLLIN, deadline) != 1) return -1;
        ssize_t n = recv(fd, buf + *used, cap - *used, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0) return -1;
        *used += (size_t)n;
        buf[*used] = '\0'; /* caller reserves a byte */
        return 0;
    }
    return -1;
}

static char *trim_header(char *s)
{
    while (*s == ' ' || *s == '\t') ++s;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t')) --end;
    *end = '\0';
    return s;
}

static int parse_length(const char *s, size_t *value, size_t max)
{
    if (s[0] < '0' || s[0] > '9') return -1;
    size_t v = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return -1;
        size_t digit = (size_t)(*s - '0');
        if (digit > max || v > (max - digit) / 10) return 1;
        v = 10 * v + digit;
    }
    *value = v;
    return 0;
}

static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    return p;
}

/* Deliberately tiny JSON grammar: only a single literal mode property.
 * No general parser, escaped strings, extra keys, or duplicate properties. */
static int parse_mode(const char *p, night_override_t *out)
{
    p = skip_ws(p);
    if (*p != '{') return -1;
    p = skip_ws(p + 1);
    if (strncmp(p, "\"mode\"", 6) != 0) return -1;
    p = skip_ws(p + 6);
    if (*p != ':') return -1;
    p = skip_ws(p + 1);
    night_override_t mode;
    if (strncmp(p, "\"auto\"", 6) == 0) { mode = NIGHT_MODE_AUTO; p += 6; }
    else if (strncmp(p, "\"day\"", 5) == 0) { mode = NIGHT_MODE_FORCE_DAY; p += 5; }
    else if (strncmp(p, "\"night\"", 7) == 0) { mode = NIGHT_MODE_FORCE_NIGHT; p += 7; }
    else return -1;
    p = skip_ws(p);
    if (*p != '}' || *skip_ws(p + 1)) return -1;
    *out = mode;
    return 0;
}

static const char *mode_name(night_override_t mode)
{
    switch (mode) {
    case NIGHT_MODE_FORCE_DAY: return "day";
    case NIGHT_MODE_FORCE_NIGHT: return "night";
    default: return "auto";
    }
}

static void night_response(int fd, int accepted)
{
    night_tuning_t t;
    int actual, logical, lum;
    uint32_t exp, sgain, isp;
    char exposure[20], body[512];
    night_get_status(&t, &actual, &logical);
    if (ae_get_last_stats(&lum, &exp, &sgain, &isp) == 0)
        snprintf(exposure, sizeof(exposure), "%u", exp);
    else
        strcpy(exposure, "null");
    int n = snprintf(body, sizeof(body),
        "{\"mode\":\"%s\",\"state\":\"%s\",\"auto_state\":\"%s\","
        "\"release_on_light\":%s,\"hw_exp\":%s,"
        "\"trigger_hw_exp\":%u,\"forced_night_hw_exp\":%u,"
        "\"day_hw_exp\":%u,\"confirm_samples\":%d,\"lock_ms\":%d}\n",
        mode_name(t.override), actual ? "night" : "day", logical ? "night" : "day",
        t.release_on_light ? "true" : "false", exposure,
        t.trigger_hw_exp, t.forced_night_hw_exp, t.day_hw_exp,
        t.confirm_samples, t.lock_ms);
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        respond(fd, 500, "Internal Server Error", NULL, "{\"error\":\"internal\"}\n");
        return;
    }
    respond(fd, accepted ? 202 : 200, accepted ? "Accepted" : "OK", NULL, body);
}

static char *find_header_boundary(char *buf, size_t used)
{
    /* A binary image can arrive alongside the final header bytes. Never
     * use strlen/strstr to search a buffer that may already contain NULs. */
    for (size_t i = 0; i + 4 <= used; ++i)
        if (!memcmp(buf + i, "\r\n\r\n", 4)) return buf + i;
    return NULL;
}

static int running(void);

static void ota_error(int fd)
{
    respond(fd, 500, "Internal Server Error", NULL,
            "{\"error\":\"staging_io_error\"}\n");
}

static int ota_open_dir(int create)
{
    if (create && mkdir(OTA_DIR, 0700) != 0 && errno != EEXIST) return -1;
    int dir = open(OTA_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return -1;
    struct stat st;
    if (fstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) {
        close(dir);
        errno = EACCES;
        return -1;
    }
    return dir;
}

/* Return 1 for an existing private regular file, 0 for absent, -1 otherwise. */
static int ota_file_state(int dir, const char *name, struct stat *st)
{
    if (fstatat(dir, name, st, AT_SYMLINK_NOFOLLOW) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(st->st_mode) || st->st_uid != geteuid() ||
        st->st_nlink != 1 || (st->st_mode & 0777) != 0600)
        return -1;
    return 1;
}

static void ota_status(int fd, int code, const char *state, size_t bytes)
{
    char body[512];
    int verified = !strcmp(state, "staged_verified");
    char version[OTA_VERSION_MAX + 3] = "null";
    if (verified) snprintf(version, sizeof(version), "\"%s\"", g_ota_version);
    snprintf(body, sizeof(body),
             "{\"enabled\":%s,\"state\":\"%s\",\"bytes\":%zu,"
             "\"expected_bytes\":%u,\"signature_verified\":%s,"
             "\"version\":%s,\"install_supported\":%s}\n",
             g_ota_staging ? "true" : "false", state, bytes, OTA_SIZE,
             verified ? "true" : "false", version,
             g_ota_install ? "true" : "false");
    respond(fd, code, code == 201 ? "Created" : "OK", NULL, body);
}

static void ota_get_status(int fd)
{
    if (!g_ota_staging) { ota_status(fd, 200, "disabled", 0); return; }
    int dir = ota_open_dir(0);
    if (dir < 0) {
        if (errno == ENOENT) ota_status(fd, 200, "idle", 0);
        else ota_error(fd);
        return;
    }
    struct stat image, part, lock;
    if (fstatat(dir, OTA_INSTALL_LOCK, &lock, AT_SYMLINK_NOFOLLOW) == 0) {
        close(dir);
        ota_status(fd, 200, "installer_reserved", OTA_SIZE);
        return;
    }
    int a = ota_file_state(dir, OTA_IMAGE, &image);
    int b = ota_file_state(dir, OTA_PART, &part);
    close(dir);
    if (a < 0 || b < 0 || (a && b) ||
        (a && image.st_size != OTA_SIZE) ||
        (b && (part.st_size < 0 || part.st_size > OTA_SIZE))) {
        ota_error(fd);
        return;
    }
    if (!a || !ota_same_file(&image, &g_ota_verified_file))
        g_ota_version[0] = '\0';
    if (a) ota_status(fd, 200, g_ota_version[0] ? "staged_verified" :
                      "staged_unverified", (size_t)image.st_size);
    else if (b) ota_status(fd, 200, "incomplete", (size_t)part.st_size);
    else ota_status(fd, 200, "idle", 0);
}

static void ota_delete(int fd)
{
    g_ota_version[0] = '\0';
    int dir = ota_open_dir(0);
    if (dir < 0) {
        if (errno == ENOENT) ota_status(fd, 200, "idle", 0);
        else ota_error(fd);
        return;
    }
    int ok = 1;
    /* Fixed names in the private directory; unlink never follows symlinks. */
    if (unlinkat(dir, OTA_PART, 0) != 0 && errno != ENOENT) ok = 0;
    if (unlinkat(dir, OTA_IMAGE, 0) != 0 && errno != ENOENT) ok = 0;
    if (unlinkat(dir, OTA_MANIFEST, 0) != 0 && errno != ENOENT) ok = 0;
    close(dir);
    if (ok) ota_status(fd, 200, "idle", 0);
    else ota_error(fd);
}

static int ota_write_all(int fd, const char *data, size_t len)
{
    while (len) {
        ssize_t n = write(fd, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        data += n;
        len -= (size_t)n;
    }
    return 0;
}

static void ota_upload(int fd, const char *initial, size_t received)
{
    int dir = ota_open_dir(1);
    if (dir < 0) { ota_error(fd); return; }
    struct stat st;
    int a = ota_file_state(dir, OTA_IMAGE, &st);
    int b = ota_file_state(dir, OTA_PART, &st);
    if (a < 0 || b < 0) {
        close(dir);
        ota_error(fd);
        return;
    }
    if (a || b) {
        close(dir);
        respond(fd, 409, "Conflict", NULL,
                "{\"error\":\"stage_exists_delete_first\"}\n");
        return;
    }
    struct statvfs space;
    if (fstatvfs(dir, &space) != 0) {
        close(dir);
        ota_error(fd);
        return;
    }
    if ((uint64_t)space.f_bavail * space.f_frsize < OTA_SIZE + OTA_RESERVE) {
        close(dir);
        respond(fd, 507, "Insufficient Storage", NULL,
                "{\"error\":\"insufficient_tmp_space\"}\n");
        return;
    }
    g_ota_version[0] = '\0';
    if (unlinkat(dir, OTA_MANIFEST, 0) != 0 && errno != ENOENT) {
        close(dir); ota_error(fd); return;
    }
    int out = openat(dir, OTA_PART, O_RDWR | O_CREAT | O_EXCL |
                     O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0) { close(dir); ota_error(fd); return; }
    int code = 500;
    if (fchmod(out, 0600) != 0 || ota_write_all(out, initial, received) != 0)
        goto done;
    char chunk[8192];
    long long total_end = ak_mono_ms() + OTA_TOTAL_MS;
    long long idle_end = ak_mono_ms() + OTA_IDLE_MS;
    while (received < OTA_SIZE) {
        if (!running()) goto done;
        long long end = total_end < idle_end ? total_end : idle_end;
        /* Short polling slices allow http_stop() to cancel a slow upload. */
        long long slice = ak_mono_ms() + 200;
        if (slice > end) slice = end;
        int ready = wait_fd(fd, POLLIN, slice);
        if (ready == 0) {
            if (ak_mono_ms() >= end) { code = 408; goto done; }
            continue;
        }
        if (ready < 0) goto done;
        size_t remain = OTA_SIZE - received;
        ssize_t n = recv(fd, chunk, remain < sizeof(chunk) ? remain : sizeof(chunk), 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0) { code = 400; goto done; }
        if (ota_write_all(out, chunk, (size_t)n) != 0) goto done;
        received += (size_t)n;
        idle_end = ak_mono_ms() + OTA_IDLE_MS;
    }
    /* Only format plausibility, NOT a signature or full SquashFS validation. */
    char magic[4];
    if (pread(out, magic, sizeof(magic), 0) != sizeof(magic) ||
        memcmp(magic, "hsqs", sizeof(magic))) {
        code = 422;
        goto done;
    }
    if (fsync(out) != 0) goto done;
    if (close(out) != 0) { out = -1; goto done; }
    out = -1;
    if (renameat(dir, OTA_PART, dir, OTA_IMAGE) != 0) goto done;
    close(dir);
    printf("[http] OTA image staged (unverified, %u bytes); no installation\n", OTA_SIZE);
    ota_status(fd, 201, "staged_unverified", OTA_SIZE);
    return;

done:
    if (out >= 0) close(out);
    if (unlinkat(dir, OTA_PART, 0) != 0 && errno != ENOENT) code = 500;
    close(dir);
    if (code == 408)
        respond(fd, 408, "Request Timeout", NULL, "{\"error\":\"upload_timeout\"}\n");
    else if (code == 400)
        respond(fd, 400, "Bad Request", NULL, "{\"error\":\"incomplete_upload\"}\n");
    else if (code == 422)
        respond(fd, 422, "Unprocessable Content", NULL, "{\"error\":\"invalid_squashfs_magic\"}\n");
    else ota_error(fd);
}

static void ota_verify_stage(int fd, const uint8_t *body, size_t length)
{
    g_ota_version[0] = '\0';
    int dir = ota_open_dir(0);
    if (dir < 0) {
        if (errno == ENOENT)
            respond(fd, 409, "Conflict", NULL, "{\"error\":\"no_staged_image\"}\n");
        else ota_error(fd);
        return;
    }
    /* Discard any older manifest before attempting another verification. */
    if (unlinkat(dir, OTA_MANIFEST, 0) != 0 && errno != ENOENT) {
        close(dir); ota_error(fd); return;
    }
    int image = openat(dir, OTA_IMAGE, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    int err = errno;
    if (image < 0) {
        close(dir);
        if (err == ENOENT)
            respond(fd, 409, "Conflict", NULL, "{\"error\":\"no_staged_image\"}\n");
        else ota_error(fd);
        return;
    }
    char version[OTA_VERSION_MAX];
    int rc = ota_verify_fd(image, body, length, version, &g_ota_verified_file);
    close(image);
    if (rc < 0) { close(dir); ota_error(fd); return; }
    if (rc > 0) {
        close(dir);
        respond(fd, 422, "Unprocessable Content", NULL,
                "{\"error\":\"invalid_signature_manifest_or_digest\"}\n");
        return;
    }
    /* Store only a successfully verified signed manifest in the private
     * staging directory. A detached worker must verify it again, from disk. */
    int manifest = openat(dir, OTA_MANIFEST, O_WRONLY | O_CREAT | O_EXCL |
                          O_NOFOLLOW | O_CLOEXEC, 0600);
    if (manifest < 0) { close(dir); ota_error(fd); return; }
    int ok = fchmod(manifest, 0600) == 0 &&
             ota_write_all(manifest, (const char *)body, length) == 0 &&
             fsync(manifest) == 0;
    if (close(manifest) != 0) ok = 0;
    if (!ok) {
        unlinkat(dir, OTA_MANIFEST, 0);
        close(dir); ota_error(fd); return;
    }
    close(dir);
    strcpy(g_ota_version, version);
    printf("[http] OTA signed image verified (version %s); no installation\n", version);
    ota_get_status(fd);
}

/* Same single HTTP worker serializes all mutations. An exclusive reservation
 * survives daemon restarts. A stale reservation requires local inspection. */
static int ota_busy(void)
{
    int dir = ota_open_dir(0);
    if (dir < 0) return errno != ENOENT;
    struct stat st;
    int busy = fstatat(dir, OTA_INSTALL_LOCK, &st, AT_SYMLINK_NOFOLLOW) == 0 ||
               errno != ENOENT;
    close(dir);
    return busy;
}

static int ota_copy_worker(int dir, int dry)
{
    int in = open(OTA_WORKER_SOURCE, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    /* Dev-only path: lets the owner validate the non-installing launcher
     * via a manually provisioned root-owned binary before the first APP
     * build. Never used for an actual installation. */
    if (in < 0 && errno == ENOENT && dry)
        in = open("/tmp/ota_worker", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0) return -1;
    struct stat st;
    struct statvfs space;
    if (fstat(in, &st) || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
        (st.st_mode & 022) || st.st_size <= 0 || st.st_size > 4*1024*1024 ||
        fstatvfs(dir, &space) ||
        (uint64_t)space.f_bavail * space.f_frsize < (uint64_t)st.st_size + OTA_RESERVE) {
        close(in);
        return -1;
    }
    /* Always replace the executable with a fresh copy from trusted APP. */
    if (unlinkat(dir, OTA_WORKER_NAME, 0) && errno != ENOENT) {
        close(in); return -1;
    }
    int out = openat(dir, OTA_WORKER_NAME, O_WRONLY | O_CREAT | O_EXCL |
                     O_NOFOLLOW | O_CLOEXEC, 0700);
    if (out < 0) { close(in); return -1; }
    char buf[8192];
    off_t total = 0;
    int ok = 1;
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { ok = 0; break; }
        if (!n) break;
        total += n;
        if (total > st.st_size || ota_write_all(out, buf, (size_t)n)) { ok = 0; break; }
    }
    if (total != st.st_size || fchmod(out, 0700) || fsync(out)) ok = 0;
    if (close(out)) ok = 0;
    close(in);
    if (!ok) unlinkat(dir, OTA_WORKER_NAME, 0);
    return ok ? 0 : -1;
}

static void ota_launch(int fd, int dry)
{
    if (!g_ota_staging || (!dry && !g_ota_install)) {
        respond(fd, 403, "Forbidden", NULL, "{\"error\":\"ota_install_disabled\"}\n");
        return;
    }
    if (ota_busy()) {
        respond(fd, 409, "Conflict", NULL, "{\"error\":\"installer_busy\"}\n");
        return;
    }
    int dir = ota_open_dir(0);
    if (dir < 0) {
        respond(fd, 409, "Conflict", NULL, "{\"error\":\"no_verified_image\"}\n");
        return;
    }
    struct stat image, manifest;
    if (!g_ota_version[0] || ota_file_state(dir, OTA_IMAGE, &image) != 1 ||
        !ota_same_file(&image, &g_ota_verified_file) ||
        ota_file_state(dir, OTA_MANIFEST, &manifest) != 1) {
        close(dir);
        respond(fd, 409, "Conflict", NULL, "{\"error\":\"no_verified_image\"}\n");
        return;
    }
    /* FD 4 is known on the tested board; fail closed if absent. */
    if (!ota_watchdog_fd_ok(OTA_WATCHDOG_FD)) {
        close(dir);
        respond(fd, 503, "Service Unavailable", NULL, "{\"error\":\"no_inherited_watchdog\"}\n");
        return;
    }
    int lock = openat(dir, OTA_INSTALL_LOCK, O_WRONLY | O_CREAT | O_EXCL |
                      O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0) { close(dir); ota_error(fd); return; }
    close(lock);
    int logfd = -1, nullfd = -1, wd = -1;
    struct rlimit lim;
    int gate[2] = {-1,-1};
    if (ota_copy_worker(dir, dry) != 0 || getrlimit(RLIMIT_NOFILE, &lim) ||
        lim.rlim_cur > 65536) goto failed;
    wd = fcntl(OTA_WATCHDOG_FD, F_DUPFD_CLOEXEC, 10);
    if (wd < 0) goto failed;
    logfd = openat(dir, OTA_INSTALL_LOG, O_WRONLY | O_CREAT | O_TRUNC |
                   O_NOFOLLOW | O_CLOEXEC, 0600);
    nullfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (logfd < 0 || nullfd < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, gate) != 0) goto failed;
    char parent[24];
    snprintf(parent, sizeof(parent), "%ld", (long)getpid());
    char *args[] = { OTA_DIR "/" OTA_WORKER_NAME,
                     dry ? "--dry-run" : "--install", parent, NULL };
    char *env[] = { "PATH=/bin:/sbin", NULL };
    pid_t pid = fork();
    if (pid == 0) {
        close(gate[1]);
        char go;
        /* Until parent closes the gate, no destructive action is possible. */
        if (read(gate[0], &go, 1) != 1 || go != '1') _exit(1);
        close(gate[0]);
        if (setsid() < 0 || dup2(nullfd, 0) < 0 ||
            dup2(logfd, 1) < 0 || dup2(logfd, 2) < 0 ||
            dup2(wd, OTA_WATCHDOG_FD) < 0) _exit(1);
        for (int i = 3; i < (int)lim.rlim_cur; ++i)
            if (i != OTA_WATCHDOG_FD) close(i);
        execve(args[0], args, env);
        _exit(127);
    }
    if (pid < 0) goto failed;
    g_ota_child = pid;
    close(gate[0]);
    close(logfd); close(nullfd); close(wd); close(dir);
    respond(fd, 202, "Accepted", NULL, dry ?
            "{\"state\":\"dry_run_accepted\"}\n" :
            "{\"state\":\"install_accepted\"}\n");
    /* send() uses MSG_NOSIGNAL elsewhere; ignore broken gate if child failed. */
    (void)send(gate[1], "1", 1, MSG_NOSIGNAL);
    close(gate[1]);
    return;
failed:
    if (gate[0] >= 0) close(gate[0]);
    if (gate[1] >= 0) close(gate[1]);
    if (logfd >= 0) close(logfd);
    if (nullfd >= 0) close(nullfd);
    if (wd >= 0) close(wd);
    unlinkat(dir, OTA_INSTALL_LOCK, 0);
    close(dir);
    ota_error(fd);
}

static void handle_client(int fd)
{
    char buf[HEADER_MAX + OTA_VERIFY_MAX + 1];
    size_t used = 0;
    char *boundary;
    long long deadline = ak_mono_ms() + REQUEST_MS;
    buf[0] = '\0';

    while (!(boundary = find_header_boundary(buf, used))) {
        if (used >= HEADER_MAX) {
            respond(fd, 431, "Request Header Fields Too Large", NULL,
                    "{\"error\":\"header_too_large\"}\n");
            return;
        }
        if (recv_more(fd, buf, &used, HEADER_MAX, deadline) != 0) return;
    }
    size_t header_bytes = (size_t)(boundary - buf) + 4;
    if (memchr(buf, '\0', header_bytes)) { bad_request(fd); return; }
    char *body = buf + header_bytes;
    /* In-place splitting of headers; body and auth pointers stay in buf. */
    char *line_end = strstr(buf, "\r\n");
    if (!line_end) { bad_request(fd); return; }
    *line_end = '\0';
    char *method = buf;
    char *path = strchr(method, ' ');
    if (!path) { bad_request(fd); return; }
    *path++ = '\0';
    char *version = strchr(path, ' ');
    if (!version) { bad_request(fd); return; }
    *version++ = '\0';
    if (!*method || path[0] != '/' ||
        (strcmp(version, "HTTP/1.1") && strcmp(version, "HTTP/1.0"))) {
        bad_request(fd);
        return;
    }

    int upload = !strcmp(path, "/api/update/upload") && !strcmp(method, "POST");
    int verify = !strcmp(path, "/api/update/verify") && !strcmp(method, "POST");
    char *auth = NULL;
    int have_len = 0, have_type = 0, json_type = 0, binary_type = 0;
    size_t length = 0;
    char *line = line_end + 2;
    while (line <= boundary && *line != '\r') {
        line_end = strstr(line, "\r\n");
        if (!line_end || line_end > boundary) { bad_request(fd); return; }
        *line_end = '\0';
        char *colon = strchr(line, ':');
        if (!colon || colon == line) { bad_request(fd); return; }
        /* Reject whitespace in field names and obsoleted folded headers. */
        for (char *p = line; p < colon; ++p) {
            unsigned char ch = (unsigned char)*p;
            if (ch <= 32 || ch >= 127) { bad_request(fd); return; }
        }
        *colon++ = '\0';
        char *value = trim_header(colon);
        for (char *p = value; *p; ++p) {
            unsigned char ch = (unsigned char)*p;
            if ((ch < 32 && ch != '\t') || ch == 127) { bad_request(fd); return; }
        }
        if (!strcasecmp(line, "Authorization")) {
            if (auth) { bad_request(fd); return; }
            auth = value;
        } else if (!strcasecmp(line, "Content-Length")) {
            if (have_len) { bad_request(fd); return; }
            have_len = 1;
            int rc = parse_length(value, &length, upload ? OTA_SIZE : verify ? OTA_VERIFY_MAX : BODY_MAX);
            if (rc < 0) { bad_request(fd); return; }
            if (rc > 0) {
                respond(fd, 413, "Payload Too Large", NULL, "{\"error\":\"body_too_large\"}\n");
                return;
            }
        } else if (!strcasecmp(line, "Content-Type")) {
            if (have_type) { bad_request(fd); return; }
            have_type = 1;
            char *semi = strchr(value, ';');
            if (semi) *semi = '\0';
            json_type = !strcasecmp(trim_header(value), "application/json");
            binary_type = !strcasecmp(trim_header(value), "application/octet-stream");
        } else if (!strcasecmp(line, "Transfer-Encoding")) {
            bad_request(fd);
            return;
        } else if (!strcasecmp(line, "Expect")) {
            respond(fd, 417, "Expectation Failed", NULL, "{\"error\":\"expect_not_supported\"}\n");
            return;
        }
        line = line_end + 2;
    }
    /* Public read-only firmware release discovery. Do not expose build
     * metadata, credentials, config or any action without authorization. */
    if (!strcmp(path, "/api/version")) {
        if (strcmp(method, "GET")) {
            respond(fd, 405, "Method Not Allowed", "Allow: GET\r\n",
                    "{\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (length || used != header_bytes) { bad_request(fd); return; }
        respond(fd, 200, "OK", NULL,
                "{\"version\":\"" LSC_FIRMWARE_VERSION "\"}\n");
        return;
    }
    if (!authorized(auth)) {
        respond(fd, 401, "Unauthorized", "WWW-Authenticate: Bearer\r\n",
                "{\"error\":\"unauthorized\"}\n");
        return;
    }
    if (!strcmp(path, "/api/update/install")) {
        if (strcmp(method, "POST")) {
            respond(fd, 405, "Method Not Allowed", "Allow: POST\r\n",
                    "{\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!have_len || !json_type) { bad_request(fd); return; }
        while (used < header_bytes + length) {
            if (recv_more(fd, buf, &used, header_bytes + length, deadline)) return;
        }
        if (used != header_bytes + length) { bad_request(fd); return; }
        const char dry[] = "{\"confirm\":\"dry-run\"}";
        const char install[] = "{\"confirm\":\"install\"}";
        if (length == sizeof(dry)-1 && !memcmp(body, dry, length))
            ota_launch(fd, 1);
        else if (length == sizeof(install)-1 && !memcmp(body, install, length))
            ota_launch(fd, 0);
        else bad_request(fd);
        return;
    }
    if ((!strcmp(path, "/api/update/upload") ||
         !strcmp(path, "/api/update/verify")) && ota_busy()) {
        respond(fd, 409, "Conflict", NULL, "{\"error\":\"installer_busy\"}\n");
        return;
    }
    if (!strcmp(path, "/api/update/status")) {
        if (strcmp(method, "GET")) {
            respond(fd, 405, "Method Not Allowed", "Allow: GET\r\n",
                    "{\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (length || used != header_bytes) { bad_request(fd); return; }
        ota_get_status(fd);
        return;
    }
    if (!strcmp(path, "/api/update/verify")) {
        if (!g_ota_staging) {
            respond(fd, 403, "Forbidden", NULL, "{\"error\":\"ota_staging_disabled\"}\n");
            return;
        }
        if (!verify) {
            respond(fd, 405, "Method Not Allowed", "Allow: POST\r\n",
                    "{\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!have_len) {
            respond(fd, 411, "Length Required", NULL, "{\"error\":\"length_required\"}\n");
            return;
        }
        if (!binary_type) {
            respond(fd, 415, "Unsupported Media Type", NULL, "{\"error\":\"expected_octet_stream\"}\n");
            return;
        }
        if (length <= OTA_SIGNATURE_BYTES) { bad_request(fd); return; }
        while (used < header_bytes + length) {
            if (recv_more(fd, buf, &used, header_bytes + length, deadline) != 0) return;
        }
        if (used != header_bytes + length) { bad_request(fd); return; }
        ota_verify_stage(fd, (const uint8_t *)body, length);
        return;
    }
    if (!strcmp(path, "/api/update/upload")) {
        if (!g_ota_staging) {
            respond(fd, 403, "Forbidden", NULL, "{\"error\":\"ota_staging_disabled\"}\n");
            return;
        }
        if (!strcmp(method, "DELETE")) {
            if (length || used != header_bytes) { bad_request(fd); return; }
            ota_delete(fd);
            return;
        }
        if (!upload) {
            respond(fd, 405, "Method Not Allowed", "Allow: POST, DELETE\r\n",
                    "{\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!have_len) {
            respond(fd, 411, "Length Required", NULL, "{\"error\":\"length_required\"}\n");
            return;
        }
        if (!binary_type) {
            respond(fd, 415, "Unsupported Media Type", NULL, "{\"error\":\"expected_octet_stream\"}\n");
            return;
        }
        if (length != OTA_SIZE || used - header_bytes > length) {
            respond(fd, 400, "Bad Request", NULL, "{\"error\":\"expected_5242880_bytes\"}\n");
            return;
        }
        ota_upload(fd, body, used - header_bytes);
        return;
    }
    if (strcmp(path, "/api/night")) {
        respond(fd, 404, "Not Found", NULL, "{\"error\":\"not_found\"}\n");
        return;
    }
    if (!strcmp(method, "GET")) {
        if (length || used != header_bytes) { bad_request(fd); return; }
        night_response(fd, 0);
        return;
    }
    if (strcmp(method, "POST")) {
        respond(fd, 405, "Method Not Allowed", "Allow: GET, POST\r\n",
                "{\"error\":\"method_not_allowed\"}\n");
        return;
    }
    if (!have_len) {
        respond(fd, 411, "Length Required", NULL, "{\"error\":\"length_required\"}\n");
        return;
    }
    if (!json_type) {
        respond(fd, 415, "Unsupported Media Type", NULL, "{\"error\":\"expected_json\"}\n");
        return;
    }
    while (used < header_bytes + length) {
        if (recv_more(fd, buf, &used, header_bytes + length, deadline) != 0) return;
    }
    if (used != header_bytes + length || memchr(body, '\0', length)) { bad_request(fd); return; }
    night_override_t mode;
    if (parse_mode(body, &mode) != 0) {
        respond(fd, 400, "Bad Request", NULL,
                "{\"error\":\"expected_mode_auto_day_or_night\"}\n");
        return;
    }
    night_set_override(mode);
    night_response(fd, 1); /* accepted; hardware switch is asynchronous */
}

static int running(void)
{
    pthread_mutex_lock(&g_http_lock);
    int value = g_http_running;
    pthread_mutex_unlock(&g_http_lock);
    return value;
}

/* Collect secure bytes in the worker, never block the RTSP startup.
 * On a kernel without getrandom(), use nonblocking /dev/random, not
 * /dev/urandom before initialization. No fallback to time, MAC, rand(). */
static int secure_random(unsigned char *buf, size_t size)
{
    size_t used = 0;
    int fd = -1;
#ifdef SYS_getrandom
    int use_getrandom = 1;
#else
    int use_getrandom = 0;
#endif
    long long deadline = ak_mono_ms() + RNG_WAIT_MS;
    while (running() && used < size && ak_mono_ms() < deadline) {
        ssize_t n;
#ifdef SYS_getrandom
        if (use_getrandom) {
            n = syscall(SYS_getrandom, buf + used, size - used, GRND_NONBLOCK);
            if (n < 0 && errno == ENOSYS) {
                use_getrandom = 0;
                continue;
            }
        } else
#endif
        {
            (void)use_getrandom;
            if (fd < 0) {
                fd = open("/dev/random", O_RDONLY | O_NONBLOCK);
                if (fd < 0) break;
            }
            n = read(fd, buf + used, size - used);
        }
        if (n > 0) used += (size_t)n;
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            break;
        else usleep(200000);
    }
    if (fd >= 0) close(fd);
    return used == size ? 0 : -1;
}

static int create_token(void)
{
    unsigned char raw[TOKEN_LEN / 2];
    if (secure_random(raw, sizeof(raw)) != 0) {
        fprintf(stderr, "[http] secure entropy unavailable; API remains disabled\n");
        return -1;
    }
    static const char hex[] = "0123456789abcdef";
    char text[TOKEN_LEN + 1];  /* hex plus newline */
    for (size_t i = 0; i < sizeof(raw); ++i) {
        text[2*i] = hex[raw[i] >> 4];
        text[2*i + 1] = hex[raw[i] & 15];
    }
    text[TOKEN_LEN] = '\n';
    /* Stage in the same partition, then link atomically without replacing
     * an existing credential. A power loss cannot expose a partial token
     * at HTTP_TOKEN_PATH. No passwords/tokens in logs. */
    char tmp[] = HTTP_TOKEN_PATH ".tmp.XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) { perror("[http] create token temp file"); return -1; }
    int ok = fchmod(fd, 0600) == 0;
    size_t used = 0;
    while (ok && used < sizeof(text)) {
        ssize_t n = write(fd, text + used, sizeof(text) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = 0; break; }
        used += (size_t)n;
    }
    if (ok && fsync(fd) != 0) ok = 0;
    if (close(fd) != 0) ok = 0;
    if (ok && link(tmp, HTTP_TOKEN_PATH) != 0) {
        /* Another provisioner may have supplied a token in the meantime. */
        if (errno != EEXIST) {
            perror("[http] install token");
            ok = 0;
        }
    }
    unlink(tmp);
    if (!ok) {
        fprintf(stderr, "[http] could not persist token; API disabled\n");
        return -1;
    }
    /* One-time provisioning write, not repeated at each boot. */
    sync();
    return load_token() == 1 ? 0 : -1;
}

static int open_listener(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { perror("[http] socket"); return -1; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)g_port);
    if (nonblocking(fd) != 0 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, 4) != 0) {
        perror("[http] listen");
        close(fd);
        return -1;
    }
    g_listener = fd;
    printf("[http] authenticated local API listening on port %u (plain HTTP)\n", g_port);
    return 0;
}

static void *http_loop(void *arg)
{
    (void)arg;
    if (g_listener < 0) {
        /* Only explicit enabled=1 can reach this provisioning path. */
        int token = load_token();
        if (token < 0 || (token == 0 && create_token() != 0) || !running())
            return NULL;
        if (open_listener() != 0) return NULL;
    }
    while (running()) {
        if (g_ota_child > 0) {
            int status;
            pid_t finished = waitpid(g_ota_child, &status, WNOHANG);
            if (finished == g_ota_child) {
                /* Normal dry-run removes its lock. If the worker crashed
                 * or exec failed, retain the lock for local inspection. */
                g_ota_child = -1;
            }
        }
        struct pollfd p = { .fd = g_listener, .events = POLLIN };
        int n = poll(&p, 1, 200);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (n < 0) break; continue; }
        if (!(p.revents & POLLIN)) break;
        int fd = accept(g_listener, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            break;
        }
        if (nonblocking(fd) == 0) handle_client(fd);
        close(fd);
    }
    return NULL;
}

int http_start(void)
{
    if (g_http_started) return 0;
    int enabled;
    int config = load_config(&enabled);
    if (config < 0) return -1;
    if (config > 0 && !enabled) return 0;
    int token = load_token();
    if (token < 0) return -1;
    if (token == 0 && config == 0) return 0; /* legacy: opt-in by token */
    if (token > 0 && open_listener() != 0) return -1;
    /* With enabled=1 and no token, provision asynchronously before listen. */
    pthread_mutex_lock(&g_http_lock);
    g_http_running = 1;
    pthread_mutex_unlock(&g_http_lock);
    if (pthread_create(&g_http_tid, NULL, http_loop, NULL) != 0) {
        fprintf(stderr, "[http] could not start worker\n");
        pthread_mutex_lock(&g_http_lock);
        g_http_running = 0;
        pthread_mutex_unlock(&g_http_lock);
        if (g_listener >= 0) close(g_listener);
        g_listener = -1;
        return -1;
    }
    g_http_started = 1;
    return 0;
}

void http_stop(void)
{
    if (!g_http_started) return;
    pthread_mutex_lock(&g_http_lock);
    g_http_running = 0;
    pthread_mutex_unlock(&g_http_lock);
    /* Worker owns client sockets; bounded request/write deadlines ensure
     * shutdown completes without racing a close against recv/send. */
    pthread_join(g_http_tid, NULL);
    if (g_listener >= 0) close(g_listener);
    g_listener = -1;
    g_http_started = 0;
    memset(g_token, 0, sizeof(g_token));
}
