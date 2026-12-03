#include "sim_platform.h"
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

/* SDL2 Audio playback for tactile-replacement short SFX (interactive mode only) */
typedef struct {
    uint8_t *buf;
    uint32_t len;
    bool     from_sdl_wav;
} sim_sfx_clip_t;

static SDL_AudioDeviceID s_audio_dev = 0;
static sim_sfx_clip_t    s_clips[4];

static bool load_wav_candidates(sim_sfx_clip_t *clip, const char *filename)
{
    static const char *prefixes[] = {
        "assets/sfx/",
        "../assets/sfx/",
        "../../assets/sfx/",
        "../../../assets/sfx/",
    };
    SDL_AudioSpec spec;
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        char path[256];
        snprintf(path, sizeof(path), "%s%s", prefixes[i], filename);
        if (SDL_LoadWAV(path, &spec, &clip->buf, &clip->len) != NULL) {
            clip->from_sdl_wav = true;
            return true;
        }
    }
    return false;
}

static void synth_fallback_clip(sim_sfx_clip_t *clip, float f0, float f1, float dur_ms, float gain)
{
    const int sr = 22050;
    int n = (int)((float)sr * dur_ms / 1000.0f);
    int16_t *pcm = (int16_t *)malloc((size_t)n * sizeof(int16_t));
    if (!pcm) return;
    for (int i = 0; i < n; i++) {
        float t = (float)i / (float)sr;
        float u = (float)i / (float)n;
        float atk = t < 0.0015f ? (t / 0.0015f) : 1.0f;
        float env = atk * expf(-t / (dur_ms * 0.00028f));
        float freq = f0 + (f1 - f0) * u;
        float s = sinf(6.2831853f * freq * t) * env * gain;
        pcm[i] = (int16_t)(s * 32767.0f);
    }
    clip->buf = (uint8_t *)pcm;
    clip->len = (uint32_t)((size_t)n * sizeof(int16_t));
    clip->from_sdl_wav = false;
}

static void init_sim_audio(void)
{
    SDL_AudioSpec want;
    SDL_zero(want);
    want.freq = 22050;
    want.format = AUDIO_S16LSB;
    want.channels = 1;
    want.samples = 256;

    s_audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
    if (s_audio_dev == 0) {
        fprintf(stderr, "[sim-audio] SDL_OpenAudioDevice unavailable: %s\n", SDL_GetError());
        return;
    }

    if (!load_wav_candidates(&s_clips[ORB_SOUND_TICK], "fb_tick.wav")) {
        synth_fallback_clip(&s_clips[ORB_SOUND_TICK], 1480.0f, 1060.0f, 22.0f, 0.50f);
    }
    if (!load_wav_candidates(&s_clips[ORB_SOUND_SUCCESS], "fb_success.wav")) {
        synth_fallback_clip(&s_clips[ORB_SOUND_SUCCESS], 1046.5f, 1568.0f, 38.0f, 0.45f);
    }
    if (!load_wav_candidates(&s_clips[ORB_SOUND_WARN], "fb_warn.wav")) {
        synth_fallback_clip(&s_clips[ORB_SOUND_WARN], 360.0f, 210.0f, 38.0f, 0.55f);
    }
    /* Subtle softer back cue */
    synth_fallback_clip(&s_clips[ORB_SOUND_BACK], 780.0f, 540.0f, 22.0f, 0.35f);

    SDL_PauseAudioDevice(s_audio_dev, 0);
}

void sim_platform_shutdown(void)
{
    if (s_audio_dev != 0) {
        SDL_CloseAudioDevice(s_audio_dev);
        s_audio_dev = 0;
    }
    for (int i = 0; i < 4; i++) {
        if (s_clips[i].buf) {
            if (s_clips[i].from_sdl_wav) SDL_FreeWAV(s_clips[i].buf);
            else free(s_clips[i].buf);
            s_clips[i].buf = NULL;
            s_clips[i].len = 0;
        }
    }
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
    memset(s_clips, 0, sizeof(s_clips));
    if (!headless) {
        init_sim_audio();
    }
}

void sim_platform_advance_ms(uint32_t dt_ms)
{
    s_virtual_ms += dt_ms;
    sim_platform_tick(dt_ms);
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
    if (s_headless) return;
    int idx = (int)sound;
    if (idx >= 0 && idx < 4 && s_audio_dev != 0 && s_clips[idx].buf && s_clips[idx].len > 0) {
        SDL_ClearQueuedAudio(s_audio_dev);
        SDL_QueueAudio(s_audio_dev, s_clips[idx].buf, s_clips[idx].len);
    }
}

void orb_platform_play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    if (s_headless || s_audio_dev == 0 || freq_hz == 0 || duration_ms == 0) return;
    if (duration_ms > 200) duration_ms = 200;
    sim_sfx_clip_t tmp = {0};
    synth_fallback_clip(&tmp, (float)freq_hz, (float)freq_hz, (float)duration_ms, 0.45f);
    if (tmp.buf) {
        SDL_ClearQueuedAudio(s_audio_dev);
        SDL_QueueAudio(s_audio_dev, tmp.buf, tmp.len);
        free(tmp.buf);
    }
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
