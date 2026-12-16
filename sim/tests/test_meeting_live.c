#include "orb_test.h"

#ifdef ORB_TEST_SIM_NET_WS
/* =========================================================================
 * Direct loopback WebSocket tests of sim/src/sim_net.c WS send return value
 * (0 / short write < len -> FAILED) and incomplete close receipt semantics.
 * ========================================================================= */
#include "orb_platform.h"
#include "orb_platform_net.h"

#include <arpa/inet.h>
#include <libwebsockets.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Test hook invoked by sim/src/sim_net.c when compiled with -DORB_SIM_WS_TEST_HOOKS */
static atomic_int s_lws_write_mode = 0; /* 0 = real lws_write, 1 = return 0, 2 = return len/2 */
static atomic_int s_lws_write_calls = 0;

bool orb_platform_kv_get_str(const char *key, char *buf, size_t buf_sz)
{
    (void)key; (void)buf; (void)buf_sz;
    return false;
}
bool orb_platform_kv_set_str(const char *key, const char *val)
{
    (void)key; (void)val;
    return true;
}
bool orb_platform_kv_erase(const char *key)
{
    (void)key;
    return true;
}

int orb_sim_ws_test_lws_write(struct lws *wsi, unsigned char *buf, size_t len,
                              enum lws_write_protocol proto)
{
    atomic_fetch_add(&s_lws_write_calls, 1);
    int mode = atomic_exchange(&s_lws_write_mode, 0);
    if (mode == 1) {
        return 0; /* Simulate lws_write returning 0 on positive-length frame */
    }
    if (mode == 2 && len > 1) {
        return (int)(len / 2); /* Simulate short write */
    }
    return lws_write(wsi, buf, len, proto);
}

/* Minimal RFC 6455 loopback server (SHA-1 + Base64 for Sec-WebSocket-Accept) */
static void sha1_compute(const uint8_t *msg, size_t len, uint8_t out[20])
{
    uint32_t h0 = 0x67452301U, h1 = 0xEFCDAB89U, h2 = 0x98BADCFEU,
             h3 = 0x10325476U, h4 = 0xC3D2E1F0U;
    size_t bit_len = len * 8U;
    size_t padded = ((len + 9U + 63U) / 64U) * 64U;
    uint8_t *buf = (uint8_t *)calloc(1, padded);
    memcpy(buf, msg, len);
    buf[len] = 0x80U;
    for (int i = 0; i < 8; i++) {
        buf[padded - 1U - (size_t)i] = (uint8_t)((bit_len >> (i * 8)) & 0xFFU);
    }
    for (size_t off = 0; off < padded; off += 64U) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            const uint8_t *p = buf + off + (size_t)i * 4U;
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                   ((uint32_t)p[2] << 8) | (uint32_t)p[3];
        }
        for (int i = 16; i < 80; i++) {
            uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = (x << 1) | (x >> 31);
        }
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999U; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1U; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCU; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6U; }
            uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
            e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    free(buf);
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; i++) {
        out[i * 4 + 0] = (uint8_t)(hs[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(hs[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(hs[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(hs[i]);
    }
}

static void b64_encode_20(const uint8_t in[20], char out[32])
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < 20; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) |
                     ((i + 1 < 20 ? (uint32_t)in[i + 1] : 0U) << 8) |
                     (i + 2 < 20 ? (uint32_t)in[i + 2] : 0U);
        out[o++] = tbl[(v >> 18) & 63U];
        out[o++] = tbl[(v >> 12) & 63U];
        out[o++] = (i + 1 < 20) ? tbl[(v >> 6) & 63U] : '=';
        out[o++] = (i + 2 < 20) ? tbl[v & 63U] : '=';
    }
    out[o] = '\0';
}

typedef struct {
    int         listen_fd;
    int         port;
    atomic_bool stop;
    atomic_bool abrupt_drop_after_handshake;
    pthread_t   th;
} mini_ws_srv_t;

static void *mini_ws_srv_thread(void *arg)
{
    mini_ws_srv_t *s = (mini_ws_srv_t *)arg;
    while (!atomic_load(&s->stop)) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s->listen_fd, &rfds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 50000};
        if (select(s->listen_fd + 1, &rfds, NULL, NULL, &tv) <= 0) continue;
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) continue;

        char req[2048];
        ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
        if (n > 0) {
            req[n] = '\0';
            const char *k = strstr(req, "Sec-WebSocket-Key:");
            if (!k) k = strstr(req, "sec-websocket-key:");
            if (k) {
                k += 18;
                while (*k == ' ') k++;
                const char *eol = strstr(k, "\r\n");
                if (eol && (size_t)(eol - k) < 64) {
                    char key[128];
                    size_t klen = (size_t)(eol - k);
                    memcpy(key, k, klen);
                    snprintf(key + klen, sizeof(key) - klen, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
                    uint8_t digest[20];
                    sha1_compute((const uint8_t *)key, strlen(key), digest);
                    char accept_b64[32];
                    b64_encode_20(digest, accept_b64);
                    char resp[256];
                    int rlen = snprintf(resp, sizeof(resp),
                                        "HTTP/1.1 101 Switching Protocols\r\n"
                                        "Upgrade: websocket\r\n"
                                        "Connection: Upgrade\r\n"
                                        "Sec-WebSocket-Accept: %s\r\n\r\n",
                                        accept_b64);
                    (void)send(cfd, resp, (size_t)rlen, 0);

                    if (atomic_load(&s->abrupt_drop_after_handshake)) {
                        usleep(30000);
                        close(cfd);
                        continue;
                    }
                    /* Keep socket open until peer closes or server stops */
                    uint8_t tmp[256];
                    while (!atomic_load(&s->stop)) {
                        fd_set cfds;
                        FD_ZERO(&cfds);
                        FD_SET(cfd, &cfds);
                        struct timeval ctv = {.tv_sec = 0, .tv_usec = 30000};
                        int sel = select(cfd + 1, &cfds, NULL, NULL, &ctv);
                        if (sel > 0) {
                            ssize_t rn = recv(cfd, tmp, sizeof(tmp), 0);
                            if (rn <= 0) break;
                        }
                    }
                }
            }
        }
        close(cfd);
    }
    return NULL;
}

static bool mini_ws_srv_start(mini_ws_srv_t *s)
{
    memset(s, 0, sizeof(*s));
    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->listen_fd < 0) return false;
    int one = 1;
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(s->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(s->listen_fd, 4) != 0) {
        close(s->listen_fd);
        return false;
    }
    socklen_t alen = sizeof(addr);
    getsockname(s->listen_fd, (struct sockaddr *)&addr, &alen);
    s->port = ntohs(addr.sin_port);
    return pthread_create(&s->th, NULL, mini_ws_srv_thread, s) == 0;
}

static void mini_ws_srv_stop(mini_ws_srv_t *s)
{
    atomic_store(&s->stop, true);
    pthread_join(s->th, NULL);
    close(s->listen_fd);
}

typedef struct {
    atomic_bool connected;
    atomic_int  closed_events;
    atomic_uint last_close_code;
    atomic_int  sent_ctrl;
    atomic_int  failed_ctrl;
    atomic_int  dropped_any;
} sim_ws_obs_t;

static void sim_ws_on_event(orb_ws_t *ws, const orb_ws_event_t *evt, void *ud)
{
    (void)ws;
    sim_ws_obs_t *o = (sim_ws_obs_t *)ud;
    if (!o || !evt) return;
    if (evt->type == ORB_WS_EVT_CONNECTED) {
        atomic_store(&o->connected, true);
    } else if (evt->type == ORB_WS_EVT_CLOSED) {
        atomic_store(&o->last_close_code, evt->close_code);
        atomic_fetch_add(&o->closed_events, 1);
    }
}

static void sim_ws_on_tx_result(orb_ws_t *ws, const orb_ws_tx_result_t *res, void *ud)
{
    (void)ws;
    sim_ws_obs_t *o = (sim_ws_obs_t *)ud;
    if (!o || !res) return;
    if (res->outcome == ORB_WS_TX_OUTCOME_SENT && res->tx_class == ORB_WS_TX_CONTROL) {
        atomic_fetch_add(&o->sent_ctrl, 1);
    } else if (res->outcome == ORB_WS_TX_OUTCOME_FAILED && res->tx_class == ORB_WS_TX_CONTROL) {
        atomic_fetch_add(&o->failed_ctrl, 1);
    } else if (res->outcome == ORB_WS_TX_OUTCOME_DROPPED) {
        atomic_fetch_add(&o->dropped_any, 1);
    }
}

static void test_sim_net_ws_zero_and_short_write_reported_failed_with_1006(void)
{
    mini_ws_srv_t srv;
    ORB_TEST_CHECK(mini_ws_srv_start(&srv));

    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%d/asr", srv.port);

    /* Case A: lws_write returns 0 for positive-length session.stop -> MUST be FAILED + close 1006 */
    sim_ws_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    orb_ws_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.connect_timeout_ms = 3000;
    cfg.on_event = sim_ws_on_event;
    cfg.on_tx_result = sim_ws_on_tx_result;
    cfg.user_data = &obs;

    orb_ws_t *ws = orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 200 && !atomic_load(&obs.connected); i++) orb_net_sleep_ms(10);
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    const char *stop_msg = "{\"type\":\"session.stop\"}";
    atomic_store(&s_lws_write_mode, 1); /* return 0 */
    ORB_TEST_EQ_INT(orb_ws_send_text(ws, stop_msg, strlen(stop_msg)), ORB_NET_OK);
    for (int i = 0; i < 200 && atomic_load(&obs.closed_events) < 1; i++) orb_net_sleep_ms(10);

    orb_ws_tx_stats_t st;
    ORB_TEST_CHECK(orb_ws_get_tx_stats(ws, &st));
    ORB_TEST_EQ_INT(st.sent_control, 0);
    ORB_TEST_EQ_INT(st.failed_control, 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.sent_ctrl), 0);
    ORB_TEST_EQ_INT(atomic_load(&obs.failed_ctrl), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.closed_events), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.last_close_code), 1006);
    orb_ws_destroy(ws);

    /* Case B: lws_write returns short write (len/2) -> MUST also be FAILED + close 1006 */
    memset(&obs, 0, sizeof(obs));
    ws = orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 200 && !atomic_load(&obs.connected); i++) orb_net_sleep_ms(10);
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    atomic_store(&s_lws_write_mode, 2); /* return len/2 */
    ORB_TEST_EQ_INT(orb_ws_send_text(ws, stop_msg, strlen(stop_msg)), ORB_NET_OK);
    for (int i = 0; i < 200 && atomic_load(&obs.closed_events) < 1; i++) orb_net_sleep_ms(10);

    ORB_TEST_CHECK(orb_ws_get_tx_stats(ws, &st));
    ORB_TEST_EQ_INT(st.sent_control, 0);
    ORB_TEST_EQ_INT(st.failed_control, 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.failed_ctrl), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.last_close_code), 1006);
    orb_ws_destroy(ws);

    /* Case B2: 0-length text frame returning 0 MUST succeed as SENT */
    memset(&obs, 0, sizeof(obs));
    ws = orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 200 && !atomic_load(&obs.connected); i++) orb_net_sleep_ms(10);
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    atomic_store(&s_lws_write_mode, 1); /* return 0 for len == 0 */
    ORB_TEST_EQ_INT(orb_ws_send_text(ws, "", 0), ORB_NET_OK);
    for (int i = 0; i < 200 && atomic_load(&obs.sent_ctrl) < 1; i++) orb_net_sleep_ms(10);
    ORB_TEST_EQ_INT(atomic_load(&obs.sent_ctrl), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.failed_ctrl), 0);
    orb_ws_destroy(ws);

    /* Case C: Abrupt peer TCP drop reports 1006 (not fake 1000) */
    memset(&obs, 0, sizeof(obs));
    atomic_store(&srv.abrupt_drop_after_handshake, true);
    ws = orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 200 && atomic_load(&obs.closed_events) < 1; i++) orb_net_sleep_ms(10);
    ORB_TEST_EQ_INT(atomic_load(&obs.closed_events), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.last_close_code), 1006);
    orb_ws_destroy(ws);

    mini_ws_srv_stop(&srv);
}

int main(void)
{
    ORB_TEST_RUN(test_sim_net_ws_zero_and_short_write_reported_failed_with_1006);
    ORB_TEST_SUMMARY("test_sim_net_ws");
}

#else /* !ORB_TEST_SIM_NET_WS */
/* =========================================================================
 * Unit tests for ui/apps/meeting/orb_meeting_live.c + svc/svc_asr_rt.c:
 *  1. Blocker 3: transient WS QUEUE_FULL must preserve both frames in order
 *  2. Blocker 3: real ring-buffer overflow records drop stats, pushes restrained
 *     UI drop hint, preserves audio/control quota, and marks gap in summary MD
 *  3. Important: session.stop wire-write failure retries when open and exits
 *     promptly on disconnect/drop without hanging 10 s for session.completed
 * ========================================================================= */
#include "apps/meeting/orb_meeting.h"
#include "apps/meeting/orb_meeting_live.h"
#include "apps/orb_live_async.h"
#include "mock_orb_net.h"
#include "orb_platform.h"
#include "orb_platform_audio.h"
#include "orb_platform_fs.h"
#include "svc_asr_rt.h"
#include "svc_base64.h"
#include "svc_llm.h"

#include "cJSON.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Test hooks compiled into orb_meeting_live.c under ORB_MEETING_LIVE_TESTING */
void   orb_meeting_live_test_reset(void);
void   orb_meeting_live_test_start_recording(const char *api_key);
void   orb_meeting_live_test_push_mic_pcm(const int16_t *pcm, size_t samples);
void   orb_meeting_live_test_drain_once(void);
void   orb_meeting_live_test_stop_and_summarize(const char *api_key,
                                                const char *time_str,
                                                const char *note_id);
bool   orb_meeting_live_test_asr_dropped(void);
size_t orb_meeting_live_test_uplink_count(void);
size_t orb_meeting_live_test_uplink_cap(void);
void   orb_meeting_live_test_get_stats(orb_meeting_live_stats_t *out);
void   orb_meeting_live_test_reconnect_drop(const char *api_key);
void   orb_meeting_live_test_abort_recording(void);
bool   orb_meeting_live_test_has_session_buffers(void);

/* ---- Platform, UI & LLM Spies ---- */

static orb_meeting_state_t s_ui_state = ORB_MEETING_STATE_IDLE;
static int                 s_ui_drop_pushes = 0;
static uint32_t            s_ui_last_drop_frames = 0;
static uint32_t            s_ui_last_drop_ms = 0;
static int                 s_ui_summary_pushes = 0;
static char                s_ui_last_summary_title[128];
static char                s_ui_last_summary_url[160];
static char                s_ui_last_summary_bullets[ORB_MEETING_MAX_BULLETS][128];
static size_t              s_ui_last_summary_bullet_count = 0;
static int                 s_ui_error_pushes = 0;
static char                s_ui_last_error[128];
static int                 s_has_api_key_calls = 0;
static int                 s_get_status_calls = 0;
static orb_net_wifi_state_t s_wifi_state = ORB_WIFI_CONNECTED;
static char                s_written_md[32768];
static size_t              s_written_md_len = 0;
static char                s_llm_seen_transcript[32768];
static const char         *s_llm_canned_md = NULL;
static bool                s_llm_should_fail = false;

static void reset_spies(void)
{
    s_ui_state = ORB_MEETING_STATE_IDLE;
    s_ui_drop_pushes = 0;
    s_ui_last_drop_frames = 0;
    s_ui_last_drop_ms = 0;
    s_ui_summary_pushes = 0;
    s_ui_last_summary_title[0] = '\0';
    s_ui_last_summary_url[0] = '\0';
    memset(s_ui_last_summary_bullets, 0, sizeof(s_ui_last_summary_bullets));
    s_ui_last_summary_bullet_count = 0;
    s_ui_error_pushes = 0;
    s_ui_last_error[0] = '\0';
    s_has_api_key_calls = 0;
    s_get_status_calls = 0;
    s_wifi_state = ORB_WIFI_CONNECTED;
    s_written_md[0] = '\0';
    s_written_md_len = 0;
    s_llm_seen_transcript[0] = '\0';
    s_llm_canned_md = NULL;
    s_llm_should_fail = false;
}

/* Execute LVGL async callbacks synchronously in unit tests */
bool orb_live_async_call(lv_async_cb_t fn, void *arg)
{
    if (!fn) return false;
    fn(arg);
    return true;
}

float orb_live_rms_to_level(float rms) { return rms; }

void orb_meeting_push_state(orb_meeting_state_t state) { s_ui_state = state; }
void orb_meeting_push_segment(const char *segment_id, const char *text,
                              const char *speaker, bool is_final,
                              float start_s, float end_s)
{
    (void)segment_id; (void)text; (void)speaker;
    (void)is_final; (void)start_s; (void)end_s;
}
void orb_meeting_push_speaker_update(const char *segment_id, const char *speaker)
{
    (void)segment_id; (void)speaker;
}
void orb_meeting_push_summary(const char *title, const char *const *bullets,
                              size_t bullet_count, const char *url)
{
    s_ui_summary_pushes++;
    snprintf(s_ui_last_summary_title, sizeof(s_ui_last_summary_title), "%s",
             title ? title : "");
    snprintf(s_ui_last_summary_url, sizeof(s_ui_last_summary_url), "%s",
             url ? url : "");
    s_ui_last_summary_bullet_count = 0;
    for (size_t i = 0; i < bullet_count && i < ORB_MEETING_MAX_BULLETS; i++) {
        if (bullets && bullets[i]) {
            snprintf(s_ui_last_summary_bullets[s_ui_last_summary_bullet_count],
                     sizeof(s_ui_last_summary_bullets[0]), "%s", bullets[i]);
            s_ui_last_summary_bullet_count++;
        }
    }
}
void orb_meeting_push_error(const char *message, bool recoverable)
{
    s_ui_error_pushes++;
    snprintf(s_ui_last_error, sizeof(s_ui_last_error), "%s", message ? message : "");
    s_ui_state = recoverable ? ORB_MEETING_STATE_RECONNECTING : ORB_MEETING_STATE_ERROR;
}
void orb_meeting_push_mic_level(float level) { (void)level; }
void orb_meeting_push_audio_drop(uint32_t dropped_frames, uint32_t dropped_ms)
{
    s_ui_drop_pushes++;
    s_ui_last_drop_frames = dropped_frames;
    s_ui_last_drop_ms = dropped_ms;
}

/* Minimal audio / net / platform / FS / LLM stubs */
bool orb_audio_mic_start(const orb_audio_mic_cfg_t *cfg, orb_audio_mic_cb_t cb, void *user_ctx)
{
    (void)cfg; (void)cb; (void)user_ctx;
    return true;
}
void orb_audio_mic_stop(void) {}
float orb_audio_mic_get_rms(void) { return 0.1f; }
bool orb_net_has_api_key(void)
{
    s_has_api_key_calls++;
    return true;
}
void orb_net_get_status(orb_net_status_t *out)
{
    s_get_status_calls++;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->state = s_wifi_state;
    snprintf(out->ip, sizeof(out->ip), "127.0.0.1");
}
uint32_t orb_platform_uptime_ms(void) { return (uint32_t)orb_net_now_ms(); }
bool orb_platform_wall_time(orb_wall_time_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
    return false;
}
bool orb_platform_kv_get_str(const char *key, char *buf, size_t buf_sz)
{
    (void)key; (void)buf; (void)buf_sz;
    return false;
}
bool orb_platform_kv_erase(const char *key) { (void)key; return true; }

struct orb_fs_file {
    int dummy;
};
static struct orb_fs_file s_spy_file;
bool orb_platform_fs_init(void) { return true; }
bool orb_platform_fs_sim_resolve_path(const char *vpath, char *out, size_t out_cap)
{
    (void)vpath;
    if (out && out_cap > 0) out[0] = '\0';
    return false;
}
orb_fs_file_t *orb_platform_fs_open(const char *vpath, const char *mode)
{
    (void)vpath; (void)mode;
    s_written_md_len = 0;
    s_written_md[0] = '\0';
    return &s_spy_file;
}
size_t orb_platform_fs_write(orb_fs_file_t *fp, const void *buf, size_t len)
{
    (void)fp;
    if (!buf || len == 0) return 0;
    size_t copy = len;
    if (s_written_md_len + copy >= sizeof(s_written_md)) {
        copy = sizeof(s_written_md) - 1U - s_written_md_len;
    }
    if (copy > 0) {
        memcpy(s_written_md + s_written_md_len, buf, copy);
        s_written_md_len += copy;
        s_written_md[s_written_md_len] = '\0';
    }
    return len;
}
bool orb_platform_fs_close(orb_fs_file_t *fp) { (void)fp; return true; }
bool orb_platform_fs_remove(const char *vpath) { (void)vpath; return true; }

int svc_llm_summarize_meeting(const svc_llm_config_t *cfg,
                              const char *meeting_time_str,
                              const char *speakers_csv,
                              const char *transcript,
                              svc_llm_content_cb_t on_chunk,
                              void *user_data,
                              svc_llm_stats_t *out_stats)
{
    (void)cfg; (void)meeting_time_str; (void)speakers_csv;
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
    snprintf(s_llm_seen_transcript, sizeof(s_llm_seen_transcript), "%s",
             transcript ? transcript : "");
    if (s_llm_should_fail) return ORB_NET_ERR_IO;
    const char *md = s_llm_canned_md
                         ? s_llm_canned_md
                         : "# 测试会议纪要\n\n## 会议要点\n\n- 确认第一阶段交付计划\n";
    if (on_chunk) {
        on_chunk(md, strlen(md), user_data);
    }
    if (out_stats) {
        out_stats->http_status = 200;
        out_stats->content_chars = strlen(md);
    }
    return ORB_NET_OK;
}

static void emit_asr_session_created(void)
{
    const char *msg = "{\"type\":\"session.created\",\"session_id\":\"sess_1\",\"task_id\":\"task_1\"}";
    mock_ws_emit_text(msg, strlen(msg));
}

static void emit_asr_segment_done(const char *seg_id, const char *speaker,
                                  double s, double e, const char *text)
{
    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"type\":\"transcript.segment.done\",\"segment_id\":\"%s\","
             "\"speaker\":\"%s\",\"start\":%.2f,\"end\":%.2f,\"text\":\"%s\"}",
             seg_id, speaker, s, e, text);
    mock_ws_emit_text(buf, strlen(buf));
}

static void emit_asr_completed(int seg_cnt, double dur_s)
{
    char td[160];
    snprintf(td, sizeof(td),
             "{\"type\":\"transcript.done\",\"segment_count\":%d,\"duration_seconds\":%.2f}",
             seg_cnt, dur_s);
    mock_ws_emit_text(td, strlen(td));
    const char *sc = "{\"type\":\"session.completed\",\"session_id\":\"sess_1\",\"task_id\":\"task_1\"}";
    mock_ws_emit_text(sc, strlen(sc));
}

static uint8_t extract_first_pcm_byte_from_tx(size_t tx_index)
{
    const char *txt = mock_ws_tx_text(tx_index);
    if (!txt) return 0xFF;
    cJSON *root = cJSON_Parse(txt);
    if (!root) return 0xFF;
    const cJSON *ja = cJSON_GetObjectItemCaseSensitive(root, "audio");
    uint8_t first = 0xFF;
    if (cJSON_IsString(ja) && ja->valuestring && strlen(ja->valuestring) >= 4) {
        /* Base64 decode first 4 chars -> 3 bytes */
        static const char *b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        int v[4] = {0, 0, 0, 0};
        for (int i = 0; i < 4; i++) {
            const char *p = strchr(b64, ja->valuestring[i]);
            v[i] = p ? (int)(p - b64) : 0;
        }
        first = (uint8_t)(((v[0] << 2) | (v[1] >> 4)) & 0xFF);
    }
    cJSON_Delete(root);
    return first;
}

/* ---- Test 1: Blocker 3 reviewer exact repro ---- */
static void test_meeting_transient_queue_full_preserves_both_frames_in_order(void)
{
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();

    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();

    /* Push 2 distinct 50ms (1600B) PCM frames */
    int16_t frame1[800];
    int16_t frame2[800];
    memset(frame1, 0x11, sizeof(frame1));
    memset(frame2, 0x22, sizeof(frame2));
    orb_meeting_live_test_push_mic_pcm(frame1, 800);
    orb_meeting_live_test_push_mic_pcm(frame2, 800);
    ORB_TEST_EQ_INT(orb_meeting_live_test_uplink_count(), 3200);

    /* Inject transient QUEUE_FULL once, then immediately recover */
    mock_ws_set_fail_next_audio(1, ORB_NET_ERR_QUEUE_FULL);
    orb_meeting_live_test_drain_once();

    /* Frame 1 must still be in ring (NOT dropped), no disconnect, no UI drop warning */
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 0);
    ORB_TEST_EQ_INT(orb_meeting_live_test_uplink_count(), 3200);
    ORB_TEST_CHECK(!orb_meeting_live_test_asr_dropped());
    ORB_TEST_EQ_INT(s_ui_drop_pushes, 0);

    /* Next drain cycle: queue recovered -> BOTH frame1 AND frame2 delivered in order! */
    orb_meeting_live_test_drain_once();
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2);
    ORB_TEST_EQ_INT(orb_meeting_live_test_uplink_count(), 0);
    ORB_TEST_EQ_INT(extract_first_pcm_byte_from_tx(0), 0x11);
    ORB_TEST_EQ_INT(extract_first_pcm_byte_from_tx(1), 0x22);
    ORB_TEST_EQ_INT(mock_ws_tx_text_class(0), ORB_WS_TX_AUDIO);
    ORB_TEST_EQ_INT(mock_ws_tx_text_class(1), ORB_WS_TX_AUDIO);

    orb_meeting_live_stats_t st;
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 0);
    ORB_TEST_EQ_INT(st.dropped_audio_frames, 0);
    ORB_TEST_EQ_INT(st.drop_gap_count, 0);
    ORB_TEST_EQ_INT(s_ui_drop_pushes, 0);

    orb_meeting_live_test_reset();
    ORB_TEST_CHECK(!orb_net_is_realtime_ps_active());
    mock_net_reset();
}

/* ---- Test 2: Real buffer limit overflow -> stats + UI drop hint + summary gap marker ---- */
static void test_meeting_buffer_overflow_records_stats_notifies_ui_and_marks_summary_gap(void)
{
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();

    /* Enable FIFO with real 48/32 audio/control quotas */
    mock_ws_enable_fifo_quota(true, 48, 32);
    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();

    /* Fill all 32 WS audio FIFO slots first (still 0 drops) */
    int16_t frame[800];
    for (int i = 0; i < 32; i++) {
        memset(frame, (uint8_t)(0x30 + i), sizeof(frame));
        orb_meeting_live_test_push_mic_pcm(frame, 800);
        orb_meeting_live_test_drain_once();
    }
    ORB_TEST_EQ_INT(mock_ws_fifo_audio_depth(), 32);
    ORB_TEST_EQ_INT(s_ui_drop_pushes, 0);

    /* Now sustained backpressure beyond full ring capacity -> genuine ring overflow */
    mock_net_advance_ms(5000);
    const size_t ring_cap = orb_meeting_live_test_uplink_cap();
    ORB_TEST_CHECK(ring_cap >= (256U * 1024U));
    const size_t push_frames = (ring_cap / 1600U) + 4U; /* Exceeds ring by ~4 frames (~6 KB) */
    const size_t expected_drop = (push_frames * 1600U) - ring_cap;
    for (size_t i = 0; i < push_frames; i++) {
        memset(frame, (uint8_t)(0x80 + (i & 0x3FU)), sizeof(frame));
        orb_meeting_live_test_push_mic_pcm(frame, 800);
        orb_meeting_live_test_drain_once();
    }

    orb_meeting_live_stats_t st;
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, (int)expected_drop);
    ORB_TEST_CHECK(st.dropped_audio_frames >= 4);
    ORB_TEST_CHECK(st.dropped_audio_ms >= 150);
    ORB_TEST_EQ_INT(st.drop_gap_count, 1);
    /* Restrained UI drop hint MUST have been pushed (not silently healthy!) */
    ORB_TEST_CHECK(s_ui_drop_pushes >= 1);
    ORB_TEST_EQ_INT(s_ui_last_drop_frames, st.dropped_audio_frames);
    ORB_TEST_EQ_INT(s_ui_last_drop_ms, st.dropped_audio_ms);
    ORB_TEST_CHECK(!orb_meeting_live_test_asr_dropped());

    /* Receive a normal transcribed segment, drain WS FIFO, then stop & summarize */
    emit_asr_segment_done("seg_0001", "S01", 0.0, 4.0, "今天同步一下会议录制的稳定性方案。");
    while (orb_meeting_live_test_uplink_count() > 0) {
        mock_ws_fifo_drain(32, false);
        for (int i = 0; i < 8; i++) orb_meeting_live_test_drain_once();
    }
    mock_ws_fifo_drain(32, false);

    /* Disable FIFO before stop so session.stop completes synchronously in this test */
    mock_ws_enable_fifo_quota(false, 48, 32);
    s_llm_canned_md = "# 稳定性评审\n\n## 会议要点\n\n- 保留背压重试与控制帧配额\n";
    emit_asr_completed(1, 6.0);
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 21:00", "20261206-210000");

    /* Both transcript fed to LLM AND saved Markdown MUST explicitly mark the audio gap! */
    ORB_TEST_CHECK(strstr(s_llm_seen_transcript, "录音遗漏") != NULL);
    ORB_TEST_CHECK(strstr(s_written_md, "录音遗漏标记") != NULL);
    ORB_TEST_CHECK(strstr(s_written_md, "遗漏时段") != NULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    /* Fallback Markdown path (when LLM fails) MUST also mark the audio gap! */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);
    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    for (int i = 0; i < 32; i++) {
        memset(frame, 0x44, sizeof(frame));
        orb_meeting_live_test_push_mic_pcm(frame, 800);
        orb_meeting_live_test_drain_once();
    }
    /* Overflow ring beyond full capacity while audio FIFO is full */
    for (size_t i = 0; i < push_frames; i++) {
        memset(frame, 0x55, sizeof(frame));
        orb_meeting_live_test_push_mic_pcm(frame, 800);
        orb_meeting_live_test_drain_once();
    }
    /* Reserved CONTROL quota still accepts session.stop even while audio FIFO is 32/32 full! */
    ORB_TEST_EQ_INT(mock_ws_fifo_audio_depth(), 32);
    mock_ws_enable_fifo_quota(false, 48, 32);
    /* Drain buffered ring before stop so only the genuine overflow is accounted */
    while (orb_meeting_live_test_uplink_count() > 0) orb_meeting_live_test_drain_once();
    s_llm_should_fail = true;
    emit_asr_segment_done("seg_0001", "S01", 0.0, 2.0, "兜底摘要测试文本。");
    emit_asr_completed(1, 3.0);
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 21:02", "20261206-210200");
    ORB_TEST_CHECK(strstr(s_written_md, "会议记录") != NULL);
    ORB_TEST_CHECK(strstr(s_written_md, "录音遗漏标记") != NULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    orb_meeting_live_test_reset();
    ORB_TEST_CHECK(!orb_net_is_realtime_ps_active());
    mock_net_reset();
}

/* ---- Test 3: session.stop wire failure -> retry when open, fast exit on disconnect/drop ---- */
typedef struct {
    int  step;
    int  mode; /* 0 = fail once then succeed+complete; 1 = fail+close; 2 = drop on close */
} stop_hook_ctx_t;

static void stop_sleep_hook(uint32_t ms, void *ud)
{
    (void)ms;
    stop_hook_ctx_t *ctx = (stop_hook_ctx_t *)ud;
    ctx->step++;
    if (ctx->mode == 0) {
        if (ctx->step == 1) {
            /* Attempt 1 wire write fails while socket remains open */
            mock_ws_fifo_drain(1, true);
        } else if (ctx->step == 2) {
            /* Attempt 2 wire write succeeds and server returns session.completed */
            mock_ws_fifo_drain(1, false);
            emit_asr_completed(1, 3.0);
        }
    } else if (ctx->mode == 1) {
        if (ctx->step == 1) {
            /* Attempt 1 wire write fails AND transport aborts connection (ESP-IDF behavior) */
            mock_ws_fifo_drain(1, true);
            mock_ws_emit_closed(1006, "write aborted");
        }
    } else if (ctx->mode == 2) {
        if (ctx->step == 1) {
            /* Socket closes while session.stop is still queued in FIFO -> DROPPED */
            mock_ws_emit_closed(1006, "peer reset");
        }
    } else if (ctx->mode == 3) {
        /* Every attempt fails on wire while socket stays open -> exhausts retry budget */
        mock_ws_fifo_drain(1, true);
    }
}

static void test_meeting_stop_wire_failure_retries_and_disconnect_exits_promptly(void)
{
    /* Subcase A: session.stop wire write fails once while open -> worker retries -> succeeds! */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);

    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 2.0, "第一段确认文本。");

    stop_hook_ctx_t hctx = {.step = 0, .mode = 0};
    mock_net_set_sleep_hook(stop_sleep_hook, &hctx);

    uint64_t t0 = orb_net_now_ms();
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 21:05", "20261206-210500");
    uint64_t elapsed = orb_net_now_ms() - t0;

    /* Worker MUST have retried session.stop (2 frames sent) and NOT timed out 10s! */
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2);
    ORB_TEST_CHECK(elapsed < 1000ULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    /* Subcase B: session.stop wire write fails AND socket disconnects -> exits immediately (< 500ms) */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);

    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    /* Send only a partial (unfinalized) segment to verify fallback still rescues it! */
    const char *partial = "{\"type\":\"transcript.segment.partial\",\"segment_id\":\"seg_0001\","
                          "\"revision\":1,\"speaker\":\"S01\",\"start\":0.0,\"end\":1.5,"
                          "\"text\":\"断线前未定稿的会议内容\"}";
    mock_ws_emit_text(partial, strlen(partial));

    hctx.step = 0;
    hctx.mode = 1;
    mock_net_set_sleep_hook(stop_sleep_hook, &hctx);

    t0 = orb_net_now_ms();
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 21:06", "20261206-210600");
    elapsed = orb_net_now_ms() - t0;

    ORB_TEST_EQ_INT(mock_ws_tx_count(), 1);
    ORB_TEST_CHECK(elapsed < 500ULL); /* MUST NOT hang 10,000 ms waiting for session.completed! */
    ORB_TEST_CHECK(strstr(s_llm_seen_transcript, "断线前未定稿的会议内容") != NULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    /* Subcase C: session.stop queued in FIFO, socket closes (DROPPED) -> exits immediately (< 500ms) */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);

    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 2.0, "正常定稿内容。");

    hctx.step = 0;
    hctx.mode = 2;
    mock_net_set_sleep_hook(stop_sleep_hook, &hctx);

    t0 = orb_net_now_ms();
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 21:07", "20261206-210700");
    elapsed = orb_net_now_ms() - t0;

    ORB_TEST_EQ_INT(mock_ws_tx_count(), 1);
    ORB_TEST_CHECK(elapsed < 500ULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    /* Subcase D: repeated wire write failures while socket stays open exhausts retries (1 + 3 = 4)
     *            and exits promptly without waiting 10s for session.completed */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);

    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 2.0, "连续写失败场景。");

    hctx.step = 0;
    hctx.mode = 3;
    mock_net_set_sleep_hook(stop_sleep_hook, &hctx);

    t0 = orb_net_now_ms();
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 21:08", "20261206-210800");
    elapsed = orb_net_now_ms() - t0;

    ORB_TEST_EQ_INT(mock_ws_tx_count(), 4); /* 1 initial + 3 bounded retries */
    ORB_TEST_CHECK(elapsed < 1000ULL);      /* No 10s wait for session.completed */
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    orb_meeting_live_test_reset();
    ORB_TEST_CHECK(!orb_net_is_realtime_ps_active());
    mock_net_reset();
}

/* ---- Test 4: R10 Blocker 3 — WS audio DROPPED / FAILED / teardown / reconnect marks meeting gap ---- */
static void test_meeting_ws_dropped_and_failed_audio_marks_gap_and_summary(void)
{
    int16_t frame[800];
    memset(frame, 0x33, sizeof(frame));
    orb_meeting_live_stats_t st;

    /* Subcase A (Reviewer exact probe): 1 queued 1600 B frame dropped on WS close ->
     * dropped_audio_bytes == 1600, UI drop hint pushed, transcript & Markdown contain gap marker */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);

    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 2.0, "断线前正常转写的会议内容。");

    orb_meeting_live_test_push_mic_pcm(frame, 800);
    orb_meeting_live_test_drain_once();
    ORB_TEST_EQ_INT(orb_meeting_live_test_uplink_count(), 0);
    ORB_TEST_EQ_INT(mock_ws_fifo_audio_depth(), 1);

    mock_ws_emit_closed(1006, "peer reset");
    ORB_TEST_CHECK(orb_meeting_live_test_asr_dropped());

    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 1600);
    ORB_TEST_EQ_INT(st.dropped_audio_frames, 1);
    ORB_TEST_EQ_INT(st.drop_gap_count, 1);
    ORB_TEST_CHECK(s_ui_drop_pushes >= 1);

    s_llm_canned_md = "# 断线复验纪要\n\n## 会议要点\n\n- 已核实 WS 丢帧计入缺口\n";
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 22:00", "20261206-220000");

    /* Destroy after DROPPED receipt MUST NOT double-count */
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 1600);
    ORB_TEST_CHECK(strstr(s_llm_seen_transcript, "录音遗漏") != NULL);
    ORB_TEST_CHECK(strstr(s_written_md, "录音遗漏标记") != NULL);
    ORB_TEST_CHECK(strstr(s_written_md, "遗漏时段") != NULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    /* Subcase B: WS wire write FAILED for 1 queued 1600 B frame (while another is SENT) ->
     * dropped_audio_bytes == 1600, gap marker written into Markdown */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);

    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 2.0, "写失败测试会议内容。");

    orb_meeting_live_test_push_mic_pcm(frame, 800);
    orb_meeting_live_test_push_mic_pcm(frame, 800);
    orb_meeting_live_test_drain_once();
    ORB_TEST_EQ_INT(mock_ws_fifo_audio_depth(), 2);

    ORB_TEST_EQ_INT(mock_ws_fifo_drain(1, false), 1); /* frame #1 SENT -> 0 drop */
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 0);

    ORB_TEST_EQ_INT(mock_ws_fifo_drain(1, true), 1); /* frame #2 FAILED -> 1600 B drop */
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 1600);
    ORB_TEST_EQ_INT(st.drop_gap_count, 1);
    ORB_TEST_CHECK(s_ui_drop_pushes >= 1);

    mock_ws_enable_fifo_quota(false, 48, 32);
    emit_asr_completed(1, 3.0);
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 22:05", "20261206-220500");
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 1600);
    ORB_TEST_CHECK(strstr(s_written_md, "录音遗漏标记") != NULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    /* Subcase C: teardown settles unsent queued FIFO audio (1600 B) + unflushed tail PCM (600 B) */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);

    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 2.0, "停录清算残留音频测试。");

    orb_meeting_live_test_push_mic_pcm(frame, 800); /* 1600 B queued in WS FIFO */
    orb_meeting_live_test_push_mic_pcm(frame, 300); /* 600 B staged in asr->pcm_buf */
    orb_meeting_live_test_drain_once();
    ORB_TEST_EQ_INT(mock_ws_fifo_audio_depth(), 1);

    /* Stop without draining the queued FIFO frame: close/destroy must settle all 2200 B */
    mock_ws_enable_fifo_quota(false, 48, 32);
    emit_asr_completed(1, 3.0);
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 22:10", "20261206-221000");
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 2200);
    ORB_TEST_CHECK(strstr(s_written_md, "录音遗漏标记") != NULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    /* Subcase D: reconnect destroys old ASR handle carrying unconfirmed 1600 B + 400 B tail ->
     * accounts 2000 B before opening new session, and subsequent frames send cleanly with no extra drop */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);

    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 1.5, "重连前段。");

    orb_meeting_live_test_push_mic_pcm(frame, 800); /* 1600 B queued in FIFO */
    orb_meeting_live_test_push_mic_pcm(frame, 200); /* 400 B staged in asr->pcm_buf */
    orb_meeting_live_test_drain_once();
    ORB_TEST_EQ_INT(mock_ws_fifo_audio_depth(), 1);

    /* Simulate reconnect destroying old ASR handle and opening a fresh session */
    orb_meeting_live_test_reconnect_drop("test-key");
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 2000);
    ORB_TEST_CHECK(s_ui_drop_pushes >= 1);

    /* New session sends & completes cleanly without adding extra drop bytes */
    emit_asr_session_created();
    mock_ws_enable_fifo_quota(false, 48, 32);
    orb_meeting_live_test_push_mic_pcm(frame, 800);
    orb_meeting_live_test_drain_once();
    emit_asr_segment_done("seg_0002", "S01", 0.0, 1.5, "重连后恢复正常。");
    emit_asr_completed(1, 1.5);
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-06 22:15", "20261206-221500");

    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 2000);
    ORB_TEST_CHECK(strstr(s_llm_seen_transcript, "录音遗漏") != NULL);
    ORB_TEST_CHECK(strstr(s_written_md, "录音遗漏标记") != NULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);

    orb_meeting_live_test_reset();
    ORB_TEST_CHECK(!orb_net_is_realtime_ps_active());
    mock_net_reset();
}

/* ---- Test 5: PSRAM-stack safety (0 NVS/net_status calls on worker) & session buffer release ---- */
static void test_meeting_worker_no_nvs_calls_and_releases_session_buffers(void)
{
    int16_t frame[800];
    memset(frame, 0x15, sizeof(frame));

    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();

    /* Cached base URL set from SRAM/LVGL thread propagates without touching orb_net_get_status */
    orb_meeting_live_set_base_url("http://10.20.30.40/");
    s_has_api_key_calls = 0;
    s_get_status_calls = 0;

    orb_meeting_live_test_start_recording("test-key");
    ORB_TEST_CHECK(orb_meeting_live_test_has_session_buffers());
    emit_asr_session_created();
    orb_meeting_live_test_push_mic_pcm(frame, 800);
    orb_meeting_live_test_drain_once();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 2.0, "第一项讨论固件发布，第二项安排回归验证。");
    emit_asr_completed(1, 2.5);

    s_llm_canned_md = "# 固件发布评审\n\n## 核心结论\n\n- 完成静态栈帧审计\n- 实板全链路压测通过\n- 本周五发布镜像\n";
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-16 10:00", "20261216-100000");

    /* Worker path MUST NEVER invoke NVS-backed orb_net_has_api_key / orb_net_get_status */
    ORB_TEST_EQ_INT(s_has_api_key_calls, 0);
    ORB_TEST_EQ_INT(s_get_status_calls, 0);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);
    ORB_TEST_EQ_STR(s_ui_last_summary_url, "http://10.20.30.40/notes/20261216-100000");
    ORB_TEST_EQ_STR(s_ui_last_summary_title, "固件发布评审");
    ORB_TEST_EQ_INT(s_ui_last_summary_bullet_count, 3);
    /* All session buffers (uplink_ring, segs, transcript) must be freed once idle */
    ORB_TEST_CHECK(!orb_meeting_live_test_has_session_buffers());

    /* Clearing base URL falls back cleanly to http://192.168.4.1 without calling orb_net_get_status */
    reset_spies();
    orb_meeting_live_set_base_url("");
    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 1.0, "默认地址回退检查。");
    emit_asr_completed(1, 1.0);
    s_llm_canned_md = "# 默认地址测试\n- 要点一\n";
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-16 10:05", "20261216-100500");
    ORB_TEST_EQ_INT(s_has_api_key_calls, 0);
    ORB_TEST_EQ_INT(s_get_status_calls, 0);
    ORB_TEST_EQ_STR(s_ui_last_summary_url, "http://192.168.4.1/notes/20261216-100500");
    ORB_TEST_CHECK(!orb_meeting_live_test_has_session_buffers());

    orb_meeting_live_test_reset();
    ORB_TEST_CHECK(!orb_net_is_realtime_ps_active());
    mock_net_reset();
}

/* ---- Test 6: Preflight Wi-Fi guard, abort buffer release & LLM fallback / UTF-8 truncation ---- */
static void test_meeting_preflight_abort_and_summary_boundaries(void)
{
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();

    /* Subcase A: Disconnected Wi-Fi fails preflight synchronously on LVGL thread with Chinese error */
    s_wifi_state = ORB_WIFI_DISCONNECTED;
    const orb_meeting_backend_t *be = orb_meeting_live_backend();
    ORB_TEST_CHECK(be != NULL && be->start != NULL && be->abort != NULL);
    be->start(be->ctx);
    ORB_TEST_EQ_INT(s_ui_error_pushes, 1);
    ORB_TEST_EQ_STR(s_ui_last_error, "未连接 Wi-Fi");
    ORB_TEST_EQ_INT(s_ui_state, ORB_MEETING_STATE_ERROR);
    ORB_TEST_CHECK(!orb_meeting_live_test_has_session_buffers());

    /* Subcase B: Worker abort frees all session buffers cleanly */
    reset_spies();
    orb_meeting_live_test_start_recording("test-key");
    ORB_TEST_CHECK(orb_meeting_live_test_has_session_buffers());
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 1.0, "中断前片段");
    orb_meeting_live_test_abort_recording();
    ORB_TEST_CHECK(!orb_meeting_live_test_has_session_buffers());
    ORB_TEST_EQ_INT(s_has_api_key_calls, 0);
    ORB_TEST_EQ_INT(s_get_status_calls, 0);

    /* Subcase C: LLM failure still produces graceful Chinese fallback summary with transcript bullets */
    reset_spies();
    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 1.5, "第一段需要保留的口述记录。");
    emit_asr_segment_done("seg_0002", "S02", 1.5, 3.0, "第二段补充测试计划。");
    emit_asr_completed(2, 3.0);
    s_llm_should_fail = true;
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-16 11:00", "20261216-110000");
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);
    ORB_TEST_CHECK(s_ui_last_summary_bullet_count >= 1);
    ORB_TEST_CHECK(strstr(s_written_md, "第一段需要保留的口述记录") != NULL);
    ORB_TEST_CHECK(!orb_meeting_live_test_has_session_buffers());

    /* Subcase D: Oversized Chinese title truncates cleanly on valid UTF-8 boundary */
    reset_spies();
    orb_meeting_live_test_start_recording("test-key");
    emit_asr_session_created();
    emit_asr_segment_done("seg_0001", "S01", 0.0, 1.0, "长标题边界测试。");
    emit_asr_completed(1, 1.0);
    s_llm_canned_md = "# 这是一个非常非常非常长的中文会议标题用来验证截断后不会出现半个多字节编码乱码字符\n"
                      "- 要点一：验证截断边界\n"
                      "- 要点二：验证正常显示\n"
                      "- 要点三：验证多要点截断\n"
                      "- 要点四：超出三条应忽略\n";
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-16 11:10", "20261216-111000");
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);
    ORB_TEST_EQ_INT(s_ui_last_summary_bullet_count, 3);
    /* Verify every UTF-8 byte sequence in truncated title is structurally valid */
    const unsigned char *p = (const unsigned char *)s_ui_last_summary_title;
    while (*p) {
        if (*p < 0x80) {
            p += 1;
        } else if ((*p & 0xE0) == 0xC0) {
            ORB_TEST_CHECK((p[1] & 0xC0) == 0x80);
            p += 2;
        } else if ((*p & 0xF0) == 0xE0) {
            ORB_TEST_CHECK((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80);
            p += 3;
        } else {
            ORB_TEST_CHECK((*p & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 &&
                           (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80);
            p += 4;
        }
    }

    orb_meeting_live_test_reset();
    ORB_TEST_CHECK(!orb_net_is_realtime_ps_active());
    mock_net_reset();
}

/* ---- Test 7: Handshake buffering, stop-time handshake/tail drain zero-drop, & genuine outage threshold ---- */
typedef struct {
    int  step;
    bool ready_emitted;
    bool completed_emitted;
} hs_stop_hook_ctx_t;

static void hs_stop_sleep_hook(uint32_t ms, void *ud)
{
    (void)ms;
    hs_stop_hook_ctx_t *ctx = (hs_stop_hook_ctx_t *)ud;
    ctx->step++;
    if (!ctx->ready_emitted && ctx->step == 3) {
        ctx->ready_emitted = true;
        emit_asr_session_created();
    } else if (ctx->ready_emitted && !ctx->completed_emitted) {
        /* Drain any queued frames (audio before session.stop) and complete once stop hits wire */
        mock_ws_fifo_drain(64, false);
        if (mock_ws_tx_count() > 0) {
            const char *last = mock_ws_tx_text(mock_ws_tx_count() - 1U);
            if (last && strstr(last, "session.stop") != NULL) {
                ctx->completed_emitted = true;
                emit_asr_segment_done("seg_0001", "S01", 0.0, 1.0, "起录握手期间的完整首句。");
                emit_asr_completed(1, 1.0);
            }
        }
    }
}

static void test_meeting_handshake_buffering_stop_drain_and_genuine_outage_gap(void)
{
    int16_t frame[800];
    orb_meeting_live_stats_t st;

    /* Subcase A: Slow 2.5 s startup TLS/WS handshake (50 x 50 ms = 80,000 B buffered BEFORE session.created)
     * MUST suffer 0 dropped bytes, 0 UI drop warnings, and deliver all 50 frames in exact order + clean stop! */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 24);

    orb_meeting_live_test_start_recording("test-key");
    ORB_TEST_CHECK(orb_net_is_realtime_ps_active());
    for (int i = 0; i < 50; i++) {
        memset(frame, (uint8_t)(0x10 + i), sizeof(frame));
        orb_meeting_live_test_push_mic_pcm(frame, 800);
        orb_meeting_live_test_drain_once(); /* ASR not ready yet -> must stay safely buffered */
    }
    ORB_TEST_EQ_INT(orb_meeting_live_test_uplink_count(), 50 * 1600);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 0);
    ORB_TEST_EQ_INT(s_ui_drop_pushes, 0);

    /* Handshake completes -> catch up across multiple 24-slot backpressure cycles with 0 drops */
    emit_asr_session_created();
    while (orb_meeting_live_test_uplink_count() > 0) {
        for (int b = 0; b < 8; b++) orb_meeting_live_test_drain_once();
        mock_ws_fifo_drain(24, false);
    }
    mock_ws_fifo_drain(24, false);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 50);
    for (size_t i = 0; i < 50; i++) {
        ORB_TEST_EQ_INT(extract_first_pcm_byte_from_tx(i), (uint8_t)(0x10 + i));
    }

    /* Push 3 tail frames (4,800 B) + 640 B partial tail right before stop -> stop drains 100% cleanly */
    for (int i = 0; i < 3; i++) {
        memset(frame, (uint8_t)(0x60 + i), sizeof(frame));
        orb_meeting_live_test_push_mic_pcm(frame, 800);
    }
    memset(frame, 0x63, 640);
    orb_meeting_live_test_push_mic_pcm(frame, 320);

    mock_ws_enable_fifo_quota(false, 48, 24);
    emit_asr_segment_done("seg_0001", "S01", 0.0, 2.7, "握手期及停录尾音全部完整转写。");
    hs_stop_hook_ctx_t hctx = {.step = 0, .ready_emitted = true, .completed_emitted = false};
    mock_net_set_sleep_hook(hs_stop_sleep_hook, &hctx);
    s_llm_canned_md = "# 零遗漏验证\n\n## 会议要点\n\n- 握手缓冲与停录排水零丢帧\n";
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-16 15:30", "20261216-153000");

    /* 50 catch-up + 3 full tail + 1 partial 640B tail + 1 session.stop = 55 wire frames, stop LAST */
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 55);
    ORB_TEST_CHECK(strstr(mock_ws_tx_text(54), "session.stop") != NULL);
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 0);
    ORB_TEST_EQ_INT(st.dropped_audio_frames, 0);
    ORB_TEST_EQ_INT(st.dropped_audio_ms, 0);
    ORB_TEST_EQ_INT(st.drop_gap_count, 0);
    ORB_TEST_EQ_INT(s_ui_drop_pushes, 0);
    ORB_TEST_CHECK(strstr(s_llm_seen_transcript, "录音遗漏") == NULL);
    ORB_TEST_CHECK(strstr(s_written_md, "录音遗漏") == NULL);
    ORB_TEST_EQ_INT(s_ui_summary_pushes, 1);
    ORB_TEST_CHECK(!orb_net_is_realtime_ps_active());

    /* Subcase B: User stops quickly while initial handshake is still in flight ->
     * mtg_finish_asr_session waits briefly for session.created and flushes buffered audio with 0 drops! */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    mock_ws_enable_fifo_quota(true, 48, 24);

    orb_meeting_live_test_start_recording("test-key");
    for (int i = 0; i < 10; i++) {
        memset(frame, (uint8_t)(0x70 + i), sizeof(frame));
        orb_meeting_live_test_push_mic_pcm(frame, 800);
    }
    ORB_TEST_EQ_INT(orb_meeting_live_test_uplink_count(), 16000);

    hs_stop_hook_ctx_t hctx2 = {.step = 0, .ready_emitted = false, .completed_emitted = false};
    mock_net_set_sleep_hook(hs_stop_sleep_hook, &hctx2);
    s_llm_canned_md = "# 快速起停验证\n\n## 会议要点\n\n- 握手期内停录依然零丢帧\n";
    orb_meeting_live_test_stop_and_summarize("test-key", "2026-12-16 15:31", "20261216-153100");

    ORB_TEST_CHECK(hctx2.ready_emitted && hctx2.completed_emitted);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 11); /* 10 audio frames + 1 session.stop */
    ORB_TEST_CHECK(strstr(mock_ws_tx_text(10), "session.stop") != NULL);
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 0);
    ORB_TEST_EQ_INT(st.drop_gap_count, 0);
    ORB_TEST_EQ_INT(s_ui_drop_pushes, 0);
    ORB_TEST_CHECK(strstr(s_written_md, "录音遗漏") == NULL);

    /* Subcase C: Genuine sustained outage exceeding ring capacity (> 8.19 s) accurately triggers gap notice,
     * while a recoverable <= 8.0 s outage buffers cleanly with 0 drops! */
    mock_net_reset();
    reset_spies();
    orb_meeting_live_test_reset();
    orb_meeting_live_test_start_recording("test-key");
    /* 160 frames x 50 ms = 8.0 s = 256,000 B <= 262,144 B -> still 0 drops! */
    memset(frame, 0x22, sizeof(frame));
    for (int i = 0; i < 160; i++) {
        orb_meeting_live_test_push_mic_pcm(frame, 800);
        orb_meeting_live_test_drain_once();
    }
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 0);
    ORB_TEST_EQ_INT(s_ui_drop_pushes, 0);

    /* Push 10 more frames (+16,000 B -> total 272,000 B > 262,144 B -> genuine 9,856 B overflow!) */
    for (int i = 0; i < 10; i++) {
        orb_meeting_live_test_push_mic_pcm(frame, 800);
        orb_meeting_live_test_drain_once();
    }
    orb_meeting_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.dropped_audio_bytes, 272000 - (int)orb_meeting_live_test_uplink_cap());
    ORB_TEST_EQ_INT(st.drop_gap_count, 1);
    ORB_TEST_CHECK(s_ui_drop_pushes >= 1);

    orb_meeting_live_test_reset();
    ORB_TEST_CHECK(!orb_net_is_realtime_ps_active());
    mock_net_reset();
}

int main(void)
{
    ORB_TEST_RUN(test_meeting_transient_queue_full_preserves_both_frames_in_order);
    ORB_TEST_RUN(test_meeting_buffer_overflow_records_stats_notifies_ui_and_marks_summary_gap);
    ORB_TEST_RUN(test_meeting_stop_wire_failure_retries_and_disconnect_exits_promptly);
    ORB_TEST_RUN(test_meeting_ws_dropped_and_failed_audio_marks_gap_and_summary);
    ORB_TEST_RUN(test_meeting_worker_no_nvs_calls_and_releases_session_buffers);
    ORB_TEST_RUN(test_meeting_preflight_abort_and_summary_boundaries);
    ORB_TEST_RUN(test_meeting_handshake_buffering_stop_drain_and_genuine_outage_gap);
    ORB_TEST_SUMMARY("test_meeting_live");
}
#endif /* ORB_TEST_SIM_NET_WS */
