#pragma once

/**
 * @file orb_net_ws_host_test.h
 * @brief Host POSIX/pthread test shim for compiling and directly unit-testing
 *        firmware/components/orb_net/orb_net_ws.c on macOS/Linux.
 *
 * Included ONLY when ORB_NET_WS_HOST_TEST is defined by unit tests.
 * Never included in ESP-IDF firmware builds.
 */

#include "orb_platform_net.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Forward declarations for renamed orb_ws_* functions defined in orb_net_ws.c */
orb_ws_t *fw_orb_ws_connect(const orb_ws_config_t *cfg);
int       fw_orb_ws_send_text(orb_ws_t *ws, const char *text, size_t len);
int       fw_orb_ws_send_text_ex(orb_ws_t *ws, const char *text, size_t len, orb_ws_tx_class_t tx_class);
int       fw_orb_ws_send_binary(orb_ws_t *ws, const uint8_t *data, size_t len);
int       fw_orb_ws_send_binary_ex(orb_ws_t *ws, const uint8_t *data, size_t len, orb_ws_tx_class_t tx_class);
int       fw_orb_ws_close(orb_ws_t *ws, uint16_t close_code, const char *reason);
void      fw_orb_ws_destroy(orb_ws_t *ws);
bool      fw_orb_ws_is_connected(const orb_ws_t *ws);
uint16_t  fw_orb_ws_last_close_code(const orb_ws_t *ws);
bool      fw_orb_ws_get_tx_stats(const orb_ws_t *ws, orb_ws_tx_stats_t *out);

/* ---- Rename orb_ws_* symbols so host tests can link alongside mock_orb_net.c ---- */
#define orb_ws_connect         fw_orb_ws_connect
#define orb_ws_send_text       fw_orb_ws_send_text
#define orb_ws_send_text_ex    fw_orb_ws_send_text_ex
#define orb_ws_send_binary     fw_orb_ws_send_binary
#define orb_ws_send_binary_ex  fw_orb_ws_send_binary_ex
#define orb_ws_close           fw_orb_ws_close
#define orb_ws_destroy         fw_orb_ws_destroy
#define orb_ws_is_connected    fw_orb_ws_is_connected
#define orb_ws_last_close_code fw_orb_ws_last_close_code
#define orb_ws_get_tx_stats    fw_orb_ws_get_tx_stats
#define orb_net_sntp_sync      fw_orb_net_sntp_sync
#define orb_net_malloc         fw_orb_net_malloc
#define orb_net_calloc         fw_orb_net_calloc
#define orb_net_realloc        fw_orb_net_realloc
#define orb_net_free           fw_orb_net_free

/* ---- Trace & Fault-Injection Harness State ---- */

typedef enum {
    FW_WS_TRACE_CLOSE_ENTER = 1,
    FW_WS_TRACE_CLOSE_SENT,
    FW_WS_TRACE_CLOSE_TIMEOUT_FORCED,
    FW_WS_TRACE_CLOSE_EXIT,
    FW_WS_TRACE_TX_DONE_GIVE,
    FW_WS_TRACE_SDK_STOP_ENTER,
    FW_WS_TRACE_SDK_STOP_EXIT,
    FW_WS_TRACE_SDK_DESTROY,
    FW_WS_TRACE_WS_FREE,
} fw_ws_trace_ev_t;

#define FW_WS_TRACE_CAP 64
#define FW_WS_SENT_LOG_CAP 64

typedef struct {
    bool    binary;
    int     len;
    uint8_t first_byte;
} fw_ws_sent_rec_t;

typedef struct {
    /* Fault injection configuration */
    bool     hold_tx_gate;
    bool     hold_connect_gate;
    int      send_fail_next;
    int      send_return_zero_next;
    int      send_short_write_next;
    bool     close_fail_next;
    bool     close_timeout_no_closed_event;
    uint32_t close_send_delay_ms;
    uint32_t close_stopped_wait_delay_ms;
    bool     emit_late_rx_during_close;

    /* Observations */
    atomic_int      uaf_violations;
    atomic_int      tx_entered_send;
    atomic_int      tx_entered_close;
    atomic_uint     sent_text_count;
    atomic_uint     sent_bin_count;
    atomic_uint     close_timeout_ms_seen;
    atomic_uint     close_elapsed_ms;
    atomic_bool     close_forced_stop;

    /* Lifecycle ordering trace */
    pthread_mutex_t  trace_mu;
    fw_ws_trace_ev_t trace[FW_WS_TRACE_CAP];
    size_t           trace_len;
    fw_ws_sent_rec_t sent_log[FW_WS_SENT_LOG_CAP];
    size_t           sent_log_len;

    /* TX gate for deterministic FIFO saturation tests */
    pthread_mutex_t  gate_mu;
    pthread_cond_t   gate_cv;

    /* Pointer of the active orb_ws_t allocated by fw_orb_ws_connect */
    void            *tracked_ws_ptr;
    void            *tracked_tx_done_sem;
    bool             inited;
} fw_ws_harness_t;

static fw_ws_harness_t g_fw_ws;

static uint64_t fw_ws_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void fw_ws_sleep_ms(uint32_t ms)
{
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000U);
    req.tv_nsec = (long)((ms % 1000U) * 1000000L);
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {}
}

static void fw_ws_trace_push(fw_ws_trace_ev_t ev)
{
    pthread_mutex_lock(&g_fw_ws.trace_mu);
    if (g_fw_ws.trace_len < FW_WS_TRACE_CAP) {
        g_fw_ws.trace[g_fw_ws.trace_len++] = ev;
    }
    pthread_mutex_unlock(&g_fw_ws.trace_mu);
}

static inline int fw_ws_trace_index(fw_ws_trace_ev_t ev)
{
    int idx = -1;
    pthread_mutex_lock(&g_fw_ws.trace_mu);
    for (size_t i = 0; i < g_fw_ws.trace_len; i++) {
        if (g_fw_ws.trace[i] == ev) {
            idx = (int)i;
            break;
        }
    }
    pthread_mutex_unlock(&g_fw_ws.trace_mu);
    return idx;
}

static void fw_ws_harness_reset(void)
{
    if (!g_fw_ws.inited) {
        pthread_mutex_init(&g_fw_ws.trace_mu, NULL);
        pthread_mutex_init(&g_fw_ws.gate_mu, NULL);
        pthread_cond_init(&g_fw_ws.gate_cv, NULL);
        g_fw_ws.inited = true;
    }
    g_fw_ws.hold_tx_gate = false;
    g_fw_ws.hold_connect_gate = false;
    g_fw_ws.send_fail_next = 0;
    g_fw_ws.send_return_zero_next = 0;
    g_fw_ws.send_short_write_next = 0;
    g_fw_ws.close_fail_next = false;
    g_fw_ws.close_timeout_no_closed_event = false;
    g_fw_ws.close_send_delay_ms = 0;
    g_fw_ws.close_stopped_wait_delay_ms = 0;
    g_fw_ws.emit_late_rx_during_close = false;

    atomic_store(&g_fw_ws.uaf_violations, 0);
    atomic_store(&g_fw_ws.tx_entered_send, 0);
    atomic_store(&g_fw_ws.tx_entered_close, 0);
    atomic_store(&g_fw_ws.sent_text_count, 0);
    atomic_store(&g_fw_ws.sent_bin_count, 0);
    atomic_store(&g_fw_ws.close_timeout_ms_seen, 0);
    atomic_store(&g_fw_ws.close_elapsed_ms, 0);
    atomic_store(&g_fw_ws.close_forced_stop, false);

    pthread_mutex_lock(&g_fw_ws.trace_mu);
    g_fw_ws.trace_len = 0;
    g_fw_ws.sent_log_len = 0;
    pthread_mutex_unlock(&g_fw_ws.trace_mu);

    g_fw_ws.tracked_ws_ptr = NULL;
    g_fw_ws.tracked_tx_done_sem = NULL;
}

static void fw_ws_set_tx_gate(bool hold)
{
    pthread_mutex_lock(&g_fw_ws.gate_mu);
    g_fw_ws.hold_tx_gate = hold;
    if (!hold) {
        pthread_cond_broadcast(&g_fw_ws.gate_cv);
    }
    pthread_mutex_unlock(&g_fw_ws.gate_mu);
}

static inline void fw_ws_set_connect_gate(bool hold)
{
    pthread_mutex_lock(&g_fw_ws.gate_mu);
    g_fw_ws.hold_connect_gate = hold;
    if (!hold) {
        pthread_cond_broadcast(&g_fw_ws.gate_cv);
    }
    pthread_mutex_unlock(&g_fw_ws.gate_mu);
}

static void *fw_orb_net_malloc(size_t sz) { return malloc(sz ? sz : 1); }
static void *fw_orb_net_calloc(size_t n, size_t sz)
{
    return calloc(n ? n : 1, sz ? sz : 1);
}
static void *fw_orb_net_realloc(void *p, size_t sz) { return realloc(p, sz ? sz : 1); }
static void fw_orb_net_free(void *p)
{
    if (!p) return;
    if (p == g_fw_ws.tracked_ws_ptr) {
        fw_ws_trace_push(FW_WS_TRACE_WS_FREE);
        g_fw_ws.tracked_ws_ptr = NULL;
    }
    free(p);
}
static bool fw_orb_net_sntp_sync(uint32_t timeout_ms) { (void)timeout_ms; return true; }

/* ---- Minimal ESP-IDF / FreeRTOS Types & Primitives ---- */

typedef int esp_err_t;
#define ESP_OK   0
#define ESP_FAIL -1

typedef int      BaseType_t;
typedef uint32_t TickType_t;
#define pdPASS        1
#define pdTRUE        1
#define pdFALSE       0
#define portMAX_DELAY 0xFFFFFFFFU
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

#define ESP_LOGI(tag, fmt, ...) ((void)(tag))
#define ESP_LOGW(tag, fmt, ...) ((void)(tag))
#define ESP_LOGE(tag, fmt, ...) ((void)(tag))

typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *handler_args, esp_event_base_t base,
                                    int32_t event_id, void *event_data);

#define FW_SEM_MAGIC_LIVE 0x53454D31U
#define FW_SEM_MAGIC_DEAD 0xDEAD5E41U

typedef struct {
    uint32_t        magic;
    bool            is_mutex;
    int             count;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
} fw_sem_t;

typedef fw_sem_t *SemaphoreHandle_t;
typedef void     *TaskHandle_t;

static SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    fw_sem_t *s = (fw_sem_t *)calloc(1, sizeof(fw_sem_t));
    if (!s) return NULL;
    s->magic = FW_SEM_MAGIC_LIVE;
    s->is_mutex = true;
    s->count = 1;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    return s;
}

static SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    fw_sem_t *s = (fw_sem_t *)calloc(1, sizeof(fw_sem_t));
    if (!s) return NULL;
    s->magic = FW_SEM_MAGIC_LIVE;
    s->is_mutex = false;
    s->count = 0;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    /* Second binary semaphore created by orb_ws_connect is ws->tx_done */
    g_fw_ws.tracked_tx_done_sem = s;
    return s;
}

static BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    if (!s || s->magic != FW_SEM_MAGIC_LIVE) {
        atomic_fetch_add(&g_fw_ws.uaf_violations, 1);
        return pdFALSE;
    }
    pthread_mutex_lock(&s->mu);
    if (ticks == portMAX_DELAY) {
        while (s->count == 0) {
            pthread_cond_wait(&s->cv, &s->mu);
        }
        s->count--;
        pthread_mutex_unlock(&s->mu);
        return pdTRUE;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ticks / 1000U);
    ts.tv_nsec += (long)((ticks % 1000U) * 1000000L);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    while (s->count == 0) {
        int rc = pthread_cond_timedwait(&s->cv, &s->mu, &ts);
        if (rc == ETIMEDOUT) break;
    }
    BaseType_t ok = pdFALSE;
    if (s->count > 0) {
        s->count--;
        ok = pdTRUE;
    }
    pthread_mutex_unlock(&s->mu);
    return ok;
}

static BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    if (!s || s->magic != FW_SEM_MAGIC_LIVE) {
        atomic_fetch_add(&g_fw_ws.uaf_violations, 1);
        return pdFALSE;
    }
    if ((void *)s == g_fw_ws.tracked_tx_done_sem) {
        fw_ws_trace_push(FW_WS_TRACE_TX_DONE_GIVE);
    }
    pthread_mutex_lock(&s->mu);
    if (s->is_mutex) {
        s->count = 1;
    } else if (s->count == 0) {
        s->count = 1;
    }
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return pdTRUE;
}

static void vSemaphoreDelete(SemaphoreHandle_t s)
{
    if (!s) return;
    if (s->magic != FW_SEM_MAGIC_LIVE) {
        atomic_fetch_add(&g_fw_ws.uaf_violations, 1);
        return;
    }
    s->magic = FW_SEM_MAGIC_DEAD;
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

typedef struct {
    void (*fn)(void *);
    void *arg;
} fw_task_start_t;

static void *fw_task_trampoline(void *p)
{
    fw_task_start_t st = *(fw_task_start_t *)p;
    free(p);
    st.fn(st.arg);
    return NULL;
}

static BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name,
                                          uint32_t stack, void *arg,
                                          int prio, TaskHandle_t *out, int core)
{
    (void)name; (void)stack; (void)prio; (void)core;
    fw_task_start_t *st = (fw_task_start_t *)malloc(sizeof(fw_task_start_t));
    if (!st) return pdFALSE;
    st->fn = fn;
    st->arg = arg;

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&th, &attr, fw_task_trampoline, st);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(st);
        return pdFALSE;
    }
    if (out) *out = (TaskHandle_t)(uintptr_t)1;
    return pdPASS;
}

static void vTaskDelete(TaskHandle_t h)
{
    (void)h;
    pthread_exit(NULL);
}

/* ---- Minimal Mock esp_websocket_client Modeling esp_websocket_client.c:1535-1565 ---- */

static esp_err_t esp_crt_bundle_attach(void *conf) { (void)conf; return ESP_OK; }

typedef enum {
    WEBSOCKET_EVENT_ANY = -1,
    WEBSOCKET_EVENT_CONNECTED = 0,
    WEBSOCKET_EVENT_DISCONNECTED,
    WEBSOCKET_EVENT_DATA,
    WEBSOCKET_EVENT_ERROR,
    WEBSOCKET_EVENT_CLOSED,
    WEBSOCKET_EVENT_FINISH,
} esp_websocket_event_id_t;

typedef struct {
    const char *data_ptr;
    int         data_len;
    uint8_t     op_code;
    int         payload_len;
    int         payload_offset;
    bool        fin;
    int         close_status_code;
} esp_websocket_event_data_t;

typedef struct {
    const char *uri;
    const char *headers;
    esp_err_t (*crt_bundle_attach)(void *conf);
    int         network_timeout_ms;
    int         buffer_size;
    bool        task_core_id_set;
    int         task_core_id;
    int         task_prio;
    int         task_stack;
    bool        disable_auto_reconnect;
} esp_websocket_client_config_t;

#define FW_CLIENT_MAGIC_LIVE 0xC11E4701U
#define FW_CLIENT_MAGIC_DEAD 0xDEADC11EU

typedef struct fw_esp_ws_client {
    uint32_t            magic;
    pthread_mutex_t     mu;
    pthread_cond_t      cv;
    pthread_t           rx_thread;
    bool                rx_started;
    bool                run;
    bool                connected;
    bool                close_frame_sent;
    bool                requested_stop;
    bool                stopped_bit;
    esp_event_handler_t handler;
    void               *handler_arg;
} fw_esp_ws_client_t;

typedef fw_esp_ws_client_t *esp_websocket_client_handle_t;

static esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *cfg)
{
    (void)cfg;
    fw_esp_ws_client_t *c = (fw_esp_ws_client_t *)calloc(1, sizeof(fw_esp_ws_client_t));
    if (!c) return NULL;
    c->magic = FW_CLIENT_MAGIC_LIVE;
    c->stopped_bit = true;
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->cv, NULL);
    return c;
}

static esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t c,
                                               esp_websocket_event_id_t ev,
                                               esp_event_handler_t handler,
                                               void *arg)
{
    (void)ev;
    if (!c || c->magic != FW_CLIENT_MAGIC_LIVE) return ESP_FAIL;
    pthread_mutex_lock(&c->mu);
    c->handler = handler;
    c->handler_arg = arg;
    pthread_mutex_unlock(&c->mu);
    return ESP_OK;
}

static void *fw_rx_task_main(void *arg)
{
    fw_esp_ws_client_t *c = (fw_esp_ws_client_t *)arg;

    pthread_mutex_lock(&g_fw_ws.gate_mu);
    while (g_fw_ws.hold_connect_gate) {
        pthread_cond_wait(&g_fw_ws.gate_cv, &g_fw_ws.gate_mu);
    }
    pthread_mutex_unlock(&g_fw_ws.gate_mu);

    pthread_mutex_lock(&c->mu);
    if (!c->run || c->requested_stop) {
        c->connected = false;
        c->run = false;
        esp_event_handler_t h_early = c->handler;
        void *harg_early = c->handler_arg;
        pthread_mutex_unlock(&c->mu);
        if (h_early) {
            esp_websocket_event_data_t cd;
            memset(&cd, 0, sizeof(cd));
            cd.close_status_code = 0;
            h_early(harg_early, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_FINISH, &cd);
        }
        pthread_mutex_lock(&c->mu);
        c->stopped_bit = true;
        pthread_cond_broadcast(&c->cv);
        pthread_mutex_unlock(&c->mu);
        return NULL;
    }
    c->connected = true;
    esp_event_handler_t h = c->handler;
    void *harg = c->handler_arg;
    pthread_mutex_unlock(&c->mu);

    if (h) {
        h(harg, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_CONNECTED, NULL);
    }

    pthread_mutex_lock(&c->mu);
    while (c->run && !c->close_frame_sent && !c->requested_stop) {
        pthread_cond_wait(&c->cv, &c->mu);
    }
    bool was_close = c->close_frame_sent;
    pthread_mutex_unlock(&c->mu);

    if (was_close && g_fw_ws.close_stopped_wait_delay_ms > 0) {
        /* Simulate slow server TCP close / poll_connection_closed taking > 1s */
        uint32_t half = g_fw_ws.close_stopped_wait_delay_ms / 2U;
        fw_ws_sleep_ms(half);
        if (g_fw_ws.emit_late_rx_during_close && h) {
            const char *late = "{\"action\":\"late.rx.during.close\"}";
            esp_websocket_event_data_t d;
            memset(&d, 0, sizeof(d));
            d.data_ptr = late;
            d.data_len = (int)strlen(late);
            d.op_code = 0x01;
            d.payload_len = d.data_len;
            d.payload_offset = 0;
            d.fin = true;
            h(harg, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_DATA, &d);
        }
        fw_ws_sleep_ms(g_fw_ws.close_stopped_wait_delay_ms - half);
    }

    pthread_mutex_lock(&c->mu);
    bool was_forced = c->requested_stop;
    c->connected = false;
    c->run = false;
    pthread_mutex_unlock(&c->mu);

    if (h) {
        esp_websocket_event_data_t cd;
        memset(&cd, 0, sizeof(cd));
        bool emit_closed = was_close && !(was_forced && g_fw_ws.close_timeout_no_closed_event);
        cd.close_status_code = emit_closed ? 1000 : 0;
        if (emit_closed) {
            h(harg, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_CLOSED, &cd);
        }
        h(harg, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_FINISH, &cd);
    }

    pthread_mutex_lock(&c->mu);
    c->stopped_bit = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

static esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t c)
{
    if (!c || c->magic != FW_CLIENT_MAGIC_LIVE) return ESP_FAIL;
    pthread_mutex_lock(&c->mu);
    c->run = true;
    c->stopped_bit = false;
    c->close_frame_sent = false;
    c->requested_stop = false;
    pthread_mutex_unlock(&c->mu);
    if (pthread_create(&c->rx_thread, NULL, fw_rx_task_main, c) != 0) {
        return ESP_FAIL;
    }
    c->rx_started = true;
    return ESP_OK;
}

static bool esp_websocket_client_is_connected(esp_websocket_client_handle_t c)
{
    if (!c) return false;
    if (c->magic != FW_CLIENT_MAGIC_LIVE) {
        atomic_fetch_add(&g_fw_ws.uaf_violations, 1);
        return false;
    }
    pthread_mutex_lock(&c->mu);
    bool conn = c->connected;
    pthread_mutex_unlock(&c->mu);
    return conn;
}

static void fw_mock_abort_connection(esp_websocket_client_handle_t c)
{
    pthread_mutex_lock(&c->mu);
    bool was_conn = c->connected;
    c->connected = false;
    c->run = false;
    esp_event_handler_t h = c->handler;
    void *harg = c->handler_arg;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);

    if (was_conn && h) {
        esp_websocket_event_data_t cd;
        memset(&cd, 0, sizeof(cd));
        h(harg, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_DISCONNECTED, &cd);
    }
}

static int fw_mock_send_common(esp_websocket_client_handle_t c, const char *data, int len, bool binary)
{
    if (!c || c->magic != FW_CLIENT_MAGIC_LIVE) {
        atomic_fetch_add(&g_fw_ws.uaf_violations, 1);
        return -1;
    }
    atomic_fetch_add(&g_fw_ws.tx_entered_send, 1);

    pthread_mutex_lock(&g_fw_ws.gate_mu);
    while (g_fw_ws.hold_tx_gate) {
        pthread_cond_wait(&g_fw_ws.gate_cv, &g_fw_ws.gate_mu);
    }
    bool fail = false;
    bool ret_zero = false;
    bool short_write = false;
    if (g_fw_ws.send_fail_next > 0) {
        g_fw_ws.send_fail_next--;
        fail = true;
    } else if (g_fw_ws.send_return_zero_next > 0) {
        g_fw_ws.send_return_zero_next--;
        ret_zero = true;
    } else if (g_fw_ws.send_short_write_next > 0) {
        g_fw_ws.send_short_write_next--;
        short_write = true;
    }
    pthread_mutex_unlock(&g_fw_ws.gate_mu);

    if (fail) return -1;
    if (ret_zero) {
        /* Mirror esp_websocket_client.c:742-768: when wlen == 0 && need_write != 0,
         * SDK aborts the connection and returns 0. */
        if (len > 0) {
            fw_mock_abort_connection(c);
            return 0;
        }
        if (binary) atomic_fetch_add(&g_fw_ws.sent_bin_count, 1);
        else atomic_fetch_add(&g_fw_ws.sent_text_count, 1);
        return 0;
    }
    if (short_write && len > 1) {
        fw_mock_abort_connection(c);
        return len / 2;
    }
    pthread_mutex_lock(&g_fw_ws.trace_mu);
    if (g_fw_ws.sent_log_len < FW_WS_SENT_LOG_CAP) {
        g_fw_ws.sent_log[g_fw_ws.sent_log_len].binary = binary;
        g_fw_ws.sent_log[g_fw_ws.sent_log_len].len = len;
        g_fw_ws.sent_log[g_fw_ws.sent_log_len].first_byte = (data && len > 0) ? (uint8_t)data[0] : 0U;
        g_fw_ws.sent_log_len++;
    }
    pthread_mutex_unlock(&g_fw_ws.trace_mu);
    if (binary) atomic_fetch_add(&g_fw_ws.sent_bin_count, 1);
    else atomic_fetch_add(&g_fw_ws.sent_text_count, 1);
    return len;
}

static int esp_websocket_client_send_text(esp_websocket_client_handle_t c,
                                          const char *data, int len, TickType_t timeout)
{
    (void)timeout;
    return fw_mock_send_common(c, data, len, false);
}

static int esp_websocket_client_send_bin(esp_websocket_client_handle_t c,
                                         const char *data, int len, TickType_t timeout)
{
    (void)timeout;
    return fw_mock_send_common(c, data, len, true);
}

/* Faithfully mirrors esp_websocket_client.c:1535-1565:
 * 1) send_close with portMAX_DELAY (can take > 1s on slow network)
 * 2) wait up to `timeout` for STOPPED_BIT
 * 3) if timed out, set run=false + REQUESTED_STOP_BIT and wait portMAX_DELAY for STOPPED_BIT */
static esp_err_t esp_websocket_client_close_with_code(esp_websocket_client_handle_t c,
                                                      int code, const char *data, int len,
                                                      TickType_t timeout)
{
    (void)code; (void)data; (void)len;
    if (!c || c->magic != FW_CLIENT_MAGIC_LIVE) {
        atomic_fetch_add(&g_fw_ws.uaf_violations, 1);
        return ESP_FAIL;
    }

    uint64_t t0 = fw_ws_mono_ms();
    atomic_fetch_add(&g_fw_ws.tx_entered_close, 1);
    atomic_store(&g_fw_ws.close_timeout_ms_seen, (unsigned)timeout);
    fw_ws_trace_push(FW_WS_TRACE_CLOSE_ENTER);

    if (g_fw_ws.close_fail_next) {
        g_fw_ws.close_fail_next = false;
        fw_ws_trace_push(FW_WS_TRACE_CLOSE_EXIT);
        return ESP_FAIL;
    }

    /* Phase 1: send_close(..., portMAX_DELAY) */
    if (g_fw_ws.close_send_delay_ms > 0) {
        fw_ws_sleep_ms(g_fw_ws.close_send_delay_ms);
    }
    fw_ws_trace_push(FW_WS_TRACE_CLOSE_SENT);

    pthread_mutex_lock(&c->mu);
    c->close_frame_sent = true;
    pthread_cond_broadcast(&c->cv);

    /* Phase 2: wait up to `timeout` for STOPPED_BIT */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(timeout / 1000U);
    ts.tv_nsec += (long)((timeout % 1000U) * 1000000L);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    while (!c->stopped_bit) {
        int rc = pthread_cond_timedwait(&c->cv, &c->mu, &ts);
        if (rc == ETIMEDOUT) break;
    }

    /* Phase 3: if graceful close timed out, force stop and wait portMAX_DELAY for STOPPED_BIT */
    if (!c->stopped_bit) {
        atomic_store(&g_fw_ws.close_forced_stop, true);
        fw_ws_trace_push(FW_WS_TRACE_CLOSE_TIMEOUT_FORCED);
        c->run = false;
        c->requested_stop = true;
        pthread_cond_broadcast(&c->cv);
        while (!c->stopped_bit) {
            pthread_cond_wait(&c->cv, &c->mu);
        }
    }
    pthread_mutex_unlock(&c->mu);

    atomic_store(&g_fw_ws.close_elapsed_ms, (unsigned)(fw_ws_mono_ms() - t0));
    fw_ws_trace_push(FW_WS_TRACE_CLOSE_EXIT);
    return ESP_OK;
}

static esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t c)
{
    fw_ws_trace_push(FW_WS_TRACE_SDK_STOP_ENTER);
    if (!c || c->magic != FW_CLIENT_MAGIC_LIVE) {
        atomic_fetch_add(&g_fw_ws.uaf_violations, 1);
        return ESP_FAIL;
    }
    pthread_mutex_lock(&c->mu);
    c->run = false;
    c->requested_stop = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);

    if (c->rx_started) {
        pthread_join(c->rx_thread, NULL);
        c->rx_started = false;
    }
    fw_ws_trace_push(FW_WS_TRACE_SDK_STOP_EXIT);
    return ESP_OK;
}

static esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t c)
{
    fw_ws_trace_push(FW_WS_TRACE_SDK_DESTROY);
    if (!c || c->magic != FW_CLIENT_MAGIC_LIVE) {
        atomic_fetch_add(&g_fw_ws.uaf_violations, 1);
        return ESP_FAIL;
    }
    if (c->rx_started) {
        (void)esp_websocket_client_stop(c);
    }
    c->magic = FW_CLIENT_MAGIC_DEAD;
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->mu);
    free(c);
    return ESP_OK;
}
