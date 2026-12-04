#include "mock_orb_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MOCK_MAX_TX_FRAMES 512

struct orb_ws {
    orb_ws_event_cb_t on_event;
    void             *user_data;
    bool              connected;
    uint16_t          close_code;
};

static uint64_t  s_now_ms = 1000;
static orb_ws_t *s_active_ws = NULL;
static char      s_last_url[1024];

static char     *s_tx_texts[MOCK_MAX_TX_FRAMES];
static size_t    s_tx_count = 0;
static size_t    s_tx_bin_count = 0;
static size_t    s_tx_bin_bytes = 0;
static uint16_t  s_sent_close_code = 0;

void mock_ws_clear_tx(void)
{
    for (size_t i = 0; i < s_tx_count; i++) {
        free(s_tx_texts[i]);
        s_tx_texts[i] = NULL;
    }
    s_tx_count = 0;
    s_tx_bin_count = 0;
    s_tx_bin_bytes = 0;
}

void mock_net_reset(void)
{
    mock_ws_clear_tx();
    s_now_ms = 1000;
    s_active_ws = NULL;
    s_last_url[0] = '\0';
    s_sent_close_code = 0;
}

void mock_net_set_now_ms(uint64_t ms) { s_now_ms = ms; }
void mock_net_advance_ms(uint64_t delta_ms) { s_now_ms += delta_ms; }

const char *mock_ws_last_url(void) { return s_last_url; }
size_t      mock_ws_tx_count(void) { return s_tx_count; }
const char *mock_ws_tx_text(size_t index) { return (index < s_tx_count) ? s_tx_texts[index] : NULL; }
size_t      mock_ws_tx_bin_count(void) { return s_tx_bin_count; }
size_t      mock_ws_tx_bin_bytes(void) { return s_tx_bin_bytes; }
uint16_t    mock_ws_sent_close_code(void) { return s_sent_close_code; }

void mock_ws_emit_connected(void)
{
    if (!s_active_ws) return;
    s_active_ws->connected = true;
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
    s_active_ws->close_code = code;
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
void     orb_net_sleep_ms(uint32_t ms) { s_now_ms += ms; }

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
    ws->user_data = cfg->user_data;
    ws->connected = true;
    snprintf(s_last_url, sizeof(s_last_url), "%s", cfg->url);
    s_active_ws = ws;
    return ws;
}

int orb_ws_send_text(orb_ws_t *ws, const char *text, size_t len)
{
    if (!ws || !text) return ORB_NET_ERR_INVALID;
    if (s_tx_count < MOCK_MAX_TX_FRAMES) {
        char *copy = (char *)malloc(len + 1u);
        if (!copy) return ORB_NET_ERR_NOMEM;
        memcpy(copy, text, len);
        copy[len] = '\0';
        s_tx_texts[s_tx_count++] = copy;
    }
    return ORB_NET_OK;
}

int orb_ws_send_binary(orb_ws_t *ws, const uint8_t *data, size_t len)
{
    if (!ws || !data) return ORB_NET_ERR_INVALID;
    s_tx_bin_count++;
    s_tx_bin_bytes += len;
    return ORB_NET_OK;
}

int orb_ws_close(orb_ws_t *ws, uint16_t close_code, const char *reason)
{
    (void)reason;
    if (!ws) return ORB_NET_ERR_INVALID;
    s_sent_close_code = close_code;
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
