#include "sim_live_cli.h"
#include "sim_audio.h"
#include "sim_web.h"

#include "apps/frame/orb_frame.h"
#include "apps/frame/orb_frame_live.h"
#include "apps/meeting/orb_meeting.h"
#include "apps/meeting/orb_meeting_live.h"
#include "apps/moss/orb_moss.h"
#include "apps/moss/orb_moss_live.h"
#include "apps/orb_live_async.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "orb_platform_ota.h"
#include "sys/orb_sys_setup.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static pthread_mutex_t s_lvgl_mux;
static bool            s_lvgl_mux_inited = false;
static bool            s_live_enabled    = false;
static bool            s_net_inited      = false;

static void ensure_lvgl_mux(void)
{
    if (s_lvgl_mux_inited) return;
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s_lvgl_mux, &attr);
    pthread_mutexattr_destroy(&attr);
    s_lvgl_mux_inited = true;
}

bool sim_live_lvgl_lock(uint32_t timeout_ms)
{
    (void)timeout_ms;
    ensure_lvgl_mux();
    return (pthread_mutex_lock(&s_lvgl_mux) == 0);
}

void sim_live_lvgl_unlock(void)
{
    if (!s_lvgl_mux_inited) return;
    pthread_mutex_unlock(&s_lvgl_mux);
}

/* ---- sim_web -> Frame UI Async Linkage ---- */

typedef struct {
    char upload_url[128];
    char setup_url[128];
    char masked_key[32];
    char key_err[128];
    bool reload_media;
    bool notify_key_saved;
    bool notify_key_failed;
} sim_web_sync_msg_t;

static void sim_web_sync_async_cb(void *arg)
{
    sim_web_sync_msg_t *msg = (sim_web_sync_msg_t *)arg;
    if (!msg) return;
    if (msg->upload_url[0] || !msg->notify_key_failed) {
        orb_frame_push_upload_url(msg->upload_url);
        orb_sys_set_setup_url(msg->setup_url);
    }
    if (msg->reload_media) {
        orb_frame_reload_media();
    }
    if (msg->notify_key_saved) {
        orb_sys_setup_notify_key_saved(msg->masked_key);
    }
    if (msg->notify_key_failed) {
        orb_sys_setup_notify_key_failed(msg->key_err);
    }
    free(msg);
}

static void on_sim_web_media_updated(void *user_ctx)
{
    (void)user_ctx;
    sim_web_sync_msg_t *msg = (sim_web_sync_msg_t *)calloc(1, sizeof(*msg));
    if (!msg) return;
    sim_web_get_upload_url(msg->upload_url, sizeof(msg->upload_url));
    sim_web_get_setup_url(msg->setup_url, sizeof(msg->setup_url));
    msg->reload_media = true;
    printf("[sim_web] upload accepted -> rotating QR token & reloading Frame (new url=%s)\n",
           msg->upload_url);
    fflush(stdout);
    if (!orb_live_async_call(sim_web_sync_async_cb, msg)) {
        free(msg);
    }
}

static void on_sim_web_key_updated(const char *masked_key, void *user_ctx)
{
    (void)user_ctx;
    sim_web_sync_msg_t *msg = (sim_web_sync_msg_t *)calloc(1, sizeof(*msg));
    if (!msg) return;
    sim_web_get_upload_url(msg->upload_url, sizeof(msg->upload_url));
    sim_web_get_setup_url(msg->setup_url, sizeof(msg->setup_url));
    snprintf(msg->masked_key, sizeof(msg->masked_key), "%s", masked_key ? masked_key : "****");
    msg->notify_key_saved = true;
    printf("[sim_web] API key validated & saved (%s) -> rotating QR token\n", msg->masked_key);
    fflush(stdout);
    if (!orb_live_async_call(sim_web_sync_async_cb, msg)) {
        free(msg);
    }
}

static void on_sim_web_key_failed(const char *reason, void *user_ctx)
{
    (void)user_ctx;
    sim_web_sync_msg_t *msg = (sim_web_sync_msg_t *)calloc(1, sizeof(*msg));
    if (!msg) return;
    snprintf(msg->key_err, sizeof(msg->key_err), "%s", reason ? reason : "API Key 校验失败");
    msg->notify_key_failed = true;
    if (!orb_live_async_call(sim_web_sync_async_cb, msg)) {
        free(msg);
    }
}

static void sim_ota_prog_async_cb(void *arg)
{
    orb_ota_status_t *st = (orb_ota_status_t *)arg;
    if (!st) return;
    orb_sys_setup_show_ota(st);
    free(st);
}

static void on_sim_ota_progress(const orb_ota_status_t *status, void *user_ctx)
{
    (void)user_ctx;
    if (!status) return;
    orb_ota_status_t *cp = (orb_ota_status_t *)malloc(sizeof(*cp));
    if (!cp) return;
    *cp = *status;
    if (!orb_live_async_call(sim_ota_prog_async_cb, cp)) {
        free(cp);
    }
}

/* ---- Lifecycle ---- */

void sim_live_init(bool live_mode, uint16_t web_port)
{
    ensure_lvgl_mux();
    orb_live_set_lvgl_lock(sim_live_lvgl_lock, sim_live_lvgl_unlock);

    if (!live_mode) {
        s_live_enabled = false;
        orb_live_use_fake_all();
        return;
    }

    s_live_enabled = true;
    if (!s_net_inited) {
        if (orb_net_init() == ORB_NET_OK) {
            s_net_inited = true;
        } else {
            fprintf(stderr, "[sim_live] WARN: orb_net_init failed\n");
        }
    }

    orb_live_register_all();

    if (sim_web_start(web_port, true, on_sim_web_media_updated, NULL)) {
        sim_web_set_key_updated_cb(on_sim_web_key_updated, NULL);
        sim_web_set_key_failed_cb(on_sim_web_key_failed, NULL);
        orb_ota_set_progress_cb(on_sim_ota_progress, NULL);
        char base_url[64] = "";
        char upload_url[128] = "";
        char setup_url[128] = "";
        sim_web_get_base_url(base_url, sizeof(base_url));
        sim_web_get_upload_url(upload_url, sizeof(upload_url));
        sim_web_get_setup_url(setup_url, sizeof(setup_url));
        orb_meeting_live_set_base_url(base_url);
        orb_frame_push_upload_url(upload_url);
        orb_sys_set_setup_url(setup_url);
        printf("[sim_live] real backends active | api_key=%s | web=%s | setup_qr=%s\n",
               orb_net_has_api_key() ? "present" : "MISSING",
               base_url, setup_url);
        fflush(stdout);
    } else {
        fprintf(stderr, "[sim_live] WARN: sim_web_start failed\n");
    }
}

void sim_live_shutdown(void)
{
    sim_web_stop();
    if (s_live_enabled) {
        orb_live_shutdown_all();
        s_live_enabled = false;
    }
    if (s_net_inited) {
        orb_net_deinit();
        s_net_inited = false;
    }
}

bool sim_live_is_enabled(void)
{
    return s_live_enabled;
}

/* ---- Verification Helpers for `--live --script` ---- */

static bool check_wait_condition(const char *cond)
{
    orb_moss_live_stats_t ms;
    orb_meeting_live_stats_t mts;
    orb_frame_live_stats_t fs;

    if (strcmp(cond, "moss_listening") == 0) {
        orb_moss_live_get_stats(&ms);
        return ms.session_active && ms.ui_state == ORB_MOSS_STATE_LISTENING;
    }
    if (strcmp(cond, "moss_speaking") == 0) {
        orb_moss_live_get_stats(&ms);
        return ms.session_active && ms.ui_state == ORB_MOSS_STATE_SPEAKING && ms.chunks_received > 0;
    }
    if (strcmp(cond, "moss_turn_done") == 0) {
        orb_moss_live_get_stats(&ms);
        return ms.session_active && ms.runs_completed >= 1 && ms.ui_state == ORB_MOSS_STATE_LISTENING;
    }
    if (strcmp(cond, "moss_barge_done") == 0) {
        orb_moss_live_get_stats(&ms);
        return ms.session_active && (ms.barge_in_stops >= 1 || ms.interrupted_events >= 1);
    }
    if (strcmp(cond, "moss_turn2_speaking") == 0) {
        orb_moss_live_get_stats(&ms);
        return ms.session_active && ms.runs_completed >= 1 &&
               ms.ui_state == ORB_MOSS_STATE_SPEAKING && ms.chunks_received > ms.chunks_acked;
    }
    if (strcmp(cond, "moss_turn2_done") == 0) {
        orb_moss_live_get_stats(&ms);
        return ms.session_active && ms.runs_completed >= 2 && ms.ui_state == ORB_MOSS_STATE_LISTENING;
    }
    if (strcmp(cond, "meeting_recording") == 0) {
        orb_meeting_live_get_stats(&mts);
        return mts.ui_state == ORB_MEETING_STATE_RECORDING;
    }
    if (strcmp(cond, "meeting_caption") == 0) {
        orb_meeting_live_get_stats(&mts);
        return mts.done_segments >= 1 || mts.partial_events >= 2;
    }
    if (strcmp(cond, "meeting_summary") == 0) {
        orb_meeting_live_get_stats(&mts);
        return mts.ui_state == ORB_MEETING_STATE_SUMMARY;
    }
    if (strcmp(cond, "frame_preset") == 0) {
        orb_frame_live_get_stats(&fs);
        return (fs.asr_done || fs.has_error) && !fs.busy;
    }
    if (strcmp(cond, "frame_preview") == 0) {
        orb_frame_live_get_stats(&fs);
        return (fs.gen_done || fs.has_error) && !fs.busy;
    }
    return false;
}

static int loopback_post_media(uint16_t port, const char *token,
                               const uint8_t *body, size_t body_len,
                               char *resp_out, size_t resp_cap)
{
    if (resp_out && resp_cap > 0) resp_out[0] = '\0';
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(port);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "POST /api/media?token=%s HTTP/1.1\r\n"
                        "Host: 127.0.0.1:%u\r\n"
                        "Content-Type: application/octet-stream\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        token ? token : "", (unsigned)port, body_len);

    size_t sent = 0;
    while (sent < (size_t)hlen) {
        ssize_t n = send(fd, hdr + sent, (size_t)hlen - sent, 0);
        if (n <= 0) { close(fd); return -1; }
        sent += (size_t)n;
    }
    sent = 0;
    while (sent < body_len) {
        ssize_t n = send(fd, body + sent, body_len - sent, 0);
        if (n <= 0) { close(fd); return -1; }
        sent += (size_t)n;
    }

    char rx[2048];
    size_t got = 0;
    while (got + 1 < sizeof(rx)) {
        ssize_t n = recv(fd, rx + got, sizeof(rx) - 1 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    rx[got] = '\0';
    close(fd);

    int status = 0;
    (void)sscanf(rx, "HTTP/%*s %d", &status);
    char *sep = strstr(rx, "\r\n\r\n");
    if (resp_out && resp_cap > 0) {
        snprintf(resp_out, resp_cap, "%s", sep ? (sep + 4) : rx);
    }
    return status;
}

static void handle_http_get_note(void)
{
    orb_meeting_live_stats_t mts;
    orb_meeting_live_get_stats(&mts);
    if (mts.last_note_id[0] == '\0' || !sim_web_is_running()) {
        fprintf(stderr, "[sim_live] http_get_note: no note generated or sim_web not running\n");
        return;
    }

    char base[64] = "";
    sim_web_get_base_url(base, sizeof(base));
    char html_url[256], md_url[256];
    snprintf(html_url, sizeof(html_url), "%s/notes/%s", base, mts.last_note_id);
    snprintf(md_url, sizeof(md_url), "%s/notes/%s.md?raw=1", base, mts.last_note_id);

    orb_http_response_t r_html = {0};
    int rc1 = orb_http_get_to_mem(html_url, NULL, 0, 5000, 5000, 262144, &r_html);
    printf("[sim_live] GET %s -> rc=%d status=%d bytes=%zu contains_title=%d\n",
           html_url, rc1, r_html.status_code, r_html.body_len,
           (r_html.body && strstr((const char *)r_html.body, "会议纪要") != NULL) ? 1 : 0);
    orb_http_response_free(&r_html);

    orb_http_response_t r_md = {0};
    int rc2 = orb_http_get_to_mem(md_url, NULL, 0, 5000, 5000, 262144, &r_md);
    printf("[sim_live] GET %s -> rc=%d status=%d bytes=%zu\n",
           md_url, rc2, r_md.status_code, r_md.body_len);
    if (r_md.body && r_md.body_len > 0) {
        size_t preview = r_md.body_len > 360 ? 360 : r_md.body_len;
        printf("[sim_live] --- note markdown preview ---\n%.*s\n[sim_live] --- end preview ---\n",
               (int)preview, (const char *)r_md.body);
    }
    orb_http_response_free(&r_md);
    fflush(stdout);
}

static void handle_http_test_upload(void (*step_fn)(uint32_t ms))
{
    if (!sim_web_is_running()) {
        fprintf(stderr, "[sim_live] http_test_upload: sim_web not running\n");
        return;
    }

    size_t sz = 0;
    if (!orb_platform_fs_size(ORB_MEDIA_CURRENT_PATH, &sz) || sz < 28) {
        fprintf(stderr, "[sim_live] http_test_upload: %s missing or invalid\n", ORB_MEDIA_CURRENT_PATH);
        return;
    }
    orb_fs_file_t *fp = orb_platform_fs_open(ORB_MEDIA_CURRENT_PATH, "rb");
    if (!fp) return;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        orb_platform_fs_close(fp);
        return;
    }
    size_t got = orb_platform_fs_read(fp, buf, sz);
    orb_platform_fs_close(fp);
    if (got != sz) {
        free(buf);
        return;
    }

    char old_tok[32] = "";
    char new_tok[32] = "";
    char resp[512]   = "";
    sim_web_get_token(old_tok, sizeof(old_tok));
    uint16_t port = sim_web_get_port();

    int st1 = loopback_post_media(port, old_tok, buf, sz, resp, sizeof(resp));
    sim_web_get_token(new_tok, sizeof(new_tok));
    printf("[sim_live] POST /api/media (valid token=%s) -> status=%d body=%s | rotated=%d (new_token=%s)\n",
           old_tok, st1, resp, (strcmp(old_tok, new_tok) != 0) ? 1 : 0, new_tok);

    int st2 = loopback_post_media(port, old_tok, buf, sz, resp, sizeof(resp));
    printf("[sim_live] POST /api/media (reused old token=%s) -> status=%d body=%s\n",
           old_tok, st2, resp);

    char info_url[128];
    snprintf(info_url, sizeof(info_url), "http://127.0.0.1:%u/api/info", (unsigned)port);
    orb_http_response_t r_info = {0};
    (void)orb_http_get_to_mem(info_url, NULL, 0, 5000, 5000, 65536, &r_info);
    printf("[sim_live] GET /api/info -> status=%d body=%s\n",
           r_info.status_code, r_info.body ? (const char *)r_info.body : "");
    orb_http_response_free(&r_info);
    fflush(stdout);

    free(buf);
    if (step_fn) {
        step_fn(200);
    }
}

static void handle_print_stats(void)
{
    orb_moss_live_stats_t ms;
    orb_moss_live_get_stats(&ms);
    printf("[sim_live] MOSS stats: active=%d ui_state=%d emotions=%u last_emo=%s(%.2f) "
           "chunks_rx=%u chunks_acked=%u runs_done=%u barge_stops=%u interrupted=%u watchdog=%u "
           "user=\"%s\" bot=\"%s\"\n",
           ms.session_active ? 1 : 0, (int)ms.ui_state,
           ms.emotion_events, ms.last_emotion, ms.last_intensity,
           ms.chunks_received, ms.chunks_acked, ms.runs_completed,
           ms.barge_in_stops, ms.interrupted_events, ms.watchdog_timeouts,
           ms.last_user_text, ms.last_bot_text);

    orb_meeting_live_stats_t mts;
    orb_meeting_live_get_stats(&mts);
    printf("[sim_live] MEETING stats: ui_state=%d partials=%u segments=%u spk_updates=%u "
           "speakers=[%s] llm_ms=%u ttft_ms=%u md_bytes=%zu id=%s url=%s title=\"%s\"\n",
           (int)mts.ui_state, mts.partial_events, mts.done_segments, mts.speaker_updates,
           mts.speakers, mts.llm_elapsed_ms, mts.llm_ttft_content_ms, mts.md_bytes,
           mts.last_note_id, mts.last_note_url, mts.last_title);

    orb_frame_live_stats_t fs;
    orb_frame_live_get_stats(&fs);
    printf("[sim_live] FRAME stats: busy=%d asr_done=%d(%ums) gen_done=%d(api=%ums dl=%ums jpeg=%ums png=%zuB jpg=%zuB) "
           "err=%d(\"%s\") text=\"%s\"\n",
           fs.busy ? 1 : 0, fs.asr_done ? 1 : 0, fs.asr_elapsed_ms,
           fs.gen_done ? 1 : 0, fs.gen_api_ms, fs.gen_download_ms, fs.gen_transcode_ms,
           fs.gen_png_bytes, fs.gen_jpeg_bytes, fs.has_error ? 1 : 0, fs.last_error,
           fs.last_asr_text);
    fflush(stdout);
}

bool sim_live_cli_handle_script(const char *cmd, const char *line, void (*step_fn)(uint32_t ms))
{
    if (!cmd || !line) return false;

    if (strcmp(cmd, "mic_file") == 0) {
        char path[512] = "";
        if (sscanf(line, "%*s %511s", path) == 1) {
            if (strcmp(path, "none") == 0) {
                sim_audio_set_mic_file(NULL);
            } else {
                sim_audio_set_mic_file(path);
            }
        }
        return true;
    }

    if (strcmp(cmd, "wait_until") == 0) {
        char cond[64] = "";
        int timeout_ms = 30000;
        if (sscanf(line, "%*s %63s %d", cond, &timeout_ms) >= 1) {
            if (timeout_ms < 100) timeout_ms = 100;
            uint64_t t0 = orb_net_now_ms();
            int elapsed = 0;
            bool met = false;
            while (elapsed < timeout_ms) {
                if (check_wait_condition(cond)) {
                    met = true;
                    break;
                }
                if (step_fn) step_fn(16);
                elapsed += 16;
            }
            printf("[sim_live] wait_until '%s' -> %s (wall=%llums)\n",
                   cond, met ? "MET" : "TIMEOUT",
                   (unsigned long long)(orb_net_now_ms() - t0));
            fflush(stdout);
        }
        return true;
    }

    if (strcmp(cmd, "http_get_note") == 0) {
        handle_http_get_note();
        return true;
    }

    if (strcmp(cmd, "http_test_upload") == 0) {
        handle_http_test_upload(step_fn);
        return true;
    }

    if (strcmp(cmd, "print_stats") == 0) {
        handle_print_stats();
        return true;
    }

    return false;
}
