#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_media.h
 * @brief ORBM v1 electronic frame container parser, writer, metadata JSON, and IEEE CRC32.
 *
 * Specification: docs/media-format.md
 */

#define ORBM_MAGIC_0            'O'
#define ORBM_MAGIC_1            'R'
#define ORBM_MAGIC_2            'B'
#define ORBM_MAGIC_3            'M'
#define ORBM_VERSION            1u
#define ORBM_HEADER_SIZE        20u
#define ORBM_CRC_SIZE           4u
#define ORBM_CANVAS_W           512u
#define ORBM_CANVAS_H           512u
#define ORBM_MAX_FRAMES         1800u
#define ORBM_MAX_FRAME_BYTES    (256u * 1024u)
#define ORBM_MAX_META_BYTES     (64u * 1024u)

#define ORB_MEDIA_MAX_STROKES       8u
#define ORB_MEDIA_MAX_STROKE_PTS    64u
#define ORB_MEDIA_STR_TITLE_MAX     160u
#define ORB_MEDIA_STR_PRESET_MAX    24u
#define ORB_MEDIA_STR_SOURCE_MAX    16u
#define ORB_MEDIA_STR_CREATED_MAX   40u

typedef enum {
    ORB_FX_WIND_FIELD = 0,
    ORB_FX_WIND_ROW   = 1,
} orb_fx_wind_mode_t;

typedef enum {
    ORB_FX_RIBBON_V5 = 0,
    ORB_FX_RIBBON_V4 = 1,
} orb_fx_ribbon_alg_t;

typedef enum {
    ORB_FX_SHEEN_HOLO  = 0,
    ORB_FX_SHEEN_GOLD  = 1,
    ORB_FX_SHEEN_WHITE = 2,
} orb_fx_sheen_style_t;

typedef enum {
    ORB_FX_PARTICLE_NONE  = 0,
    ORB_FX_PARTICLE_DUST  = 1,
    ORB_FX_PARTICLE_PETAL = 2,
    ORB_FX_PARTICLE_SNOW  = 3,
    ORB_FX_PARTICLE_EMBER = 4,
    ORB_FX_PARTICLE_STAR  = 5,
} orb_fx_particle_type_t;

typedef enum {
    ORB_FX_DIR_UP    = 0,
    ORB_FX_DIR_DOWN  = 1,
    ORB_FX_DIR_DRIFT = 2,
} orb_fx_particle_dir_t;

typedef struct {
    float x;
    float y;
} orb_media_pt_t;

typedef struct {
    uint16_t       count;
    orb_media_pt_t pts[ORB_MEDIA_MAX_STROKE_PTS];
} orb_media_stroke_t;

typedef struct {
    bool enabled;

    struct {
        bool               on;
        orb_fx_wind_mode_t mode;
        float              amp;
        float              wavelength;
        float              speed;
        float              anchor;
    } wind;

    struct {
        bool                on;
        orb_fx_ribbon_alg_t alg;
        float               feather;
        float               amp;
        float               radius;
        float               wavelength;
        float               speed;
        uint8_t             stroke_count;
        orb_media_stroke_t  strokes[ORB_MEDIA_MAX_STROKES];
    } ribbons;

    struct {
        bool                 on;
        orb_fx_sheen_style_t style;
        float                strength;
        float                width;
        bool                 gyro;
        bool                 auto_sweep;
    } sheen;

    struct {
        bool     on;
        float    density;
        uint32_t color_rgb; /**< 0xRRGGBB */
    } fog;

    struct {
        bool                   on;
        orb_fx_particle_type_t type;
        uint32_t               color_rgb; /**< 0xRRGGBB */
        uint16_t               count;
        orb_fx_particle_dir_t  dir;
    } particles;

    struct {
        bool  on;
        float depth;
    } parallax;
} orb_media_fx_t;

typedef struct {
    char           source[ORB_MEDIA_STR_SOURCE_MAX];   /**< "upload" or "generate" */
    char           title[ORB_MEDIA_STR_TITLE_MAX];     /**< Optional UTF-8 caption/prompt */
    char           preset[ORB_MEDIA_STR_PRESET_MAX];   /**< Preset ID or "" for null */
    char           created[ORB_MEDIA_STR_CREATED_MAX]; /**< ISO-8601 timestamp */
    orb_media_fx_t fx;
} orb_media_meta_t;

typedef struct {
    uint32_t offset;
    uint32_t size;
} orb_media_frame_entry_t;

typedef struct {
    const uint8_t *data;
    size_t         size;
} orb_media_frame_slice_t;

typedef struct {
    uint16_t version;
    uint16_t frame_count;
    uint16_t width;
    uint16_t height;
    uint16_t fps_x100;
    uint16_t reserved;
    uint32_t meta_len;
} orb_media_header_t;

typedef enum {
    ORB_MEDIA_OK = 0,
    ORB_MEDIA_ERR_IO,
    ORB_MEDIA_ERR_MAGIC,
    ORB_MEDIA_ERR_VERSION,
    ORB_MEDIA_ERR_FORMAT,
    ORB_MEDIA_ERR_CRC,
    ORB_MEDIA_ERR_META,
    ORB_MEDIA_ERR_RANGE,
    ORB_MEDIA_ERR_NOMEM,
} orb_media_err_t;

typedef struct {
    char                    path[128];
    orb_media_header_t      header;
    orb_media_meta_t        meta;
    orb_media_frame_entry_t *index; /**< Heap-allocated array of header.frame_count entries */
    size_t                  file_size;
    bool                    open;
} orb_media_reader_t;

/* ---- Defaults & JSON helpers ---- */

/** Populate FX struct with finalized v5 defaults. */
void orb_media_fx_defaults(orb_media_fx_t *fx);

/** Populate metadata struct with defaults. */
void orb_media_meta_defaults(orb_media_meta_t *meta);

/** Parse UTF-8 metadata JSON into `out` (fills defaults first, ignores unknown keys). */
orb_media_err_t orb_media_parse_meta_json(const char *json, size_t len, orb_media_meta_t *out);

/**
 * Serialize `meta` to UTF-8 JSON into `buf` (null-terminated).
 * Returns required length (excluding NUL), or 0 on error.
 */
size_t orb_media_format_meta_json(const orb_media_meta_t *meta, char *buf, size_t buf_cap);

/* ---- IEEE CRC32 ---- */

uint32_t orb_media_crc32_init(void);
uint32_t orb_media_crc32_update(uint32_t state, const void *data, size_t len);
uint32_t orb_media_crc32_final(uint32_t state);
uint32_t orb_media_crc32(const void *data, size_t len);

/* ---- File Verification & Reading ---- */

/** Stream-verify an ORBM file's header, frame bounds, and trailing IEEE CRC32. */
orb_media_err_t orb_media_verify_file(const char *path);

/** Open an ORBM file, verify header/index (and CRC if `verify_crc` is true), parse metadata. */
orb_media_err_t orb_media_open(orb_media_reader_t *reader, const char *path, bool verify_crc);

/** Read raw JPEG bytes of frame `frame_idx` into caller buffer. */
orb_media_err_t orb_media_read_frame(const orb_media_reader_t *reader,
                                     uint16_t frame_idx,
                                     uint8_t *dst,
                                     size_t dst_cap,
                                     size_t *out_size);

/** Release resources held by `reader`. */
void orb_media_close(orb_media_reader_t *reader);

/* ---- Writing & Atomic Replacement ---- */

/** Write a multi-frame (or single-frame) ORBM v1 file with trailing IEEE CRC32. */
orb_media_err_t orb_media_write_frames(const char *path,
                                       uint16_t fps_x100,
                                       const orb_media_meta_t *meta,
                                       const orb_media_frame_slice_t *frames,
                                       uint16_t frame_count);

/** Convenience: write a 1-frame static ORBM file (`fps_x100 = 0`). */
orb_media_err_t orb_media_write_single(const char *path,
                                       const orb_media_meta_t *meta,
                                       const uint8_t *jpeg_data,
                                       size_t jpeg_size);

/** Rewrite metadata of `src_path` into `dst_path`, copying all frame JPEG payloads verbatim. */
orb_media_err_t orb_media_rewrite_meta(const char *src_path,
                                       const char *dst_path,
                                       const orb_media_meta_t *new_meta);

/**
 * Write a 1-frame ORBM into `/media/incoming.orbm`, verify its CRC,
 * and atomically replace `/media/current.orbm`.
 */
orb_media_err_t orb_media_save_current_single(const orb_media_meta_t *meta,
                                              const uint8_t *jpeg_data,
                                              size_t jpeg_size);

/**
 * Rewrite metadata of `/media/current.orbm` via `/media/incoming.orbm`,
 * verify CRC, and atomically replace `/media/current.orbm`.
 */
orb_media_err_t orb_media_update_current_meta(const orb_media_meta_t *new_meta);

/**
 * Factory-reset write freeze barrier for `/media` ORBM writers:
 * Prevents new ORBM writes/replacements during factory reset and allows the
 * reset coordinator to wait for any active media writer to finish before wiping.
 */
void orb_media_write_barrier_begin(void);
void orb_media_write_barrier_end(void);
bool orb_media_write_barrier_active(void);
bool orb_media_write_barrier_wait_quiesce(uint32_t timeout_ms);

/**
 * Factory-reset cleanup API for Electronic Frame media storage:
 * Removes `/media/current.orbm`, `/media/incoming.orbm`, `/media/current.bak`,
 * and any remaining `*.orbm` files under `/media`.
 * Returns true iff `/media` is accessible and all matching files are removed.
 */
bool orb_media_wipe_all(void);

#ifdef __cplusplus
}
#endif
