#include "mock_orb_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MOCK_MAX_TX_FRAMES 512
#define MOCK_MAX_FIFO      64

typedef struct {
    orb_ws_tx_class_t tx_class;
    bool              binary;
    size_t            len;
} mock_fifo_item_t;

struct orb_ws {
    orb_ws_event_cb_t     on_event;
    orb_ws_tx_result_cb_t on_tx_result;
    void                 *user_data;
    bool                  connected;
    bool                  closing;
    uint16_t              close_code;
    orb_ws_tx_stats_t     tx_stats;
};

static uint64_t  s_now_ms = 1000;
static void (*s_sleep_hook)(uint32_t ms, void *ud) = NULL;
static void *s_sleep_hook_ud = NULL;
static orb_ws_t *s_active_ws = NULL;
static char      s_last_url[1024];

static char             *s_tx_texts[MOCK_MAX_TX_FRAMES];
static orb_ws_tx_class_t s_tx_text_classes[MOCK_MAX_TX_FRAMES];
static size_t            s_tx_count = 0;
static size_t            s_tx_bin_count = 0;
static size_t            s_tx_bin_bytes = 0;
static uint16_t          s_sent_close_code = 0;

/* Fault injection & optional bounded FIFO simulation */
static int  s_fail_text_count = 0;
static int  s_fail_text_rc = ORB_NET_OK;
static int  s_fail_audio_count = 0;
static int  s_fail_audio_rc = ORB_NET_OK;
static char s_fail_substr[64];
static int  s_fail_substr_count = 0;
static int  s_fail_substr_rc = ORB_NET_OK;
static int  s_sync_ctrl_fail_count = 0;
static int  s_sync_ctrl_fail_err = ORB_NET_ERR_IO;

static bool             s_fifo_enabled = false;
static size_t           s_fifo_max_items = 48;
static size_t           s_fifo_audio_max_items = 32;
static mock_fifo_item_t s_fifo[MOCK_MAX_FIFO];
static size_t           s_fifo_head = 0;
static size_t           s_fifo_count = 0;
static size_t           s_fifo_audio_count = 0;
static int              s_rt_ps_refs = 0;

void mock_ws_clear_tx(void)
{
    for (size_t i = 0; i < s_tx_count; i++) {
        free(s_tx_texts[i]);
        s_tx_texts[i] = NULL;
        s_tx_text_classes[i] = ORB_WS_TX_CONTROL;
    }
    s_tx_count = 0;
    s_tx_bin_count = 0;
    s_tx_bin_bytes = 0;
}

void mock_net_reset(void)
{
    mock_ws_clear_tx();
    s_now_ms = 1000;
    s_sleep_hook = NULL;
    s_sleep_hook_ud = NULL;
    s_active_ws = NULL;
    s_last_url[0] = '\0';
    s_sent_close_code = 0;

    s_fail_text_count = 0;
    s_fail_text_rc = ORB_NET_OK;
    s_fail_audio_count = 0;
    s_fail_audio_rc = ORB_NET_OK;
    s_fail_substr[0] = '\0';
    s_fail_substr_count = 0;
    s_fail_substr_rc = ORB_NET_OK;
    s_sync_ctrl_fail_count = 0;
    s_sync_ctrl_fail_err = ORB_NET_ERR_IO;

    s_fifo_enabled = false;
    s_rt_ps_refs = 0;
    s_fifo_max_items = 48;
    s_fifo_audio_max_items = 32;
    s_fifo_head = 0;
    s_fifo_count = 0;
    s_fifo_audio_count = 0;
}

void mock_net_set_now_ms(uint64_t ms) { s_now_ms = ms; }
void mock_net_advance_ms(uint64_t delta_ms) { s_now_ms += delta_ms; }
void mock_net_set_sleep_hook(void (*hook)(uint32_t ms, void *ud), void *ud)
{
    s_sleep_hook = hook;
    s_sleep_hook_ud = ud;
}

const char       *mock_ws_last_url(void) { return s_last_url; }
size_t            mock_ws_tx_count(void) { return s_tx_count; }
const char       *mock_ws_tx_text(size_t index) { return (index < s_tx_count) ? s_tx_texts[index] : NULL; }
orb_ws_tx_class_t mock_ws_tx_text_class(size_t index) { return (index < s_tx_count) ? s_tx_text_classes[index] : ORB_WS_TX_CONTROL; }
size_t            mock_ws_tx_bin_count(void) { return s_tx_bin_count; }
size_t            mock_ws_tx_bin_bytes(void) { return s_tx_bin_bytes; }
uint16_t          mock_ws_sent_close_code(void) { return s_sent_close_code; }

void mock_ws_set_fail_next_text(int count, int rc)
{
    s_fail_text_count = count;
    s_fail_text_rc = rc;
}

void mock_ws_set_fail_next_audio(int count, int rc)
{
    s_fail_audio_count = count;
    s_fail_audio_rc = rc;
}

void mock_ws_set_fail_on_substring(const char *substr, int count, int rc)
{
    snprintf(s_fail_substr, sizeof(s_fail_substr), "%s", substr ? substr : "");
    s_fail_substr_count = count;
    s_fail_substr_rc = rc;
}

void mock_ws_set_sync_ctrl_write_fail_next(int count, int err_code)
{
    s_sync_ctrl_fail_count = count;
    s_sync_ctrl_fail_err = err_code ? err_code : ORB_NET_ERR_IO;
}

void mock_ws_enable_fifo_quota(bool enable, size_t max_items, size_t audio_max_items)
{
    s_fifo_enabled = enable;
    s_fifo_max_items = (max_items > 0 && max_items <= MOCK_MAX_FIFO) ? max_items : 48;
    s_fifo_audio_max_items = (audio_max_items <= s_fifo_max_items) ? audio_max_items : s_fifo_max_items;
    s_fifo_head = 0;
    s_fifo_count = 0;
    s_fifo_audio_count = 0;
}

size_t mock_ws_fifo_depth(void) { return s_fifo_count; }
size_t mock_ws_fifo_audio_depth(void) { return s_fifo_audio_count; }

size_t mock_ws_fifo_drain(size_t max_items, bool simulate_write_fail)
{
    size_t drained = 0;
    while (drained < max_items && s_fifo_count > 0) {
        mock_fifo_item_t it = s_fifo[s_fifo_head];
        s_fifo_head = (s_fifo_head + 1U) % MOCK_MAX_FIFO;
        s_fifo_count--;
        if (it.tx_class == ORB_WS_TX_AUDIO && s_fifo_audio_count > 0) {
            s_fifo_audio_count--;
        }
        if (s_active_ws) {
            if (simulate_write_fail) {
                if (it.tx_class == ORB_WS_TX_AUDIO) s_active_ws->tx_stats.failed_audio++;
                else s_active_ws->tx_stats.failed_control++;
            } else {
                if (it.tx_class == ORB_WS_TX_AUDIO) s_active_ws->tx_stats.sent_audio++;
                else s_active_ws->tx_stats.sent_control++;
            }
            if (s_active_ws->on_tx_result) {
                orb_ws_tx_result_t res = {
                    .tx_class = it.tx_class,
                    .binary = it.binary,
                    .len = it.len,
                    .outcome = simulate_write_fail ? ORB_WS_TX_OUTCOME_FAILED : ORB_WS_TX_OUTCOME_SENT,
                    .err_code = simulate_write_fail ? ORB_NET_ERR_IO : ORB_NET_OK,
                };
                s_active_ws->on_tx_result(s_active_ws, &res, s_active_ws->user_data);
            }
        }
        drained++;
    }
    return drained;
}

void mock_ws_emit_connected(void)
{
    if (!s_active_ws) return;
    s_active_ws->connected = true;
    s_active_ws->closing = false;
    orb_ws_event_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = ORB_WS_EVT_CONNECTED;
    if (s_active_ws->on_event) {
        s_active_ws->on_event(s_active_ws, &evt, s_active_ws->user_data);
    }
}

void mock_ws_emit_text(const char *json, size_t len)
{
    if (!s_active_ws || !json) return;
    orb_ws_event_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = ORB_WS_EVT_TEXT;
    evt.data = (const uint8_t *)json;
    evt.len = len;
    if (s_active_ws->on_event) {
        s_active_ws->on_event(s_active_ws, &evt, s_active_ws->user_data);
    }
}

void mock_ws_emit_binary(const uint8_t *data, size_t len)
{
    if (!s_active_ws || !data) return;
    orb_ws_event_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = ORB_WS_EVT_BINARY;
    evt.data = data;
    evt.len = len;
    if (s_active_ws->on_event) {
        s_active_ws->on_event(s_active_ws, &evt, s_active_ws->user_data);
    }
}

void mock_ws_emit_closed(uint16_t code, const char *reason)
{
    if (!s_active_ws) return;
    s_active_ws->connected = false;
    s_active_ws->closing = false;
    s_active_ws->close_code = code;

    /* Drop any pending FIFO entries on close and notify on_tx_result */
    while (s_fifo_count > 0) {
        mock_fifo_item_t it = s_fifo[s_fifo_head];
        s_fifo_head = (s_fifo_head + 1U) % MOCK_MAX_FIFO;
        s_fifo_count--;
        if (it.tx_class == ORB_WS_TX_AUDIO && s_fifo_audio_count > 0) {
            s_fifo_audio_count--;
        }
        s_active_ws->tx_stats.dropped_on_close++;
        if (s_active_ws->on_tx_result) {
            orb_ws_tx_result_t res = {
                .tx_class = it.tx_class,
                .binary = it.binary,
                .len = it.len,
                .outcome = ORB_WS_TX_OUTCOME_DROPPED,
                .err_code = ORB_NET_ERR_CLOSED,
            };
            s_active_ws->on_tx_result(s_active_ws, &res, s_active_ws->user_data);
        }
    }

    orb_ws_event_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = ORB_WS_EVT_CLOSED;
    evt.close_code = code;
    evt.close_reason = reason ? reason : "";
    if (s_active_ws->on_event) {
        s_active_ws->on_event(s_active_ws, &evt, s_active_ws->user_data);
    }
}

/* ---- orb_platform_net.h implementation ---- */

void *orb_net_malloc(size_t size) { return malloc(size); }
void *orb_net_calloc(size_t nmemb, size_t size) { return calloc(nmemb, size); }
void *orb_net_realloc(void *ptr, size_t size) { return realloc(ptr, size); }
void  orb_net_free(void *ptr) { free(ptr); }

uint64_t orb_net_now_ms(void) { return s_now_ms; }
void     orb_net_sleep_ms(uint32_t ms)
{
    s_now_ms += ms;
    if (s_sleep_hook) {
        s_sleep_hook(ms, s_sleep_hook_ud);
    }
}

bool orb_net_get_api_key(char *buf, size_t buf_size)
{
    if (!buf || buf_size == 0) return false;
    snprintf(buf, buf_size, "offline-unit-test-key");
    return true;
}

orb_ws_t *orb_ws_connect(const orb_ws_config_t *cfg)
{
    if (!cfg || !cfg->url) return NULL;
    orb_ws_t *ws = (orb_ws_t *)calloc(1, sizeof(orb_ws_t));
    if (!ws) return NULL;
    ws->on_event = cfg->on_event;
    ws->on_tx_result = cfg->on_tx_result;
    ws->user_data = cfg->user_data;
    ws->connected = true;
    snprintf(s_last_url, sizeof(s_last_url), "%s", cfg->url);
    s_active_ws = ws;
    return ws;
}

static int mock_ws_admit(orb_ws_t *ws, size_t len, bool binary, orb_ws_tx_class_t tx_class)
{
    if (!ws->connected || ws->closing) {
        ws->tx_stats.rejected_closed++;
        return ORB_NET_ERR_CLOSED;
    }
    if (tx_class == ORB_WS_TX_AUDIO && s_fail_audio_count > 0) {
        s_fail_audio_count--;
        if (s_fail_audio_rc == ORB_NET_ERR_QUEUE_FULL) ws->tx_stats.rejected_queue_full++;
        else if (s_fail_audio_rc == ORB_NET_ERR_CLOSED) ws->tx_stats.rejected_closed++;
        return s_fail_audio_rc;
    }
    if (s_fifo_enabled) {
        if (tx_class == ORB_WS_TX_AUDIO) {
            if (s_fifo_count >= s_fifo_max_items || s_fifo_audio_count >= s_fifo_audio_max_items) {
                ws->tx_stats.rejected_queue_full++;
                return ORB_NET_ERR_QUEUE_FULL;
            }
        } else {
            if (s_fifo_count >= s_fifo_max_items) {
                ws->tx_stats.rejected_queue_full++;
                return ORB_NET_ERR_QUEUE_FULL;
            }
        }
        size_t tail = (s_fifo_head + s_fifo_count) % MOCK_MAX_FIFO;
        s_fifo[tail].tx_class = tx_class;
        s_fifo[tail].binary = binary;
        s_fifo[tail].len = len;
        s_fifo_count++;
        if (tx_class == ORB_WS_TX_AUDIO) s_fifo_audio_count++;
    }
    bool sync_ctrl_fail = (!s_fifo_enabled && tx_class == ORB_WS_TX_CONTROL && s_sync_ctrl_fail_count > 0);
    if (sync_ctrl_fail) {
        s_sync_ctrl_fail_count--;
    }
    if (tx_class == ORB_WS_TX_AUDIO) {
        ws->tx_stats.enqueued_audio++;
        if (!s_fifo_enabled) ws->tx_stats.sent_audio++;
    } else {
        ws->tx_stats.enqueued_control++;
        if (!s_fifo_enabled) {
            if (sync_ctrl_fail) ws->tx_stats.failed_control++;
            else ws->tx_stats.sent_control++;
        }
    }
    if (!s_fifo_enabled && ws->on_tx_result) {
        orb_ws_tx_result_t res = {
            .tx_class = tx_class,
            .binary = binary,
            .len = len,
            .outcome = sync_ctrl_fail ? ORB_WS_TX_OUTCOME_FAILED : ORB_WS_TX_OUTCOME_SENT,
            .err_code = sync_ctrl_fail ? s_sync_ctrl_fail_err : ORB_NET_OK,
        };
        ws->on_tx_result(ws, &res, ws->user_data);
    }
    return ORB_NET_OK;
}

int orb_ws_send_text_ex(orb_ws_t *ws, const char *text, size_t len, orb_ws_tx_class_t tx_class)
{
    if (!ws || !text) return ORB_NET_ERR_INVALID;

    if (s_fail_substr[0] && s_fail_substr_count > 0) {
        char *tmp = (char *)malloc(len + 1u);
        if (tmp) {
            memcpy(tmp, text, len);
            tmp[len] = '\0';
            bool match = (strstr(tmp, s_fail_substr) != NULL);
            free(tmp);
            if (match) {
                s_fail_substr_count--;
                if (s_fail_substr_rc == ORB_NET_ERR_QUEUE_FULL) ws->tx_stats.rejected_queue_full++;
                else if (s_fail_substr_rc == ORB_NET_ERR_CLOSED) ws->tx_stats.rejected_closed++;
                return s_fail_substr_rc;
            }
        }
    }

    if (tx_class == ORB_WS_TX_CONTROL && s_fail_text_count > 0) {
        s_fail_text_count--;
        if (s_fail_text_rc == ORB_NET_ERR_QUEUE_FULL) ws->tx_stats.rejected_queue_full++;
        else if (s_fail_text_rc == ORB_NET_ERR_CLOSED) ws->tx_stats.rejected_closed++;
        return s_fail_text_rc;
    }

    int rc = mock_ws_admit(ws, len, false, tx_class);
    if (rc != ORB_NET_OK) return rc;

    if (s_tx_count < MOCK_MAX_TX_FRAMES) {
        char *copy = (char *)malloc(len + 1u);
        if (!copy) return ORB_NET_ERR_NOMEM;
        memcpy(copy, text, len);
        copy[len] = '\0';
        s_tx_texts[s_tx_count] = copy;
        s_tx_text_classes[s_tx_count] = tx_class;
        s_tx_count++;
    }
    return ORB_NET_OK;
}

int orb_ws_send_binary_ex(orb_ws_t *ws, const uint8_t *data, size_t len, orb_ws_tx_class_t tx_class)
{
    if (!ws || (!data && len > 0)) return ORB_NET_ERR_INVALID;
    int rc = mock_ws_admit(ws, len, true, tx_class);
    if (rc != ORB_NET_OK) return rc;
    s_tx_bin_count++;
    s_tx_bin_bytes += len;
    return ORB_NET_OK;
}

int orb_ws_send_text(orb_ws_t *ws, const char *text, size_t len)
{
    return orb_ws_send_text_ex(ws, text, len, ORB_WS_TX_CONTROL);
}

int orb_ws_send_binary(orb_ws_t *ws, const uint8_t *data, size_t len)
{
    return orb_ws_send_binary_ex(ws, data, len, ORB_WS_TX_AUDIO);
}

int orb_ws_close(orb_ws_t *ws, uint16_t close_code, const char *reason)
{
    (void)reason;
    if (!ws) return ORB_NET_ERR_INVALID;
    if (!ws->connected || ws->closing) return ORB_NET_ERR_CLOSED;
    s_sent_close_code = close_code;
    ws->closing = true;
    ws->connected = false;
    ws->close_code = close_code;
    return ORB_NET_OK;
}

void orb_ws_destroy(orb_ws_t *ws)
{
    if (!ws) return;
    if (s_active_ws == ws) s_active_ws = NULL;
    free(ws);
}

bool orb_ws_is_connected(const orb_ws_t *ws)
{
    return ws && ws->connected;
}

uint16_t orb_ws_last_close_code(const orb_ws_t *ws)
{
    return ws ? ws->close_code : 0;
}

bool orb_ws_get_tx_stats(const orb_ws_t *ws, orb_ws_tx_stats_t *out)
{
    if (!ws || !out) return false;
    *out = ws->tx_stats;
    return true;
}

void orb_net_set_realtime_ps(bool enable)
{
    if (enable) {
        s_rt_ps_refs++;
    } else if (s_rt_ps_refs > 0) {
        s_rt_ps_refs--;
    }
}

bool orb_net_is_realtime_ps_active(void)
{
    return s_rt_ps_refs > 0;
}
