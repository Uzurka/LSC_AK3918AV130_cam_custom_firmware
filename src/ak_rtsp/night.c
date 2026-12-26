#include <stdio.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

#include "ak_ioctls.h"
#include "isp.h"
#include "ircut.h"
#include "ae.h"
#include "night.h"
#include "ak_time.h"

/* -------------------------------------------------------------------------
 * Auto day/night mode.
 *
 * Ghidra reverse-engineering of stock anyka_ipc (night_mode_check @
 * 0x0012583c, day_mode_check @ 0x00124aa0, driven by ht_night_mode_auto_th
 * @ 0x000d5abc) found it computes a synthetic "EV" from AE state
 * (ak_vpss_get_ev(): roughly gain_r/g/b * exposure_time) and compares
 * against config-driven thresholds from _ht_hw_settings.ini [night_mode]:
 *   ps_soft_day_to_night_lum   = 6,300,000  (day->night trigger)
 *   ps_soft_night_to_day_lum   = 2,000,000  (night->day trigger)
 *   ps_soft_day/night_check_frame_num = 10  (consecutive confirming samples)
 *   ps_soft_auto_lock_time_ms  = 60,000     (anti-flap lock after a switch)
 *
 * We don't reproduce ak_vpss_get_ev()'s exact formula/units, so reusing
 * anyka_ipc's literal threshold numbers would be meaningless here. Instead
 * this uses hw_exp directly as the EV proxy (gain stayed 1.0x in every
 * ak_rtsp AE capture so far, so hw_exp is already the dominant brightness
 * driver) — thresholds below are picked relative to each frame-rate
 * config's VTS ceiling (2284 day / 3426 night) and NEED HARDWARE
 * CALIBRATION, unlike the AE dead-band tuning which had ground truth to
 * reverse from. The debounce/hysteresis/lock-timer *structure* mirrors
 * stock; the numbers are a starting point, not a confirmed match.
 *
 * Fresh isp_hook capture confirmed the coordinated switch stock performs:
 * IR-cut solenoid + WB table +
 * AK_ISP_set_frame_rate({15,2284,8,15} day <-> {10,3426,8,10} night) all
 * change together.
 * ------------------------------------------------------------------------- */

/* Frame rate / VTS are no longer hardcoded here: each subfile of
 * sensor_isp.conf carries its own 24-byte FRAME_RATE struct in its AE block,
 * which isp_pipeline_init()/isp_pipeline_init_night() send, exactly like
 * stock's isp_set_attr(). The old {15,2284}/{10,3426} constants came from a
 * .2 unit; a 3215672.1 conf has e.g. 20 fps / 2284 lines in its night subfile. */

/* hw_exp proxy thresholds — NEEDS CALIBRATION (see header comment above). */
#define NIGHT_TRIGGER_HW_EXP   1800  /* day, hw_exp above this -> switch to night (approaching day VTS ceiling) */
#define DAY_TRIGGER_HW_EXP      800  /* night, hw_exp below this -> switch to day */
/* Experimental threshold measured on a night-profile test camera. Only
 * used while the logical AUTO state is day but IR is manually forced on. */
#define FORCED_NIGHT_HW_EXP    1000

#define CONFIRM_SAMPLES    10        /* matches stock's ps_soft_day/night_check_frame_num */
#define LOCK_MS         5000         /* anti-flap lock after a switch (5 s) */
#define POLL_US        100000        /* 100ms, matches stock's ht_night_mode_auto_th cadence */

static volatile int g_night_running;
static pthread_t    g_night_tid;

/* The monitor may now write the override as well as read it. Protect
 * tuning/state and use a revision to reject a transition calculated before
 * a newer control command. Never hold this mutex across ISP/AE calls. */
static pthread_mutex_t g_night_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long g_tuning_revision;
static night_tuning_t g_tuning = {
    .trigger_hw_exp   = NIGHT_TRIGGER_HW_EXP,
    .day_hw_exp       = DAY_TRIGGER_HW_EXP,
    .forced_night_hw_exp = FORCED_NIGHT_HW_EXP,
    .confirm_samples = CONFIRM_SAMPLES,
    .lock_ms         = LOCK_MS,
    .override        = NIGHT_MODE_AUTO,
    .release_on_light = 0,          /* opt-in, preserve v1.0 sticky behaviour */
};
static int g_is_night = 0;          /* actual state, boot = day */
static int g_auto_night = 0;        /* logical AUTO state */

/* Only the optional release policy and its night-profile threshold are
 * persistent. Manual mode and legacy tuning remain runtime-only.
 * Load exactly once, before any TCP tuning command or monitor tick.
 * No shell sourcing and no writes to the CONFIG partition. */
#ifndef NIGHT_CONFIG_PATH
#define NIGHT_CONFIG_PATH "/etc/config/night.conf"
#endif

static pthread_once_t g_night_config_once = PTHREAD_ONCE_INIT;

static char *trim_config(char *s)
{
    while (isspace((unsigned char)*s)) ++s;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) --end;
    *end = '\0';
    return s;
}

static void load_night_config(void)
{
    FILE *f = fopen(NIGHT_CONFIG_PATH, "r");
    if (!f) {
        if (errno != ENOENT)
            fprintf(stderr, "[night] cannot read %s: %s\n",
                    NIGHT_CONFIG_PATH, strerror(errno));
        return; /* defaults, as in v1.0 */
    }

    char line[160];
    int release = 0;
    uint32_t forced_threshold = FORCED_NIGHT_HW_EXP;
    unsigned int line_no = 0;
    while (fgets(line, sizeof(line), f)) {
        ++line_no;
        if (!strchr(line, '\n') && !feof(f)) {
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {}
            fprintf(stderr, "[night] config line %u too long, ignored\n", line_no);
            continue;
        }
        char *comment = strchr(line, '#');
        if (comment) *comment = '\0';
        char *key = trim_config(line);
        if (!*key) continue;

        char *eq = strchr(key, '=');
        if (eq) {
            *eq++ = '\0';
            key = trim_config(key);
            char *value = trim_config(eq);
            if (!strcmp(key, "night.release_on_light")) {
                if (!strcmp(value, "0") || !strcmp(value, "1")) {
                    release = value[0] == '1';
                    continue;
                }
            } else if (!strcmp(key, "night.forced_night_hw_exp")) {
                char *end;
                errno = 0;
                unsigned long long parsed = strtoull(value, &end, 10);
                if (value[0] >= '0' && value[0] <= '9' && !*end &&
                    errno != ERANGE && parsed > 0 && parsed <= UINT32_MAX) {
                    forced_threshold = (uint32_t)parsed;
                    continue;
                }
            }
        }
        fprintf(stderr, "[night] invalid/unsupported config line %u, ignored\n", line_no);
    }

    if (ferror(f)) {
        fprintf(stderr, "[night] config read failed; keeping defaults\n");
        fclose(f);
        return;
    }
    fclose(f);

    pthread_mutex_lock(&g_night_lock);
    g_tuning.release_on_light = release;
    g_tuning.forced_night_hw_exp = forced_threshold;
    ++g_tuning_revision;
    pthread_mutex_unlock(&g_night_lock);
    printf("[night] config loaded: release_on_light=%d, forced_night_hw_exp=%u\n",
           release, forced_threshold);
}

static void ensure_night_config(void)
{
    pthread_once(&g_night_config_once, load_night_config);
}

void night_get_tuning(night_tuning_t *out)
{
    ensure_night_config();
    pthread_mutex_lock(&g_night_lock);
    *out = g_tuning;
    pthread_mutex_unlock(&g_night_lock);
}

void night_get_status(night_tuning_t *out, int *actual, int *logical)
{
    ensure_night_config();
    pthread_mutex_lock(&g_night_lock);
    *out = g_tuning;
    *actual = g_is_night;
    *logical = g_auto_night;
    pthread_mutex_unlock(&g_night_lock);
}

void night_set_tuning(const night_tuning_t *in)
{
    ensure_night_config();
    pthread_mutex_lock(&g_night_lock);
    g_tuning = *in;
    ++g_tuning_revision;
    pthread_mutex_unlock(&g_night_lock);
}

void night_set_parameters(const night_tuning_t *in)
{
    ensure_night_config();
    pthread_mutex_lock(&g_night_lock);
    night_override_t mode = g_tuning.override;
    g_tuning = *in;
    g_tuning.override = mode;
    ++g_tuning_revision;
    pthread_mutex_unlock(&g_night_lock);
}

void night_set_override(night_override_t mode)
{
    ensure_night_config();
    pthread_mutex_lock(&g_night_lock);
    g_tuning.override = mode;
    ++g_tuning_revision;
    pthread_mutex_unlock(&g_night_lock);
}

int night_is_night(void)
{
    pthread_mutex_lock(&g_night_lock);
    int state = g_is_night;
    pthread_mutex_unlock(&g_night_lock);
    return state;
}

int night_auto_is_night(void)
{
    pthread_mutex_lock(&g_night_lock);
    int state = g_auto_night;
    pthread_mutex_unlock(&g_night_lock);
    return state;
}

static void publish_actual(int state)
{
    pthread_mutex_lock(&g_night_lock);
    g_is_night = state;
    pthread_mutex_unlock(&g_night_lock);
}

static long long now_ms(void)
{
    return ak_mono_ms();   /* libc clock_gettime is unreliable here, see ak_time.h */
}

static void switch_to_night(void)
{
    printf("[night] switching to NIGHT mode\n");
    ircut_switch(1);
    /* Full night ISP calibration (2026-07-05) — replaces the old
     * isp_set_wb_manual(256,256,256)-only approach. That was a reasonable
     * guess before this was found, but it actively fights the real night
     * subfile's own WB config now: isp_pipeline_init_night() reloads all 24
     * modules (WDR/NR/gamma/CCM/sharpness/WB/etc — a real, separate
     * calibration found concatenated in sensor_isp.conf, not just a WB
     * tweak), so a manual WB override afterward would silently undo part of
     * it. See isp.c's isp_pipeline_init_night() for the full discovery
     * trail. If this subfile isn't present on some other unit/firmware,
     * isp_pipeline_init_night() logs and returns -1 without sending
     * anything — falls back to whatever calibration was already active
     * rather than risk sending garbage. */
    if (isp_pipeline_init_night() != 0) {
        fprintf(stderr, "[night] falling back: night ISP calibration unavailable, "
                        "day calibration + IR-cut switch only\n");
    } else {
        isp_apply_conf_sensor_fps();   /* like stock init_fps_info() */
        isp_reset_picture_baselines();
    }
    /* The pipeline reload just re-sent module 0x14 (AE), which includes its
     * own EXPOSURE sub-block — the exact same "reset the dead-band/exp_max
     * fields back to sensor_isp.conf's raw defaults" risk the old set_frame_rate()'s
     * own comment already documents for SET_FRAME_RATE, now happening AFTER
     * that reapplication instead of before it. Re-apply once more so
     * whatever AE tuning is currently configured survives the full reload,
     * not just the frame-rate call. */
    {
        ae_tuning_t t;
        ae_get_tuning(&t);
        ae_set_tuning(&t);
    }
}

static void switch_to_day(void)
{
    printf("[night] switching to DAY mode\n");
    ircut_switch(0);
    /* Restore the day ISP calibration (see switch_to_night()'s comment) —
     * replaces the old isp_set_wb_manual(460,256,504)-only restore. */
    if (isp_pipeline_init() != 0) {
        fprintf(stderr, "[night] day ISP calibration reload failed\n");
    } else {
        isp_apply_conf_sensor_fps();   /* like stock init_fps_info() */
        isp_reset_picture_baselines();
    }
    /* See switch_to_night()'s matching comment — the reload can reset AE
     * dead-band/exp_max fields, re-apply current tuning to be safe. */
    {
        ae_tuning_t t;
        ae_get_tuning(&t);
        ae_set_tuning(&t);
    }
}

static void *night_loop(void *arg)
{
    (void)arg;
    int actual = night_is_night();
    int logical = actual;
    int confirm = 0;
    long long lock_until = 0;
    unsigned long seen_revision = 0;
    night_override_t previous_mode = NIGHT_MODE_AUTO;

    printf("[night] auto day/night monitor started (poll=%dms)\n", POLL_US / 1000);

    while (g_night_running) {
        usleep(POLL_US);

        night_tuning_t t;
        unsigned long revision;
        pthread_mutex_lock(&g_night_lock);
        t = g_tuning;
        revision = g_tuning_revision;
        if (revision != seen_revision) {
            confirm = 0;
            seen_revision = revision;
        }
        /* Explicit return to AUTO starts from the actual ISP state, as
         * in v1.0. Internal release updates previous_mode itself below. */
        if (t.override == NIGHT_MODE_AUTO && previous_mode != NIGHT_MODE_AUTO) {
            logical = actual;
            g_auto_night = logical;
            confirm = 0;
        }
        pthread_mutex_unlock(&g_night_lock);
        previous_mode = t.override;

        /* Manual override always takes priority. Leave the logical AUTO
         * state alone. Ignore samples during/after a manual ISP reload. */
        if (t.override != NIGHT_MODE_AUTO) {
            int target = t.override == NIGHT_MODE_FORCE_NIGHT;
            if (actual != target) {
                if (target) switch_to_night(); else switch_to_day();
                actual = target;
                publish_actual(actual);
                confirm = 0;
                lock_until = now_ms() + t.lock_ms;
                continue;
            }
            if (!t.release_on_light) {
                confirm = 0;
                continue;
            }
        }

        if (now_ms() < lock_until) continue;

        int lum;
        uint32_t hw_exp, hw_sgain, hw_isp;
        if (ae_get_last_stats(&lum, &hw_exp, &hw_sgain, &hw_isp) != 0) {
            confirm = 0;
            continue;
        }

        /* In temporary manual mode, track the direction from the last
         * logical AUTO state, not from the manually applied IR state.
         * hw_exp still depends on the active ISP/IR illumination: real
         * hardware calibration may be needed for this optional mode. */
        uint32_t dark_threshold = t.trigger_hw_exp;
        if (!logical && actual &&
            t.override == NIGHT_MODE_FORCE_NIGHT && t.release_on_light) {
            /* The active night profile and IR illumination change the
             * exposure proxy. Leave the normal AUTO threshold unchanged. */
            dark_threshold = t.forced_night_hw_exp;
        }
        int trigger = logical ? (hw_exp < t.day_hw_exp)
                              : (hw_exp > dark_threshold);
        if (!trigger) {
            confirm = 0;
            continue;
        }
        if (++confirm < t.confirm_samples) continue;
        confirm = 0;

        int released = 0;
        pthread_mutex_lock(&g_night_lock);
        if (revision != g_tuning_revision) {
            pthread_mutex_unlock(&g_night_lock);
            continue;  /* a newer command wins */
        }
        logical = !logical;
        g_auto_night = logical;
        if (g_tuning.override != NIGHT_MODE_AUTO && g_tuning.release_on_light) {
            g_tuning.override = NIGHT_MODE_AUTO;
            ++g_tuning_revision;
            seen_revision = g_tuning_revision;
            previous_mode = NIGHT_MODE_AUTO;
            released = 1;
        }
        pthread_mutex_unlock(&g_night_lock);

        if (released)
            printf("[night] confirmed AUTO transition (%s, hw_exp=%u): manual override released\n",
                   logical ? "night" : "day", hw_exp);

        /* The new AUTO state can already match the forced hardware state.
         * In that case do not reload the ISP unnecessarily. */
        if (logical != actual) {
            if (logical) switch_to_night(); else switch_to_day();
            actual = logical;
            publish_actual(actual);
        }
        lock_until = now_ms() + t.lock_ms;
    }

    printf("[night] auto day/night monitor stopped\n");
    return NULL;
}

int night_start(void)
{
    ensure_night_config();
    g_night_running = 1;
    if (pthread_create(&g_night_tid, NULL, night_loop, NULL) != 0) {
        perror("[night] pthread_create");
        g_night_running = 0;
        return -1;
    }
    return 0;
}

void night_stop(void)
{
    g_night_running = 0;
    pthread_join(g_night_tid, NULL);
}
