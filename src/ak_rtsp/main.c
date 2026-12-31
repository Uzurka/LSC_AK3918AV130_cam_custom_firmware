#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "isp.h"
#include "ircut.h"
#include "ae.h"
#ifdef AEC_CUSTOM
#include "aec_custom.h"
#endif
#include "night.h"
#include "control.h"
#include "vi.h"
#include "venc.h"
#include "audio.h"
#include "rtsp.h"
#include "version.h"
#include "osd.h"
#include "image_quality.h"

/* -------------------------------------------------------------------------
 * Frame grab — triggered by SIGUSR1
 * Send with: kill -USR1 $(pidof ak_rtsp)
 * Saves 640×360 NV12 to /mnt/grab_NNNN.yuv; view with:
 *   ffplay -f rawvideo -video_size 640x360 -pixel_format nv12 /mnt/grab_0001.yuv
 * ------------------------------------------------------------------------- */
static volatile sig_atomic_t g_grab_request = 0;
static int                   g_grab_counter = 0;

/* Clean shutdown request flag (SIGTERM, SIGINT) */
volatile sig_atomic_t g_stop_requested = 0;

/* Signal handlers strictly adhere to async-signal-safety (only set flag) */
static void sigterm_handler(int sig)
{
    (void)sig;
    g_stop_requested = 1;
}

static void sigusr1_handler(int sig)
{
    (void)sig;
    g_grab_request = 1;
}

/* -------------------------------------------------------------------------
 * Global state definitions (declared extern in ak_rtsp.h)
 * ------------------------------------------------------------------------- */
int g_isp_fd   = -1;
int g_subdev   = -1;
int g_vid_main = -1;
int g_vid_sub  = -1;
int g_vid_td   = -1;
int g_venc_fd  = -1;
int g_chn0_fd  = -1;

void     *g_venc_virt = MAP_FAILED;
uint32_t  g_venc_phys = 0;

void     *g_vi_bufs[VI_BUF_COUNT];
uint32_t  g_vi_buf_sizes[VI_BUF_COUNT];

void     *g_vi_sub_bufs[VI_SUB_BUF_COUNT];
uint32_t  g_vi_sub_buf_sizes[VI_SUB_BUF_COUNT];
uint32_t  g_vi_sub_mmap_offsets[VI_SUB_BUF_COUNT];

void     *g_vi_td_bufs[VI_TD_BUF_COUNT];
uint32_t  g_vi_td_buf_sizes[VI_TD_BUF_COUNT];

/* -------------------------------------------------------------------------
 * Open ISP + VI device nodes only (VENC must NOT be open during STREAMON).
 *
 * The ak_isp kernel driver triggers b2i_pp_chn_init (ISP bridge init) at
 * STREAMON time when no VENC channel is open. If /dev/venc-chn0 is already
 * open, the driver defers b2i_pp_chn_init to CREATE_ENC time instead, at
 * which point some bridge parameter is still zero → kernel division by zero.
 *
 * This matches anyka_ipc's sequence: ISP/VI open → STREAMON (triggers
 * b2i_pp_chn_init with correct slice params) → THEN open VENC devices.
 * ------------------------------------------------------------------------- */
static int open_isp_vi_devices(void)
{
    g_isp_fd   = open(DEV_ISP,        O_RDWR);
    g_subdev   = open(DEV_SUBDEV,     O_RDWR | O_NONBLOCK);
    g_vid_main = open(DEV_VIDEO_MAIN, O_RDWR | O_NONBLOCK);
    g_vid_sub  = open(DEV_VIDEO_SUB,  O_RDWR);  /* blocking: AK VI driver ignores F_SETFL, DQBUF needs blocking open */
    g_vid_td   = open(DEV_VIDEO_TD,   O_RDWR | O_NONBLOCK);

    if (g_isp_fd < 0 || g_subdev < 0 || g_vid_main < 0 || g_vid_sub < 0 || g_vid_td < 0) {
        perror("open_isp_vi_devices");
        return -1;
    }
    printf("[ak_rtsp] ISP/VI devices opened\n");
    return 0;
}

/* Open VENC device nodes — call AFTER vi_start_capture() returns (STREAMON done). */
static int open_venc_devices(void)
{
    g_venc_fd = open(DEV_VENC,      O_RDWR);
    g_chn0_fd = open(DEV_VENC_CHN0, O_RDWR | O_NONBLOCK);

    if (g_venc_fd < 0 || g_chn0_fd < 0) {
        perror("open_venc_devices");
        return -1;
    }
    printf("[ak_rtsp] VENC devices opened\n");
    return 0;
}

/* -------------------------------------------------------------------------
 * Close all device nodes and unmap DMA regions
 * ------------------------------------------------------------------------- */
static void close_devices(void)
{
    int i;
    uint32_t chn_id = 0;

    /* 1. Tell ISP PP hardware to disable OSD region while g_isp_fd is still valid */
    int osd_dis_ret = osd_disable();

    /* 2. Stop encoder */
    ioctl(g_chn0_fd, VENC_IOCTL_DEACTIVATE, &chn_id);

    /* 3. Stop capture pipeline (STREAMOFF on all VI channels) and check returns */
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    int off_main = ioctl(g_vid_main, VI_IOCTL_STREAMOFF, &type);
    int off_sub  = ioctl(g_vid_sub,  VI_IOCTL_STREAMOFF, &type);
    int off_td   = ioctl(g_vid_td,   VI_IOCTL_STREAMOFF, &type);
    if (off_main < 0) perror("VI_IOCTL_STREAMOFF main");
    if (off_sub  < 0) perror("VI_IOCTL_STREAMOFF sub");
    if (off_td   < 0) perror("VI_IOCTL_STREAMOFF td");

    /* 4. Allow any in-flight PP DMA cycle to finish (1 full frame at 15-20 fps) */
    usleep(50000);

    /* 5. If disable succeeded and main capture stopped, hardware is confirmed idle */
    if (osd_dis_ret == 0 && off_main == 0) {
        osd_confirm_idle();
    }

    /* 6. Release DMA buffers (refuses if hardware is not confirmed idle) */
    osd_release();

    for (i = 0; i < VI_BUF_COUNT; i++)
        if (g_vi_bufs[i] && g_vi_bufs[i] != MAP_FAILED)
            munmap(g_vi_bufs[i], g_vi_buf_sizes[i]);

    for (i = 0; i < VI_SUB_BUF_COUNT; i++)
        if (g_vi_sub_bufs[i] && g_vi_sub_bufs[i] != MAP_FAILED)
            munmap(g_vi_sub_bufs[i], g_vi_sub_buf_sizes[i]);

    for (i = 0; i < VI_TD_BUF_COUNT; i++)
        if (g_vi_td_bufs[i] && g_vi_td_bufs[i] != MAP_FAILED)
            munmap(g_vi_td_bufs[i], g_vi_td_buf_sizes[i]);

    if (g_venc_virt != MAP_FAILED) munmap(g_venc_virt, ENC_VENC_SIZE);
    if (g_chn0_fd  >= 0) close(g_chn0_fd);
    if (g_venc_fd  >= 0) close(g_venc_fd);
    if (g_vid_td   >= 0) close(g_vid_td);
    if (g_vid_sub  >= 0) close(g_vid_sub);
    if (g_vid_main >= 0) close(g_vid_main);
    if (g_subdev   >= 0) close(g_subdev);
    isp_3dnr_release();
    if (g_isp_fd   >= 0) close(g_isp_fd);
}

/* -------------------------------------------------------------------------
 * Entry point
 *
 * Prerequisites:
 *   Kernel modules loaded by sensor_driver.sh on normal boot:
 *     ak_isp.ko, sensor_gc20c3.ko, ak_venc_adapter.ko, ak_venc_bridge.ko
 *   /tmp/sensor_isp.conf must exist (sensor_driver.sh copies isp_gc20c3.conf).
 *
 * Test procedure (from SD card):
 *   sh /mnt/start_rtsp.sh
 *   Connect VLC to rtsp://CAMERA_IP:554/stream
 *
 * The start_rtsp.sh script handles:
 *   - kill anyka_ipc + watchdog
 *   - rmmod/insmod venc modules (clean kernel state)
 *   - feed /dev/watchdog in background
 *   - run this binary
 *
 * Init sequence:
 *   venc_reset_stale_channel  — clear any state left by a killed anyka_ipc
 *   open_devices              — open all device nodes under /dev
 *   isp_load_sensor_conf      — program GC20C3 I2C registers
 *   isp_pipeline_init         — program 24 ISP image-pipeline modules
 *   venc_reset_stale_channel  — clear any state left by a killed anyka_ipc
 *   open_isp_vi_devices       — open ISP + VI fds (VENC must NOT be open yet)
 *   isp_load_sensor_conf      — program GC20C3 I2C registers
 *   isp_pipeline_init         — program 24 ISP image-pipeline modules
 *   vi_set_channel_attr       — set done_mode/slice/crop/res/buf_size BEFORE REQBUFS
 *   vi_start_capture          — STREAMOFF(stale) → REQBUFS → QUERYBUF → QBUF →
 *                               STREAMON (b2i_pp_chn_init fires, no VENC open) →
 *                               STREAMOFF (ISP stops; bridge ISP-side state kept)
 *   open_venc_devices         — NOW open /dev/venc + /dev/venc-chn0
 *   SET_CHN_STATE=1           — bypass CREATE_POOL/CREATE_ENC paradox
 *   venc_create_pool          — QUERY_DMA + CREATE_POOL ring + ext + mmap
 *   venc_create_encoder       — CREATE_ENC H.264 Main 1920×1080
 *   venc_bind_vi              — BIND_VI_CHN (b2i_pp_chn_init fires again, ISP
 *                               stopped → no interrupt race → no div/0)
 *   venc_activate             — ACTIVATE
 *   vi_start_stream           — re-QBUF → STREAMON (ISP starts; both bridge
 *                               sides connected → frames flow)
 *   audio_start               — open /dev/pcmC0D0c, configure mic capture,
 *                               start its background read() thread
 *                               (non-fatal — video keeps working if this fails)
 *   accept loop               — serve one RTSP client at a time on port 554
 * ------------------------------------------------------------------------- */
int main(int argc, char **argv)
{
    int         server_fd         = -1;
    int         exit_code         = 0;
    int         no_isp_init       = 0;
    const char *grab_then_exit    = NULL;
    int i;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-isp-init") == 0) {
            no_isp_init = 1;
        } else if (strcmp(argv[i], "--grab-then-exit") == 0 && i + 1 < argc) {
            grab_then_exit = argv[++i];
        }
    }

    /* Diagnostic modes do not complete normal encoder consumption and must
     * not arm the durable quality guard. Use the conservative hardware path. */
    struct image_quality quality = {0, 0, 1536, 43};
    if (!no_isp_init && !grab_then_exit)
        quality = image_quality_start();
    venc_select_quality(quality.max_kbps, quality.maxqp);
    isp_set_day_awb_policy(quality.awb_day);

    /* Tee stdout before hardware initialization so tuning clients can see
     * the full ISP/VI/VENC boot log. Policy is immutable before threads start. */
    control_start();

    print_build_info();

    /*
     * Configure signal handlers:
     * - SIGINT & SIGTERM: clean shutdown without SA_RESTART (interrupts slow syscalls like poll)
     * - SIGUSR1: frame grab with SA_RESTART preserved
     * - SIGPIPE: ignored to prevent crash on abrupt network client disconnects
     */
    struct sigaction sa_term;
    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = sigterm_handler;
    sigemptyset(&sa_term.sa_mask);
    sa_term.sa_flags   = 0; /* No SA_RESTART */
    if (sigaction(SIGTERM, &sa_term, NULL) < 0) {
        perror("sigaction SIGTERM");
        goto err;
    }
    if (sigaction(SIGINT, &sa_term, NULL) < 0) {
        perror("sigaction SIGINT");
        goto err;
    }

    struct sigaction sa_usr1;
    memset(&sa_usr1, 0, sizeof(sa_usr1));
    sa_usr1.sa_handler = sigusr1_handler;
    sigemptyset(&sa_usr1.sa_mask);
    sa_usr1.sa_flags   = SA_RESTART;
    if (sigaction(SIGUSR1, &sa_usr1, NULL) < 0) {
        perror("sigaction SIGUSR1");
        goto err;
    }

    signal(SIGPIPE, SIG_IGN);

    venc_reset_stale_channel();

    /* Step 1: Open and configure the ISP and Video Input (VI) devices.
     * Starts capturing so the ISP-side bridge is initialized cleanly. */
    if (open_isp_vi_devices()    < 0) goto err;

    if (no_isp_init) {
        /* --no-isp-init DOES NOT WORK as a diagnostic.
         *
         * Intent was: skip isp_pipeline_init() to inherit anyka_ipc's converged
         * ISP state and compare image quality.
         *
         * Why it fails: when anyka_ipc exits, the ISP kernel driver resets ALL
         * its software-managed state (exposure attr, AE stats, etc.) to zero.
         * The hardware silicon may retain register values, but the kernel driver
         * structures are zeroed. Result: exp_type=0 (uninitialized zero = AUTO
         * mode), priv[exp]=0, luma=0 permanently, hw_exp=256 stuck, NO FRAMES.
         *
         * Do not attempt to use --no-isp-init as a diagnostic again. */
        printf("[ak_rtsp] --no-isp-init: WARNING — ISP kernel state reset on anyka_ipc exit.\n");
        printf("[ak_rtsp]   Frames will not work. See main.c comment for explanation.\n");
    } else {
        if (isp_load_sensor_conf()   < 0) goto err;
        if (isp_pipeline_init()      < 0) goto err;
    }

    /* Must run before vi_set_channel_attr()/vi_start_capture() (STREAMON) --
     * matches anyka_ipc's own strace-confirmed ordering (it issues every ISP
     * tunnel call, including sensor-fps/frame-rate, before touching any VI
     * channel at all). Doing this after STREAMON left ak_isp.ko's per-channel
     * fps cache zeroed when the first frame interrupt landed, causing a
     * kernel "Division by zero" — see ae_init_isp_params()'s comment in
     * ae.c. */
    if (ae_init_isp_params()     < 0) goto err;

    /* The startup guard was synced before touching hardware. If allocation
     * or its independent reference check fails, abort rather than STREAMON
     * with partially programmed DMA. The next startup selects fallback. */
    if (quality.nr3d && isp_3dnr_prepare_experimental() != 0) {
        perror("[isp-3dnr] allocation failed; next startup uses fallback");
        goto err;
    }

    ircut_init();
    if (vi_set_channel_attr()    < 0) goto err;
    if (vi_start_capture()       < 0) goto err;

#ifdef AEC_CUSTOM
    if (aec_custom_start()       < 0) goto err;
#else
    if (ae_start()               < 0) goto err;
#endif

    /* Step 2: Open and configure VENC.
     * Since bind resolution parameters are now correctly passed, we can safely
     * set up the encoder and connect the bridge while the ISP is active. */
    if (open_venc_devices()      < 0) goto err;

    /* Override the kernel's channel state to 1.
     * Bypasses the CREATE_POOL/CREATE_ENC paradox. */
    if (ioctl(g_chn0_fd, 0x406056c7, 1) < 0)
        perror("VENC_IOCTL_SET_CHN_STATE (non-fatal)");

    if (venc_create_pool()       < 0) goto err;
    if (venc_create_encoder()    < 0) goto err;
    if (venc_bind_vi()           < 0) goto err;
    if (venc_activate()          < 0) goto err;
    isp_quality_set_ready(1);

    night_start();  /* needs AE samples flowing, so start after ae_start() */

    /* Non-fatal: video streaming must keep working even if mic capture
     * fails to init (e.g. an audio device race — a supervisor-respawned
     * anyka_ipc could still be holding it in some future scenario we
     * haven't hit yet). */
    if (audio_start() < 0)
        printf("[ak_rtsp] audio: init failed, continuing video-only\n");

    /* Initialize hardware OSD (experimental static test, disabled by default).
     * Non-fatal: streaming continues unaffected if OSD is disabled or fails. */
    if (osd_init() < 0)
        printf("[ak_rtsp] OSD: init failed, continuing without OSD\n");

    /* Grab-then-exit: DQBUF blocks (O_NONBLOCK temporarily cleared in
     * vi_grab_sub_frame) until the first sub channel frame arrives. */
    if (grab_then_exit) {
        printf("[ak_rtsp] grab-then-exit: waiting for first sub channel frame...\n");
        fflush(stdout);
        vi_grab_sub_frame(grab_then_exit);
        printf("[ak_rtsp] grab-then-exit: done, shutting down...\n");
        fflush(stdout);
        night_stop();
#ifdef AEC_CUSTOM
        aec_custom_stop();
#else
        ae_stop();
#endif
        control_stop();
        audio_stop();
        close_devices();
        return 0;
    }

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); goto err; }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family      = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port        = htons(RTSP_SERVER_PORT);

    if (bind(server_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        perror("bind");
        goto err;
    }
    if (listen(server_fd, 5) < 0) {
        perror("listen");
        goto err;
    }

    printf("[ak_rtsp] Listening on port %d...\n", RTSP_SERVER_PORT);
    fflush(stdout);

    while (!g_stop_requested) {
        osd_tick();
        struct pollfd pfd;
        pfd.fd     = server_fd;
        pfd.events = POLLIN;

        /* While waiting for a client, drain the VENC ring so it doesn't wrap.
         * anyka_ipc polls GET_STREAM continuously even without a connected client.
         * Without draining, the ring wraps in ~3s at 2Mbps (ENC_VENC_SIZE=777KB),
         * and the next client would need up to one GOP (2s) to sync to an I-frame. */
        if (g_grab_request) {
            g_grab_request = 0;
            char path[64];
            snprintf(path, sizeof(path), "/mnt/grab_%04d.yuv", ++g_grab_counter);
            vi_grab_sub_frame(path);
        }

        /* 50ms poll timeout: allows periodic ring draining & checking g_stop_requested
         * without burning 100% CPU in an idle poll spinlock. */
        int p = poll(&pfd, 1, 50);
        if (g_stop_requested) break;

        if (p < 0) {
            if (errno == EINTR) continue;
            perror("poll server_fd");
            exit_code = 1;
            break;
        }

        if (p == 0) {
            drain_venc_ring();
            continue;
        }

        struct sockaddr_storage client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            perror("accept");
            continue;
        }

        handle_client(client_fd, &client_addr, addr_len);
    }

    printf("[ak_rtsp] Shutdown initiated (signal received: %s)...\n",
           g_stop_requested ? "yes" : "no");
    fflush(stdout);

    if (server_fd >= 0) {
        close(server_fd);
        server_fd = -1;
    }

    printf("[ak_rtsp] Stopping night monitor...\n");
    fflush(stdout);
    night_stop();

#ifdef AEC_CUSTOM
    printf("[ak_rtsp] Stopping AEC custom loop...\n");
    fflush(stdout);
    aec_custom_stop();
#else
    printf("[ak_rtsp] Stopping AE loop...\n");
    fflush(stdout);
    ae_stop();
#endif

    printf("[ak_rtsp] Stopping TCP control server...\n");
    fflush(stdout);
    control_stop();

    printf("[ak_rtsp] Stopping audio subsystem...\n");
    fflush(stdout);
    audio_stop();

    printf("[ak_rtsp] Closing hardware devices and releasing DMA...\n");
    fflush(stdout);
    close_devices();

    printf("[ak_rtsp] Clean shutdown complete (exit code %d).\n", exit_code);
    fflush(stdout);
    return exit_code;

err:
    fprintf(stderr, "[ak_rtsp] Fatal initialization error, cleaning up...\n");
    fflush(stderr);
    if (server_fd >= 0) {
        close(server_fd);
        server_fd = -1;
    }
    night_stop();
#ifdef AEC_CUSTOM
    aec_custom_stop();
#else
    ae_stop();
#endif
    control_stop();
    audio_stop();
    close_devices();
    return 1;
}
