#include "orb_moss_face.h"
#include "orb_theme.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Layout coordinates on 466x466 circular screen */
#define GLOW_SIZE          320
#define FACE_W             336
#define FACE_H             268
#define FACE_X             ((ORB_SCREEN_W - FACE_W) / 2) /* 65 */
#define FACE_Y             56                            /* covers y = 56..324 */

/* Face center inside the face widget (local coordinates) */
#define LOCAL_CX           (FACE_W / 2)   /* 168 -> screen x = 233 */
#define LOCAL_EYE_Y        116            /* screen y = 172 */
#define LOCAL_CHEEK_Y      154            /* screen y = 210 */
#define LOCAL_MOUTH_Y      170            /* screen y = 226 */
#define LOCAL_STATUS_Y     238            /* screen y = 294 (wave bars / thinking dots) */

#define RIM_RADIUS         228
#define RIM_STRIP_THICK    28

typedef struct {
    /* Eye geometry */
    float eye_w;          /* Half-width (px) */
    float eye_h;          /* Half-height (px) */
    float eye_y_ofs;      /* Vertical offset from LOCAL_EYE_Y */
    float eye_spacing;    /* Half-distance between eye centers (px) */
    float eye_arch;       /* >0 upward happy arch (^), <0 sleeping downward arc (u) */
    float eye_fill;       /* 1.0 filled pill/oval, 0.0 stroke arch */
    float eye_slant;      /* >0 angry inward slant, <0 sad outward droop */
    float eye_lid_top;    /* 0..1 top lid droop */
    float eye_heart_w;    /* 0..1 heart-eye blend (love) */
    float eye_dizzy_w;    /* 0..1 spiral-eye blend (dizzy) */

    /* Eyebrows */
    float brow_opa;       /* 0..1 */
    float brow_y;         /* Offset above eye_y (negative = higher) */
    float brow_tilt;      /* >0 angry (\ /), <0 sad (/ \) in px */
    float brow_arch;      /* Upward curve height */
    float brow_asym;      /* Extra raise on right brow (thinking / dizzy) */

    /* Mouth */
    float mouth_y_ofs;    /* Offset from LOCAL_MOUTH_Y */
    float mouth_w;        /* Half-width (px) */
    float mouth_curve;    /* +1 smile (U), 0 flat, -1 frown */
    float mouth_open;     /* 0 closed stroke, 1 open oval/D */
    float mouth_cat_w;    /* 0..1 cute 'w' / ':3' double-smile */
    float mouth_wave;     /* 0..1 wavy/tremble amplitude */
    float mouth_x_ofs;    /* Horizontal offset (e.g. pensive thinking smirk) */

    /* Cheeks / Blush */
    float cheek_opa;      /* 0..1 */
    float cheek_rx;       /* Half-width */
    float cheek_ry;       /* Half-height */
    float cheek_r, cheek_g, cheek_b;

    /* Background Glow */
    float glow_r, glow_g, glow_b;
    float glow_opa;       /* 0..1 */

    /* Baseline gaze bias */
    float gaze_bias_x;
    float gaze_bias_y;
} face_params_t;

struct moss_face_ctx {
    lv_obj_t *parent;
    lv_obj_t *glow_img;
    lv_obj_t *rim_obj;
    lv_obj_t *face_obj;

    /* Expression transition state */
    moss_expr_t   prev_expr;
    moss_expr_t   curr_expr;
    float         target_intensity;
    face_params_t start_p;
    face_params_t target_p;
    face_params_t cur_p;
    uint32_t      trans_elapsed_ms;
    uint32_t      trans_dur_ms;
    bool          in_transition;

    /* Conversation state & live audio */
    orb_moss_state_t conv_state;
    float            mic_target;
    float            mic_smooth;
    float            spk_target;
    float            spk_smooth;

    /* IMU tilt gaze */
    float            tilt_x;
    float            tilt_y;
    float            gaze_x;
    float            gaze_y;

    /* Clocks & blink */
    uint32_t         elapsed_ms;
    uint32_t         since_draw_ms;
    uint32_t         next_blink_ms;
    uint32_t         blink_elapsed_ms;
    bool             blinking;

    /* Cached glow style to avoid redundant full-glow invalidation */
    uint8_t          last_glow_r;
    uint8_t          last_glow_g;
    uint8_t          last_glow_b;
    uint8_t          last_glow_opa;
};

/* One-time pre-rendered neutral radial Gaussian glow bitmap (shared across re-entries) */
static lv_draw_buf_t *s_glow_buf = NULL;

/* ---- Math Helpers ---- */

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float lerpf(float a, float b, float t)
{
    return a + (b - a) * t;
}

static inline float smoothstepf(float e0, float e1, float x)
{
    float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline lv_color_t rgb_f_to_lv(float r, float g, float b)
{
    return lv_color_make(
        (uint8_t)lroundf(clampf(r, 0.0f, 1.0f) * 255.0f),
        (uint8_t)lroundf(clampf(g, 0.0f, 1.0f) * 255.0f),
        (uint8_t)lroundf(clampf(b, 0.0f, 1.0f) * 255.0f)
    );
}

static inline lv_opa_t opa_f(float a)
{
    return (lv_opa_t)lroundf(clampf(a, 0.0f, 1.0f) * 255.0f);
}

/* ---- Pre-rendered Ambient Glow Asset ---- */

bool orb_moss_face_assets_init(void)
{
    if (s_glow_buf) {
        return true;
    }

    s_glow_buf = lv_draw_buf_create(GLOW_SIZE, GLOW_SIZE, LV_COLOR_FORMAT_ARGB8888, 0);
    if (!s_glow_buf) {
        return false;
    }

    static const float bayer4[4][4] = {
        { 0.0f / 16.0f,  8.0f / 16.0f,  2.0f / 16.0f, 10.0f / 16.0f},
        {12.0f / 16.0f,  4.0f / 16.0f, 14.0f / 16.0f,  6.0f / 16.0f},
        { 3.0f / 16.0f, 11.0f / 16.0f,  1.0f / 16.0f,  9.0f / 16.0f},
        {15.0f / 16.0f,  7.0f / 16.0f, 13.0f / 16.0f,  5.0f / 16.0f},
    };

    const float half = (float)GLOW_SIZE * 0.5f;
    for (int y = 0; y < GLOW_SIZE; y++) {
        lv_color32_t *row = (lv_color32_t *)(s_glow_buf->data + (uint32_t)y * s_glow_buf->header.stride);
        for (int x = 0; x < GLOW_SIZE; x++) {
            float dx = ((float)x + 0.5f) - half;
            float dy = ((float)y + 0.5f) - half;
            float r = sqrtf(dx * dx + dy * dy) / half;
            if (r >= 1.0f) {
                row[x].red = 255;
                row[x].green = 255;
                row[x].blue = 255;
                row[x].alpha = 0;
                continue;
            }
            /* Smooth Gaussian radial falloff hitting exact 0 at circle edge */
            float fade = 1.0f - r;
            float a = 0.62f * expf(-2.5f * r * r) * fade * (0.75f + 0.25f * fade);
            float d = (bayer4[y & 3][x & 3] - 0.5f) * (1.0f / 42.0f);
            row[x].red   = 255;
            row[x].green = 255;
            row[x].blue  = 255;
            row[x].alpha = (uint8_t)lroundf(clampf(a + d, 0.0f, 1.0f) * 255.0f);
        }
    }
    return true;
}

/* ---- Canonical Emotion Parameter Presets ---- */

static face_params_t get_preset(moss_expr_t expr)
{
    /* Neutral baseline */
    face_params_t p = {
        .eye_w        = 17.0f,
        .eye_h        = 26.0f,
        .eye_y_ofs    = 0.0f,
        .eye_spacing  = 66.0f,
        .eye_arch     = 0.0f,
        .eye_fill     = 1.0f,
        .eye_slant    = 0.0f,
        .eye_lid_top  = 0.0f,
        .eye_heart_w  = 0.0f,
        .eye_dizzy_w  = 0.0f,

        .brow_opa     = 0.0f,
        .brow_y       = -42.0f,
        .brow_tilt    = 0.0f,
        .brow_arch    = 4.0f,
        .brow_asym    = 0.0f,

        .mouth_y_ofs  = 0.0f,
        .mouth_w      = 24.0f,
        .mouth_curve  = 0.36f,
        .mouth_open   = 0.0f,
        .mouth_cat_w  = 0.0f,
        .mouth_wave   = 0.0f,
        .mouth_x_ofs  = 0.0f,

        .cheek_opa    = 0.30f,
        .cheek_rx     = 19.0f,
        .cheek_ry     = 8.0f,
        .cheek_r      = 1.00f,
        .cheek_g      = 0.50f,
        .cheek_b      = 0.68f,

        /* Signature MOSS aurora cyan-violet glow */
        .glow_r       = 0.38f,
        .glow_g       = 0.54f,
        .glow_b       = 1.00f,
        .glow_opa     = 0.62f,

        .gaze_bias_x  = 0.0f,
        .gaze_bias_y  = 0.0f,
    };

    switch (expr) {
        case MOSS_EXPR_NEUTRAL:
            break;

        case MOSS_EXPR_HAPPY:
            /* Matches concept Card 2: rosy pink glow, joyful arched eyes, rosy cheeks, wide smile */
            p.eye_w       = 32.0f;
            p.eye_h       = 24.0f;
            p.eye_y_ofs   = 4.0f;
            p.eye_spacing = 68.0f;
            p.eye_arch    = 1.0f;
            p.eye_fill    = 0.0f;
            p.brow_opa    = 0.0f;
            p.mouth_w     = 36.0f;
            p.mouth_curve = 1.0f;
            p.mouth_open  = 0.0f;
            p.cheek_opa   = 0.80f;
            p.cheek_rx    = 22.0f;
            p.cheek_ry    = 9.0f;
            p.cheek_r     = 1.00f;
            p.cheek_g     = 0.48f;
            p.cheek_b     = 0.66f;
            p.glow_r      = 1.00f;
            p.glow_g      = 0.45f;
            p.glow_b      = 0.72f;
            p.glow_opa    = 0.86f;
            break;

        case MOSS_EXPR_SAD:
            /* Deep cerulean glow, worried upturned inner brows, soft drooping eyes, frown + teardrop */
            p.eye_w       = 16.0f;
            p.eye_h       = 21.0f;
            p.eye_y_ofs   = 8.0f;
            p.eye_spacing = 64.0f;
            p.eye_fill    = 1.0f;
            p.eye_slant   = 0.0f;
            p.brow_opa    = 1.0f;
            p.brow_y      = -40.0f;
            p.brow_tilt   = -16.0f;
            p.brow_arch   = 3.0f;
            p.mouth_y_ofs = 6.0f;
            p.mouth_w     = 26.0f;
            p.mouth_curve = -0.82f;
            p.mouth_wave  = 0.22f;
            p.cheek_opa   = 0.28f;
            p.cheek_r     = 0.38f;
            p.cheek_g     = 0.65f;
            p.cheek_b     = 1.00f;
            p.glow_r      = 0.22f;
            p.glow_g      = 0.50f;
            p.glow_b      = 0.98f;
            p.glow_opa    = 0.80f;
            p.gaze_bias_y = 0.25f;
            break;

        case MOSS_EXPR_ANGRY:
            /* Fiery coral-crimson glow, fierce V-brows, narrowed glaring eyes, scowl + anger pop */
            p.eye_w       = 20.0f;
            p.eye_h       = 14.0f;
            p.eye_y_ofs   = 5.0f;
            p.eye_spacing = 64.0f;
            p.eye_fill    = 1.0f;
            p.eye_slant   = 0.0f;
            p.eye_lid_top = 0.35f;
            p.brow_opa    = 1.0f;
            p.brow_y      = -26.0f;
            p.brow_tilt   = 19.0f;
            p.brow_arch   = -2.0f;
            p.mouth_y_ofs = 6.0f;
            p.mouth_w     = 28.0f;
            p.mouth_curve = -0.78f;
            p.mouth_wave  = 0.32f;
            p.cheek_opa   = 0.60f;
            p.cheek_r     = 1.00f;
            p.cheek_g     = 0.34f;
            p.cheek_b     = 0.38f;
            p.glow_r      = 1.00f;
            p.glow_g      = 0.26f;
            p.glow_b      = 0.32f;
            p.glow_opa    = 0.86f;
            break;

        case MOSS_EXPR_SURPRISED:
            /* Electric cyan-aqua glow, wide big eyes, high arched brows, cute 'O' mouth + '!' */
            p.eye_w       = 23.0f;
            p.eye_h       = 29.0f;
            p.eye_y_ofs   = -6.0f;
            p.eye_spacing = 68.0f;
            p.eye_fill    = 1.0f;
            p.brow_opa    = 0.95f;
            p.brow_y      = -52.0f;
            p.brow_tilt   = -3.0f;
            p.brow_arch   = 11.0f;
            p.mouth_y_ofs = 6.0f;
            p.mouth_w     = 16.0f;
            p.mouth_curve = 0.0f;
            p.mouth_open  = 0.95f;
            p.cheek_opa   = 0.42f;
            p.cheek_r     = 1.00f;
            p.cheek_g     = 0.62f;
            p.cheek_b     = 0.72f;
            p.glow_r      = 0.14f;
            p.glow_g      = 0.82f;
            p.glow_b      = 0.96f;
            p.glow_opa    = 0.82f;
            break;

        case MOSS_EXPR_THINKING:
            /* Dreamy violet glow, eyes glancing up-right, asymmetric curious brow, pensive mouth + '?' */
            p.eye_w       = 16.0f;
            p.eye_h       = 22.0f;
            p.eye_y_ofs   = -3.0f;
            p.eye_spacing = 64.0f;
            p.eye_fill    = 1.0f;
            p.brow_opa    = 0.92f;
            p.brow_y      = -40.0f;
            p.brow_tilt   = 3.0f;
            p.brow_arch   = 5.0f;
            p.brow_asym   = 14.0f;
            p.mouth_y_ofs = 4.0f;
            p.mouth_w     = 18.0f;
            p.mouth_curve = -0.14f;
            p.mouth_wave  = 0.25f;
            p.mouth_x_ofs = 8.0f;
            p.cheek_opa   = 0.22f;
            p.cheek_r     = 0.76f;
            p.cheek_g     = 0.68f;
            p.cheek_b     = 1.00f;
            p.glow_r      = 0.65f;
            p.glow_g      = 0.50f;
            p.glow_b      = 0.98f;
            p.glow_opa    = 0.80f;
            p.gaze_bias_x = 0.55f;
            p.gaze_bias_y = -0.45f;
            break;

        case MOSS_EXPR_SLEEPY:
            /* Cozy soft indigo glow, heavy droopy half-closed lids, gentle yawn oval + 'z' */
            p.eye_w       = 27.0f;
            p.eye_h       = 13.0f;
            p.eye_y_ofs   = 10.0f;
            p.eye_spacing = 66.0f;
            p.eye_arch    = -0.78f;
            p.eye_fill    = 0.0f;
            p.eye_lid_top = 0.70f;
            p.brow_opa    = 0.65f;
            p.brow_y      = -30.0f;
            p.brow_tilt   = -7.0f;
            p.brow_arch   = 2.0f;
            p.mouth_y_ofs = 6.0f;
            p.mouth_w     = 15.0f;
            p.mouth_curve = -0.08f;
            p.mouth_open  = 0.68f;
            p.cheek_opa   = 0.44f;
            p.cheek_r     = 0.98f;
            p.cheek_g     = 0.62f;
            p.cheek_b     = 0.82f;
            p.glow_r      = 0.42f;
            p.glow_g      = 0.44f;
            p.glow_b      = 0.96f;
            p.glow_opa    = 0.72f;
            break;

        case MOSS_EXPR_LOVE:
            /* Radiant magenta-rose glow, glowing heart eyes, rosy cheeks, cute ':3' cat smile + mini hearts */
            p.eye_w       = 26.0f;
            p.eye_h       = 26.0f;
            p.eye_y_ofs   = 0.0f;
            p.eye_spacing = 66.0f;
            p.eye_fill    = 0.0f;
            p.eye_heart_w = 1.0f;
            p.brow_opa    = 0.0f;
            p.brow_y      = -46.0f;
            p.brow_arch   = 8.0f;
            p.mouth_y_ofs = 2.0f;
            p.mouth_w     = 30.0f;
            p.mouth_curve = 0.85f;
            p.mouth_cat_w = 1.0f;
            p.cheek_opa   = 0.90f;
            p.cheek_rx    = 24.0f;
            p.cheek_ry    = 10.0f;
            p.cheek_r     = 1.00f;
            p.cheek_g     = 0.36f;
            p.cheek_b     = 0.58f;
            p.glow_r      = 1.00f;
            p.glow_g      = 0.28f;
            p.glow_b      = 0.56f;
            p.glow_opa    = 0.90f;
            break;

        case MOSS_EXPR_DIZZY:
            /* Golden yellow glow, spinning spiral eyes, wobbly 'o' mouth + orbiting stars */
            p.eye_w       = 26.0f;
            p.eye_h       = 26.0f;
            p.eye_y_ofs   = 2.0f;
            p.eye_spacing = 68.0f;
            p.eye_fill    = 0.0f;
            p.eye_dizzy_w = 1.0f;
            p.brow_opa    = 0.60f;
            p.brow_y      = -44.0f;
            p.brow_tilt   = -8.0f;
            p.brow_asym   = 11.0f;
            p.mouth_y_ofs = 6.0f;
            p.mouth_w     = 17.0f;
            p.mouth_open  = 0.68f;
            p.mouth_wave  = 0.65f;
            p.cheek_opa   = 0.48f;
            p.cheek_r     = 1.00f;
            p.cheek_g     = 0.62f;
            p.cheek_b     = 0.56f;
            p.glow_r      = 0.98f;
            p.glow_g      = 0.80f;
            p.glow_b      = 0.14f;
            p.glow_opa    = 0.82f;
            break;

        case MOSS_EXPR_SLEEPING:
            /* Calm midnight indigo glow, peaceful closed 'u u' eyes, serene mouth + floating Z's */
            p.eye_w       = 29.0f;
            p.eye_h       = 15.0f;
            p.eye_y_ofs   = 12.0f;
            p.eye_spacing = 66.0f;
            p.eye_arch    = -1.0f;
            p.eye_fill    = 0.0f;
            p.brow_opa    = 0.0f;
            p.mouth_y_ofs = 6.0f;
            p.mouth_w     = 15.0f;
            p.mouth_curve = 0.22f;
            p.mouth_open  = 0.0f;
            p.cheek_opa   = 0.28f;
            p.cheek_r     = 0.90f;
            p.cheek_g     = 0.48f;
            p.cheek_b     = 0.70f;
            p.glow_r      = 0.26f;
            p.glow_g      = 0.28f;
            p.glow_b      = 0.78f;
            p.glow_opa    = 0.55f;
            break;

        default:
            break;
    }

    return p;
}

static face_params_t lerp_params(const face_params_t *a, const face_params_t *b, float t)
{
    face_params_t o;
    o.eye_w        = lerpf(a->eye_w,        b->eye_w,        t);
    o.eye_h        = lerpf(a->eye_h,        b->eye_h,        t);
    o.eye_y_ofs    = lerpf(a->eye_y_ofs,    b->eye_y_ofs,    t);
    o.eye_spacing  = lerpf(a->eye_spacing,  b->eye_spacing,  t);
    o.eye_arch     = lerpf(a->eye_arch,     b->eye_arch,     t);
    o.eye_fill     = lerpf(a->eye_fill,     b->eye_fill,     t);
    o.eye_slant    = lerpf(a->eye_slant,    b->eye_slant,    t);
    o.eye_lid_top  = lerpf(a->eye_lid_top,  b->eye_lid_top,  t);
    o.eye_heart_w  = lerpf(a->eye_heart_w,  b->eye_heart_w,  t);
    o.eye_dizzy_w  = lerpf(a->eye_dizzy_w,  b->eye_dizzy_w,  t);

    o.brow_opa     = lerpf(a->brow_opa,     b->brow_opa,     t);
    o.brow_y       = lerpf(a->brow_y,       b->brow_y,       t);
    o.brow_tilt    = lerpf(a->brow_tilt,    b->brow_tilt,    t);
    o.brow_arch    = lerpf(a->brow_arch,    b->brow_arch,    t);
    o.brow_asym    = lerpf(a->brow_asym,    b->brow_asym,    t);

    o.mouth_y_ofs  = lerpf(a->mouth_y_ofs,  b->mouth_y_ofs,  t);
    o.mouth_w      = lerpf(a->mouth_w,      b->mouth_w,      t);
    o.mouth_curve  = lerpf(a->mouth_curve,  b->mouth_curve,  t);
    o.mouth_open   = lerpf(a->mouth_open,   b->mouth_open,   t);
    o.mouth_cat_w  = lerpf(a->mouth_cat_w,  b->mouth_cat_w,  t);
    o.mouth_wave   = lerpf(a->mouth_wave,   b->mouth_wave,   t);
    o.mouth_x_ofs  = lerpf(a->mouth_x_ofs,  b->mouth_x_ofs,  t);

    o.cheek_opa    = lerpf(a->cheek_opa,    b->cheek_opa,    t);
    o.cheek_rx     = lerpf(a->cheek_rx,     b->cheek_rx,     t);
    o.cheek_ry     = lerpf(a->cheek_ry,     b->cheek_ry,     t);
    o.cheek_r      = lerpf(a->cheek_r,      b->cheek_r,      t);
    o.cheek_g      = lerpf(a->cheek_g,      b->cheek_g,      t);
    o.cheek_b      = lerpf(a->cheek_b,      b->cheek_b,      t);

    o.glow_r       = lerpf(a->glow_r,       b->glow_r,       t);
    o.glow_g       = lerpf(a->glow_g,       b->glow_g,       t);
    o.glow_b       = lerpf(a->glow_b,       b->glow_b,       t);
    o.glow_opa     = lerpf(a->glow_opa,     b->glow_opa,     t);

    o.gaze_bias_x  = lerpf(a->gaze_bias_x,  b->gaze_bias_x,  t);
    o.gaze_bias_y  = lerpf(a->gaze_bias_y,  b->gaze_bias_y,  t);
    return o;
}

static face_params_t build_target_params(moss_expr_t expr, float intensity)
{
    intensity = clampf(intensity, 0.0f, 1.0f);
    face_params_t target = get_preset(expr);
    if (expr == MOSS_EXPR_NEUTRAL || expr == MOSS_EXPR_DIZZY || expr == MOSS_EXPR_SLEEPING) {
        return target;
    }
    /* Scale continuous expressive amplitude from neutral baseline by intensity,
     * while keeping discrete eye topology clean (no ghost pill behind arch/heart eyes). */
    face_params_t base = get_preset(MOSS_EXPR_NEUTRAL);
    float eff = 0.25f + 0.75f * intensity;
    face_params_t out = lerp_params(&base, &target, eff);
    if (intensity >= 0.35f) {
        out.eye_fill    = target.eye_fill;
        out.eye_heart_w = target.eye_heart_w;
        out.eye_dizzy_w = target.eye_dizzy_w;
    }
    return out;
}

/* ---- Vector Drawing Primitives ---- */

static void draw_seg(lv_layer_t *layer, float x1, float y1, float x2, float y2,
                     lv_color_t color, int32_t width, lv_opa_t opa)
{
    if (opa < 4 || width < 1) return;
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.p1.x = (lv_value_precise_t)lroundf(x1);
    dsc.p1.y = (lv_value_precise_t)lroundf(y1);
    dsc.p2.x = (lv_value_precise_t)lroundf(x2);
    dsc.p2.y = (lv_value_precise_t)lroundf(y2);
    dsc.color = color;
    dsc.width = width;
    dsc.opa = opa;
    dsc.round_start = 1;
    dsc.round_end = 1;
    lv_draw_line(layer, &dsc);
}

static void draw_quad_bezier(lv_layer_t *layer,
                             float x0, float y0, float cx, float cy, float x1, float y1,
                             int segs, lv_color_t color, int32_t width, lv_opa_t opa)
{
    if (opa < 4 || width < 1) return;
    /* Bake partial opacity into color so overlapping round caps never produce bright bead dots */
    lv_color_t draw_col = color;
    lv_opa_t draw_opa = opa;
    if (opa < 250 && opa >= 48) {
        draw_col = lv_color_mix(color, orb_color_hex(0x161224), opa);
        draw_opa = LV_OPA_COVER;
    }
    float px = x0, py = y0;
    for (int i = 1; i <= segs; i++) {
        float t = (float)i / (float)segs;
        float mt = 1.0f - t;
        float nx = mt * mt * x0 + 2.0f * mt * t * cx + t * t * x1;
        float ny = mt * mt * y0 + 2.0f * mt * t * cy + t * t * y1;
        draw_seg(layer, px, py, nx, ny, draw_col, width, draw_opa);
        px = nx;
        py = ny;
    }
}

static void draw_filled_circle(lv_layer_t *layer, float cx, float cy, float r,
                               lv_color_t color, lv_opa_t opa)
{
    if (opa < 4 || r < 0.8f) return;
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = color;
    dsc.bg_opa = opa;
    dsc.radius = LV_RADIUS_CIRCLE;
    lv_area_t a = {
        .x1 = (int32_t)lroundf(cx - r),
        .y1 = (int32_t)lroundf(cy - r),
        .x2 = (int32_t)lroundf(cx + r),
        .y2 = (int32_t)lroundf(cy + r),
    };
    lv_draw_rect(layer, &dsc, &a);
}

static void draw_filled_pill(lv_layer_t *layer, float cx, float cy, float rx, float ry,
                             lv_color_t color, lv_opa_t opa)
{
    if (opa < 4 || rx < 1.0f || ry < 1.0f) return;
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = color;
    dsc.bg_opa = opa;
    dsc.radius = LV_RADIUS_CIRCLE;
    lv_area_t a = {
        .x1 = (int32_t)lroundf(cx - rx),
        .y1 = (int32_t)lroundf(cy - ry),
        .x2 = (int32_t)lroundf(cx + rx),
        .y2 = (int32_t)lroundf(cy + ry),
    };
    lv_draw_rect(layer, &dsc, &a);
}

static void draw_heart(lv_layer_t *layer, float cx, float cy, float size,
                       lv_color_t color, lv_opa_t opa)
{
    if (opa < 4 || size < 3.0f) return;
    /* Bake translucency into color so lobes + triangle fuse seamlessly with zero overlap seams */
    lv_color_t draw_col = color;
    lv_opa_t draw_opa = opa;
    if (opa < 250 && opa >= 56) {
        draw_col = lv_color_mix(color, orb_color_hex(0x140812), opa);
        draw_opa = LV_OPA_COVER;
    }
    float r = size * 0.54f;
    float lobe_dx = size * 0.46f;
    float lobe_y = cy - size * 0.18f;

    /* Two upper rounded lobes */
    draw_filled_circle(layer, cx - lobe_dx, lobe_y, r, draw_col, draw_opa);
    draw_filled_circle(layer, cx + lobe_dx, lobe_y, r, draw_col, draw_opa);

    /* Lower tapered triangle */
    lv_draw_triangle_dsc_t tri;
    lv_draw_triangle_dsc_init(&tri);
    tri.color = draw_col;
    tri.opa = draw_opa;
    tri.p[0].x = (lv_value_precise_t)lroundf(cx - lobe_dx - r * 0.88f);
    tri.p[0].y = (lv_value_precise_t)lroundf(lobe_y + r * 0.34f);
    tri.p[1].x = (lv_value_precise_t)lroundf(cx + lobe_dx + r * 0.88f);
    tri.p[1].y = (lv_value_precise_t)lroundf(lobe_y + r * 0.34f);
    tri.p[2].x = (lv_value_precise_t)lroundf(cx);
    tri.p[2].y = (lv_value_precise_t)lroundf(cy + size * 1.05f);
    lv_draw_triangle(layer, &tri);

    /* Fill center seam between lobes and triangle */
    draw_filled_circle(layer, cx, cy + size * 0.08f, r * 0.85f, draw_col, draw_opa);
}

static void draw_sparkle(lv_layer_t *layer, float cx, float cy, float r,
                         lv_color_t color, lv_opa_t opa)
{
    if (opa < 4 || r < 2.0f) return;
    float w = r * 0.28f;
    if (w < 2.0f) w = 2.0f;

    /* 4-point star via two crossing diamond triangles */
    lv_draw_triangle_dsc_t tri;
    lv_draw_triangle_dsc_init(&tri);
    tri.color = color;
    tri.opa = opa;

    /* Top & bottom points */
    tri.p[0].x = (lv_value_precise_t)lroundf(cx);
    tri.p[0].y = (lv_value_precise_t)lroundf(cy - r);
    tri.p[1].x = (lv_value_precise_t)lroundf(cx - w);
    tri.p[1].y = (lv_value_precise_t)lroundf(cy);
    tri.p[2].x = (lv_value_precise_t)lroundf(cx + w);
    tri.p[2].y = (lv_value_precise_t)lroundf(cy);
    lv_draw_triangle(layer, &tri);

    tri.p[0].y = (lv_value_precise_t)lroundf(cy + r);
    lv_draw_triangle(layer, &tri);

    /* Left & right points */
    tri.p[0].x = (lv_value_precise_t)lroundf(cx - r);
    tri.p[0].y = (lv_value_precise_t)lroundf(cy);
    tri.p[1].x = (lv_value_precise_t)lroundf(cx);
    tri.p[1].y = (lv_value_precise_t)lroundf(cy - w);
    tri.p[2].x = (lv_value_precise_t)lroundf(cx);
    tri.p[2].y = (lv_value_precise_t)lroundf(cy + w);
    lv_draw_triangle(layer, &tri);

    tri.p[0].x = (lv_value_precise_t)lroundf(cx + r);
    lv_draw_triangle(layer, &tri);
}

static void draw_z_glyph(lv_layer_t *layer, float cx, float cy, float size,
                         lv_color_t color, lv_opa_t opa)
{
    if (opa < 4 || size < 4.0f) return;
    float hw = size * 0.45f;
    float hh = size * 0.50f;
    int32_t w = (int32_t)lroundf(clampf(size * 0.17f, 2.5f, 5.5f));
    draw_seg(layer, cx - hw, cy - hh, cx + hw, cy - hh, color, w, opa);
    draw_seg(layer, cx + hw, cy - hh, cx - hw, cy + hh, color, w, opa);
    draw_seg(layer, cx - hw, cy + hh, cx + hw, cy + hh, color, w, opa);
}

/* ---- Eye Drawing ---- */

static void draw_single_eye(lv_layer_t *layer, float cx, float cy, int side,
                            const face_params_t *p, float blink_scale,
                            float phase_sec, float gaze_dx, float gaze_dy)
{
    lv_color_t white = orb_color_hex(0xFFFFFF);
    float ex = cx + gaze_dx;
    float ey = cy + p->eye_y_ofs + gaze_dy;

    /* 1. Filled pill eye (neutral, sad, angry, surprised, thinking) */
    if (p->eye_fill > 0.03f) {
        /* Squish vertically while morphing out into arched/heart/dizzy eyes for a fluid transition */
        float fill_vis = p->eye_fill * p->eye_fill;
        lv_opa_t fill_opa = opa_f(fill_vis);
        float rx = p->eye_w;
        float ry = lerpf(5.0f, p->eye_h, p->eye_fill) * blink_scale;
        if (ry < 3.0f) ry = 3.0f;

        draw_filled_pill(layer, ex, ey, rx, ry, white, fill_opa);

        /* Subtle glossy catchlight shimmer on open pill eyes */
        if (ry > 15.0f && p->eye_fill > 0.75f) {
            float hl_x = ex - rx * 0.28f + gaze_dx * 0.15f;
            float hl_y = ey - ry * 0.32f + gaze_dy * 0.15f;
            draw_filled_circle(layer, hl_x, hl_y, 3.2f, orb_color_hex(0xD8F3FF),
                               opa_f(p->eye_fill * 0.45f));
        }
    }

    /* 2. Curved arch eye (happy '^ ^', sleepy / sleeping 'u u') */
    float arch_w = fabsf(p->eye_arch);
    if (arch_w > 0.04f) {
        float ew = p->eye_w;
        float arch_h = p->eye_arch * (p->eye_arch > 0.0f ? 32.0f : 22.0f);
        float base_y = ey + (p->eye_arch > 0.0f ? 9.0f : -6.0f);
        lv_opa_t a_opa = opa_f(clampf(arch_w * 1.25f, 0.0f, 1.0f));
        int32_t sw = (p->eye_arch > 0.0f) ? 11 : 9;

        draw_quad_bezier(layer,
                         ex - ew, base_y,
                         ex,      base_y - arch_h,
                         ex + ew, base_y,
                         10, white, sw, a_opa);

        /* Subtle sleeping lash accents on sleepy / sleeping eyes */
        if (p->eye_arch < -0.5f) {
            float lash_opa = clampf((-p->eye_arch - 0.5f) * 2.0f, 0.0f, 1.0f) * 0.75f;
            float ox = (side < 0) ? (ex - ew + 3.0f) : (ex + ew - 3.0f);
            float dx = (side < 0) ? -6.0f : 6.0f;
            draw_seg(layer, ox, base_y + 2.0f, ox + dx, base_y + 7.0f,
                     white, 5, opa_f(lash_opa));
        }
    }

    /* 3. Heart-shaped eyes (love) */
    if (p->eye_heart_w > 0.03f) {
        float beat = 1.0f + 0.08f * powf(0.5f + 0.5f * sinf(phase_sec * 5.2f), 4.0f);
        float h_sz = 23.0f * p->eye_heart_w * beat;
        /* Soft outer rose halo + bright luminous pink-white heart */
        draw_heart(layer, ex, ey - 2.0f, h_sz + 3.0f,
                   orb_color_hex(0xFF6BA8), opa_f(p->eye_heart_w * 0.55f));
        draw_heart(layer, ex, ey - 2.0f, h_sz,
                   orb_color_hex(0xFFE4F0), opa_f(p->eye_heart_w));
        /* Cute glossy white catchlight on left upper lobe */
        draw_filled_circle(layer, ex - h_sz * 0.36f, ey - h_sz * 0.24f,
                           3.6f * p->eye_heart_w, white, opa_f(p->eye_heart_w * 0.90f));
    }

    /* 4. Spinning spiral eyes (dizzy) */
    if (p->eye_dizzy_w > 0.03f) {
        lv_opa_t d_opa = opa_f(p->eye_dizzy_w);
        float dir = (side < 0) ? 1.0f : -1.0f;
        float spin = phase_sec * 6.5f * dir;
        const int steps = 22;
        const float max_r = 25.0f * (0.5f + 0.5f * p->eye_dizzy_w);
        const float turns = 2.15f * 2.0f * (float)M_PI;

        float px = ex, py = ey;
        for (int i = 1; i <= steps; i++) {
            float u = (float)i / (float)steps;
            float r = 2.0f + u * (max_r - 2.0f);
            float ang = spin + u * turns * dir;
            float nx = ex + cosf(ang) * r;
            float ny = ey + sinf(ang) * r;
            draw_seg(layer, px, py, nx, ny, white, 5, d_opa);
            px = nx;
            py = ny;
        }
    }
}

/* ---- Eyebrows ---- */

static void draw_brows(lv_layer_t *layer, float cx, float eye_base_y,
                       const face_params_t *p, float gaze_dx, float gaze_dy)
{
    if (p->brow_opa < 0.03f) return;
    lv_color_t white = orb_color_hex(0xFFFFFF);
    lv_opa_t opa = opa_f(p->brow_opa);

    for (int side = -1; side <= 1; side += 2) {
        float bx = cx + (float)side * p->eye_spacing + gaze_dx * 0.45f;
        float asym_y = (side > 0) ? -p->brow_asym : (p->brow_asym * 0.20f);
        float by = eye_base_y + p->eye_y_ofs + p->brow_y + asym_y + gaze_dy * 0.35f;

        float hw = 22.0f;
        /* tilt > 0 -> inner corner down (\ / angry); tilt < 0 -> outer corner down (/ \ sad) */
        float inner_dy = p->brow_tilt * 0.50f;
        float outer_dy = -p->brow_tilt * 0.45f;

        float x_l = bx - hw;
        float x_r = bx + hw;
        float y_l = by + ((side < 0) ? outer_dy : inner_dy);
        float y_r = by + ((side < 0) ? inner_dy : outer_dy);
        float mid_y = 0.5f * (y_l + y_r) - p->brow_arch;

        draw_quad_bezier(layer, x_l, y_l, bx, mid_y, x_r, y_r, 8, white, 8, opa);
    }
}

/* ---- Mouth (Parametric Emotion + Live Speaking Modulation) ---- */

static void draw_mouth(lv_layer_t *layer, float cx, float base_my,
                       const face_params_t *p, float spk_level,
                       orb_moss_state_t conv_state, float phase_sec,
                       float gaze_dx, float gaze_dy)
{
    lv_color_t white = orb_color_hex(0xFFFFFF);
    float mx = cx + p->mouth_x_ofs + gaze_dx * 0.30f;
    float my = base_my + p->mouth_y_ofs + gaze_dy * 0.25f;

    /* Speaking dynamically opens and closes the mouth according to speaker volume */
    float spk_open = 0.0f;
    if (conv_state == ORB_MOSS_STATE_SPEAKING) {
        spk_open = clampf(spk_level * 1.15f, 0.0f, 1.0f);
    }
    float total_open = fmaxf(p->mouth_open, spk_open);

    /* Case A: Speaking dynamic open mouth (cute rounded D / oval with subtle rose interior) */
    if (conv_state == ORB_MOSS_STATE_SPEAKING && spk_open > 0.14f) {
        float mw = fmaxf(p->mouth_w * 0.78f, 22.0f) * (0.88f + 0.18f * spk_open);
        float mh = 12.0f + 22.0f * spk_open;

        /* Soft dark berry interior + crisp thick white outline */
        lv_draw_rect_dsc_t dsc;
        lv_draw_rect_dsc_init(&dsc);
        dsc.bg_color = orb_color_hex(0x3B1228);
        dsc.bg_opa = LV_OPA_COVER;
        dsc.border_color = white;
        dsc.border_width = 7;
        dsc.border_opa = LV_OPA_COVER;
        dsc.radius = LV_RADIUS_CIRCLE;

        lv_area_t a = {
            .x1 = (int32_t)lroundf(mx - mw),
            .y1 = (int32_t)lroundf(my - mh * 0.40f),
            .x2 = (int32_t)lroundf(mx + mw),
            .y2 = (int32_t)lroundf(my + mh * 0.85f),
        };
        lv_draw_rect(layer, &dsc, &a);

        /* Cute rosy tongue hint inside when speaking loudly */
        if (spk_open > 0.36f) {
            float t_rx = mw * 0.48f;
            float t_ry = mh * 0.24f;
            draw_filled_pill(layer, mx, my + mh * 0.48f, t_rx, t_ry,
                             orb_color_hex(0xFF7AA8), opa_f((spk_open - 0.28f) * 1.35f));
        }
        return;
    }

    /* Case B: Static open O-mouth (surprised / sleepy yawn / dizzy) */
    if (total_open > 0.25f) {
        float yawn_pulse = (p->eye_arch < -0.3f) ? (0.92f + 0.14f * sinf(phase_sec * 1.8f)) : 1.0f;
        float rx = p->mouth_w * (0.82f + 0.20f * total_open);
        float ry = (9.5f + 13.5f * total_open) * yawn_pulse;

        lv_draw_rect_dsc_t dsc;
        lv_draw_rect_dsc_init(&dsc);
        dsc.bg_color = orb_color_hex(0x281020);
        dsc.bg_opa = opa_f(total_open * 0.90f);
        dsc.border_color = white;
        dsc.border_width = 7;
        dsc.border_opa = LV_OPA_COVER;
        dsc.radius = LV_RADIUS_CIRCLE;

        lv_area_t a = {
            .x1 = (int32_t)lroundf(mx - rx),
            .y1 = (int32_t)lroundf(my - ry * 0.72f),
            .x2 = (int32_t)lroundf(mx + rx),
            .y2 = (int32_t)lroundf(my + ry * 0.92f),
        };
        lv_draw_rect(layer, &dsc, &a);
        return;
    }

    /* Case C: Cute cat/blissful ':3' / 'w' mouth (love) */
    if (p->mouth_cat_w > 0.35f) {
        float mw = p->mouth_w;
        float dip = 16.0f * p->mouth_cat_w;
        lv_opa_t opa = LV_OPA_COVER;
        draw_quad_bezier(layer,
                         mx - mw,        my - 3.0f,
                         mx - mw * 0.5f, my + dip,
                         mx,             my - 1.0f,
                         8, white, 8, opa);
        draw_quad_bezier(layer,
                         mx,             my - 1.0f,
                         mx + mw * 0.5f, my + dip,
                         mx + mw,        my - 3.0f,
                         8, white, 8, opa);
        return;
    }

    /* Case D: Standard continuous smile / flat / frown / wavy line */
    float mw = p->mouth_w;
    float curve_px = p->mouth_curve * 26.0f;
    float y_end = my - curve_px * 0.28f;
    float y_mid = my + curve_px * 0.78f;

    if (p->mouth_wave > 0.15f) {
        const int segs = 12;
        float px = mx - mw;
        float py = y_end;
        for (int i = 1; i <= segs; i++) {
            float t = (float)i / (float)segs;
            float mt = 1.0f - t;
            float nx = mx - mw + 2.0f * mw * t;
            float ny = mt * mt * y_end + 2.0f * mt * t * y_mid + t * t * y_end;
            float env = sinf(t * (float)M_PI);
            ny += sinf(t * 12.56637f + phase_sec * 4.0f) * 3.8f * p->mouth_wave * env;
            draw_seg(layer, px, py, nx, ny, white, 8, LV_OPA_COVER);
            px = nx;
            py = ny;
        }
    } else {
        draw_quad_bezier(layer,
                         mx - mw, y_end,
                         mx,      y_mid,
                         mx + mw, y_end,
                         12, white, 9, LV_OPA_COVER);
    }
}

/* ---- Deco Symbols (Per-Emotion Cute Accents) ---- */

static void draw_deco_for_expr(lv_layer_t *layer, moss_expr_t expr, float alpha,
                               float cx, float eye_y, float phase_sec, float intensity)
{
    if (alpha < 0.03f) return;
    float amp = 0.45f + 0.55f * clampf(intensity, 0.0f, 1.0f);
    alpha *= amp;

    switch (expr) {
        case MOSS_EXPR_HAPPY: {
            /* Two twinkling 4-point sparkles flanking the temples */
            float tw1 = 0.72f + 0.28f * sinf(phase_sec * 4.5f);
            float tw2 = 0.72f + 0.28f * cosf(phase_sec * 4.5f + 1.1f);
            draw_sparkle(layer, cx + 114.0f, eye_y - 36.0f, 13.0f * tw1,
                         orb_color_hex(0xFFE89E), opa_f(alpha * tw1));
            draw_sparkle(layer, cx - 114.0f, eye_y - 26.0f, 9.5f * tw2,
                         orb_color_hex(0xFFB8DC), opa_f(alpha * 0.85f * tw2));
            break;
        }

        case MOSS_EXPR_SAD: {
            /* Animated glistening sky-blue teardrop sliding down below right eye */
            float cycle = fmodf(phase_sec * 0.55f, 1.0f);
            float drop_y = eye_y + 34.0f + cycle * 26.0f;
            float drop_x = cx + 82.0f;
            float drop_a = alpha * smoothstepf(0.0f, 0.18f, cycle) * (1.0f - smoothstepf(0.75f, 1.0f, cycle));
            if (drop_a < 0.22f) drop_a = alpha * 0.82f; /* Keep teardrop always clearly visible */
            float r = 7.5f;
            lv_color_t tear_c = orb_color_hex(0x68C8FF);
            draw_filled_circle(layer, drop_x, drop_y + 4.0f, r, tear_c, opa_f(drop_a));
            lv_draw_triangle_dsc_t tri;
            lv_draw_triangle_dsc_init(&tri);
            tri.color = tear_c;
            tri.opa = opa_f(drop_a);
            tri.p[0].x = (lv_value_precise_t)lroundf(drop_x - r * 0.90f);
            tri.p[0].y = (lv_value_precise_t)lroundf(drop_y + 2.0f);
            tri.p[1].x = (lv_value_precise_t)lroundf(drop_x + r * 0.90f);
            tri.p[1].y = (lv_value_precise_t)lroundf(drop_y + 2.0f);
            tri.p[2].x = (lv_value_precise_t)lroundf(drop_x);
            tri.p[2].y = (lv_value_precise_t)lroundf(drop_y - 11.0f);
            lv_draw_triangle(layer, &tri);
            draw_filled_circle(layer, drop_x - 2.5f, drop_y + 2.5f, 2.2f,
                               orb_color_hex(0xE0F6FF), opa_f(drop_a));
            break;
        }

        case MOSS_EXPR_ANGRY: {
            /* Classic anime pulsing anger vein mark (4 curved corners) at upper-right temple */
            float pulse = 0.92f + 0.14f * sinf(phase_sec * 8.0f);
            float ax = cx + 108.0f;
            float ay = eye_y - 46.0f;
            float d = 14.0f * pulse;
            float g = 4.5f * pulse;
            lv_color_t red = orb_color_hex(0xFF5A6E);
            lv_opa_t a = opa_f(alpha);
            /* 4 quadrant curved brackets */
            draw_quad_bezier(layer, ax - d, ay - g, ax - g, ay - g, ax - g, ay - d, 5, red, 4, a);
            draw_quad_bezier(layer, ax + g, ay - d, ax + g, ay - g, ax + d, ay - g, 5, red, 4, a);
            draw_quad_bezier(layer, ax - d, ay + g, ax - g, ay + g, ax - g, ay + d, 5, red, 4, a);
            draw_quad_bezier(layer, ax + g, ay + d, ax + g, ay + g, ax + d, ay + g, 5, red, 4, a);
            break;
        }

        case MOSS_EXPR_SURPRISED: {
            /* Exclamation mark '!' + two surprise burst rays at upper-right */
            float bob = -2.0f * fabsf(sinf(phase_sec * 5.0f));
            float ex = cx + 114.0f;
            float ey = eye_y - 44.0f + bob;
            lv_color_t col = orb_color_hex(0x7EEFFF);
            lv_opa_t a = opa_f(alpha);
            draw_seg(layer, ex, ey - 14.0f, ex, ey + 6.0f, col, 6, a);
            draw_filled_circle(layer, ex, ey + 17.0f, 3.6f, col, a);
            /* Subtle radiating accent ticks */
            draw_seg(layer, ex + 14.0f, ey - 10.0f, ex + 22.0f, ey - 16.0f,
                     orb_color_hex(0xFFE082), 4, opa_f(alpha * 0.80f));
            draw_seg(layer, ex + 16.0f, ey + 4.0f, ex + 25.0f, ey + 5.0f,
                     orb_color_hex(0xFFE082), 4, opa_f(alpha * 0.70f));
            break;
        }

        case MOSS_EXPR_THINKING: {
            /* Floating question mark '?' gently bobbing at upper-right */
            float bob = 4.0f * sinf(phase_sec * 2.6f);
            float qx = cx + 112.0f;
            float qy = eye_y - 42.0f + bob;
            lv_color_t col = orb_color_hex(0xD8B4FE);
            lv_opa_t a = opa_f(alpha);

            /* Question mark top curve (arc) */
            lv_draw_arc_dsc_t arc;
            lv_draw_arc_dsc_init(&arc);
            arc.center.x = (int32_t)lroundf(qx);
            arc.center.y = (int32_t)lroundf(qy - 6.0f);
            arc.radius = 11;
            arc.width = 5;
            arc.start_angle = 195;
            arc.end_angle = 85;
            arc.color = col;
            arc.opa = a;
            arc.rounded = 1;
            lv_draw_arc(layer, &arc);

            draw_seg(layer, qx, qy + 5.0f, qx, qy + 11.0f, col, 5, a);
            draw_filled_circle(layer, qx, qy + 20.0f, 3.3f, col, a);
            break;
        }

        case MOSS_EXPR_SLEEPY: {
            /* Soft floating 'z' and 'Z' drifting gently upward */
            float t1 = fmodf(phase_sec * 0.38f, 1.0f);
            float t2 = fmodf(phase_sec * 0.38f + 0.5f, 1.0f);
            lv_color_t c = orb_color_hex(0xA5B4FC);

            float a1 = alpha * (1.0f - smoothstepf(0.72f, 1.0f, t1)) * (0.4f + 0.6f * smoothstepf(0.0f, 0.2f, t1));
            float a2 = alpha * (1.0f - smoothstepf(0.72f, 1.0f, t2)) * (0.4f + 0.6f * smoothstepf(0.0f, 0.2f, t2));
            draw_z_glyph(layer, cx + 98.0f + t1 * 18.0f, eye_y - 16.0f - t1 * 38.0f,
                         13.0f + t1 * 7.0f, c, opa_f(a1));
            draw_z_glyph(layer, cx + 110.0f + t2 * 16.0f, eye_y - 24.0f - t2 * 36.0f,
                         16.0f + t2 * 8.0f, c, opa_f(a2 * 0.85f));
            break;
        }

        case MOSS_EXPR_LOVE: {
            /* Floating mini hearts drifting gently up on left & right */
            float f1 = fmodf(phase_sec * 0.45f, 1.0f);
            float f2 = fmodf(phase_sec * 0.45f + 0.48f, 1.0f);
            float a1 = alpha * (0.55f + 0.45f * sinf(f1 * (float)M_PI));
            float a2 = alpha * (0.55f + 0.45f * sinf(f2 * (float)M_PI));
            draw_heart(layer,
                       cx + 108.0f + 6.0f * sinf(phase_sec * 2.5f),
                       eye_y - 22.0f - f1 * 28.0f,
                       10.5f, orb_color_hex(0xFF7EB3), opa_f(a1));
            draw_heart(layer,
                       cx - 108.0f - 5.0f * cosf(phase_sec * 2.2f),
                       eye_y - 16.0f - f2 * 24.0f,
                       8.5f, orb_color_hex(0xFFB3D9), opa_f(a2 * 0.90f));
            break;
        }

        case MOSS_EXPR_DIZZY: {
            /* 3 golden stars orbiting above forehead */
            lv_color_t gold = orb_color_hex(0xFDE047);
            for (int i = 0; i < 3; i++) {
                float ang = phase_sec * 3.4f + (float)i * (2.0f * (float)M_PI / 3.0f);
                float sx = cx + cosf(ang) * 76.0f;
                float sy = eye_y - 54.0f + sinf(ang) * 14.0f;
                float depth = 0.65f + 0.35f * sinf(ang);
                draw_sparkle(layer, sx, sy, 11.0f * depth, gold, opa_f(alpha * depth));
            }
            break;
        }

        case MOSS_EXPR_SLEEPING: {
            /* Three cascading 'Z z z' rising peacefully in sleep mode */
            lv_color_t c = orb_color_hex(0x818CF8);
            for (int i = 0; i < 3; i++) {
                float u = fmodf(phase_sec * 0.30f + (float)i * 0.333f, 1.0f);
                float zx = cx + 82.0f + u * 38.0f + 5.0f * sinf(u * 6.28f);
                float zy = eye_y - 8.0f - u * 54.0f;
                float sz = 11.0f + u * 13.0f;
                float za = alpha * smoothstepf(0.0f, 0.16f, u) * (1.0f - smoothstepf(0.76f, 1.0f, u));
                if (i == 1 && za < 0.35f) za = alpha * 0.70f;
                draw_z_glyph(layer, zx, zy, sz, c, opa_f(za));
            }
            break;
        }

        case MOSS_EXPR_NEUTRAL:
        default:
            break;
    }
}

/* ---- Conversation Indicators Inside Face Widget (Thinking Dots / Speaking Wave) ---- */

static void draw_state_indicator(lv_layer_t *layer, const moss_face_ctx_t *ctx, float cx, float y)
{
    if (ctx->curr_expr == MOSS_EXPR_SLEEPING || ctx->curr_expr == MOSS_EXPR_DIZZY) {
        return;
    }

    float t = (float)ctx->elapsed_ms * 0.001f;

    if (ctx->conv_state == ORB_MOSS_STATE_THINKING) {
        /* 3 luminous bouncing thinking dots */
        lv_color_t dot_c = orb_color_hex(0xE9D5FF);
        for (int i = 0; i < 3; i++) {
            float dx = (float)(i - 1) * 24.0f;
            float phase = t * 5.2f - (float)i * 0.95f;
            float bounce = fmaxf(0.0f, sinf(phase));
            float dy = -bounce * 9.0f;
            float r = 4.8f + bounce * 2.2f;
            lv_opa_t opa = opa_f(0.45f + 0.55f * bounce);
            draw_filled_circle(layer, cx + dx, y + dy, r, dot_c, opa);
        }
    } else if (ctx->conv_state == ORB_MOSS_STATE_SPEAKING) {
        /* 5 sleek voice wave bars matching concept Card 2, reactive to speaker level */
        static const float weights[5] = {0.48f, 0.82f, 1.00f, 0.78f, 0.46f};
        lv_color_t bar_c = orb_color_hex(0xFFFFFF);
        float spk = clampf(ctx->spk_smooth, 0.12f, 1.0f);
        for (int i = 0; i < 5; i++) {
            float bx = cx + (float)(i - 2) * 14.0f;
            float mod = 0.60f + 0.40f * sinf(t * 9.5f + (float)i * 1.05f);
            float bh = 4.0f + 15.0f * spk * weights[i] * mod;
            draw_filled_pill(layer, bx, y, 3.0f, bh, bar_c, opa_f(0.75f + 0.25f * spk));
        }
    } else if (ctx->conv_state == ORB_MOSS_STATE_LISTENING) {
        /* Subtle 5-bar cyan listening equalizer pulse */
        static const float weights[5] = {0.42f, 0.78f, 1.00f, 0.78f, 0.42f};
        lv_color_t bar_c = orb_color_hex(0x5CE1FF);
        float mic = clampf(ctx->mic_smooth, 0.08f, 1.0f);
        for (int i = 0; i < 5; i++) {
            float bx = cx + (float)(i - 2) * 13.0f;
            float mod = 0.62f + 0.38f * sinf(t * 8.0f + (float)i * 0.90f);
            float bh = 3.0f + 12.0f * mic * weights[i] * mod;
            draw_filled_pill(layer, bx, y, 2.8f, bh, bar_c, opa_f(0.55f + 0.40f * mic));
        }
    }
}

/* ---- LVGL Draw Event Callbacks ---- */

static void face_draw_cb(lv_event_t *e)
{
    moss_face_ctx_t *ctx = (moss_face_ctx_t *)lv_event_get_user_data(e);
    if (!ctx) return;

    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t coords;
    lv_obj_get_coords(ctx->face_obj, &coords);

    const float ox = (float)coords.x1;
    const float oy = (float)coords.y1;
    const float phase_sec = (float)ctx->elapsed_ms * 0.001f;
    const face_params_t *p = &ctx->cur_p;

    /* Per-emotion idle motion offset */
    float idle_dx = 0.0f;
    float idle_dy = 0.0f;
    float amp = 0.35f + 0.65f * ctx->target_intensity;

    switch (ctx->curr_expr) {
        case MOSS_EXPR_HAPPY:
            /* Cheerful elastic vertical bounce */
            idle_dy = -fabsf(sinf(phase_sec * 3.8f)) * 9.0f * amp;
            break;
        case MOSS_EXPR_SAD:
            /* Slow heavy sigh droop */
            idle_dy = 5.0f * sinf(phase_sec * 1.4f) * amp;
            break;
        case MOSS_EXPR_ANGRY:
            /* Taut micro-tremor */
            idle_dx = sinf(phase_sec * 26.0f) * 2.2f * amp;
            idle_dy = cosf(phase_sec * 19.0f) * 1.2f * amp;
            break;
        case MOSS_EXPR_SURPRISED:
            /* Energetic subtle recoil bounce */
            idle_dy = -sinf(phase_sec * 5.0f) * 3.5f * amp;
            break;
        case MOSS_EXPR_THINKING:
            /* Slow contemplative sway */
            idle_dx = sinf(phase_sec * 1.6f) * 4.5f * amp;
            idle_dy = cosf(phase_sec * 1.2f) * 2.5f * amp;
            break;
        case MOSS_EXPR_SLEEPY:
            /* Slow heavy breathing */
            idle_dy = sinf(phase_sec * 1.25f) * 6.0f * amp;
            break;
        case MOSS_EXPR_LOVE: {
            /* Warm double-pulse heartbeat */
            float hb = powf(0.5f + 0.5f * sinf(phase_sec * 4.2f), 6.0f);
            idle_dy = -hb * 6.5f * amp;
            break;
        }
        case MOSS_EXPR_DIZZY:
            /* Wobbling circular orbit */
            idle_dx = cosf(phase_sec * 5.8f) * 7.5f;
            idle_dy = sinf(phase_sec * 5.8f) * 5.5f;
            break;
        case MOSS_EXPR_SLEEPING:
            /* Deep slow tranquil breathing */
            idle_dy = sinf(phase_sec * 1.1f) * 5.0f;
            break;
        case MOSS_EXPR_NEUTRAL:
        default:
            idle_dy = sinf(phase_sec * 1.9f) * 3.0f;
            break;
    }

    const float cx = ox + (float)LOCAL_CX + idle_dx;
    const float eye_base_y = oy + (float)LOCAL_EYE_Y + idle_dy;
    const float cheek_base_y = oy + (float)LOCAL_CHEEK_Y + idle_dy;
    const float mouth_base_y = oy + (float)LOCAL_MOUTH_Y + idle_dy;

    /* Combine IMU tilt gaze + emotion baseline gaze bias */
    float gaze_dx = (ctx->gaze_x + p->gaze_bias_x) * 14.0f;
    float gaze_dy = (ctx->gaze_y + p->gaze_bias_y) * 10.0f;
    gaze_dx = clampf(gaze_dx, -18.0f, 18.0f);
    gaze_dy = clampf(gaze_dy, -13.0f, 13.0f);

    /* Natural periodic blink on filled-eye emotions */
    float blink_scale = 1.0f;
    if (ctx->blinking && p->eye_fill > 0.5f) {
        float bt = (float)ctx->blink_elapsed_ms / 150.0f;
        float close = sinf(clampf(bt, 0.0f, 1.0f) * (float)M_PI);
        blink_scale = 1.0f - 0.88f * close;
    }

    /* 1. Soft rosy blush cheeks */
    if (p->cheek_opa > 0.03f) {
        lv_color_t cheek_c = rgb_f_to_lv(p->cheek_r, p->cheek_g, p->cheek_b);
        lv_opa_t cheek_a = opa_f(p->cheek_opa * 0.78f);
        float c_dx = p->eye_spacing + 42.0f;
        draw_filled_pill(layer, cx - c_dx + gaze_dx * 0.25f, cheek_base_y + gaze_dy * 0.20f,
                         p->cheek_rx, p->cheek_ry, cheek_c, cheek_a);
        draw_filled_pill(layer, cx + c_dx + gaze_dx * 0.25f, cheek_base_y + gaze_dy * 0.20f,
                         p->cheek_rx, p->cheek_ry, cheek_c, cheek_a);
    }

    /* 2. Left & Right Eyes */
    draw_single_eye(layer, cx - p->eye_spacing, eye_base_y, -1, p, blink_scale, phase_sec, gaze_dx, gaze_dy);
    draw_single_eye(layer, cx + p->eye_spacing, eye_base_y, +1, p, blink_scale, phase_sec, gaze_dx, gaze_dy);

    /* 3. Eyebrows */
    draw_brows(layer, cx, eye_base_y, p, gaze_dx, gaze_dy);

    /* 4. Mouth (with live speaking volume reactivity) */
    draw_mouth(layer, cx, mouth_base_y, p, ctx->spk_smooth, ctx->conv_state, phase_sec, gaze_dx, gaze_dy);

    /* 5. Per-emotion deco symbols (crossfade smoothly during emotion transitions) */
    if (ctx->in_transition && ctx->trans_dur_ms > 0) {
        float u = clampf((float)ctx->trans_elapsed_ms / (float)ctx->trans_dur_ms, 0.0f, 1.0f);
        if (ctx->prev_expr != ctx->curr_expr) {
            draw_deco_for_expr(layer, ctx->prev_expr, 1.0f - u, cx, eye_base_y, phase_sec, ctx->target_intensity);
            draw_deco_for_expr(layer, ctx->curr_expr, u,        cx, eye_base_y, phase_sec, ctx->target_intensity);
        } else {
            draw_deco_for_expr(layer, ctx->curr_expr, 1.0f, cx, eye_base_y, phase_sec, ctx->target_intensity);
        }
    } else {
        draw_deco_for_expr(layer, ctx->curr_expr, 1.0f, cx, eye_base_y, phase_sec, ctx->target_intensity);
    }

    /* 6. Conversation state indicator (thinking dots / voice wave bars) */
    draw_state_indicator(layer, ctx, ox + (float)LOCAL_CX, oy + (float)LOCAL_STATUS_Y);
}

static void rim_draw_cb(lv_event_t *e)
{
    moss_face_ctx_t *ctx = (moss_face_ctx_t *)lv_event_get_user_data(e);
    if (!ctx) return;
    if (ctx->curr_expr == MOSS_EXPR_SLEEPING) return;

    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t coords;
    lv_obj_get_coords(ctx->rim_obj, &coords);

    const int32_t cx = (coords.x1 + coords.x2) / 2;
    const int32_t cy = (coords.y1 + coords.y2) / 2;
    const float t = (float)ctx->elapsed_ms * 0.001f;

    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.center.x = cx;
    arc.center.y = cy;
    arc.rounded = 1;

    if (ctx->curr_expr == MOSS_EXPR_DIZZY) {
        /* Golden dizzy accent rim while shaken */
        float pulse = 0.5f + 0.5f * sinf(t * 7.0f);
        arc.radius = RIM_RADIUS;
        arc.width = 5;
        arc.start_angle = 0;
        arc.end_angle = 360;
        arc.color = orb_color_hex(0xFACC15);
        arc.opa = opa_f(0.32f + 0.30f * pulse);
        lv_draw_arc(layer, &arc);
        return;
    }

    switch (ctx->conv_state) {
        case ORB_MOSS_STATE_CONNECTING: {
            /* Sleek orbiting cyan-violet connection arc */
            int32_t head = (int32_t)lroundf(fmodf(t * 260.0f, 360.0f));
            arc.radius = RIM_RADIUS;
            arc.width = 5;
            arc.start_angle = 0;
            arc.end_angle = 360;
            arc.color = orb_color_hex(0x7C5CFF);
            arc.opa = 42;
            lv_draw_arc(layer, &arc);

            arc.width = 6;
            arc.start_angle = head;
            arc.end_angle = (head + 95) % 360;
            arc.color = orb_color_hex(0x2FD3FF);
            arc.opa = 230;
            lv_draw_arc(layer, &arc);
            break;
        }

        case ORB_MOSS_STATE_LISTENING: {
            /* Outer ring reacts dynamically to microphone volume */
            float mic = clampf(ctx->mic_smooth, 0.0f, 1.0f);
            float breath = 0.5f + 0.5f * sinf(t * 3.8f);

            /* Outer soft luminous halo ring */
            arc.radius = RIM_RADIUS + 2;
            arc.width = 6 + (int32_t)lroundf(mic * 12.0f + breath * 2.0f);
            arc.start_angle = 0;
            arc.end_angle = 360;
            arc.color = orb_color_hex(0x2FD3FF);
            arc.opa = opa_f(0.24f + 0.42f * mic + 0.08f * breath);
            lv_draw_arc(layer, &arc);

            /* Crisp inner bright cyan-mint core ring */
            arc.radius = RIM_RADIUS;
            arc.width = 4 + (int32_t)lroundf(mic * 5.0f);
            arc.color = rgb_f_to_lv(
                lerpf(0.18f, 0.49f, mic),
                lerpf(0.83f, 1.00f, mic),
                lerpf(1.00f, 0.78f, mic)
            );
            arc.opa = opa_f(0.55f + 0.45f * mic);
            lv_draw_arc(layer, &arc);

            /* Subtle animated directional acoustic accents when mic is active */
            if (mic > 0.22f) {
                int32_t sweep = (int32_t)lroundf(28.0f + mic * 68.0f);
                int32_t spin = (int32_t)lroundf(fmodf(t * 70.0f, 360.0f));
                arc.radius = RIM_RADIUS - 7 - (int32_t)lroundf(mic * 5.0f);
                arc.width = 3;
                arc.color = orb_color_hex(0x7CFFB2);
                arc.opa = opa_f((mic - 0.18f) * 0.95f);
                arc.start_angle = spin;
                arc.end_angle = (spin + sweep) % 360;
                lv_draw_arc(layer, &arc);

                arc.start_angle = (spin + 180) % 360;
                arc.end_angle = (spin + 180 + sweep) % 360;
                lv_draw_arc(layer, &arc);
            }
            break;
        }

        case ORB_MOSS_STATE_THINKING: {
            float pulse = 0.5f + 0.5f * sinf(t * 3.0f);
            arc.radius = RIM_RADIUS;
            arc.width = 4;
            arc.start_angle = 0;
            arc.end_angle = 360;
            arc.color = orb_color_hex(0xA78BFA);
            arc.opa = opa_f(0.22f + 0.26f * pulse);
            lv_draw_arc(layer, &arc);

            int32_t pos = (int32_t)lroundf(fmodf(t * 140.0f, 360.0f));
            arc.width = 5;
            arc.start_angle = pos;
            arc.end_angle = (pos + 42) % 360;
            arc.color = orb_color_hex(0xDDD6FE);
            arc.opa = 190;
            lv_draw_arc(layer, &arc);
            break;
        }

        case ORB_MOSS_STATE_SPEAKING: {
            /* Subtle emotion-tinted rim pulse echoing bot voice */
            float spk = clampf(ctx->spk_smooth, 0.0f, 1.0f);
            arc.radius = RIM_RADIUS;
            arc.width = 4 + (int32_t)lroundf(spk * 4.0f);
            arc.start_angle = 0;
            arc.end_angle = 360;
            arc.color = rgb_f_to_lv(ctx->cur_p.glow_r, ctx->cur_p.glow_g, ctx->cur_p.glow_b);
            arc.opa = opa_f(0.24f + 0.36f * spk);
            lv_draw_arc(layer, &arc);
            break;
        }

        case ORB_MOSS_STATE_ERROR: {
            arc.radius = RIM_RADIUS;
            arc.width = 5;
            arc.start_angle = 0;
            arc.end_angle = 360;
            arc.color = orb_color_hex(0xFF4D5E);
            arc.opa = 165;
            lv_draw_arc(layer, &arc);
            break;
        }

        case ORB_MOSS_STATE_IDLE:
        default:
            break;
    }
}

/* Invalidate 8 tight boxes covering 100% of the circular rim (r=204..233) while skipping the center */
static void invalidate_rim_edges(lv_obj_t *rim_obj)
{
    if (!rim_obj || lv_obj_has_flag(rim_obj, LV_OBJ_FLAG_HIDDEN)) return;
    static const lv_area_t k_rim_boxes[8] = {
        {102,   0, 364,  58},
        {102, 408, 364, 465},
        {  0, 102,  58, 364},
        {408, 102, 465, 364},
        { 20,  20, 126, 126},
        {340,  20, 446, 126},
        { 20, 340, 126, 446},
        {340, 340, 446, 446},
    };
    for (int i = 0; i < 8; i++) {
        lv_obj_invalidate_area(rim_obj, &k_rim_boxes[i]);
    }
}

static void sync_glow_style(moss_face_ctx_t *ctx, bool force)
{
    if (!ctx || !ctx->glow_img) return;
    uint8_t r = (uint8_t)lroundf(clampf(ctx->cur_p.glow_r, 0.0f, 1.0f) * 255.0f);
    uint8_t g = (uint8_t)lroundf(clampf(ctx->cur_p.glow_g, 0.0f, 1.0f) * 255.0f);
    uint8_t b = (uint8_t)lroundf(clampf(ctx->cur_p.glow_b, 0.0f, 1.0f) * 255.0f);
    uint8_t a = (uint8_t)lroundf(clampf(ctx->cur_p.glow_opa, 0.0f, 1.0f) * 255.0f);

    if (!force &&
        abs((int)r - (int)ctx->last_glow_r) < 3 &&
        abs((int)g - (int)ctx->last_glow_g) < 3 &&
        abs((int)b - (int)ctx->last_glow_b) < 3 &&
        abs((int)a - (int)ctx->last_glow_opa) < 3) {
        return;
    }

    ctx->last_glow_r = r;
    ctx->last_glow_g = g;
    ctx->last_glow_b = b;
    ctx->last_glow_opa = a;

    lv_obj_set_style_image_recolor(ctx->glow_img, lv_color_make(r, g, b), 0);
    lv_obj_set_style_image_recolor_opa(ctx->glow_img, 232, 0);
    lv_obj_set_style_image_opa(ctx->glow_img, a, 0);
}

/* ---- Public Face API ---- */

moss_face_ctx_t *orb_moss_face_create(lv_obj_t *parent)
{
    if (!orb_moss_face_assets_init()) {
        return NULL;
    }

    moss_face_ctx_t *ctx = (moss_face_ctx_t *)calloc(1, sizeof(moss_face_ctx_t));
    if (!ctx) {
        return NULL;
    }

    ctx->parent = parent;
    ctx->prev_expr = MOSS_EXPR_NEUTRAL;
    ctx->curr_expr = MOSS_EXPR_NEUTRAL;
    ctx->target_intensity = 0.75f;
    ctx->cur_p = build_target_params(MOSS_EXPR_NEUTRAL, ctx->target_intensity);
    ctx->start_p = ctx->cur_p;
    ctx->target_p = ctx->cur_p;
    ctx->next_blink_ms = 2600;

    /* Layer 1: Pre-rendered ambient radial glow (zero per-frame blur) */
    ctx->glow_img = lv_image_create(parent);
    lv_image_set_src(ctx->glow_img, s_glow_buf);
    lv_obj_set_pos(ctx->glow_img, (ORB_SCREEN_W - GLOW_SIZE) / 2, 188 - GLOW_SIZE / 2);
    lv_obj_remove_flag(ctx->glow_img, LV_OBJ_FLAG_CLICKABLE);
    sync_glow_style(ctx, true);

    /* Layer 2: Outer reactive audio / state ring (hidden in idle) */
    ctx->rim_obj = lv_obj_create(parent);
    orb_theme_style_clean(ctx->rim_obj);
    lv_obj_set_size(ctx->rim_obj, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_pos(ctx->rim_obj, 0, 0);
    lv_obj_remove_flag(ctx->rim_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ctx->rim_obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(ctx->rim_obj, rim_draw_cb, LV_EVENT_DRAW_MAIN, ctx);

    /* Layer 3: Localized parametric vector face widget */
    ctx->face_obj = lv_obj_create(parent);
    orb_theme_style_clean(ctx->face_obj);
    lv_obj_set_size(ctx->face_obj, FACE_W, FACE_H);
    lv_obj_set_pos(ctx->face_obj, FACE_X, FACE_Y);
    lv_obj_add_flag(ctx->face_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ctx->face_obj, face_draw_cb, LV_EVENT_DRAW_MAIN, ctx);

    return ctx;
}

void orb_moss_face_destroy(moss_face_ctx_t *ctx)
{
    free(ctx);
}

lv_obj_t *orb_moss_face_get_obj(moss_face_ctx_t *ctx)
{
    return ctx ? ctx->face_obj : NULL;
}

void orb_moss_face_set_expression(moss_face_ctx_t *ctx, moss_expr_t expr, float intensity,
                                  uint32_t duration_ms)
{
    if (!ctx || expr < 0 || expr >= MOSS_EXPR_COUNT) return;
    intensity = clampf(intensity, 0.0f, 1.0f);

    ctx->prev_expr = ctx->curr_expr;
    ctx->curr_expr = expr;
    ctx->target_intensity = intensity;
    ctx->start_p = ctx->cur_p;
    ctx->target_p = build_target_params(expr, intensity);

    if (duration_ms == 0) {
        ctx->cur_p = ctx->target_p;
        ctx->in_transition = false;
        ctx->trans_elapsed_ms = 0;
        ctx->trans_dur_ms = 0;
        sync_glow_style(ctx, false);
        lv_obj_invalidate(ctx->face_obj);
        return;
    }

    ctx->trans_elapsed_ms = 0;
    ctx->trans_dur_ms = duration_ms;
    ctx->in_transition = true;

    /* Ensure rim updates cleanly when entering/leaving sleep or dizzy overlays */
    if (expr == MOSS_EXPR_SLEEPING) {
        invalidate_rim_edges(ctx->rim_obj);
        lv_obj_add_flag(ctx->rim_obj, LV_OBJ_FLAG_HIDDEN);
    } else if (ctx->conv_state != ORB_MOSS_STATE_IDLE) {
        lv_obj_remove_flag(ctx->rim_obj, LV_OBJ_FLAG_HIDDEN);
        invalidate_rim_edges(ctx->rim_obj);
    }
}

void orb_moss_face_set_state(moss_face_ctx_t *ctx, orb_moss_state_t state)
{
    if (!ctx) return;
    ctx->conv_state = state;

    if (state == ORB_MOSS_STATE_IDLE || ctx->curr_expr == MOSS_EXPR_SLEEPING) {
        invalidate_rim_edges(ctx->rim_obj);
        lv_obj_add_flag(ctx->rim_obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(ctx->rim_obj, LV_OBJ_FLAG_HIDDEN);
        invalidate_rim_edges(ctx->rim_obj);
    }
    lv_obj_invalidate(ctx->face_obj);
}

void orb_moss_face_set_levels(moss_face_ctx_t *ctx, float mic_level, float spk_level)
{
    if (!ctx) return;
    ctx->mic_target = clampf(mic_level, 0.0f, 1.0f);
    ctx->spk_target = clampf(spk_level, 0.0f, 1.0f);
}

void orb_moss_face_set_tilt(moss_face_ctx_t *ctx, float tilt_x, float tilt_y)
{
    if (!ctx) return;
    ctx->tilt_x = clampf(tilt_x, -1.0f, 1.0f);
    ctx->tilt_y = clampf(tilt_y, -1.0f, 1.0f);
}

void orb_moss_face_tick(moss_face_ctx_t *ctx, uint32_t dt_ms)
{
    if (!ctx) return;
    ctx->elapsed_ms += dt_ms;
    ctx->since_draw_ms += dt_ms;

    /* 1. Smooth parametric interpolation (250-400 ms ease-in-out cubic) */
    if (ctx->in_transition) {
        ctx->trans_elapsed_ms += dt_ms;
        float u = (ctx->trans_dur_ms > 0)
                  ? clampf((float)ctx->trans_elapsed_ms / (float)ctx->trans_dur_ms, 0.0f, 1.0f)
                  : 1.0f;
        /* Smooth cubic ease-in-out */
        float eased = u < 0.5f
                      ? (4.0f * u * u * u)
                      : (1.0f - powf(-2.0f * u + 2.0f, 3.0f) * 0.5f);
        ctx->cur_p = lerp_params(&ctx->start_p, &ctx->target_p, eased);
        sync_glow_style(ctx, false);

        if (u >= 1.0f) {
            ctx->cur_p = ctx->target_p;
            ctx->in_transition = false;
            sync_glow_style(ctx, false);
        }
    }

    /* 2. Smooth audio envelope attack/release */
    float a_mic = (ctx->mic_target > ctx->mic_smooth) ? 0.42f : 0.22f;
    float a_spk = (ctx->spk_target > ctx->spk_smooth) ? 0.50f : 0.28f;
    ctx->mic_smooth += (ctx->mic_target - ctx->mic_smooth) * a_mic;
    ctx->spk_smooth += (ctx->spk_target - ctx->spk_smooth) * a_spk;

    /* 3. Smooth IMU gaze tracking toward gravity */
    ctx->gaze_x += (ctx->tilt_x - ctx->gaze_x) * 0.22f;
    ctx->gaze_y += (ctx->tilt_y - ctx->gaze_y) * 0.22f;

    /* 4. Natural periodic eye blink */
    if (ctx->blinking) {
        ctx->blink_elapsed_ms += dt_ms;
        if (ctx->blink_elapsed_ms >= 150) {
            ctx->blinking = false;
            ctx->next_blink_ms = ctx->elapsed_ms + 3200 + (ctx->elapsed_ms % 1400);
        }
    } else if (ctx->elapsed_ms >= ctx->next_blink_ms) {
        ctx->blinking = true;
        ctx->blink_elapsed_ms = 0;
    }

    /* 5. Throttle redraws to ~30 fps (32 ms) for smooth 20-30fps ESP32-S3 budget */
    if (ctx->since_draw_ms >= 30 || ctx->in_transition) {
        ctx->since_draw_ms = 0;
        lv_obj_invalidate(ctx->face_obj);
        if (ctx->conv_state != ORB_MOSS_STATE_IDLE &&
            ctx->conv_state != ORB_MOSS_STATE_ERROR) {
            invalidate_rim_edges(ctx->rim_obj);
        }
    }
}
