#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file sim_web.h
 * @brief Simulator-embedded POSIX HTTP server equivalent to firmware `orb_web`.
 *
 * Serves the exact same endpoints as `firmware/components/orb_web/orb_web.c`:
 *   - GET  /                (web/index.html)
 *   - GET  /api/info        (device & /media/current.orbm summary JSON)
 *   - POST /api/media       (one-time token gated ORBM upload -> atomic replace + callback)
 *   - GET  /notes/<id>      (web/notes.html viewer)
 *   - GET  /notes/<id>.md   (/media/notes/<id>.md raw or attachment download)
 */

typedef void (*sim_web_media_updated_cb_t)(void *user_ctx);

/** Start HTTP server on 127.0.0.1:<port> (falls back to ephemeral port if busy). */
bool sim_web_start(uint16_t port,
                   bool one_time_token,
                   sim_web_media_updated_cb_t on_media_updated,
                   void *user_ctx);

/** Stop the HTTP server thread and close the listening socket. */
void sim_web_stop(void);

bool     sim_web_is_running(void);
uint16_t sim_web_get_port(void);

/** Copy active one-time upload token into `out_buf`. */
void sim_web_get_token(char *out_buf, size_t buf_sz);

/** Copy base URL, e.g. `"http://127.0.0.1:8787"`. */
void sim_web_get_base_url(char *out_buf, size_t buf_sz);

/** Copy full QR upload URL, e.g. `"http://127.0.0.1:8787/?token=<hex>"`. */
void sim_web_get_upload_url(char *out_buf, size_t buf_sz);

#ifdef __cplusplus
}
#endif
