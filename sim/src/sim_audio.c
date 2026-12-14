#include "sim_audio.h"
#include "sim_audio_vpio.h"
#include "orb_platform.h"

#include <SDL.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* 128 KB playback ring buffer = 65536 samples = ~4.096 s @ 16 kHz mono s16le */
#define SIM_PLAY_RING_SAMPLES   65536U
#define SIM_SFX_BUF_SAMPLES     8192U   /* Up to 512 ms UI cue @ 16 kHz */
#define SIM_PA_IDLE_TAIL_MS     200U
#define SIM_PA_IDLE_SAMPLES     ((ORB_AUDIO_SAMPLE_RATE * SIM_PA_IDLE_TAIL_MS) / 1000U)
#define SIM_VAD_RMS_THRESHOLD   0.015f

typedef struct {
    int16_t *pcm;
    size_t   samples;
} sim_clip_16k_t;

static pthread_mutex_t s_play_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_mic_mtx  = PTHREAD_MUTEX_INITIALIZER;

static bool     s_inited          = false;
static bool     s_headless        = false;
static bool     s_sdl_audio_up    = false;
static bool     s_aec_enabled     = true;
static bool     s_vpio_active     = false;

/* Playback stream ring buffer */
static int16_t  s_play_ring[SIM_PLAY_RING_SAMPLES];
static size_t   s_play_head       = 0;
static size_t   s_play_tail       = 0;
static size_t   s_play_count      = 0;
static uint64_t s_played_samples  = 0;
static float    s_play_rms        = 0.0f;
static uint8_t  s_volume          = 80;
static bool     s_pa_enabled      = false;
static uint32_t s_pa_idle_samples = 0;
static bool     s_flush_pending   = false;

/* Mixed UI feedback SFX buffer */
static int16_t  s_sfx_buf[SIM_SFX_BUF_SAMPLES];
static size_t   s_sfx_pos         = 0;
static size_t   s_sfx_len         = 0;
static sim_clip_16k_t s_sfx_clips[4];

/* SDL playback device & resampler */
static SDL_AudioDeviceID s_play_dev    = 0;
static SDL_AudioStream  *s_play_stream = NULL;
static SDL_AudioSpec     s_play_spec;

/* Microphone capture state */
static char               s_mic_file_path[512];
static bool               s_has_mic_file     = false;
static int16_t           *s_mic_file_pcm     = NULL;
static size_t             s_mic_file_samples = 0;
static size_t             s_mic_file_pos     = 0;
static bool               s_mic_eof_logged   = false;

static bool               s_mic_running      = false;
static orb_audio_mic_cb_t s_mic_cb           = NULL;
static void              *s_mic_cb_ctx       = NULL;
static float              s_mic_rms          = 0.0f;
static bool               s_mic_use_file     = false;
static bool               s_mic_vad_enabled  = true;

/* SDL live capture device & resampler */
static SDL_AudioDeviceID  s_cap_dev          = 0;
static SDL_AudioStream   *s_cap_stream       = NULL;
static SDL_AudioSpec      s_cap_spec;

/* File-input real-time feeder thread */
static pthread_t          s_mic_thread;
static bool               s_mic_thread_alive = false;

/* Headless virtual clock accumulators */
static uint32_t           s_headless_mic_acc_ms  = 0;
static uint32_t           s_headless_play_acc_ms = 0;

/* ---- Utility Helpers ---- */

static inline int16_t clamp_i16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static float compute_rms_i16(const int16_t *pcm, size_t n)
{
    if (!pcm || n == 0) return 0.0f;
    double sum_sq = 0.0;
    for (size_t i = 0; i < n; i++) {
        double v = (double)pcm[i] / 32768.0;
        sum_sq += v * v;
    }
    float rms = (float)sqrt(sum_sq / (double)n);
    if (rms > 1.0f) rms = 1.0f;
    return rms;
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/* Linear-interpolation resampler from src_rate mono float/i16 to 16 kHz mono s16le */
static bool resample_mono_f32_to_16k(const float *src, size_t src_frames, uint32_t src_rate,
                                     int16_t **out_pcm, size_t *out_samples)
{
    if (!src || src_frames == 0 || src_rate == 0 || !out_pcm || !out_samples) {
        return false;
    }
    size_t dst_frames = (size_t)(((uint64_t)src_frames * ORB_AUDIO_SAMPLE_RATE + (src_rate / 2)) / src_rate);
    if (dst_frames == 0) dst_frames = 1;

    int16_t *dst = (int16_t *)malloc(dst_frames * sizeof(int16_t));
    if (!dst) return false;

    if (src_rate == ORB_AUDIO_SAMPLE_RATE) {
        for (size_t i = 0; i < dst_frames; i++) {
            float s = src[i < src_frames ? i : src_frames - 1];
            dst[i] = clamp_i16((int32_t)lroundf(s * 32767.0f));
        }
    } else {
        double ratio = (double)src_rate / (double)ORB_AUDIO_SAMPLE_RATE;
        for (size_t i = 0; i < dst_frames; i++) {
            double pos = (double)i * ratio;
            size_t idx0 = (size_t)pos;
            size_t idx1 = idx0 + 1;
            if (idx0 >= src_frames) idx0 = src_frames - 1;
            if (idx1 >= src_frames) idx1 = src_frames - 1;
            double frac = pos - (double)idx0;
            double s = (double)src[idx0] * (1.0 - frac) + (double)src[idx1] * frac;
            dst[i] = clamp_i16((int32_t)llround(s * 32767.0));
        }
    }

    *out_pcm = dst;
    *out_samples = dst_frames;
    return true;
}

/* ---- Standalone RIFF/WAV Reader & Writer (works with or without SDL audio) ---- */

bool sim_audio_write_wav_16k(const char *path, const int16_t *pcm, size_t samples)
{
    if (!path || (!pcm && samples > 0)) return false;
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "[sim-audio] cannot open '%s' for writing: %s\n", path, strerror(errno));
        return false;
    }

    uint32_t data_bytes = (uint32_t)(samples * sizeof(int16_t));
    uint32_t riff_size  = 36U + data_bytes;
    uint8_t  hdr[44];

    memcpy(hdr + 0,  "RIFF", 4);
    write_le32(hdr + 4, riff_size);
    memcpy(hdr + 8,  "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    write_le32(hdr + 16, 16);                                /* PCM chunk size */
    write_le16(hdr + 20, 1);                                 /* AudioFormat = PCM */
    write_le16(hdr + 22, ORB_AUDIO_CHANNELS);                /* Mono */
    write_le32(hdr + 24, ORB_AUDIO_SAMPLE_RATE);             /* 16000 Hz */
    write_le32(hdr + 28, ORB_AUDIO_SAMPLE_RATE * 2U);        /* ByteRate */
    write_le16(hdr + 32, 2);                                 /* BlockAlign */
    write_le16(hdr + 34, ORB_AUDIO_BITS_PER_SAMPLE);         /* 16-bit */
    memcpy(hdr + 36, "data", 4);
    write_le32(hdr + 40, data_bytes);

    bool ok = (fwrite(hdr, 1, sizeof(hdr), fp) == sizeof(hdr));
    if (ok && samples > 0) {
        ok = (fwrite(pcm, sizeof(int16_t), samples, fp) == samples);
    }
    fclose(fp);
    return ok;
}

bool sim_audio_load_wav_16k(const char *path, int16_t **out_pcm, size_t *out_samples)
{
    if (!path || !out_pcm || !out_samples) return false;
    *out_pcm = NULL;
    *out_samples = 0;

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "[sim-audio] cannot open WAV '%s': %s\n", path, strerror(errno));
        return false;
    }

    fseek(fp, 0, SEEK_END);
    long file_sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (file_sz < 44) {
        fclose(fp);
        fprintf(stderr, "[sim-audio] WAV '%s' too small (%ld bytes)\n", path, file_sz);
        return false;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)file_sz);
    if (!buf) {
        fclose(fp);
        return false;
    }
    if (fread(buf, 1, (size_t)file_sz, fp) != (size_t)file_sz) {
        free(buf);
        fclose(fp);
        return false;
    }
    fclose(fp);

    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        free(buf);
        fprintf(stderr, "[sim-audio] '%s' is not a RIFF/WAVE file\n", path);
        return false;
    }

    uint16_t audio_fmt = 0;
    uint16_t channels  = 0;
    uint32_t sample_rate = 0;
    uint16_t bits_per_sample = 0;
    const uint8_t *data_ptr = NULL;
    uint32_t data_size = 0;

    size_t off = 12;
    while (off + 8 <= (size_t)file_sz) {
        const uint8_t *id = buf + off;
        uint32_t sz = read_le32(buf + off + 4);
        off += 8;
        if (off + sz > (size_t)file_sz) {
            sz = (uint32_t)((size_t)file_sz - off);
        }
        if (memcmp(id, "fmt ", 4) == 0 && sz >= 16) {
            audio_fmt       = read_le16(buf + off + 0);
            channels        = read_le16(buf + off + 2);
            sample_rate     = read_le32(buf + off + 4);
            bits_per_sample = read_le16(buf + off + 14);
        } else if (memcmp(id, "data", 4) == 0) {
            data_ptr  = buf + off;
            data_size = sz;
        }
        off += sz + (sz & 1U);
    }

    if (!data_ptr || data_size == 0 || channels == 0 || sample_rate == 0 ||
        (audio_fmt != 1 && audio_fmt != 3)) {
        free(buf);
        fprintf(stderr, "[sim-audio] unsupported WAV format in '%s' (fmt=%u ch=%u sr=%u bits=%u)\n",
                path, audio_fmt, channels, sample_rate, bits_per_sample);
        return false;
    }

    size_t bytes_per_sample = bits_per_sample / 8U;
    size_t frame_bytes = bytes_per_sample * channels;
    if (frame_bytes == 0) {
        free(buf);
        return false;
    }
    size_t src_frames = data_size / frame_bytes;
    float *mono = (float *)malloc(src_frames * sizeof(float));
    if (!mono) {
        free(buf);
        return false;
    }

    for (size_t i = 0; i < src_frames; i++) {
        float acc = 0.0f;
        const uint8_t *fp_in = data_ptr + i * frame_bytes;
        for (uint16_t ch = 0; ch < channels; ch++) {
            const uint8_t *sp = fp_in + ch * bytes_per_sample;
            float s = 0.0f;
            if (audio_fmt == 1 && bits_per_sample == 16) {
                int16_t v = (int16_t)read_le16(sp);
                s = (float)v / 32768.0f;
            } else if (audio_fmt == 1 && bits_per_sample == 8) {
                s = ((float)sp[0] - 128.0f) / 128.0f;
            } else if (audio_fmt == 1 && bits_per_sample == 24) {
                int32_t v = (int32_t)((uint32_t)sp[0] | ((uint32_t)sp[1] << 8) | ((uint32_t)sp[2] << 16));
                if (v & 0x800000) v |= ~0xFFFFFF;
                s = (float)v / 8388608.0f;
            } else if (audio_fmt == 1 && bits_per_sample == 32) {
                int32_t v = (int32_t)read_le32(sp);
                s = (float)v / 2147483648.0f;
            } else if (audio_fmt == 3 && bits_per_sample == 32) {
                float fv = 0.0f;
                memcpy(&fv, sp, sizeof(float));
                s = fv;
            }
            acc += s;
        }
        mono[i] = acc / (float)channels;
    }

    bool ok = resample_mono_f32_to_16k(mono, src_frames, sample_rate, out_pcm, out_samples);
    free(mono);
    free(buf);
    return ok;
}

/* ---- Built-in UI Feedback SFX Clips (resampled to 16 kHz once) ---- */

static bool load_sfx_wav_16k(sim_clip_16k_t *clip, const char *filename)
{
    static const char *prefixes[] = {
        "assets/sfx/",
        "../assets/sfx/",
        "../../assets/sfx/",
        "../../../assets/sfx/",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        char path[256];
        snprintf(path, sizeof(path), "%s%s", prefixes[i], filename);
        if (access(path, R_OK) == 0) {
            if (sim_audio_load_wav_16k(path, &clip->pcm, &clip->samples)) {
                return true;
            }
        }
    }
    return false;
}

static void synth_sfx_clip_16k(sim_clip_16k_t *clip, float f0, float f1, float dur_ms, float gain)
{
    size_t n = (size_t)((float)ORB_AUDIO_SAMPLE_RATE * dur_ms / 1000.0f);
    if (n == 0) n = 1;
    int16_t *pcm = (int16_t *)malloc(n * sizeof(int16_t));
    if (!pcm) return;

    for (size_t i = 0; i < n; i++) {
        float t = (float)i / (float)ORB_AUDIO_SAMPLE_RATE;
        float u = (float)i / (float)n;
        float atk = t < 0.0015f ? (t / 0.0015f) : 1.0f;
        float env = atk * expf(-t / (dur_ms * 0.00028f));
        float freq = f0 + (f1 - f0) * u;
        float s = sinf(2.0f * (float)M_PI * freq * t) * env * gain;
        pcm[i] = clamp_i16((int32_t)lroundf(s * 32767.0f));
    }
    clip->pcm = pcm;
    clip->samples = n;
}

static void init_sfx_clips(void)
{
    if (!load_sfx_wav_16k(&s_sfx_clips[ORB_SOUND_TICK], "fb_tick.wav")) {
        synth_sfx_clip_16k(&s_sfx_clips[ORB_SOUND_TICK], 1480.0f, 1060.0f, 22.0f, 0.50f);
    }
    if (!load_sfx_wav_16k(&s_sfx_clips[ORB_SOUND_SUCCESS], "fb_success.wav")) {
        synth_sfx_clip_16k(&s_sfx_clips[ORB_SOUND_SUCCESS], 1046.5f, 1568.0f, 38.0f, 0.45f);
    }
    if (!load_sfx_wav_16k(&s_sfx_clips[ORB_SOUND_WARN], "fb_warn.wav")) {
        synth_sfx_clip_16k(&s_sfx_clips[ORB_SOUND_WARN], 360.0f, 210.0f, 38.0f, 0.55f);
    }
    synth_sfx_clip_16k(&s_sfx_clips[ORB_SOUND_BACK], 780.0f, 540.0f, 22.0f, 0.35f);
}

static void free_sfx_clips(void)
{
    for (int i = 0; i < 4; i++) {
        free(s_sfx_clips[i].pcm);
        s_sfx_clips[i].pcm = NULL;
        s_sfx_clips[i].samples = 0;
    }
}

/* ---- Core 16 kHz Playback Mixer (Stream + UI Feedback SFX) ---- */

static void render_mixed_16k_locked(int16_t *out, size_t n)
{
    bool any_stream = false;
    bool any_sfx    = false;
    float vol_scale = 0.0f;
    if (s_volume > 0) {
        /* Match firmware ES8311 perceptual dB curve (-30.4 dB @ 10% -> 0 dB @ 100%) */
        float db = -30.4f + ((float)((int)s_volume - 10) * 30.4f / 90.0f);
        if (db > 0.0f) db = 0.0f;
        vol_scale = powf(10.0f, db / 20.0f);
    }

    for (size_t i = 0; i < n; i++) {
        bool has_stream = (s_play_count > 0);
        bool has_sfx    = (s_sfx_pos < s_sfx_len);
        int32_t s_stream = 0;
        int32_t s_sfx    = 0;

        if (has_stream) {
            s_stream = s_play_ring[s_play_head];
            s_play_head = (s_play_head + 1U) % SIM_PLAY_RING_SAMPLES;
            s_play_count--;
            s_played_samples++;
            any_stream = true;
        }
        if (has_sfx) {
            s_sfx = s_sfx_buf[s_sfx_pos++];
            any_sfx = true;
            if (s_sfx_pos >= s_sfx_len) {
                s_sfx_pos = 0;
                s_sfx_len = 0;
            }
        }

        int32_t mixed = 0;
        if (has_stream && has_sfx) {
            /* Coexistence policy: additive mix with gentle -3 dB ducking on stream */
            mixed = (s_stream * 7) / 10 + s_sfx;
        } else if (has_stream) {
            mixed = s_stream;
        } else if (has_sfx) {
            mixed = s_sfx;
        }

        mixed = (int32_t)lroundf((float)mixed * vol_scale);
        out[i] = clamp_i16(mixed);
    }

    if (any_stream || any_sfx) {
        s_pa_enabled = true;
        s_pa_idle_samples = 0;
        s_play_rms = compute_rms_i16(out, n);
    } else {
        s_play_rms = 0.0f;
        if (s_pa_enabled) {
            s_pa_idle_samples += (uint32_t)n;
            if (s_pa_idle_samples >= SIM_PA_IDLE_SAMPLES) {
                s_pa_enabled = false;
                s_pa_idle_samples = 0;
            }
        }
    }
}

static void SDLCALL sdl_play_callback(void *userdata, Uint8 *stream, int len)
{
    (void)userdata;
    if (!s_play_stream || len <= 0) {
        memset(stream, 0, (size_t)len);
        return;
    }

    pthread_mutex_lock(&s_play_mtx);
    if (s_flush_pending) {
        SDL_AudioStreamClear(s_play_stream);
        s_flush_pending = false;
    }

    while (SDL_AudioStreamAvailable(s_play_stream) < len) {
        int16_t frame[ORB_AUDIO_FRAME_SAMPLES];
        render_mixed_16k_locked(frame, ORB_AUDIO_FRAME_SAMPLES);
        if (SDL_AudioStreamPut(s_play_stream, frame, (int)sizeof(frame)) < 0) {
            break;
        }
    }
    pthread_mutex_unlock(&s_play_mtx);

    int got = SDL_AudioStreamGet(s_play_stream, stream, len);
    if (got < 0) got = 0;
    if (got < len) {
        memset(stream + got, 0, (size_t)(len - got));
    }
}

/* ---- Core 16 kHz Microphone Delivery ---- */

static void deliver_mic_frame(const int16_t *pcm_320, bool aec_active)
{
    float rms = compute_rms_i16(pcm_320, ORB_AUDIO_FRAME_SAMPLES);

    orb_audio_mic_cb_t cb = NULL;
    void *ctx = NULL;
    bool vad_en = true;

    pthread_mutex_lock(&s_mic_mtx);
    s_mic_rms = rms;
    if (s_mic_running) {
        cb = s_mic_cb;
        ctx = s_mic_cb_ctx;
        vad_en = s_mic_vad_enabled;
    }
    pthread_mutex_unlock(&s_mic_mtx);

    if (cb) {
        orb_audio_mic_frame_t frame = {
            .pcm          = pcm_320,
            .samples      = ORB_AUDIO_FRAME_SAMPLES,
            .rms          = rms,
            .vad_speech   = vad_en ? (rms >= SIM_VAD_RMS_THRESHOLD) : false,
            .aec_active   = aec_active,
            .timestamp_ms = orb_platform_uptime_ms(),
        };
        cb(&frame, ctx);
    }
}

static void vpio_render_cb(int16_t *out_pcm, size_t samples, void *user_ctx)
{
    (void)user_ctx;
    pthread_mutex_lock(&s_play_mtx);
    s_flush_pending = false;
    render_mixed_16k_locked(out_pcm, samples);
    pthread_mutex_unlock(&s_play_mtx);
}

static void vpio_capture_cb(const int16_t *in_pcm_320, size_t samples,
                            bool aec_active, void *user_ctx)
{
    (void)user_ctx;
    if (!in_pcm_320 || samples != ORB_AUDIO_FRAME_SAMPLES) return;
    pthread_mutex_lock(&s_mic_mtx);
    bool ignore = !s_mic_running || s_mic_use_file;
    pthread_mutex_unlock(&s_mic_mtx);
    if (ignore) return;
    deliver_mic_frame(in_pcm_320, aec_active);
}

static void next_mic_file_frame(int16_t *out_320)
{
    memset(out_320, 0, ORB_AUDIO_FRAME_BYTES);
    pthread_mutex_lock(&s_mic_mtx);
    if (s_mic_file_pcm && s_mic_file_pos < s_mic_file_samples) {
        size_t avail = s_mic_file_samples - s_mic_file_pos;
        size_t n = avail < ORB_AUDIO_FRAME_SAMPLES ? avail : ORB_AUDIO_FRAME_SAMPLES;
        memcpy(out_320, s_mic_file_pcm + s_mic_file_pos, n * sizeof(int16_t));
        s_mic_file_pos += n;
        if (s_mic_file_pos >= s_mic_file_samples && !s_mic_eof_logged) {
            s_mic_eof_logged = true;
            printf("[sim-audio] --mic-file reached EOF (%zu samples); emitting silence\n",
                   s_mic_file_samples);
        }
    }
    pthread_mutex_unlock(&s_mic_mtx);
}

static void *mic_file_thread_fn(void *arg)
{
    (void)arg;
    struct timespec next_ts;
    clock_gettime(CLOCK_MONOTONIC, &next_ts);

    while (true) {
        pthread_mutex_lock(&s_mic_mtx);
        bool keep = s_mic_running && s_mic_use_file;
        pthread_mutex_unlock(&s_mic_mtx);
        if (!keep) break;

        int16_t frame[ORB_AUDIO_FRAME_SAMPLES];
        next_mic_file_frame(frame);
        deliver_mic_frame(frame, false);

        /* Advance monotonic wake time by 20 ms */
        next_ts.tv_nsec += (long)ORB_AUDIO_FRAME_MS * 1000000L;
        while (next_ts.tv_nsec >= 1000000000L) {
            next_ts.tv_nsec -= 1000000000L;
            next_ts.tv_sec += 1;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        long diff_ns = (next_ts.tv_sec - now_ts.tv_sec) * 1000000000L +
                       (next_ts.tv_nsec - now_ts.tv_nsec);
        if (diff_ns > 0) {
            struct timespec req = {
                .tv_sec  = diff_ns / 1000000000L,
                .tv_nsec = diff_ns % 1000000000L,
            };
            nanosleep(&req, NULL);
        }
    }
    return NULL;
}

static void SDLCALL sdl_cap_callback(void *userdata, Uint8 *stream, int len)
{
    (void)userdata;
    if (!s_cap_stream || len <= 0) return;

    if (SDL_AudioStreamPut(s_cap_stream, stream, len) < 0) {
        return;
    }

    int16_t frame[ORB_AUDIO_FRAME_SAMPLES];
    while (SDL_AudioStreamAvailable(s_cap_stream) >= (int)ORB_AUDIO_FRAME_BYTES) {
        int got = SDL_AudioStreamGet(s_cap_stream, frame, (int)ORB_AUDIO_FRAME_BYTES);
        if (got == (int)ORB_AUDIO_FRAME_BYTES) {
            deliver_mic_frame(frame, false);
        } else {
            break;
        }
    }
}

/* ---- Simulator Control API ---- */

void sim_audio_set_mic_file(const char *wav_path)
{
    pthread_mutex_lock(&s_mic_mtx);
    free(s_mic_file_pcm);
    s_mic_file_pcm = NULL;
    s_mic_file_samples = 0;
    s_mic_file_pos = 0;
    s_mic_eof_logged = false;

    if (wav_path && wav_path[0] != '\0') {
        snprintf(s_mic_file_path, sizeof(s_mic_file_path), "%s", wav_path);
        s_has_mic_file = true;
        if (sim_audio_load_wav_16k(s_mic_file_path, &s_mic_file_pcm, &s_mic_file_samples)) {
            printf("[sim-audio] loaded --mic-file '%s' (%zu samples @ 16kHz, %.2fs)\n",
                   s_mic_file_path, s_mic_file_samples,
                   (double)s_mic_file_samples / (double)ORB_AUDIO_SAMPLE_RATE);
        } else {
            s_has_mic_file = false;
        }
    } else {
        s_mic_file_path[0] = '\0';
        s_has_mic_file = false;
    }
    pthread_mutex_unlock(&s_mic_mtx);
}

const char *sim_audio_get_mic_file(void)
{
    return s_has_mic_file ? s_mic_file_path : NULL;
}

void sim_audio_set_aec_enabled(bool enabled)
{
    s_aec_enabled = enabled;
}

bool sim_audio_is_aec_enabled(void)
{
    return s_inited ? s_vpio_active : s_aec_enabled;
}

bool sim_audio_init(bool headless)
{
    if (s_inited) {
        return true;
    }

    s_headless = headless;
    s_play_head = 0;
    s_play_tail = 0;
    s_play_count = 0;
    s_played_samples = 0;
    s_play_rms = 0.0f;
    s_pa_enabled = false;
    s_pa_idle_samples = 0;
    s_flush_pending = false;
    s_sfx_pos = 0;
    s_sfx_len = 0;
    s_mic_rms = 0.0f;
    s_headless_mic_acc_ms = 0;
    s_headless_play_acc_ms = 0;

    init_sfx_clips();

    const char *env_no_aec = getenv("ORB_SIM_NO_AEC");
    if (env_no_aec && strcmp(env_no_aec, "1") == 0) {
        s_aec_enabled = false;
    }
    s_vpio_active = false;

    if (!headless) {
#ifdef __APPLE__
        if (s_aec_enabled && !s_has_mic_file) {
            if (sim_audio_vpio_start(vpio_render_cb, vpio_capture_cb, NULL)) {
                s_vpio_active = true;
                printf("[sim-audio] macOS VoiceProcessingIO open: 16000Hz/1ch full-duplex (AEC=ON; pass --no-aec for SDL)\n");
            } else {
                fprintf(stderr, "[sim-audio] VoiceProcessingIO init failed; falling back to SDL2 (NO AEC)\n");
            }
        }
#endif
        if (!s_vpio_active) {
            if ((SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) == 0) {
                if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
                    fprintf(stderr, "[sim-audio] SDL_INIT_AUDIO failed: %s\n", SDL_GetError());
                } else {
                    s_sdl_audio_up = true;
                }
            } else {
                s_sdl_audio_up = true;
            }

            if (s_sdl_audio_up) {
                SDL_AudioSpec want;
                SDL_zero(want);
                want.freq     = ORB_AUDIO_SAMPLE_RATE;
                want.format   = AUDIO_S16LSB;
                want.channels = ORB_AUDIO_CHANNELS;
                want.samples  = 512;
                want.callback = sdl_play_callback;

                s_play_dev = SDL_OpenAudioDevice(
                    NULL, 0, &want, &s_play_spec,
                    SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_CHANNELS_CHANGE);
                if (s_play_dev == 0) {
                    fprintf(stderr, "[sim-audio] SDL playback device unavailable: %s\n", SDL_GetError());
                } else {
                    s_play_stream = SDL_NewAudioStream(
                        AUDIO_S16LSB, ORB_AUDIO_CHANNELS, ORB_AUDIO_SAMPLE_RATE,
                        s_play_spec.format, s_play_spec.channels, s_play_spec.freq);
                    if (!s_play_stream) {
                        fprintf(stderr, "[sim-audio] SDL_NewAudioStream(play) failed: %s\n", SDL_GetError());
                        SDL_CloseAudioDevice(s_play_dev);
                        s_play_dev = 0;
                    } else {
                        printf("[sim-audio] SDL playback open: hw=%dHz/%uch -> stream=16000Hz/1ch s16le%s\n",
                               s_play_spec.freq, s_play_spec.channels,
                               s_has_mic_file ? " (mic-file mode)" : " (--no-aec fallback)");
                        SDL_PauseAudioDevice(s_play_dev, 0);
                    }
                }
            }
        }
    }

    s_inited = true;
    return true;
}

void sim_audio_shutdown(void)
{
    if (!s_inited) return;

    orb_audio_mic_stop();

    if (s_vpio_active) {
        sim_audio_vpio_stop();
        s_vpio_active = false;
    }

    if (s_play_dev != 0) {
        SDL_CloseAudioDevice(s_play_dev);
        s_play_dev = 0;
    }
    if (s_play_stream) {
        SDL_FreeAudioStream(s_play_stream);
        s_play_stream = NULL;
    }

    free_sfx_clips();

    pthread_mutex_lock(&s_mic_mtx);
    free(s_mic_file_pcm);
    s_mic_file_pcm = NULL;
    s_mic_file_samples = 0;
    s_mic_file_pos = 0;
    s_has_mic_file = false;
    pthread_mutex_unlock(&s_mic_mtx);

    s_inited = false;
}

void sim_audio_headless_tick(uint32_t dt_ms)
{
    if (!s_inited || !s_headless || dt_ms == 0) return;

    /* Advance deterministic playback consumption in 20 ms chunks */
    s_headless_play_acc_ms += dt_ms;
    while (s_headless_play_acc_ms >= ORB_AUDIO_FRAME_MS) {
        s_headless_play_acc_ms -= ORB_AUDIO_FRAME_MS;
        int16_t discard[ORB_AUDIO_FRAME_SAMPLES];
        pthread_mutex_lock(&s_play_mtx);
        render_mixed_16k_locked(discard, ORB_AUDIO_FRAME_SAMPLES);
        pthread_mutex_unlock(&s_play_mtx);
    }

    /* Advance deterministic microphone frame callbacks every 20 ms */
    s_headless_mic_acc_ms += dt_ms;
    while (s_headless_mic_acc_ms >= ORB_AUDIO_FRAME_MS) {
        s_headless_mic_acc_ms -= ORB_AUDIO_FRAME_MS;
        pthread_mutex_lock(&s_mic_mtx);
        bool active = s_mic_running;
        pthread_mutex_unlock(&s_mic_mtx);
        if (active) {
            int16_t frame[ORB_AUDIO_FRAME_SAMPLES];
            next_mic_file_frame(frame);
            deliver_mic_frame(frame, false);
        }
    }
}

void sim_audio_play_sound(orb_sound_id_t sound)
{
    if (!s_inited || s_headless) return;
    int idx = (int)sound;
    if (idx < 0 || idx >= 4 || !s_sfx_clips[idx].pcm || s_sfx_clips[idx].samples == 0) {
        return;
    }
    size_t n = s_sfx_clips[idx].samples;
    if (n > SIM_SFX_BUF_SAMPLES) n = SIM_SFX_BUF_SAMPLES;

    pthread_mutex_lock(&s_play_mtx);
    memcpy(s_sfx_buf, s_sfx_clips[idx].pcm, n * sizeof(int16_t));
    s_sfx_pos = 0;
    s_sfx_len = n;
    s_pa_enabled = true;
    s_pa_idle_samples = 0;
    pthread_mutex_unlock(&s_play_mtx);
}

void sim_audio_play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    if (!s_inited || s_headless || freq_hz == 0 || duration_ms == 0) return;
    if (duration_ms > 200) duration_ms = 200;

    sim_clip_16k_t tmp = {0};
    synth_sfx_clip_16k(&tmp, (float)freq_hz, (float)freq_hz, (float)duration_ms, 0.45f);
    if (!tmp.pcm) return;

    size_t n = tmp.samples;
    if (n > SIM_SFX_BUF_SAMPLES) n = SIM_SFX_BUF_SAMPLES;

    pthread_mutex_lock(&s_play_mtx);
    memcpy(s_sfx_buf, tmp.pcm, n * sizeof(int16_t));
    s_sfx_pos = 0;
    s_sfx_len = n;
    s_pa_enabled = true;
    s_pa_idle_samples = 0;
    pthread_mutex_unlock(&s_play_mtx);

    free(tmp.pcm);
}

/* ---- ui/orb_platform_audio.h Implementation ---- */

bool orb_audio_init(void)
{
    if (s_inited) return true;
    return sim_audio_init(false);
}

bool orb_audio_is_ready(void)
{
    return s_inited;
}

bool orb_audio_mic_start(const orb_audio_mic_cfg_t *cfg, orb_audio_mic_cb_t cb, void *user_ctx)
{
    if (!s_inited) {
        orb_audio_init();
    }
    if (!cb) return false;

    orb_audio_mic_stop();

    orb_audio_mic_cfg_t def = ORB_AUDIO_MIC_CFG_DEFAULT();
    const orb_audio_mic_cfg_t *c = cfg ? cfg : &def;

    pthread_mutex_lock(&s_mic_mtx);
    s_mic_cb          = cb;
    s_mic_cb_ctx      = user_ctx;
    s_mic_vad_enabled = c->enable_vad;
    s_mic_rms         = 0.0f;
    s_mic_file_pos    = 0;
    s_mic_eof_logged  = false;
    s_mic_use_file    = s_has_mic_file || s_headless;
    s_mic_running     = true;
    pthread_mutex_unlock(&s_mic_mtx);

    if (s_headless) {
        s_headless_mic_acc_ms = 0;
        return true;
    }

    if (s_mic_use_file) {
        if (pthread_create(&s_mic_thread, NULL, mic_file_thread_fn, NULL) != 0) {
            pthread_mutex_lock(&s_mic_mtx);
            s_mic_running = false;
            pthread_mutex_unlock(&s_mic_mtx);
            return false;
        }
        s_mic_thread_alive = true;
        return true;
    }

    if (s_vpio_active) {
        sim_audio_vpio_set_bypass(!c->enable_aec);
        printf("[sim-audio] VoiceProcessingIO mic active: 16000Hz/1ch s16le (aec=%s, bypass_vp=%d)\n",
               c->enable_aec ? "ON" : "BYPASS", c->enable_aec ? 0 : 1);
        return true;
    }

    /* Live Mac SDL2 microphone capture */
    if (!s_sdl_audio_up) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
            s_sdl_audio_up = true;
        }
    }
    if (!s_sdl_audio_up) {
        fprintf(stderr, "[sim-audio] SDL audio unavailable for live mic capture\n");
        pthread_mutex_lock(&s_mic_mtx);
        s_mic_running = false;
        pthread_mutex_unlock(&s_mic_mtx);
        return false;
    }

    SDL_AudioSpec want;
    SDL_zero(want);
    want.freq     = ORB_AUDIO_SAMPLE_RATE;
    want.format   = AUDIO_S16LSB;
    want.channels = ORB_AUDIO_CHANNELS;
    want.samples  = 512;
    want.callback = sdl_cap_callback;

    s_cap_dev = SDL_OpenAudioDevice(
        NULL, 1, &want, &s_cap_spec,
        SDL_AUDIO_ALLOW_FREQUENCY_CHANGE |
        SDL_AUDIO_ALLOW_CHANNELS_CHANGE |
        SDL_AUDIO_ALLOW_FORMAT_CHANGE);
    if (s_cap_dev == 0) {
        fprintf(stderr, "[sim-audio] SDL mic open failed: %s\n", SDL_GetError());
        pthread_mutex_lock(&s_mic_mtx);
        s_mic_running = false;
        pthread_mutex_unlock(&s_mic_mtx);
        return false;
    }

    s_cap_stream = SDL_NewAudioStream(
        s_cap_spec.format, s_cap_spec.channels, s_cap_spec.freq,
        AUDIO_S16LSB, ORB_AUDIO_CHANNELS, ORB_AUDIO_SAMPLE_RATE);
    if (!s_cap_stream) {
        fprintf(stderr, "[sim-audio] SDL_NewAudioStream(cap) failed: %s\n", SDL_GetError());
        SDL_CloseAudioDevice(s_cap_dev);
        s_cap_dev = 0;
        pthread_mutex_lock(&s_mic_mtx);
        s_mic_running = false;
        pthread_mutex_unlock(&s_mic_mtx);
        return false;
    }

    printf("[sim-audio] SDL mic open: hw=%dHz/%uch/fmt=0x%x -> 16000Hz/1ch s16le (NO AEC; wear headphones)\n",
           s_cap_spec.freq, s_cap_spec.channels, (unsigned)s_cap_spec.format);
    SDL_PauseAudioDevice(s_cap_dev, 0);
    return true;
}

void orb_audio_mic_stop(void)
{
    pthread_mutex_lock(&s_mic_mtx);
    bool was_running = s_mic_running;
    s_mic_running = false;
    s_mic_cb      = NULL;
    s_mic_cb_ctx  = NULL;
    s_mic_rms     = 0.0f;
    pthread_mutex_unlock(&s_mic_mtx);

    if (!was_running && s_cap_dev == 0 && !s_mic_thread_alive) {
        return;
    }

    if (s_mic_thread_alive) {
        pthread_join(s_mic_thread, NULL);
        s_mic_thread_alive = false;
    }
    if (s_cap_dev != 0) {
        SDL_CloseAudioDevice(s_cap_dev);
        s_cap_dev = 0;
    }
    if (s_cap_stream) {
        SDL_FreeAudioStream(s_cap_stream);
        s_cap_stream = NULL;
    }
}

bool orb_audio_mic_is_running(void)
{
    pthread_mutex_lock(&s_mic_mtx);
    bool r = s_mic_running;
    pthread_mutex_unlock(&s_mic_mtx);
    return r;
}

float orb_audio_mic_get_rms(void)
{
    pthread_mutex_lock(&s_mic_mtx);
    float r = s_mic_rms;
    pthread_mutex_unlock(&s_mic_mtx);
    return r;
}

size_t orb_audio_play_write(const int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    if (!s_inited) {
        orb_audio_init();
    }
    if (!pcm || samples == 0) return 0;

    size_t written = 0;
    uint32_t waited_ms = 0;

    while (written < samples) {
        pthread_mutex_lock(&s_play_mtx);
        size_t free_space = SIM_PLAY_RING_SAMPLES - s_play_count;
        if (free_space > 0) {
            size_t to_copy = samples - written;
            if (to_copy > free_space) to_copy = free_space;

            size_t first = SIM_PLAY_RING_SAMPLES - s_play_tail;
            if (first > to_copy) first = to_copy;
            memcpy(&s_play_ring[s_play_tail], &pcm[written], first * sizeof(int16_t));
            if (to_copy > first) {
                memcpy(&s_play_ring[0], &pcm[written + first], (to_copy - first) * sizeof(int16_t));
            }
            s_play_tail = (s_play_tail + to_copy) % SIM_PLAY_RING_SAMPLES;
            s_play_count += to_copy;
            s_pa_enabled = true;
            s_pa_idle_samples = 0;
            written += to_copy;
            pthread_mutex_unlock(&s_play_mtx);
            continue;
        }
        pthread_mutex_unlock(&s_play_mtx);

        if (timeout_ms == 0 || waited_ms >= timeout_ms || s_headless) {
            break;
        }
        usleep(2000);
        waited_ms += 2;
    }

    return written;
}

uint64_t orb_audio_play_flush(void)
{
    pthread_mutex_lock(&s_play_mtx);
    s_play_head = 0;
    s_play_tail = 0;
    s_play_count = 0;
    s_play_rms = 0.0f;
    s_flush_pending = true;
    uint64_t snapshot = s_played_samples;
    pthread_mutex_unlock(&s_play_mtx);
    return snapshot;
}

uint64_t orb_audio_play_get_played_samples(void)
{
    pthread_mutex_lock(&s_play_mtx);
    uint64_t v = s_played_samples;
    pthread_mutex_unlock(&s_play_mtx);
    return v;
}

uint32_t orb_audio_play_get_played_ms(void)
{
    return (uint32_t)((orb_audio_play_get_played_samples() * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
}

void orb_audio_play_reset_played_samples(void)
{
    pthread_mutex_lock(&s_play_mtx);
    s_played_samples = 0;
    pthread_mutex_unlock(&s_play_mtx);
}

size_t orb_audio_play_get_buffered_samples(void)
{
    pthread_mutex_lock(&s_play_mtx);
    size_t c = s_play_count;
    pthread_mutex_unlock(&s_play_mtx);
    return c;
}

bool orb_audio_play_is_active(void)
{
    pthread_mutex_lock(&s_play_mtx);
    bool active = (s_play_count > 0) || (s_sfx_pos < s_sfx_len) || s_pa_enabled;
    pthread_mutex_unlock(&s_play_mtx);
    return active;
}

float orb_audio_play_get_rms(void)
{
    pthread_mutex_lock(&s_play_mtx);
    float r = s_play_rms;
    pthread_mutex_unlock(&s_play_mtx);
    return r;
}

void orb_audio_play_set_volume(uint8_t percent)
{
    if (percent > 100) percent = 100;
    pthread_mutex_lock(&s_play_mtx);
    s_volume = percent;
    pthread_mutex_unlock(&s_play_mtx);
}

uint8_t orb_audio_play_get_volume(void)
{
    pthread_mutex_lock(&s_play_mtx);
    uint8_t v = s_volume;
    pthread_mutex_unlock(&s_play_mtx);
    return v;
}

bool orb_audio_pa_is_enabled(void)
{
    pthread_mutex_lock(&s_play_mtx);
    bool p = s_pa_enabled;
    pthread_mutex_unlock(&s_play_mtx);
    return p;
}

/* ---- 3-Second Record -> Save WAV -> Playback Self-Test ---- */

typedef struct {
    int16_t *buf;
    size_t   cap_samples;
    size_t   got_samples;
    size_t   frame_count;
    float    sec_rms_sum[3];
    size_t   sec_frames[3];
    size_t   vad_frames;
    bool     done;
    pthread_mutex_t mtx;
} selftest_rec_ctx_t;

static void selftest_mic_cb(const orb_audio_mic_frame_t *frame, void *user_ctx)
{
    selftest_rec_ctx_t *ctx = (selftest_rec_ctx_t *)user_ctx;
    pthread_mutex_lock(&ctx->mtx);
    if (!ctx->done && frame && frame->pcm && frame->samples > 0) {
        size_t remain = ctx->cap_samples - ctx->got_samples;
        size_t n = frame->samples < remain ? frame->samples : remain;
        memcpy(ctx->buf + ctx->got_samples, frame->pcm, n * sizeof(int16_t));
        size_t sec = ctx->got_samples / ORB_AUDIO_SAMPLE_RATE;
        if (sec < 3) {
            ctx->sec_rms_sum[sec] += frame->rms;
            ctx->sec_frames[sec]++;
        }
        if (frame->vad_speech) ctx->vad_frames++;
        ctx->got_samples += n;
        ctx->frame_count++;
        if (ctx->got_samples >= ctx->cap_samples) {
            ctx->done = true;
        }
    }
    pthread_mutex_unlock(&ctx->mtx);
}

bool sim_audio_selftest_to_wav(const char *save_wav_path)
{
    if (!s_inited) {
        sim_audio_init(false);
    }

    const size_t target_samples = ORB_AUDIO_SAMPLE_RATE * 3U; /* 48,000 samples = 3.0 s */
    selftest_rec_ctx_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.buf = (int16_t *)calloc(target_samples, sizeof(int16_t));
    if (!rec.buf) return false;
    rec.cap_samples = target_samples;
    pthread_mutex_init(&rec.mtx, NULL);

    printf("[sim-audio] selftest: recording 3.0s (%zu samples @ 16kHz mono s16le, source=%s)...\n",
           target_samples,
           s_has_mic_file ? s_mic_file_path
                          : (s_vpio_active ? "macOS VoiceProcessingIO (AEC)" : "macOS SDL microphone"));

    orb_audio_mic_cfg_t cfg = ORB_AUDIO_MIC_CFG_DEFAULT();
    cfg.enable_aec = s_vpio_active;
    if (!orb_audio_mic_start(&cfg, selftest_mic_cb, &rec)) {
        fprintf(stderr, "[sim-audio] selftest: orb_audio_mic_start failed\n");
        pthread_mutex_destroy(&rec.mtx);
        free(rec.buf);
        return false;
    }

    uint32_t elapsed_ms = 0;
    while (elapsed_ms < 4500U) {
        if (s_headless) {
            sim_audio_headless_tick(20);
        } else {
            usleep(20000);
        }
        elapsed_ms += 20;

        pthread_mutex_lock(&rec.mtx);
        bool done = rec.done;
        pthread_mutex_unlock(&rec.mtx);
        if (done) break;
    }
    orb_audio_mic_stop();

    float overall_rms = compute_rms_i16(rec.buf, rec.got_samples);
    int16_t peak = 0;
    for (size_t i = 0; i < rec.got_samples; i++) {
        int32_t a = rec.buf[i] < 0 ? -(int32_t)rec.buf[i] : (int32_t)rec.buf[i];
        if (a > peak) peak = (int16_t)a;
    }

    printf("[sim-audio] selftest: captured %zu samples (%zu x 20ms frames, vad_frames=%zu)\n",
           rec.got_samples, rec.frame_count, rec.vad_frames);
    for (int s = 0; s < 3; s++) {
        float avg_rms = rec.sec_frames[s] ? (rec.sec_rms_sum[s] / (float)rec.sec_frames[s]) : 0.0f;
        printf("[sim-audio]   sec %d..%d: frames=%zu avg_rms=%.4f\n",
               s, s + 1, rec.sec_frames[s], avg_rms);
    }
    printf("[sim-audio]   overall mic RMS=%.4f (%.1f dBFS), peak=%d\n",
           overall_rms, 20.0f * log10f(overall_rms + 1e-6f), (int)peak);

    if (rec.got_samples < target_samples) {
        fprintf(stderr, "[sim-audio] selftest: capture incomplete (%zu/%zu)\n",
                rec.got_samples, target_samples);
        pthread_mutex_destroy(&rec.mtx);
        free(rec.buf);
        return false;
    }

    int16_t *play_buf = rec.buf;
    size_t   play_samples = rec.got_samples;
    bool     reloaded = false;

    if (save_wav_path && save_wav_path[0] != '\0') {
        if (!sim_audio_write_wav_16k(save_wav_path, rec.buf, rec.got_samples)) {
            pthread_mutex_destroy(&rec.mtx);
            free(rec.buf);
            return false;
        }
        printf("[sim-audio] selftest: saved WAV '%s' (%zu bytes)\n",
               save_wav_path, 44U + rec.got_samples * sizeof(int16_t));

        int16_t *tmp = NULL;
        size_t tmp_n = 0;
        if (!sim_audio_load_wav_16k(save_wav_path, &tmp, &tmp_n) || tmp_n != rec.got_samples) {
            fprintf(stderr, "[sim-audio] selftest: WAV reload verification failed\n");
            free(tmp);
            pthread_mutex_destroy(&rec.mtx);
            free(rec.buf);
            return false;
        }
        play_buf = tmp;
        play_samples = tmp_n;
        reloaded = true;
    }

    /* Playback 3.0s recording and verify played_samples, play_rms, and PA auto-off */
    printf("[sim-audio] selftest: playing back 3.0s recording...\n");
    orb_audio_play_reset_played_samples();
    size_t written = orb_audio_play_write(play_buf, play_samples, 1000);
    if (written != play_samples) {
        fprintf(stderr, "[sim-audio] selftest: play_write short (%zu/%zu)\n", written, play_samples);
    }

    float max_play_rms = 0.0f;
    bool  pa_seen_on = orb_audio_pa_is_enabled();
    bool  sfx_injected = false;
    uint32_t play_wait_ms = 0;
    while (play_wait_ms < 4000U) {
        if (s_headless) {
            sim_audio_headless_tick(20);
        } else {
            usleep(20000);
        }
        play_wait_ms += 20;
        if (!sfx_injected && play_wait_ms >= 500U) {
            /* Exercise coexistence: mix a UI feedback tick into the active stream */
            orb_platform_play_sound(ORB_SOUND_TICK);
            sfx_injected = true;
        }
        float r = orb_audio_play_get_rms();
        if (r > max_play_rms) max_play_rms = r;
        if (orb_audio_pa_is_enabled()) pa_seen_on = true;
        if (orb_audio_play_get_buffered_samples() == 0 && !orb_audio_pa_is_enabled()) {
            break;
        }
    }

    uint64_t played = orb_audio_play_get_played_samples();
    uint32_t played_ms = orb_audio_play_get_played_ms();
    bool pa_after = orb_audio_pa_is_enabled();

    printf("[sim-audio] selftest: playback done: played=%llu samples (%u ms), max_play_rms=%.4f, pa_was_on=%d, pa_after_idle=%d\n",
           (unsigned long long)played, played_ms, max_play_rms, pa_seen_on ? 1 : 0, pa_after ? 1 : 0);

    /* Quick flush verification: enqueue 0.5s, flush immediately, confirm buffered==0 */
    size_t q = orb_audio_play_write(play_buf, 8000, 0);
    uint64_t snap = orb_audio_play_flush();
    size_t rem_after_flush = orb_audio_play_get_buffered_samples();
    printf("[sim-audio] selftest: flush check: queued=%zu -> flushed (played_snap=%llu, buffered_after=%zu)\n",
           q, (unsigned long long)snap, rem_after_flush);

    if (reloaded) free(play_buf);
    pthread_mutex_destroy(&rec.mtx);
    free(rec.buf);

    return (played >= play_samples) && (rem_after_flush == 0) && pa_seen_on && !pa_after;
}

bool orb_audio_selftest(void)
{
    return sim_audio_selftest_to_wav(NULL);
}

void orb_audio_play_set_stream_active(bool active)
{
    (void)active;
}

static bool s_sim_ducked       = false;
static bool s_sim_local_preduck = false;

void orb_audio_aec_release(void)
{
    /* No-op on simulator */
}

void orb_audio_play_set_duck(bool duck)
{
    s_sim_ducked = duck;
}

void orb_audio_play_set_local_preduck(bool active)
{
    s_sim_local_preduck = active;
}

bool orb_audio_play_is_ducked(void)
{
    return s_sim_ducked || s_sim_local_preduck;
}

void orb_audio_play_get_stats(orb_audio_play_stats_t *out, bool reset)
{
    (void)reset;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->pcm_rms_dbfs = -96.0f;
    out->vol_pct      = orb_audio_play_get_volume();
    out->buffered_ms  = (uint32_t)((orb_audio_play_get_buffered_samples() * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
}

void orb_audio_mic_get_stats(orb_audio_mic_stats_t *out, bool reset)
{
    (void)reset;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->pre_rms_dbfs      = -96.0f;
    out->post_rms_dbfs     = -96.0f;
    out->res_echo_est_dbfs = -96.0f;
    out->res_out_dbfs      = -96.0f;
}
