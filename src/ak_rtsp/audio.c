#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <stdint.h>
#include <pthread.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "audio.h"
#include <stdlib.h>
#include "ak_time.h"

static int g_audio_fd = -1;

/* Opened alongside capture. A prior debugging session
 * found the likely reason SET_MODE(0) crashed the kernel on this fd in
 * every earlier session: a fresh, path-tagged ground-truth capture (isp_hook.c
 * extended with open()/read()/write() hooks) shows real anyka_ipc opens this
 * exact device O_WRONLY (flags=0x1), not O_RDWR like this code used to —
 * and calls the identical SET_MODE(0) successfully there. Switched the open()
 * call below to O_WRONLY and re-added SET_MODE(0) to test that theory
 * directly. If it still crashes, that disproves the open-mode theory (still
 * useful — narrows the search further) rather than being a regression to
 * avoid. */
static int g_audio_playback_fd = -1;
static int g_audio_loopback_fd = -1;

static volatile int g_playback_running = 0;
static volatile int g_playback_thread_started = 0;
static pthread_t    g_playback_tid;

static volatile int g_audio_running = 0;
static pthread_t    g_audio_tid;

static void audio_close_aux(void); /* closes g_audio_playback_fd/g_audio_loopback_fd */

#define AUDIO_RING_SLOTS 8

struct audio_slot {
    int16_t samples[AUDIO_PERIOD_SAMPLES];
    size_t  n_samples;
};

static struct audio_slot g_ring[AUDIO_RING_SLOTS];
static volatile uint32_t g_ring_write = 0; /* total periods produced */
static volatile uint32_t g_ring_read  = 0; /* total periods consumed */

/* Reports exactly which step failed (added after a real hardware run came
 * back with a bare "audio_init: config ioctl: Not a tty" (ENOTTY) and no
 * way to tell which of the 9 calls it was — turned out to be GET_CAPS
 * specifically). */
#define AUDIO_IOC(step_name, expr) \
    do { \
        if ((expr) < 0) { \
            fprintf(stderr, "audio_init: step '%s' failed: %s (errno=%d)\n", \
                    step_name, strerror(errno), errno); \
            goto fail; \
        } \
    } while (0)

/* Same as AUDIO_IOC but non-fatal — for calls confirmed to be pure
 * informational reads in the real capture (their result was never fed into
 * any later SET call, only logged). GET_CAPS (nr=0x81) failed with ENOTTY
 * on a real hardware test of a capture-only client — best-supported theory
 * is it needs some cross-stream precondition only met when anyka_ipc's
 * playback+capture+loopback streams are all open together, which a
 * capture-only client like this one has no reason to replicate. Applied to
 * the other pure-GET informational
 * calls too on the same reasoning, since they were never load-bearing. */
#define AUDIO_IOC_WARN(step_name, expr) \
    do { \
        if ((expr) < 0) { \
            fprintf(stderr, "audio_init: step '%s' failed (non-fatal): %s (errno=%d)\n", \
                    step_name, strerror(errno), errno); \
        } \
    } while (0)

/* Hard-capped retry count for both the capture and playback streaming loops,
 * added 2026-07-04 after a real hardware test: with read() returning EPERM
 * immediately (not blocking), the previous unbounded "retry every 10ms
 * forever" loop hammered the driver at ~100Hz with no backoff, and the
 * camera hard-rebooted partway through that run. A capture/playback loop must never retry
 * a failing syscall indefinitely at that rate — give up after a handful of
 * consecutive failures and stop cleanly instead. */
#define AUDIO_MAX_CONSECUTIVE_FAILS 5

/* Configures the playback fd matching the real, path-tagged ground-truth
 * order: SET_STATE(0) -> SET_MODE(0) ->
 * SET_RATE(8000) -> SET_PERIODS(4) -> SET_STATE(4). SET_MODE(0) is skipped
 * below — confirmed to still crash the kernel even with the
 * O_WRONLY open fix, same signature every time. Root cause is
 * unresolved (unlike capture_ioctl's dispatch, playback_ioctl's real
 * dispatch hasn't been decompiled/read yet — that would be the next Ghidra
 * step if playback support is ever needed). Skipped for now since playback
 * isn't required for the actual goal (capture) and this crash was
 * repeatedly blocking us from observing capture's own read() result. All
 * steps here are non-fatal (AUDIO_IOC_WARN) — this is a best-effort peer
 * stream for capture's benefit, not something we depend on ourselves. */
static void audio_configure_playback(void)
{
    if (g_audio_playback_fd < 0) return;

    int32_t v;

    v = 0;
    AUDIO_IOC_WARN("playback SET_STATE(0)", ioctl(g_audio_playback_fd, AKPCM_IOC_SET_STATE, &v));

    v = AUDIO_SAMPLE_RATE;
    AUDIO_IOC_WARN("playback SET_RATE", ioctl(g_audio_playback_fd, AKPCM_IOC_SET_RATE, &v));

    v = 4;
    AUDIO_IOC_WARN("playback SET_PERIODS(4)", ioctl(g_audio_playback_fd, AKPCM_IOC_SET_PERIODS, &v));

    v = 4;
    AUDIO_IOC_WARN("playback SET_STATE(4)", ioctl(g_audio_playback_fd, AKPCM_IOC_SET_STATE, &v));

    printf("[ak_rtsp] audio: %s configured+started (%dHz/%dch/%dbit)\n",
           DEV_PCM_PLAYBACK, AUDIO_SAMPLE_RATE, AUDIO_CHANNELS, AUDIO_BITS);
}

/* Keeps the playback fd actively streaming for the duration of capture —
 * the real test of a theory:
 * whether capture's read() EPERM needs a sibling stream genuinely running,
 * not merely open/configured. Writes silence; audible output is a non-issue
 * since the speaker path is out of scope for this project. Same
 * retry-cap/backoff discipline as the capture loop. */
/* ---- Talkback ----------------------------------------------------------- */
#define TALK_IOC_SOURCES  _IOW('P', 0x10, int)  /* mixer out routing (audio.c's "SET_STATE") */
#define TALK_IOC_GAIN     _IOW('P', 0x30, int)  /* output gain (audio.c's "SET_PERIODS") */
#define TALK_IOC_SPEAKER  _IOW('P', 0x81, int)  /* amp enable (drives GPIO 69) */

/* Stream start ioctls, from berobloom's aoplay.c (AK3918AV100 SDK ak_pcm.h).
 * audio.c never issues RESUME on the playback stream (its "SET_MODE" — see
 * audio_configure_playback()), so the stream it opens is never actually
 * started: every write() fails and its silence thread gives up after 5
 * tries. Talkback therefore starts the stream itself, the aoplay way. */
struct talk_pars {
    unsigned int id, rate, channels, sample_bits, period_bytes, periods, reserved;
};
#define TALK_IOC_PREPARE  _IOW('P', 0xE0, struct talk_pars)
#define TALK_IOC_RESUME   _IO('P', 0xE1)
#define TALK_IOC_GET_PARS _IOR('P', 0xF2, struct talk_pars)

#define TALK_IDLE_SRC     4      /* routing audio_configure_playback() leaves in place */
#define TALK_IDLE_GAIN    4      /* gain audio_configure_playback() leaves in place */
#define TALK_RING         16384  /* samples (~2 s @ 8 kHz) */
#define TALK_PREFILL      480    /* 60 ms of jitter buffer before starting */
#define TALK_IDLE_MS      1000   /* no data for this long -> amp off */

static pthread_mutex_t g_talk_lock = PTHREAD_MUTEX_INITIALIZER;
static int16_t  g_talk_ring[TALK_RING];
static uint32_t g_talk_head, g_talk_tail;           /* head = write, tail = read */

/* Notifications are staged as G.711 A-law (8 kHz mono). The playback
 * owner moves one at a time into the existing PCM ring. All accesses
 * after audio_start() creates the workers use g_talk_lock. */
static uint8_t g_boot_sound[TALK_RING], g_wifi_sound[TALK_RING];
static size_t g_boot_sound_len, g_wifi_sound_len;
static int g_notification_in_ring;
#define WIFI_READY_FLAG "/tmp/.lsc_wifi_ready"
#define WIFI_PLAYED_FLAG "/tmp/.lsc_wifi_sound_played"
/* src: ak_pcm.h MIXER_OUT_SEL bits — 4 = DAC, 2 = LINEIN, 1 = MIC. aoplay's
 * 6 (DAC+LINEIN) also routes the analog input straight to the speaker
 * (feedback/larsen), so DAC only is the default. */
static talk_cfg_t g_talk_cfg = { .gain = 5, .channels = 2, .src = 4,
                                 .period_bytes = 512, .duplex = 0 };

static int g_mic_gain = 2;   /* value audio_init_capture() sets ("SET_PERIODS(2)") */

int audio_get_mic_gain(void) { return g_mic_gain; }

int audio_set_mic_gain(int gain)
{
    if (gain < 0 || gain > 7) return -1;
    if (g_audio_fd < 0) return -1;
    int v = gain;
    /* nr 0x30 = IOC_SET_GAIN in ak_pcm.h; same request code audio_init_capture() uses */
    if (ioctl(g_audio_fd, AKPCM_IOC_SET_PERIODS, &v) < 0) {
        printf("[audio] set mic gain %d failed: %s\n", gain, strerror(errno));
        return -1;
    }
    g_mic_gain = gain;
    printf("[audio] mic gain = %d\n", gain);
    return 0;
}
static volatile int g_talk_active = 0;

void audio_talk_get_cfg(talk_cfg_t *out) { *out = g_talk_cfg; }
void audio_talk_set_cfg(const talk_cfg_t *in) { g_talk_cfg = *in; }
int  audio_talk_active(void) { return g_talk_active; }

/* ITU-T G.711 decoders (classic Sun reference implementation). */
static int16_t alaw2lin(uint8_t a)
{
    a ^= 0x55;
    int t = (a & 0x0f) << 4;
    int seg = (a & 0x70) >> 4;
    switch (seg) {
    case 0:  t += 8; break;
    case 1:  t += 0x108; break;
    default: t += 0x108; t <<= seg - 1; break;
    }
    return (int16_t)((a & 0x80) ? t : -t);
}

static int16_t ulaw2lin(uint8_t u)
{
    u = (uint8_t)~u;
    int t = ((u & 0x0f) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

/* One attempt per kernel boot; /tmp survives watchdog process restarts
 * but is cleared at reboot. Missing or invalid audio files are nonfatal. */
static size_t notification_load(const char *enabled_env, const char *file_env,
                                const char *default_path, const char *marker,
                                uint8_t *dst, const char *name)
{
    const char *enabled = getenv(enabled_env);
    const char *path = getenv(file_env);
    if (!enabled || strcmp(enabled, "1") != 0 ||
        g_audio_playback_fd < 0 || access(marker, F_OK) == 0)
        return 0;
    if (!path || !*path) path = default_path;
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("[%s-sound] cannot open %s: %s\n", name, path, strerror(errno));
        return 0;
    }
    size_t n = fread(dst, 1, TALK_RING, f);
    int extra = fgetc(f);
    int failed = ferror(f);
    fclose(f);
    if (failed || extra != EOF || n < TALK_PREFILL) {
        printf("[%s-sound] invalid A-law file (expected %d..%d bytes)\n",
               name, TALK_PREFILL, TALK_RING);
        return 0;
    }
    printf("[%s-sound] loaded %zu bytes (%s)\n", name, n, path);
    return n;
}

/* Reserve the attempt before exposing it to the speaker. Do not repeat
 * after a watchdog restart, even if an interphone interrupts playback. */
static int notification_reserve(const char *marker)
{
    int fd = open(marker, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        if (errno != EEXIST) perror("[notification] create marker");
        return 0;
    }
    close(fd);
    return 1;
}

static void notification_load_all(void)
{
    const char *boot_marker = "/tmp/.lsc_boot_sound_played";
    g_notification_in_ring = 0;
    g_boot_sound_len = notification_load("AK_SOUND_BOOT",
        "AK_SOUND_BOOT_FILE", "/usr/share/lsc-boot.alaw",
        boot_marker, g_boot_sound, "boot");
    if (g_boot_sound_len && !notification_reserve(boot_marker))
        g_boot_sound_len = 0;
    g_wifi_sound_len = notification_load("AK_SOUND_WIFI_CONNECTED",
        "AK_SOUND_WIFI_FILE", "/usr/share/lsc-wifi.alaw",
        WIFI_PLAYED_FLAG, g_wifi_sound, "wifi");
}

/* Caller holds g_talk_lock and has verified that the ring is empty. */
static void notification_queue(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        g_talk_ring[g_talk_head % TALK_RING] = alaw2lin(data[i]);
        g_talk_head++;
    }
    g_notification_in_ring = 1;
}

/* Only called by the playback owner. Waiting for speaker OFF and an empty
 * ring avoids playing on top of a boot sound or a live interphone session.
 * The wrapper creates WIFI_READY_FLAG after WPA completion and IPv4.
 * No external processes or network waits run in the audio threads. */
static void notification_try_enqueue(void)
{
    size_t queued = 0;
    const char *name = NULL;
    pthread_mutex_lock(&g_talk_lock);
    if (g_talk_head == g_talk_tail && !g_talk_active) {
        if (g_boot_sound_len) {
            queued = g_boot_sound_len;
            name = "boot";
            notification_queue(g_boot_sound, queued);
            g_boot_sound_len = 0;
        } else if (g_wifi_sound_len && access(WIFI_READY_FLAG, F_OK) == 0) {
            if (notification_reserve(WIFI_PLAYED_FLAG)) {
                queued = g_wifi_sound_len;
                name = "wifi";
                notification_queue(g_wifi_sound, queued);
            }
            g_wifi_sound_len = 0;
        }
    }
    pthread_mutex_unlock(&g_talk_lock);
    if (queued) {
        printf("[%s-sound] queued %zu samples\n", name, queued);
        fflush(stdout);
    }
}

void audio_talk_push_g711(const uint8_t *data, size_t len, int pt)
{
    static int warned_pt = -1, warned_full = 0;
    if (pt != 0 && pt != 8) {
        if (warned_pt != pt) {
            printf("[talk] unsupported RTP payload type %d (want 0=PCMU or 8=PCMA)\n", pt);
            warned_pt = pt;
        }
        return;
    }
    pthread_mutex_lock(&g_talk_lock);
    /* Incoming interphone audio always wins. Drop an interrupted
     * notification, but allow a not-yet-played Wi-Fi prompt after talk ends. */
    if (len) {
        g_boot_sound_len = 0;
        if (g_notification_in_ring) {
            g_talk_tail = g_talk_head;
            g_notification_in_ring = 0;
        }
    }
    for (size_t i = 0; i < len; i++) {
        if (g_talk_head - g_talk_tail >= TALK_RING) {
            if (!warned_full) { printf("[talk] queue full, dropping audio\n"); warned_full = 1; }
            break;
        }
        g_talk_ring[g_talk_head % TALK_RING] = (pt == 8) ? alaw2lin(data[i]) : ulaw2lin(data[i]);
        g_talk_head++;
    }
    pthread_mutex_unlock(&g_talk_lock);
    if (g_talk_head - g_talk_tail < TALK_RING) warned_full = 0;
}

static size_t talk_avail(void)
{
    pthread_mutex_lock(&g_talk_lock);
    size_t n = g_talk_head - g_talk_tail;
    pthread_mutex_unlock(&g_talk_lock);
    return n;
}

/* Pops up to n samples; zero-fills the remainder. Returns samples popped. */
static size_t talk_pop(int16_t *dst, size_t n)
{
    pthread_mutex_lock(&g_talk_lock);
    size_t avail = g_talk_head - g_talk_tail, got = avail < n ? avail : n;
    for (size_t i = 0; i < got; i++)
        dst[i] = g_talk_ring[(g_talk_tail + i) % TALK_RING];
    g_talk_tail += got;
    if (g_talk_tail == g_talk_head)
        g_notification_in_ring = 0;
    pthread_mutex_unlock(&g_talk_lock);
    for (size_t i = got; i < n; i++) dst[i] = 0;
    return got;
}

static void talk_set_state(int on)
{
    int fd = g_audio_playback_fd, v;
    if (on) {
        v = 1;                  ioctl(fd, TALK_IOC_SPEAKER, &v);
        v = g_talk_cfg.gain;    if (ioctl(fd, TALK_IOC_GAIN, &v) < 0)    perror("[talk] SET_GAIN");
        v = g_talk_cfg.src;     if (ioctl(fd, TALK_IOC_SOURCES, &v) < 0) perror("[talk] SET_SOURCES");
        printf("[talk] speaker ON (gain=%d src=%d ch=%d)\n",
               g_talk_cfg.gain, g_talk_cfg.src, g_talk_cfg.channels);
    } else {
        v = TALK_IDLE_SRC;      ioctl(fd, TALK_IOC_SOURCES, &v);
        v = TALK_IDLE_GAIN;     ioctl(fd, TALK_IOC_GAIN, &v);
        v = 0;                  ioctl(fd, TALK_IOC_SPEAKER, &v);
        printf("[talk] speaker OFF\n");
    }
    g_talk_active = on;
}

/* Talk thread: only active when audio.c's own silence thread is NOT running
 * (the normal case, see the TALK_IOC_PREPARE comment). Starts the stream
 * with the aoplay sequence on activation, keeps the DAC fed (silence during
 * short gaps), and switches the amp off after TALK_IDLE_MS without data. */
static volatile int g_talk_thread_running = 0;
static pthread_t    g_talk_tid;


/* Experimental playback reference probe. Disabled by default. */
#define LOOPBACK_IOC_PREPARE   0x401c50e0UL
#define LOOPBACK_IOC_TIMESTAMP 0x800850e6UL
#define LOOPBACK_IOC_RESET     0x000050e3UL

#define LOOPBACK_PERIOD_BYTES 512
#define LOOPBACK_MONO_BYTES   256

static pthread_t g_loopback_probe_tid;
static int g_loopback_probe_started = 0;
static int g_loopback_probe_attempted = 0;

static void *loopback_probe_worker(void *arg)
{
    (void)arg;

    int16_t samples[LOOPBACK_MONO_BYTES / 2];
    unsigned frames = 0, count = 0, zeros = 0;
    unsigned peak = 0, empty = 0, failures = 0;
    unsigned gaps = 0, backwards = 0;
    uint64_t last_ts = 0;
    uint64_t min_dt = UINT64_MAX, max_dt = 0;
    int timestamps = 1;
    long long last_log = ak_mono_ms();

    /* Only allow cancellation around blocking operations. */
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

    for (;;) {
        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
        ssize_t n = read(g_audio_loopback_fd,
                         samples, sizeof(samples));
        int err = errno;
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

        int wait = 0;

        if (n < 0 && err != EAGAIN && err != EINTR) {
            fprintf(stderr, "[loopback] read error: %s\n",
                    strerror(err));

            if (++failures >= 5)
                break;

            wait = 1;
        } else if (n <= 0) {
            empty++;
            wait = 1;
        } else if (n > (ssize_t)sizeof(samples) || n % 2) {
            fprintf(stderr, "[loopback] invalid read size: %zd\n", n);
            break;
        } else {
            failures = 0;
            frames++;

            for (size_t i = 0; i < (size_t)n / 2; i++) {
                int v = samples[i];
                unsigned a = v < 0 ? (unsigned)-v : (unsigned)v;

                if (a > peak)
                    peak = a;

                if (a == 0)
                    zeros++;

                count++;
            }

            if (timestamps) {
                uint64_t ts = 0;

                if (ioctl(g_audio_loopback_fd,
                          LOOPBACK_IOC_TIMESTAMP, &ts) < 0) {
                    perror("[loopback] timestamp ioctl");
                    timestamps = 0;
                } else {
                    if (last_ts && ts < last_ts) {
                        backwards++;
                    } else if (last_ts) {
                        uint64_t dt = ts - last_ts;

                        if (dt < min_dt)
                            min_dt = dt;
                        if (dt > max_dt)
                            max_dt = dt;
                        if (dt > 24000)
                            gaps++;
                    }

                    last_ts = ts;
                }
            }
        }

        long long now = ak_mono_ms();

        if (now - last_log >= 1000) {
            printf("[loopback] frames=%u samples=%u "
                   "peak=%u zeros=%u empty=%u "
                   "delta_us=%llu..%llu gaps=%u backwards=%u\n",
                   frames, count, peak, zeros, empty,
                   (unsigned long long)
                       (min_dt == UINT64_MAX ? 0 : min_dt),
                   (unsigned long long)max_dt,
                   gaps, backwards);

            fflush(stdout);

            frames = count = zeros = peak = empty = 0;
            gaps = backwards = 0;
            min_dt = UINT64_MAX;
            max_dt = 0;
            last_log = now;
        }

        if (wait) {
            pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
            usleep(10000);
            pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
        }
    }

    ioctl(g_audio_loopback_fd, LOOPBACK_IOC_RESET, 0);

    fprintf(stderr, "[loopback] probe stopped after error\n");
    fflush(stderr);

    return NULL;
}

static void loopback_probe_stop(void)
{
    if (!g_loopback_probe_started)
        return;

    printf("[loopback] stopping probe\n");
    fflush(stdout);

    pthread_cancel(g_loopback_probe_tid);
    pthread_join(g_loopback_probe_tid, NULL);

    ioctl(g_audio_loopback_fd, LOOPBACK_IOC_RESET, 0);
    g_loopback_probe_started = 0;

    printf("[loopback] probe stopped\n");
    fflush(stdout);
}

static void loopback_probe_start(const struct talk_pars *play)
{
    const char *env = getenv("AK_LOOPBACK_PROBE");

    if (!env || strcmp(env, "1") != 0 ||
        g_loopback_probe_attempted)
        return;

    g_loopback_probe_attempted = 1;

    if (g_audio_loopback_fd < 0)
        return;

    if (play->rate != 8000 ||
        play->channels != 2 ||
        play->sample_bits != 16 ||
        play->period_bytes != LOOPBACK_PERIOD_BYTES) {
        fprintf(stderr, "[loopback] incompatible playback geometry\n");
        return;
    }

    int flags = fcntl(g_audio_loopback_fd, F_GETFL);

    if (flags < 0 ||
        fcntl(g_audio_loopback_fd, F_SETFL,
              flags | O_NONBLOCK) < 0) {
        perror("[loopback] O_NONBLOCK");
        return;
    }

    struct talk_pars pars = {
        .id           = 0,
        .rate         = 8000,
        .channels     = 1,
        .sample_bits  = 16,
        .period_bytes = LOOPBACK_PERIOD_BYTES,
        .periods      = 16,
        .reserved     = 0
    };

    if (ioctl(g_audio_loopback_fd,
              LOOPBACK_IOC_PREPARE, &pars) < 0) {
        perror("[loopback] PREPARE");
        return;
    }

    printf("[loopback] PREPARE OK: 8000Hz mono "
           "16bit DMA period=512 read=256\n");
    fflush(stdout);

    int rc = pthread_create(&g_loopback_probe_tid, NULL,
                            loopback_probe_worker, NULL);

    if (rc != 0) {
        fprintf(stderr, "[loopback] pthread_create: %s\n",
                strerror(rc));
        ioctl(g_audio_loopback_fd, LOOPBACK_IOC_RESET, 0);
        return;
    }

    g_loopback_probe_started = 1;
}

static int talk_start_stream(int fd)
{
    struct talk_pars p;
    memset(&p, 0, sizeof(p));
    ioctl(fd, TALK_IOC_GET_PARS, &p);
    p.rate         = 8000;
    p.channels     = (unsigned)g_talk_cfg.channels;
    p.sample_bits  = 16;
    p.period_bytes = (unsigned)g_talk_cfg.period_bytes;
    p.periods      = 16;
    p.reserved     = 0;

    int v;
    v = 1;                if (ioctl(fd, TALK_IOC_SPEAKER, &v) < 0) perror("[talk] SET_SPEAKER");
    v = g_talk_cfg.gain;  if (ioctl(fd, TALK_IOC_GAIN, &v) < 0)    perror("[talk] SET_GAIN");
    loopback_probe_stop();
    if (ioctl(fd, TALK_IOC_PREPARE, &p) < 0) {
        printf("[talk] PREPARE failed: %s\n", strerror(errno));
        return -1;
    }
    v = g_talk_cfg.src;   if (ioctl(fd, TALK_IOC_SOURCES, &v) < 0) perror("[talk] SET_SOURCES");
    if (ioctl(fd, TALK_IOC_RESUME) < 0) {
        printf("[talk] RESUME failed: %s\n", strerror(errno));
        return -1;
    }
    loopback_probe_start(&p);
    printf("[talk] speaker ON, stream started (gain=%d src=%d ch=%d period=%d)\n",
           g_talk_cfg.gain, g_talk_cfg.src, g_talk_cfg.channels, g_talk_cfg.period_bytes);
    g_talk_active = 1;
    return 0;
}

static void *talk_direct_loop(void *arg)
{
    (void)arg;
    int16_t mono[AUDIO_PERIOD_SAMPLES];
    int16_t out[AUDIO_PERIOD_SAMPLES * 2];
    long long last_data_ms = 0;

    while (g_talk_thread_running) {
        int fd = g_audio_playback_fd;
        if (g_playback_running || fd < 0) {      /* silence thread owns the device */
            usleep(100000);
            continue;
        }

        notification_try_enqueue();
        size_t avail = talk_avail();
        if (!g_talk_active) {
            if (avail < TALK_PREFILL) { usleep(20000); continue; }
            if (talk_start_stream(fd) < 0) {
                while (talk_pop(mono, AUDIO_PERIOD_SAMPLES) == AUDIO_PERIOD_SAMPLES)
                    ;                                   /* drop queued audio */
                usleep(500000);
                continue;
            }
            last_data_ms = ak_mono_ms();
        }

        long long now = ak_mono_ms();
        if (avail > 0) {
            last_data_ms = now;
        } else if (now - last_data_ms > TALK_IDLE_MS) {
            talk_set_state(0);
            continue;
        }

        talk_pop(mono, AUDIO_PERIOD_SAMPLES);      /* zero-filled if short */
        const void *buf = mono;
        size_t len = sizeof(mono);
        if (g_talk_cfg.channels == 2) {
            for (size_t i = 0; i < AUDIO_PERIOD_SAMPLES; i++)
                out[2 * i] = out[2 * i + 1] = mono[i];
            buf = out; len = sizeof(out);
        }
        ssize_t n = write(fd, buf, len);
        if (n < 0 && errno != EINTR) {
            printf("[talk] playback write failed: %s\n", strerror(errno));
            talk_set_state(0);
            usleep(500000);
        }
    }
    if (g_talk_active && !g_playback_running) talk_set_state(0);
    return NULL;
}

static void *audio_playback_loop(void *arg)
{
    (void)arg;

    int16_t silence[AUDIO_PERIOD_SAMPLES];
    memset(silence, 0, sizeof(silence));
    int16_t mono[AUDIO_PERIOD_SAMPLES];
    int16_t out[AUDIO_PERIOD_SAMPLES * 2];
    long long last_data_ms = 0;

    int consecutive_fails = 0;
    while (g_playback_running) {
        const void *buf = silence;
        size_t      len = sizeof(silence);

        size_t avail = talk_avail();
        if (!g_talk_active && avail >= TALK_PREFILL) {
            talk_set_state(1);
            last_data_ms = ak_mono_ms();
        }
        if (g_talk_active) {
            long long now = ak_mono_ms();
            if (avail > 0) {
                last_data_ms = now;
            } else if (now - last_data_ms > TALK_IDLE_MS) {
                talk_set_state(0);
            }
        }
        if (g_talk_active) {
            talk_pop(mono, AUDIO_PERIOD_SAMPLES);
            if (g_talk_cfg.channels == 2) {
                for (size_t i = 0; i < AUDIO_PERIOD_SAMPLES; i++)
                    out[2 * i] = out[2 * i + 1] = mono[i];
                buf = out; len = sizeof(out);
            } else {
                buf = mono; len = sizeof(mono);
            }
        }

        ssize_t n = write(g_audio_playback_fd, buf, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("[audio] playback write");
            if (++consecutive_fails >= AUDIO_MAX_CONSECUTIVE_FAILS) {
                fprintf(stderr,
                        "[audio] playback write failed %d times in a row — "
                        "stopping playback stream thread\n", consecutive_fails);
                printf("[audio] playback stream thread stopped (write: %s); "
                       "talkback will drive the device itself\n", strerror(errno));
                g_playback_running = 0;
                break;
            }
            usleep(200000);
            continue;
        }
        consecutive_fails = 0;
        if (n == (ssize_t)len)
            notification_try_enqueue();
    }
    if (g_talk_active) talk_set_state(0);
    return NULL;
}

/* Config sequence replayed byte-for-byte from a real, path-tagged anyka_ipc
 * capture session — superseding an earlier
 * sequence, which had the wrong SET_STATE/SET_PERIODS values and was
 * missing RESET_BUF entirely, due to a since-corrected fd mislabeling bug in
 * the original capture method). Several ioctl semantics are still
 * unconfirmed (see ak_ioctls.h comments) — this deliberately replays the
 * exact same calls/values in the exact same order rather than trying to
 * "clean up" a sequence we don't fully understand yet.
 *
 * Split from playback config: the real
 * capture shows playback's SET_MODE(0) succeeds while capture is ALREADY
 * ACTIVELY READING (interleaved reads visible in the log between playback's
 * config ioctls), not merely after capture's config ioctls returned success.
 * An earlier "configure capture fully, then playback" reorder crashed on
 * SET_MODE again — this function now only opens+configures the capture fd;
 * the caller (audio_start()) starts the capture read thread before calling
 * audio_init_playback(), so playback configures while capture is genuinely
 * mid-stream, matching the real timing as closely as this code can. */
static int audio_init_capture(void)
{
    g_audio_fd = open(DEV_PCM_CAPTURE, O_RDONLY);
    if (g_audio_fd < 0) {
        perror("audio_init: open " DEV_PCM_CAPTURE);
        return -1;
    }

    int32_t v;
    struct akpcm_pars pars;

    /* Real order (ground truth): SET_STATE(2) -> GET_PERIODS -> GET_PARS
     * -> RESET_BUF(-1) -> SET_MODE(0) -> SET_RATE(8000) -> SET_STATE(2) again
     * -> SET_PERIODS(2). Note SET_STATE's value here is 2, not 0/4 as an
     * earlier attempt incorrectly assumed — replay the exact value, its
     * meaning is still unconfirmed. */
    v = 2;
    AUDIO_IOC("SET_STATE(2)", ioctl(g_audio_fd, AKPCM_IOC_SET_STATE, &v));

    AUDIO_IOC_WARN("GET_PERIODS#1", ioctl(g_audio_fd, AKPCM_IOC_GET_PERIODS, &v));

    /* GET_PARS is misnamed — a Ghidra relocation-fix session
     * decompiled ak_pcm.ko's real capture_ioctl dispatch and found this exact
     * ioctl (req=0x401c50e0) does a copy_FROM_user of this 28-byte struct into the
     * kernel, validates rate!=0, period_size!=0 && period_size%64==0, and
     * period_count in [1,0x50], computes the hardware rate divisor, and ONLY ON
     * SUCCESS sets the ready bit at +0x304 that capture_read() requires (bit 0x2).
     * Every previous session called this with a zeroed struct (treating
     * it as a pure informational GET) — that fails validation every time
     * (rate=0), which is exactly the observed EINVAL, and is why the ready bit
     * was never set regardless of what SET_MODE/SET_RATE/SET_STATE/SET_PERIODS
     * did. Fill it with the real captured values instead. */
    memset(&pars, 0, sizeof(pars));
    pars.format       = 0;
    pars.rate         = AUDIO_SAMPLE_RATE;
    pars.channels     = AUDIO_CHANNELS;
    pars.bits         = AUDIO_BITS;
    pars.period_size  = AUDIO_PERIOD_BYTES;
    pars.period_count = 16;
    AUDIO_IOC("GET_PARS (commit params)", ioctl(g_audio_fd, AKPCM_IOC_GET_PARS, &pars));

    /* dir=NONE — value goes directly in the ioctl request, not via pointer.
     * Real capture calls this with arg=-1, not NULL/0 (see ak_ioctls.h) —
     * previously entirely missing from this sequence, a leading candidate
     * for (part of) the actual EPERM fix. */
    AUDIO_IOC("RESET_BUF(-1)", ioctl(g_audio_fd, AKPCM_IOC_RESET_BUF, (void *)(long)-1));

    /* dir=NONE — value goes directly in the ioctl request, not via pointer */
    AUDIO_IOC("SET_MODE(0)", ioctl(g_audio_fd, AKPCM_IOC_SET_MODE, 0));

    v = AUDIO_SAMPLE_RATE;
    AUDIO_IOC("SET_RATE(8000)", ioctl(g_audio_fd, AKPCM_IOC_SET_RATE, &v));

    v = 2;
    AUDIO_IOC("SET_STATE(2)#2", ioctl(g_audio_fd, AKPCM_IOC_SET_STATE, &v));

    v = 2;
    AUDIO_IOC("SET_PERIODS(2)", ioctl(g_audio_fd, AKPCM_IOC_SET_PERIODS, &v));

    printf("[ak_rtsp] audio: %s opened, capture configured (%dHz/%dch/%dbit, "
           "period=%d samples)\n",
           DEV_PCM_CAPTURE, AUDIO_SAMPLE_RATE, AUDIO_CHANNELS, AUDIO_BITS,
           AUDIO_PERIOD_SAMPLES);
    return 0;

fail:
    close(g_audio_fd);
    g_audio_fd = -1;
    return -1;
}

/* Opens+configures playback/loopback — called AFTER the capture read thread
 * is already running (see audio_start() and the comment above
 * audio_init_capture()). Best-effort: not fatal if these fail, capture is
 * already working by this point regardless. O_WRONLY for playback matches
 * real anyka_ipc's own open() flags — was O_RDWR in every earlier
 * session. */
static void audio_init_playback(void)
{
    g_audio_playback_fd = open(DEV_PCM_PLAYBACK, O_WRONLY);
    if (g_audio_playback_fd < 0)
        fprintf(stderr, "audio_init: open %s failed (non-fatal): %s\n",
                DEV_PCM_PLAYBACK, strerror(errno));
    else
        audio_configure_playback();
    g_audio_loopback_fd = open(DEV_PCM_LOOPBACK, O_RDWR);
    if (g_audio_loopback_fd < 0)
        fprintf(stderr, "audio_init: open %s failed (non-fatal): %s\n",
                DEV_PCM_LOOPBACK, strerror(errno));
    printf("[ak_rtsp] audio: playback_fd=%d (configured+started) loopback_fd=%d "
           "(held open, unconfigured)\n",
           g_audio_playback_fd, g_audio_loopback_fd);
}

static void audio_close_aux(void)
{
    if (g_audio_playback_fd >= 0) { close(g_audio_playback_fd); g_audio_playback_fd = -1; }
    if (g_audio_loopback_fd >= 0) { close(g_audio_loopback_fd); g_audio_loopback_fd = -1; }
}

static void audio_close(void)
{
    if (g_audio_fd >= 0) {
        close(g_audio_fd);
        g_audio_fd = -1;
    }
    audio_close_aux();
}

#define TALK_ECHO_TAIL_MS 320

static int half_duplex_active(void)
{
    talk_cfg_t cfg;
    audio_talk_get_cfg(&cfg);
    return !cfg.duplex && audio_talk_active();
}

static void *audio_capture_loop(void *arg)
{
    (void)arg;

    int consecutive_fails = 0;
    long long mute_until_ms = 0;

    while (g_audio_running) {
        int mute_before = half_duplex_active();
        struct audio_slot *slot = &g_ring[g_ring_write % AUDIO_RING_SLOTS];
        ssize_t n = read(g_audio_fd, slot->samples, sizeof(slot->samples));
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("[audio] read");
            if (++consecutive_fails >= AUDIO_MAX_CONSECUTIVE_FAILS) {
                fprintf(stderr,
                        "[audio] read failed %d times in a row — stopping capture "
                        "thread (not retrying further)\n",
                        consecutive_fails);
                g_audio_running = 0; /* so audio_get_frame() reports "not running" immediately */
                break;
            }
            usleep(200000); /* 200ms backoff, not 10ms — this is a slow retry, not a poll */
            continue;
        }
        consecutive_fails = 0;
        if (n == 0) {
            usleep(10000);
            continue;
        }
        if ((size_t)n > sizeof(slot->samples) || n % 2)
            continue;

        int mute_after = half_duplex_active();
        long long now = ak_mono_ms();

        if (mute_before || mute_after)
            mute_until_ms = now + TALK_ECHO_TAIL_MS;

        talk_cfg_t cfg;
        audio_talk_get_cfg(&cfg);

        if (!cfg.duplex &&
            (mute_before || mute_after || now < mute_until_ms))
            memset(slot->samples, 0, (size_t)n);

        slot->n_samples = (size_t)n / sizeof(int16_t);
        g_ring_write++;
    }
    return NULL;
}

/* Tracks whether pthread_create succeeded, independent of g_audio_running
 * (which the capture thread itself may clear on a fatal read() streak — see
 * audio_capture_loop). Needed so audio_stop() always joins a thread that was
 * actually started, even if it already exited on its own. */
static volatile int g_audio_thread_started = 0;

int audio_start(void)
{
    if (audio_init_capture() < 0) return -1;

    g_ring_write = 0;
    g_ring_read  = 0;
    g_audio_running = 1;

    if (pthread_create(&g_audio_tid, NULL, audio_capture_loop, NULL) != 0) {
        perror("[audio] pthread_create");
        g_audio_running = 0;
        audio_close();
        return -1;
    }
    g_audio_thread_started = 1;

    /* Deliberately started only now — see the comment above
     * audio_init_capture(): real anyka_ipc's playback SET_MODE succeeds
     * while capture is already mid-read, not merely after capture's config
     * ioctls returned success. */
    audio_init_playback();
    notification_load_all();

    if (g_audio_playback_fd >= 0) {
        g_playback_running = 1;
        if (pthread_create(&g_playback_tid, NULL, audio_playback_loop, NULL) != 0) {
            perror("[audio] playback pthread_create");
            g_playback_running = 0;
        } else {
            g_playback_thread_started = 1;
        }
    }

    if (g_audio_playback_fd >= 0) {
        g_talk_thread_running = 1;
        if (pthread_create(&g_talk_tid, NULL, talk_direct_loop, NULL) != 0) {
            perror("[talk] pthread_create");
            g_talk_thread_running = 0;
        }
    }

    return 0;
}

void audio_stop(void)
{
    if (g_talk_thread_running) {
        printf("[audio] Stopping talkback thread...\n");
        fflush(stdout);
        g_talk_thread_running = 0;
        pthread_join(g_talk_tid, NULL);
    }
    if (g_playback_thread_started) {
        printf("[audio] Stopping playback silence thread...\n");
        fflush(stdout);
        g_playback_running = 0;
        pthread_join(g_playback_tid, NULL);
        g_playback_thread_started = 0;
    }

    if (g_audio_thread_started) {
        printf("[audio] Stopping audio capture thread...\n");
        fflush(stdout);
        g_audio_running = 0;
        pthread_join(g_audio_tid, NULL);
        g_audio_thread_started = 0;
    }
    loopback_probe_stop();
    audio_close();
    printf("[audio] All audio threads stopped and devices closed\n");
    fflush(stdout);
}

int audio_get_frame(int16_t *buf, size_t max_samples, size_t *out_samples)
{
    if (!g_audio_running) return -1;
    if (g_ring_read >= g_ring_write) return 0;

    /* Producer lapped us — drop the oldest slots we can no longer trust. */
    if (g_ring_write - g_ring_read > AUDIO_RING_SLOTS)
        g_ring_read = g_ring_write - AUDIO_RING_SLOTS;

    struct audio_slot *slot = &g_ring[g_ring_read % AUDIO_RING_SLOTS];
    size_t n = slot->n_samples;
    if (n > max_samples) n = max_samples;
    memcpy(buf, slot->samples, n * sizeof(int16_t));
    /* Half-duplex: while the speaker is talking the mic would mostly pick up
     * the speaker itself (echo / feedback towards the viewer) — send silence. */
    if (half_duplex_active())
        memset(buf, 0, n * sizeof(int16_t));
    *out_samples = n;
    g_ring_read++;
    return 1;
}
