#pragma once

#include "orb_platform_net.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file mock_orb_net.h
 * @brief Offline in-memory mock of orb_platform_net.h for pure C unit tests.
 *        Zero sockets, zero TLS, zero secrets.
 */

void     mock_net_reset(void);
void     mock_net_set_now_ms(uint64_t ms);
void     mock_net_advance_ms(uint64_t delta_ms);
void     mock_net_set_sleep_hook(void (*hook)(uint32_t ms, void *ud), void *ud);

/* Inspect captured WebSocket state & outbound frames */
const char       *mock_ws_last_url(void);
size_t            mock_ws_tx_count(void);
const char       *mock_ws_tx_text(size_t index);
orb_ws_tx_class_t mock_ws_tx_text_class(size_t index);
void              mock_ws_clear_tx(void);
size_t            mock_ws_tx_bin_count(void);
size_t            mock_ws_tx_bin_bytes(void);
uint16_t          mock_ws_sent_close_code(void);

/* Backpressure / FIFO / fault injection controls */
void   mock_ws_set_fail_next_text(int count, int rc);
void   mock_ws_set_fail_next_audio(int count, int rc);
void   mock_ws_set_fail_on_substring(const char *substr, int count, int rc);
void   mock_ws_set_sync_ctrl_write_fail_next(int count, int err_code);
void   mock_ws_enable_fifo_quota(bool enable, size_t max_items, size_t audio_max_items);
size_t mock_ws_fifo_drain(size_t max_items, bool simulate_write_fail);
size_t mock_ws_fifo_depth(void);
size_t mock_ws_fifo_audio_depth(void);

/* Inject inbound WebSocket events directly into the active client's callback */
void mock_ws_emit_connected(void);
void mock_ws_emit_text(const char *json, size_t len);
void mock_ws_emit_binary(const uint8_t *data, size_t len);
void mock_ws_emit_closed(uint16_t code, const char *reason);

#ifdef __cplusplus
}
#endif
