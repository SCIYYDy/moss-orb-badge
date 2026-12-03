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
 * @brief Device-side LAN HTTP server for Frame ORBM uploads and Meeting Notes.
 *
 * Endpoints:
 *   - GET /                : Mobile upload SPA (gzipped HTML embedded in firmware)
 *   - GET /api/info        : Device name, free/total media bytes, current ORBM metadata
 *   - POST /api/media      : Token-gated streaming ORBM upload -> /media/incoming.orbm -> CRC -> rename
 *   - GET /notes/<id>      : Styled meeting note HTML viewer
 *   - GET /notes/<id>.md   : Raw Markdown download from /media/notes/<id>.md
 */

typedef void (*orb_web_media_updated_cb_t)(void *user_ctx);

typedef struct {
    uint16_t                   port;             /**< TCP port (0 defaults to 80) */
    const char                *device_name;      /**< Reported in /api/info (NULL -> "moss-orb-badge") */
    const char                *media_dir;        /**< Mount dir for media (NULL -> "/media") */
    const char                *notes_dir;        /**< Dir for notes (NULL -> "/media/notes") */
    bool                       one_time_token;   /**< Rotate token after a successful upload (default true) */
    bool                       lan_only;         /**< Reject non-LAN peer IPs (default true) */
    orb_web_media_updated_cb_t on_media_updated; /**< Callback fired after current.orbm is replaced */
    void                      *user_ctx;         /**< Opaque pointer passed to on_media_updated */
} orb_web_config_t;

#define ORB_WEB_CONFIG_DEFAULT() { \
    .port = 80, \
    .device_name = "moss-orb-badge", \
    .media_dir = "/media", \
    .notes_dir = "/media/notes", \
    .one_time_token = true, \
    .lan_only = true, \
    .on_media_updated = NULL, \
    .user_ctx = NULL, \
}

/** Start the HTTP server and generate an initial upload token. */
esp_err_t orb_web_start(const orb_web_config_t *cfg);

/** Stop the HTTP server if running. */
esp_err_t orb_web_stop(void);

/** Return true if the HTTP server is currently running. */
bool orb_web_is_running(void);

/** Copy the active upload token (to encode into the on-screen QR URL). */
void orb_web_get_token(char *out_buf, size_t buf_sz);

/** Generate a fresh random token and optionally copy it into out_buf. */
void orb_web_rotate_token(char *out_buf, size_t buf_sz);

/** Update or register the media-updated callback at runtime. */
void orb_web_set_media_updated_cb(orb_web_media_updated_cb_t cb, void *user_ctx);

#ifdef __cplusplus
}
#endif
