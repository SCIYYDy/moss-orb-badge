#include "orb_media.h"
#include "orb_platform_fs.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#else
#include <pthread.h>
#include <unistd.h>
#endif

#ifndef ESP_PLATFORM
extern bool orb_platform_fs_sim_resolve_path(const char *vpath, char *out, size_t out_cap);
#endif

/* ============================================================================
 * Factory-Reset /media Write Freeze Barrier (self-contained)
 * ============================================================================ */

#ifdef ESP_PLATFORM
static StaticSemaphore_t s_media_barrier_mu_buf;
static SemaphoreHandle_t s_media_barrier_mu = NULL;
static portMUX_TYPE      s_media_barrier_spin = portMUX_INITIALIZER_UNLOCKED;

static void media_barrier_lock(void)
{
    if (!s_media_barrier_mu) {
        portENTER_CRITICAL(&s_media_barrier_spin);
        if (!s_media_barrier_mu) {
            s_media_barrier_mu = xSemaphoreCreateMutexStatic(&s_media_barrier_mu_buf);
        }
        portEXIT_CRITICAL(&s_media_barrier_spin);
    }
    xSemaphoreTake(s_media_barrier_mu, portMAX_DELAY);
}

static void media_barrier_unlock(void)
{
    xSemaphoreGive(s_media_barrier_mu);
}

static void media_barrier_sleep_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}
#else
static pthread_mutex_t s_media_barrier_mu = PTHREAD_MUTEX_INITIALIZER;

static void media_barrier_lock(void)   { pthread_mutex_lock(&s_media_barrier_mu); }
static void media_barrier_unlock(void) { pthread_mutex_unlock(&s_media_barrier_mu); }
static void media_barrier_sleep_ms(uint32_t ms) { usleep((useconds_t)ms * 1000u); }
#endif

static bool     s_media_write_frozen = false;
static uint32_t s_media_active_writers = 0;

void orb_media_write_barrier_begin(void)
{
    media_barrier_lock();
    s_media_write_frozen = true;
    media_barrier_unlock();
}

void orb_media_write_barrier_end(void)
{
    media_barrier_lock();
    s_media_write_frozen = false;
    media_barrier_unlock();
}

bool orb_media_write_barrier_active(void)
{
    media_barrier_lock();
    bool f = s_media_write_frozen;
    media_barrier_unlock();
    return f;
}

bool orb_media_write_barrier_wait_quiesce(uint32_t timeout_ms)
{
    uint32_t waited = 0;
    for (;;) {
        media_barrier_lock();
        uint32_t n = s_media_active_writers;
        media_barrier_unlock();
        if (n == 0) return true;
        if (waited >= timeout_ms) return false;
        uint32_t step = (timeout_ms - waited > 10u) ? 10u : (timeout_ms - waited);
        media_barrier_sleep_ms(step);
        waited += step;
    }
}

static bool media_writer_try_enter(void)
{
    media_barrier_lock();
    if (s_media_write_frozen) {
        media_barrier_unlock();
        return false;
    }
    s_media_active_writers++;
    media_barrier_unlock();
    return true;
}

static void media_writer_leave(void)
{
    media_barrier_lock();
    if (s_media_active_writers > 0) s_media_active_writers--;
    media_barrier_unlock();
}

/* ============================================================================
 * Little-Endian Helpers
 * ============================================================================ */

static inline uint16_t rd_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline void wr_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* ============================================================================
 * IEEE 802.3 CRC32 (poly 0xEDB88320)
 * ============================================================================ */

static uint32_t s_crc_tbl[256];
static bool     s_crc_ready = false;

static void crc32_build_table(void)
{
    if (s_crc_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        s_crc_tbl[i] = c;
    }
    s_crc_ready = true;
}

uint32_t orb_media_crc32_init(void)
{
    crc32_build_table();
    return 0xFFFFFFFFu;
}

uint32_t orb_media_crc32_update(uint32_t state, const void *data, size_t len)
{
    if (!data || len == 0) return state;
    crc32_build_table();
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = state;
    for (size_t i = 0; i < len; i++) {
        c = s_crc_tbl[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    }
    return c;
}

uint32_t orb_media_crc32_final(uint32_t state)
{
    return state ^ 0xFFFFFFFFu;
}

uint32_t orb_media_crc32(const void *data, size_t len)
{
    return orb_media_crc32_final(orb_media_crc32_update(orb_media_crc32_init(), data, len));
}

/* ============================================================================
 * Defaults
 * ============================================================================ */

void orb_media_fx_defaults(orb_media_fx_t *fx)
{
    if (!fx) return;
    memset(fx, 0, sizeof(*fx));

    fx->enabled          = true;

    fx->wind.on          = false;
    fx->wind.mode        = ORB_FX_WIND_FIELD;
    fx->wind.amp         = 4.0f;
    fx->wind.wavelength  = 150.0f;
    fx->wind.speed       = 0.8f;
    fx->wind.anchor      = 0.6f;

    fx->ribbons.on         = true;
    fx->ribbons.alg        = ORB_FX_RIBBON_V5;
    fx->ribbons.feather    = 1.5f;
    fx->ribbons.amp        = 8.0f;
    fx->ribbons.radius     = 12.0f;
    fx->ribbons.wavelength = 200.0f;
    fx->ribbons.speed      = 0.5f;
    fx->ribbons.stroke_count = 0;

    fx->sheen.on         = true;
    fx->sheen.style      = ORB_FX_SHEEN_HOLO;
    fx->sheen.strength   = 0.26f;
    fx->sheen.width      = 0.45f;
    fx->sheen.gyro       = true;
    fx->sheen.auto_sweep = true;

    fx->fog.on           = true;
    fx->fog.density      = 0.5f;
    fx->fog.color_rgb    = 0xFFF6ECu;

    fx->particles.on        = true;
    fx->particles.type      = ORB_FX_PARTICLE_DUST;
    fx->particles.color_rgb = 0xFFD68Cu;
    fx->particles.count     = 40u;
    fx->particles.dir       = ORB_FX_DIR_UP;

    fx->parallax.on      = true;
    fx->parallax.depth   = 1.0f;
}

void orb_media_meta_defaults(orb_media_meta_t *meta)
{
    if (!meta) return;
    memset(meta, 0, sizeof(*meta));
    snprintf(meta->source, sizeof(meta->source), "upload");
    orb_media_fx_defaults(&meta->fx);
}

/* ============================================================================
 * Minimal Self-Contained JSON Parser (strictly skips unknown keys)
 * ============================================================================ */

typedef struct {
    const char *p;
    const char *end;
    bool        err;
} jcur_t;

static void j_skip_ws(jcur_t *c)
{
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) {
        c->p++;
    }
}

static bool j_consume(jcur_t *c, char ch)
{
    j_skip_ws(c);
    if (c->p < c->end && *c->p == ch) {
        c->p++;
        return true;
    }
    return false;
}

static int hex_val(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static void append_utf8(char *out, size_t cap, size_t *pos, uint32_t cp)
{
    char tmp[4];
    size_t n = 0;
    if (cp <= 0x7Fu) {
        tmp[0] = (char)cp;
        n = 1;
    } else if (cp <= 0x7FFu) {
        tmp[0] = (char)(0xC0u | (cp >> 6));
        tmp[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp <= 0xFFFFu) {
        tmp[0] = (char)(0xE0u | (cp >> 12));
        tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else if (cp <= 0x10FFFFu) {
        tmp[0] = (char)(0xF0u | (cp >> 18));
        tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    }
    if (out && cap > 0 && (*pos + n < cap)) {
        memcpy(out + *pos, tmp, n);
        *pos += n;
    }
}

static bool j_parse_string(jcur_t *c, char *out, size_t out_cap)
{
    j_skip_ws(c);
    if (c->p >= c->end || *c->p != '"') {
        c->err = true;
        return false;
    }
    c->p++;
    size_t pos = 0;

    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (out && out_cap > 0) out[pos] = '\0';
            return true;
        }
        if (ch == '\\') {
            if (c->p >= c->end) { c->err = true; return false; }
            char esc = *c->p++;
            char rep = 0;
            switch (esc) {
                case '"':  rep = '"';  break;
                case '\\': rep = '\\'; break;
                case '/':  rep = '/';  break;
                case 'b':  rep = '\b'; break;
                case 'f':  rep = '\f'; break;
                case 'n':  rep = '\n'; break;
                case 'r':  rep = '\r'; break;
                case 't':  rep = '\t'; break;
                case 'u': {
                    if (c->end - c->p < 4) { c->err = true; return false; }
                    int h0 = hex_val(c->p[0]), h1 = hex_val(c->p[1]);
                    int h2 = hex_val(c->p[2]), h3 = hex_val(c->p[3]);
                    if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) { c->err = true; return false; }
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    c->p += 4;
                    append_utf8(out, out_cap, &pos, cp);
                    continue;
                }
                default:
                    rep = esc;
                    break;
            }
            if (out && out_cap > 0 && pos + 1 < out_cap) out[pos++] = rep;
        } else {
            if (out && out_cap > 0 && pos + 1 < out_cap) out[pos++] = ch;
        }
    }
    c->err = true;
    return false;
}

static bool j_parse_number(jcur_t *c, double *out)
{
    j_skip_ws(c);
    if (c->p >= c->end) { c->err = true; return false; }
    const char *start = c->p;
    if (*c->p == '-') c->p++;
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) { c->err = true; return false; }
    while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    if (c->p < c->end && *c->p == '.') {
        c->p++;
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    }
    if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
        c->p++;
        if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    }
    char tmp[64];
    size_t len = (size_t)(c->p - start);
    if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
    memcpy(tmp, start, len);
    tmp[len] = '\0';
    if (out) *out = strtod(tmp, NULL);
    return true;
}

static bool j_parse_bool(jcur_t *c, bool *out)
{
    j_skip_ws(c);
    if (c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        if (out) *out = true;
        return true;
    }
    if (c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        if (out) *out = false;
        return true;
    }
    c->err = true;
    return false;
}

static bool j_try_null(jcur_t *c)
{
    j_skip_ws(c);
    if (c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        return true;
    }
    return false;
}

static bool j_skip_value(jcur_t *c, int depth)
{
    if (depth > 16) { c->err = true; return false; }
    j_skip_ws(c);
    if (c->p >= c->end) { c->err = true; return false; }
    char ch = *c->p;
    if (ch == '"') {
        return j_parse_string(c, NULL, 0);
    } else if (ch == '{') {
        c->p++;
        if (j_consume(c, '}')) return true;
        for (;;) {
            if (!j_parse_string(c, NULL, 0)) return false;
            if (!j_consume(c, ':')) { c->err = true; return false; }
            if (!j_skip_value(c, depth + 1)) return false;
            if (j_consume(c, ',')) continue;
            if (j_consume(c, '}')) return true;
            c->err = true;
            return false;
        }
    } else if (ch == '[') {
        c->p++;
        if (j_consume(c, ']')) return true;
        for (;;) {
            if (!j_skip_value(c, depth + 1)) return false;
            if (j_consume(c, ',')) continue;
            if (j_consume(c, ']')) return true;
            c->err = true;
            return false;
        }
    } else if (ch == 't' || ch == 'f') {
        return j_parse_bool(c, NULL);
    } else if (ch == 'n') {
        if (j_try_null(c)) return true;
        c->err = true;
        return false;
    } else {
        return j_parse_number(c, NULL);
    }
}

static bool parse_hex_color(const char *s, uint32_t *out_rgb)
{
    if (!s || !out_rgb) return false;
    if (*s == '#') s++;
    if (strlen(s) != 6) return false;
    uint32_t v = 0;
    for (int i = 0; i < 6; i++) {
        int h = hex_val(s[i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    *out_rgb = v;
    return true;
}

static bool j_parse_strokes(jcur_t *c, orb_media_fx_t *fx)
{
    j_skip_ws(c);
    if (j_try_null(c)) return true;
    if (!j_consume(c, '[')) return j_skip_value(c, 0);

    fx->ribbons.stroke_count = 0;
    if (j_consume(c, ']')) return true;

    for (;;) {
        if (!j_consume(c, '[')) { c->err = true; return false; }
        orb_media_stroke_t *dst_st = (fx->ribbons.stroke_count < ORB_MEDIA_MAX_STROKES)
                                   ? &fx->ribbons.strokes[fx->ribbons.stroke_count]
                                   : NULL;
        if (dst_st) {
            memset(dst_st, 0, sizeof(*dst_st));
        }
        if (!j_consume(c, ']')) {
            for (;;) {
                if (!j_consume(c, '[')) { c->err = true; return false; }
                double px = 0.0, py = 0.0;
                if (!j_parse_number(c, &px)) return false;
                if (!j_consume(c, ',')) { c->err = true; return false; }
                if (!j_parse_number(c, &py)) return false;
                /* Skip any extra coords gracefully */
                while (j_consume(c, ',')) {
                    if (!j_skip_value(c, 1)) return false;
                }
                if (!j_consume(c, ']')) { c->err = true; return false; }
                if (dst_st && dst_st->count < ORB_MEDIA_MAX_STROKE_PTS) {
                    dst_st->pts[dst_st->count].x = (float)px;
                    dst_st->pts[dst_st->count].y = (float)py;
                    dst_st->count++;
                }
                if (j_consume(c, ',')) continue;
                if (j_consume(c, ']')) break;
                c->err = true;
                return false;
            }
        }
        if (dst_st) {
            if (dst_st->count >= 2) {
                fx->ribbons.stroke_count++;
            } else {
                dst_st->count = 0;
            }
        }
        if (j_consume(c, ',')) continue;
        if (j_consume(c, ']')) return true;
        c->err = true;
        return false;
    }
}

static bool j_parse_wind(jcur_t *c, orb_media_fx_t *fx)
{
    if (!j_consume(c, '{')) return j_skip_value(c, 0);
    if (j_consume(c, '}')) return true;
    for (;;) {
        char key[32];
        if (!j_parse_string(c, key, sizeof(key))) return false;
        if (!j_consume(c, ':')) { c->err = true; return false; }
        double num = 0.0;
        char str[32];
        if (strcmp(key, "on") == 0) {
            if (!j_parse_bool(c, &fx->wind.on)) return false;
        } else if (strcmp(key, "mode") == 0) {
            if (!j_parse_string(c, str, sizeof(str))) return false;
            fx->wind.mode = (strcmp(str, "row") == 0) ? ORB_FX_WIND_ROW : ORB_FX_WIND_FIELD;
        } else if (strcmp(key, "amp") == 0) {
            if (!j_parse_number(c, &num)) return false;
            fx->wind.amp = (float)num;
        } else if (strcmp(key, "wavelength") == 0) {
            if (!j_parse_number(c, &num)) return false;
            if (num >= 10.0) fx->wind.wavelength = (float)num;
        } else if (strcmp(key, "speed") == 0) {
            if (!j_parse_number(c, &num)) return false;
            fx->wind.speed = (float)num;
        } else if (strcmp(key, "anchor") == 0) {
            if (!j_parse_number(c, &num)) return false;
            fx->wind.anchor = (float)num;
        } else {
            if (!j_skip_value(c, 1)) return false;
        }
        if (j_consume(c, ',')) continue;
        if (j_consume(c, '}')) return true;
        c->err = true;
        return false;
    }
}

static bool j_parse_ribbons(jcur_t *c, orb_media_fx_t *fx)
{
    if (!j_consume(c, '{')) return j_skip_value(c, 0);
    if (j_consume(c, '}')) return true;
    for (;;) {
        char key[32];
        if (!j_parse_string(c, key, sizeof(key))) return false;
        if (!j_consume(c, ':')) { c->err = true; return false; }
        double num = 0.0;
        char str[32];
        if (strcmp(key, "on") == 0) {
            if (!j_parse_bool(c, &fx->ribbons.on)) return false;
        } else if (strcmp(key, "alg") == 0) {
            if (!j_parse_string(c, str, sizeof(str))) return false;
            fx->ribbons.alg = (strcmp(str, "v4") == 0) ? ORB_FX_RIBBON_V4 : ORB_FX_RIBBON_V5;
        } else if (strcmp(key, "feather") == 0) {
            if (!j_parse_number(c, &num)) return false;
            if (num < 0.0) num = 0.0;
            if (num > 3.0) num = 3.0;
            fx->ribbons.feather = (float)num;
        } else if (strcmp(key, "amp") == 0) {
            if (!j_parse_number(c, &num)) return false;
            fx->ribbons.amp = (float)num;
        } else if (strcmp(key, "radius") == 0) {
            if (!j_parse_number(c, &num)) return false;
            if (num >= 4.0) fx->ribbons.radius = (float)num;
        } else if (strcmp(key, "wavelength") == 0) {
            if (!j_parse_number(c, &num)) return false;
            if (num >= 10.0) fx->ribbons.wavelength = (float)num;
        } else if (strcmp(key, "speed") == 0) {
            if (!j_parse_number(c, &num)) return false;
            fx->ribbons.speed = (float)num;
        } else if (strcmp(key, "strokes") == 0) {
            if (!j_parse_strokes(c, fx)) return false;
        } else {
            if (!j_skip_value(c, 1)) return false;
        }
        if (j_consume(c, ',')) continue;
        if (j_consume(c, '}')) return true;
        c->err = true;
        return false;
    }
}

static bool j_parse_sheen(jcur_t *c, orb_media_fx_t *fx)
{
    if (!j_consume(c, '{')) return j_skip_value(c, 0);
    if (j_consume(c, '}')) return true;
    for (;;) {
        char key[32];
        if (!j_parse_string(c, key, sizeof(key))) return false;
        if (!j_consume(c, ':')) { c->err = true; return false; }
        double num = 0.0;
        char str[32];
        if (strcmp(key, "on") == 0) {
            if (!j_parse_bool(c, &fx->sheen.on)) return false;
        } else if (strcmp(key, "style") == 0) {
            if (!j_parse_string(c, str, sizeof(str))) return false;
            if (strcmp(str, "gold") == 0) fx->sheen.style = ORB_FX_SHEEN_GOLD;
            else if (strcmp(str, "white") == 0) fx->sheen.style = ORB_FX_SHEEN_WHITE;
            else fx->sheen.style = ORB_FX_SHEEN_HOLO;
        } else if (strcmp(key, "strength") == 0) {
            if (!j_parse_number(c, &num)) return false;
            fx->sheen.strength = (float)num;
        } else if (strcmp(key, "width") == 0) {
            if (!j_parse_number(c, &num)) return false;
            if (num >= 0.05) fx->sheen.width = (float)num;
        } else if (strcmp(key, "gyro") == 0) {
            if (!j_parse_bool(c, &fx->sheen.gyro)) return false;
        } else if (strcmp(key, "auto") == 0) {
            if (!j_parse_bool(c, &fx->sheen.auto_sweep)) return false;
        } else {
            if (!j_skip_value(c, 1)) return false;
        }
        if (j_consume(c, ',')) continue;
        if (j_consume(c, '}')) return true;
        c->err = true;
        return false;
    }
}

static bool j_parse_fog(jcur_t *c, orb_media_fx_t *fx)
{
    if (!j_consume(c, '{')) return j_skip_value(c, 0);
    if (j_consume(c, '}')) return true;
    for (;;) {
        char key[32];
        if (!j_parse_string(c, key, sizeof(key))) return false;
        if (!j_consume(c, ':')) { c->err = true; return false; }
        double num = 0.0;
        char str[32];
        if (strcmp(key, "on") == 0) {
            if (!j_parse_bool(c, &fx->fog.on)) return false;
        } else if (strcmp(key, "density") == 0) {
            if (!j_parse_number(c, &num)) return false;
            fx->fog.density = (float)num;
        } else if (strcmp(key, "color") == 0) {
            if (!j_parse_string(c, str, sizeof(str))) return false;
            (void)parse_hex_color(str, &fx->fog.color_rgb);
        } else {
            if (!j_skip_value(c, 1)) return false;
        }
        if (j_consume(c, ',')) continue;
        if (j_consume(c, '}')) return true;
        c->err = true;
        return false;
    }
}

static bool j_parse_particles(jcur_t *c, orb_media_fx_t *fx)
{
    if (!j_consume(c, '{')) return j_skip_value(c, 0);
    if (j_consume(c, '}')) return true;
    for (;;) {
        char key[32];
        if (!j_parse_string(c, key, sizeof(key))) return false;
        if (!j_consume(c, ':')) { c->err = true; return false; }
        double num = 0.0;
        char str[32];
        if (strcmp(key, "on") == 0) {
            if (!j_parse_bool(c, &fx->particles.on)) return false;
        } else if (strcmp(key, "type") == 0) {
            if (!j_parse_string(c, str, sizeof(str))) return false;
            if (strcmp(str, "petal") == 0) fx->particles.type = ORB_FX_PARTICLE_PETAL;
            else if (strcmp(str, "snow") == 0) fx->particles.type = ORB_FX_PARTICLE_SNOW;
            else if (strcmp(str, "ember") == 0) fx->particles.type = ORB_FX_PARTICLE_EMBER;
            else if (strcmp(str, "star") == 0) fx->particles.type = ORB_FX_PARTICLE_STAR;
            else if (strcmp(str, "none") == 0) fx->particles.type = ORB_FX_PARTICLE_NONE;
            else fx->particles.type = ORB_FX_PARTICLE_DUST;
        } else if (strcmp(key, "color") == 0) {
            if (!j_parse_string(c, str, sizeof(str))) return false;
            (void)parse_hex_color(str, &fx->particles.color_rgb);
        } else if (strcmp(key, "count") == 0) {
            if (!j_parse_number(c, &num)) return false;
            if (num < 0.0) num = 0.0;
            if (num > 64.0) num = 64.0;
            fx->particles.count = (uint16_t)lround(num);
        } else if (strcmp(key, "dir") == 0) {
            if (!j_parse_string(c, str, sizeof(str))) return false;
            if (strcmp(str, "down") == 0) fx->particles.dir = ORB_FX_DIR_DOWN;
            else if (strcmp(str, "drift") == 0) fx->particles.dir = ORB_FX_DIR_DRIFT;
            else fx->particles.dir = ORB_FX_DIR_UP;
        } else {
            if (!j_skip_value(c, 1)) return false;
        }
        if (j_consume(c, ',')) continue;
        if (j_consume(c, '}')) return true;
        c->err = true;
        return false;
    }
}

static bool j_parse_parallax(jcur_t *c, orb_media_fx_t *fx)
{
    if (!j_consume(c, '{')) return j_skip_value(c, 0);
    if (j_consume(c, '}')) return true;
    for (;;) {
        char key[32];
        if (!j_parse_string(c, key, sizeof(key))) return false;
        if (!j_consume(c, ':')) { c->err = true; return false; }
        double num = 0.0;
        if (strcmp(key, "on") == 0) {
            if (!j_parse_bool(c, &fx->parallax.on)) return false;
        } else if (strcmp(key, "depth") == 0) {
            if (!j_parse_number(c, &num)) return false;
            fx->parallax.depth = (float)num;
        } else {
            if (!j_skip_value(c, 1)) return false;
        }
        if (j_consume(c, ',')) continue;
        if (j_consume(c, '}')) return true;
        c->err = true;
        return false;
    }
}

static bool j_parse_fx(jcur_t *c, orb_media_fx_t *fx)
{
    if (j_try_null(c)) return true;
    if (!j_consume(c, '{')) return j_skip_value(c, 0);
    if (j_consume(c, '}')) return true;
    for (;;) {
        char key[32];
        if (!j_parse_string(c, key, sizeof(key))) return false;
        if (!j_consume(c, ':')) { c->err = true; return false; }
        if (strcmp(key, "enabled") == 0) {
            if (!j_parse_bool(c, &fx->enabled)) return false;
        } else if (strcmp(key, "wind") == 0) {
            if (!j_parse_wind(c, fx)) return false;
        } else if (strcmp(key, "ribbons") == 0) {
            if (!j_parse_ribbons(c, fx)) return false;
        } else if (strcmp(key, "sheen") == 0) {
            if (!j_parse_sheen(c, fx)) return false;
        } else if (strcmp(key, "fog") == 0) {
            if (!j_parse_fog(c, fx)) return false;
        } else if (strcmp(key, "particles") == 0) {
            if (!j_parse_particles(c, fx)) return false;
        } else if (strcmp(key, "parallax") == 0) {
            if (!j_parse_parallax(c, fx)) return false;
        } else {
            if (!j_skip_value(c, 1)) return false;
        }
        if (j_consume(c, ',')) continue;
        if (j_consume(c, '}')) return true;
        c->err = true;
        return false;
    }
}

orb_media_err_t orb_media_parse_meta_json(const char *json, size_t len, orb_media_meta_t *out)
{
    if (!out) return ORB_MEDIA_ERR_META;
    orb_media_meta_defaults(out);
    if (!json || len == 0) return ORB_MEDIA_OK;

    jcur_t c = { .p = json, .end = json + len, .err = false };
    if (!j_consume(&c, '{')) return ORB_MEDIA_ERR_META;
    if (j_consume(&c, '}')) return ORB_MEDIA_OK;

    for (;;) {
        char key[48];
        if (!j_parse_string(&c, key, sizeof(key))) return ORB_MEDIA_ERR_META;
        if (!j_consume(&c, ':')) return ORB_MEDIA_ERR_META;

        if (strcmp(key, "source") == 0) {
            if (!j_try_null(&c) && !j_parse_string(&c, out->source, sizeof(out->source))) {
                return ORB_MEDIA_ERR_META;
            }
        } else if (strcmp(key, "title") == 0) {
            if (j_try_null(&c)) {
                out->title[0] = '\0';
            } else if (!j_parse_string(&c, out->title, sizeof(out->title))) {
                return ORB_MEDIA_ERR_META;
            }
        } else if (strcmp(key, "preset") == 0) {
            if (j_try_null(&c)) {
                out->preset[0] = '\0';
            } else if (!j_parse_string(&c, out->preset, sizeof(out->preset))) {
                return ORB_MEDIA_ERR_META;
            }
        } else if (strcmp(key, "created") == 0) {
            if (j_try_null(&c)) {
                out->created[0] = '\0';
            } else if (!j_parse_string(&c, out->created, sizeof(out->created))) {
                return ORB_MEDIA_ERR_META;
            }
        } else if (strcmp(key, "fx") == 0) {
            if (!j_parse_fx(&c, &out->fx)) return ORB_MEDIA_ERR_META;
        } else {
            if (!j_skip_value(&c, 0)) return ORB_MEDIA_ERR_META;
        }

        if (j_consume(&c, ',')) continue;
        if (j_consume(&c, '}')) return ORB_MEDIA_OK;
        return ORB_MEDIA_ERR_META;
    }
}

/* ============================================================================
 * Metadata JSON Serializer
 * ============================================================================ */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} jbuf_t;

static void jb_append(jbuf_t *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t rem = (b->buf && b->len < b->cap) ? (b->cap - b->len) : 0;
    int n = vsnprintf(rem > 0 ? (b->buf + b->len) : NULL, rem, fmt, ap);
    va_end(ap);
    if (n > 0) b->len += (size_t)n;
}

static void jb_append_escaped(jbuf_t *b, const char *s)
{
    jb_append(b, "\"");
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
                case '"':  jb_append(b, "\\\""); break;
                case '\\': jb_append(b, "\\\\"); break;
                case '\n': jb_append(b, "\\n");  break;
                case '\r': jb_append(b, "\\r");  break;
                case '\t': jb_append(b, "\\t");  break;
                default:
                    if (*p < 0x20u) {
                        jb_append(b, "\\u%04x", (unsigned)*p);
                    } else {
                        jb_append(b, "%c", (char)*p);
                    }
                    break;
            }
        }
    }
    jb_append(b, "\"");
}

static const char *sheen_style_str(orb_fx_sheen_style_t st)
{
    switch (st) {
        case ORB_FX_SHEEN_GOLD:  return "gold";
        case ORB_FX_SHEEN_WHITE: return "white";
        case ORB_FX_SHEEN_HOLO:
        default:                 return "holo";
    }
}

static const char *particle_type_str(orb_fx_particle_type_t tp)
{
    switch (tp) {
        case ORB_FX_PARTICLE_NONE:  return "none";
        case ORB_FX_PARTICLE_PETAL: return "petal";
        case ORB_FX_PARTICLE_SNOW:  return "snow";
        case ORB_FX_PARTICLE_EMBER: return "ember";
        case ORB_FX_PARTICLE_STAR:  return "star";
        case ORB_FX_PARTICLE_DUST:
        default:                    return "dust";
    }
}

static const char *particle_dir_str(orb_fx_particle_dir_t d)
{
    switch (d) {
        case ORB_FX_DIR_DOWN:  return "down";
        case ORB_FX_DIR_DRIFT: return "drift";
        case ORB_FX_DIR_UP:
        default:               return "up";
    }
}

size_t orb_media_format_meta_json(const orb_media_meta_t *meta, char *buf, size_t buf_cap)
{
    if (!meta) return 0;
    const orb_media_fx_t *fx = &meta->fx;
    jbuf_t b = { .buf = buf, .cap = buf_cap, .len = 0 };

    jb_append(&b, "{\"source\":");
    jb_append_escaped(&b, meta->source[0] ? meta->source : "upload");
    if (meta->title[0]) {
        jb_append(&b, ",\"title\":");
        jb_append_escaped(&b, meta->title);
    }
    jb_append(&b, ",\"preset\":");
    if (meta->preset[0]) {
        jb_append_escaped(&b, meta->preset);
    } else {
        jb_append(&b, "null");
    }
    if (meta->created[0]) {
        jb_append(&b, ",\"created\":");
        jb_append_escaped(&b, meta->created);
    }

    jb_append(&b, ",\"fx\":{\"enabled\":%s", fx->enabled ? "true" : "false");

    jb_append(&b,
              ",\"wind\":{\"on\":%s,\"mode\":\"%s\",\"amp\":%.2f,\"wavelength\":%.1f,\"speed\":%.2f,\"anchor\":%.2f}",
              fx->wind.on ? "true" : "false",
              (fx->wind.mode == ORB_FX_WIND_ROW) ? "row" : "field",
              (double)fx->wind.amp,
              (double)fx->wind.wavelength,
              (double)fx->wind.speed,
              (double)fx->wind.anchor);

    jb_append(&b,
              ",\"ribbons\":{\"on\":%s,\"alg\":\"%s\",\"feather\":%.2f,\"amp\":%.2f,\"radius\":%.1f,\"wavelength\":%.1f,\"speed\":%.2f,\"strokes\":[",
              fx->ribbons.on ? "true" : "false",
              (fx->ribbons.alg == ORB_FX_RIBBON_V4) ? "v4" : "v5",
              (double)fx->ribbons.feather,
              (double)fx->ribbons.amp,
              (double)fx->ribbons.radius,
              (double)fx->ribbons.wavelength,
              (double)fx->ribbons.speed);

    for (uint8_t s = 0; s < fx->ribbons.stroke_count && s < ORB_MEDIA_MAX_STROKES; s++) {
        if (s > 0) jb_append(&b, ",");
        jb_append(&b, "[");
        const orb_media_stroke_t *st = &fx->ribbons.strokes[s];
        for (uint16_t i = 0; i < st->count && i < ORB_MEDIA_MAX_STROKE_PTS; i++) {
            if (i > 0) jb_append(&b, ",");
            jb_append(&b, "[%d,%d]", (int)lroundf(st->pts[i].x), (int)lroundf(st->pts[i].y));
        }
        jb_append(&b, "]");
    }
    jb_append(&b, "]}");

    jb_append(&b,
              ",\"sheen\":{\"on\":%s,\"style\":\"%s\",\"strength\":%.2f,\"width\":%.2f,\"gyro\":%s,\"auto\":%s}",
              fx->sheen.on ? "true" : "false",
              sheen_style_str(fx->sheen.style),
              (double)fx->sheen.strength,
              (double)fx->sheen.width,
              fx->sheen.gyro ? "true" : "false",
              fx->sheen.auto_sweep ? "true" : "false");

    jb_append(&b,
              ",\"fog\":{\"on\":%s,\"density\":%.2f,\"color\":\"#%06x\"}",
              fx->fog.on ? "true" : "false",
              (double)fx->fog.density,
              (unsigned)(fx->fog.color_rgb & 0xFFFFFFu));

    jb_append(&b,
              ",\"particles\":{\"on\":%s,\"type\":\"%s\",\"color\":\"#%06x\",\"count\":%u,\"dir\":\"%s\"}",
              fx->particles.on ? "true" : "false",
              particle_type_str(fx->particles.type),
              (unsigned)(fx->particles.color_rgb & 0xFFFFFFu),
              (unsigned)fx->particles.count,
              particle_dir_str(fx->particles.dir));

    jb_append(&b,
              ",\"parallax\":{\"on\":%s,\"depth\":%.2f}}}",
              fx->parallax.on ? "true" : "false",
              (double)fx->parallax.depth);

    if (buf && buf_cap > 0) {
        if (b.len < buf_cap) buf[b.len] = '\0';
        else buf[buf_cap - 1] = '\0';
    }
    return b.len;
}

/* ============================================================================
 * Header / Index Validation & Streaming CRC32
 * ============================================================================ */

static orb_media_err_t parse_header_bytes(const uint8_t raw[ORBM_HEADER_SIZE],
                                          size_t file_size,
                                          orb_media_header_t *hdr)
{
    if (raw[0] != ORBM_MAGIC_0 || raw[1] != ORBM_MAGIC_1 ||
        raw[2] != ORBM_MAGIC_2 || raw[3] != ORBM_MAGIC_3) {
        return ORB_MEDIA_ERR_MAGIC;
    }
    hdr->version     = rd_u16_le(raw + 4);
    hdr->frame_count = rd_u16_le(raw + 6);
    hdr->width       = rd_u16_le(raw + 8);
    hdr->height      = rd_u16_le(raw + 10);
    hdr->fps_x100    = rd_u16_le(raw + 12);
    hdr->reserved    = rd_u16_le(raw + 14);
    hdr->meta_len    = rd_u32_le(raw + 16);

    if (hdr->version != ORBM_VERSION) {
        return ORB_MEDIA_ERR_VERSION;
    }
    if (hdr->frame_count < 1 || hdr->frame_count > ORBM_MAX_FRAMES) {
        return ORB_MEDIA_ERR_FORMAT;
    }
    if (hdr->width != ORBM_CANVAS_W || hdr->height != ORBM_CANVAS_H) {
        return ORB_MEDIA_ERR_FORMAT;
    }
    if (hdr->frame_count > 1 && (hdr->fps_x100 < 100 || hdr->fps_x100 > 3000)) {
        return ORB_MEDIA_ERR_FORMAT;
    }
    if (hdr->meta_len > ORBM_MAX_META_BYTES) {
        return ORB_MEDIA_ERR_FORMAT;
    }

    size_t min_size = (size_t)ORBM_HEADER_SIZE + (size_t)hdr->meta_len
                    + (size_t)hdr->frame_count * 8u + (size_t)ORBM_CRC_SIZE;
    if (file_size < min_size) {
        return ORB_MEDIA_ERR_FORMAT;
    }
    return ORB_MEDIA_OK;
}

static orb_media_err_t verify_file_crc_stream(orb_fs_file_t *f, size_t file_size)
{
    if (file_size < ORBM_HEADER_SIZE + ORBM_CRC_SIZE) {
        return ORB_MEDIA_ERR_FORMAT;
    }
    if (!orb_platform_fs_seek(f, 0, ORB_FS_SEEK_SET)) {
        return ORB_MEDIA_ERR_IO;
    }

    const size_t chunk_sz = 4096u;
    uint8_t *chunk = (uint8_t *)malloc(chunk_sz);
    if (!chunk) {
        return ORB_MEDIA_ERR_NOMEM;
    }
    uint32_t crc = orb_media_crc32_init();
    size_t remain = file_size - ORBM_CRC_SIZE;
    while (remain > 0) {
        size_t want = remain > chunk_sz ? chunk_sz : remain;
        size_t got = orb_platform_fs_read(f, chunk, want);
        if (got != want) {
            free(chunk);
            return ORB_MEDIA_ERR_IO;
        }
        crc = orb_media_crc32_update(crc, chunk, got);
        remain -= got;
    }
    free(chunk);
    uint8_t tail[4];
    if (orb_platform_fs_read(f, tail, 4) != 4) {
        return ORB_MEDIA_ERR_IO;
    }
    uint32_t expected = rd_u32_le(tail);
    uint32_t actual = orb_media_crc32_final(crc);
    return (actual == expected) ? ORB_MEDIA_OK : ORB_MEDIA_ERR_CRC;
}

orb_media_err_t orb_media_verify_file(const char *path)
{
    if (!path) return ORB_MEDIA_ERR_IO;
    size_t file_size = 0;
    if (!orb_platform_fs_size(path, &file_size)) {
        return ORB_MEDIA_ERR_IO;
    }
    if (file_size < ORBM_HEADER_SIZE + 8u + ORBM_CRC_SIZE) {
        return ORB_MEDIA_ERR_FORMAT;
    }

    orb_fs_file_t *f = orb_platform_fs_open(path, "rb");
    if (!f) return ORB_MEDIA_ERR_IO;

    uint8_t hdr_raw[ORBM_HEADER_SIZE];
    if (orb_platform_fs_read(f, hdr_raw, ORBM_HEADER_SIZE) != ORBM_HEADER_SIZE) {
        orb_platform_fs_close(f);
        return ORB_MEDIA_ERR_IO;
    }
    orb_media_header_t hdr;
    orb_media_err_t err = parse_header_bytes(hdr_raw, file_size, &hdr);
    if (err != ORB_MEDIA_OK) {
        orb_platform_fs_close(f);
        return err;
    }

    /* Validate frame index table bounds */
    size_t idx_off = (size_t)ORBM_HEADER_SIZE + (size_t)hdr.meta_len;
    size_t data_min = idx_off + (size_t)hdr.frame_count * 8u;
    size_t data_max = file_size - ORBM_CRC_SIZE;
    if (!orb_platform_fs_seek(f, (int64_t)idx_off, ORB_FS_SEEK_SET)) {
        orb_platform_fs_close(f);
        return ORB_MEDIA_ERR_IO;
    }
    for (uint16_t i = 0; i < hdr.frame_count; i++) {
        uint8_t entry[8];
        if (orb_platform_fs_read(f, entry, 8) != 8) {
            orb_platform_fs_close(f);
            return ORB_MEDIA_ERR_IO;
        }
        uint32_t off = rd_u32_le(entry);
        uint32_t sz  = rd_u32_le(entry + 4);
        if (sz == 0 || sz > ORBM_MAX_FRAME_BYTES ||
            (size_t)off < data_min || (size_t)off > data_max ||
            (size_t)sz > (data_max - (size_t)off)) {
            orb_platform_fs_close(f);
            return ORB_MEDIA_ERR_FORMAT;
        }
    }

    /* Verify IEEE CRC32 over all bytes except trailing 4 */
    err = verify_file_crc_stream(f, file_size);
    orb_platform_fs_close(f);
    return err;
}

/* ============================================================================
 * Reader API
 * ============================================================================ */

orb_media_err_t orb_media_open(orb_media_reader_t *reader, const char *path, bool verify_crc)
{
    if (!reader || !path) return ORB_MEDIA_ERR_IO;
    memset(reader, 0, sizeof(*reader));

    size_t file_size = 0;
    if (!orb_platform_fs_size(path, &file_size)) {
        return ORB_MEDIA_ERR_IO;
    }

    orb_fs_file_t *f = orb_platform_fs_open(path, "rb");
    if (!f) return ORB_MEDIA_ERR_IO;

    uint8_t hdr_raw[ORBM_HEADER_SIZE];
    if (orb_platform_fs_read(f, hdr_raw, ORBM_HEADER_SIZE) != ORBM_HEADER_SIZE) {
        orb_platform_fs_close(f);
        return ORB_MEDIA_ERR_IO;
    }

    orb_media_err_t err = parse_header_bytes(hdr_raw, file_size, &reader->header);
    if (err != ORB_MEDIA_OK) {
        orb_platform_fs_close(f);
        return err;
    }

    if (verify_crc) {
        err = verify_file_crc_stream(f, file_size);
        if (err != ORB_MEDIA_OK) {
            orb_platform_fs_close(f);
            return err;
        }
        if (!orb_platform_fs_seek(f, ORBM_HEADER_SIZE, ORB_FS_SEEK_SET)) {
            orb_platform_fs_close(f);
            return ORB_MEDIA_ERR_IO;
        }
    }

    /* Read and parse metadata JSON */
    orb_media_meta_defaults(&reader->meta);
    if (reader->header.meta_len > 0) {
        char *meta_buf = (char *)malloc(reader->header.meta_len + 1u);
        if (!meta_buf) {
            orb_platform_fs_close(f);
            return ORB_MEDIA_ERR_NOMEM;
        }
        if (orb_platform_fs_read(f, meta_buf, reader->header.meta_len) != reader->header.meta_len) {
            free(meta_buf);
            orb_platform_fs_close(f);
            return ORB_MEDIA_ERR_IO;
        }
        meta_buf[reader->header.meta_len] = '\0';
        err = orb_media_parse_meta_json(meta_buf, reader->header.meta_len, &reader->meta);
        free(meta_buf);
        if (err != ORB_MEDIA_OK) {
            orb_platform_fs_close(f);
            return err;
        }
    }

    /* Read & validate frame index */
    reader->index = (orb_media_frame_entry_t *)malloc(
        (size_t)reader->header.frame_count * sizeof(orb_media_frame_entry_t));
    if (!reader->index) {
        orb_platform_fs_close(f);
        return ORB_MEDIA_ERR_NOMEM;
    }

    size_t data_min = (size_t)ORBM_HEADER_SIZE + (size_t)reader->header.meta_len
                    + (size_t)reader->header.frame_count * 8u;
    size_t data_max = file_size - ORBM_CRC_SIZE;

    for (uint16_t i = 0; i < reader->header.frame_count; i++) {
        uint8_t entry[8];
        if (orb_platform_fs_read(f, entry, 8) != 8) {
            orb_media_close(reader);
            orb_platform_fs_close(f);
            return ORB_MEDIA_ERR_IO;
        }
        uint32_t off = rd_u32_le(entry);
        uint32_t sz  = rd_u32_le(entry + 4);
        if (sz == 0 || sz > ORBM_MAX_FRAME_BYTES ||
            (size_t)off < data_min || (size_t)off > data_max ||
            (size_t)sz > (data_max - (size_t)off)) {
            orb_media_close(reader);
            orb_platform_fs_close(f);
            return ORB_MEDIA_ERR_FORMAT;
        }
        reader->index[i].offset = off;
        reader->index[i].size   = sz;
    }

    orb_platform_fs_close(f);
    snprintf(reader->path, sizeof(reader->path), "%s", path);
    reader->file_size = file_size;
    reader->open = true;
    return ORB_MEDIA_OK;
}

orb_media_err_t orb_media_read_frame(const orb_media_reader_t *reader,
                                     uint16_t frame_idx,
                                     uint8_t *dst,
                                     size_t dst_cap,
                                     size_t *out_size)
{
    if (!reader || !reader->open || !reader->index || !dst) {
        return ORB_MEDIA_ERR_IO;
    }
    if (frame_idx >= reader->header.frame_count) {
        return ORB_MEDIA_ERR_RANGE;
    }
    const orb_media_frame_entry_t *e = &reader->index[frame_idx];
    if (e->size > dst_cap) {
        return ORB_MEDIA_ERR_RANGE;
    }

    orb_fs_file_t *f = orb_platform_fs_open(reader->path, "rb");
    if (!f) return ORB_MEDIA_ERR_IO;

    if (!orb_platform_fs_seek(f, (int64_t)e->offset, ORB_FS_SEEK_SET)) {
        orb_platform_fs_close(f);
        return ORB_MEDIA_ERR_IO;
    }
    size_t got = orb_platform_fs_read(f, dst, e->size);
    orb_platform_fs_close(f);
    if (got != e->size) {
        return ORB_MEDIA_ERR_IO;
    }
    if (out_size) *out_size = got;
    return ORB_MEDIA_OK;
}

void orb_media_close(orb_media_reader_t *reader)
{
    if (!reader) return;
    if (reader->index) {
        free(reader->index);
        reader->index = NULL;
    }
    reader->open = false;
}

/* ============================================================================
 * Writer & Metadata Rewrite
 * ============================================================================ */

static bool write_and_crc(orb_fs_file_t *f, uint32_t *crc, const void *buf, size_t len)
{
    if (len == 0) return true;
    if (orb_platform_fs_write(f, buf, len) != len) return false;
    *crc = orb_media_crc32_update(*crc, buf, len);
    return true;
}

orb_media_err_t orb_media_write_frames(const char *path,
                                       uint16_t fps_x100,
                                       const orb_media_meta_t *meta,
                                       const orb_media_frame_slice_t *frames,
                                       uint16_t frame_count)
{
    if (!path || !frames || frame_count < 1 || frame_count > ORBM_MAX_FRAMES) {
        return ORB_MEDIA_ERR_FORMAT;
    }
    if (frame_count > 1 && (fps_x100 < 100 || fps_x100 > 3000)) {
        return ORB_MEDIA_ERR_FORMAT;
    }
    for (uint16_t i = 0; i < frame_count; i++) {
        if (!frames[i].data || frames[i].size == 0 || frames[i].size > ORBM_MAX_FRAME_BYTES) {
            return ORB_MEDIA_ERR_FORMAT;
        }
    }
    if (!media_writer_try_enter()) {
        return ORB_MEDIA_ERR_IO;
    }

    orb_media_meta_t *def_meta = NULL;
    if (!meta) {
        def_meta = (orb_media_meta_t *)malloc(sizeof(*def_meta));
        if (!def_meta) {
            media_writer_leave();
            return ORB_MEDIA_ERR_NOMEM;
        }
        orb_media_meta_defaults(def_meta);
        meta = def_meta;
    }

    size_t meta_len = orb_media_format_meta_json(meta, NULL, 0);
    if (meta_len == 0 || meta_len > ORBM_MAX_META_BYTES) {
        free(def_meta);
        media_writer_leave();
        return ORB_MEDIA_ERR_META;
    }
    char *meta_buf = (char *)malloc(meta_len + 1u);
    if (!meta_buf) {
        free(def_meta);
        media_writer_leave();
        return ORB_MEDIA_ERR_NOMEM;
    }
    orb_media_format_meta_json(meta, meta_buf, meta_len + 1u);
    free(def_meta);

    orb_fs_file_t *f = orb_platform_fs_open(path, "wb");
    if (!f) {
        free(meta_buf);
        media_writer_leave();
        return ORB_MEDIA_ERR_IO;
    }

    uint32_t crc = orb_media_crc32_init();
    uint8_t hdr_raw[ORBM_HEADER_SIZE];
    hdr_raw[0] = ORBM_MAGIC_0;
    hdr_raw[1] = ORBM_MAGIC_1;
    hdr_raw[2] = ORBM_MAGIC_2;
    hdr_raw[3] = ORBM_MAGIC_3;
    wr_u16_le(hdr_raw + 4, ORBM_VERSION);
    wr_u16_le(hdr_raw + 6, frame_count);
    wr_u16_le(hdr_raw + 8, ORBM_CANVAS_W);
    wr_u16_le(hdr_raw + 10, ORBM_CANVAS_H);
    wr_u16_le(hdr_raw + 12, (frame_count == 1) ? 0u : fps_x100);
    wr_u16_le(hdr_raw + 14, 0u);
    wr_u32_le(hdr_raw + 16, (uint32_t)meta_len);

    bool ok = write_and_crc(f, &crc, hdr_raw, ORBM_HEADER_SIZE)
           && write_and_crc(f, &crc, meta_buf, meta_len);
    free(meta_buf);

    uint32_t cur_off = (uint32_t)(ORBM_HEADER_SIZE + meta_len + (size_t)frame_count * 8u);
    for (uint16_t i = 0; ok && i < frame_count; i++) {
        uint8_t entry[8];
        wr_u32_le(entry, cur_off);
        wr_u32_le(entry + 4, (uint32_t)frames[i].size);
        ok = write_and_crc(f, &crc, entry, 8);
        cur_off += (uint32_t)frames[i].size;
    }

    for (uint16_t i = 0; ok && i < frame_count; i++) {
        ok = write_and_crc(f, &crc, frames[i].data, frames[i].size);
    }

    if (ok) {
        uint8_t crc_raw[4];
        wr_u32_le(crc_raw, orb_media_crc32_final(crc));
        ok = (orb_platform_fs_write(f, crc_raw, 4) == 4);
    }

    if (!orb_platform_fs_close(f) || !ok) {
        orb_platform_fs_remove(path);
        media_writer_leave();
        return ORB_MEDIA_ERR_IO;
    }
    media_writer_leave();
    return ORB_MEDIA_OK;
}

orb_media_err_t orb_media_write_single(const char *path,
                                       const orb_media_meta_t *meta,
                                       const uint8_t *jpeg_data,
                                       size_t jpeg_size)
{
    orb_media_frame_slice_t sl = { .data = jpeg_data, .size = jpeg_size };
    return orb_media_write_frames(path, 0, meta, &sl, 1);
}

orb_media_err_t orb_media_rewrite_meta(const char *src_path,
                                       const char *dst_path,
                                       const orb_media_meta_t *new_meta)
{
    if (!src_path || !dst_path || !new_meta) return ORB_MEDIA_ERR_IO;
    if (!media_writer_try_enter()) return ORB_MEDIA_ERR_IO;

    orb_media_reader_t *r = (orb_media_reader_t *)calloc(1, sizeof(*r));
    if (!r) {
        media_writer_leave();
        return ORB_MEDIA_ERR_NOMEM;
    }

    orb_media_err_t err = orb_media_open(r, src_path, false);
    if (err != ORB_MEDIA_OK) {
        free(r);
        media_writer_leave();
        return err;
    }

    size_t meta_len = orb_media_format_meta_json(new_meta, NULL, 0);
    if (meta_len == 0 || meta_len > ORBM_MAX_META_BYTES) {
        orb_media_close(r);
        free(r);
        media_writer_leave();
        return ORB_MEDIA_ERR_META;
    }
    char *meta_buf = (char *)malloc(meta_len + 1u);
    if (!meta_buf) {
        orb_media_close(r);
        free(r);
        media_writer_leave();
        return ORB_MEDIA_ERR_NOMEM;
    }
    orb_media_format_meta_json(new_meta, meta_buf, meta_len + 1u);

    const size_t copy_cap = 4096u;
    uint8_t *copy_buf = (uint8_t *)malloc(copy_cap);
    if (!copy_buf) {
        free(meta_buf);
        orb_media_close(r);
        free(r);
        media_writer_leave();
        return ORB_MEDIA_ERR_NOMEM;
    }

    orb_fs_file_t *fin  = orb_platform_fs_open(src_path, "rb");
    orb_fs_file_t *fout = orb_platform_fs_open(dst_path, "wb");
    if (!fin || !fout) {
        if (fin) orb_platform_fs_close(fin);
        if (fout) orb_platform_fs_close(fout);
        free(copy_buf);
        free(meta_buf);
        orb_media_close(r);
        free(r);
        media_writer_leave();
        return ORB_MEDIA_ERR_IO;
    }

    uint32_t crc = orb_media_crc32_init();
    uint8_t hdr_raw[ORBM_HEADER_SIZE];
    hdr_raw[0] = ORBM_MAGIC_0;
    hdr_raw[1] = ORBM_MAGIC_1;
    hdr_raw[2] = ORBM_MAGIC_2;
    hdr_raw[3] = ORBM_MAGIC_3;
    wr_u16_le(hdr_raw + 4, r->header.version);
    wr_u16_le(hdr_raw + 6, r->header.frame_count);
    wr_u16_le(hdr_raw + 8, r->header.width);
    wr_u16_le(hdr_raw + 10, r->header.height);
    wr_u16_le(hdr_raw + 12, r->header.fps_x100);
    wr_u16_le(hdr_raw + 14, 0u);
    wr_u32_le(hdr_raw + 16, (uint32_t)meta_len);

    bool ok = write_and_crc(fout, &crc, hdr_raw, ORBM_HEADER_SIZE)
           && write_and_crc(fout, &crc, meta_buf, meta_len);
    free(meta_buf);

    uint32_t cur_off = (uint32_t)(ORBM_HEADER_SIZE + meta_len + (size_t)r->header.frame_count * 8u);
    for (uint16_t i = 0; ok && i < r->header.frame_count; i++) {
        uint8_t entry[8];
        wr_u32_le(entry, cur_off);
        wr_u32_le(entry + 4, r->index[i].size);
        ok = write_and_crc(fout, &crc, entry, 8);
        cur_off += r->index[i].size;
    }

    /* Stream-copy each frame's raw JPEG payload verbatim */
    for (uint16_t i = 0; ok && i < r->header.frame_count; i++) {
        if (!orb_platform_fs_seek(fin, (int64_t)r->index[i].offset, ORB_FS_SEEK_SET)) {
            ok = false;
            break;
        }
        size_t rem = r->index[i].size;
        while (ok && rem > 0) {
            size_t want = rem > copy_cap ? copy_cap : rem;
            if (orb_platform_fs_read(fin, copy_buf, want) != want) {
                ok = false;
                break;
            }
            ok = write_and_crc(fout, &crc, copy_buf, want);
            rem -= want;
        }
    }

    if (ok) {
        uint8_t crc_raw[4];
        wr_u32_le(crc_raw, orb_media_crc32_final(crc));
        ok = (orb_platform_fs_write(fout, crc_raw, 4) == 4);
    }

    free(copy_buf);
    orb_platform_fs_close(fin);
    bool closed = orb_platform_fs_close(fout);
    orb_media_close(r);
    free(r);

    if (!ok || !closed) {
        orb_platform_fs_remove(dst_path);
        media_writer_leave();
        return ORB_MEDIA_ERR_IO;
    }
    media_writer_leave();
    return ORB_MEDIA_OK;
}

static bool orbm_validator_cb(const char *path, void *ctx)
{
    (void)ctx;
    return orb_media_verify_file(path) == ORB_MEDIA_OK;
}

orb_media_err_t orb_media_save_current_single(const orb_media_meta_t *meta,
                                              const uint8_t *jpeg_data,
                                              size_t jpeg_size)
{
    if (!media_writer_try_enter()) {
        return ORB_MEDIA_ERR_IO;
    }
    orb_media_err_t err = orb_media_write_single(ORB_MEDIA_INCOMING_PATH, meta, jpeg_data, jpeg_size);
    if (err != ORB_MEDIA_OK) {
        media_writer_leave();
        return err;
    }
    if (orb_media_write_barrier_active() ||
        !orb_platform_fs_atomic_replace(ORB_MEDIA_INCOMING_PATH,
                                        ORB_MEDIA_CURRENT_PATH,
                                        orbm_validator_cb,
                                        NULL)) {
        orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
        media_writer_leave();
        return ORB_MEDIA_ERR_IO;
    }
    media_writer_leave();
    return ORB_MEDIA_OK;
}

orb_media_err_t orb_media_update_current_meta(const orb_media_meta_t *new_meta)
{
    if (!media_writer_try_enter()) {
        return ORB_MEDIA_ERR_IO;
    }
    orb_media_err_t err = orb_media_rewrite_meta(ORB_MEDIA_CURRENT_PATH,
                                                 ORB_MEDIA_INCOMING_PATH,
                                                 new_meta);
    if (err != ORB_MEDIA_OK) {
        media_writer_leave();
        return err;
    }
    if (orb_media_write_barrier_active() ||
        !orb_platform_fs_atomic_replace(ORB_MEDIA_INCOMING_PATH,
                                        ORB_MEDIA_CURRENT_PATH,
                                        orbm_validator_cb,
                                        NULL)) {
        orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
        media_writer_leave();
        return ORB_MEDIA_ERR_IO;
    }
    media_writer_leave();
    return ORB_MEDIA_OK;
}

bool orb_media_wipe_all(void)
{
    if (!orb_platform_fs_init()) {
        return false;
    }

    bool ok = true;
    ok &= orb_platform_fs_remove(ORB_MEDIA_CURRENT_PATH);
    ok &= orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
    ok &= orb_platform_fs_remove("/media/current.bak");

    char *dir_path = (char *)malloc(512);
    char *vpath    = (char *)malloc(300);
    if (!dir_path || !vpath) {
        free(dir_path);
        free(vpath);
        return false;
    }
#ifdef ESP_PLATFORM
    snprintf(dir_path, 512, "%s", ORB_MEDIA_MOUNT_POINT);
#else
    if (!orb_platform_fs_sim_resolve_path(ORB_MEDIA_MOUNT_POINT, dir_path, 512)) {
        free(dir_path);
        free(vpath);
        return false;
    }
#endif

    DIR *dp = opendir(dir_path);
    free(dir_path);
    if (!dp) {
        free(vpath);
        return false;
    }

    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        const char *name = ent->d_name;
        size_t nlen = strlen(name);
        bool is_orbm = (nlen > 5 && strcmp(name + nlen - 5, ".orbm") == 0);
        bool is_bak  = (nlen > 9 && strcmp(name + nlen - 9, ".orbm.bak") == 0);
        if (is_orbm || is_bak) {
            snprintf(vpath, 300, "%s/%s", ORB_MEDIA_MOUNT_POINT, name);
            if (!orb_platform_fs_remove(vpath)) {
                ok = false;
            }
        }
    }
    closedir(dp);
    free(vpath);

    if (orb_platform_fs_exists(ORB_MEDIA_CURRENT_PATH) ||
        orb_platform_fs_exists(ORB_MEDIA_INCOMING_PATH)) {
        ok = false;
    }
    return ok;
}
