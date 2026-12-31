#pragma once

/* Startup-only image policy. No changes through the tuning socket. */
struct image_quality {
    unsigned nr3d;
    unsigned awb_day;
    unsigned max_kbps;
    unsigned maxqp;
};

struct image_quality image_quality_start(void);

/* Called only by the RTSP/idle encoder consumer after successful release
 * of a nonempty frame. Completes the startup guard after 450 such frames. */
void image_quality_frame_ok(void);
