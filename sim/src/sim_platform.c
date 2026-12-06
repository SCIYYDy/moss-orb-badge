#include "sim_platform.h"
#include "sim_audio.h"
#include "sys/orb_ota_ext.h"
#include <SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BTN_QUEUE_CAP 32
#define KV_MAX_ENTRIES 64
#define KV_MAX_KEY 32
#define KV_MAX_VAL 256

typedef enum {
    KV_TYPE_NONE = 0,
    KV_TYPE_I32,
    KV_TYPE_STR,
    KV_TYPE_BLOB,
} kv_type_t;

typedef struct {
    char      key[KV_MAX_KEY];
    uint8_t   data[KV_MAX_VAL];
    size_t    len;
    kv_type_t type;
    bool      used;
} kv_entry_t;

static bool      s_headless = false;
static uint32_t  s_virtual_ms = 0;
static uint32_t  s_time_scale = 1;

/* Button FIFO */
static orb_btn_event_t s_btn_q[BTN_QUEUE_CAP];
static int             s_btn_head = 0;
static int             s_btn_tail = 0;

/* Simulated IMU */
static float    s_tilt_x = 0.0f;
static float    s_tilt_y = 0.0f;
static bool     s_flipped = false;
static int32_t  s_shake_remain_ms = 0;
static float    s_shake_phase = 0.0f;
static int32_t  s_pickup_remain_ms = 0;
static float    s_pickup_phase = 0.0f;

/* In-memory KV store + simulator fault injection */
static pthread_mutex_t s_kv_mu = PTHREAD_MUTEX_INITIALIZER;
static kv_entry_t      s_kv[KV_MAX_ENTRIES];
static sim_kv_fault_t  s_kv_fault = SIM_KV_FAULT_NONE;
static char            s_kv_fault_key[KV_MAX_KEY] = "";
static int             s_kv_fault_skip = 0;
static int             s_kv_fault_rem  = 0;
static bool            s_nvs_erased_on_boot = false;

/* Simulated display & power state */
static uint8_t  s_brightness = 100;
static bool     s_screen_off = false;
static bool     s_display_dirty = false;
static orb_power_status_t s_batt = { .percent = 86, .charging = false, .usb_present = true };

/* Simulated SNTP wall-clock override */
static bool     s_wall_override = false;
static bool     s_wall_valid = false;
static int      s_wall_hour = 14;
static int      s_wall_min = 0;

void sim_platform_shutdown(void)
{
    sim_audio_shutdown();
}

void sim_platform_init(bool headless)
{
    s_headless = headless;
    s_virtual_ms = 0;
    s_time_scale = 1;
    s_btn_head = 0;
    s_btn_tail = 0;
    s_tilt_x = 0.0f;
    s_tilt_y = 0.0f;
    s_flipped = false;
    s_shake_remain_ms = 0;
    s_shake_phase = 0.0f;
    s_pickup_remain_ms = 0;
    s_pickup_phase = 0.0f;
    s_brightness = 100;
    s_screen_off = false;
    s_display_dirty = true;
    s_batt.percent = 86;
    s_batt.charging = false;
    s_batt.usb_present = true;

    /* Headless scripts default to unsynced daytime clock for 100% deterministic brightness */
    s_wall_override = headless;
    s_wall_valid = false;
    s_wall_hour = 14;
    s_wall_min = 0;

    pthread_mutex_lock(&s_kv_mu);
    memset(s_kv, 0, sizeof(s_kv));
    s_kv_fault = SIM_KV_FAULT_NONE;
    s_kv_fault_key[0] = '\0';
    s_kv_fault_skip = 0;
    s_kv_fault_rem = 0;
    s_nvs_erased_on_boot = false;
    pthread_mutex_unlock(&s_kv_mu);
    sim_audio_init(headless);
}

void sim_platform_advance_ms(uint32_t dt_ms)
{
    s_virtual_ms += dt_ms;
    sim_platform_tick(dt_ms);
    sim_audio_headless_tick(dt_ms);
}

void sim_platform_tick(uint32_t dt_ms)
{
    if (!s_headless) {
        s_virtual_ms += dt_ms * s_time_scale;
    }
    if (s_shake_remain_ms > 0) {
        s_shake_remain_ms -= (int32_t)dt_ms;
        if (s_shake_remain_ms < 0) s_shake_remain_ms = 0;
        s_shake_phase += (float)dt_ms * 0.06f;
    }
    if (s_pickup_remain_ms > 0) {
        s_pickup_remain_ms -= (int32_t)dt_ms;
        if (s_pickup_remain_ms < 0) s_pickup_remain_ms = 0;
        s_pickup_phase += (float)dt_ms * 0.04f;
    }
}

void sim_platform_push_btn(orb_btn_id_t id, orb_btn_event_type_t type)
{
    int next = (s_btn_tail + 1) % BTN_QUEUE_CAP;
    if (next == s_btn_head) return; /* full */
    s_btn_q[s_btn_tail].id = id;
    s_btn_q[s_btn_tail].type = type;
    s_btn_q[s_btn_tail].timestamp_ms = orb_platform_uptime_ms();
    s_btn_tail = next;
}

void sim_platform_set_tilt(float tx, float ty)
{
    if (tx < -1.0f) tx = -1.0f;
    if (tx >  1.0f) tx =  1.0f;
    if (ty < -1.0f) ty = -1.0f;
    if (ty >  1.0f) ty =  1.0f;
    s_tilt_x = tx;
    s_tilt_y = ty;
}

void sim_platform_trigger_shake(void)
{
    s_shake_remain_ms = 160;
    s_shake_phase = 0.0f;
}

void sim_platform_trigger_pickup(void)
{
    s_pickup_remain_ms = 120;
    s_pickup_phase = 0.0f;
}

void sim_platform_trigger_flip(void)
{
    s_flipped = !s_flipped;
}

uint8_t sim_platform_get_brightness(void)
{
    return s_brightness;
}

bool sim_platform_is_screen_off(void)
{
    return s_screen_off;
}

void sim_platform_set_screen_off(bool off)
{
    if (s_screen_off != off) {
        s_screen_off = off;
        s_display_dirty = true;
    }
}

bool sim_platform_consume_display_dirty(void)
{
    bool d = s_display_dirty;
    s_display_dirty = false;
    return d;
}

void sim_platform_set_battery(int percent, bool charging, bool usb_present)
{
    if (percent < -1) percent = -1;
    if (percent > 100) percent = 100;
    s_batt.percent = percent;
    s_batt.charging = charging;
    s_batt.usb_present = usb_present;
}

void sim_platform_set_wall_time(int hour, int minute, bool valid)
{
    s_wall_override = true;
    s_wall_valid = valid;
    s_wall_hour = (hour >= 0 && hour <= 23) ? hour : 0;
    s_wall_min = (minute >= 0 && minute <= 59) ? minute : 0;
}

void sim_platform_clear_wall_time_override(void)
{
    s_wall_override = false;
}

void sim_platform_set_time_scale(uint32_t scale)
{
    s_time_scale = (scale >= 1u && scale <= 100u) ? scale : 1u;
}

uint32_t sim_platform_get_time_scale(void)
{
    return s_time_scale;
}

/* ---- orb_platform.h Implementation ---- */

bool orb_platform_imu_read(orb_imu_data_t *out)
{
    if (!out) return false;
    float ax = s_tilt_x * 0.85f;
    float ay = s_tilt_y * 0.85f;
    float rem = 1.0f - (ax * ax + ay * ay);
    float az = (rem > 0.0f ? sqrtf(rem) : 0.0f) * (s_flipped ? -1.0f : 1.0f);

    float gx = 0.0f, gy = 0.0f, gz = 0.0f;
    if (s_shake_remain_ms > 0) {
        ax += 2.3f * sinf(s_shake_phase * 3.14159f);
        ay += 1.5f * cosf(s_shake_phase * 2.5f);
        gx = 220.0f * sinf(s_shake_phase);
        gy = 180.0f * cosf(s_shake_phase);
    } else if (s_pickup_remain_ms > 0) {
        /* Gentle pick-up (~0.42g delta, ~75 deg/s) — wakes without triggering shake/dizzy */
        ax += 0.32f * sinf(s_pickup_phase * 3.14159f + 0.5f);
        ay += 0.28f * cosf(s_pickup_phase * 2.0f);
        gx = 75.0f;
        gy = 40.0f;
    }

    out->ax = ax;
    out->ay = ay;
    out->az = az;
    out->gx = gx;
    out->gy = gy;
    out->gz = gz;
    out->valid = true;
    return true;
}

bool orb_platform_btn_poll(orb_btn_event_t *out)
{
    if (!out || s_btn_head == s_btn_tail) return false;
    *out = s_btn_q[s_btn_head];
    s_btn_head = (s_btn_head + 1) % BTN_QUEUE_CAP;
    return true;
}

void orb_platform_play_sound(orb_sound_id_t sound)
{
    sim_audio_play_sound(sound);
}

void orb_platform_play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    sim_audio_play_tone(freq_hz, duration_ms);
}

uint32_t orb_platform_uptime_ms(void)
{
    return s_virtual_ms;
}

bool orb_platform_wall_time(orb_wall_time_t *out)
{
    if (!out) return false;
    if (s_wall_override) {
        memset(out, 0, sizeof(*out));
        out->year = 2026;
        out->month = 12;
        out->day = 4;
        out->hour = s_wall_hour;
        out->minute = s_wall_min;
        out->second = 0;
        out->valid = s_wall_valid;
        return s_wall_valid;
    }

    time_t now = time(NULL);
    struct tm tm_local;
    if (!localtime_r(&now, &tm_local)) {
        out->valid = false;
        return false;
    }
    out->year   = tm_local.tm_year + 1900;
    out->month  = tm_local.tm_mon + 1;
    out->day    = tm_local.tm_mday;
    out->hour   = tm_local.tm_hour;
    out->minute = tm_local.tm_min;
    out->second = tm_local.tm_sec;
    out->valid  = true;
    return true;
}

static bool kv_fault_hit_locked(const char *key, bool is_write)
{
    if (s_kv_fault == SIM_KV_FAULT_NONE) return false;
    if (!is_write && s_kv_fault != SIM_KV_FAULT_READ_IO) return false;
    if (is_write && s_kv_fault != SIM_KV_FAULT_WRITE_IO && s_kv_fault != SIM_KV_FAULT_COMMIT_IO) {
        return false;
    }
    if (s_kv_fault_key[0] != '\0' && (!key || strncmp(key, s_kv_fault_key, KV_MAX_KEY) != 0)) {
        return false;
    }
    if (s_kv_fault_skip > 0) {
        s_kv_fault_skip--;
        return false;
    }
    if (s_kv_fault_rem == 0) {
        return false;
    }
    if (s_kv_fault_rem > 0) {
        s_kv_fault_rem--;
        if (s_kv_fault_rem == 0) {
            s_kv_fault = SIM_KV_FAULT_NONE;
            s_kv_fault_key[0] = '\0';
        }
    }
    return true;
}

void sim_kv_test_set_fault(sim_kv_fault_t fault, const char *key_filter,
                           int skip_ops, int fail_ops)
{
    pthread_mutex_lock(&s_kv_mu);
    if (fault == SIM_KV_FAULT_NONE || fail_ops == 0) {
        s_kv_fault = SIM_KV_FAULT_NONE;
        s_kv_fault_key[0] = '\0';
        s_kv_fault_skip = 0;
        s_kv_fault_rem = 0;
    } else {
        s_kv_fault = fault;
        if (key_filter && key_filter[0] != '\0') {
            snprintf(s_kv_fault_key, sizeof(s_kv_fault_key), "%s", key_filter);
        } else {
            s_kv_fault_key[0] = '\0';
        }
        s_kv_fault_skip = skip_ops > 0 ? skip_ops : 0;
        s_kv_fault_rem  = fail_ops;
    }
    pthread_mutex_unlock(&s_kv_mu);
}

bool orb_platform_nvs_was_erased_on_boot(void)
{
    pthread_mutex_lock(&s_kv_mu);
    bool v = s_nvs_erased_on_boot;
    pthread_mutex_unlock(&s_kv_mu);
    return v;
}

void sim_kv_test_set_nvs_erased_on_boot(bool erased)
{
    pthread_mutex_lock(&s_kv_mu);
    s_nvs_erased_on_boot = erased;
    if (erased) {
        /* Mirror nvs_flash_erase(): wipe all KV entries including ota_txn */
        memset(s_kv, 0, sizeof(s_kv));
    }
    pthread_mutex_unlock(&s_kv_mu);
}

static kv_entry_t *kv_find(const char *key, bool create)
{
    kv_entry_t *free_slot = NULL;
    for (int i = 0; i < KV_MAX_ENTRIES; i++) {
        if (s_kv[i].used && strncmp(s_kv[i].key, key, KV_MAX_KEY) == 0) {
            return &s_kv[i];
        }
        if (!s_kv[i].used && !free_slot) {
            free_slot = &s_kv[i];
        }
    }
    if (create && free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        strncpy(free_slot->key, key, KV_MAX_KEY - 1);
        free_slot->used = true;
        return free_slot;
    }
    return NULL;
}

static orb_kv_err_t kv_get_typed(const char *key, kv_type_t expect_type, void *buf, size_t *io_size)
{
    if (!key || !buf || !io_size) return ORB_KV_ERR_ARG;
    pthread_mutex_lock(&s_kv_mu);
    if (kv_fault_hit_locked(key, false)) {
        pthread_mutex_unlock(&s_kv_mu);
        return ORB_KV_ERR_IO;
    }
    kv_entry_t *e = kv_find(key, false);
    if (!e || e->type != expect_type) {
        pthread_mutex_unlock(&s_kv_mu);
        return ORB_KV_NOT_FOUND;
    }
    if (e->len > *io_size) {
        *io_size = e->len;
        pthread_mutex_unlock(&s_kv_mu);
        return ORB_KV_ERR_SPACE;
    }
    if (e->len > 0) memcpy(buf, e->data, e->len);
    *io_size = e->len;
    pthread_mutex_unlock(&s_kv_mu);
    return ORB_KV_OK;
}

static orb_kv_err_t kv_set_typed(const char *key, kv_type_t type, const void *data, size_t size)
{
    if (!key || !data) return ORB_KV_ERR_ARG;
    if (size > KV_MAX_VAL) return ORB_KV_ERR_SPACE;
    pthread_mutex_lock(&s_kv_mu);
    if (kv_fault_hit_locked(key, true)) {
        pthread_mutex_unlock(&s_kv_mu);
        return ORB_KV_ERR_IO;
    }
    kv_entry_t *e = kv_find(key, true);
    if (!e) {
        pthread_mutex_unlock(&s_kv_mu);
        return ORB_KV_ERR_SPACE;
    }
    if (size > 0) memcpy(e->data, data, size);
    e->len  = size;
    e->type = type;
    pthread_mutex_unlock(&s_kv_mu);
    return ORB_KV_OK;
}

orb_kv_err_t orb_platform_kv_get_blob_ex(const char *key, void *buf, size_t *io_size)
{
    return kv_get_typed(key, KV_TYPE_BLOB, buf, io_size);
}

orb_kv_err_t orb_platform_kv_set_blob_ex(const char *key, const void *data, size_t size)
{
    return kv_set_typed(key, KV_TYPE_BLOB, data, size);
}

orb_kv_err_t orb_platform_kv_get_i32_ex(const char *key, int32_t *out_val)
{
    if (!key || !out_val) return ORB_KV_ERR_ARG;
    size_t sz = sizeof(int32_t);
    orb_kv_err_t rc = kv_get_typed(key, KV_TYPE_I32, out_val, &sz);
    if (rc == ORB_KV_OK && sz != sizeof(int32_t)) return ORB_KV_ERR_IO;
    return rc;
}

orb_kv_err_t orb_platform_kv_set_i32_ex(const char *key, int32_t val)
{
    if (!key) return ORB_KV_ERR_ARG;
    return kv_set_typed(key, KV_TYPE_I32, &val, sizeof(val));
}

orb_kv_err_t orb_platform_kv_get_str_ex(const char *key, char *buf, size_t buf_size)
{
    if (!key || !buf || buf_size == 0) return ORB_KV_ERR_ARG;
    size_t sz = buf_size - 1;
    orb_kv_err_t rc = kv_get_typed(key, KV_TYPE_STR, buf, &sz);
    if (rc == ORB_KV_OK) {
        buf[sz] = '\0';
    }
    return rc;
}

orb_kv_err_t orb_platform_kv_set_str_ex(const char *key, const char *val)
{
    if (!key || !val) return ORB_KV_ERR_ARG;
    return kv_set_typed(key, KV_TYPE_STR, val, strlen(val));
}

orb_kv_err_t orb_platform_kv_erase_ex(const char *key)
{
    if (!key) return ORB_KV_ERR_ARG;
    pthread_mutex_lock(&s_kv_mu);
    if (kv_fault_hit_locked(key, true)) {
        pthread_mutex_unlock(&s_kv_mu);
        return ORB_KV_ERR_IO;
    }
    kv_entry_t *e = kv_find(key, false);
    if (!e) {
        pthread_mutex_unlock(&s_kv_mu);
        return ORB_KV_NOT_FOUND;
    }
    memset(e->data, 0, sizeof(e->data));
    e->len  = 0;
    e->type = KV_TYPE_NONE;
    e->used = false;
    pthread_mutex_unlock(&s_kv_mu);
    return ORB_KV_OK;
}

bool orb_platform_kv_get_i32(const char *key, int32_t *out_val)
{
    return orb_platform_kv_get_i32_ex(key, out_val) == ORB_KV_OK;
}

bool orb_platform_kv_set_i32(const char *key, int32_t val)
{
    return orb_platform_kv_set_i32_ex(key, val) == ORB_KV_OK;
}

bool orb_platform_kv_get_str(const char *key, char *buf, size_t buf_size)
{
    return orb_platform_kv_get_str_ex(key, buf, buf_size) == ORB_KV_OK;
}

bool orb_platform_kv_set_str(const char *key, const char *val)
{
    return orb_platform_kv_set_str_ex(key, val) == ORB_KV_OK;
}

bool orb_platform_kv_get_blob(const char *key, void *buf, size_t *io_size)
{
    return orb_platform_kv_get_blob_ex(key, buf, io_size) == ORB_KV_OK;
}

bool orb_platform_kv_set_blob(const char *key, const void *data, size_t size)
{
    return orb_platform_kv_set_blob_ex(key, data, size) == ORB_KV_OK;
}

bool orb_platform_kv_erase(const char *key)
{
    orb_kv_err_t rc = orb_platform_kv_erase_ex(key);
    return (rc == ORB_KV_OK || rc == ORB_KV_NOT_FOUND);
}

bool orb_platform_power_read(orb_power_status_t *out)
{
    if (!out) return false;
    *out = s_batt;
    return true;
}

void orb_platform_set_brightness(uint8_t percent)
{
    uint8_t clamped = percent > 100 ? 100 : percent;
    if (s_brightness != clamped) {
        s_brightness = clamped;
        s_display_dirty = true;
    }
}
