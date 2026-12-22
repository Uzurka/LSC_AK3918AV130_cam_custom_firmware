#pragma once
/*
 * Reliable clocks on the camera's 4.4 kernel.
 *
 * ak_rtsp is built with Zig's musl, which uses a 64-bit time_t on 32-bit ARM
 * (time64). On this kernel, clock_gettime()/time() as provided by that libc
 * return erratic values (observed on hardware: CLOCK_MONOTONIC jumping
 * forward by tens of seconds and going backwards between 1 s polls), which
 * broke night.c's anti-flap lock and made the auto night->day switch never
 * fire. These helpers bypass libc and issue the legacy 32-bit
 * clock_gettime syscall directly (__NR_clock_gettime = 263 on ARM EABI,
 * present on every kernel), with the matching 32-bit timespec layout.
 * On failure they fall back to libc so they never make things worse.
 */
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

#ifndef AK_NR_CLOCK_GETTIME32
#define AK_NR_CLOCK_GETTIME32 263   /* ARM EABI __NR_clock_gettime (32-bit) */
#endif

struct ak_timespec32 { int32_t tv_sec; int32_t tv_nsec; };

static inline int ak_clock_get(clockid_t clk, uint32_t *sec, uint32_t *nsec)
{
#if defined(__arm__) && !defined(__aarch64__)
    /* Syscall number 263 is only clock_gettime on 32-bit ARM EABI: never
     * issue it on another architecture (e.g. a host test build). */
    struct ak_timespec32 t = { 0, 0 };
    if (syscall(AK_NR_CLOCK_GETTIME32, clk, &t) == 0) {
        *sec  = (uint32_t)t.tv_sec;
        *nsec = (uint32_t)t.tv_nsec;
        return 0;
    }
#endif
    struct timespec ts = { 0, 0 };
    if (clock_gettime(clk, &ts) != 0) return -1;
    *sec  = (uint32_t)ts.tv_sec;
    *nsec = (uint32_t)ts.tv_nsec;
    return 0;
}

/* Milliseconds on CLOCK_MONOTONIC (time since boot). */
static inline long long ak_mono_ms(void)
{
    uint32_t s = 0, ns = 0;
    ak_clock_get(CLOCK_MONOTONIC, &s, &ns);
    return (long long)s * 1000 + ns / 1000000;
}

/* Seconds on CLOCK_REALTIME (replacement for time(NULL)). */
static inline uint32_t ak_real_sec(void)
{
    uint32_t s = 0, ns = 0;
    ak_clock_get(CLOCK_REALTIME, &s, &ns);
    return s;
}
