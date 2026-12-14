#include "svc_imagegen.h"
#include "svc_base64.h"
#include "orb_platform_net.h"

#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COMMON_NEG \
    "text, watermark, signature, logo, frame, border, circular frame, round border, " \
    "vignette border, white margin, blurry, low quality, bad anatomy, deformed hands"

/*
 * Unified v5 Frame FX defaults (aligned with ui/media/orb_media.c orb_media_fx_defaults()
 * and docs/media-format.md): full-image wind OFF, ribbons v5 (feather 1.5, amp 8,
 * radius 12, wavelength 200, speed 0.5), sheen holo, fog 0.5 #fff6ec, parallax 1.0.
 * Style presets only customize prompt, color grading, and particle species/color/dir.
 */
static const svc_img_preset_t s_presets[SVC_IMG_PRESET_COUNT] = {
    [SVC_IMG_PRESET_XIANXIA] = {
        .id = SVC_IMG_PRESET_XIANXIA,
        .slug = "xianxia",
        .display_name = "国风仙侠",
        .prompt_template =
            "国风仙侠高端游戏皮肤原画质感，高饱和度色彩对比，{user_text}，"
            "主体人物或核心视觉元素严格居中构图，青金与朱砂流光光效，"
            "背景延展至四角边缘可被裁切，画面精致细腻、体积光与粒子感丰富，无圆形边框，无文字无水印。",
        .negative_prompt = COMMON_NEG ", modern clothing, sci-fi, monochrome, dull colors",
        .wind_on = false, .wind_amp = 4.0f, .wind_wavelength = 150.0f, .wind_speed = 0.8f, .wind_anchor = 0.6f,
        .fog_density = 0.5f, .fog_color = "#fff6ec",
        .particle_type = "dust", .particle_color = "#FFD470", .particle_dir = "up",
        .sheen_style = "holo",
    },
    [SVC_IMG_PRESET_CYBER] = {
        .id = SVC_IMG_PRESET_CYBER,
        .slug = "cyber",
        .display_name = "赛博霓虹",
        .prompt_template =
            "未来赛博朋克高端皮肤原画质感，超高饱和度品红与电光青霓虹光影，{user_text}，"
            "主体严格居中构图，雨夜霓虹全息质感与金属反光细节拉满，背景自然延展至画面边缘，"
            "无圆形外框，无任何文字、招牌字母或水印。",
        .negative_prompt = COMMON_NEG ", ancient, pastoral, low contrast, washed out, readable text, neon letters",
        .wind_on = false, .wind_amp = 4.0f, .wind_wavelength = 150.0f, .wind_speed = 0.8f, .wind_anchor = 0.6f,
        .fog_density = 0.5f, .fog_color = "#fff6ec",
        .particle_type = "ember", .particle_color = "#00F5FF", .particle_dir = "down",
        .sheen_style = "holo",
    },
    [SVC_IMG_PRESET_FAIRYTALE] = {
        .id = SVC_IMG_PRESET_FAIRYTALE,
        .slug = "fairytale",
        .display_name = "梦幻童话",
        .prompt_template =
            "梦幻童话秘境高端奇幻原画质感，高饱和度糖果水晶色彩与暖金星辉，{user_text}，"
            "主体居中构图，繁花萤火、琉璃光斑与柔雾层次细腻，背景向四角自然淡出可裁切，"
            "无边框无画框，无文字无水印。",
        .negative_prompt = COMMON_NEG ", horror, dark grim, gore, grayscale",
        .wind_on = false, .wind_amp = 4.0f, .wind_wavelength = 150.0f, .wind_speed = 0.8f, .wind_anchor = 0.6f,
        .fog_density = 0.5f, .fog_color = "#fff6ec",
        .particle_type = "petal", .particle_color = "#FFB7F0", .particle_dir = "up",
        .sheen_style = "holo",
    },
    [SVC_IMG_PRESET_COSMOS] = {
        .id = SVC_IMG_PRESET_COSMOS,
        .slug = "cosmos",
        .display_name = "星空宇宙",
        .prompt_template =
            "璀璨深空星云高端科幻原画质感，高饱和度钴蓝、极光紫与炽金星尘对比，{user_text}，"
            "主体居中构图，星环折射与深空微粒细节极致清晰，背景星海满铺至边缘无黑边，"
            "无圆形边框，无文字无水印。",
        .negative_prompt = COMMON_NEG ", daytime sky, flat cartoon, muddy brown, white margin",
        .wind_on = false, .wind_amp = 4.0f, .wind_wavelength = 150.0f, .wind_speed = 0.8f, .wind_anchor = 0.6f,
        .fog_density = 0.5f, .fog_color = "#fff6ec",
        .particle_type = "star", .particle_color = "#7CE8FF", .particle_dir = "drift",
        .sheen_style = "holo",
    },
    [SVC_IMG_PRESET_DARK_EPIC] = {
        .id = SVC_IMG_PRESET_DARK_EPIC,
        .slug = "dark_epic",
        .display_name = "暗黑史诗",
        .prompt_template =
            "暗黑奇幻史诗高端原画质感，高饱和度熔岩炽红、黑曜石与冷冽蓝焰强对比，{user_text}，"
            "主体严格居中构图，战甲雕纹、余烬火星与体积烟尘极其细腻，背景暗流延展至四角边缘，"
            "无圆形画框，无文字无水印。",
        .negative_prompt = COMMON_NEG ", cute pastel, bright daytime, flat shading, chibi",
        .wind_on = false, .wind_amp = 4.0f, .wind_wavelength = 150.0f, .wind_speed = 0.8f, .wind_anchor = 0.6f,
        .fog_density = 0.5f, .fog_color = "#fff6ec",
        .particle_type = "ember", .particle_color = "#FF5A1F", .particle_dir = "up",
        .sheen_style = "holo",
    },
    [SVC_IMG_PRESET_ANIME] = {
        .id = SVC_IMG_PRESET_ANIME,
        .slug = "anime",
        .display_name = "日系动漫",
        .prompt_template =
            "剧场版级日系二次元高端立绘原画质感，高饱和度通透赛璐璐厚涂光影，{user_text}，"
            "人物或核心主体严格居中构图，逆光丁达尔光斑与氛围微粒层次丰富，"
            "画面铺满整个正方形画布，无圆形边框，无文字无水印。",
        .negative_prompt = COMMON_NEG ", 3d realistic photo, western comic, muddy, extra limbs",
        .wind_on = false, .wind_amp = 4.0f, .wind_wavelength = 150.0f, .wind_speed = 0.8f, .wind_anchor = 0.6f,
        .fog_density = 0.5f, .fog_color = "#fff6ec",
        .particle_type = "petal", .particle_color = "#FF8FB8", .particle_dir = "down",
        .sheen_style = "holo",
    },
};

static void secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

static char *dup_net_str(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s);
    char *out = (char *)orb_net_malloc(n + 1);
    if (out) memcpy(out, s, n + 1);
    return out;
}

static char *extract_api_error_msg(const uint8_t *body, size_t body_len, const char *fallback)
{
    if (body && body_len > 0) {
        cJSON *root = cJSON_ParseWithLength((const char *)body, body_len);
        if (root) {
            const char *msg = NULL;
            const cJSON *jerr = cJSON_GetObjectItemCaseSensitive(root, "error");
            if (cJSON_IsObject(jerr)) {
                const cJSON *jm = cJSON_GetObjectItemCaseSensitive(jerr, "message");
                if (cJSON_IsString(jm) && jm->valuestring && jm->valuestring[0]) {
                    msg = jm->valuestring;
                }
            } else if (cJSON_IsString(jerr) && jerr->valuestring && jerr->valuestring[0]) {
                msg = jerr->valuestring;
            }
            if (!msg) {
                const cJSON *jm = cJSON_GetObjectItemCaseSensitive(root, "message");
                if (cJSON_IsString(jm) && jm->valuestring && jm->valuestring[0]) {
                    msg = jm->valuestring;
                }
            }
            if (!msg) {
                const cJSON *jd = cJSON_GetObjectItemCaseSensitive(root, "detail");
                if (cJSON_IsString(jd) && jd->valuestring && jd->valuestring[0]) {
                    msg = jd->valuestring;
                }
            }
            if (msg) {
                size_t len = strlen(msg);
                if (len > 160U) len = 160U;
                char *out = (char *)orb_net_malloc(len + 1U);
                if (out) {
                    for (size_t i = 0; i < len; i++) {
                        char c = msg[i];
                        out[i] = (c == '\r' || c == '\n') ? ' ' : c;
                    }
                    out[len] = '\0';
                }
                cJSON_Delete(root);
                return out;
            }
            cJSON_Delete(root);
        }
    }
    return dup_net_str(fallback);
}

static bool is_png_signature(const uint8_t *data, size_t len)
{
    static const uint8_t k_png_sig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    return (data && len >= 8U && memcmp(data, k_png_sig, 8U) == 0);
}

static bool is_valid_baseline_jpeg_512(const uint8_t *data, size_t len)
{
    if (!data || len < 16U || len > SVC_IMG_MAX_JPEG_BYTES) return false;
    if (data[0] != 0xFF || data[1] != 0xD8) return false;

    size_t pos = 2U;
    bool found_sof0 = false;
    bool found_sos = false;
    while (pos + 1U < len) {
        if (data[pos] != 0xFF) return false;
        while (pos < len && data[pos] == 0xFF) pos++;
        if (pos >= len) return false;
        uint8_t marker = data[pos++];

        if (marker == 0xDA) { /* SOS */
            found_sos = true;
            break;
        }
        if (marker == 0xD9) { /* EOI */
            break;
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            continue;
        }
        if (pos + 2U > len) return false;
        uint16_t seg_len = (uint16_t)(((uint16_t)data[pos] << 8) | data[pos + 1U]);
        if (seg_len < 2U || pos + seg_len > len) return false;

        if (marker == 0xC0) { /* SOF0: Baseline DCT */
            if (seg_len < 8U) return false;
            uint8_t prec = data[pos + 2U];
            uint16_t h = (uint16_t)(((uint16_t)data[pos + 3U] << 8) | data[pos + 4U]);
            uint16_t w = (uint16_t)(((uint16_t)data[pos + 5U] << 8) | data[pos + 6U]);
            uint8_t ncomp = data[pos + 7U];
            if (prec != 8U || ncomp != 3U ||
                w != SVC_IMG_TARGET_SIZE || h != SVC_IMG_TARGET_SIZE) {
                return false;
            }
            found_sof0 = true;
        } else if ((marker >= 0xC1 && marker <= 0xC3) ||
                   (marker >= 0xC5 && marker <= 0xC7) ||
                   (marker >= 0xC9 && marker <= 0xCB) ||
                   (marker >= 0xCD && marker <= 0xCF)) {
            /* Progressive / Extended / Lossless SOF unsupported by tjpgd */
            return false;
        }
        pos += seg_len;
    }
    return found_sof0 && found_sos;
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

const svc_img_preset_t *svc_imagegen_get_preset(svc_img_preset_id_t id)
{
    if ((int)id < 0 || id >= SVC_IMG_PRESET_COUNT) {
        return &s_presets[SVC_IMG_PRESET_XIANXIA];
    }
    return &s_presets[id];
}

svc_img_preset_id_t svc_imagegen_preset_from_slug(const char *slug)
{
    if (!slug) return SVC_IMG_PRESET_XIANXIA;
    for (int i = 0; i < SVC_IMG_PRESET_COUNT; i++) {
        if (strcmp(s_presets[i].slug, slug) == 0) {
            return (svc_img_preset_id_t)i;
        }
    }
    return SVC_IMG_PRESET_XIANXIA;
}

size_t svc_imagegen_format_prompt(svc_img_preset_id_t preset, const char *user_text,
                                  char *out_buf, size_t out_cap)
{
    if (!out_buf || out_cap == 0) return 0;
    const svc_img_preset_t *p = svc_imagegen_get_preset(preset);
    const char *ut = (user_text && user_text[0]) ? user_text : "奇幻光影主题画作";
    const char *ph = strstr(p->prompt_template, "{user_text}");
    if (!ph) {
        return (size_t)snprintf(out_buf, out_cap, "%s", p->prompt_template);
    }
    size_t prefix_len = (size_t)(ph - p->prompt_template);
    const char *suffix = ph + strlen("{user_text}");
    int n = snprintf(out_buf, out_cap, "%.*s%s%s", (int)prefix_len, p->prompt_template, ut, suffix);
    return n > 0 ? ((size_t)n < out_cap ? (size_t)n : out_cap - 1) : 0;
}

char *svc_imagegen_build_orbm_metadata(svc_img_preset_id_t preset,
                                       const char *title,
                                       const char *created_iso)
{
    const svc_img_preset_t *p = svc_imagegen_get_preset(preset);
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;

    cJSON_AddStringToObject(root, "source", "generate");
    if (title && title[0]) {
        cJSON_AddStringToObject(root, "title", title);
    }
    cJSON_AddStringToObject(root, "preset", p->slug);
    if (created_iso && created_iso[0]) {
        cJSON_AddStringToObject(root, "created", created_iso);
    }

    cJSON *fx = cJSON_CreateObject();
    cJSON_AddBoolToObject(fx, "enabled", 1);

    cJSON *wind = cJSON_CreateObject();
    cJSON_AddBoolToObject(wind, "on", p->wind_on ? 1 : 0);
    cJSON_AddStringToObject(wind, "mode", "field");
    cJSON_AddNumberToObject(wind, "amp", p->wind_amp);
    cJSON_AddNumberToObject(wind, "wavelength", p->wind_wavelength);
    cJSON_AddNumberToObject(wind, "speed", p->wind_speed);
    cJSON_AddNumberToObject(wind, "anchor", p->wind_anchor);
    cJSON_AddItemToObject(fx, "wind", wind);

    cJSON *ribbons = cJSON_CreateObject();
    cJSON_AddBoolToObject(ribbons, "on", 1);
    cJSON_AddStringToObject(ribbons, "alg", "v5");
    cJSON_AddNumberToObject(ribbons, "feather", 1.5);
    cJSON_AddNumberToObject(ribbons, "amp", 8);
    cJSON_AddNumberToObject(ribbons, "radius", 12);
    cJSON_AddNumberToObject(ribbons, "wavelength", 200);
    cJSON_AddNumberToObject(ribbons, "speed", 0.5);
    cJSON_AddItemToObject(ribbons, "strokes", cJSON_CreateArray());
    cJSON_AddItemToObject(fx, "ribbons", ribbons);

    cJSON *sheen = cJSON_CreateObject();
    cJSON_AddBoolToObject(sheen, "on", 1);
    cJSON_AddStringToObject(sheen, "style", p->sheen_style);
    cJSON_AddNumberToObject(sheen, "strength", 0.26);
    cJSON_AddNumberToObject(sheen, "width", 0.45);
    cJSON_AddBoolToObject(sheen, "gyro", 1);
    cJSON_AddBoolToObject(sheen, "auto", 1);
    cJSON_AddItemToObject(fx, "sheen", sheen);

    cJSON *fog = cJSON_CreateObject();
    cJSON_AddBoolToObject(fog, "on", p->fog_density > 0.01f ? 1 : 0);
    cJSON_AddNumberToObject(fog, "density", p->fog_density);
    cJSON_AddStringToObject(fog, "color", p->fog_color);
    cJSON_AddItemToObject(fx, "fog", fog);

    cJSON *particles = cJSON_CreateObject();
    cJSON_AddBoolToObject(particles, "on", strcmp(p->particle_type, "none") != 0 ? 1 : 0);
    cJSON_AddStringToObject(particles, "type", p->particle_type);
    cJSON_AddStringToObject(particles, "color", p->particle_color);
    cJSON_AddNumberToObject(particles, "count", 40);
    cJSON_AddStringToObject(particles, "dir", p->particle_dir);
    cJSON_AddItemToObject(fx, "particles", particles);

    cJSON *parallax = cJSON_CreateObject();
    cJSON_AddBoolToObject(parallax, "on", 1);
    cJSON_AddNumberToObject(parallax, "depth", 1.0);
    cJSON_AddItemToObject(fx, "parallax", parallax);

    cJSON_AddItemToObject(root, "fx", fx);

    char *raw = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) return NULL;
    char *copy = dup_net_str(raw);
    free(raw);
    return copy;
}

int svc_imagegen_write_orbm(const char *target_path,
                            const char *metadata_json,
                            const uint8_t *jpeg_data,
                            size_t jpeg_len,
                            size_t *out_total_bytes)
{
    if (!target_path || !jpeg_data || jpeg_len == 0 || jpeg_len > SVC_IMG_MAX_JPEG_BYTES) {
        return ORB_NET_ERR_INVALID;
    }

    const char *meta = metadata_json ? metadata_json : "{}";
    uint32_t meta_len = (uint32_t)strlen(meta);
    uint32_t frame_offset = 20U + meta_len + 8U;

    uint8_t header[20];
    memcpy(header + 0, "ORBM", 4);
    put_le16(header + 4, 1);                     /* version = 1 */
    put_le16(header + 6, 1);                     /* frame count N = 1 */
    put_le16(header + 8, SVC_IMG_TARGET_SIZE);   /* width = 512 */
    put_le16(header + 10, SVC_IMG_TARGET_SIZE);  /* height = 512 */
    put_le16(header + 12, 0);                    /* fps * 100 = 0 (static) */
    put_le16(header + 14, 0);                    /* reserved = 0 */
    put_le32(header + 16, meta_len);             /* metadata length M */

    uint8_t idx_entry[8];
    put_le32(idx_entry + 0, frame_offset);
    put_le32(idx_entry + 4, (uint32_t)jpeg_len);

    uint32_t crc = 0;
    crc = svc_crc32_update(crc, header, sizeof(header));
    crc = svc_crc32_update(crc, (const uint8_t *)meta, meta_len);
    crc = svc_crc32_update(crc, idx_entry, sizeof(idx_entry));
    crc = svc_crc32_update(crc, jpeg_data, jpeg_len);

    uint8_t crc_le[4];
    put_le32(crc_le, crc);

    /* Write atomically to sibling incoming.orbm, then rename -> target_path */
    size_t tmp_cap = strlen(target_path) + 32U;
    char *tmp_path = (char *)orb_net_malloc(tmp_cap);
    if (!tmp_path) return ORB_NET_ERR_NOMEM;
    const char *slash = strrchr(target_path, '/');
    if (slash) {
        size_t dir_len = (size_t)(slash - target_path);
        snprintf(tmp_path, tmp_cap, "%.*s/incoming.orbm", (int)dir_len, target_path);
    } else {
        snprintf(tmp_path, tmp_cap, "incoming.orbm");
    }

    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) {
        orb_net_free(tmp_path);
        return ORB_NET_ERR_IO;
    }

    bool ok = (fwrite(header, 1, sizeof(header), fp) == sizeof(header)) &&
              (fwrite(meta, 1, meta_len, fp) == meta_len) &&
              (fwrite(idx_entry, 1, sizeof(idx_entry), fp) == sizeof(idx_entry)) &&
              (fwrite(jpeg_data, 1, jpeg_len, fp) == jpeg_len) &&
              (fwrite(crc_le, 1, sizeof(crc_le), fp) == sizeof(crc_le));
    if (fflush(fp) != 0) ok = false;
    if (fclose(fp) != 0) ok = false;

    if (!ok) {
        remove(tmp_path);
        orb_net_free(tmp_path);
        return ORB_NET_ERR_IO;
    }

    if (rename(tmp_path, target_path) != 0) {
        remove(tmp_path);
        orb_net_free(tmp_path);
        return ORB_NET_ERR_IO;
    }
    orb_net_free(tmp_path);

    if (out_total_bytes) {
        *out_total_bytes = sizeof(header) + meta_len + sizeof(idx_entry) + jpeg_len + sizeof(crc_le);
    }
    return ORB_NET_OK;
}

void svc_imagegen_result_free(svc_imagegen_result_t *res)
{
    if (!res) return;
    orb_net_free(res->jpeg_data);
    orb_net_free(res->metadata_json);
    orb_net_free(res->error_msg);
    res->jpeg_data = NULL;
    res->jpeg_len = 0;
    res->metadata_json = NULL;
    res->error_msg = NULL;
}

typedef struct {
    char key_buf[256];
    char prompt_buf[1536];
    char auth_val[300];
} imagegen_scratch_t;

int svc_imagegen_generate(const svc_imagegen_req_t *req, svc_imagegen_result_t *out_res)
{
    if (!req || !out_res) return ORB_NET_ERR_INVALID;
    memset(out_res, 0, sizeof(*out_res));

    const svc_img_preset_t *preset = svc_imagegen_get_preset(req->preset);
    const char *url = req->url ? req->url : SVC_IMG_DEFAULT_URL;
    const char *model = req->model ? req->model : SVC_IMG_DEFAULT_MODEL;
    uint32_t conn_to = req->connect_timeout_ms ? req->connect_timeout_ms : 15000;
    uint32_t api_to = req->api_timeout_ms ? req->api_timeout_ms : 120000;
    uint32_t dl_to = req->dl_timeout_ms ? req->dl_timeout_ms : 60000;
    uint8_t quality = req->jpeg_quality ? req->jpeg_quality : 88;

    imagegen_scratch_t *sc = (imagegen_scratch_t *)orb_net_calloc(1, sizeof(*sc));
    if (!sc) {
        out_res->err = ORB_NET_ERR_NOMEM;
        out_res->fail_stage = SVC_IMG_STAGE_CONFIG;
        out_res->error_msg = dup_net_str("Out of memory preparing image request");
        return out_res->err;
    }

    const char *key = (req->api_key && req->api_key[0]) ? req->api_key : NULL;
    if (!key) {
        if (!orb_net_get_api_key(sc->key_buf, sizeof(sc->key_buf))) {
            secure_zero(sc, sizeof(*sc));
            orb_net_free(sc);
            out_res->err = ORB_NET_ERR_INVALID;
            out_res->fail_stage = SVC_IMG_STAGE_CONFIG;
            out_res->error_msg = dup_net_str("MOSS API key not configured");
            return out_res->err;
        }
        key = sc->key_buf;
    }

    svc_imagegen_format_prompt(preset->id, req->user_text, sc->prompt_buf, sizeof(sc->prompt_buf));

    cJSON *root = cJSON_CreateObject();
    cJSON *wm = cJSON_CreateObject();
    if (!root || !wm) {
        cJSON_Delete(root);
        cJSON_Delete(wm);
        secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        out_res->err = ORB_NET_ERR_NOMEM;
        out_res->fail_stage = SVC_IMG_STAGE_API;
        out_res->error_msg = dup_net_str("Out of memory building image request");
        return out_res->err;
    }

    cJSON_AddStringToObject(root, "model", model);
    cJSON_AddStringToObject(root, "prompt", sc->prompt_buf);
    cJSON_AddStringToObject(root, "negative_prompt", preset->negative_prompt);
    cJSON_AddBoolToObject(root, "prompt_enhance", req->prompt_enhance ? 1 : 0);
    cJSON_AddStringToObject(root, "size", "512x512");
    cJSON_AddNumberToObject(root, "n", 1);
    cJSON_AddStringToObject(root, "response_format", "url");
    cJSON_AddBoolToObject(wm, "enabled", 0);
    cJSON_AddItemToObject(root, "output_watermark", wm);
    if (req->seed >= 0) {
        cJSON_AddNumberToObject(root, "seed", (double)req->seed);
    }

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        out_res->err = ORB_NET_ERR_NOMEM;
        out_res->fail_stage = SVC_IMG_STAGE_API;
        out_res->error_msg = dup_net_str("Out of memory serializing image request");
        return out_res->err;
    }

    snprintf(sc->auth_val, sizeof(sc->auth_val), "Bearer %s", key);
    orb_http_header_t hdrs[2] = {
        {.name = "Authorization", .value = sc->auth_val},
        {.name = "Content-Type",  .value = "application/json"},
    };

    uint64_t t0 = orb_net_now_ms();
    orb_http_response_t api_resp = {0};
    int rc = orb_http_post_json(url, hdrs, 2, body, strlen(body), conn_to, api_to, &api_resp);
    out_res->api_ms = (uint32_t)(orb_net_now_ms() - t0);
    out_res->http_status = api_resp.status_code;
    free(body);
    secure_zero(sc, sizeof(*sc));
    orb_net_free(sc);

    if (rc != ORB_NET_OK || api_resp.status_code < 200 || api_resp.status_code >= 300) {
        out_res->err = (rc != ORB_NET_OK) ? rc : ORB_NET_ERR_IO;
        out_res->fail_stage = SVC_IMG_STAGE_API;
        out_res->error_msg = extract_api_error_msg(api_resp.body, api_resp.body_len, "Image API failed");
        orb_http_response_free(&api_resp);
        return out_res->err;
    }

    /* Extract signed OSS image URL (valid 24h; download immediately!) */
    cJSON *jresp = api_resp.body ? cJSON_ParseWithLength((const char *)api_resp.body, api_resp.body_len) : NULL;
    orb_http_response_free(&api_resp);
    if (!jresp) {
        out_res->err = ORB_NET_ERR_IO;
        out_res->fail_stage = SVC_IMG_STAGE_PARSE;
        out_res->error_msg = dup_net_str("Invalid image API JSON");
        return out_res->err;
    }

    const cJSON *jdata = cJSON_GetObjectItemCaseSensitive(jresp, "data");
    const cJSON *d0 = (cJSON_IsArray(jdata) && cJSON_GetArraySize(jdata) > 0) ? cJSON_GetArrayItem(jdata, 0) : NULL;
    const cJSON *jurl = d0 ? cJSON_GetObjectItemCaseSensitive(d0, "url") : NULL;
    if (!cJSON_IsString(jurl) || !jurl->valuestring || jurl->valuestring[0] == '\0') {
        cJSON_Delete(jresp);
        out_res->err = ORB_NET_ERR_IO;
        out_res->fail_stage = SVC_IMG_STAGE_PARSE;
        out_res->error_msg = dup_net_str("Missing data[0].url");
        return out_res->err;
    }
    char *img_url = dup_net_str(jurl->valuestring);
    cJSON_Delete(jresp);
    if (!img_url) {
        out_res->err = ORB_NET_ERR_NOMEM;
        out_res->fail_stage = SVC_IMG_STAGE_PARSE;
        out_res->error_msg = dup_net_str("Out of memory copying image URL");
        return out_res->err;
    }

    /* Immediately download PNG/JPEG into PSRAM (512x512 PNG ~= 770 KB; cap 4 MB).
     * Retry once after 400 ms on transient transport or 5xx/408/429 failure. */
    uint64_t t_dl = orb_net_now_ms();
    orb_http_response_t dl_resp = {0};
    for (int attempt = 0; attempt < 2; attempt++) {
        memset(&dl_resp, 0, sizeof(dl_resp));
        rc = orb_http_get_to_mem(img_url, NULL, 0, conn_to, dl_to, 4 * 1024 * 1024, &dl_resp);
        out_res->dl_http_status = dl_resp.status_code;
        if (rc == ORB_NET_OK && dl_resp.status_code >= 200 && dl_resp.status_code < 300 &&
            dl_resp.body && dl_resp.body_len > 0) {
            break;
        }
        bool transient =
            (rc == ORB_NET_ERR_IO || rc == ORB_NET_ERR_TIMEOUT || rc == ORB_NET_ERR_CLOSED) ||
            (rc == ORB_NET_OK && (dl_resp.status_code == 408 || dl_resp.status_code == 429 ||
                                  (dl_resp.status_code >= 500 && dl_resp.status_code < 600)));
        if (attempt == 0 && transient) {
            orb_http_response_free(&dl_resp);
            orb_net_sleep_ms(400);
            continue;
        }
        break;
    }
    out_res->download_ms = (uint32_t)(orb_net_now_ms() - t_dl);
    orb_net_free(img_url);

    if (rc != ORB_NET_OK || dl_resp.status_code < 200 || dl_resp.status_code >= 300 ||
        !dl_resp.body || dl_resp.body_len == 0) {
        out_res->err = (rc != ORB_NET_OK) ? rc : ORB_NET_ERR_IO;
        out_res->fail_stage = SVC_IMG_STAGE_DOWNLOAD;
        out_res->error_msg = dup_net_str("Failed to download generated image");
        orb_http_response_free(&dl_resp);
        return out_res->err;
    }
    out_res->png_bytes = dl_resp.body_len;

    /* Decode PNG -> encode 512x512 baseline 4:2:0 JPEG (<= 256 KB) in PSRAM,
     * or pass through directly if server returned a valid 512x512 baseline JPEG. */
    uint64_t t_tr = orb_net_now_ms();
    if (is_png_signature(dl_resp.body, dl_resp.body_len)) {
        rc = orb_net_png_to_jpeg(
            dl_resp.body, dl_resp.body_len,
            SVC_IMG_TARGET_SIZE, SVC_IMG_TARGET_SIZE,
            quality, SVC_IMG_MAX_JPEG_BYTES,
            &out_res->jpeg_data, &out_res->jpeg_len
        );
        out_res->transcode_ms = (uint32_t)(orb_net_now_ms() - t_tr);
        orb_http_response_free(&dl_resp);
        if (rc != ORB_NET_OK) {
            out_res->err = rc;
            out_res->fail_stage = SVC_IMG_STAGE_TRANSCODE;
            out_res->error_msg = dup_net_str("PNG->JPEG transcode failed");
            return rc;
        }
    } else if (dl_resp.body_len >= 2U && dl_resp.body[0] == 0xFF && dl_resp.body[1] == 0xD8) {
        if (is_valid_baseline_jpeg_512(dl_resp.body, dl_resp.body_len)) {
            out_res->jpeg_data = dl_resp.body;
            out_res->jpeg_len = dl_resp.body_len;
            dl_resp.body = NULL;
            dl_resp.body_len = 0;
            out_res->transcode_ms = (uint32_t)(orb_net_now_ms() - t_tr);
        } else {
            out_res->transcode_ms = (uint32_t)(orb_net_now_ms() - t_tr);
            orb_http_response_free(&dl_resp);
            out_res->err = ORB_NET_ERR_UNSUPPORTED;
            out_res->fail_stage = SVC_IMG_STAGE_TRANSCODE;
            out_res->error_msg = dup_net_str("Unsupported JPEG format");
            return out_res->err;
        }
    } else {
        out_res->transcode_ms = (uint32_t)(orb_net_now_ms() - t_tr);
        orb_http_response_free(&dl_resp);
        out_res->err = ORB_NET_ERR_UNSUPPORTED;
        out_res->fail_stage = SVC_IMG_STAGE_TRANSCODE;
        out_res->error_msg = dup_net_str("Unsupported image format");
        return out_res->err;
    }

    out_res->metadata_json = svc_imagegen_build_orbm_metadata(preset->id, req->user_text, req->created_iso);
    if (!out_res->metadata_json) {
        svc_imagegen_result_free(out_res);
        out_res->err = ORB_NET_ERR_NOMEM;
        out_res->fail_stage = SVC_IMG_STAGE_ORBM;
        out_res->error_msg = dup_net_str("Out of memory building ORBM metadata");
        return ORB_NET_ERR_NOMEM;
    }

    if (req->out_orbm_path && req->out_orbm_path[0]) {
        rc = svc_imagegen_write_orbm(req->out_orbm_path, out_res->metadata_json,
                                     out_res->jpeg_data, out_res->jpeg_len,
                                     &out_res->orbm_bytes);
        if (rc != ORB_NET_OK) {
            out_res->err = rc;
            out_res->fail_stage = SVC_IMG_STAGE_ORBM;
            out_res->error_msg = dup_net_str("Failed to write ORBM file");
            return rc;
        }
    }

    out_res->err = ORB_NET_OK;
    out_res->fail_stage = SVC_IMG_STAGE_NONE;
    return ORB_NET_OK;
}
