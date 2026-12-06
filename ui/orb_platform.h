#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_platform.h
 * @brief Platform abstraction contract required by platform-independent `ui/`.
 *
 * Implemented separately by:
 *   - `firmware/components/orb_hal/` (ESP32-S3-Touch-AMOLED-1.75C)
 *   - `sim/src/sim_platform.c`       (macOS SDL2 simulator)
 */

/** 6-axis IMU sample in screen-aligned coordinates. */
typedef struct {
    float ax;    /**< Acceleration X in g (+X = right on screen) */
    float ay;    /**< Acceleration Y in g (+Y = down on screen) */
    float az;    /**< Acceleration Z in g (+Z = out of screen; face-up ~= +1.0g) */
    float gx;    /**< Angular velocity X in deg/s */
    float gy;    /**< Angular velocity Y in deg/s */
    float gz;    /**< Angular velocity Z in deg/s */
    bool  valid; /**< True when hardware/simulator sample is fresh */
} orb_imu_data_t;

/** Physical button identifiers. */
typedef enum {
    ORB_BTN_PWR  = 0, /**< Power / Home key (GPIO3 on 1.75C; 'H' in simulator) */
    ORB_BTN_BOOT = 1, /**< Boot / utility key (GPIO0 on 1.75C; 'B' in simulator) */
} orb_btn_id_t;

/** Button event kinds emitted by orb_platform_btn_poll(). */
typedef enum {
    ORB_BTN_EVT_NONE        = 0,
    ORB_BTN_EVT_PRESS       = 1,
    ORB_BTN_EVT_RELEASE     = 2,
    ORB_BTN_EVT_SHORT_CLICK = 3,
    ORB_BTN_EVT_LONG_PRESS  = 4,
} orb_btn_event_type_t;

typedef struct {
    orb_btn_id_t         id;
    orb_btn_event_type_t type;
    uint32_t             timestamp_ms;
} orb_btn_event_t;

/** Built-in UI feedback sound cues (short 10-40ms tactile-replacement tones/WAVs). */
typedef enum {
    ORB_SOUND_TICK    = 0, /**< Crisp ~22ms soft click (carousel snap, tap enter, listen start) */
    ORB_SOUND_SUCCESS = 1, /**< Gentle ~38ms harmonic chime (timer done, completion) */
    ORB_SOUND_WARN    = 2, /**< Warm ~38ms damped low thud (collision, alert) */
    ORB_SOUND_BACK    = 3, /**< Subtle ~24ms soft return cue */
} orb_sound_id_t;

/** Wall-clock calendar time (no hardware RTC on 1.75C; valid after SNTP/host sync). */
typedef struct {
    int  year;
    int  month;  /**< 1..12 */
    int  day;    /**< 1..31 */
    int  hour;   /**< 0..23 */
    int  minute; /**< 0..59 */
    int  second; /**< 0..59 */
    bool valid;
} orb_wall_time_t;

/** Battery / PMIC summary (AXP2101 on device, mocked in simulator). */
typedef struct {
    int  percent;     /**< 0..100, or -1 if unknown */
    bool charging;
    bool usb_present;
} orb_power_status_t;

/* ---- Sensors & Input ---- */

/** Read latest 6-axis IMU sample. Returns false if unavailable. */
bool orb_platform_imu_read(orb_imu_data_t *out);

/** Pop next queued button event. Returns true if an event was returned. */
bool orb_platform_btn_poll(orb_btn_event_t *out);

/* ---- Audio Feedback ---- */

/** Play a predefined short UI feedback sound cue (non-blocking). */
void orb_platform_play_sound(orb_sound_id_t sound);

/** Play a simple sine/square tone at freq_hz for duration_ms (non-blocking). */
void orb_platform_play_tone(uint32_t freq_hz, uint32_t duration_ms);

/* ---- Time ---- */

/** Monotonic milliseconds since boot (never jumps backwards). */
uint32_t orb_platform_uptime_ms(void);

/** Wall-clock local time. Returns true if valid. */
bool orb_platform_wall_time(orb_wall_time_t *out);

/* ---- Key-Value Persistent Storage (NVS on ESP32, file/memory in sim) ---- */

bool orb_platform_kv_get_i32(const char *key, int32_t *out_val);
bool orb_platform_kv_set_i32(const char *key, int32_t val);

bool orb_platform_kv_get_str(const char *key, char *buf, size_t buf_size);
bool orb_platform_kv_set_str(const char *key, const char *val);

bool orb_platform_kv_get_blob(const char *key, void *buf, size_t *io_size);
bool orb_platform_kv_set_blob(const char *key, const void *data, size_t size);

bool orb_platform_kv_erase(const char *key);

/** Extended KV status codes distinguishing NOT_FOUND from real I/O errors. */
typedef enum {
    ORB_KV_OK        = 0,
    ORB_KV_NOT_FOUND = 1,
    ORB_KV_ERR_IO    = -1,
    ORB_KV_ERR_ARG   = -2,
    ORB_KV_ERR_SPACE = -3,
} orb_kv_err_t;

orb_kv_err_t orb_platform_kv_get_i32_ex(const char *key, int32_t *out_val);
orb_kv_err_t orb_platform_kv_set_i32_ex(const char *key, int32_t val);

orb_kv_err_t orb_platform_kv_get_str_ex(const char *key, char *buf, size_t buf_size);
orb_kv_err_t orb_platform_kv_set_str_ex(const char *key, const char *val);

orb_kv_err_t orb_platform_kv_get_blob_ex(const char *key, void *buf, size_t *io_size);
orb_kv_err_t orb_platform_kv_set_blob_ex(const char *key, const void *data, size_t size);

orb_kv_err_t orb_platform_kv_erase_ex(const char *key);

/* ---- Power & Display ---- */

bool orb_platform_power_read(orb_power_status_t *out);
void orb_platform_set_brightness(uint8_t percent);

#ifdef __cplusplus
}
#endif
