#include "orb_power.h"
#include "orb_theme.h"
#include <math.h>
#include <string.h>

#define MAX_SLEEP_CBS          4
#define BATT_POLL_INTERVAL_MS  2000u
#define WALL_POLL_INTERVAL_MS  5000u
#define IMU_MOTION_DMAG_THRESH 0.22f
#define IMU_MOTION_GYRO_THRESH 45.0f

typedef struct {
    orb_power_sleep_cb_t cb;
    void                *user_ctx;
} sleep_cb_slot_t;

/*
 * 8-point burn-in shift orbit for 512x512 Frame canvas (23 px margin per side).
 * Consecutive hops move 2-4 px smoothly over 4 s every 2.5 minutes, staying
 * well inside +/-4 px so +/-9 px gyro parallax never clips the 23 px border.
 */
static const float k_shift_orbit[8][2] = {
    {  0.0f,  0.0f },
    {  3.0f, -1.0f },
    {  4.0f,  2.0f },
    {  1.0f,  4.0f },
    { -2.0f,  3.0f },
    { -4.0f,  0.0f },
    { -3.0f, -3.0f },
    {  0.0f, -4.0f },
};

typedef struct {
    bool                     inited;
    orb_power_platform_ops_t ops;
    sleep_cb_slot_t          sleep_cbs[MAX_SLEEP_CBS];

    lv_obj_t                *wake_shield; /* Top-layer opaque black / wake touch absorber */

    orb_power_state_t        state;
    uint32_t                 state_epoch;      /* Increments on sleep/wake/power-off */
    uint32_t                 holds;
    uint32_t                 screen_off_s;     /* User setting: 30, 60, 300, or 0 (never) */
    uint8_t                  user_brightness;  /* User setting: 20..100 (default 80) */
    uint8_t                  applied_brightness;
    bool                     slept_by_facedown;

    /* First-touch / wake-button gesture swallow guards */
    bool                     swallow_until_release;
    bool                     prev_ptr_pressed;
    uint8_t                  swallow_btn_mask; /* Bitmask (1u << orb_btn_id_t) */

    /* Timestamps (monotonic uptime ms) */
    uint32_t                 last_activity_ms;
    uint32_t                 screen_on_since_ms;
    uint32_t                 last_tick_ms;

    /* Nighttime brightness cap (22:00-07:00, only when SNTP wall time valid) */
    uint32_t                 last_wall_poll_ms;
    bool                     night_mode_active;

    /* IMU activity & face-down edge tracking */
    bool                     imu_prev_valid;
    float                    imu_prev_ax;
    float                    imu_prev_ay;
    float                    imu_prev_az;
    bool                     imu_prev_facedown;

    /* Burn-in smooth pixel shift */
    uint32_t                 shift_idx;
    uint32_t                 shift_last_step_ms;
    uint32_t                 shift_trans_start_ms;
    float                    shift_from_x;
    float                    shift_from_y;
    float                    shift_cur_x;
    float                    shift_cur_y;
    bool                     shift_animating;

    /* Cached battery status */
    orb_power_status_t       batt;
    bool                     batt_valid;
    uint32_t                 last_batt_poll_ms;
} power_ctx_t;

static power_ctx_t s_p;

/* ---- Helpers ---- */

/* Wrap-safe non-negative elapsed time (guards against stale caller now_ms < ref_ms). */
static inline uint32_t elapsed_ms_safe(uint32_t now_ms, uint32_t ref_ms)
{
    int32_t diff = (int32_t)(now_ms - ref_ms);
    return (diff > 0) ? (uint32_t)diff : 0u;
}

static uint32_t normalize_screen_off_s(uint32_t s)
{
    if (s == 0u) return 0u;
    if (s <= 45u) return 30u;
    if (s <= 180u) return 60u;
    return 300u;
}

static bool is_valid_screen_off_s(int32_t s)
{
    return (s == 0 || s == 30 || s == 60 || s == 300);
}

static uint8_t clamp_user_brightness(uint8_t pct)
{
    if (pct < ORB_POWER_BRIGHT_MIN) return ORB_POWER_BRIGHT_MIN;
    if (pct > ORB_POWER_BRIGHT_MAX) return ORB_POWER_BRIGHT_MAX;
    return pct;
}

static uint8_t scale_brightness(uint8_t base_pct, uint8_t scale_pct)
{
    uint32_t v = ((uint32_t)base_pct * (uint32_t)scale_pct + 50u) / 100u;
    if (v < ORB_POWER_BRIGHT_FLOOR) v = ORB_POWER_BRIGHT_FLOOR;
    if (v > base_pct) v = base_pct;
    return (uint8_t)v;
}

static void apply_brightness_ex(uint8_t pct, bool force)
{
    if (pct > 100u) pct = 100u;
    if (force || s_p.applied_brightness != pct) {
        s_p.applied_brightness = pct;
        orb_platform_set_brightness(pct);
    }
}

static void apply_brightness(uint8_t pct)
{
    apply_brightness_ex(pct, false);
}

static void refresh_wall_night_mode(uint32_t now_ms, bool force)
{
    if (!force && elapsed_ms_safe(now_ms, s_p.last_wall_poll_ms) < WALL_POLL_INTERVAL_MS) {
        return;
    }
    s_p.last_wall_poll_ms = now_ms;
    orb_wall_time_t wt;
    if (orb_platform_wall_time(&wt) && wt.valid) {
        s_p.night_mode_active = (wt.hour >= 22 || wt.hour < 7);
    } else {
        s_p.night_mode_active = false;
    }
}

static uint8_t desired_active_brightness(void)
{
    /* Frame nighttime dimming: 22:00-07:00 after SNTP sync -> 35% of user brightness */
    if ((s_p.holds & ORB_POWER_HOLD_FRAME) && s_p.night_mode_active) {
        return scale_brightness(s_p.user_brightness, ORB_POWER_NIGHT_SCALE_PCT);
    }
    return s_p.user_brightness;
}

static uint8_t desired_dim_brightness(void)
{
    return scale_brightness(s_p.user_brightness, ORB_POWER_DIM_SCALE_PCT);
}

static void update_wake_shield(void)
{
    if (!s_p.wake_shield) return;

    if (s_p.state == ORB_POWER_STATE_SLEEP || s_p.state == ORB_POWER_STATE_OFF) {
        lv_obj_set_style_bg_opa(s_p.wake_shield, LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_p.wake_shield, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_p.wake_shield);
    } else if (s_p.swallow_until_release) {
        /* Transparent clickable shield absorbs the remainder of the wake touch */
        lv_obj_set_style_bg_opa(s_p.wake_shield, LV_OPA_TRANSP, 0);
        lv_obj_remove_flag(s_p.wake_shield, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_p.wake_shield);
    } else {
        lv_obj_add_flag(s_p.wake_shield, LV_OBJ_FLAG_HIDDEN);
    }
}

static void fire_sleep_callbacks(void)
{
    for (int i = 0; i < MAX_SLEEP_CBS; i++) {
        if (s_p.sleep_cbs[i].cb) {
            s_p.sleep_cbs[i].cb(s_p.sleep_cbs[i].user_ctx);
        }
    }
}

static void reset_burnin_shift(uint32_t now_ms)
{
    s_p.shift_idx = 0;
    s_p.shift_last_step_ms = now_ms;
    s_p.shift_trans_start_ms = now_ms;
    s_p.shift_from_x = 0.0f;
    s_p.shift_from_y = 0.0f;
    s_p.shift_cur_x = 0.0f;
    s_p.shift_cur_y = 0.0f;
    s_p.shift_animating = false;
}

static void update_burnin_shift(uint32_t now_ms)
{
    if (s_p.state == ORB_POWER_STATE_SLEEP || s_p.state == ORB_POWER_STATE_OFF) {
        return;
    }

    uint32_t since_step = elapsed_ms_safe(now_ms, s_p.shift_last_step_ms);
    if (since_step >= ORB_POWER_BURNIN_STEP_MS) {
        uint32_t steps = since_step / ORB_POWER_BURNIN_STEP_MS;
        s_p.shift_last_step_ms += steps * ORB_POWER_BURNIN_STEP_MS;
        s_p.shift_from_x = s_p.shift_cur_x;
        s_p.shift_from_y = s_p.shift_cur_y;
        s_p.shift_idx = (s_p.shift_idx + steps) % 8u;
        s_p.shift_trans_start_ms = s_p.shift_last_step_ms;
        s_p.shift_animating = true;
    }

    if (s_p.shift_animating) {
        float tx = k_shift_orbit[s_p.shift_idx][0];
        float ty = k_shift_orbit[s_p.shift_idx][1];
        uint32_t el = elapsed_ms_safe(now_ms, s_p.shift_trans_start_ms);
        if (el >= ORB_POWER_BURNIN_TRANS_MS) {
            s_p.shift_cur_x = tx;
            s_p.shift_cur_y = ty;
            s_p.shift_animating = false;
        } else {
            float u = (float)el / (float)ORB_POWER_BURNIN_TRANS_MS;
            /* Smoothstep 3u^2 - 2u^3 for imperceptible acceleration/deceleration */
            float s = u * u * (3.0f - 2.0f * u);
            s_p.shift_cur_x = s_p.shift_from_x + (tx - s_p.shift_from_x) * s;
            s_p.shift_cur_y = s_p.shift_from_y + (ty - s_p.shift_from_y) * s;
        }
    }
}

/* ---- Public API ---- */

void orb_power_set_platform_ops(const orb_power_platform_ops_t *ops)
{
    if (ops) {
        s_p.ops = *ops;
    } else {
        memset(&s_p.ops, 0, sizeof(s_p.ops));
    }
}

void orb_power_init(lv_obj_t *root_scr)
{
    orb_power_platform_ops_t saved_ops = s_p.ops;
    sleep_cb_slot_t saved_cbs[MAX_SLEEP_CBS];
    memcpy(saved_cbs, s_p.sleep_cbs, sizeof(saved_cbs));

    memset(&s_p, 0, sizeof(s_p));
    s_p.ops = saved_ops;
    memcpy(s_p.sleep_cbs, saved_cbs, sizeof(saved_cbs));

    uint32_t now_ms = orb_platform_uptime_ms();
    s_p.inited = true;
    s_p.state = ORB_POWER_STATE_ACTIVE;
    s_p.screen_off_s = ORB_POWER_DEFAULT_SCREEN_OFF_S;
    s_p.user_brightness = ORB_POWER_DEFAULT_BRIGHTNESS;
    s_p.applied_brightness = 255u; /* force initial write */
    s_p.last_activity_ms = now_ms;
    s_p.screen_on_since_ms = now_ms;
    s_p.last_tick_ms = now_ms;
    s_p.batt.percent = -1;

    /* Load persisted user settings (fall back to defaults when missing/invalid) */
    int32_t kv_val = 0;
    if (orb_platform_kv_get_i32(ORB_POWER_KV_SCREEN_OFF_S, &kv_val) &&
        is_valid_screen_off_s(kv_val)) {
        s_p.screen_off_s = (uint32_t)kv_val;
    }
    if (orb_platform_kv_get_i32(ORB_POWER_KV_BRIGHTNESS, &kv_val) &&
        kv_val >= (int32_t)ORB_POWER_BRIGHT_MIN &&
        kv_val <= (int32_t)ORB_POWER_BRIGHT_MAX) {
        s_p.user_brightness = (uint8_t)kv_val;
    }

    reset_burnin_shift(now_ms);
    refresh_wall_night_mode(now_ms, true);
    orb_power_refresh_battery();

    /* Full-screen wake shield on top layer (absorbs first touch on wake, blacks out on sleep) */
    lv_obj_t *layer = lv_layer_top();
    if (!layer) layer = root_scr;
    if (layer) {
        s_p.wake_shield = lv_obj_create(layer);
        orb_theme_style_clean(s_p.wake_shield);
        lv_obj_set_size(s_p.wake_shield, ORB_SCREEN_W, ORB_SCREEN_H);
        lv_obj_set_pos(s_p.wake_shield, 0, 0);
        lv_obj_set_style_bg_color(s_p.wake_shield, orb_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(s_p.wake_shield, LV_OPA_COVER, 0);
        lv_obj_add_flag(s_p.wake_shield, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(s_p.wake_shield, LV_OBJ_FLAG_HIDDEN);
    }

    apply_brightness(desired_active_brightness());
}

void orb_power_hold(orb_power_hold_reason_t reason, bool hold)
{
    uint32_t prev = s_p.holds;
    if (hold) {
        s_p.holds |= (uint32_t)reason;
    } else {
        s_p.holds &= ~(uint32_t)reason;
    }
    if (prev == s_p.holds || !s_p.inited) return;

    uint32_t now_ms = orb_platform_uptime_ms();
    if (hold) {
        s_p.last_activity_ms = now_ms;
        if (s_p.state == ORB_POWER_STATE_DIM) {
            s_p.state = ORB_POWER_STATE_ACTIVE;
        }
    }
    if (s_p.state == ORB_POWER_STATE_ACTIVE) {
        refresh_wall_night_mode(now_ms, true);
        apply_brightness(desired_active_brightness());
    }
}

uint32_t orb_power_get_holds(void)
{
    return s_p.holds;
}

bool orb_power_register_sleep_cb(orb_power_sleep_cb_t cb, void *user_ctx)
{
    if (!cb) return false;
    for (int i = 0; i < MAX_SLEEP_CBS; i++) {
        if (s_p.sleep_cbs[i].cb == cb) {
            s_p.sleep_cbs[i].user_ctx = user_ctx;
            return true;
        }
    }
    for (int i = 0; i < MAX_SLEEP_CBS; i++) {
        if (!s_p.sleep_cbs[i].cb) {
            s_p.sleep_cbs[i].cb = cb;
            s_p.sleep_cbs[i].user_ctx = user_ctx;
            return true;
        }
    }
    return false;
}

void orb_power_unregister_sleep_cb(orb_power_sleep_cb_t cb)
{
    if (!cb) return;
    for (int i = 0; i < MAX_SLEEP_CBS; i++) {
        if (s_p.sleep_cbs[i].cb == cb) {
            s_p.sleep_cbs[i].cb = NULL;
            s_p.sleep_cbs[i].user_ctx = NULL;
        }
    }
}

void orb_power_notify_activity(orb_power_activity_t source)
{
    (void)source;
    if (!s_p.inited) return;
    if (s_p.state == ORB_POWER_STATE_SLEEP || s_p.state == ORB_POWER_STATE_OFF) {
        return;
    }

    uint32_t now_ms = orb_platform_uptime_ms();
    s_p.last_activity_ms = now_ms;
    if (s_p.state == ORB_POWER_STATE_DIM) {
        s_p.state = ORB_POWER_STATE_ACTIVE;
        refresh_wall_night_mode(now_ms, true);
        apply_brightness(desired_active_brightness());
    }
}

void orb_power_sleep_now(bool due_to_facedown)
{
    if (!s_p.inited) return;
    if (s_p.state == ORB_POWER_STATE_SLEEP || s_p.state == ORB_POWER_STATE_OFF) {
        if (due_to_facedown) s_p.slept_by_facedown = true;
        return;
    }

    /* Notify listeners (e.g., disconnect MOSS Live session before sleeping) */
    fire_sleep_callbacks();

    s_p.state = ORB_POWER_STATE_SLEEP;
    s_p.state_epoch++;
    s_p.slept_by_facedown = due_to_facedown;
    s_p.swallow_until_release = false;
    s_p.swallow_btn_mask = 0u;

    update_wake_shield();
    apply_brightness_ex(0u, true);

    if (s_p.ops.on_screen_off) {
        s_p.ops.on_screen_off(due_to_facedown);
    }
}

void orb_power_wake(orb_power_activity_t source)
{
    if (!s_p.inited) return;
    uint32_t now_ms = orb_platform_uptime_ms();

    if (s_p.state == ORB_POWER_STATE_OFF) {
        return;
    }

    bool was_sleeping = (s_p.state == ORB_POWER_STATE_SLEEP);
    s_p.state = ORB_POWER_STATE_ACTIVE;
    s_p.state_epoch++;
    s_p.slept_by_facedown = false;
    s_p.last_activity_ms = now_ms;

    if (was_sleeping) {
        s_p.screen_on_since_ms = now_ms;
        reset_burnin_shift(now_ms);
        if (source == ORB_POWER_ACT_TOUCH) {
            /* Swallow the entire wake touch until finger lifts */
            s_p.swallow_until_release = true;
        }
        if (s_p.ops.on_screen_on) {
            s_p.ops.on_screen_on(source);
        }
        orb_power_refresh_battery();
    }

    update_wake_shield();
    refresh_wall_night_mode(now_ms, true);
    /* Always force panel brightness write on wake so HAL panel-off never leaves
     * the hardware dimmed/zeroed behind a stale UI applied_brightness cache. */
    apply_brightness_ex(desired_active_brightness(), true);

    if (was_sleeping) {
        lv_obj_t *scr = lv_screen_active();
        if (scr) {
            lv_obj_invalidate(scr);
        }
    }
}

void orb_power_request_power_off(void)
{
    if (!s_p.inited) return;
    fire_sleep_callbacks();
    s_p.state = ORB_POWER_STATE_OFF;
    s_p.state_epoch++;
    s_p.swallow_until_release = false;
    s_p.swallow_btn_mask = 0u;
    update_wake_shield();
    apply_brightness_ex(0u, true);

    if (s_p.ops.on_power_off) {
        s_p.ops.on_power_off();
    }
}

bool orb_power_on_pointer(bool pressed, lv_indev_t *indev, uint32_t now_ms)
{
    if (!s_p.inited) return true;

    bool just_pressed = (pressed && !s_p.prev_ptr_pressed);
    s_p.prev_ptr_pressed = pressed;

    if (s_p.state == ORB_POWER_STATE_OFF) {
        return false;
    }

    if (s_p.state == ORB_POWER_STATE_SLEEP) {
        if (just_pressed) {
            /* Wake on tap, but swallow this touch so it never clicks underlying app */
            orb_power_wake(ORB_POWER_ACT_TOUCH);
            if (indev) {
                lv_indev_reset(indev, NULL);
            }
        }
        return false;
    }

    if (s_p.swallow_until_release) {
        if (indev) {
            lv_indev_reset(indev, NULL);
        }
        if (!pressed) {
            s_p.swallow_until_release = false;
            update_wake_shield();
        }
        return false;
    }

    if (pressed) {
        s_p.last_activity_ms = now_ms;
        if (s_p.state == ORB_POWER_STATE_DIM) {
            s_p.state = ORB_POWER_STATE_ACTIVE;
            refresh_wall_night_mode(now_ms, true);
            apply_brightness(desired_active_brightness());
        }
    }
    return true;
}

bool orb_power_on_button(const orb_btn_event_t *evt, uint32_t now_ms)
{
    if (!s_p.inited || !evt) return true;

    uint8_t btn_bit = ((unsigned)evt->id < 8u) ? (uint8_t)(1u << (unsigned)evt->id) : 0u;

    if (evt->id == ORB_BTN_PWR && evt->type == ORB_BTN_EVT_LONG_PRESS) {
        s_p.swallow_btn_mask &= (uint8_t)~btn_bit;
        orb_power_request_power_off();
        return false;
    }

    if (s_p.state == ORB_POWER_STATE_OFF) {
        return false;
    }

    if (s_p.state == ORB_POWER_STATE_SLEEP) {
        /* Wake on physical key press or synthetic short-click; consume the full gesture */
        if (evt->type == ORB_BTN_EVT_PRESS) {
            orb_power_wake(ORB_POWER_ACT_BUTTON);
            s_p.swallow_btn_mask |= btn_bit;
        } else if (evt->type == ORB_BTN_EVT_SHORT_CLICK) {
            orb_power_wake(ORB_POWER_ACT_BUTTON);
            s_p.swallow_btn_mask &= (uint8_t)~btn_bit;
        }
        return false;
    }

    /* Swallow the remainder of the waking button press until release/short-click */
    if ((s_p.swallow_btn_mask & btn_bit) != 0u) {
        s_p.last_activity_ms = now_ms;
        if (evt->type == ORB_BTN_EVT_SHORT_CLICK || evt->type == ORB_BTN_EVT_RELEASE) {
            s_p.swallow_btn_mask &= (uint8_t)~btn_bit;
        }
        return false;
    }

    s_p.last_activity_ms = now_ms;
    if (s_p.state == ORB_POWER_STATE_DIM) {
        s_p.state = ORB_POWER_STATE_ACTIVE;
        refresh_wall_night_mode(now_ms, true);
        apply_brightness(desired_active_brightness());
    }
    return true;
}

void orb_power_on_imu(const orb_imu_state_t *imu, uint32_t now_ms)
{
    if (!s_p.inited || !imu || !imu->raw.valid) return;
    if (s_p.state == ORB_POWER_STATE_OFF) return;

    float ax = imu->raw.ax;
    float ay = imu->raw.ay;
    float az = imu->raw.az;
    float gx = imu->raw.gx;
    float gy = imu->raw.gy;
    float gz = imu->raw.gz;

    bool moved = imu->shaken;
    if (s_p.imu_prev_valid) {
        float dx = ax - s_p.imu_prev_ax;
        float dy = ay - s_p.imu_prev_ay;
        float dz = az - s_p.imu_prev_az;
        float dmag = sqrtf(dx * dx + dy * dy + dz * dz);
        float gmag = sqrtf(gx * gx + gy * gy + gz * gz);
        if (dmag >= IMU_MOTION_DMAG_THRESH || gmag >= IMU_MOTION_GYRO_THRESH) {
            moved = true;
        }
    }

    bool face_down = imu->face_down;
    bool flipped_down = (face_down && !s_p.imu_prev_facedown);
    bool flipped_up   = (!face_down && s_p.imu_prev_facedown);

    s_p.imu_prev_ax = ax;
    s_p.imu_prev_ay = ay;
    s_p.imu_prev_az = az;
    s_p.imu_prev_facedown = face_down;
    s_p.imu_prev_valid = true;

    /* 1. Face-down -> immediate screen off (overrides active holds) */
    if (flipped_down && s_p.state != ORB_POWER_STATE_SLEEP) {
        orb_power_sleep_now(true);
        return;
    }

    /* 2. Flip back face-up -> immediate wake */
    if (flipped_up && s_p.state == ORB_POWER_STATE_SLEEP) {
        orb_power_wake(ORB_POWER_ACT_FLIP_UP);
        return;
    }

    /* 3. Sleeping (face-up) + pick-up motion -> wake */
    if (s_p.state == ORB_POWER_STATE_SLEEP) {
        if (!face_down && moved) {
            orb_power_wake(ORB_POWER_ACT_IMU_MOTION);
        }
        return;
    }

    /* 4. Awake + noticeable IMU motion -> reset idle timer */
    if (moved) {
        s_p.last_activity_ms = now_ms;
        if (s_p.state == ORB_POWER_STATE_DIM) {
            s_p.state = ORB_POWER_STATE_ACTIVE;
            refresh_wall_night_mode(now_ms, true);
            apply_brightness(desired_active_brightness());
        }
    }
}

void orb_power_tick(uint32_t now_ms)
{
    if (!s_p.inited) return;
    s_p.last_tick_ms = now_ms;

    if (s_p.state == ORB_POWER_STATE_SLEEP || s_p.state == ORB_POWER_STATE_OFF) {
        return;
    }

    /* Periodic battery & wall-clock night-mode polling */
    if (elapsed_ms_safe(now_ms, s_p.last_batt_poll_ms) >= BATT_POLL_INTERVAL_MS) {
        orb_power_refresh_battery();
    }
    refresh_wall_night_mode(now_ms, false);

    /* Advance smooth burn-in pixel shift orbit */
    update_burnin_shift(now_ms);

    uint32_t idle_ms = elapsed_ms_safe(now_ms, s_p.last_activity_ms);

    /* Active non-Frame holds (MOSS call, Meeting rec, Hourglass running, Snake playing) */
    uint32_t active_holds = s_p.holds & ~(uint32_t)ORB_POWER_HOLD_FRAME;
    if (active_holds != 0u) {
        if (s_p.state != ORB_POWER_STATE_ACTIVE) {
            s_p.state = ORB_POWER_STATE_ACTIVE;
        }
        apply_brightness(s_p.user_brightness);
        return;
    }

    /* Frame stay-awake hold: burn-in shift + night 35% + 4h continuous-on auto sleep */
    if ((s_p.holds & ORB_POWER_HOLD_FRAME) != 0u) {
        if (idle_ms >= ORB_POWER_FRAME_MAX_ON_MS) {
            orb_power_sleep_now(false);
            return;
        }
        if (s_p.state != ORB_POWER_STATE_ACTIVE) {
            s_p.state = ORB_POWER_STATE_ACTIVE;
        }
        apply_brightness(desired_active_brightness());
        return;
    }

    /* User-configurable auto screen-off: 0 = never auto-dim / never auto-sleep */
    if (s_p.screen_off_s == 0u) {
        if (s_p.state != ORB_POWER_STATE_ACTIVE) {
            s_p.state = ORB_POWER_STATE_ACTIVE;
        }
        apply_brightness(desired_active_brightness());
        return;
    }

    uint32_t sleep_ms = s_p.screen_off_s * 1000u;
    /* Dim time is fixed at 30 s before screen-off (skipped when screen_off_s <= 30) */
    uint32_t dim_ms = (s_p.screen_off_s > ORB_POWER_DIM_LEAD_S)
                          ? ((s_p.screen_off_s - ORB_POWER_DIM_LEAD_S) * 1000u)
                          : 0u;

    if (idle_ms >= sleep_ms) {
        orb_power_sleep_now(false);
    } else if (dim_ms > 0u && idle_ms >= dim_ms) {
        if (s_p.state != ORB_POWER_STATE_DIM) {
            s_p.state = ORB_POWER_STATE_DIM;
            apply_brightness(desired_dim_brightness());
        }
    } else {
        if (s_p.state != ORB_POWER_STATE_ACTIVE) {
            s_p.state = ORB_POWER_STATE_ACTIVE;
        }
        apply_brightness(desired_active_brightness());
    }
}

uint32_t orb_power_get_screen_off_s(void)
{
    if (!s_p.inited) {
        int32_t kv_val = 0;
        if (orb_platform_kv_get_i32(ORB_POWER_KV_SCREEN_OFF_S, &kv_val) &&
            is_valid_screen_off_s(kv_val)) {
            return (uint32_t)kv_val;
        }
        return ORB_POWER_DEFAULT_SCREEN_OFF_S;
    }
    return s_p.screen_off_s;
}

void orb_power_set_screen_off_s(uint32_t s)
{
    uint32_t norm = normalize_screen_off_s(s);
    s_p.screen_off_s = norm;
    (void)orb_platform_kv_set_i32(ORB_POWER_KV_SCREEN_OFF_S, (int32_t)norm);

    if (!s_p.inited || s_p.state == ORB_POWER_STATE_SLEEP || s_p.state == ORB_POWER_STATE_OFF) {
        return;
    }

    uint32_t now_ms = orb_platform_uptime_ms();
    s_p.last_activity_ms = now_ms;
    if (s_p.state == ORB_POWER_STATE_DIM) {
        s_p.state = ORB_POWER_STATE_ACTIVE;
        refresh_wall_night_mode(now_ms, true);
        apply_brightness(desired_active_brightness());
    }
}

uint8_t orb_power_get_brightness(void)
{
    if (!s_p.inited) {
        int32_t kv_val = 0;
        if (orb_platform_kv_get_i32(ORB_POWER_KV_BRIGHTNESS, &kv_val) &&
            kv_val >= (int32_t)ORB_POWER_BRIGHT_MIN &&
            kv_val <= (int32_t)ORB_POWER_BRIGHT_MAX) {
            return (uint8_t)kv_val;
        }
        return ORB_POWER_DEFAULT_BRIGHTNESS;
    }
    return s_p.user_brightness;
}

void orb_power_set_brightness(uint8_t pct)
{
    uint8_t clamped = clamp_user_brightness(pct);
    s_p.user_brightness = clamped;
    (void)orb_platform_kv_set_i32(ORB_POWER_KV_BRIGHTNESS, (int32_t)clamped);

    if (!s_p.inited) return;

    if (s_p.state == ORB_POWER_STATE_ACTIVE) {
        refresh_wall_night_mode(orb_platform_uptime_ms(), true);
        apply_brightness(desired_active_brightness());
    } else if (s_p.state == ORB_POWER_STATE_DIM) {
        apply_brightness(desired_dim_brightness());
    }
}

orb_power_state_t orb_power_get_state(void)
{
    return s_p.state;
}

bool orb_power_is_sleeping(void)
{
    return s_p.state == ORB_POWER_STATE_SLEEP || s_p.state == ORB_POWER_STATE_OFF;
}

uint32_t orb_power_get_state_epoch(void)
{
    return s_p.state_epoch;
}

void orb_power_swallow_button_until_release(orb_btn_id_t id)
{
    if (!s_p.inited || (unsigned)id >= 8u) return;
    s_p.swallow_btn_mask |= (uint8_t)(1u << (unsigned)id);
}

uint8_t orb_power_get_applied_brightness(void)
{
    return (s_p.applied_brightness <= 100u) ? s_p.applied_brightness : 0u;
}

uint32_t orb_power_get_idle_ms(void)
{
    if (!s_p.inited) return 0u;
    uint32_t now_ms = orb_platform_uptime_ms();
    return elapsed_ms_safe(now_ms, s_p.last_activity_ms);
}

void orb_power_get_frame_shift(float *out_dx, float *out_dy)
{
    if (out_dx) *out_dx = s_p.shift_cur_x;
    if (out_dy) *out_dy = s_p.shift_cur_y;
}

void orb_power_get_ui_shift(int32_t *out_dx, int32_t *out_dy)
{
    /* Half amplitude (+/-2 px) so Home & app static elements stay safely inside bezel */
    int32_t dx = (int32_t)lroundf(s_p.shift_cur_x * 0.5f);
    int32_t dy = (int32_t)lroundf(s_p.shift_cur_y * 0.5f);
    if (dx >  2) dx =  2;
    if (dx < -2) dx = -2;
    if (dy >  2) dy =  2;
    if (dy < -2) dy = -2;
    if (out_dx) *out_dx = dx;
    if (out_dy) *out_dy = dy;
}

void orb_power_refresh_battery(void)
{
    s_p.last_batt_poll_ms = orb_platform_uptime_ms();
    orb_power_status_t st;
    if (orb_platform_power_read(&st)) {
        s_p.batt = st;
        s_p.batt_valid = true;
    }
}

bool orb_power_get_battery(orb_power_status_t *out)
{
    if (!out) return false;
    if (!s_p.batt_valid) {
        out->percent = -1;
        out->charging = false;
        out->usb_present = false;
        return false;
    }
    *out = s_p.batt;
    return true;
}
