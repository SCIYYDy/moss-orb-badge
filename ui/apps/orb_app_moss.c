#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "moss/orb_moss.h"
#include "moss/orb_moss_face.h"
#include "moss/orb_moss_fake.h"
#include "moss/orb_moss_subtitle.h"
#include "moss/orb_moss_ticker.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

/* Timing constants */
#define MOSS_TRANSITION_MS            320
#define MOSS_THINKING_TRANS_MS        300
#define MOSS_IDLE_RELAX_TRANS_MS      360
#define MOSS_DIZZY_TRANS_MS           260
#define MOSS_SLEEP_TRANS_MS           360
#define MOSS_DIZZY_DURATION_MS        2000
#define MOSS_LISTENING_IDLE_RELAX_MS  3800
#define MOSS_IDLE_DISCONNECT_MS       60000

/* Subtitle fade timings */
#define SUB_FADE_IN_MS           180
#define SUB_USER_HOLD_MS         4800
#define SUB_BOT_HOLD_MS          5600
#define SUB_FADE_OUT_MS          1100

/* Circular-safe subtitle geometry (strictly inside R_safe = 215px) */
#define SUB_USER_Y               326
#define SUB_USER_W               316
#define SUB_BOT_Y                360
#define SUB_BOT_W                276
#define STATUS_HINT_W            324
#define DUPLEX_GUIDE_Y           398
#define DUPLEX_GUIDE_W           240
#define DUPLEX_GUIDE_HOLD_MS     4200
#define DUPLEX_GUIDE_FADE_MS     800
#define KV_MOSS_DUPLEX_TIP       "moss_duplex_tip"

typedef struct {
    orb_moss_ticker_t *ticker;
    bool               has_text;
    bool               is_final;
    bool               has_run;
    bool               progress_active;
    bool               frozen;
    uint32_t           run_seq;
    uint32_t           last_run_seq;
    uint32_t           text_rev;
    char               run_id[80];
    size_t             spoken_chars;
    uint32_t           age_ms;
    uint32_t           hold_ms;
    uint8_t            max_opa;
    uint8_t            cur_opa;
} subtitle_slot_t;

typedef struct {
    bool              active;
    lv_obj_t         *parent;
    moss_face_ctx_t  *face;
    subtitle_slot_t   user_sub;
    subtitle_slot_t   bot_sub;
    lv_obj_t         *status_lbl;
    lv_obj_t         *guide_lbl;

    /* State & emotion */
    orb_moss_state_t   state;
    orb_moss_emotion_t emotion;
    float              intensity;
    moss_expr_t        applied_expr;
    bool               user_speaking;

    /* First-time full-duplex guidance ("直接说话即可打断") */
    bool               guide_active;
    uint32_t           guide_age_ms;
    uint8_t            guide_opa;

    /* Physical IMU interaction overrides */
    bool     sleeping;
    uint32_t dizzy_remain_ms;

    /* Continuous inactivity timer for 60s auto-disconnect & 3.8s listening neutral relax */
    uint32_t inactivity_ms;
    uint32_t listening_quiet_ms;
} moss_app_ctx_t;

static moss_app_ctx_t           s_m;
static const orb_moss_backend_t *s_backend = NULL;

/* ---- Backend Registry & Emotion String Helpers ---- */

void orb_moss_set_backend(const orb_moss_backend_t *backend)
{
    s_backend = backend;
}

const orb_moss_backend_t *orb_moss_get_backend(void)
{
    return s_backend ? s_backend : orb_moss_fake_backend();
}

orb_moss_emotion_t orb_moss_emotion_from_str(const char *name)
{
    if (!name) return ORB_MOSS_EMO_NEUTRAL;
    if (strcmp(name, "happy") == 0)     return ORB_MOSS_EMO_HAPPY;
    if (strcmp(name, "sad") == 0)       return ORB_MOSS_EMO_SAD;
    if (strcmp(name, "angry") == 0)     return ORB_MOSS_EMO_ANGRY;
    if (strcmp(name, "surprised") == 0) return ORB_MOSS_EMO_SURPRISED;
    if (strcmp(name, "thinking") == 0)  return ORB_MOSS_EMO_THINKING;
    if (strcmp(name, "sleepy") == 0)    return ORB_MOSS_EMO_SLEEPY;
    if (strcmp(name, "love") == 0)      return ORB_MOSS_EMO_LOVE;
    return ORB_MOSS_EMO_NEUTRAL;
}

const char *orb_moss_emotion_to_str(orb_moss_emotion_t emotion)
{
    switch (emotion) {
        case ORB_MOSS_EMO_HAPPY:     return "happy";
        case ORB_MOSS_EMO_SAD:       return "sad";
        case ORB_MOSS_EMO_ANGRY:     return "angry";
        case ORB_MOSS_EMO_SURPRISED: return "surprised";
        case ORB_MOSS_EMO_THINKING:  return "thinking";
        case ORB_MOSS_EMO_SLEEPY:    return "sleepy";
        case ORB_MOSS_EMO_LOVE:      return "love";
        case ORB_MOSS_EMO_NEUTRAL:
        default:                     return "neutral";
    }
}

/* ---- Internal Expression & Subtitle Helpers ---- */

static moss_expr_t resolve_expression(void)
{
    if (s_m.sleeping) {
        return MOSS_EXPR_SLEEPING;
    }
    if (s_m.dizzy_remain_ms > 0) {
        return MOSS_EXPR_DIZZY;
    }
    if ((int)s_m.emotion >= 0 && s_m.emotion < ORB_MOSS_EMO_COUNT) {
        return (moss_expr_t)s_m.emotion;
    }
    return MOSS_EXPR_NEUTRAL;
}

static void apply_expression(uint32_t duration_ms)
{
    if (!s_m.active || !s_m.face) return;
    moss_expr_t expr = resolve_expression();
    s_m.applied_expr = expr;
    orb_moss_face_set_expression(s_m.face, expr, s_m.intensity, duration_ms);
}

static void update_status_hint(void)
{
    if (!s_m.active || !s_m.status_lbl) return;

    const char *msg = NULL;
    uint8_t opa = 0x7A;
    uint32_t hex = 0xB8B8C4;

    if (s_m.sleeping) {
        msg = "已静音 · 翻回唤醒";
        hex = 0x8B95D6;
        opa = 0xA8;
    } else if (s_m.dizzy_remain_ms > 0) {
        msg = "晃晕了…";
        hex = 0xFDE047;
        opa = 0xC0;
    } else if (s_m.state == ORB_MOSS_STATE_ERROR) {
        msg = "连接中断 · 轻点重试";
        hex = 0xFF6B79;
        opa = 0xD8;
    } else if (s_m.state == ORB_MOSS_STATE_CONNECTING) {
        msg = "连接中…";
        hex = 0x7DD3FC;
        opa = 0xB8;
    } else if (s_m.state == ORB_MOSS_STATE_IDLE &&
               s_m.user_sub.cur_opa < 16 && s_m.bot_sub.cur_opa < 16) {
        msg = "轻点对话 · 直接说话即可打断";
        hex = 0xFFFFFF;
        opa = 0x6E;
    }

    if (msg) {
        lv_label_set_text(s_m.status_lbl, msg);
        lv_obj_set_style_text_color(s_m.status_lbl, orb_color_hex(hex), 0);
        lv_obj_set_style_text_opa(s_m.status_lbl, opa, 0);
        lv_obj_remove_flag(s_m.status_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_m.status_lbl, LV_OBJ_FLAG_HIDDEN);
    }
}

static void clear_subtitle_text_only(subtitle_slot_t *slot)
{
    if (!slot || !slot->ticker) return;
    slot->has_text = false;
    slot->is_final = false;
    slot->cur_opa  = 0;
    orb_moss_ticker_set_opa(slot->ticker, 0);
    orb_moss_ticker_clear(slot->ticker);
}

static void clear_subtitle_slot_all(subtitle_slot_t *slot)
{
    if (!slot || !slot->ticker) return;
    clear_subtitle_text_only(slot);
    slot->has_run         = false;
    slot->progress_active = false;
    slot->frozen          = false;
    slot->run_seq         = 0;
    slot->text_rev        = 0;
    slot->run_id[0]       = '\0';
    slot->spoken_chars    = 0;
    slot->age_ms          = 0;
    orb_moss_ticker_set_visible_chars(slot->ticker, SIZE_MAX);
}

static void clear_both_subtitles_for_stop(void)
{
    clear_subtitle_slot_all(&s_m.user_sub);
    clear_subtitle_slot_all(&s_m.bot_sub);
    s_m.user_speaking = false;
}

static void ensure_subtitle_visible_opa(subtitle_slot_t *slot)
{
    if (!slot || !slot->ticker) return;
    if (slot->has_text && orb_moss_ticker_has_visible_text(slot->ticker)) {
        uint8_t max_opa  = slot->max_opa ? slot->max_opa : 255;
        uint8_t init_opa = (uint8_t)((uint32_t)max_opa * 3 / 4);
        if (slot->cur_opa < init_opa) {
            slot->cur_opa = init_opa;
            orb_moss_ticker_set_opa(slot->ticker, slot->cur_opa);
        }
    }
}

static void set_subtitle(subtitle_slot_t *slot, const char *text, bool is_final,
                         uint32_t hold_ms, uint8_t max_opa, bool is_bot)
{
    if (!slot || !slot->ticker) return;
    char clean[ORB_MOSS_TICKER_TEXT_CAP];
    size_t clean_len = orb_moss_sanitize_subtitle(text, clean, sizeof(clean));
    if (clean_len == 0) {
        /* Preserve run identity and progress constraints when a snapshot sanitizes to empty
         * (e.g. pure-emoji partial); session/run cleanup uses explicit clear_subtitle_slot_all(). */
        clear_subtitle_text_only(slot);
        return;
    }

    size_t prev_vis = orb_moss_ticker_get_visible_chars(slot->ticker);
    if (!is_bot || !slot->progress_active) {
        orb_moss_ticker_set_visible_chars(slot->ticker, SIZE_MAX);
    } else {
        orb_moss_ticker_set_visible_chars(slot->ticker, slot->spoken_chars);
    }
    orb_moss_ticker_set_text(slot->ticker, clean);

    slot->text_rev++;
    if (is_bot && slot->progress_active) {
        size_t total = orb_moss_ticker_get_char_count(slot->ticker);
        if (slot->spoken_chars > total) {
            /* Shorter non-empty text revision legitimately clamps spoken_chars down */
            slot->spoken_chars = total;
            orb_moss_ticker_set_visible_chars(slot->ticker, slot->spoken_chars);
        }
    }

    slot->has_text = true;
    slot->is_final = is_final;
    slot->hold_ms  = hold_ms;
    slot->max_opa  = max_opa;

    bool now_vis = orb_moss_ticker_has_visible_text(slot->ticker);
    bool grew    = (orb_moss_ticker_get_visible_chars(slot->ticker) != prev_vis);
    /* Keep instant readability when updating in-flight partial -> final */
    if (!is_bot || !slot->progress_active) {
        slot->age_ms = grew ? 0 : (slot->age_ms < SUB_FADE_IN_MS ? slot->age_ms : SUB_FADE_IN_MS);
    } else if (now_vis && slot->age_ms > SUB_FADE_IN_MS) {
        slot->age_ms = SUB_FADE_IN_MS;
    }

    /* Ensure immediate visible opacity on first visible frame */
    ensure_subtitle_visible_opa(slot);
}

static void tick_subtitle(subtitle_slot_t *slot, uint32_t dt_ms,
                          bool dimmed_by_other, bool hold_paused)
{
    if (!slot || !slot->ticker) return;
    orb_moss_ticker_tick(slot->ticker, dt_ms);

    if (!slot->has_text || !orb_moss_ticker_has_visible_text(slot->ticker)) return;

    if (hold_paused && slot->age_ms >= SUB_FADE_IN_MS) {
        slot->age_ms = SUB_FADE_IN_MS;
    } else {
        slot->age_ms += dt_ms;
        if (hold_paused && slot->age_ms > SUB_FADE_IN_MS) {
            slot->age_ms = SUB_FADE_IN_MS;
        }
    }

    float target_max = (float)slot->max_opa * (dimmed_by_other ? 0.58f : 1.0f);
    float opa_f_val = target_max;

    if (slot->age_ms < SUB_FADE_IN_MS) {
        float u = (float)slot->age_ms / (float)SUB_FADE_IN_MS;
        opa_f_val = target_max * (0.45f + 0.55f * u);
    } else if (slot->is_final && !hold_paused && slot->age_ms > slot->hold_ms) {
        uint32_t over = slot->age_ms - slot->hold_ms;
        if (over >= SUB_FADE_OUT_MS) {
            clear_subtitle_slot_all(slot);
            return;
        }
        float u = 1.0f - (float)over / (float)SUB_FADE_OUT_MS;
        opa_f_val = target_max * u * u;
    }

    uint8_t next_opa = (uint8_t)lroundf(opa_f_val);
    if (next_opa != slot->cur_opa) {
        slot->cur_opa = next_opa;
        orb_moss_ticker_set_opa(slot->ticker, next_opa);
    }
}

static void hide_subtitles_for_overlay(bool hide)
{
    if (!s_m.active) return;
    if (hide) {
        if (s_m.user_sub.ticker) orb_moss_ticker_set_hidden(s_m.user_sub.ticker, true);
        if (s_m.bot_sub.ticker)  orb_moss_ticker_set_hidden(s_m.bot_sub.ticker, true);
        if (s_m.guide_lbl)       lv_obj_add_flag(s_m.guide_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        if (s_m.user_sub.ticker) orb_moss_ticker_set_hidden(s_m.user_sub.ticker, false);
        if (s_m.bot_sub.ticker)  orb_moss_ticker_set_hidden(s_m.bot_sub.ticker, false);
        if (s_m.guide_lbl && s_m.guide_active && s_m.state == ORB_MOSS_STATE_SPEAKING) {
            lv_obj_remove_flag(s_m.guide_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void maybe_show_duplex_guide(void)
{
    if (!s_m.active || !s_m.guide_lbl || s_m.sleeping || s_m.dizzy_remain_ms > 0) return;
    int32_t seen = 0;
    if (orb_platform_kv_get_i32(KV_MOSS_DUPLEX_TIP, &seen) && seen != 0) {
        return;
    }
    orb_platform_kv_set_i32(KV_MOSS_DUPLEX_TIP, 1);
    s_m.guide_active = true;
    s_m.guide_age_ms = 0;
    s_m.guide_opa    = 0;
    lv_obj_set_style_text_opa(s_m.guide_lbl, 0, 0);
    lv_obj_remove_flag(s_m.guide_lbl, LV_OBJ_FLAG_HIDDEN);
}

static void tick_duplex_guide(uint32_t dt_ms)
{
    if (!s_m.guide_lbl || !s_m.guide_active) return;
    if (s_m.state != ORB_MOSS_STATE_SPEAKING || s_m.sleeping || s_m.dizzy_remain_ms > 0) {
        s_m.guide_active = false;
        s_m.guide_opa    = 0;
        lv_obj_add_flag(s_m.guide_lbl, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    s_m.guide_age_ms += dt_ms;
    const float max_opa = 165.0f;
    float opa_val = max_opa;
    if (s_m.guide_age_ms < 220U) {
        opa_val = max_opa * ((float)s_m.guide_age_ms / 220.0f);
    } else if (s_m.guide_age_ms > DUPLEX_GUIDE_HOLD_MS) {
        uint32_t over = s_m.guide_age_ms - DUPLEX_GUIDE_HOLD_MS;
        if (over >= DUPLEX_GUIDE_FADE_MS) {
            s_m.guide_active = false;
            s_m.guide_opa    = 0;
            lv_obj_set_style_text_opa(s_m.guide_lbl, 0, 0);
            lv_obj_add_flag(s_m.guide_lbl, LV_OBJ_FLAG_HIDDEN);
            return;
        }
        float u = 1.0f - (float)over / (float)DUPLEX_GUIDE_FADE_MS;
        opa_val = max_opa * u * u;
    }
    uint8_t next = (uint8_t)lroundf(opa_val);
    if (next != s_m.guide_opa) {
        s_m.guide_opa = next;
        lv_obj_set_style_text_opa(s_m.guide_lbl, next, 0);
    }
}

/* ---- Backend -> UI Push API (LVGL Thread) ---- */

void orb_moss_push_state(orb_moss_state_t state)
{
    orb_moss_state_t prev = s_m.state;
    s_m.state = state;

    if (!s_m.active || !s_m.face) {
        return;
    }

    if (state == ORB_MOSS_STATE_THINKING || state == ORB_MOSS_STATE_SPEAKING) {
        s_m.inactivity_ms = 0;
        s_m.listening_quiet_ms = 0;
    } else if (state == ORB_MOSS_STATE_LISTENING) {
        s_m.listening_quiet_ms = 0;
    }

    if (state != ORB_MOSS_STATE_SPEAKING) {
        s_m.user_speaking = false;
        /* When leaving SPEAKING (normal finish or barge-in interrupt), keep the bot
         * subtitle frozen at its spoken position and allow hold + fade-out to proceed. */
        if (prev == ORB_MOSS_STATE_SPEAKING && s_m.bot_sub.has_text && !s_m.bot_sub.is_final) {
            s_m.bot_sub.is_final = true;
            if (s_m.bot_sub.age_ms > SUB_FADE_IN_MS) {
                s_m.bot_sub.age_ms = SUB_FADE_IN_MS;
            }
        }
    }

    orb_moss_face_set_state(s_m.face, state);

    /* Entering THINKING while waiting for model reply -> smoothly show thoughtful gaze */
    if (state == ORB_MOSS_STATE_THINKING && prev != ORB_MOSS_STATE_THINKING &&
        !s_m.sleeping && s_m.dizzy_remain_ms == 0) {
        s_m.emotion   = ORB_MOSS_EMO_THINKING;
        s_m.intensity = 0.58f;
        apply_expression(MOSS_THINKING_TRANS_MS);
    }

    if (state == ORB_MOSS_STATE_SPEAKING && prev != ORB_MOSS_STATE_SPEAKING) {
        maybe_show_duplex_guide();
    } else if (state != ORB_MOSS_STATE_SPEAKING && s_m.guide_active) {
        s_m.guide_active = false;
        if (s_m.guide_lbl) lv_obj_add_flag(s_m.guide_lbl, LV_OBJ_FLAG_HIDDEN);
    }

    /* Tactile-replacement feedback strictly on meaningful state transitions */
    if (state == ORB_MOSS_STATE_LISTENING && prev != ORB_MOSS_STATE_LISTENING && !s_m.sleeping) {
        orb_feedback(ORB_FB_TICK, orb_moss_face_get_obj(s_m.face));
    } else if (state == ORB_MOSS_STATE_ERROR && prev != ORB_MOSS_STATE_ERROR) {
        orb_feedback(ORB_FB_WARN, orb_moss_face_get_obj(s_m.face));
    }

    if (state == ORB_MOSS_STATE_IDLE) {
        s_m.inactivity_ms = 0;
        if (prev != ORB_MOSS_STATE_IDLE) {
            clear_both_subtitles_for_stop();
        }
        orb_moss_face_set_levels(s_m.face, 0.0f, 0.0f);
    }

    bool live_active = (state != ORB_MOSS_STATE_IDLE && state != ORB_MOSS_STATE_ERROR);
    orb_power_hold(ORB_POWER_HOLD_MOSS, live_active);

    update_status_hint();
}

void orb_moss_push_emotion(orb_moss_emotion_t emotion, float intensity)
{
    if ((int)emotion < 0 || emotion >= ORB_MOSS_EMO_COUNT) {
        emotion = ORB_MOSS_EMO_NEUTRAL;
    }
    if (intensity < 0.0f) intensity = 0.0f;
    if (intensity > 1.0f) intensity = 1.0f;

    s_m.emotion = emotion;
    s_m.intensity = intensity;
    s_m.listening_quiet_ms = 0;

    if (!s_m.active || !s_m.face) {
        return;
    }

    /* Apply smooth 320 ms parametric transition unless overridden by sleep/dizzy */
    if (!s_m.sleeping && s_m.dizzy_remain_ms == 0) {
        apply_expression(MOSS_TRANSITION_MS);
    }
}

void orb_moss_push_user_text(const char *text, bool is_final)
{
    if (!s_m.active) return;
    s_m.inactivity_ms = 0;
    s_m.listening_quiet_ms = 0;

    set_subtitle(&s_m.user_sub, text, is_final, SUB_USER_HOLD_MS, 224, false);
    /* Dim previous bot line when user starts a new utterance */
    if (s_m.bot_sub.has_text && s_m.bot_sub.is_final) {
        if (s_m.bot_sub.age_ms < SUB_BOT_HOLD_MS - 1200) {
            s_m.bot_sub.age_ms = SUB_BOT_HOLD_MS - 1200;
        }
    }
    update_status_hint();
}

void orb_moss_push_bot_text(const char *text, bool is_final)
{
    if (!s_m.active) return;
    s_m.inactivity_ms = 0;
    s_m.listening_quiet_ms = 0;

    set_subtitle(&s_m.bot_sub, text, is_final, SUB_BOT_HOLD_MS, 255, true);
    update_status_hint();
}

void orb_moss_push_bot_start(uint32_t run_seq, const char *run_id, bool progressive)
{
    if (!s_m.active || !s_m.bot_sub.ticker || run_seq == 0) return;
    if (run_seq <= s_m.bot_sub.last_run_seq) {
        return;
    }

    s_m.inactivity_ms           = 0;
    s_m.bot_sub.has_run         = true;
    s_m.bot_sub.run_seq         = run_seq;
    s_m.bot_sub.last_run_seq    = run_seq;
    s_m.bot_sub.text_rev        = 0;
    s_m.bot_sub.progress_active = progressive;
    s_m.bot_sub.frozen          = false;
    s_m.bot_sub.spoken_chars    = 0;
    s_m.bot_sub.age_ms          = 0;
    s_m.bot_sub.hold_ms         = SUB_BOT_HOLD_MS;
    s_m.bot_sub.max_opa         = 255;
    snprintf(s_m.bot_sub.run_id, sizeof(s_m.bot_sub.run_id), "%s", run_id ? run_id : "");

    clear_subtitle_text_only(&s_m.bot_sub);
    orb_moss_ticker_set_visible_chars(s_m.bot_sub.ticker, progressive ? 0U : SIZE_MAX);
    update_status_hint();
}

void orb_moss_push_bot_run_text(uint32_t run_seq, const char *text, bool is_final)
{
    if (!s_m.active || !s_m.bot_sub.ticker || run_seq == 0) return;
    if (!s_m.bot_sub.has_run || run_seq != s_m.bot_sub.run_seq || s_m.bot_sub.frozen) {
        return;
    }

    s_m.inactivity_ms = 0;
    set_subtitle(&s_m.bot_sub, text, is_final, SUB_BOT_HOLD_MS, 255, true);
    update_status_hint();
}

void orb_moss_push_bot_progress(uint32_t run_seq, size_t spoken_chars)
{
    if (!s_m.active || !s_m.bot_sub.ticker || run_seq == 0) return;
    if (!s_m.bot_sub.has_run || run_seq != s_m.bot_sub.run_seq ||
        !s_m.bot_sub.progress_active || s_m.bot_sub.frozen) {
        return;
    }
    /* Reject stale backward progress on the same text revision; legitimate
     * reductions happen via shorter text revision in set_subtitle() or freeze(). */
    if (spoken_chars < s_m.bot_sub.spoken_chars) {
        return;
    }

    s_m.inactivity_ms = 0;
    bool changed = (spoken_chars != s_m.bot_sub.spoken_chars);
    s_m.bot_sub.spoken_chars = spoken_chars;
    orb_moss_ticker_set_visible_chars(s_m.bot_sub.ticker, spoken_chars);
    if (changed && s_m.bot_sub.age_ms > SUB_FADE_IN_MS) {
        s_m.bot_sub.age_ms = SUB_FADE_IN_MS;
    }

    ensure_subtitle_visible_opa(&s_m.bot_sub);
    update_status_hint();
}

void orb_moss_push_bot_freeze(uint32_t run_seq, size_t frozen_chars)
{
    if (!s_m.active || !s_m.bot_sub.ticker || run_seq == 0) return;
    if (!s_m.bot_sub.has_run || run_seq != s_m.bot_sub.run_seq) {
        return;
    }

    s_m.inactivity_ms = 0;
    if (s_m.bot_sub.frozen) {
        /* Repeated freeze (e.g. response.interrupted calibration) may only clamp down */
        if (frozen_chars < s_m.bot_sub.spoken_chars) {
            s_m.bot_sub.spoken_chars = frozen_chars;
        }
    } else {
        s_m.bot_sub.frozen       = true;
        s_m.bot_sub.spoken_chars = frozen_chars;
        s_m.bot_sub.is_final     = true;
        if (s_m.bot_sub.age_ms > SUB_FADE_IN_MS) {
            s_m.bot_sub.age_ms = SUB_FADE_IN_MS;
        }
    }

    if (s_m.bot_sub.progress_active) {
        orb_moss_ticker_set_visible_chars(s_m.bot_sub.ticker, s_m.bot_sub.spoken_chars);
    }
    ensure_subtitle_visible_opa(&s_m.bot_sub);
    update_status_hint();
}

void orb_moss_push_bot_clear(void)
{
    if (!s_m.active || !s_m.bot_sub.ticker) return;
    clear_subtitle_slot_all(&s_m.bot_sub);
    update_status_hint();
}

bool orb_moss_get_subtitle_info(bool is_bot, orb_moss_subtitle_info_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->active = s_m.active;
    if (!s_m.active) return false;

    const subtitle_slot_t *slot = is_bot ? &s_m.bot_sub : &s_m.user_sub;
    out->has_ticker      = (slot->ticker != NULL);
    out->has_text        = slot->has_text;
    out->is_final        = slot->is_final;
    out->has_run         = slot->has_run;
    out->progress_active = slot->progress_active;
    out->frozen          = slot->frozen;
    out->run_seq         = slot->run_seq;
    out->spoken_chars    = slot->spoken_chars;
    snprintf(out->run_id, sizeof(out->run_id), "%s", slot->run_id);
    if (slot->ticker) {
        out->total_chars   = orb_moss_ticker_get_char_count(slot->ticker);
        out->visible_chars = orb_moss_ticker_get_visible_chars(slot->ticker);
        out->drawn_x       = orb_moss_ticker_get_drawn_x(slot->ticker);
        out->fade_opa      = orb_moss_ticker_get_fade_opa(slot->ticker);
        out->opa           = orb_moss_ticker_get_opa(slot->ticker);
        snprintf(out->visible_text, sizeof(out->visible_text), "%s",
                 orb_moss_ticker_get_visible_text(slot->ticker));
    }
    return true;
}

void orb_moss_push_level(float mic, float speaker)
{
    if (!s_m.active || !s_m.face) return;
    if (mic < 0.0f) mic = 0.0f;
    if (mic > 1.0f) mic = 1.0f;
    if (speaker < 0.0f) speaker = 0.0f;
    if (speaker > 1.0f) speaker = 1.0f;

    if (mic > 0.08f || speaker > 0.08f) {
        s_m.inactivity_ms = 0;
    }
    if (mic > 0.15f) {
        s_m.listening_quiet_ms = 0;
    }

    orb_moss_face_set_levels(s_m.face, s_m.sleeping ? 0.0f : mic, speaker);
}

void orb_moss_push_user_speaking(bool active)
{
    if (!s_m.active || !s_m.face) return;
    s_m.user_speaking = active;
    if (active) {
        s_m.inactivity_ms = 0;
        s_m.listening_quiet_ms = 0;
    }
    orb_moss_face_set_user_speaking(s_m.face, active && !s_m.sleeping);

    /* If user speech ends during SPEAKING without barge-in (server rejection),
     * let any transient partial user subtitle fade out cleanly. */
    if (!active && s_m.state == ORB_MOSS_STATE_SPEAKING &&
        s_m.user_sub.has_text && !s_m.user_sub.is_final) {
        s_m.user_sub.is_final = true;
        s_m.user_sub.hold_ms  = 900;
        s_m.user_sub.age_ms   = 0;
    }
}

/* ---- Tap Interaction ---- */

static void on_face_tap(lv_event_t *e)
{
    (void)e;
    if (!s_m.active || s_m.sleeping) {
        return;
    }

    s_m.inactivity_ms = 0;
    const orb_moss_backend_t *be = orb_moss_get_backend();
    if (!be) return;

    if (s_m.state == ORB_MOSS_STATE_IDLE || s_m.state == ORB_MOSS_STATE_ERROR) {
        if (be->start) {
            be->start(be->ctx);
        }
    } else if (s_m.state == ORB_MOSS_STATE_SPEAKING) {
        if (be->interrupt) {
            be->interrupt(be->ctx);
        }
    }
}

/* ---- App Lifecycle ---- */

static void create_subtitle_label(subtitle_slot_t *slot, lv_obj_t *parent,
                                  int32_t y, int32_t width, uint32_t color_hex)
{
    slot->ticker = orb_moss_ticker_create(parent, y, width, color_hex);
    if (slot->ticker) {
        orb_moss_ticker_set_opa(slot->ticker, 0);
    }
}

static void moss_on_power_sleep(void *user_ctx)
{
    (void)user_ctx;
    if (!s_m.active) return;
    /* Always disconnect MOSS Live on screen-off to avoid idle billing */
    const orb_moss_backend_t *be = orb_moss_get_backend();
    if (s_m.state != ORB_MOSS_STATE_IDLE && s_m.state != ORB_MOSS_STATE_ERROR) {
        if (be && be->stop) {
            be->stop(be->ctx);
        }
        s_m.state = ORB_MOSS_STATE_IDLE;
        s_m.inactivity_ms = 0;
        clear_both_subtitles_for_stop();
        if (s_m.face) {
            orb_moss_face_set_state(s_m.face, ORB_MOSS_STATE_IDLE);
            orb_moss_face_set_levels(s_m.face, 0.0f, 0.0f);
        }
        update_status_hint();
    } else if (s_m.user_sub.has_text || s_m.bot_sub.has_text || s_m.bot_sub.has_run) {
        clear_both_subtitles_for_stop();
        update_status_hint();
    }
    orb_power_hold(ORB_POWER_HOLD_MOSS, false);
}

static void moss_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_m, sizeof(s_m));
    s_m.active = true;
    s_m.parent = parent;
    s_m.state = ORB_MOSS_STATE_IDLE;
    s_m.emotion = ORB_MOSS_EMO_NEUTRAL;
    s_m.intensity = 0.75f;
    s_m.applied_expr = MOSS_EXPR_NEUTRAL;

    /* Parametric face + pre-rendered glow + outer audio rim */
    s_m.face = orb_moss_face_create(parent);
    if (s_m.face) {
        lv_obj_t *face_obj = orb_moss_face_get_obj(s_m.face);
        lv_obj_add_event_cb(face_obj, on_face_tap, LV_EVENT_SHORT_CLICKED, NULL);
    }

    /* Two single-line circular-safe subtitles (User on top, Bot below) */
    create_subtitle_label(&s_m.user_sub, parent, SUB_USER_Y, SUB_USER_W, 0x9EE7FF);
    create_subtitle_label(&s_m.bot_sub,  parent, SUB_BOT_Y,  SUB_BOT_W,  0xFFFFFF);

    /* Subtle status / idle prompt inside safe zone (only shown when subtitles are absent) */
    s_m.status_lbl = lv_label_create(parent);
    lv_obj_set_width(s_m.status_lbl, STATUS_HINT_W);
    lv_obj_set_pos(s_m.status_lbl, (ORB_SCREEN_W - STATUS_HINT_W) / 2, SUB_BOT_Y);
    lv_label_set_long_mode(s_m.status_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_m.status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_m.status_lbl, ORB_FONT_BODY, 0);
    lv_obj_remove_flag(s_m.status_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* First-time full-duplex speaking guidance ("直接说话即可打断") */
    s_m.guide_lbl = lv_label_create(parent);
    lv_obj_set_width(s_m.guide_lbl, DUPLEX_GUIDE_W);
    lv_obj_set_pos(s_m.guide_lbl, (ORB_SCREEN_W - DUPLEX_GUIDE_W) / 2, DUPLEX_GUIDE_Y);
    lv_label_set_long_mode(s_m.guide_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_m.guide_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_m.guide_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_m.guide_lbl, orb_color_hex(0x9EE7FF), 0);
    lv_obj_set_style_text_opa(s_m.guide_lbl, 0, 0);
    lv_obj_remove_flag(s_m.guide_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_m.guide_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_m.guide_lbl, "直接说话即可打断");

    orb_power_register_sleep_cb(moss_on_power_sleep, NULL);
    update_status_hint();
}

static void moss_on_exit(void)
{
    orb_power_unregister_sleep_cb(moss_on_power_sleep);
    orb_power_hold(ORB_POWER_HOLD_MOSS, false);
    /* Always disconnect active Live session on exit to prevent idle billing */
    const orb_moss_backend_t *be = orb_moss_get_backend();
    if (s_m.state != ORB_MOSS_STATE_IDLE && be && be->stop) {
        be->stop(be->ctx);
    }
    if (be == orb_moss_fake_backend()) {
        orb_moss_fake_reset();
    }

    if (s_m.user_sub.ticker) {
        orb_moss_ticker_destroy(s_m.user_sub.ticker);
        s_m.user_sub.ticker = NULL;
    }
    if (s_m.bot_sub.ticker) {
        orb_moss_ticker_destroy(s_m.bot_sub.ticker);
        s_m.bot_sub.ticker = NULL;
    }
    if (s_m.face) {
        orb_moss_face_destroy(s_m.face);
        s_m.face = NULL;
    }
    lv_memzero(&s_m, sizeof(s_m));
}

static void moss_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    if (!s_m.active || !s_m.face) return;

    const orb_moss_backend_t *be = orb_moss_get_backend();

    /* 1. Face-down sleep / flip-up wake handling */
    if (imu) {
        if (imu->face_down && !s_m.sleeping) {
            s_m.sleeping = true;
            s_m.dizzy_remain_ms = 0;
            if (be && be->set_mic_muted) {
                be->set_mic_muted(be->ctx, true);
            }
            orb_moss_face_set_tilt(s_m.face, 0.0f, 0.0f);
            apply_expression(MOSS_SLEEP_TRANS_MS);
            hide_subtitles_for_overlay(true);
            update_status_hint();
        } else if (!imu->face_down && s_m.sleeping) {
            s_m.sleeping = false;
            s_m.inactivity_ms = 0;
            if (be && be->set_mic_muted) {
                be->set_mic_muted(be->ctx, false);
            }
            apply_expression(MOSS_TRANSITION_MS);
            hide_subtitles_for_overlay(false);
            if (s_m.state != ORB_MOSS_STATE_IDLE) {
                orb_feedback(ORB_FB_TICK, orb_moss_face_get_obj(s_m.face));
            }
            update_status_hint();
        }

        /* 2. Shake -> 2-second dizzy face */
        if (imu->shaken && !s_m.sleeping) {
            s_m.dizzy_remain_ms = MOSS_DIZZY_DURATION_MS;
            s_m.inactivity_ms = 0;
            orb_feedback(ORB_FB_WARN, orb_moss_face_get_obj(s_m.face));
            apply_expression(MOSS_DIZZY_TRANS_MS);
            hide_subtitles_for_overlay(true);
            update_status_hint();
        }

        /* 3. Tilt -> eye gaze tracks gravity direction */
        if (!s_m.sleeping) {
            orb_moss_face_set_tilt(s_m.face, imu->tilt_x, imu->tilt_y);
        }
    }

    /* 4. Dizzy countdown recovery (2 seconds) */
    if (s_m.dizzy_remain_ms > 0) {
        if (dt_ms >= s_m.dizzy_remain_ms) {
            s_m.dizzy_remain_ms = 0;
            apply_expression(MOSS_TRANSITION_MS);
            hide_subtitles_for_overlay(s_m.sleeping);
            update_status_hint();
        } else {
            s_m.dizzy_remain_ms -= dt_ms;
        }
    }

    /* 5. Continuous 60-second inactivity watchdog -> auto-disconnect Live session */
    if (s_m.state != ORB_MOSS_STATE_IDLE && s_m.state != ORB_MOSS_STATE_ERROR) {
        s_m.inactivity_ms += dt_ms;
        if (s_m.inactivity_ms >= MOSS_IDLE_DISCONNECT_MS) {
            s_m.inactivity_ms = 0;
            if (be && be->stop) {
                be->stop(be->ctx);
            }
            s_m.state = ORB_MOSS_STATE_IDLE;
            s_m.emotion = ORB_MOSS_EMO_NEUTRAL;
            s_m.intensity = 0.65f;
            clear_both_subtitles_for_stop();
            orb_moss_face_set_state(s_m.face, ORB_MOSS_STATE_IDLE);
            orb_moss_face_set_levels(s_m.face, 0.0f, 0.0f);
            orb_power_hold(ORB_POWER_HOLD_MOSS, false);
            if (!s_m.sleeping && s_m.dizzy_remain_ms == 0) {
                apply_expression(MOSS_TRANSITION_MS);
            }
            update_status_hint();
        }
    }

    /* 5b. Quiet LISTENING natural emotion relaxation (> 3.8 s -> smooth NEUTRAL 0.50) */
    if (s_m.state == ORB_MOSS_STATE_LISTENING && !s_m.sleeping &&
        s_m.dizzy_remain_ms == 0 && !s_m.user_speaking) {
        s_m.listening_quiet_ms += dt_ms;
        if (s_m.listening_quiet_ms >= MOSS_LISTENING_IDLE_RELAX_MS) {
            s_m.listening_quiet_ms = 0;
            if (s_m.emotion != ORB_MOSS_EMO_NEUTRAL) {
                s_m.emotion   = ORB_MOSS_EMO_NEUTRAL;
                s_m.intensity = 0.50f;
                apply_expression(MOSS_IDLE_RELAX_TRANS_MS);
            }
        }
    } else {
        s_m.listening_quiet_ms = 0;
    }

    /* 6. Tick subtitle scrolling, fade-in / old-line fade-out & first-time duplex guide */
    bool bot_vis = s_m.bot_sub.has_text &&
                   orb_moss_ticker_has_visible_text(s_m.bot_sub.ticker);
    bool bot_is_fresh = bot_vis && (s_m.bot_sub.age_ms < SUB_BOT_HOLD_MS);
    bool bot_speaking_progress = (s_m.state == ORB_MOSS_STATE_SPEAKING) &&
                                 s_m.bot_sub.progress_active &&
                                 !s_m.bot_sub.frozen &&
                                 (!s_m.bot_sub.is_final ||
                                  s_m.bot_sub.spoken_chars < orb_moss_ticker_get_char_count(s_m.bot_sub.ticker));
    bool user_speaking_now = s_m.user_sub.has_text &&
                             (!s_m.user_sub.is_final || s_m.state == ORB_MOSS_STATE_LISTENING);
    tick_subtitle(&s_m.user_sub, dt_ms, bot_is_fresh && s_m.user_sub.is_final, false);
    tick_subtitle(&s_m.bot_sub,  dt_ms,
                  user_speaking_now && s_m.bot_sub.is_final && s_m.state != ORB_MOSS_STATE_SPEAKING,
                  bot_speaking_progress);
    tick_duplex_guide(dt_ms);
    if (s_m.state == ORB_MOSS_STATE_IDLE && !s_m.sleeping && s_m.dizzy_remain_ms == 0) {
        update_status_hint();
    }

    /* 7. Advance face interpolation, idle motion, blink, and ~30fps partial redraws */
    orb_moss_face_tick(s_m.face, dt_ms);
}

static void moss_on_button(const orb_btn_event_t *evt)
{
    if (!evt || !s_m.active || s_m.sleeping) return;
    /* BOOT short click cycles emotions manually when idle (handy for interactive preview) */
    if (evt->id == ORB_BTN_BOOT && evt->type == ORB_BTN_EVT_SHORT_CLICK &&
        s_m.state == ORB_MOSS_STATE_IDLE) {
        orb_moss_emotion_t next = (orb_moss_emotion_t)((s_m.emotion + 1) % ORB_MOSS_EMO_COUNT);
        orb_moss_push_emotion(next, 0.92f);
        orb_feedback(ORB_FB_TICK, orb_moss_face_get_obj(s_m.face));
    }
}

const orb_app_desc_t g_orb_app_moss = {
    .id               = "moss",
    .name             = "MOSS",
    .hint             = "轻点进入 · 左右滑切换",
    .art_id           = ORB_ART_MOSS,
    .accent_primary   = ORB_ACCENT_MOSS_1,
    .accent_secondary = ORB_ACCENT_MOSS_2,
    .show_moss_eyes   = true,
    .on_enter         = moss_on_enter,
    .on_exit          = moss_on_exit,
    .on_tick          = moss_on_tick,
    .on_button        = moss_on_button,
};
