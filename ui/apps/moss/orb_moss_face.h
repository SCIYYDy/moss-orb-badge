#pragma once

#include "lvgl.h"
#include "orb_moss.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_moss_face.h
 * @brief Parametric LVGL 9.5 vector emotion face renderer & pre-rendered ambient glow.
 */

/** Extended visual expression modes (8 canonical emotions + physical interaction overrides). */
typedef enum {
    MOSS_EXPR_NEUTRAL = ORB_MOSS_EMO_NEUTRAL,
    MOSS_EXPR_HAPPY = ORB_MOSS_EMO_HAPPY,
    MOSS_EXPR_SAD = ORB_MOSS_EMO_SAD,
    MOSS_EXPR_ANGRY = ORB_MOSS_EMO_ANGRY,
    MOSS_EXPR_SURPRISED = ORB_MOSS_EMO_SURPRISED,
    MOSS_EXPR_THINKING = ORB_MOSS_EMO_THINKING,
    MOSS_EXPR_SLEEPY = ORB_MOSS_EMO_SLEEPY,
    MOSS_EXPR_LOVE = ORB_MOSS_EMO_LOVE,
    MOSS_EXPR_DIZZY = ORB_MOSS_EMO_COUNT,
    MOSS_EXPR_SLEEPING,
    MOSS_EXPR_COUNT
} moss_expr_t;

typedef struct moss_face_ctx moss_face_ctx_t;

/** Initialize one-time pre-rendered ambient glow draw buffer (idempotent). */
bool orb_moss_face_assets_init(void);

/**
 * Create glow image, outer reactive rim overlay, and parametric face draw widget
 * inside `parent` (466x466 pure black app host).
 */
moss_face_ctx_t *orb_moss_face_create(lv_obj_t *parent);

/** Destroy internal face state (LVGL child widgets are cleaned by app host). */
void orb_moss_face_destroy(moss_face_ctx_t *ctx);

/** Get the main face LVGL object (for orb_feedback micro-motion target & tap handling). */
lv_obj_t *orb_moss_face_get_obj(moss_face_ctx_t *ctx);

/**
 * Set target expression and intensity [0.0, 1.0].
 * Smoothly interpolates all face geometry and ambient glow over `duration_ms` (e.g. 320 ms).
 */
void orb_moss_face_set_expression(moss_face_ctx_t *ctx, moss_expr_t expr, float intensity,
                                  uint32_t duration_ms);

/** Update conversation state visual cues (rim pulse, thinking dots, speaking mouth/wave). */
void orb_moss_face_set_state(moss_face_ctx_t *ctx, orb_moss_state_t state);

/** Set smoothed normalized audio levels [0.0, 1.0]. */
void orb_moss_face_set_levels(moss_face_ctx_t *ctx, float mic_level, float spk_level);

/** Indicate server-detected concurrent user speech during full-duplex speaking. */
void orb_moss_face_set_user_speaking(moss_face_ctx_t *ctx, bool active);

/** Set IMU tilt gaze input [-1.0, +1.0] (+X right, +Y down). */
void orb_moss_face_set_tilt(moss_face_ctx_t *ctx, float tilt_x, float tilt_y);

/** Advance animations, blinking, transitions, and invalidate dirty areas (~30fps). */
void orb_moss_face_tick(moss_face_ctx_t *ctx, uint32_t dt_ms);

#ifdef __cplusplus
}
#endif
