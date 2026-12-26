#pragma once

/* Optional, token-authenticated local HTTP API.
 * Failure or missing config must not affect RTSP or the TCP control server. */
int http_start(void);
void http_stop(void);
