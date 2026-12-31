/* Independent signed APP installer, executed from private tmpfs.
 * No rollback bank; failure after erase requires recovery. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/reboot.h>
#include <sys/mount.h>
#include <linux/watchdog.h>
#include <dirent.h>
#include <signal.h>
#include <limits.h>
#include <time.h>
#include "ota_install.h"
#include <mtd/mtd-user.h>
#include "ota_verify.h"
#include "release_version.h"

#define STAGE "/tmp/lsc-ota"
#define MTD_DEVICE "/dev/mtd7"
#define APP_SIZE 5242880u
#define ERASE_SIZE 4096u

static int stage_dir = -1;
static int destructive = 0;
static int handover = 0;
static char target_version[OTA_VERSION_MAX];

static int fail(const char *reason)
{
    fprintf(stderr, "OTA FAILED: %s\n", reason);
    return 1;
}

static int private_file(int dir, const char *name, struct stat *st)
{
    int fd = openat(dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    if (fstat(fd, st) != 0 || !S_ISREG(st->st_mode) ||
        st->st_uid != geteuid() || st->st_nlink != 1 ||
        (st->st_mode & 0777) != 0600) {
        close(fd);
        return -1;
    }
    return fd;
}

static int mtd_layout_ok(void)
{
    /* Only the known AK3918AV130 partition map is accepted. */
    static const struct { unsigned size, erase; const char *name; } map[] = {
        {0x32000,0x1000,"UBOOT"}, {0x1000,0x1000,"ENV"},
        {0x1000,0x1000,"ENVBK"}, {0x10000,0x1000,"DTB"},
        {0x180000,0x1000,"KERNEL"}, {0xfc000,0x1000,"ROOTFS"},
        {0x40000,0x1000,"CONFIG"}, {0x500000,0x1000,"APP"}
    };
    FILE *f = fopen("/proc/mtd", "r");
    if (!f) return 0;
    char line[128], name[32], extra;
    unsigned index, size, erase, i = 0;
    int ok = fgets(line, sizeof(line), f) != NULL && !strncmp(line, "dev:", 4);
    while (ok && fgets(line, sizeof(line), f)) {
        if (i >= sizeof(map)/sizeof(map[0]) ||
            sscanf(line, "mtd%u: %x %x \"%31[^\"]\" %c", &index, &size, &erase, name, &extra) != 4 ||
            index != i || size != map[i].size || erase != map[i].erase ||
            strcmp(name, map[i].name)) {
            ok = 0;
            break;
        }
        ++i;
    }
    ok = ok && !ferror(f) && i == sizeof(map)/sizeof(map[0]);
    fclose(f);
    return ok;
}

static int read_exact(int fd, uint8_t *buf, size_t n)
{
    while (n) {
        ssize_t got = read(fd, buf, n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        buf += got;
        n -= (size_t)got;
    }
    return 0;
}

static int hash_current_app(int fd, uint8_t digest[64])
{
    crypto_sha512_ctx ctx;
    uint8_t chunk[8192];
    crypto_sha512_init(&ctx);
    for (size_t remaining = APP_SIZE; remaining;) {
        size_t n = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
        if (read_exact(fd, chunk, n) != 0) return -1;
        crypto_sha512_update(&ctx, chunk, n);
        remaining -= n;
    }
    crypto_sha512_final(&ctx, digest);
    return 0;
}

/* Only a few bounded CONFIG writes; all image/log/worker data stay in RAM. */
static int write_result(const char *state)
{
    char body[160];
    int n = snprintf(body, sizeof(body), "{\"state\":\"%s\",\"version\":\"%s\"}\n",
                     state, target_version);
    if (n <= 0 || (size_t)n >= sizeof(body)) return -1;
    int fd = open(OTA_RESULT ".new", O_WRONLY | O_CREAT | O_TRUNC |
                  O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int ok = write(fd, body, (size_t)n) == n && fsync(fd) == 0;
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(OTA_RESULT ".new", OTA_RESULT) != 0) return -1;
    int parent = open("/etc/config", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) return -1;
    ok = fsync(parent) == 0;
    close(parent);
    return ok ? 0 : -1;
}

static int watchdog_ping(void)
{
    int rc;
    do { rc = ioctl(OTA_WATCHDOG_FD, WDIOC_KEEPALIVE, 0); }
    while (rc < 0 && errno == EINTR);
    return rc;
}

static pid_t feeder = -1;

static int start_feeder(void)
{
    int ready[2];
    if (pipe(ready) != 0) return -1;
    feeder = fork();
    if (feeder == 0) {
        close(ready[0]);
        /* The feeder needs no image/MTD/lock descriptors. On this camera
         * all other descriptors have been closed by the HTTP launcher. */
        for (int i = 3; i < 1024; ++i)
            if (i != OTA_WATCHDOG_FD && i != ready[1]) close(i);
        if (watchdog_ping() != 0 || write(ready[1], "1", 1) != 1) _exit(1);
        close(ready[1]);
        for (;;) {
            usleep(250000);
            if (watchdog_ping() != 0 && watchdog_ping() != 0) {
                /* Tell the installer it must stop touching flash. */
                _exit(1);
            }
        }
    }
    close(ready[1]);
    if (feeder < 0) { close(ready[0]); return -1; }
    char ready_byte;
    ssize_t n = read(ready[0], &ready_byte, 1);
    close(ready[0]);
    return n == 1 && ready_byte == '1' ? 0 : -1;
}

static int feeder_alive(void)
{
    if (feeder <= 0) return 0;
    return waitpid(feeder, NULL, WNOHANG) == 0;
}
static void stop_feeder(void)
{
    if (feeder > 0) { kill(feeder, SIGTERM); waitpid(feeder, NULL, 0); feeder = -1; }
}

static int proc_exe(pid_t pid, char *out, size_t size)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/exe", (long)pid);
    ssize_t n = readlink(path, out, size - 1);
    if (n < 0 || (size_t)n >= size - 1) return -1;
    out[n] = 0;
    return 0;
}
static pid_t proc_parent(pid_t pid)
{
    char path[64], line[160];
    long parent = -1;
    snprintf(path, sizeof(path), "/proc/%ld/status", (long)pid);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "PPid: %ld", &parent) == 1) break;
    fclose(f);
    return parent > 1 && parent <= INT_MAX ? (pid_t)parent : -1;
}
#ifndef LSC_OTA_STOCK_BOOTSTRAP
static int wrapper_ok(pid_t pid)
{
    char path[64], cmd[512];
    snprintf(path, sizeof(path), "/proc/%ld/cmdline", (long)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, cmd, sizeof(cmd)-1);
    close(fd);
    if (n <= 0) return 0;
    for (ssize_t i = 0; i < n; ++i) if (!cmd[i]) cmd[i] = ' ';
    cmd[n] = 0;
    return strstr(cmd, "/usr/sbin/ak_rtsp_wrapper.sh") != NULL;
}
#endif
static int supervisor_chain(pid_t daemon, pid_t *wrapper, pid_t *supervisor)
{
    char exe[256], path[64];
    struct stat expected, actual;
    snprintf(path, sizeof(path), "/proc/%ld/exe", (long)daemon);
#ifdef LSC_OTA_STOCK_BOOTSTRAP
    /* Standalone first-install executable, temporarily bind-mounted over
     * stock anyka_ipc. Only its actual child can use the install path. */
    struct stat ram;
    if (daemon != getppid() ||
        stat(STAGE "/stock_bootstrap", &ram) ||
        stat("/usr/bin/anyka_ipc", &expected) || stat(path, &actual) ||
        expected.st_dev != ram.st_dev || expected.st_ino != ram.st_ino ||
        expected.st_dev != actual.st_dev || expected.st_ino != actual.st_ino)
        return -1;
    *wrapper = daemon;
    *supervisor = proc_parent(daemon);
#else
    if (stat("/usr/bin/ak_rtsp", &expected) || stat(path, &actual) ||
        expected.st_dev != actual.st_dev || expected.st_ino != actual.st_ino)
        return -1;
    *wrapper = proc_parent(daemon);
    if (*wrapper <= 1 || !wrapper_ok(*wrapper)) return -1;
    *supervisor = proc_parent(*wrapper);
#endif
    if (*supervisor <= 1 || proc_exe(*supervisor, exe, sizeof(exe)) ||
        strcmp(exe, "/usr/bin/watchdog")) return -1;
    return 0;
}

/* Scan for userspace executables or mapped libraries backed by the APP
 * squashfs. Also catch open APP files/scripts. Rootfs services without
 * APP references remain alive. This is intentionally conservative. */
static int app_path(const char *p)
{
    return !strncmp(p, "/usr/", 5) || !strcmp(p, "/usr");
}
static int app_user(pid_t pid)
{
    char exe[256], path[96], line[512];
    if (proc_exe(pid, exe, sizeof(exe))) return 0; /* kernel thread / exited */
    if (app_path(exe)) return 1;
    snprintf(path, sizeof(path), "/proc/%ld/maps", (long)pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f))
        if (strstr(line, " /usr/")) { fclose(f); return 1; }
    fclose(f);
    snprintf(path, sizeof(path), "/proc/%ld/fd", (long)pid);
    DIR *d = opendir(path);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char target[256];
        ssize_t n = readlinkat(dirfd(d), e->d_name, target, sizeof(target)-1);
        if (n > 0) {
            target[n] = 0;
            if (app_path(target)) { closedir(d); return 1; }
        }
    }
    closedir(d);
    return 0;
}
static int stopped_or_exited(pid_t pid)
{
    char path[64], line[160], state = 0;
    snprintf(path, sizeof(path), "/proc/%ld/status", (long)pid);
    FILE *f = fopen(path, "r");
    if (!f) return errno == ENOENT;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "State: %c", &state) == 1) break;
    fclose(f);
    return state == 'T' || state == 't' || state == 'Z' || state == 'X';
}
static int wait_stopped(pid_t pid)
{
    for (int i = 0; i < 30; ++i) {
        if (stopped_or_exited(pid)) return 0;
        usleep(100000);
    }
    return -1;
}

static int quiesce(pid_t daemon, pid_t wrapper, pid_t supervisor)
{
    pid_t w, s;
    if (!feeder_alive() || watchdog_ping() != 0 ||
        supervisor_chain(daemon, &w, &s) != 0 || w != wrapper || s != supervisor)
        return -1;
    /* Stop respawning before requesting encoder/audio shutdown. */
#ifdef LSC_OTA_STOCK_BOOTSTRAP
    /* The original IPC process is already gone, replaced by our RAM launcher.
     * Keep its inherited fd alive; the independent feeder is running. */
    if (wrapper != daemon || kill(supervisor, SIGKILL) != 0 ||
        kill(daemon, SIGSTOP) != 0 || wait_stopped(daemon) != 0) return -1;
#else
    if (kill(supervisor, SIGKILL) != 0 || kill(wrapper, SIGSTOP) != 0 ||
        wait_stopped(wrapper) != 0 || kill(daemon, SIGTERM) != 0) return -1;
    for (int i = 0; i < 50 && !stopped_or_exited(daemon); ++i) usleep(100000);
    if (!stopped_or_exited(daemon) && kill(daemon, SIGKILL) != 0 && errno != ESRCH)
        return -1;
    if (wait_stopped(daemon)) return -1;
#endif
    for (int pass = 0; pass < 2; ++pass) {
        DIR *d = opendir("/proc");
        if (!d) return -1;
        struct dirent *e;
        while ((e = readdir(d))) {
            char *end;
            long p = strtol(e->d_name, &end, 10);
            if (*end || p <= 1 || p > INT_MAX || p == getpid() ||
                p == feeder || p == wrapper || p == supervisor) continue;
            if (app_user((pid_t)p)) {
                if (kill((pid_t)p, SIGSTOP) != 0 && errno != ESRCH) {
                    closedir(d); return -1;
                }
                if (wait_stopped((pid_t)p)) { closedir(d); return -1; }
                printf("quiesced APP user PID %ld\n", p);
            }
        }
        closedir(d);
        usleep(100000);
    }
    return feeder_alive() ? 0 : -1;
}

/* Block-at-a-time NOR programming: retries re-erase ONLY that block.
 * Validate the full raw APP independently after all blocks. */
static int flash_app(int mtd, int image)
{
    uint8_t expected[ERASE_SIZE], actual[ERASE_SIZE];
    for (unsigned off = 0; off < APP_SIZE; off += ERASE_SIZE) {
        if (!feeder_alive() || watchdog_ping() != 0 ||
            read_exact(image, expected, sizeof(expected))) return -1;
        int ok = 0;
        for (int attempt = 0; attempt < 3; ++attempt) {
            struct erase_info_user erase = { .start = off, .length = ERASE_SIZE };
            if (ioctl(mtd, MEMERASE, &erase) == 0 &&
                lseek(mtd, off, SEEK_SET) == off &&
                write(mtd, expected, sizeof(expected)) == sizeof(expected) &&
                lseek(mtd, off, SEEK_SET) == off &&
                read_exact(mtd, actual, sizeof(actual)) == 0 &&
                memcmp(expected, actual, sizeof(expected)) == 0) {
                ok = 1;
                break;
            }
            fprintf(stderr, "Block 0x%x verification/IO failed (attempt %d)\n", off, attempt+1);
        }
        if (!ok) return -1;
        if ((off + ERASE_SIZE) % (256u * 1024u) == 0)
            printf("Verified %u/%u bytes\n", off + ERASE_SIZE, APP_SIZE);
    }
    return 0;
}

static int run_ota(int argc, char **argv)
{
    int plain = argc == 2 && !strcmp(argv[1], "--preflight");
    int dry = argc == 3 && !strcmp(argv[1], "--dry-run");
    int install = argc == 3 && !strcmp(argv[1], "--install");
    if (!plain && !dry && !install)
        return fail("usage: ota_worker --preflight | --dry-run DAEMON_PID | --install DAEMON_PID");
    if (!plain && !ota_watchdog_fd_ok(OTA_WATCHDOG_FD))
        return fail("missing inherited watchdog descriptor");
    char *end = NULL;
    long daemon = plain ? 0 : strtol(argv[2], &end, 10);
    if (!plain && (daemon <= 1 || daemon > INT_MAX || *end))
        return fail("invalid daemon PID");
    if (geteuid() != 0) return fail("root required");
    struct stat st, manifest_stat, verified;
    int dir = open(STAGE, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0 || fstat(dir, &st) != 0 || st.st_uid != 0 ||
        (st.st_mode & 0777) != 0700)
        return fail("staging directory missing or not private");
    stage_dir = plain ? -1 : dir;
    if (!plain) {
        struct stat lock;
        int lockfd = private_file(dir, OTA_INSTALL_LOCK, &lock);
        if (lockfd < 0) return fail("missing installer reservation");
        close(lockfd);
    }
    int image = private_file(dir, "firmware.squashfs", &st);
    int manifest = private_file(dir, "manifest.signed", &manifest_stat);
    if (image < 0 || manifest < 0 || st.st_size != APP_SIZE ||
        manifest_stat.st_size <= OTA_SIGNATURE_BYTES ||
        manifest_stat.st_size > OTA_VERIFY_MAX)
        return fail("staged image or signed manifest invalid");
    uint8_t body[OTA_VERIFY_MAX], digest[64];
    size_t length = (size_t)manifest_stat.st_size;
    if (read_exact(manifest, body, length) != 0 ||
        fstat(manifest, &st) != 0 || !ota_same_file(&st, &manifest_stat))
        return fail("could not read stable signed manifest");
    close(manifest);
    char version[OTA_VERSION_MAX];
    if (ota_verify_fd(image, body, length, version, &verified) != 0)
        return fail("signature or image digest invalid");
    strcpy(target_version, version);
    uint8_t expected[64];
    if (ota_parse_manifest(body + OTA_SIGNATURE_BYTES,
                           length - OTA_SIGNATURE_BYTES, version, expected) != 0)
        return fail("manifest parse failed");
    if (lseek(image, 0, SEEK_SET) != 0) return fail("image seek failed");
    printf("Signature and image SHA-512 OK; target=%s, worker=%s\n",
           version, LSC_FIRMWARE_VERSION);
    if (!mtd_layout_ok()) return fail("unknown partition map");
    int mtd = open(MTD_DEVICE, (install ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC);
    if (mtd < 0 || fstat(mtd, &st) != 0 || !S_ISCHR(st.st_mode) ||
        major(st.st_rdev) != 90 || minor(st.st_rdev) != 14)
        return fail("APP character device missing or wrong major/minor");
    struct mtd_info_user info;
    if (ioctl(mtd, MEMGETINFO, &info) != 0)
        return fail("MEMGETINFO");
    printf("APP: type=%u size=%u erasesize=%u writesize=%u\n",
           info.type, info.size, info.erasesize, info.writesize);
    if (info.type != MTD_NORFLASH || info.size != APP_SIZE ||
        info.erasesize != ERASE_SIZE || info.writesize != 256)
        return fail("unsupported MTD geometry/type");
    if (hash_current_app(mtd, digest) != 0)
        return fail("raw APP read failed");
    printf("Current APP SHA-512: ");
    for (size_t i = 0; i < sizeof(digest); ++i) printf("%02x", digest[i]);
    printf("\n");
    if (plain) {
        close(image); close(mtd); close(dir);
        printf("PREFLIGHT OK (read-only; no installation)\n");
        return 0;
    }
    if (watchdog_ping() != 0) return fail("inherited WDIOC_KEEPALIVE failed");
    pid_t wrapper, supervisor;
    if (supervisor_chain((pid_t)daemon, &wrapper, &supervisor) != 0)
        return fail("unexpected supervisor chain");
    printf("Inherited watchdog OK, daemon=%ld wrapper=%ld supervisor=%ld\n",
           daemon, (long)wrapper, (long)supervisor);
    if (dry) {
        close(image); close(mtd);
        printf("DRY RUN OK: no processes stopped, no erase or write\n");
        if (write_result("dry_run_ok") != 0) return fail("could not save dry-run result");
        return 0;
    }
    if (!memcmp(digest, expected, sizeof(digest))) {
        close(image); close(mtd);
        printf("Image already installed: no write or reboot needed\n");
        if (write_result("already_installed") != 0) return fail("could not save result");
        return 0;
    }
    /* Absolutely no erase until the detached feeder has acknowledged
     * an ioctl and the signed image, MTD and supervisor were checked. */
    if (start_feeder() != 0) return fail("watchdog feeder startup failed");
    if (write_result("installing") != 0) {
        stop_feeder();
        return fail("cannot persist install marker");
    }
    handover = 1;
    if (quiesce((pid_t)daemon, wrapper, supervisor) != 0)
        return fail("could not quiesce APP processes");
    struct stat current;
    if (fstat(image, &current) || !ota_same_file(&current, &verified) ||
        lseek(image, 0, SEEK_SET) != 0)
        return fail("staged image changed before erase");
    destructive = 1;
    if (flash_app(mtd, image) != 0) return fail("erase/program/readback failed");
    if (lseek(mtd, 0, SEEK_SET) != 0 || hash_current_app(mtd, digest) != 0 ||
        memcmp(digest, expected, sizeof(digest)) ||
        fstat(image, &current) || !ota_same_file(&current, &verified))
        return fail("final APP digest mismatch");
    if (!feeder_alive()) return fail("watchdog feeder is not alive");
    close(mtd); close(image);
    if (write_result("success") != 0) return fail("could not persist success");
    printf("INSTALL OK: verified full raw APP SHA-512; rebooting\n");
    fflush(NULL);
    sync();
    if (reboot(RB_AUTOBOOT) != 0) return fail("reboot syscall failed");
    return 0;
}


static int worker_entry(int argc, char **argv)
{
#ifndef LSC_OTA_STOCK_BOOTSTRAP
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    int rc = run_ota(argc, argv);
    if (stage_dir >= 0) {
        if (rc) (void)write_result(destructive ? "flash_failed" :
                                   handover ? "handover_failed" : "preflight_failed");
        if (!handover) {
            stop_feeder();
            unlinkat(stage_dir, OTA_INSTALL_LOCK, 0);
        } else if (rc) {
            /* Keep feeder alive indefinitely; never reboot a possibly
             * partially erased APP. Recovery may require SD/UART. */
            fprintf(stderr, "No automatic reboot; watchdog feeder left running.\n");
            /* If the independent feeder exited, do not voluntarily
             * close the last fd; keep attempting pings pending recovery. */
            if (!feeder_alive()) {
                for (;;) { (void)watchdog_ping(); usleep(250000); }
            }
        }
    }
    return rc;
}

#ifdef LSC_OTA_STOCK_BOOTSTRAP
/* First-install only. Not compiled into the shipping OTA worker. */
#define STOCK_LOG "stock-bootstrap.log"
#define STOCK_INSTALL "stock.install"
#define STOCK_CANCEL "stock.cancel"
#define STOCK_WAIT_SECONDS 300

static int stock_command(int dir, const char *name, const char *expected)
{
    struct stat st;
    int fd = private_file(dir, name, &st);
    if (fd < 0) return 0;
    char data[32];
    size_t n = strlen(expected);
    int ok = n < sizeof(data) && st.st_size == (off_t)n &&
             read_exact(fd, (uint8_t *)data, n) == 0 &&
             memcmp(data, expected, n) == 0;
    close(fd);
    if (!ok) return 0;
    return unlinkat(dir, name, 0) == 0;
}

static int stock_run_child(int dir, int dry)
{
    int reservation = openat(dir, OTA_INSTALL_LOCK, O_CREAT | O_EXCL |
                             O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
    if (reservation < 0) return fail("stock installer already reserved");
    close(reservation);
    char parent[24];
    snprintf(parent, sizeof(parent), "%ld", (long)getpid());
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        unlinkat(dir, OTA_INSTALL_LOCK, 0);
        return fail("cannot fork stock installer");
    }
    if (pid == 0) {
        if (setsid() < 0) {
            unlinkat(dir, OTA_INSTALL_LOCK, 0);
            _exit(1);
        }
        close(dir);
        char *argv[] = { "stock_bootstrap", dry ? "--dry-run" : "--install",
                         parent, NULL };
        _exit(worker_entry(3, argv));
    }
    /* The parent keeps the inherited device fed while the worker runs.
     * On installation the worker starts its own feeder and stops us. */
    unsigned ticks = 0;
    for (;;) {
        int status;
        pid_t finished = waitpid(pid, &status, WNOHANG);
        if (finished == pid) {
            if (dry) unlinkat(dir, OTA_INSTALL_LOCK, 0);
            return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        }
        if (finished < 0 && errno != EINTR) return fail("stock worker wait failed");
        if (dry && ++ticks >= 240) {
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, NULL, 0);
            unlinkat(dir, OTA_INSTALL_LOCK, 0);
            return fail("stock dry run timed out");
        }
        if (watchdog_ping() != 0) perror("stock parent KEEPALIVE");
        usleep(250000);
    }
}

/* Restore the original stock process only while its original supervisor
 * remains our parent. Never resume APP users after destructive handover. */
static int stock_restore(pid_t supervisor, const struct stat *self)
{
    char exe[256];
    struct stat bound;
    if (getppid() != supervisor ||
        proc_exe(supervisor, exe, sizeof(exe)) ||
        strcmp(exe, "/usr/bin/watchdog") ||
        stat("/usr/bin/anyka_ipc", &bound))
        return -1;
    if (bound.st_dev == self->st_dev && bound.st_ino == self->st_ino) {
        if (umount2("/usr/bin/anyka_ipc", MNT_DETACH) != 0 ||
            stat("/usr/bin/anyka_ipc", &bound) != 0 ||
            (bound.st_dev == self->st_dev && bound.st_ino == self->st_ino))
            return -1;
    }
    printf("STOCK CANCEL: restoring original supervisor\n");
    return kill(supervisor, SIGCONT);
}

static int stock_launcher(void)
{
    struct stat bound, self, ram, st;
    char exe[256];
    pid_t supervisor = getppid();
    if (geteuid() != 0 || supervisor <= 1 ||
        proc_exe(supervisor, exe, sizeof(exe)) ||
        strcmp(exe, "/usr/bin/watchdog") ||
        stat("/usr/bin/anyka_ipc", &bound) || stat("/proc/self/exe", &self) ||
        stat(STAGE "/stock_bootstrap", &ram) ||
        bound.st_dev != self.st_dev || bound.st_ino != self.st_ino ||
        bound.st_dev != ram.st_dev || bound.st_ino != ram.st_ino ||
        !ota_watchdog_fd_ok(OTA_WATCHDOG_FD) || watchdog_ping() != 0)
        return fail("stock launcher binding, supervisor or inherited watchdog invalid");

    /* Use only the private RAM directory, with no inherited stock sockets. */
    for (int i = 3; i < 1024; ++i) if (i != OTA_WATCHDOG_FD) close(i);
    umask(077);
    int dir = open(STAGE, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0 || fstat(dir, &st) || st.st_uid != 0 ||
        (st.st_mode & 0777) != 0700)
        return fail("stock staging directory invalid");
    int log = openat(dir, STOCK_LOG, O_WRONLY | O_APPEND | O_CREAT |
                     O_NOFOLLOW | O_CLOEXEC, 0600);
    int null = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (log < 0 || null < 0 || dup2(log, STDOUT_FILENO) < 0 ||
        dup2(log, STDERR_FILENO) < 0 || dup2(null, STDIN_FILENO) < 0)
        return fail("stock launcher log setup failed");
    close(log);
    close(null);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);

    /* A previous or partially staged trigger must never start a flash. */
    unlinkat(dir, STOCK_INSTALL, 0);
    unlinkat(dir, STOCK_CANCEL, 0);
    if (fstatat(dir, OTA_INSTALL_LOCK, &st, AT_SYMLINK_NOFOLLOW) == 0)
        return fail("stock installer reservation already exists");

    /* Stock's application heartbeat will cease when anyka_ipc is replaced.
     * Freeze its supervisor only AFTER our first successful ioctl. This
     * prevents software-triggered reboots while we await confirmation. */
    if (watchdog_ping() != 0 || kill(supervisor, SIGSTOP) != 0 ||
        wait_stopped(supervisor) != 0) {
        (void)kill(supervisor, SIGCONT);
        return fail("stock supervisor could not be paused");
    }
    printf("Stock supervisor paused; inherited watchdog feeding; launcher=%ld supervisor=%ld\n",
           (long)getpid(), (long)supervisor);
    int dry_ok = stock_run_child(dir, 1) == 0;
    printf("STOCK DRY RUN: %s; no APP write before explicit install trigger\n",
           dry_ok ? "OK" : "FAILED");
    printf("STOCK CONFIRMATION: expires in %d seconds\n", STOCK_WAIT_SECONDS);

    unsigned ticks = dry_ok ? 0u : STOCK_WAIT_SECONDS * 4u;
    int restore_attempted = 0, install_attempted = 0;
    for (;;) {
        if (watchdog_ping() != 0) perror("stock launcher KEEPALIVE");
        int cancel = stock_command(dir, STOCK_CANCEL, "cancel\n");
        if (!install_attempted && (cancel || (!restore_attempted && ++ticks >= STOCK_WAIT_SECONDS * 4u))) {
            restore_attempted = 1;
            dry_ok = 0;
            if (stock_restore(supervisor, &self) == 0) return 0;
            fprintf(stderr, "STOCK CANCEL FAILED: watchdog feeding retained\n");
        }
        if (stock_command(dir, STOCK_INSTALL, "install\n")) {
            if (!dry_ok) fprintf(stderr, "Install refused: stock dry run failed\n");
            else {
                install_attempted = 1;
                printf("STOCK INSTALL: explicit confirmation received\n");
                if (stock_run_child(dir, 0) != 0)
                    fprintf(stderr, "Stock worker exited unsuccessfully; inspect log\n");
                /* Do not retry automatically, including after errors. */
                dry_ok = 0;
            }
        }
        usleep(250000);
    }
}
#endif

int main(int argc, char **argv)
{
#ifdef LSC_OTA_STOCK_BOOTSTRAP
    if (argc == 2 && !strcmp(argv[1], "--preflight"))
        return worker_entry(argc, argv);
    return stock_launcher();
#else
    return worker_entry(argc, argv);
#endif
}
