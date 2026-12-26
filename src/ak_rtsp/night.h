#pragma once
#include <stdint.h>

/* Auto day/night mode monitor.
 *
 * Watches ae.c's AE state (via ae_get_last_stats()) and, on a sustained
 * brightness change, coordinates: IR-cut filter position, IR LED, sensor
 * frame-rate/VTS, and WB gains — mirroring stock anyka_ipc's night_mode_check
 * / day_mode_check (Ghidra-reversed from stock; this reimplementation uses
 * a different EV proxy/thresholds than stock).
 *
 * Call night_start() after ae_start() (needs AE samples to already be
 * flowing). night_stop() on shutdown. */

int  night_start(void);
void night_stop(void);

/* Live-tunable thresholds + manual override, for control.c's TCP tuning
 * server. override=AUTO runs the normal threshold logic; FORCE_DAY/
 * FORCE_NIGHT pin the mode unless release_on_light is enabled. In that
 * case the next confirmed transition of the logical AUTO state releases
 * the override. The GPIO/ISP state is independent of that logical state. */
typedef enum {
    NIGHT_MODE_AUTO        = 0,
    NIGHT_MODE_FORCE_DAY   = 1,
    NIGHT_MODE_FORCE_NIGHT = 2,
} night_override_t;

typedef struct {
    uint32_t         trigger_hw_exp;   /* day->night hw_exp threshold */
    uint32_t         day_hw_exp;       /* night->day hw_exp threshold */
    uint32_t         forced_night_hw_exp; /* day->night AUTO transition while IR is forced on */
    int              confirm_samples;  /* consecutive samples before switching */
    int              lock_ms;          /* anti-flap lock duration after a switch */
    night_override_t override;
    int              release_on_light; /* 0 = sticky manual, 1 = release on transition */
} night_tuning_t;

void night_get_tuning(night_tuning_t *out);
/* Consistent snapshot for HTTP: tuning and both states under one lock. */
void night_get_status(night_tuning_t *out, int *actual, int *logical);
void night_set_tuning(const night_tuning_t *in);
/* Parameter changes must not restore a stale override snapshot after
 * an automatic release. Use the dedicated setter for mode commands. */
void night_set_parameters(const night_tuning_t *in);
void night_set_override(night_override_t mode);

/* Current actual day/night state (1=night, 0=day) — distinct from
 * night_tuning_t.override, which is the requested mode, not the applied one. */
int night_is_night(void);

/* Last logical AUTO state; while forced it may differ from actual state.
 * With sticky override it is not updated until AUTO resumes. */
int night_auto_is_night(void);
