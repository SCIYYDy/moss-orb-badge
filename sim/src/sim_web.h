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
 *   - GET  /                  (web/index.html)
 *   - GET  /setup             (web/setup.html)
 *   - GET  /api/info          (device & /media/current.orbm summary JSON)
 *   - POST /api/media         (one-time token gated ORBM upload -> atomic replace + callback)
 *   - GET  /notes/<id>        (web/notes.html viewer)
 *   - GET  /notes/<id>.md     (/media/notes/<id>.md raw or attachment download)
 *   - GET  /api/setup/status  (device telemetry, masked API key, OTA & assets status)
 *   - POST /api/setup/key     (one-time token gated API key validation & KV save)
 *   - POST /api/ota           (one-time token gated streaming OTA upload)
 *   - GET  /api/ota/status    (live OTA progress & status)
 *   - POST /api/ota/check     (check online manifest.json)
 *   - POST /api/ota/apply     (one-time token gated online manifest OTA apply)
 *   - POST /api/ota/reboot    (token-gated simulated reboot)
 */

typedef void (*sim_web_media_updated_cb_t)(void *user_ctx);
typedef void (*sim_web_key_updated_cb_t)(const char *masked_key, void *user_ctx);
typedef void (*sim_web_key_failed_cb_t)(const char *reason, void *user_ctx);
typedef void (*sim_web_token_rotated_cb_t)(const char *new_token, void *user_ctx);

/** Start HTTP server on 127.0.0.1:<port> (falls back to ephemeral port if busy). */
bool sim_web_start(uint16_t port,
                   bool one_time_token,
                   sim_web_media_updated_cb_t on_media_updated,
                   void *user_ctx);

/** Register callback invoked when MOSS API key is validated and saved via POST /api/setup/key. */
void sim_web_set_key_updated_cb(sim_web_key_updated_cb_t cb, void *user_ctx);

/** Register callback invoked when MOSS API key validation fails via POST /api/setup/key. */
void sim_web_set_key_failed_cb(sim_web_key_failed_cb_t cb, void *user_ctx);

/** Register callback invoked on ANY main one-time token rotation (media/key/ota/apply/reboot). */
void sim_web_set_token_rotated_cb(sim_web_token_rotated_cb_t cb, void *user_ctx);

/** Force-rotate the main one-time token and notify the registered token-rotated callback. */
void sim_web_rotate_token(char *out_buf, size_t buf_sz);

/** Stop the HTTP server thread and close the listening socket. */
void sim_web_stop(void);

bool     sim_web_is_running(void);
uint16_t sim_web_get_port(void);

/** Copy active one-time token into `out_buf`. */
void sim_web_get_token(char *out_buf, size_t buf_sz);

/** Copy base URL, e.g. `"http://127.0.0.1:8787"`. */
void sim_web_get_base_url(char *out_buf, size_t buf_sz);

/** Copy full Frame upload QR URL, e.g. `"http://127.0.0.1:8787/?token=<hex>"`. */
void sim_web_get_upload_url(char *out_buf, size_t buf_sz);

/** Copy full Setup QR URL, e.g. `"http://127.0.0.1:8787/setup?token=<hex>"`. */
void sim_web_get_setup_url(char *out_buf, size_t buf_sz);

#ifdef __cplusplus
}
#endif
