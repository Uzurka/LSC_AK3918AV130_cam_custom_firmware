#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* The stock supervisor's open watchdog file is inherited by ak_rtsp.
 * Never reopen /dev/watchdog or write the magic-close character.
 * Child launcher duplicates the inherited open file onto fd 4. */
#define OTA_WATCHDOG_FD 4
#define OTA_INSTALL_LOCK "install.lock"
#define OTA_WORKER_NAME "ota_worker"
#define OTA_WORKER_SOURCE "/usr/sbin/ota_worker"
#define OTA_INSTALL_LOG "install.log"
#define OTA_RESULT "/etc/config/ota.result"

static inline int ota_watchdog_fd_ok(int fd)
{
    struct stat s, dev;
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && (flags & O_ACCMODE) == O_RDWR &&
           fstat(fd, &s) == 0 && stat("/dev/watchdog", &dev) == 0 &&
           S_ISCHR(s.st_mode) && S_ISCHR(dev.st_mode) &&
           major(s.st_rdev) == 10 && minor(s.st_rdev) == 130 &&
           s.st_rdev == dev.st_rdev;
}
