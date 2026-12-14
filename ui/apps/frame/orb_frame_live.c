#include "orb_frame_live.h"
#include "apps/orb_live_async.h"
#include "lvgl.h"
#include "orb_platform.h"
#include "orb_platform_audio.h"
#include "orb_platform_net.h"
#include "svc_asr_file.h"
#include "svc_imagegen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
static const char *TAG = "orb_frame_live";
#define FRM_LOGI(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define FRM_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#else
#include <pthread.h>
#include <time.h>
#define FRM_LOGI(fmt, ...) do { printf("[frame-live] " fmt "\n", ##__VA_ARGS__); fflush(stdout); } while (0)
#define FRM_LOGW(fmt, ...) do { fprintf(stderr, "[frame-live] WARN: " fmt "\n", ##__VA_ARGS__); fflush(stderr); } while (0)
#endif

/* Up to 10 seconds of 16 kHz mono s16le push-to-talk PCM in PSRAM (320 KB) */
#define FRM_REC_MAX_BYTES       (10U * ORB_AUDIO_SAMPLE_RATE * sizeof(int16_t))
#define FRM_REC_MIN_BYTES       (ORB_AUDIO_SAMPLE_RATE / 4U * sizeof(int16_t)) /* 0.25 s */
#define FRM_WORKER_STACK_BYTES  8192U
#define FRM_WORKER_PRIO         4
#define FRM_WORKER_CORE         0

typedef enum {
    FRM_CMD_NONE = 0,
    FRM_CMD_START_REC,
    FRM_CMD_STOP_REC_ASR,
    FRM_CMD_GENERATE,
    FRM_CMD_CANCEL,
} frm_cmd_t;

typedef struct {
    bool worker_started;
    bool shutdown_req;
#ifdef ESP_PLATFORM
    TaskHandle_t      worker_task;
    SemaphoreHandle_t mu;
    SemaphoreHandle_t pcm_mu;
    SemaphoreHandle_t wake_sem;
#else
    pthread_t       worker_thread;
    pthread_mutex_t mu;
    pthread_mutex_t pcm_mu;
    pthread_cond_t  wake_cv;
    bool            sync_inited;
#endif

    /* LVGL-thread-only timers for smooth mic halo and generation progress ring */
    lv_timer_t *mic_timer;
    lv_timer_t *gen_timer;
    uint32_t    gen_start_uptime_ms;

    /* Pending job fields (protected by mu) */
    uint32_t  job_gen;
    frm_cmd_t pending_cmd;
    char      api_key[256];
    char      gen_text[ORB_MEDIA_STR_TITLE_MAX];
    char      gen_preset_id[32];
    char      gen_created_iso[40];

    /* Worker-thread-only active job snapshot (keeps large buffers off 8 KB PSRAM stack) */
    char      work_key[256];
    char      work_text[ORB_MEDIA_STR_TITLE_MAX];
    char      work_preset_id[32];
    char      work_created_iso[40];

    /* LVGL-thread-only scratch key buffer */
    char      lvgl_key_buf[256];

    /* Recording buffer in PSRAM (protected by pcm_mu) */
    uint8_t *pcm_buf;
    size_t   pcm_len;
    bool     recording;

    orb_frame_live_stats_t stats;
} frm_live_ctx_t;

static frm_live_ctx_t s_fl;

static void secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

void orb_frame_live_format_asr_error(int rc, int http_status, bool empty_text,
                                     char *out_buf, size_t out_cap)
{
    if (!out_buf || out_cap == 0) return;

    const char *msg = "网络连接失败，请查 Wi-Fi";
    if (rc == ORB_NET_OK && empty_text) {
        msg = "未听清语音，请重试";
    } else if (http_status == 401 || http_status == 403) {
        msg = "API Key 无效或无权限";
    } else if (http_status == 429) {
        msg = "请求频繁，请稍后重试";
    } else if (http_status >= 500) {
        msg = "语音服务繁忙，请重试";
    } else if (http_status >= 400) {
        msg = "语音请求失败，请重试";
    } else if (rc == ORB_NET_ERR_TIMEOUT) {
        msg = "语音识别超时，请重试";
    } else if (rc == ORB_NET_ERR_TLS) {
        msg = "安全连接失败，请查网络";
    } else if (rc == ORB_NET_ERR_NOMEM) {
        msg = "内存不足，请稍后重试";
    } else if (rc == ORB_NET_ERR_INVALID) {
        msg = "未配置 API Key";
    }
    snprintf(out_buf, out_cap, "%s", msg);
}

void orb_frame_live_format_gen_error(int rc, int api_http_status, int dl_http_status,
                                     int fail_stage, char *out_buf, size_t out_cap)
{
    if (!out_buf || out_cap == 0) return;

    const char *msg = "生图失败，请稍后重试";
    if (fail_stage == SVC_IMG_STAGE_CONFIG ||
        (rc == ORB_NET_ERR_INVALID && fail_stage == SVC_IMG_STAGE_NONE)) {
        msg = "未配置 API Key";
    } else if (rc == ORB_NET_ERR_NOMEM) {
        msg = "内存不足，请稍后重试";
    } else if (rc == ORB_NET_ERR_TIMEOUT) {
        msg = (fail_stage == SVC_IMG_STAGE_DOWNLOAD)
            ? "图片下载超时，请重试"
            : "云端生图超时，请重试";
    } else if (rc == ORB_NET_ERR_TLS) {
        msg = "安全连接失败，请查网络";
    } else if (fail_stage == SVC_IMG_STAGE_API) {
        if (api_http_status == 401 || api_http_status == 403) {
            msg = "API Key 无效或无权限";
        } else if (api_http_status == 429) {
            msg = "请求频繁，请稍后重试";
        } else if (api_http_status == 400 || api_http_status == 422) {
            msg = "画面描述受限，换句试试";
        } else if (api_http_status >= 500) {
            msg = "生图服务繁忙，请重试";
        } else if (api_http_status > 0) {
            msg = "生图请求失败，请重试";
        } else {
            msg = "网络连接失败，请查 Wi-Fi";
        }
    } else if (fail_stage == SVC_IMG_STAGE_PARSE) {
        msg = "云端响应异常，请重试";
    } else if (fail_stage == SVC_IMG_STAGE_DOWNLOAD) {
        if (dl_http_status == 403 || dl_http_status == 404) {
            msg = "图片地址失效，请重试";
        } else if (dl_http_status >= 500) {
            msg = "图片服务繁忙，请重试";
        } else {
            msg = "图片下载失败，请重试";
        }
    } else if (fail_stage == SVC_IMG_STAGE_TRANSCODE) {
        msg = (rc == ORB_NET_ERR_UNSUPPORTED)
            ? "图片格式不支持"
            : "图片转码失败，请重试";
    } else if (fail_stage == SVC_IMG_STAGE_ORBM) {
        msg = "写入存储失败";
    }
    snprintf(out_buf, out_cap, "%s", msg);
}

/* ---- Lock Helpers ---- */

static void lock_mu(void)
{
#ifdef ESP_PLATFORM
    if (s_fl.mu) xSemaphoreTake(s_fl.mu, portMAX_DELAY);
#else
    pthread_mutex_lock(&s_fl.mu);
#endif
}

static void unlock_mu(void)
{
#ifdef ESP_PLATFORM
    if (s_fl.mu) xSemaphoreGive(s_fl.mu);
#else
    pthread_mutex_unlock(&s_fl.mu);
#endif
}

static void lock_pcm(void)
{
#ifdef ESP_PLATFORM
    if (s_fl.pcm_mu) xSemaphoreTake(s_fl.pcm_mu, portMAX_DELAY);
#else
    pthread_mutex_lock(&s_fl.pcm_mu);
#endif
}

static void unlock_pcm(void)
{
#ifdef ESP_PLATFORM
    if (s_fl.pcm_mu) xSemaphoreGive(s_fl.pcm_mu);
#else
    pthread_mutex_unlock(&s_fl.pcm_mu);
#endif
}

static void wake_worker(void)
{
#ifdef ESP_PLATFORM
    if (s_fl.wake_sem) xSemaphoreGive(s_fl.wake_sem);
#else
    pthread_cond_signal(&s_fl.wake_cv);
#endif
}

static void wait_for_cmd(void)
{
#ifdef ESP_PLATFORM
    if (s_fl.wake_sem) {
        xSemaphoreTake(s_fl.wake_sem, pdMS_TO_TICKS(100));
    } else {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 100000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&s_fl.mu);
    if (s_fl.pending_cmd == FRM_CMD_NONE && !s_fl.shutdown_req) {
        pthread_cond_timedwait(&s_fl.wake_cv, &s_fl.mu, &ts);
    }
    pthread_mutex_unlock(&s_fl.mu);
#endif
}

/* ---- LVGL Timers (LVGL Thread Only) ---- */

static void stop_mic_timer(void)
{
    if (s_fl.mic_timer) {
        lv_timer_delete(s_fl.mic_timer);
        s_fl.mic_timer = NULL;
    }
}

static void stop_gen_timer(void)
{
    if (s_fl.gen_timer) {
        lv_timer_delete(s_fl.gen_timer);
        s_fl.gen_timer = NULL;
    }
}

static void mic_level_timer_cb(lv_timer_t *t)
{
    (void)t;
    float lvl = orb_live_rms_to_level(orb_audio_mic_get_rms());
    orb_frame_push_mic_level(lvl);
}

static void gen_progress_timer_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t elapsed = orb_platform_uptime_ms() - s_fl.gen_start_uptime_ms;
    /* Smooth asymptotic progress curve matching ~9-11s real 512x512 generation */
    uint32_t pct = 6u + (elapsed * 82u) / 10000u;
    if (pct > 88u) pct = 88u;

    const char *stage = "连接云端画师...";
    if (pct >= 76u)      stage = "下载并编码 512² 画面...";
    else if (pct >= 45u) stage = "正在绘制主体光影...";
    else if (pct >= 18u) stage = "铺陈色彩与质感...";

    orb_frame_push_gen_progress((uint8_t)pct, stage);
}

/* ---- LVGL Async Dispatch ---- */

typedef enum {
    FRM_UI_ASR_TEXT = 0,
    FRM_UI_GEN_RESULT,
    FRM_UI_ERROR,
} frm_ui_type_t;

typedef struct {
    frm_ui_type_t type;
    uint32_t      gen;
    char          text[ORB_MEDIA_STR_TITLE_MAX];
    uint8_t      *jpeg_data;
    size_t        jpeg_len;
} frm_ui_msg_t;

static void frm_ui_async_cb(void *arg)
{
    frm_ui_msg_t *m = (frm_ui_msg_t *)arg;
    if (!m) return;

    lock_mu();
    uint32_t cur_gen = s_fl.job_gen;
    unlock_mu();

    if (m->gen != cur_gen) {
        orb_net_free(m->jpeg_data);
        orb_net_free(m);
        return;
    }

    switch (m->type) {
        case FRM_UI_ASR_TEXT:
            stop_mic_timer();
            orb_frame_push_asr_text(m->text);
            break;

        case FRM_UI_GEN_RESULT:
            stop_gen_timer();
            orb_frame_push_gen_progress(100u, "绘制完成");
            orb_frame_push_gen_result(m->jpeg_data, m->jpeg_len);
            break;

        case FRM_UI_ERROR:
            stop_mic_timer();
            stop_gen_timer();
            orb_frame_push_error(m->text);
            break;
    }

    orb_net_free(m->jpeg_data);
    orb_net_free(m);
}

static void post_asr_text(uint32_t gen, const char *text)
{
    frm_ui_msg_t *m = (frm_ui_msg_t *)orb_net_calloc(1, sizeof(frm_ui_msg_t));
    if (!m) return;
    m->type = FRM_UI_ASR_TEXT;
    m->gen  = gen;
    snprintf(m->text, sizeof(m->text), "%s", text ? text : "");
    if (!orb_live_async_call(frm_ui_async_cb, m)) orb_net_free(m);
}

static void post_gen_result(uint32_t gen, uint8_t *jpeg_owned, size_t jpeg_len)
{
    frm_ui_msg_t *m = (frm_ui_msg_t *)orb_net_calloc(1, sizeof(frm_ui_msg_t));
    if (!m) {
        orb_net_free(jpeg_owned);
        return;
    }
    m->type      = FRM_UI_GEN_RESULT;
    m->gen       = gen;
    m->jpeg_data = jpeg_owned;
    m->jpeg_len  = jpeg_len;
    if (!orb_live_async_call(frm_ui_async_cb, m)) {
        orb_net_free(m->jpeg_data);
        orb_net_free(m);
    }
}

static void post_error(uint32_t gen, const char *err)
{
    frm_ui_msg_t *m = (frm_ui_msg_t *)orb_net_calloc(1, sizeof(frm_ui_msg_t));
    if (!m) return;
    m->type = FRM_UI_ERROR;
    m->gen  = gen;
    snprintf(m->text, sizeof(m->text), "%s", (err && err[0]) ? err : "云端处理失败");
    if (!orb_live_async_call(frm_ui_async_cb, m)) orb_net_free(m);
}

/* ---- Mic Capture Callback (Audio Thread) ---- */

static void frame_mic_cb(const orb_audio_mic_frame_t *frame, void *user_ctx)
{
    (void)user_ctx;
    if (!frame || !frame->pcm || frame->samples == 0) return;

    size_t bytes = frame->samples * sizeof(int16_t);
    lock_pcm();
    if (s_fl.recording && s_fl.pcm_buf && s_fl.pcm_len + bytes <= FRM_REC_MAX_BYTES) {
        memcpy(s_fl.pcm_buf + s_fl.pcm_len, frame->pcm, bytes);
        s_fl.pcm_len += bytes;
    }
    unlock_pcm();
}

/* ---- Worker Operations (PSRAM-Stack Worker Thread) ---- */

static void worker_free_rec_buf(void)
{
    lock_pcm();
    s_fl.recording = false;
    uint8_t *old = s_fl.pcm_buf;
    s_fl.pcm_buf = NULL;
    s_fl.pcm_len = 0;
    unlock_pcm();
    orb_net_free(old);
}

static __attribute__((noinline)) void worker_do_start_rec(uint32_t gen)
{
    if (orb_audio_mic_is_running()) {
        orb_audio_mic_stop();
    }
    worker_free_rec_buf();

    uint8_t *buf = (uint8_t *)orb_net_malloc(FRM_REC_MAX_BYTES);
    if (!buf) {
        lock_mu();
        if (s_fl.job_gen == gen) {
            s_fl.stats.busy = false;
            s_fl.stats.has_error = true;
            snprintf(s_fl.stats.last_error, sizeof(s_fl.stats.last_error), "录音缓冲分配失败");
        }
        unlock_mu();
        post_error(gen, "录音缓冲分配失败");
        return;
    }

    lock_pcm();
    s_fl.pcm_buf   = buf;
    s_fl.pcm_len   = 0;
    s_fl.recording = true;
    unlock_pcm();

    orb_audio_mic_cfg_t mcfg = ORB_AUDIO_MIC_CFG_DEFAULT();
    mcfg.enable_aec = false;
    mcfg.enable_ns  = true;
    mcfg.enable_vad = true;
    if (!orb_audio_mic_start(&mcfg, frame_mic_cb, &s_fl)) {
        worker_free_rec_buf();
        lock_mu();
        if (s_fl.job_gen == gen) {
            s_fl.stats.busy = false;
            s_fl.stats.has_error = true;
            snprintf(s_fl.stats.last_error, sizeof(s_fl.stats.last_error), "麦克风启动失败");
        }
        unlock_mu();
        post_error(gen, "麦克风启动失败");
        return;
    }

    FRM_LOGI("recording started (gen=%u, max=%u KB PSRAM)",
             (unsigned)gen, (unsigned)(FRM_REC_MAX_BYTES / 1024U));
}

static __attribute__((noinline)) void worker_do_stop_rec_and_asr(uint32_t gen, const char *api_key)
{
    orb_audio_mic_stop();

    lock_pcm();
    s_fl.recording = false;
    uint8_t *pcm   = s_fl.pcm_buf;
    size_t   plen  = s_fl.pcm_len;
    s_fl.pcm_buf   = NULL;
    s_fl.pcm_len   = 0;
    unlock_pcm();

    if (!pcm || plen < FRM_REC_MIN_BYTES) {
        orb_net_free(pcm);
        FRM_LOGW("recording too short (%zu bytes)", plen);
        lock_mu();
        bool still_valid = (s_fl.job_gen == gen);
        if (still_valid) {
            s_fl.stats.busy = false;
            s_fl.stats.has_error = true;
            snprintf(s_fl.stats.last_error, sizeof(s_fl.stats.last_error), "录音太短，请按住说话");
        }
        unlock_mu();
        if (still_valid) post_error(gen, "录音太短，请按住说话");
        return;
    }

    if (!api_key || api_key[0] == '\0') {
        orb_net_free(pcm);
        lock_mu();
        bool still_valid = (s_fl.job_gen == gen);
        if (still_valid) {
            s_fl.stats.busy = false;
            s_fl.stats.has_error = true;
            snprintf(s_fl.stats.last_error, sizeof(s_fl.stats.last_error), "未配置 API Key");
        }
        unlock_mu();
        if (still_valid) post_error(gen, "未配置 API Key");
        return;
    }

    FRM_LOGI("uploading %zu bytes (%.2fs) to svc_asr_file...",
             plen, (double)plen / (double)(ORB_AUDIO_SAMPLE_RATE * 2U));

    svc_asr_file_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.api_key            = api_key;
    acfg.sample_rate        = ORB_AUDIO_SAMPLE_RATE;
    acfg.channels           = ORB_AUDIO_CHANNELS;
    acfg.connect_timeout_ms = 10000;
    acfg.read_timeout_ms    = 30000;

    svc_asr_file_result_t res;
    int rc = svc_asr_file_transcribe_pcm(&acfg, pcm, plen, &res);
    orb_net_free(pcm);

    bool ok = (rc == ORB_NET_OK && res.text && res.text[0] != '\0');
    char ui_err[64] = "";
    if (!ok) {
        orb_frame_live_format_asr_error(rc, res.http_status,
                                        (!res.text || res.text[0] == '\0'),
                                        ui_err, sizeof(ui_err));
        FRM_LOGW("asr_file failed rc=%d http=%d elapsed=%ums err=%s ui=\"%s\"",
                 rc, res.http_status, res.elapsed_ms,
                 res.error_msg ? res.error_msg : "-", ui_err);
    } else {
        FRM_LOGI("asr_file done rc=%d http=%d elapsed=%ums text=\"%s\"",
                 rc, res.http_status, res.elapsed_ms, res.text);
    }

    lock_mu();
    bool still_valid = (s_fl.job_gen == gen);
    if (still_valid) {
        s_fl.stats.busy = false;
        s_fl.stats.asr_elapsed_ms = res.elapsed_ms;
        if (ok) {
            s_fl.stats.asr_done = true;
            s_fl.stats.has_error = false;
            s_fl.stats.last_error[0] = '\0';
            snprintf(s_fl.stats.last_asr_text, sizeof(s_fl.stats.last_asr_text), "%s", res.text);
        } else {
            s_fl.stats.has_error = true;
            snprintf(s_fl.stats.last_error, sizeof(s_fl.stats.last_error), "%s", ui_err);
        }
    }
    unlock_mu();

    if (still_valid) {
        if (ok) {
            post_asr_text(gen, res.text);
        } else {
            post_error(gen, ui_err);
        }
    }
    svc_asr_file_result_free(&res);
}

static __attribute__((noinline)) void worker_do_generate(uint32_t gen, const char *api_key,
                                                         const char *text, const char *preset_id,
                                                         const char *created_iso)
{
    if (!api_key || api_key[0] == '\0') {
        lock_mu();
        bool still_valid = (s_fl.job_gen == gen);
        if (still_valid) {
            s_fl.stats.busy = false;
            s_fl.stats.has_error = true;
            snprintf(s_fl.stats.last_error, sizeof(s_fl.stats.last_error), "未配置 API Key");
        }
        unlock_mu();
        if (still_valid) post_error(gen, "未配置 API Key");
        return;
    }

    svc_imagegen_req_t req;
    memset(&req, 0, sizeof(req));
    req.api_key            = api_key;
    req.preset             = svc_imagegen_preset_from_slug(preset_id);
    req.user_text          = text;
    req.prompt_enhance     = false; /* ~8.8s @ 512x512 per api-notes.md §8.6 */
    req.seed               = -1;
    req.jpeg_quality       = 88;
    req.created_iso        = created_iso;
    req.out_orbm_path      = NULL; /* Preview first; orb_app_frame writes ORBM on Keep */
    req.connect_timeout_ms = 15000;
    req.api_timeout_ms     = 120000;
    req.dl_timeout_ms      = 60000;

    FRM_LOGI("generating 512x512 preset=%s text=\"%s\"...",
             preset_id ? preset_id : "xianxia", text ? text : "");

    svc_imagegen_result_t res;
    int rc = svc_imagegen_generate(&req, &res);

    bool ok = (rc == ORB_NET_OK && res.jpeg_data && res.jpeg_len > 0);
    char ui_err[64] = "";
    if (!ok) {
        orb_frame_live_format_gen_error(rc, res.http_status, res.dl_http_status,
                                        (int)res.fail_stage, ui_err, sizeof(ui_err));
        FRM_LOGW("imagegen failed rc=%d stage=%d api_http=%d dl_http=%d api=%ums dl=%ums trans=%ums err=%s ui=\"%s\"",
                 rc, (int)res.fail_stage, res.http_status, res.dl_http_status,
                 res.api_ms, res.download_ms, res.transcode_ms,
                 res.error_msg ? res.error_msg : "-", ui_err);
    } else {
        FRM_LOGI("imagegen done rc=%d http=%d dl_http=%d api=%ums dl=%ums trans=%ums png=%zuB jpeg=%zuB",
                 rc, res.http_status, res.dl_http_status, res.api_ms, res.download_ms,
                 res.transcode_ms, res.png_bytes, res.jpeg_len);
    }

    lock_mu();
    bool still_valid = (s_fl.job_gen == gen);
    if (still_valid) {
        s_fl.stats.busy             = false;
        s_fl.stats.gen_api_ms       = res.api_ms;
        s_fl.stats.gen_download_ms  = res.download_ms;
        s_fl.stats.gen_transcode_ms = res.transcode_ms;
        s_fl.stats.gen_png_bytes    = res.png_bytes;
        s_fl.stats.gen_jpeg_bytes   = res.jpeg_len;
        if (ok) {
            s_fl.stats.gen_done = true;
            s_fl.stats.has_error = false;
            s_fl.stats.last_error[0] = '\0';
        } else {
            s_fl.stats.has_error = true;
            snprintf(s_fl.stats.last_error, sizeof(s_fl.stats.last_error), "%s", ui_err);
        }
    }
    unlock_mu();

    if (still_valid) {
        if (ok) {
            uint8_t *owned = res.jpeg_data;
            size_t   olen  = res.jpeg_len;
            res.jpeg_data  = NULL;
            res.jpeg_len   = 0;
            post_gen_result(gen, owned, olen);
        } else {
            post_error(gen, ui_err);
        }
    }

    svc_imagegen_result_free(&res);
}

static __attribute__((noinline)) void frm_worker_loop(void)
{
    while (true) {
        wait_for_cmd();

        frm_cmd_t cmd = FRM_CMD_NONE;
        uint32_t  gen = 0;
        bool      shut = false;

        lock_mu();
        shut = s_fl.shutdown_req;
        cmd  = s_fl.pending_cmd;
        gen  = s_fl.job_gen;
        s_fl.work_key[0] = '\0';
        if (cmd == FRM_CMD_STOP_REC_ASR || cmd == FRM_CMD_GENERATE) {
            snprintf(s_fl.work_key, sizeof(s_fl.work_key), "%s", s_fl.api_key);
            secure_zero(s_fl.api_key, sizeof(s_fl.api_key));
        } else if (cmd == FRM_CMD_CANCEL || shut) {
            secure_zero(s_fl.api_key, sizeof(s_fl.api_key));
        }
        if (cmd == FRM_CMD_GENERATE) {
            snprintf(s_fl.work_text, sizeof(s_fl.work_text), "%s", s_fl.gen_text);
            snprintf(s_fl.work_preset_id, sizeof(s_fl.work_preset_id), "%s", s_fl.gen_preset_id);
            snprintf(s_fl.work_created_iso, sizeof(s_fl.work_created_iso), "%s", s_fl.gen_created_iso);
        }
        s_fl.pending_cmd = FRM_CMD_NONE;
        unlock_mu();

        if (shut) {
            if (orb_audio_mic_is_running()) orb_audio_mic_stop();
            worker_free_rec_buf();
            secure_zero(s_fl.work_key, sizeof(s_fl.work_key));
            break;
        }

        switch (cmd) {
            case FRM_CMD_START_REC:
                worker_do_start_rec(gen);
                break;
            case FRM_CMD_STOP_REC_ASR:
                worker_do_stop_rec_and_asr(gen, s_fl.work_key);
                break;
            case FRM_CMD_GENERATE:
                worker_do_generate(gen, s_fl.work_key, s_fl.work_text,
                                   s_fl.work_preset_id, s_fl.work_created_iso);
                break;
            case FRM_CMD_CANCEL:
                if (orb_audio_mic_is_running()) orb_audio_mic_stop();
                worker_free_rec_buf();
                lock_mu();
                if (s_fl.job_gen == gen) {
                    s_fl.stats.busy = false;
                }
                unlock_mu();
                break;
            case FRM_CMD_NONE:
            default:
                break;
        }
        secure_zero(s_fl.work_key, sizeof(s_fl.work_key));
    }
}

#ifdef ESP_PLATFORM
static void frm_worker_task_fn(void *arg)
{
    (void)arg;
    frm_worker_loop();
    vTaskSuspend(NULL);
}
#else
static void *frm_worker_thread_fn(void *arg)
{
    (void)arg;
    frm_worker_loop();
    return NULL;
}
#endif

static bool ensure_worker_started(void)
{
    if (s_fl.worker_started) return true;

#ifdef ESP_PLATFORM
    if (!s_fl.mu)       s_fl.mu       = xSemaphoreCreateMutex();
    if (!s_fl.pcm_mu)   s_fl.pcm_mu   = xSemaphoreCreateMutex();
    if (!s_fl.wake_sem) s_fl.wake_sem = xSemaphoreCreateBinary();
    if (!s_fl.mu || !s_fl.pcm_mu || !s_fl.wake_sem) return false;

    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        frm_worker_task_fn, "orb_frame_live",
        FRM_WORKER_STACK_BYTES, NULL,
        FRM_WORKER_PRIO, &s_fl.worker_task,
        FRM_WORKER_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(
            frm_worker_task_fn, "orb_frame_live",
            FRM_WORKER_STACK_BYTES, NULL,
            FRM_WORKER_PRIO, &s_fl.worker_task,
            FRM_WORKER_CORE
        );
    }
    if (ok != pdPASS) return false;
#else
    if (!s_fl.sync_inited) {
        pthread_mutex_init(&s_fl.mu, NULL);
        pthread_mutex_init(&s_fl.pcm_mu, NULL);
        pthread_cond_init(&s_fl.wake_cv, NULL);
        s_fl.sync_inited = true;
    }
    s_fl.shutdown_req = false;
    if (pthread_create(&s_fl.worker_thread, NULL, frm_worker_thread_fn, NULL) != 0) {
        return false;
    }
#endif
    s_fl.worker_started = true;
    return true;
}

/* ---- orb_frame_backend_t Vtable (LVGL Thread) ---- */

static bool preflight_net_and_key_on_lvgl(void)
{
    /* Runs strictly on LVGL thread (internal SRAM stack; safe for NVS/flash access). */
#ifdef ESP_PLATFORM
    orb_net_status_t nst;
    memset(&nst, 0, sizeof(nst));
    orb_net_get_status(&nst);
    if (nst.state != ORB_WIFI_CONNECTED) {
        if (s_fl.worker_started) {
            lock_mu();
            s_fl.stats.busy = false;
            s_fl.stats.has_error = true;
            snprintf(s_fl.stats.last_error, sizeof(s_fl.stats.last_error), "未连接 Wi-Fi");
            unlock_mu();
        }
        FRM_LOGW("preflight blocked: Wi-Fi state=%d", (int)nst.state);
        orb_frame_push_error("未连接 Wi-Fi");
        return false;
    }
#endif
    s_fl.lvgl_key_buf[0] = '\0';
    if (!orb_net_get_api_key(s_fl.lvgl_key_buf, sizeof(s_fl.lvgl_key_buf)) ||
        s_fl.lvgl_key_buf[0] == '\0') {
        secure_zero(s_fl.lvgl_key_buf, sizeof(s_fl.lvgl_key_buf));
        if (s_fl.worker_started) {
            lock_mu();
            s_fl.stats.busy = false;
            s_fl.stats.has_error = true;
            snprintf(s_fl.stats.last_error, sizeof(s_fl.stats.last_error), "未配置 API Key");
            unlock_mu();
        }
        FRM_LOGW("preflight blocked: API key missing");
        orb_frame_push_error("未配置 API Key");
        return false;
    }
    return true;
}

static void frame_live_start_record(void *user_data)
{
    (void)user_data;
    stop_gen_timer();
    stop_mic_timer();

    if (!preflight_net_and_key_on_lvgl()) {
        return;
    }
    if (!ensure_worker_started()) {
        secure_zero(s_fl.lvgl_key_buf, sizeof(s_fl.lvgl_key_buf));
        orb_frame_push_error("无法启动录音任务");
        return;
    }

    s_fl.mic_timer = lv_timer_create(mic_level_timer_cb, 48, NULL);

    lock_mu();
    s_fl.job_gen++;
    snprintf(s_fl.api_key, sizeof(s_fl.api_key), "%s", s_fl.lvgl_key_buf);
    s_fl.stats.busy          = true;
    s_fl.stats.asr_done      = false;
    s_fl.stats.has_error     = false;
    s_fl.stats.last_error[0] = '\0';
    s_fl.pending_cmd         = FRM_CMD_START_REC;
    wake_worker();
    unlock_mu();

    secure_zero(s_fl.lvgl_key_buf, sizeof(s_fl.lvgl_key_buf));
}

static void frame_live_stop_record(void *user_data)
{
    (void)user_data;
    stop_mic_timer();
    if (!s_fl.worker_started) return;

    lock_mu();
    s_fl.pending_cmd = FRM_CMD_STOP_REC_ASR;
    wake_worker();
    unlock_mu();
}

static void frame_live_generate(const char *text, const char *preset_id, void *user_data)
{
    (void)user_data;
    stop_mic_timer();
    stop_gen_timer();

    if (!preflight_net_and_key_on_lvgl()) {
        return;
    }
    if (!ensure_worker_started()) {
        secure_zero(s_fl.lvgl_key_buf, sizeof(s_fl.lvgl_key_buf));
        orb_frame_push_error("无法启动生图任务");
        return;
    }

    s_fl.gen_start_uptime_ms = orb_platform_uptime_ms();
    s_fl.gen_timer = lv_timer_create(gen_progress_timer_cb, 120, NULL);
    orb_frame_push_gen_progress(5u, "连接云端画师...");

    char iso[40] = "";
    orb_wall_time_t wt;
    if (orb_platform_wall_time(&wt) && wt.valid) {
        snprintf(iso, sizeof(iso), "%04d-%02d-%02dT%02d:%02d:%02d+08:00",
                 wt.year, wt.month, wt.day, wt.hour, wt.minute, wt.second);
    }

    lock_mu();
    s_fl.job_gen++;
    snprintf(s_fl.api_key, sizeof(s_fl.api_key), "%s", s_fl.lvgl_key_buf);
    snprintf(s_fl.gen_text, sizeof(s_fl.gen_text), "%s", text ? text : "");
    snprintf(s_fl.gen_preset_id, sizeof(s_fl.gen_preset_id), "%s",
             (preset_id && preset_id[0]) ? preset_id : "xianxia");
    snprintf(s_fl.gen_created_iso, sizeof(s_fl.gen_created_iso), "%s", iso);
    s_fl.stats.busy          = true;
    s_fl.stats.gen_done      = false;
    s_fl.stats.has_error     = false;
    s_fl.stats.last_error[0] = '\0';
    s_fl.pending_cmd         = FRM_CMD_GENERATE;
    wake_worker();
    unlock_mu();

    secure_zero(s_fl.lvgl_key_buf, sizeof(s_fl.lvgl_key_buf));
}

static void frame_live_cancel(void *user_data)
{
    (void)user_data;
    stop_mic_timer();
    stop_gen_timer();
    if (!s_fl.worker_started) return;

    lock_mu();
    s_fl.job_gen++;
    secure_zero(s_fl.api_key, sizeof(s_fl.api_key));
    s_fl.pending_cmd = FRM_CMD_CANCEL;
    wake_worker();
    unlock_mu();
}

static const orb_frame_backend_t s_frame_live_backend = {
    .start_record = frame_live_start_record,
    .stop_record  = frame_live_stop_record,
    .generate     = frame_live_generate,
    .cancel       = frame_live_cancel,
    .user_data    = NULL,
};

const orb_frame_backend_t *orb_frame_live_backend(void)
{
    return &s_frame_live_backend;
}

void orb_frame_live_get_stats(orb_frame_live_stats_t *out)
{
    if (!out) return;
    if (!s_fl.worker_started) {
        memset(out, 0, sizeof(*out));
        return;
    }
    lock_mu();
    *out = s_fl.stats;
    unlock_mu();
}

void orb_frame_live_shutdown(void)
{
    if (!s_fl.worker_started) return;
#ifndef ESP_PLATFORM
    lock_mu();
    s_fl.job_gen++;
    secure_zero(s_fl.api_key, sizeof(s_fl.api_key));
    s_fl.shutdown_req = true;
    wake_worker();
    unlock_mu();

    pthread_join(s_fl.worker_thread, NULL);
    s_fl.worker_started = false;
#else
    frame_live_cancel(NULL);
#endif
}
