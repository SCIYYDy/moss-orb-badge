#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_web.h
 * @brief Device-side LAN HTTP server for Frame ORBM uploads, Meeting Notes,
 *        First-Use / System Setup (`/setup`), and OTA firmware/assets upgrade.
 *
 * Endpoints (all enforce LAN-only peer IP check when `lan_only = true`):
 *   - GET  /                  : Mobile upload SPA (gzipped HTML embedded in firmware)
 *   - GET  /setup             : Device setup & OTA SPA (gzipped HTML embedded in firmware)
 *   - GET  /api/info          : Device name, version, free/total media bytes, current ORBM metadata
 *   - POST /api/media         : Token-gated streaming ORBM upload -> /media/incoming.orbm -> verify -> atomic swap
 *   - GET  /notes/<id>        : Styled meeting note HTML viewer
 *   - GET  /notes/<id>.md     : Raw Markdown download from /media/notes/<id>.md
 *   - GET  /api/setup/status  : Device telemetry, masked API key (last 4 only), OTA & assets status
 *   - POST /api/setup/key     : Token-gated MOSS API key validation (GET /v1/models) & NVS save
 *   - POST /api/ota           : Token-gated streaming OTA upload (app or assets) with SHA256 check
 *   - GET  /api/ota/status    : Live OTA progress & status JSON
 *   - POST /api/ota/check     : Check online manifest.json (optionally update configured manifest URL)
 *   - POST /api/ota/apply     : Token-gated start online manifest OTA download & flash
 *   - POST /api/ota/reboot    : Token-gated reboot after verified OTA
 */

typedef void (*orb_web_media_updated_cb_t)(void *user_ctx);
typedef void (*orb_web_key_updated_cb_t)(const char *masked_key, void *user_ctx);
typedef void (*orb_web_key_failed_cb_t)(const char *reason, void *user_ctx);
typedef void (*orb_web_token_rotated_cb_t)(const char *new_token, void *user_ctx);

typedef struct {
    uint16_t                   port;             /**< TCP port (0 defaults to 80) */
    const char                *device_name;      /**< Reported in /api/info (NULL -> "moss-orb-badge") */
    const char                *media_dir;        /**< Mount dir for media (NULL -> "/media") */
    const char                *notes_dir;        /**< Dir for notes (NULL -> "/media/notes") */
    bool                       one_time_token;   /**< Rotate token after successful mutating action (default true) */
    bool                       lan_only;         /**< Reject non-LAN peer IPs (default true) */
    orb_web_media_updated_cb_t on_media_updated; /**< Callback fired after current.orbm is replaced */
    orb_web_key_updated_cb_t   on_key_updated;   /**< Callback fired after API key validated & saved */
    orb_web_key_failed_cb_t    on_key_failed;    /**< Callback fired when API key validation fails */
    orb_web_token_rotated_cb_t on_token_rotated; /**< Callback fired on ANY main one-time token rotation */
    void                      *user_ctx;         /**< Opaque pointer passed to callbacks */
} orb_web_config_t;

#define ORB_WEB_CONFIG_DEFAULT() { \
    .port = 80, \
    .device_name = "moss-orb-badge", \
    .media_dir = "/media", \
    .notes_dir = "/media/notes", \
    .one_time_token = true, \
    .lan_only = true, \
    .on_media_updated = NULL, \
    .on_key_updated = NULL, \
    .on_key_failed = NULL, \
    .on_token_rotated = NULL, \
    .user_ctx = NULL, \
}

/** Start the HTTP server and generate an initial one-time token. */
esp_err_t orb_web_start(const orb_web_config_t *cfg);

/** Stop the HTTP server if running. */
esp_err_t orb_web_stop(void);

/** Return true if the HTTP server is currently running. */
bool orb_web_is_running(void);

/** Copy the active one-time token (to encode into on-screen QR URLs). */
void orb_web_get_token(char *out_buf, size_t buf_sz);

/** Generate a fresh random token and optionally copy it into out_buf. */
void orb_web_rotate_token(char *out_buf, size_t buf_sz);

/** Update or register the media-updated callback at runtime. */
void orb_web_set_media_updated_cb(orb_web_media_updated_cb_t cb, void *user_ctx);

/** Update or register the key-updated callback at runtime. */
void orb_web_set_key_updated_cb(orb_web_key_updated_cb_t cb, void *user_ctx);

/** Update or register the token-rotated callback at runtime (fires on every main token rotation). */
void orb_web_set_token_rotated_cb(orb_web_token_rotated_cb_t cb, void *user_ctx);

#ifdef __cplusplus
}
#endif
