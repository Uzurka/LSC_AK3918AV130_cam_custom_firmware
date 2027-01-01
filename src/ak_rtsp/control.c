#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include "ae.h"
#include "night.h"
#include "isp.h"
#include "control.h"
#include "http.h"
#include "audio.h"
#include "venc.h"

#define CONTROL_PORT 8091

static volatile int    g_control_running;
static pthread_t       g_control_tid;
static pthread_t       g_log_tid;
static int             g_server_fd = -1;

/* Single-client model — this is a debug/tuning tool, not a multi-user
 * service. A new connection replaces any existing one. */
static pthread_mutex_t g_client_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_client_fd = -1;

static int             g_orig_stdout = -1; /* real stdout fd (serial console) */
static int             g_log_pipe_r  = -1;

/* isp.saturation/contrast/brightness/sharpness — the isp_set_*() functions
 * (isp.c) are one-way (GET-modify-SET against the hardware, no getter for
 * "what did we last ask for"), so the logical -50..50 value the user set is
 * tracked here, same ownership pattern as ae_tuning_t/night_tuning_t but
 * without a matching isp_tuning_t struct. 0 = neutral/unchanged from stock
 * default (matches isp_set_* treating the value as a delta off the
 * hardware/cached baseline captured at first call). */
static int g_isp_saturation = 0;
static int g_isp_contrast   = 0;
static int g_isp_brightness = 0;
static int g_isp_sharpness  = 0;

/* -------------------------------------------------------------------------
 * stdout tee — captures every printf in the whole binary (not just ae.c/
 * night.c) without touching a single existing call site. control_start()
 * redirects STDOUT_FILENO into a pipe; this thread reads it, writes the
 * exact same bytes back to the real stdout (serial console unaffected),
 * and additionally forwards complete lines to the connected control client
 * prefixed "LOG ".
 * ------------------------------------------------------------------------- */
static void *log_pump(void *arg)
{
    (void)arg;
    char   raw[512];
    char   line[1024];
    size_t line_len = 0;

    for (;;) {
        ssize_t n = read(g_log_pipe_r, raw, sizeof(raw));
        if (n <= 0) break;  /* pipe write end closed = process exiting */

        write(g_orig_stdout, raw, n);  /* unchanged passthrough to serial console */

        for (ssize_t i = 0; i < n; i++) {
            char c = raw[i];
            if (c == '\n') {
                line[line_len] = '\0';
                pthread_mutex_lock(&g_client_lock);
                if (g_client_fd >= 0)
                    dprintf(g_client_fd, "LOG %s\n", line);
                pthread_mutex_unlock(&g_client_lock);
                line_len = 0;
            } else if (line_len < sizeof(line) - 1) {
                line[line_len++] = c;
            }
        }
    }
    return NULL;
}

/* -------------------------------------------------------------------------
 * Command protocol
 * ------------------------------------------------------------------------- */
/* Locked against g_client_lock — log_pump() also writes to this fd from a
 * different thread (async LOG lines); without a shared lock the two could
 * interleave mid-line on the socket. */
static void reply(int fd, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    size_t len = strlen(buf);
    if (len < sizeof(buf) - 1) { buf[len] = '\n'; len++; }
    pthread_mutex_lock(&g_client_lock);
    write(fd, buf, len);
    pthread_mutex_unlock(&g_client_lock);
}

static const char *night_mode_name(night_override_t m)
{
    switch (m) {
    case NIGHT_MODE_FORCE_DAY:   return "day";
    case NIGHT_MODE_FORCE_NIGHT: return "night";
    default:                     return "auto";
    }
}

static int night_mode_parse(const char *s, night_override_t *out)
{
    if (!strcmp(s, "auto"))  { *out = NIGHT_MODE_AUTO;        return 0; }
    if (!strcmp(s, "day"))   { *out = NIGHT_MODE_FORCE_DAY;   return 0; }
    if (!strcmp(s, "night")) { *out = NIGHT_MODE_FORCE_NIGHT; return 0; }
    return -1;
}

static void reply_night_hw_exp(int fd)
{
    int lum;
    uint32_t hw_exp, hw_sgain, hw_isp;
    if (ae_get_last_stats(&lum, &hw_exp, &hw_sgain, &hw_isp) == 0)
        reply(fd, "night.hw_exp=%u", hw_exp);
    else
        reply(fd, "night.hw_exp=unavailable");
}

static void do_list(int fd)
{
    ae_tuning_t    a; ae_get_tuning(&a);
    night_tuning_t n; night_get_tuning(&n);

    reply(fd, "ae.stable_range=%d",       a.stable_range);
    reply(fd, "ae.hold_range=%d",         a.hold_range);
    reply(fd, "ae.speed=%d",              a.speed);
    reply(fd, "ae.exp_max=%d",            a.exp_max);
    reply(fd, "ae.enabled=%d",            a.enabled);
    reply(fd, "night.mode=%s",            night_mode_name(n.override));
    reply(fd, "night.state=%s",           night_is_night() ? "night" : "day");
    reply(fd, "night.auto_state=%s",      night_auto_is_night() ? "night" : "day");
    reply(fd, "night.release_on_light=%d", n.release_on_light);
    reply_night_hw_exp(fd);
    reply(fd, "night.trigger_hw_exp=%u",  n.trigger_hw_exp);
    reply(fd, "night.forced_night_hw_exp=%u", n.forced_night_hw_exp);
    reply(fd, "night.day_hw_exp=%u",      n.day_hw_exp);
    reply(fd, "night.confirm_samples=%d", n.confirm_samples);
    reply(fd, "night.lock_ms=%d",         n.lock_ms);
    reply(fd, "isp.saturation=%d",        g_isp_saturation);
    reply(fd, "isp.contrast=%d",          g_isp_contrast);
    reply(fd, "isp.brightness=%d",        g_isp_brightness);
    reply(fd, "isp.sharpness=%d",         g_isp_sharpness);
    {
        talk_cfg_t tc; audio_talk_get_cfg(&tc);
        reply(fd, "talk.gain=%d",          tc.gain);
        reply(fd, "talk.channels=%d",      tc.channels);
        reply(fd, "talk.src=%d",           tc.src);
        reply(fd, "talk.period=%d",        tc.period_bytes);
        reply(fd, "talk.duplex=%d",        tc.duplex);
        reply(fd, "audio.mic_gain=%d",     audio_get_mic_gain());
        reply(fd, "talk.active=%d (read-only)", audio_talk_active());
    }
    /* VENC QP is stock-matched ground truth but
     * not live-settable yet — no confirmed ioctl to update rc params on an
     * already-created encoder channel without a DEACTIVATE/CREATE_ENC
     * cycle. Reported for visibility only. */
    reply(fd, "venc.minqp=28 (read-only)");
    reply(fd, "venc.maxqp=%u (requested VBR+, read-only)", venc_get_maxqp());
    reply(fd, "venc.max_kbps=%u (requested, read-only)", venc_get_max_kbps());
    reply(fd, ".");
}

static void do_get(int fd, const char *param)
{
    if (!strcmp(param, "isp.quality")) {
        char report[4096];
        if (isp_quality_report(report, sizeof(report)) != 0) {
            reply(fd, "ERR isp.quality: %s", strerror(errno));
            return;
        }
        char *save = NULL;
        for (char *line = strtok_r(report, "\n", &save); line;
             line = strtok_r(NULL, "\n", &save))
            reply(fd, "%s", line);
        reply(fd, ".");
        return;
    }

    if (!strcmp(param, "ae.effective")) {
        char report[256];
        if (isp_ae_report(report, sizeof(report)) != 0)
            reply(fd, "ERR ae.effective: %s", strerror(errno));
        else
            reply(fd, "%s", report);
        return;
    }

    ae_tuning_t    a; ae_get_tuning(&a);
    night_tuning_t n; night_get_tuning(&n);

    if      (!strcmp(param, "ae.stable_range"))       reply(fd, "ae.stable_range=%d", a.stable_range);
    else if (!strcmp(param, "ae.hold_range"))         reply(fd, "ae.hold_range=%d", a.hold_range);
    else if (!strcmp(param, "ae.speed"))              reply(fd, "ae.speed=%d", a.speed);
    else if (!strcmp(param, "ae.exp_max"))            reply(fd, "ae.exp_max=%d", a.exp_max);
    else if (!strcmp(param, "ae.enabled"))            reply(fd, "ae.enabled=%d", a.enabled);
    else if (!strcmp(param, "night.mode"))            reply(fd, "night.mode=%s", night_mode_name(n.override));
    else if (!strcmp(param, "night.state"))           reply(fd, "night.state=%s", night_is_night() ? "night" : "day");
    else if (!strcmp(param, "night.auto_state"))      reply(fd, "night.auto_state=%s", night_auto_is_night() ? "night" : "day");
    else if (!strcmp(param, "night.release_on_light")) reply(fd, "night.release_on_light=%d", n.release_on_light);
    else if (!strcmp(param, "night.hw_exp"))          reply_night_hw_exp(fd);
    else if (!strcmp(param, "night.trigger_hw_exp"))  reply(fd, "night.trigger_hw_exp=%u", n.trigger_hw_exp);
    else if (!strcmp(param, "night.forced_night_hw_exp")) reply(fd, "night.forced_night_hw_exp=%u", n.forced_night_hw_exp);
    else if (!strcmp(param, "night.day_hw_exp"))      reply(fd, "night.day_hw_exp=%u", n.day_hw_exp);
    else if (!strcmp(param, "night.confirm_samples")) reply(fd, "night.confirm_samples=%d", n.confirm_samples);
    else if (!strcmp(param, "night.lock_ms"))         reply(fd, "night.lock_ms=%d", n.lock_ms);
    else if (!strcmp(param, "isp.saturation"))        reply(fd, "isp.saturation=%d", g_isp_saturation);
    else if (!strcmp(param, "isp.contrast"))          reply(fd, "isp.contrast=%d", g_isp_contrast);
    else if (!strcmp(param, "isp.brightness"))        reply(fd, "isp.brightness=%d", g_isp_brightness);
    else if (!strcmp(param, "isp.sharpness"))         reply(fd, "isp.sharpness=%d", g_isp_sharpness);
    else if (!strncmp(param, "talk.", 5)) {
        talk_cfg_t tc; audio_talk_get_cfg(&tc);
        if      (!strcmp(param, "talk.gain"))     reply(fd, "talk.gain=%d", tc.gain);
        else if (!strcmp(param, "talk.channels")) reply(fd, "talk.channels=%d", tc.channels);
        else if (!strcmp(param, "talk.src"))      reply(fd, "talk.src=%d", tc.src);
        else if (!strcmp(param, "talk.period"))   reply(fd, "talk.period=%d", tc.period_bytes);
        else if (!strcmp(param, "talk.duplex"))   reply(fd, "talk.duplex=%d", tc.duplex);
        else if (!strcmp(param, "talk.active"))   reply(fd, "talk.active=%d", audio_talk_active());
        else reply(fd, "ERR unknown param %s", param);
    }
    else if (!strcmp(param, "audio.mic_gain"))        reply(fd, "audio.mic_gain=%d", audio_get_mic_gain());
    else if (!strcmp(param, "venc.minqp"))            reply(fd, "venc.minqp=28 (read-only)");
    else if (!strcmp(param, "venc.maxqp"))            reply(fd, "venc.maxqp=%u (requested VBR+, read-only)", venc_get_maxqp());
    else if (!strcmp(param, "venc.max_kbps"))         reply(fd, "venc.max_kbps=%u (requested, read-only)", venc_get_max_kbps());
    else                                              reply(fd, "ERR unknown param %s", param);
}

static void do_set(int fd, const char *param, const char *value)
{
    night_tuning_t n; night_get_tuning(&n);

    if (!strcmp(param, "isp.awb")) {
        int automatic;
        if (!strcmp(value, "auto")) automatic = 1;
        else if (!strcmp(value, "manual")) automatic = 0;
        else { reply(fd, "ERR isp.awb must be auto or manual"); return; }
        if (isp_set_awb_experimental(automatic) != 0) {
            reply(fd, "ERR isp.awb (day profile required): %s", strerror(errno));
            return;
        }
        reply(fd, "OK isp.awb=%s (until day/night reload or restart)", value);
        return;
    }
    if (!strcmp(param, "isp.ae_meter")) {
        enum isp_meter_mode requested;
        if (!strcmp(value, "stock")) requested = ISP_METER_STOCK;
        else if (!strcmp(value, "center")) requested = ISP_METER_CENTER;
        else if (!strcmp(value, "wide")) requested = ISP_METER_WIDE;
        else { reply(fd, "ERR isp.ae_meter must be stock, center or wide"); return; }
        if (isp_set_meter_experimental(requested) != 0) {
            reply(fd, "ERR isp.ae_meter (verified day grid required): %s", strerror(errno));
            return;
        }
        reply(fd, "OK isp.ae_meter=%s (temporary; until exposure/profile reload or restart)", value);
        return;
    }
    if (!strcmp(param, "isp.wdr") || !strcmp(param, "isp.lce") ||
        !strcmp(param, "isp.y_gamma")) {
        enum isp_tone_module module =
            !strcmp(param, "isp.wdr") ? ISP_TONE_WDR :
            !strcmp(param, "isp.lce") ? ISP_TONE_LCE : ISP_TONE_Y_GAMMA;
        enum isp_tone_override requested;
        if (!strcmp(value, "stock")) requested = ISP_TONE_STOCK;
        else if (!strcmp(value, "on")) requested = ISP_TONE_ON;
        else if (!strcmp(value, "off")) requested = ISP_TONE_OFF;
        else { reply(fd, "ERR %s must be stock, on or off", param); return; }
        if (isp_set_tone_experimental(module, requested) != 0) {
            reply(fd, "ERR %s (verified day profile required): %s", param, strerror(errno));
            return;
        }
        reply(fd, "OK %s=%s (%s; until profile reload or restart)", param, value,
              requested != ISP_TONE_ON ? "temporary" :
              module == ISP_TONE_WDR ? "calibrated groups" :
              module == ISP_TONE_LCE ? "day groups 0-4" : "calibrated curve");
        return;
    }
    if (!strcmp(param, "isp.quality")) {
        reply(fd, "ERR isp.quality is read-only");
        return;
    }

    if (!strcmp(param, "ae.stable_range") || !strcmp(param, "ae.hold_range") ||
        !strcmp(param, "ae.speed") || !strcmp(param, "ae.exp_max")) {
        char *end;
        errno = 0;
        unsigned long v = strtoul(value, &end, 10);
        if (value[0] < '0' || value[0] > '9' || *end ||
            errno == ERANGE || v > 32767) {
            reply(fd, "ERR %s must be an unsigned integer or 0 for stock", param);
            return;
        }
        enum isp_ae_field field = !strcmp(param, "ae.exp_max") ? ISP_AE_EXP_MAX :
            !strcmp(param, "ae.stable_range") ? ISP_AE_STABLE_RANGE :
            !strcmp(param, "ae.hold_range") ? ISP_AE_HOLD_RANGE : ISP_AE_SPEED;
        if (isp_ae_set_override(field, (uint32_t)v) != 0) {
            reply(fd, "ERR %s (verified day, stock meter, bounded value): %s",
                  param, strerror(errno));
            return;
        }
        reply(fd, "OK %s=%lu (verified cache; until profile reload or restart)", param, v);
    } else if (!strcmp(param, "ae.enabled")) {
        if (strcmp(value, "0") && strcmp(value, "1")) {
            reply(fd, "ERR ae.enabled must be 0 or 1");
            return;
        }
        ae_set_enabled(value[0] == '1');
        reply(fd, "OK ae.enabled=%d", value[0] == '1');
    } else if (!strcmp(param, "ae.effective")) {
        reply(fd, "ERR ae.effective is read-only");
    } else if (!strcmp(param, "night.mode")) {
        night_override_t m;
        if (night_mode_parse(value, &m) != 0) {
            reply(fd, "ERR invalid night.mode value %s (want auto|day|night)", value);
            return;
        }
        night_set_override(m);
        reply(fd, "OK night.mode=%s", night_mode_name(m));
    } else if (!strcmp(param, "night.release_on_light")) {
        if (strcmp(value, "0") && strcmp(value, "1")) {
            reply(fd, "ERR night.release_on_light must be 0 or 1");
            return;
        }
        n.release_on_light = value[0] == '1';
        night_set_parameters(&n);
        reply(fd, "OK night.release_on_light=%d", n.release_on_light);
    } else if (!strcmp(param, "night.auto_state") || !strcmp(param, "night.hw_exp")) {
        reply(fd, "ERR %s is read-only", param);
    } else if (!strcmp(param, "night.forced_night_hw_exp")) {
        char *end;
        errno = 0;
        unsigned long long v = strtoull(value, &end, 10);
        if (value[0] < '0' || value[0] > '9' || *end ||
            errno == ERANGE || v == 0 || v > UINT32_MAX) {
            reply(fd, "ERR night.forced_night_hw_exp must be a positive uint32");
            return;
        }
        n.forced_night_hw_exp = (uint32_t)v;
        night_set_parameters(&n);
        reply(fd, "OK night.forced_night_hw_exp=%u", n.forced_night_hw_exp);
    } else if (!strcmp(param, "night.trigger_hw_exp")) {
        n.trigger_hw_exp = (uint32_t)strtoul(value, NULL, 10);
        night_set_parameters(&n);
        reply(fd, "OK night.trigger_hw_exp=%u", n.trigger_hw_exp);
    } else if (!strcmp(param, "night.day_hw_exp")) {
        n.day_hw_exp = (uint32_t)strtoul(value, NULL, 10);
        night_set_parameters(&n);
        reply(fd, "OK night.day_hw_exp=%u", n.day_hw_exp);
    } else if (!strcmp(param, "night.confirm_samples")) {
        n.confirm_samples = atoi(value);
        night_set_parameters(&n);
        reply(fd, "OK night.confirm_samples=%d", n.confirm_samples);
    } else if (!strcmp(param, "night.lock_ms")) {
        n.lock_ms = atoi(value);
        night_set_parameters(&n);
        reply(fd, "OK night.lock_ms=%d", n.lock_ms);
    } else if (!strcmp(param, "isp.saturation")) {
        int v = atoi(value);
        if (v < -50 || v > 50) { reply(fd, "ERR isp.saturation range [-50,50]"); return; }
        if (isp_set_saturation(v) != 0) { reply(fd, "ERR isp_set_saturation failed"); return; }
        g_isp_saturation = v;
        reply(fd, "OK isp.saturation=%d", v);
    } else if (!strcmp(param, "isp.contrast")) {
        int v = atoi(value);
        if (v < -50 || v > 50) { reply(fd, "ERR isp.contrast range [-50,50]"); return; }
        if (isp_set_contrast(v) != 0) { reply(fd, "ERR isp_set_contrast failed"); return; }
        g_isp_contrast = v;
        reply(fd, "OK isp.contrast=%d", v);
    } else if (!strcmp(param, "isp.brightness")) {
        int v = atoi(value);
        if (v < -50 || v > 50) { reply(fd, "ERR isp.brightness range [-50,50]"); return; }
        if (isp_set_brightness(v) != 0) { reply(fd, "ERR isp_set_brightness failed"); return; }
        g_isp_brightness = v;
        reply(fd, "OK isp.brightness=%d", v);
    } else if (!strcmp(param, "isp.sharpness")) {
        int v = atoi(value);
        if (v < -50 || v > 50) { reply(fd, "ERR isp.sharpness range [-50,50]"); return; }
        if (isp_set_sharpness(v) != 0) { reply(fd, "ERR isp_set_sharpness failed"); return; }
        g_isp_sharpness = v;
        reply(fd, "OK isp.sharpness=%d", v);
    } else if (!strcmp(param, "talk.gain") || !strcmp(param, "talk.channels") ||
               !strcmp(param, "talk.src") || !strcmp(param, "talk.period") ||
               !strcmp(param, "talk.duplex")) {
        talk_cfg_t tc; audio_talk_get_cfg(&tc);
        int v = atoi(value);
        if (!strcmp(param, "talk.gain")) {
            if (v < 0 || v > 5) { reply(fd, "ERR talk.gain range [0,5]"); return; }
            tc.gain = v;
        } else if (!strcmp(param, "talk.channels")) {
            if (v != 1 && v != 2) { reply(fd, "ERR talk.channels must be 1 or 2"); return; }
            tc.channels = v;
        } else if (!strcmp(param, "talk.duplex")) {
            tc.duplex = v ? 1 : 0;
        } else if (!strcmp(param, "talk.period")) {
            if (v < 512 || v > 16384) { reply(fd, "ERR talk.period range [512,16384]"); return; }
            tc.period_bytes = v;
        } else {
            tc.src = v;
        }
        audio_talk_set_cfg(&tc);
        reply(fd, "OK %s=%d (applied at next talk activation)", param, v);
    } else if (!strcmp(param, "audio.mic_gain")) {
        int v = atoi(value);
        if (v < 0 || v > 7) { reply(fd, "ERR audio.mic_gain range [0,7]"); return; }
        if (audio_set_mic_gain(v) != 0) { reply(fd, "ERR set mic gain failed"); return; }
        reply(fd, "OK audio.mic_gain=%d", v);
    } else if (!strcmp(param, "venc.max_kbps") || !strcmp(param, "venc.maxqp")) {
        reply(fd, "ERR %s is startup-only; use /etc/config/image_quality.conf and restart", param);
    } else if (!strcmp(param, "venc.minqp")) {
        reply(fd, "ERR %s is read-only in this version "
                  "(requires an encoder restart, not yet implemented)", param);
    } else {
        reply(fd, "ERR unknown param %s", param);
    }
}

/* Blocking byte-at-a-time line reader — traffic on this protocol is tiny
 * (a human moving sliders), so simplicity wins over buffered-recv efficiency. */
static int read_line(int fd, char *buf, size_t cap)
{
    size_t i = 0;
    for (;;) {
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n <= 0) return -1;  /* EOF or error */
        if (c == '\r') continue;
        if (c == '\n') { buf[i] = '\0'; return (int)i; }
        if (i < cap - 1) buf[i++] = c;
    }
}

static void handle_control_client(int fd)
{
    char line[256];
    for (;;) {
        int n = read_line(fd, line, sizeof(line));
        if (n < 0) return;
        if (n == 0) continue;

        char *cmd = strtok(line, " ");
        if (!cmd) continue;

        if (!strcasecmp(cmd, "LIST")) {
            do_list(fd);
        } else if (!strcasecmp(cmd, "GET")) {
            char *param = strtok(NULL, " ");
            if (!param) { reply(fd, "ERR GET requires a param name"); continue; }
            do_get(fd, param);
        } else if (!strcasecmp(cmd, "SET")) {
            char *param = strtok(NULL, " ");
            char *value = strtok(NULL, " ");
            if (!param || !value) { reply(fd, "ERR SET requires param and value"); continue; }
            do_set(fd, param, value);
        } else {
            reply(fd, "ERR unknown command %s", cmd);
        }
    }
}

static void *control_accept_loop(void *arg)
{
    (void)arg;
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("[control] socket"); return NULL; }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(CONTROL_PORT);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[control] bind"); close(server_fd); return NULL;
    }
    if (listen(server_fd, 1) < 0) {
        perror("[control] listen"); close(server_fd); return NULL;
    }

    g_server_fd = server_fd;
    printf("[control] tuning server listening on port %d\n", CONTROL_PORT);

    while (g_control_running) {
        struct sockaddr_in client_addr;
        socklen_t alen = sizeof(client_addr);
        int fd = accept(server_fd, (struct sockaddr *)&client_addr, &alen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;  /* server_fd closed by control_stop() */
        }

        pthread_mutex_lock(&g_client_lock);
        if (g_client_fd >= 0) close(g_client_fd);  /* single-client: replace previous */
        g_client_fd = fd;
        pthread_mutex_unlock(&g_client_lock);

        printf("[control] tuning client connected\n");
        handle_control_client(fd);

        pthread_mutex_lock(&g_client_lock);
        if (g_client_fd == fd) { close(fd); g_client_fd = -1; }
        pthread_mutex_unlock(&g_client_lock);
        printf("[control] tuning client disconnected\n");
    }

    return NULL;
}

int control_start(void)
{
    /* Tee stdout BEFORE any other init runs, so the full boot log (ISP,
     * VI, VENC) reaches the tuning tab's debug view, not just ae/night's
     * own logging. */
    g_orig_stdout = dup(STDOUT_FILENO);
    int pipefd[2];
    if (pipe(pipefd) != 0) { perror("[control] pipe"); return -1; }
    if (dup2(pipefd[1], STDOUT_FILENO) < 0) { perror("[control] dup2"); return -1; }
    close(pipefd[1]);
    g_log_pipe_r = pipefd[0];
    setvbuf(stdout, NULL, _IOLBF, 0);  /* line-buffered so printf flushes promptly through the pipe */

    if (pthread_create(&g_log_tid, NULL, log_pump, NULL) != 0) {
        perror("[control] log_pump pthread_create");
        return -1;
    }

    g_control_running = 1;
    if (pthread_create(&g_control_tid, NULL, control_accept_loop, NULL) != 0) {
        perror("[control] pthread_create");
        g_control_running = 0;
        return -1;
    }
    /* Optional HTTP API is independent of the existing TCP tuning loop. */
    if (http_start() != 0)
        fprintf(stderr, "[control] HTTP API unavailable, continuing without it\n");
    return 0;
}

void control_stop(void)
{
    http_stop();
    g_control_running = 0;
    if (g_server_fd >= 0) {
        shutdown(g_server_fd, SHUT_RDWR);
        close(g_server_fd);
        g_server_fd = -1;
    }
    pthread_mutex_lock(&g_client_lock);
    if (g_client_fd >= 0) {
        /* shutdown() before close() — the accept thread may be blocked in
         * recv() inside handle_control_client(); shutdown() forces that
         * call to return cleanly instead of racing a bare close(). */
        shutdown(g_client_fd, SHUT_RDWR);
        close(g_client_fd);
        g_client_fd = -1;
    }
    pthread_mutex_unlock(&g_client_lock);
    pthread_join(g_control_tid, NULL);
    /* log_pump isn't joined — it blocks on read() of the tee'd stdout pipe
     * and only returns when that pipe closes at process exit, which is
     * always imminent by the time control_stop() runs. Acceptable for a
     * debug tool's shutdown path. */
}
