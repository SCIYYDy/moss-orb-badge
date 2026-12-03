#include "sim_platform.h"
#include "sim_audio.h"
#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BTN_QUEUE_CAP 32
#define KV_MAX_ENTRIES 64
#define KV_MAX_KEY 32
#define KV_MAX_VAL 256

typedef struct {
    char   key[KV_MAX_KEY];
    uint8_t data[KV_MAX_VAL];
    size_t len;
    bool   used;
} kv_entry_t;

static bool      s_headless = false;
static uint32_t  s_virtual_ms = 0;
static uint64_t  s_boot_ticks = 0;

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

/* In-memory KV store */
static kv_entry_t s_kv[KV_MAX_ENTRIES];
static uint8_t    s_brightness = 100;

/* Audio playback & capture delegated to sim_audio.c (unified 16 kHz SDL2 mixer) */

void sim_platform_shutdown(void)
{
    sim_audio_shutdown();
}

void sim_platform_init(bool headless)
{
    s_headless = headless;
    s_virtual_ms = 0;
    s_boot_ticks = headless ? 0 : SDL_GetTicks64();
    s_btn_head = 0;
    s_btn_tail = 0;
    s_tilt_x = 0.0f;
    s_tilt_y = 0.0f;
    s_flipped = false;
    s_shake_remain_ms = 0;
    s_shake_phase = 0.0f;
    memset(s_kv, 0, sizeof(s_kv));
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
    if (s_shake_remain_ms > 0) {
        s_shake_remain_ms -= (int32_t)dt_ms;
        if (s_shake_remain_ms < 0) s_shake_remain_ms = 0;
        s_shake_phase += (float)dt_ms * 0.06f;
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

void sim_platform_trigger_flip(void)
{
    s_flipped = !s_flipped;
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
    if (s_headless) {
        return s_virtual_ms;
    }
    return (uint32_t)(SDL_GetTicks64() - s_boot_ticks);
}

bool orb_platform_wall_time(orb_wall_time_t *out)
{
    if (!out) return false;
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

bool orb_platform_kv_get_i32(const char *key, int32_t *out_val)
{
    size_t sz = sizeof(int32_t);
    return out_val && orb_platform_kv_get_blob(key, out_val, &sz) && sz == sizeof(int32_t);
}

bool orb_platform_kv_set_i32(const char *key, int32_t val)
{
    return orb_platform_kv_set_blob(key, &val, sizeof(val));
}

bool orb_platform_kv_get_str(const char *key, char *buf, size_t buf_size)
{
    if (!buf || buf_size == 0) return false;
    size_t sz = buf_size - 1;
    if (!orb_platform_kv_get_blob(key, buf, &sz)) return false;
    buf[sz] = '\0';
    return true;
}

bool orb_platform_kv_set_str(const char *key, const char *val)
{
    if (!val) return false;
    return orb_platform_kv_set_blob(key, val, strlen(val));
}

bool orb_platform_kv_get_blob(const char *key, void *buf, size_t *io_size)
{
    if (!key || !buf || !io_size) return false;
    kv_entry_t *e = kv_find(key, false);
    if (!e || e->len > *io_size) return false;
    memcpy(buf, e->data, e->len);
    *io_size = e->len;
    return true;
}

bool orb_platform_kv_set_blob(const char *key, const void *data, size_t size)
{
    if (!key || !data || size > KV_MAX_VAL) return false;
    kv_entry_t *e = kv_find(key, true);
    if (!e) return false;
    memcpy(e->data, data, size);
    e->len = size;
    return true;
}

bool orb_platform_kv_erase(const char *key)
{
    kv_entry_t *e = kv_find(key, false);
    if (!e) return false;
    e->used = false;
    return true;
}

bool orb_platform_power_read(orb_power_status_t *out)
{
    if (!out) return false;
    out->percent = 86;
    out->charging = false;
    out->usb_present = true;
    return true;
}

void orb_platform_set_brightness(uint8_t percent)
{
    s_brightness = percent > 100 ? 100 : percent;
}
