#include "orb_test.h"
#include "orb_net_http_host_test.h"
#include "orb_platform.h"
#include "orb_platform_audio.h"
#include "orb_platform_net.h"
#include "apps/orb_live_async.h"
#include "apps/frame/orb_frame.h"
#include "apps/frame/orb_frame_jpeg.h"
#include "apps/frame/orb_frame_live.h"
#include "svc_asr_file.h"
#include "svc_imagegen.h"

#include "lvgl.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ============================================================================
 * Mock Tracking Allocator & Firmware HTTP Host-Test State
 * ============================================================================ */

mock_http_ctrl_t g_mock_http;

static size_t   s_alloc_outstanding = 0;
static uint64_t s_now_ms            = 1000;
static uint64_t s_sleep_total_ms    = 0;

void *orb_net_malloc(size_t size)
{
    if (size > g_mock_http.max_alloc_bytes) {
        g_mock_http.max_alloc_bytes = size;
    }
    void *p = malloc(size ? size : 1U);
    if (p) s_alloc_outstanding++;
    return p;
}

void *orb_net_calloc(size_t nmemb, size_t size)
{
    size_t total = nmemb * size;
    if (total > g_mock_http.max_alloc_bytes) {
        g_mock_http.max_alloc_bytes = total;
    }
    void *p = calloc(nmemb ? nmemb : 1U, size ? size : 1U);
    if (p) s_alloc_outstanding++;
    return p;
}

void *orb_net_realloc(void *ptr, size_t size)
{
    g_mock_http.realloc_calls++;
    if (size > g_mock_http.max_alloc_bytes) {
        g_mock_http.max_alloc_bytes = size;
    }
    void *p = realloc(ptr, size ? size : 1U);
    if (!ptr && p) s_alloc_outstanding++;
    return p;
}

void orb_net_free(void *ptr)
{
    if (!ptr) return;
    if (s_alloc_outstanding > 0) s_alloc_outstanding--;
    free(ptr);
}

uint64_t orb_net_now_ms(void) { return s_now_ms; }

void orb_net_sleep_ms(uint32_t ms)
{
    s_now_ms += ms;
    s_sleep_total_ms += ms;
}

/* ============================================================================
 * Mock Service-Layer HTTP / PNG->JPEG / Key / Audio / UI Stubs
 * ============================================================================ */

static bool s_has_api_key = true;

bool orb_net_get_api_key(char *buf, size_t buf_size)
{
    if (!s_has_api_key || !buf || buf_size == 0) return false;
    snprintf(buf, buf_size, "offline-frame-test-key");
    return true;
}

typedef struct {
    int            rc;
    int            status_code;
    const uint8_t *body;
    size_t         body_len;
} mock_svc_resp_t;

static mock_svc_resp_t s_post_json_resp;
static mock_svc_resp_t s_post_mp_resp;
static mock_svc_resp_t s_get_resps[4];
static int             s_get_resp_count   = 0;
static int             s_get_calls        = 0;
static int             s_post_json_calls  = 0;
static int             s_post_mp_calls    = 0;
static int             s_transcode_calls  = 0;
static int             s_transcode_rc     = ORB_NET_OK;
static const uint8_t  *s_transcode_jpeg   = NULL;
static size_t          s_transcode_len    = 0;

static char            s_last_pushed_err[128];
static int             s_pushed_err_count = 0;

/* Minimal 16x16 solid warm-orange baseline JPEG (4:2:0, valid JFIF for tjpgd) */
static const uint8_t k_valid_jpeg_16[] = {
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01,
    0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43,
    0x00, 0x08, 0x06, 0x06, 0x07, 0x06, 0x05, 0x08, 0x07, 0x07, 0x07, 0x09,
    0x09, 0x08, 0x0A, 0x0C, 0x14, 0x0D, 0x0C, 0x0B, 0x0B, 0x0C, 0x19, 0x12,
    0x13, 0x0F, 0x14, 0x1D, 0x1A, 0x1F, 0x1E, 0x1D, 0x1A, 0x1C, 0x1C, 0x20,
    0x24, 0x2E, 0x27, 0x20, 0x22, 0x2C, 0x23, 0x1C, 0x1C, 0x28, 0x37, 0x29,
    0x2C, 0x30, 0x31, 0x34, 0x34, 0x34, 0x1F, 0x27, 0x39, 0x3D, 0x38, 0x32,
    0x3C, 0x2E, 0x33, 0x34, 0x32, 0xFF, 0xDB, 0x00, 0x43, 0x01, 0x09, 0x09,
    0x09, 0x0C, 0x0B, 0x0C, 0x18, 0x0D, 0x0D, 0x18, 0x32, 0x21, 0x1C, 0x21,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0xFF, 0xC0, 0x00, 0x11, 0x08, 0x00, 0x08, 0x00, 0x08, 0x03,
    0x01, 0x11, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xFF, 0xC4, 0x00,
    0x1F, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
    0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x10, 0x00,
    0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00,
    0x00, 0x01, 0x7D, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
    0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
    0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24,
    0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25,
    0x26, 0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56,
    0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A,
    0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85, 0x86,
    0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3,
    0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6,
    0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9,
    0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1,
    0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFF, 0xC4, 0x00,
    0x1F, 0x01, 0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
    0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x11, 0x00,
    0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00,
    0x01, 0x02, 0x77, 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31,
    0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08,
    0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0, 0x15,
    0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18,
    0x19, 0x1A, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39,
    0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55,
    0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84,
    0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA,
    0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4,
    0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7,
    0xD8, 0xD9, 0xDA, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA,
    0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFF, 0xDA, 0x00,
    0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00, 0xF5,
    0x4A, 0x28, 0xA2, 0x80, 0x3F, 0xFF, 0xD9,
};

static const uint8_t k_fake_png_bytes[] = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
    0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
};

static void reset_mocks(void)
{
    memset(&g_mock_http, 0, sizeof(g_mock_http));
    memset(&s_post_json_resp, 0, sizeof(s_post_json_resp));
    memset(&s_post_mp_resp, 0, sizeof(s_post_mp_resp));
    memset(s_get_resps, 0, sizeof(s_get_resps));
    s_get_resp_count = 0;
    s_get_calls = 0;
    s_post_json_calls = 0;
    s_post_mp_calls = 0;
    s_transcode_calls = 0;
    s_transcode_rc = ORB_NET_OK;
    s_transcode_jpeg = k_valid_jpeg_16;
    s_transcode_len = sizeof(k_valid_jpeg_16);
    s_has_api_key = true;
    s_sleep_total_ms = 0;
    s_last_pushed_err[0] = '\0';
    s_pushed_err_count = 0;
}

static int fill_mock_resp(const mock_svc_resp_t *src, orb_http_response_t *out)
{
    memset(out, 0, sizeof(*out));
    out->status_code = src->status_code;
    out->err = src->rc;
    if (src->body && src->body_len > 0) {
        out->body = (uint8_t *)orb_net_malloc(src->body_len + 1U);
        if (!out->body) {
            out->err = ORB_NET_ERR_NOMEM;
            return ORB_NET_ERR_NOMEM;
        }
        memcpy(out->body, src->body, src->body_len);
        out->body[src->body_len] = '\0';
        out->body_len = src->body_len;
    }
    return src->rc;
}

void orb_http_response_free(orb_http_response_t *resp)
{
    if (!resp) return;
    orb_net_free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
}

int orb_http_post_json(const char *url, const orb_http_header_t *headers, size_t header_count,
                       const char *json_body, size_t json_len, uint32_t connect_timeout_ms,
                       uint32_t read_timeout_ms, orb_http_response_t *out_resp)
{
    (void)url; (void)headers; (void)header_count; (void)json_body; (void)json_len;
    (void)connect_timeout_ms; (void)read_timeout_ms;
    s_post_json_calls++;
    s_now_ms += 120;
    return fill_mock_resp(&s_post_json_resp, out_resp);
}

int orb_http_post_multipart(const char *url, const orb_http_header_t *headers, size_t header_count,
                            const orb_http_multipart_part_t *parts, size_t part_count,
                            uint32_t connect_timeout_ms, uint32_t read_timeout_ms,
                            orb_http_response_t *out_resp)
{
    (void)url; (void)headers; (void)header_count; (void)parts; (void)part_count;
    (void)connect_timeout_ms; (void)read_timeout_ms;
    s_post_mp_calls++;
    s_now_ms += 80;
    return fill_mock_resp(&s_post_mp_resp, out_resp);
}

int orb_http_get_to_mem(const char *url, const orb_http_header_t *headers, size_t header_count,
                        uint32_t connect_timeout_ms, uint32_t read_timeout_ms,
                        size_t max_bytes, orb_http_response_t *out_resp)
{
    (void)url; (void)headers; (void)header_count;
    (void)connect_timeout_ms; (void)read_timeout_ms; (void)max_bytes;
    int idx = s_get_calls;
    s_get_calls++;
    s_now_ms += 50;
    if (idx >= s_get_resp_count) idx = s_get_resp_count - 1;
    if (idx < 0) {
        memset(out_resp, 0, sizeof(*out_resp));
        out_resp->err = ORB_NET_ERR_IO;
        return ORB_NET_ERR_IO;
    }
    return fill_mock_resp(&s_get_resps[idx], out_resp);
}

int orb_net_png_to_jpeg(const uint8_t *png_data, size_t png_len,
                        uint32_t target_w, uint32_t target_h,
                        uint8_t quality, size_t max_jpeg_bytes,
                        uint8_t **out_jpeg, size_t *out_jpeg_len)
{
    (void)png_data; (void)png_len; (void)target_w; (void)target_h;
    (void)quality; (void)max_jpeg_bytes;
    s_transcode_calls++;
    s_now_ms += 40;
    if (s_transcode_rc != ORB_NET_OK) return s_transcode_rc;
    uint8_t *buf = (uint8_t *)orb_net_malloc(s_transcode_len);
    if (!buf) return ORB_NET_ERR_NOMEM;
    memcpy(buf, s_transcode_jpeg, s_transcode_len);
    *out_jpeg = buf;
    *out_jpeg_len = s_transcode_len;
    return ORB_NET_OK;
}

bool orb_net_sntp_sync(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return true;
}

/* Minimal UI / Audio / Platform stubs required to link orb_frame_live.c */
uint32_t orb_platform_uptime_ms(void) { return (uint32_t)s_now_ms; }
bool orb_platform_wall_time(orb_wall_time_t *out) { if (out) memset(out, 0, sizeof(*out)); return false; }
float orb_live_rms_to_level(float rms) { return rms; }
bool orb_live_async_call(lv_async_cb_t fn, void *arg) { if (fn) fn(arg); return true; }
bool orb_audio_mic_start(const orb_audio_mic_cfg_t *c, orb_audio_mic_cb_t cb, void *u) { (void)c; (void)cb; (void)u; return true; }
void orb_audio_mic_stop(void) {}
bool orb_audio_mic_is_running(void) { return false; }
float orb_audio_mic_get_rms(void) { return 0.0f; }
void orb_frame_push_mic_level(float l) { (void)l; }
void orb_frame_push_asr_text(const char *t) { (void)t; }
void orb_frame_push_gen_progress(uint8_t p, const char *s) { (void)p; (void)s; }
void orb_frame_push_gen_result(const uint8_t *d, size_t n) { (void)d; (void)n; }
void orb_frame_push_error(const char *err)
{
    s_pushed_err_count++;
    snprintf(s_last_pushed_err, sizeof(s_last_pushed_err), "%s", err ? err : "");
}

/* ============================================================================
 * Part 1: Direct Firmware orb_net_http.c Host Tests
 * ============================================================================ */

static void test_http_fixed_len_787976_zero_realloc(void)
{
    reset_mocks();
    const size_t png_sz = 787976U;
    uint8_t *payload = (uint8_t *)malloc(png_sz);
    ORB_TEST_CHECK(payload != NULL);
    for (size_t i = 0; i < png_sz; i++) {
        payload[i] = (uint8_t)((i * 37U + 13U) & 0xFFU);
    }

    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].content_length = (int64_t)png_sz;
    g_mock_http.hops[0].body = payload;
    g_mock_http.hops[0].body_len = png_sz;
    g_mock_http.hops[0].max_chunk_per_read = 1440U; /* Real TLS record fragment size */

    size_t before = s_alloc_outstanding;
    orb_http_response_t resp;
    int rc = fw_orb_http_get_to_mem("https://img.mosi.cn/test.png", NULL, 0,
                                    15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT(resp.status_code, 200);
    ORB_TEST_EQ_INT((int)resp.body_len, (int)png_sz);
    ORB_TEST_CHECK(resp.body != NULL);
    ORB_TEST_EQ_INT(memcmp(resp.body, payload, png_sz), 0);

    /* Regression guard: fixed Content-Length must allocate exact size with 0 reallocs! */
    ORB_TEST_EQ_INT((int)g_mock_http.realloc_calls, 0);
    ORB_TEST_EQ_INT((int)g_mock_http.max_alloc_bytes, (int)(png_sz + 1U));
    ORB_TEST_CHECK(g_mock_http.last_buffer_size_tx >= 2048);

    fw_orb_http_response_free(&resp);
    free(payload);

    /* Also verify ESP-IDF small-response case: fetch_headers() already cached the entire
     * 324-byte JSON body so is_complete_data_received() is true BEFORE the first read()! */
    reset_mocks();
    const char *json_body = "{\"created\":1,\"data\":[{\"url\":\"https://img.mosi.cn/ok.png\"}]}";
    size_t jlen = strlen(json_body);
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].content_length = (int64_t)jlen;
    g_mock_http.hops[0].buffered_with_headers = true;
    g_mock_http.hops[0].body = (const uint8_t *)json_body;
    g_mock_http.hops[0].body_len = jlen;

    rc = fw_orb_http_post_json("https://api.mosi.cn/v1/images/generations", NULL, 0,
                               "{}", 2, 15000, 60000, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT(resp.status_code, 200);
    ORB_TEST_EQ_INT((int)resp.body_len, (int)jlen);
    ORB_TEST_EQ_STR((const char *)resp.body, json_body);
    ORB_TEST_EQ_INT((int)g_mock_http.realloc_calls, 0);
    fw_orb_http_response_free(&resp);

    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);
}

static void test_http_chunked_linear_growth_and_max_bytes_guard(void)
{
    reset_mocks();
    const size_t body_sz = 200000U;
    uint8_t *payload = (uint8_t *)malloc(body_sz);
    ORB_TEST_CHECK(payload != NULL);
    for (size_t i = 0; i < body_sz; i++) payload[i] = (uint8_t)(i & 0xFFU);

    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].is_chunked = true;
    g_mock_http.hops[0].content_length = 0;
    g_mock_http.hops[0].body = payload;
    g_mock_http.hops[0].body_len = body_sz;
    g_mock_http.hops[0].max_chunk_per_read = 2000U;

    size_t before = s_alloc_outstanding;
    orb_http_response_t resp;
    int rc = fw_orb_http_get_to_mem("https://img.mosi.cn/chunked.png", NULL, 0,
                                    15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT((int)resp.body_len, (int)body_sz);
    ORB_TEST_EQ_INT(memcmp(resp.body, payload, body_sz), 0);
    /* Linear 64 KiB growth cap prevents exponential doubling spikes */
    ORB_TEST_CHECK(g_mock_http.max_alloc_bytes <= body_sz + 65536U + 1U);
    fw_orb_http_response_free(&resp);
    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);

    /* Chunked exact boundary: body_len == max_bytes (1024 B) MUST SUCCEED */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].is_chunked = true;
    g_mock_http.hops[0].content_length = 0;
    g_mock_http.hops[0].body = payload;
    g_mock_http.hops[0].body_len = 1024U;
    g_mock_http.hops[0].max_chunk_per_read = 512U;

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/exact1k.png", NULL, 0,
                                15000, 60000, 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT((int)resp.body_len, 1024);
    ORB_TEST_EQ_INT(memcmp(resp.body, payload, 1024U), 0);
    fw_orb_http_response_free(&resp);

    /* Chunked exact boundary with growth: body_len == max_bytes (200000 B) MUST SUCCEED */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].is_chunked = true;
    g_mock_http.hops[0].content_length = 0;
    g_mock_http.hops[0].body = payload;
    g_mock_http.hops[0].body_len = body_sz;
    g_mock_http.hops[0].max_chunk_per_read = 4096U;

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/exact200k.png", NULL, 0,
                                15000, 60000, body_sz, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT((int)resp.body_len, (int)body_sz);
    fw_orb_http_response_free(&resp);

    /* Chunked overflow: body_len == max_bytes + 1 (1025 B > 1024 B) MUST FAIL with ORB_NET_ERR_NOMEM */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].is_chunked = true;
    g_mock_http.hops[0].content_length = 0;
    g_mock_http.hops[0].body = payload;
    g_mock_http.hops[0].body_len = 1025U;
    g_mock_http.hops[0].max_chunk_per_read = 512U;

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/over1k.png", NULL, 0,
                                15000, 60000, 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_NOMEM);
    ORB_TEST_CHECK(resp.body == NULL);

    /* Upfront Content-Length > max_bytes rejection with 0 allocation */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].content_length = 5000000;
    g_mock_http.hops[0].body = payload;
    g_mock_http.hops[0].body_len = body_sz;

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/huge.png", NULL, 0,
                                15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_NOMEM);
    ORB_TEST_CHECK(resp.body == NULL);
    ORB_TEST_EQ_INT((int)g_mock_http.max_alloc_bytes, 0);

    /* Malicious Content-Length near INT64_MAX / SIZE_MAX with max_bytes == 0 rejected upfront */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].content_length = (int64_t)((uint64_t)SIZE_MAX < (uint64_t)INT64_MAX ? (uint64_t)SIZE_MAX : (uint64_t)INT64_MAX);
    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/wrap.png", NULL, 0,
                                15000, 60000, 0U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_NOMEM);
    ORB_TEST_CHECK(resp.body == NULL);
    ORB_TEST_EQ_INT((int)g_mock_http.max_alloc_bytes, 0);
    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);

    free(payload);
}

static void test_http_premature_eof_timeout_tls_and_fetch_headers_err(void)
{
    const size_t full_sz = 100000U;
    uint8_t *payload = (uint8_t *)malloc(full_sz);
    ORB_TEST_CHECK(payload != NULL);
    memset(payload, 0xAB, full_sz);

    size_t before = s_alloc_outstanding;

    /* 1. Premature EOF (r == 0 before Content-Length complete) must FAIL, never ORB_NET_OK */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].content_length = (int64_t)full_sz;
    g_mock_http.hops[0].body = payload;
    g_mock_http.hops[0].body_len = full_sz;
    g_mock_http.hops[0].truncate_after = 32768U;

    orb_http_response_t resp;
    int rc = fw_orb_http_get_to_mem("https://img.mosi.cn/trunc.png", NULL, 0,
                                    15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_IO);
    ORB_TEST_CHECK(resp.body == NULL);
    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);

    /* 2. Premature EOF with ETIMEDOUT -> classified as ORB_NET_ERR_TIMEOUT */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].content_length = (int64_t)full_sz;
    g_mock_http.hops[0].body = payload;
    g_mock_http.hops[0].body_len = full_sz;
    g_mock_http.hops[0].truncate_after = 16384U;
    g_mock_http.hops[0].read_errno = ETIMEDOUT;

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/slow.png", NULL, 0,
                                15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);
    ORB_TEST_CHECK(resp.body == NULL);

    /* 3. fetch_headers < 0 -> classified error */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].content_length = -1;
    g_mock_http.hops[0].sock_errno = ETIMEDOUT;

    rc = fw_orb_http_post_json("https://api.mosi.cn/v1/images/generations", NULL, 0,
                               "{}", 2, 15000, 60000, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);
    ORB_TEST_CHECK(resp.body == NULL);

    /* 4. TLS handshake error -> classified as ORB_NET_ERR_TLS */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_ERR_HTTP_CONNECT;
    g_mock_http.hops[0].last_tls_err = ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED;

    rc = fw_orb_http_post_json("https://api.mosi.cn/v1/images/generations", NULL, 0,
                               "{}", 2, 15000, 60000, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TLS);

    free(payload);
    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);
}

static bool dummy_stream_cb(const uint8_t *chunk, size_t len, void *ud)
{
    (void)chunk; (void)len; (void)ud;
    return true;
}

static void test_http_esp_idf_eagain_and_write_zero_timeouts(void)
{
    size_t before = s_alloc_outstanding;
    orb_http_response_t resp;
    int st_code = 0;

    /* 1. Real ESP-IDF fetch_headers timeout: returns -ESP_ERR_HTTP_EAGAIN with errno == 0 */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].content_length = -(int64_t)ESP_ERR_HTTP_EAGAIN;
    g_mock_http.hops[0].sock_errno = 0;
    int rc = fw_orb_http_post_json("https://api.mosi.cn/v1/images/generations", NULL, 0,
                                   "{}", 2, 15000, 60000, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);

    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].content_length = -(int64_t)ESP_ERR_HTTP_EAGAIN;
    g_mock_http.hops[0].sock_errno = 0;
    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/hdr_to.png", NULL, 0,
                                15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);

    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].content_length = -(int64_t)ESP_ERR_HTTP_EAGAIN;
    g_mock_http.hops[0].sock_errno = 0;
    rc = fw_orb_http_post_json_stream("https://api.mosi.cn/v1/chat/completions", NULL, 0,
                                      "{}", 2, 15000, 30000, 60000, dummy_stream_cb, NULL, &st_code);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);

    /* 2. Real ESP-IDF esp_http_client_read timeout: returns -ESP_ERR_HTTP_EAGAIN with errno == 0 */
    const uint8_t body[64] = {0x89, 0x50, 0x4E, 0x47};
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].content_length = (int64_t)sizeof(body);
    g_mock_http.hops[0].body = body;
    g_mock_http.hops[0].body_len = sizeof(body);
    g_mock_http.hops[0].read_err_enabled = true;
    g_mock_http.hops[0].read_err_after = 16U;
    g_mock_http.hops[0].read_err_ret = -ESP_ERR_HTTP_EAGAIN;
    g_mock_http.hops[0].read_errno = 0;

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/read_to.png", NULL, 0,
                                15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);
    ORB_TEST_CHECK(resp.body == NULL);

    /* Same for orb_http_post_json_stream read timeout */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].content_length = (int64_t)sizeof(body);
    g_mock_http.hops[0].body = body;
    g_mock_http.hops[0].body_len = sizeof(body);
    g_mock_http.hops[0].read_err_enabled = true;
    g_mock_http.hops[0].read_err_after = 0U;
    g_mock_http.hops[0].read_err_ret = -ESP_ERR_HTTP_EAGAIN;
    g_mock_http.hops[0].read_errno = 0;

    rc = fw_orb_http_post_json_stream("https://api.mosi.cn/v1/chat/completions", NULL, 0,
                                      "{}", 2, 15000, 30000, 60000, dummy_stream_cb, NULL, &st_code);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);

    /* Same for orb_http_get_to_file read timeout */
    char tmp_path[] = "/tmp/orb_getfile_XXXXXX";
    int fd = mkstemp(tmp_path);
    ORB_TEST_CHECK(fd >= 0);
    close(fd);
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 200;
    g_mock_http.hops[0].content_length = (int64_t)sizeof(body);
    g_mock_http.hops[0].body = body;
    g_mock_http.hops[0].body_len = sizeof(body);
    g_mock_http.hops[0].read_err_enabled = true;
    g_mock_http.hops[0].read_err_after = 8U;
    g_mock_http.hops[0].read_err_ret = -ESP_ERR_HTTP_EAGAIN;
    g_mock_http.hops[0].read_errno = 0;

    size_t written = 0;
    rc = fw_orb_http_get_to_file("https://img.mosi.cn/file_to.png", NULL, 0,
                                 15000, 60000, tmp_path, &st_code, &written);
    remove(tmp_path);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);

    /* 3. Real ESP-IDF write timeout: esp_http_client_write returns 0 with errno == 0 */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].write_return_zero = true;
    g_mock_http.hops[0].sock_errno = 0;
    rc = fw_orb_http_post_json("https://api.mosi.cn/v1/images/generations", NULL, 0,
                               "{}", 2, 15000, 60000, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);

    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].write_return_zero = true;
    g_mock_http.hops[0].sock_errno = 0;
    const uint8_t wav_part[16] = {0};
    orb_http_multipart_part_t parts[1] = {
        {.name = "file", .filename = "a.wav", .content_type = "audio/wav", .data = wav_part, .len = sizeof(wav_part)},
    };
    rc = fw_orb_http_post_multipart("https://api.mosi.cn/v1/audio/transcriptions", NULL, 0,
                                    parts, 1, 15000, 60000, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TIMEOUT);

    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);
}

static void test_http_redirect_follow_and_downgrade_reject(void)
{
    size_t before = s_alloc_outstanding;
    const char *redir_html = "<html>302 Found</html>";
    const orb_http_header_t auth_hdrs[3] = {
        {.name = "Authorization",       .value = "Bearer unit-test-bearer"},
        {.name = "Proxy-Authorization", .value = "Basic unit-test-proxy"},
        {.name = "Cookie",              .value = "sid=unit-test-cookie"},
    };

    /* 1. Cross-origin 302 with cached HTML body -> strips ALL sensitive headers & clears 302 body */
    reset_mocks();
    g_mock_http.hop_count = 2;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 302;
    g_mock_http.hops[0].content_length = (int64_t)strlen(redir_html);
    g_mock_http.hops[0].buffered_with_headers = true;
    g_mock_http.hops[0].body = (const uint8_t *)redir_html;
    g_mock_http.hops[0].body_len = strlen(redir_html);
    g_mock_http.hops[0].location = "https://cdn.example.com/final.png";

    g_mock_http.hops[1].open_err = ESP_OK;
    g_mock_http.hops[1].status_code = 200;
    g_mock_http.hops[1].content_length = (int64_t)sizeof(k_fake_png_bytes);
    g_mock_http.hops[1].body = k_fake_png_bytes;
    g_mock_http.hops[1].body_len = sizeof(k_fake_png_bytes);

    orb_http_response_t resp;
    int rc = fw_orb_http_get_to_mem("https://api.mosi.cn/v1/redir.png", auth_hdrs, 3,
                                    15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT(resp.status_code, 200);
    ORB_TEST_EQ_INT(g_mock_http.open_calls, 2);
    ORB_TEST_EQ_INT(g_mock_http.redirect_calls, 1);
    ORB_TEST_EQ_INT(g_mock_http.clear_buf_calls, 1);
    ORB_TEST_CHECK(!g_mock_http.null_deref_detected);
    ORB_TEST_EQ_STR(g_mock_http.sent_auth[0], "Bearer unit-test-bearer");
    ORB_TEST_EQ_STR(g_mock_http.sent_proxy_auth[0], "Basic unit-test-proxy");
    ORB_TEST_EQ_STR(g_mock_http.sent_cookie[0], "sid=unit-test-cookie");
    /* Cross-origin hop MUST have stripped Authorization, Proxy-Authorization, and Cookie */
    ORB_TEST_EQ_STR(g_mock_http.sent_auth[1], "");
    ORB_TEST_EQ_STR(g_mock_http.sent_proxy_auth[1], "");
    ORB_TEST_EQ_STR(g_mock_http.sent_cookie[1], "");
    /* Body must be pure PNG without 302 HTML contamination */
    ORB_TEST_EQ_INT((int)resp.body_len, (int)sizeof(k_fake_png_bytes));
    ORB_TEST_EQ_INT(memcmp(resp.body, k_fake_png_bytes, sizeof(k_fake_png_bytes)), 0);
    fw_orb_http_response_free(&resp);

    /* 2. Same-origin 302 (normalized :443 & case-insensitive host) with cached 302 HTML body ->
     * preserves Authorization AND clears cached 302 body so hop 1 PNG is intact */
    reset_mocks();
    g_mock_http.hop_count = 2;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 302;
    g_mock_http.hops[0].content_length = (int64_t)strlen(redir_html);
    g_mock_http.hops[0].buffered_with_headers = true;
    g_mock_http.hops[0].body = (const uint8_t *)redir_html;
    g_mock_http.hops[0].body_len = strlen(redir_html);
    g_mock_http.hops[0].location = "https://IMG.MOSI.CN/v2/final.png";

    g_mock_http.hops[1].open_err = ESP_OK;
    g_mock_http.hops[1].status_code = 200;
    g_mock_http.hops[1].content_length = (int64_t)sizeof(k_fake_png_bytes);
    g_mock_http.hops[1].body = k_fake_png_bytes;
    g_mock_http.hops[1].body_len = sizeof(k_fake_png_bytes);

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn:443/v1/old.png", auth_hdrs, 1,
                                15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT(resp.status_code, 200);
    ORB_TEST_EQ_INT(g_mock_http.clear_buf_calls, 1);
    ORB_TEST_EQ_STR(g_mock_http.sent_auth[1], "Bearer unit-test-bearer");
    ORB_TEST_EQ_INT((int)resp.body_len, (int)sizeof(k_fake_png_bytes));
    ORB_TEST_EQ_INT(memcmp(resp.body, k_fake_png_bytes, sizeof(k_fake_png_bytes)), 0);
    fw_orb_http_response_free(&resp);

    /* 3. 4-hop circular 302 redirect exceeds ORB_HTTP_MAX_REDIRECTS (3) -> MUST return ORB_NET_ERR_IO */
    reset_mocks();
    g_mock_http.hop_count = 4;
    for (int i = 0; i < 4; i++) {
        g_mock_http.hops[i].open_err = ESP_OK;
        g_mock_http.hops[i].status_code = 302;
        g_mock_http.hops[i].content_length = (int64_t)strlen(redir_html);
        g_mock_http.hops[i].buffered_with_headers = true;
        g_mock_http.hops[i].body = (const uint8_t *)redir_html;
        g_mock_http.hops[i].body_len = strlen(redir_html);
        g_mock_http.hops[i].location = "https://img.mosi.cn/loop.png";
    }
    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/loop.png", NULL, 0,
                                15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_IO);
    ORB_TEST_EQ_INT(g_mock_http.open_calls, 4);
    ORB_TEST_EQ_INT(g_mock_http.redirect_calls, 3);
    ORB_TEST_CHECK(resp.body == NULL);

    /* 4. Explicit HTTPS -> HTTP downgrade rejected as ORB_NET_ERR_TLS */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 302;
    g_mock_http.hops[0].content_length = 0;
    g_mock_http.hops[0].location = "http://insecure.example.com/downgrade.png";

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/downgrade.png", NULL, 0,
                                15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_TLS);
    ORB_TEST_EQ_INT(g_mock_http.open_calls, 1);

    /* 5. Relative Location on HTTPS origin (not a plaintext scheme downgrade) -> ORB_NET_ERR_IO */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 302;
    g_mock_http.hops[0].content_length = 0;
    g_mock_http.hops[0].location = "/v2/relative.png";

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/old.png", NULL, 0,
                                15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_IO);
    ORB_TEST_EQ_INT(g_mock_http.open_calls, 1);

    /* 6. Empty Location on HTTPS origin -> ORB_NET_ERR_IO */
    reset_mocks();
    g_mock_http.hop_count = 1;
    g_mock_http.hops[0].open_err = ESP_OK;
    g_mock_http.hops[0].status_code = 302;
    g_mock_http.hops[0].content_length = 0;
    g_mock_http.hops[0].location = "";

    rc = fw_orb_http_get_to_mem("https://img.mosi.cn/empty_loc.png", NULL, 0,
                                15000, 60000, 4U * 1024U * 1024U, &resp);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_IO);

    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);
}

/* ============================================================================
 * Part 2: Offline svc_imagegen_generate Tests
 * ============================================================================ */

static void test_imagegen_happy_path_png_and_orbm(void)
{
    reset_mocks();
    size_t before = s_alloc_outstanding;

    const char *api_ok = "{\"created\":1,\"data\":[{\"url\":\"https://img.mosi.cn/a.png\"}]}";
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)api_ok;
    s_post_json_resp.body_len = strlen(api_ok);

    s_get_resp_count = 1;
    s_get_resps[0].rc = ORB_NET_OK;
    s_get_resps[0].status_code = 200;
    s_get_resps[0].body = k_fake_png_bytes;
    s_get_resps[0].body_len = sizeof(k_fake_png_bytes);

    char tmp_dir[] = "/tmp/orb_imggen_XXXXXX";
    char *dir = mkdtemp(tmp_dir);
    ORB_TEST_CHECK(dir != NULL);
    char orbm_path[256];
    snprintf(orbm_path, sizeof(orbm_path), "%s/current.orbm", dir);

    svc_imagegen_req_t req;
    memset(&req, 0, sizeof(req));
    req.preset = SVC_IMG_PRESET_CYBER;
    req.user_text = "霓虹雨夜猫咪";
    req.created_iso = "2026-12-14T12:00:00+08:00";
    req.out_orbm_path = orbm_path;

    svc_imagegen_result_t res;
    int rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT(res.http_status, 200);
    ORB_TEST_EQ_INT(res.dl_http_status, 200);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_NONE);
    ORB_TEST_EQ_INT((int)res.png_bytes, (int)sizeof(k_fake_png_bytes));
    ORB_TEST_EQ_INT((int)res.jpeg_len, (int)sizeof(k_valid_jpeg_16));
    ORB_TEST_EQ_INT(s_transcode_calls, 1);
    ORB_TEST_CHECK(res.orbm_bytes > sizeof(k_valid_jpeg_16));

    /* Verify ORBM header magic */
    FILE *fp = fopen(orbm_path, "rb");
    ORB_TEST_CHECK(fp != NULL);
    uint8_t hdr[4] = {0};
    ORB_TEST_EQ_INT((int)fread(hdr, 1, 4, fp), 4);
    fclose(fp);
    ORB_TEST_EQ_INT(memcmp(hdr, "ORBM", 4), 0);

    remove(orbm_path);
    rmdir(dir);

    svc_imagegen_result_free(&res);
    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);
}

static void test_imagegen_download_retry_policy(void)
{
    size_t before = s_alloc_outstanding;
    const char *api_ok = "{\"data\":[{\"url\":\"https://img.mosi.cn/b.png\"}]}";

    /* 1. Transient timeout on attempt 1 -> retries once after 400ms and succeeds */
    reset_mocks();
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)api_ok;
    s_post_json_resp.body_len = strlen(api_ok);

    s_get_resp_count = 2;
    s_get_resps[0].rc = ORB_NET_ERR_TIMEOUT;
    s_get_resps[0].status_code = 0;
    s_get_resps[1].rc = ORB_NET_OK;
    s_get_resps[1].status_code = 200;
    s_get_resps[1].body = k_fake_png_bytes;
    s_get_resps[1].body_len = sizeof(k_fake_png_bytes);

    svc_imagegen_req_t req;
    memset(&req, 0, sizeof(req));
    req.user_text = "雪山日出";
    svc_imagegen_result_t res;
    int rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT(s_get_calls, 2);
    ORB_TEST_EQ_INT((int)s_sleep_total_ms, 400);
    svc_imagegen_result_free(&res);

    /* 2. HTTP 403 -> NO retry */
    reset_mocks();
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)api_ok;
    s_post_json_resp.body_len = strlen(api_ok);

    s_get_resp_count = 2;
    s_get_resps[0].rc = ORB_NET_OK;
    s_get_resps[0].status_code = 403;
    s_get_resps[1].rc = ORB_NET_OK;
    s_get_resps[1].status_code = 200;

    rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_IO);
    ORB_TEST_EQ_INT(s_get_calls, 1);
    ORB_TEST_EQ_INT(res.dl_http_status, 403);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_DOWNLOAD);
    svc_imagegen_result_free(&res);

    /* 3. ORB_NET_ERR_NOMEM -> NO retry */
    reset_mocks();
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)api_ok;
    s_post_json_resp.body_len = strlen(api_ok);

    s_get_resp_count = 1;
    s_get_resps[0].rc = ORB_NET_ERR_NOMEM;
    rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_NOMEM);
    ORB_TEST_EQ_INT(s_get_calls, 1);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_DOWNLOAD);
    svc_imagegen_result_free(&res);

    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);
}

static void test_imagegen_api_and_parse_error_paths(void)
{
    size_t before = s_alloc_outstanding;
    svc_imagegen_req_t req;
    memset(&req, 0, sizeof(req));
    req.user_text = "云海仙山";
    svc_imagegen_result_t res;

    /* 1. Missing API key */
    reset_mocks();
    s_has_api_key = false;
    int rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_INVALID);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_CONFIG);
    svc_imagegen_result_free(&res);

    /* 2. HTTP 401 with OpenAI-style error.message */
    reset_mocks();
    const char *e401 = "{\"error\":{\"message\":\"Invalid token\\nplease check\"}}";
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 401;
    s_post_json_resp.body = (const uint8_t *)e401;
    s_post_json_resp.body_len = strlen(e401);
    rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_IO);
    ORB_TEST_EQ_INT(res.http_status, 401);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_API);
    ORB_TEST_EQ_STR(res.error_msg, "Invalid token please check");
    svc_imagegen_result_free(&res);

    /* 3. Invalid JSON on 200 */
    reset_mocks();
    const char *bad_json = "not json";
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)bad_json;
    s_post_json_resp.body_len = strlen(bad_json);
    rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_IO);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_PARSE);
    svc_imagegen_result_free(&res);

    /* 4. Missing data[0].url */
    reset_mocks();
    const char *no_url = "{\"data\":[{}]}";
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)no_url;
    s_post_json_resp.body_len = strlen(no_url);
    rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_IO);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_PARSE);
    svc_imagegen_result_free(&res);

    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);
}

static void test_imagegen_direct_jpeg_passthrough_and_format_guards(void)
{
    size_t before = s_alloc_outstanding;
    const char *api_ok = "{\"data\":[{\"url\":\"https://img.mosi.cn/direct.jpg\"}]}";
    svc_imagegen_req_t req;
    memset(&req, 0, sizeof(req));
    req.user_text = "星空宇宙";
    svc_imagegen_result_t res;

    /* 1. Valid 512x512 baseline SOF0 JPEG passes through with 0 transcode calls */
    const uint8_t baseline_512_jpg[] = {
        0xFF, 0xD8,
        0xFF, 0xC0, 0x00, 0x11, 0x08,
        0x02, 0x00, /* H = 512 */
        0x02, 0x00, /* W = 512 */
        0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01,
        0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00,
        0xFF, 0xD9
    };
    reset_mocks();
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)api_ok;
    s_post_json_resp.body_len = strlen(api_ok);
    s_get_resp_count = 1;
    s_get_resps[0].rc = ORB_NET_OK;
    s_get_resps[0].status_code = 200;
    s_get_resps[0].body = baseline_512_jpg;
    s_get_resps[0].body_len = sizeof(baseline_512_jpg);

    int rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT(s_transcode_calls, 0);
    ORB_TEST_EQ_INT((int)res.jpeg_len, (int)sizeof(baseline_512_jpg));
    svc_imagegen_result_free(&res);

    /* 2. Progressive SOF2 JPEG rejected cleanly (tjpgd cannot decode progressive) */
    const uint8_t prog_512_jpg[] = {
        0xFF, 0xD8,
        0xFF, 0xC2, 0x00, 0x11, 0x08,
        0x02, 0x00, 0x02, 0x00,
        0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01,
        0xFF, 0xD9
    };
    reset_mocks();
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)api_ok;
    s_post_json_resp.body_len = strlen(api_ok);
    s_get_resp_count = 1;
    s_get_resps[0].rc = ORB_NET_OK;
    s_get_resps[0].status_code = 200;
    s_get_resps[0].body = prog_512_jpg;
    s_get_resps[0].body_len = sizeof(prog_512_jpg);

    rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_UNSUPPORTED);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_TRANSCODE);
    svc_imagegen_result_free(&res);

    /* 2b. Truncated SOI+SOF0(512x512) JPEG without SOS (0xFF 0xDA) MUST be rejected */
    const uint8_t truncated_sof0_only[] = {
        0xFF, 0xD8,
        0xFF, 0xC0, 0x00, 0x11, 0x08,
        0x02, 0x00, /* H = 512 */
        0x02, 0x00, /* W = 512 */
        0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01,
        0xFF, 0xD9
    };
    reset_mocks();
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)api_ok;
    s_post_json_resp.body_len = strlen(api_ok);
    s_get_resp_count = 1;
    s_get_resps[0].rc = ORB_NET_OK;
    s_get_resps[0].status_code = 200;
    s_get_resps[0].body = truncated_sof0_only;
    s_get_resps[0].body_len = sizeof(truncated_sof0_only);

    rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_UNSUPPORTED);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_TRANSCODE);
    svc_imagegen_result_free(&res);

    /* 3. HTML/unknown payload rejected cleanly */
    const char *html = "<html>502 Bad Gateway</html>";
    reset_mocks();
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)api_ok;
    s_post_json_resp.body_len = strlen(api_ok);
    s_get_resp_count = 1;
    s_get_resps[0].rc = ORB_NET_OK;
    s_get_resps[0].status_code = 200;
    s_get_resps[0].body = (const uint8_t *)html;
    s_get_resps[0].body_len = strlen(html);

    rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_UNSUPPORTED);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_TRANSCODE);
    svc_imagegen_result_free(&res);

    /* 4. Transcode OOM propagated accurately */
    reset_mocks();
    s_post_json_resp.rc = ORB_NET_OK;
    s_post_json_resp.status_code = 200;
    s_post_json_resp.body = (const uint8_t *)api_ok;
    s_post_json_resp.body_len = strlen(api_ok);
    s_get_resp_count = 1;
    s_get_resps[0].rc = ORB_NET_OK;
    s_get_resps[0].status_code = 200;
    s_get_resps[0].body = k_fake_png_bytes;
    s_get_resps[0].body_len = sizeof(k_fake_png_bytes);
    s_transcode_rc = ORB_NET_ERR_NOMEM;

    rc = svc_imagegen_generate(&req, &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_NOMEM);
    ORB_TEST_EQ_INT((int)res.fail_stage, (int)SVC_IMG_STAGE_TRANSCODE);
    svc_imagegen_result_free(&res);

    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);
}

/* ============================================================================
 * Part 3: Offline svc_asr_file Tests
 * ============================================================================ */

static void test_asr_file_diarization_cleanup_and_segments_fallback(void)
{
    size_t before = s_alloc_outstanding;
    const uint8_t pcm[640] = {0};
    svc_asr_file_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    svc_asr_file_result_t res;

    /* 1. Leading diarization markers stripped + whitespace trimmed */
    reset_mocks();
    const char *j1 = "{\"text\":\"  [0.00][S01] 画一座雪山日出 \\n\",\"duration\":1.8}";
    s_post_mp_resp.rc = ORB_NET_OK;
    s_post_mp_resp.status_code = 200;
    s_post_mp_resp.body = (const uint8_t *)j1;
    s_post_mp_resp.body_len = strlen(j1);

    int rc = svc_asr_file_transcribe_pcm(&cfg, pcm, sizeof(pcm), &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_STR(res.text, "画一座雪山日出");
    ORB_TEST_NEAR(res.audio_duration_s, 1.8, 0.01);
    svc_asr_file_result_free(&res);

    /* 2. Empty top-level text falls back to segments[].text */
    reset_mocks();
    const char *j2 = "{\"text\":\"[0.00][S01]  \",\"segments\":[{\"text\":\"[S01]赛博\"},{\"text\":\"霓虹\"}]}";
    s_post_mp_resp.rc = ORB_NET_OK;
    s_post_mp_resp.status_code = 200;
    s_post_mp_resp.body = (const uint8_t *)j2;
    s_post_mp_resp.body_len = strlen(j2);

    rc = svc_asr_file_transcribe_pcm(&cfg, pcm, sizeof(pcm), &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_STR(res.text, "赛博 霓虹");
    svc_asr_file_result_free(&res);

    /* 3. HTTP 401 extracts error.message cleanly */
    reset_mocks();
    const char *j3 = "{\"error\":{\"message\":\"Bad API key\"}}";
    s_post_mp_resp.rc = ORB_NET_OK;
    s_post_mp_resp.status_code = 401;
    s_post_mp_resp.body = (const uint8_t *)j3;
    s_post_mp_resp.body_len = strlen(j3);

    rc = svc_asr_file_transcribe_pcm(&cfg, pcm, sizeof(pcm), &res);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_IO);
    ORB_TEST_EQ_INT(res.http_status, 401);
    ORB_TEST_EQ_STR(res.error_msg, "Bad API key");
    svc_asr_file_result_free(&res);

    ORB_TEST_EQ_INT((int)s_alloc_outstanding, (int)before);
}

/* ============================================================================
 * Part 4: Frame Live Chinese Error Mapping & Preflight Guard Tests
 * ============================================================================ */

static void test_frame_live_error_formatting_and_preflight(void)
{
    char buf[64];

    orb_frame_live_format_asr_error(ORB_NET_OK, 200, true, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "未听清语音，请重试");

    orb_frame_live_format_asr_error(ORB_NET_ERR_IO, 401, false, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "API Key 无效或无权限");

    orb_frame_live_format_asr_error(ORB_NET_ERR_TIMEOUT, 0, false, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "语音识别超时，请重试");

    orb_frame_live_format_gen_error(ORB_NET_ERR_INVALID, 0, 0, SVC_IMG_STAGE_CONFIG, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "未配置 API Key");

    orb_frame_live_format_gen_error(ORB_NET_ERR_NOMEM, 200, 200, SVC_IMG_STAGE_TRANSCODE, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "内存不足，请稍后重试");

    orb_frame_live_format_gen_error(ORB_NET_ERR_TIMEOUT, 0, 0, SVC_IMG_STAGE_API, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "云端生图超时，请重试");

    orb_frame_live_format_gen_error(ORB_NET_ERR_TIMEOUT, 200, 0, SVC_IMG_STAGE_DOWNLOAD, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "图片下载超时，请重试");

    orb_frame_live_format_gen_error(ORB_NET_ERR_TLS, 0, 0, SVC_IMG_STAGE_API, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "安全连接失败，请查网络");

    orb_frame_live_format_gen_error(ORB_NET_ERR_IO, 429, 0, SVC_IMG_STAGE_API, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "请求频繁，请稍后重试");

    orb_frame_live_format_gen_error(ORB_NET_ERR_IO, 400, 0, SVC_IMG_STAGE_API, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "画面描述受限，换句试试");

    orb_frame_live_format_gen_error(ORB_NET_ERR_IO, 503, 0, SVC_IMG_STAGE_API, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "生图服务繁忙，请重试");

    orb_frame_live_format_gen_error(ORB_NET_ERR_IO, 200, 403, SVC_IMG_STAGE_DOWNLOAD, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "图片地址失效，请重试");

    orb_frame_live_format_gen_error(ORB_NET_ERR_UNSUPPORTED, 200, 200, SVC_IMG_STAGE_TRANSCODE, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "图片格式不支持");

    orb_frame_live_format_gen_error(ORB_NET_ERR_IO, 200, 200, SVC_IMG_STAGE_PARSE, buf, sizeof(buf));
    ORB_TEST_EQ_STR(buf, "云端响应异常，请重试");

    /* Preflight missing API key blocks synchronously before waking worker */
    reset_mocks();
    s_has_api_key = false;
    const orb_frame_backend_t *be = orb_frame_live_backend();
    be->generate("测试画面", "xianxia", be->user_data);
    ORB_TEST_EQ_INT(s_pushed_err_count, 1);
    ORB_TEST_EQ_STR(s_last_pushed_err, "未配置 API Key");
}

/* ============================================================================
 * Part 5: JPEG Decoder Boundary Tests (orb_frame_jpeg_decode_512)
 * ============================================================================ */

static void test_frame_jpeg_decode_boundaries(void)
{
    uint16_t *dst = (uint16_t *)calloc(512U * 512U, sizeof(uint16_t));
    ORB_TEST_CHECK(dst != NULL);

    /* 1. Valid baseline JPEG decodes and upscales cleanly to non-black 512x512 RGB565 */
    ORB_TEST_CHECK(orb_frame_jpeg_decode_512(k_valid_jpeg_16, sizeof(k_valid_jpeg_16), dst));
    size_t non_black = 0;
    for (size_t i = 0; i < 512U * 512U; i++) {
        if (dst[i] != 0) non_black++;
    }
    ORB_TEST_CHECK(non_black > 200000U);

    /* 2. Invalid / tiny / corrupt / progressive inputs fail cleanly without crash */
    ORB_TEST_CHECK(!orb_frame_jpeg_decode_512(NULL, 100, dst));
    ORB_TEST_CHECK(!orb_frame_jpeg_decode_512(k_valid_jpeg_16, 2, dst));
    ORB_TEST_CHECK(!orb_frame_jpeg_decode_512(k_valid_jpeg_16, sizeof(k_valid_jpeg_16), NULL));

    const uint8_t garbage[32] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    ORB_TEST_CHECK(!orb_frame_jpeg_decode_512(garbage, sizeof(garbage), dst));

    /* Truncated JPEG */
    ORB_TEST_CHECK(!orb_frame_jpeg_decode_512(k_valid_jpeg_16, 200, dst));

    free(dst);
}

int main(void)
{
    lv_init();

    ORB_TEST_RUN(test_http_fixed_len_787976_zero_realloc);
    ORB_TEST_RUN(test_http_chunked_linear_growth_and_max_bytes_guard);
    ORB_TEST_RUN(test_http_premature_eof_timeout_tls_and_fetch_headers_err);
    ORB_TEST_RUN(test_http_esp_idf_eagain_and_write_zero_timeouts);
    ORB_TEST_RUN(test_http_redirect_follow_and_downgrade_reject);
    ORB_TEST_RUN(test_imagegen_happy_path_png_and_orbm);
    ORB_TEST_RUN(test_imagegen_download_retry_policy);
    ORB_TEST_RUN(test_imagegen_api_and_parse_error_paths);
    ORB_TEST_RUN(test_imagegen_direct_jpeg_passthrough_and_format_guards);
    ORB_TEST_RUN(test_asr_file_diarization_cleanup_and_segments_fallback);
    ORB_TEST_RUN(test_frame_live_error_formatting_and_preflight);
    ORB_TEST_RUN(test_frame_jpeg_decode_boundaries);

    orb_frame_live_shutdown();
    ORB_TEST_SUMMARY("test_frame_imagegen");
}
