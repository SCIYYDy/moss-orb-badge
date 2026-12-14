#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file svc_imagegen.h
 * @brief MOSS 512x512 Text-to-Image client + 6 high-saturation style presets
 *        + PNG -> baseline 4:2:0 JPEG transcoder + atomic ORBM v1 writer.
 *
 * Presets and default full-image wind/particle FX ported from tools/probe/image_probe.py;
 * ORBM v1 layout follows docs/media-format.md strictly.
 */

#define SVC_IMG_DEFAULT_URL       "https://api.mosi.cn/v1/images/generations"
#define SVC_IMG_DEFAULT_MODEL     "moss-image-sft-1.0"
#define SVC_IMG_TARGET_SIZE       512
#define SVC_IMG_MAX_JPEG_BYTES    (256 * 1024)

typedef enum {
    SVC_IMG_PRESET_XIANXIA = 0,
    SVC_IMG_PRESET_CYBER,
    SVC_IMG_PRESET_FAIRYTALE,
    SVC_IMG_PRESET_COSMOS,
    SVC_IMG_PRESET_DARK_EPIC,
    SVC_IMG_PRESET_ANIME,
    SVC_IMG_PRESET_COUNT,
} svc_img_preset_id_t;

typedef struct {
    svc_img_preset_id_t id;
    const char         *slug;            /**< e.g. "xianxia" */
    const char         *display_name;    /**< e.g. "国风仙侠" */
    const char         *prompt_template; /**< Contains "{user_text}" placeholder */
    const char         *negative_prompt;

    /* Default ORBM v1 FX parameters (mapped to docs/media-format.md) */
    bool        wind_on;
    float       wind_amp;
    float       wind_wavelength;
    float       wind_speed;
    float       wind_anchor;
    float       fog_density;
    const char *fog_color;
    const char *particle_type;  /**< "dust"|"petal"|"snow"|"ember"|"star"|"none" */
    const char *particle_color;
    const char *particle_dir;   /**< "up"|"down"|"drift" */
    const char *sheen_style;    /**< "holo"|"gold"|"white" */
} svc_img_preset_t;

typedef struct {
    const char         *url;                /**< NULL -> SVC_IMG_DEFAULT_URL */
    const char         *model;              /**< NULL -> SVC_IMG_DEFAULT_MODEL */
    const char         *api_key;            /**< NULL -> read via orb_net_get_api_key() */
    svc_img_preset_id_t preset;             /**< Style preset 0..5 */
    const char         *user_text;          /**< Spoken / typed short phrase */
    bool                prompt_enhance;     /**< Default false (fast ~8.8s @ 512x512) */
    int64_t             seed;               /**< < 0 for random */
    uint8_t             jpeg_quality;       /**< Default 88 (auto-lowered if > 256 KB) */
    const char         *created_iso;        /**< Optional ISO-8601 timestamp for ORBM metadata */
    const char         *out_orbm_path;      /**< Optional output path (e.g. "/media/current.orbm"); written atomically via incoming.orbm */
    uint32_t            connect_timeout_ms; /**< Default 15000 */
    uint32_t            api_timeout_ms;     /**< Default 120000 */
    uint32_t            dl_timeout_ms;      /**< Default 60000 */
} svc_imagegen_req_t;

typedef enum {
    SVC_IMG_STAGE_NONE = 0,
    SVC_IMG_STAGE_CONFIG,
    SVC_IMG_STAGE_API,
    SVC_IMG_STAGE_PARSE,
    SVC_IMG_STAGE_DOWNLOAD,
    SVC_IMG_STAGE_TRANSCODE,
    SVC_IMG_STAGE_ORBM,
} svc_img_stage_t;

typedef struct {
    int             http_status;    /**< HTTP status code of /v1/images/generations POST */
    int             dl_http_status; /**< HTTP status code of image asset GET */
    int             err;
    svc_img_stage_t fail_stage;     /**< Pipeline stage where failure occurred (NONE on success) */
    uint32_t        api_ms;
    uint32_t        download_ms;
    uint32_t        transcode_ms;
    size_t          png_bytes;
    uint8_t        *jpeg_data;     /**< 512x512 baseline 4:2:0 JPEG (orb_net_malloc) */
    size_t          jpeg_len;
    char           *metadata_json; /**< ORBM v1 metadata JSON UTF-8 (orb_net_malloc) */
    size_t          orbm_bytes;    /**< Non-zero if out_orbm_path was written */
    char           *error_msg;     /**< Optional sanitized error details */
} svc_imagegen_result_t;

/** Query metadata & template for one of the 6 presets. */
const svc_img_preset_t *svc_imagegen_get_preset(svc_img_preset_id_t id);

/** Look up preset by slug ("xianxia", "cyber", ...). Defaults to XIANXIA if unknown. */
svc_img_preset_id_t svc_imagegen_preset_from_slug(const char *slug);

/** Format a preset's prompt template by replacing `{user_text}` with `user_text`. */
size_t svc_imagegen_format_prompt(svc_img_preset_id_t preset, const char *user_text,
                                  char *out_buf, size_t out_cap);

/** Build ORBM v1 metadata JSON string (caller frees via orb_net_free). */
char *svc_imagegen_build_orbm_metadata(svc_img_preset_id_t preset,
                                       const char *title,
                                       const char *created_iso);

/**
 * Write a single-frame 512x512 ORBM v1 file atomically (write incoming.orbm -> rename).
 * Follows docs/media-format.md byte-for-byte including IEEE CRC32 trailer.
 */
int svc_imagegen_write_orbm(const char *target_path,
                            const char *metadata_json,
                            const uint8_t *jpeg_data,
                            size_t jpeg_len,
                            size_t *out_total_bytes);

/**
 * Full pipeline: generate 512x512 image (watermark disabled) -> immediately download PNG
 * -> decode PNG & encode 512x512 baseline 4:2:0 JPEG in PSRAM -> optionally write ORBM v1.
 */
int svc_imagegen_generate(const svc_imagegen_req_t *req, svc_imagegen_result_t *out_res);

/** Free buffers owned by svc_imagegen_result_t. */
void svc_imagegen_result_free(svc_imagegen_result_t *res);

#ifdef __cplusplus
}
#endif
