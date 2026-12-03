#include "orb_frame.h"
#include "lvgl.h"
#include "orb_platform.h"
#include "orb_platform_fs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * 6 Style Presets (aligned with docs/api-notes.md §8 & tools/probe/image_probe.py)
 * ============================================================================ */

static const orb_frame_preset_info_t s_presets[ORB_FRAME_PRESET_COUNT] = {
    {
        .enum_id  = ORB_FRAME_PRESET_XIANXIA,
        .id       = "xianxia",
        .name     = "国风仙侠",
        .subtitle = "青金流光 · 暖金光粒",
        .color_a  = 0x2DD4BF,
        .color_b  = 0xFF6B4A,
    },
    {
        .enum_id  = ORB_FRAME_PRESET_CYBER,
        .id       = "cyber",
        .name     = "赛博霓虹",
        .subtitle = "电光青霓 · 全息扫光",
        .color_a  = 0x00F5FF,
        .color_b  = 0xFF3CAC,
    },
    {
        .enum_id  = ORB_FRAME_PRESET_FAIRYTALE,
        .id       = "fairytale",
        .name     = "梦幻童话",
        .subtitle = "糖果星辉 · 柔雾花瓣",
        .color_a  = 0xFFB7F0,
        .color_b  = 0xFFD58A,
    },
    {
        .enum_id  = ORB_FRAME_PRESET_COSMOS,
        .id       = "cosmos",
        .name     = "星空宇宙",
        .subtitle = "极光星云 · 深空微粒",
        .color_a  = 0x4F8BFF,
        .color_b  = 0x7CE8FF,
    },
    {
        .enum_id  = ORB_FRAME_PRESET_DARK_EPIC,
        .id       = "dark_epic",
        .name     = "暗黑史诗",
        .subtitle = "熔岩炽焰 · 余烬火星",
        .color_a  = 0xFF5A1F,
        .color_b  = 0x38BDF8,
    },
    {
        .enum_id  = ORB_FRAME_PRESET_ANIME,
        .id       = "anime",
        .name     = "日系动漫",
        .subtitle = "逆光光斑 · 樱花飘落",
        .color_a  = 0xFF8FB8,
        .color_b  = 0x7DD3FC,
    },
};

const orb_frame_preset_info_t *orb_frame_preset_get(int index)
{
    if (index < 0 || index >= ORB_FRAME_PRESET_COUNT) return &s_presets[0];
    return &s_presets[index];
}

void orb_frame_preset_apply_fx(int index, orb_media_fx_t *fx)
{
    if (!fx) return;
    orb_media_fx_defaults(fx);

    switch (index) {
        case ORB_FRAME_PRESET_XIANXIA:
            fx->wind.amp          = 6.0f;
            fx->wind.wavelength   = 140.0f;
            fx->wind.speed        = 1.1f;
            fx->wind.anchor       = 0.85f;
            fx->sheen.style       = ORB_FX_SHEEN_GOLD;
            fx->fog.density       = 0.45f;
            fx->fog.color_rgb     = 0xFFF4E4u;
            fx->particles.type    = ORB_FX_PARTICLE_DUST;
            fx->particles.color_rgb = 0xFFD470u;
            fx->particles.count   = 42;
            fx->particles.dir     = ORB_FX_DIR_UP;
            break;

        case ORB_FRAME_PRESET_CYBER:
            fx->wind.amp          = 4.5f;
            fx->wind.wavelength   = 110.0f;
            fx->wind.speed        = 1.6f;
            fx->wind.anchor       = 0.90f;
            fx->sheen.style       = ORB_FX_SHEEN_HOLO;
            fx->fog.density       = 0.35f;
            fx->fog.color_rgb     = 0xD8F8FFu;
            fx->particles.type    = ORB_FX_PARTICLE_EMBER;
            fx->particles.color_rgb = 0x00F5FFu;
            fx->particles.count   = 44;
            fx->particles.dir     = ORB_FX_DIR_DOWN;
            break;

        case ORB_FRAME_PRESET_FAIRYTALE:
            fx->wind.amp          = 5.5f;
            fx->wind.wavelength   = 160.0f;
            fx->wind.speed        = 0.9f;
            fx->wind.anchor       = 0.80f;
            fx->sheen.style       = ORB_FX_SHEEN_HOLO;
            fx->fog.density       = 0.40f;
            fx->fog.color_rgb     = 0xFFF0F8u;
            fx->particles.type    = ORB_FX_PARTICLE_PETAL;
            fx->particles.color_rgb = 0xFFB7F0u;
            fx->particles.count   = 38;
            fx->particles.dir     = ORB_FX_DIR_UP;
            break;

        case ORB_FRAME_PRESET_COSMOS:
            fx->wind.amp          = 3.5f;
            fx->wind.wavelength   = 200.0f;
            fx->wind.speed        = 0.6f;
            fx->wind.anchor       = 0.50f;
            fx->sheen.style       = ORB_FX_SHEEN_WHITE;
            fx->fog.density       = 0.30f;
            fx->fog.color_rgb     = 0xDCEEFFu;
            fx->particles.type    = ORB_FX_PARTICLE_STAR;
            fx->particles.color_rgb = 0x7CE8FFu;
            fx->particles.count   = 46;
            fx->particles.dir     = ORB_FX_DIR_DRIFT;
            break;

        case ORB_FRAME_PRESET_DARK_EPIC:
            fx->wind.amp          = 7.0f;
            fx->wind.wavelength   = 120.0f;
            fx->wind.speed        = 1.4f;
            fx->wind.anchor       = 0.92f;
            fx->sheen.style       = ORB_FX_SHEEN_GOLD;
            fx->fog.density       = 0.55f;
            fx->fog.color_rgb     = 0xFFE6D8u;
            fx->particles.type    = ORB_FX_PARTICLE_EMBER;
            fx->particles.color_rgb = 0xFF5A1Fu;
            fx->particles.count   = 48;
            fx->particles.dir     = ORB_FX_DIR_UP;
            break;

        case ORB_FRAME_PRESET_ANIME:
            fx->wind.amp          = 5.0f;
            fx->wind.wavelength   = 150.0f;
            fx->wind.speed        = 1.0f;
            fx->wind.anchor       = 0.85f;
            fx->sheen.style       = ORB_FX_SHEEN_WHITE;
            fx->fog.density       = 0.20f;
            fx->fog.color_rgb     = 0xFFF4F8u;
            fx->particles.type    = ORB_FX_PARTICLE_PETAL;
            fx->particles.color_rgb = 0xFF8FB8u;
            fx->particles.count   = 40;
            fx->particles.dir     = ORB_FX_DIR_DOWN;
            break;

        default:
            break;
    }
}

/* ============================================================================
 * Deterministic Fake Backend (reads docs/probe-logs/imagegen/ samples on sim)
 * ============================================================================ */

typedef enum {
    FAKE_IDLE = 0,
    FAKE_RECORDING,
    FAKE_ASR_WAIT,
    FAKE_GENERATING,
} fake_state_t;

typedef struct {
    fake_state_t state;
    lv_timer_t  *timer;
    uint32_t     start_ms;
    char         preset_id[32];
    uint32_t     utterance_idx;
} fake_ctx_t;

static fake_ctx_t s_fake;

static const char *s_fake_utterances[] = {
    "月下竹林中白衣剑客独立吹奏玉笛，袖袍与发带轻扬",
    "霓虹雨夜里机械少女站在全息天桥上，荧光披风环绕",
    "荧光森林里提着星辰灯笼的小精灵与水晶独角兽相望",
    "身穿流光宇航服的旅者漂浮在绚丽银河旋涡前",
    "身披黑铁炎甲的龙骑士立于熔岩王座前",
    "黄昏天台樱吹雪下微笑回望的少女",
};

#ifndef ESP_PLATFORM
static uint8_t *load_probe_sample_jpeg(const char *preset_id, size_t *out_len)
{
    static const char *prefixes[] = {
        "docs/probe-logs/imagegen/",
        "../docs/probe-logs/imagegen/",
        "../../docs/probe-logs/imagegen/",
    };
    const char *pid = (preset_id && preset_id[0]) ? preset_id : "xianxia";
    char path[256];

    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        snprintf(path, sizeof(path), "%spreset_%s_no_enh_466.jpg", prefixes[i], pid);
        FILE *fp = fopen(path, "rb");
        if (!fp) {
            snprintf(path, sizeof(path), "%ssize_xianxia_512x512_466.jpg", prefixes[i]);
            fp = fopen(path, "rb");
        }
        if (!fp) continue;

        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        if (sz <= 0 || sz > (long)ORBM_MAX_FRAME_BYTES) {
            fclose(fp);
            continue;
        }
        fseek(fp, 0, SEEK_SET);
        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
        if (!buf) {
            fclose(fp);
            return NULL;
        }
        if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
            free(buf);
            fclose(fp);
            continue;
        }
        fclose(fp);
        *out_len = (size_t)sz;
        return buf;
    }
    return NULL;
}
#endif

static uint8_t *load_current_orbm_frame0_fallback(size_t *out_len)
{
    orb_media_reader_t r;
    if (orb_media_open(&r, ORB_MEDIA_CURRENT_PATH, false) != ORB_MEDIA_OK) {
        return NULL;
    }
    size_t sz = r.index[0].size;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        orb_media_close(&r);
        return NULL;
    }
    size_t got = 0;
    if (orb_media_read_frame(&r, 0, buf, sz, &got) != ORB_MEDIA_OK) {
        free(buf);
        orb_media_close(&r);
        return NULL;
    }
    orb_media_close(&r);
    *out_len = got;
    return buf;
}

static void fake_stop_timer(void)
{
    if (s_fake.timer) {
        lv_timer_delete(s_fake.timer);
        s_fake.timer = NULL;
    }
}

static void fake_timer_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t elapsed = orb_platform_uptime_ms() - s_fake.start_ms;

    if (s_fake.state == FAKE_RECORDING) {
        /* Smooth lifelike speech waveform envelope */
        float sec = (float)elapsed * 0.001f;
        float env = 0.45f + 0.30f * sinf(sec * 7.5f) + 0.18f * sinf(sec * 16.3f + 0.7f);
        if (env < 0.08f) env = 0.08f;
        if (env > 0.96f) env = 0.96f;
        orb_frame_push_mic_level(env);
        return;
    }

    if (s_fake.state == FAKE_ASR_WAIT) {
        if (elapsed >= 350u) {
            s_fake.state = FAKE_IDLE;
            fake_stop_timer();
            const char *txt = s_fake_utterances[s_fake.utterance_idx % 6u];
            s_fake.utterance_idx++;
            orb_frame_push_asr_text(txt);
        }
        return;
    }

    if (s_fake.state == FAKE_GENERATING) {
        /* ~10-second simulated generation matching real 512x512 API latency (8.8s + dl) */
        const uint32_t total_ms = 9600u;
        uint32_t pct = (elapsed * 100u) / total_ms;
        if (pct > 99u && elapsed < total_ms) pct = 99u;

        const char *stage = "构思画面光影...";
        if (pct >= 75u)      stage = "精修流光与细节...";
        else if (pct >= 40u) stage = "正在绘制主体...";
        else if (pct >= 15u) stage = "铺陈色彩氛围...";

        if (elapsed < total_ms) {
            orb_frame_push_gen_progress((uint8_t)pct, stage);
            return;
        }

        s_fake.state = FAKE_IDLE;
        fake_stop_timer();
        orb_frame_push_gen_progress(100u, "绘制完成");

        size_t jpg_len = 0;
        uint8_t *jpg = NULL;
#ifndef ESP_PLATFORM
        jpg = load_probe_sample_jpeg(s_fake.preset_id, &jpg_len);
#endif
        if (!jpg) {
            jpg = load_current_orbm_frame0_fallback(&jpg_len);
        }
        if (jpg && jpg_len > 0) {
            orb_frame_push_gen_result(jpg, jpg_len);
            free(jpg);
        } else {
            orb_frame_push_error("未找到样图，请先上传挂画");
        }
    }
}

static void fake_start_record(void *user_data)
{
    (void)user_data;
    fake_stop_timer();
    s_fake.state = FAKE_RECORDING;
    s_fake.start_ms = orb_platform_uptime_ms();
    s_fake.timer = lv_timer_create(fake_timer_cb, 48, NULL);
    orb_frame_push_mic_level(0.32f);
}

static void fake_stop_record(void *user_data)
{
    (void)user_data;
    if (s_fake.state != FAKE_RECORDING) return;
    s_fake.state = FAKE_ASR_WAIT;
    s_fake.start_ms = orb_platform_uptime_ms();
}

static void fake_generate(const char *text, const char *preset_id, void *user_data)
{
    (void)text;
    (void)user_data;
    fake_stop_timer();
    s_fake.state = FAKE_GENERATING;
    s_fake.start_ms = orb_platform_uptime_ms();
    snprintf(s_fake.preset_id, sizeof(s_fake.preset_id), "%s",
             (preset_id && preset_id[0]) ? preset_id : "xianxia");
    s_fake.timer = lv_timer_create(fake_timer_cb, 48, NULL);
    orb_frame_push_gen_progress(4u, "连接云端画师...");
}

static void fake_cancel(void *user_data)
{
    (void)user_data;
    fake_stop_timer();
    s_fake.state = FAKE_IDLE;
    s_fake.start_ms = 0;
}

static const orb_frame_backend_t s_fake_backend = {
    .start_record = fake_start_record,
    .stop_record  = fake_stop_record,
    .generate     = fake_generate,
    .cancel       = fake_cancel,
    .user_data    = NULL,
};

const orb_frame_backend_t *orb_frame_fake_backend_get(void)
{
    return &s_fake_backend;
}
