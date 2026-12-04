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

/* Inspect captured WebSocket state & outbound frames */
const char *mock_ws_last_url(void);
size_t      mock_ws_tx_count(void);
const char *mock_ws_tx_text(size_t index);
void        mock_ws_clear_tx(void);
size_t      mock_ws_tx_bin_count(void);
size_t      mock_ws_tx_bin_bytes(void);
uint16_t    mock_ws_sent_close_code(void);

/* Inject inbound WebSocket events directly into the active client's callback */
void mock_ws_emit_connected(void);
void mock_ws_emit_text(const char *json, size_t len);
void mock_ws_emit_binary(const uint8_t *data, size_t len);
void mock_ws_emit_closed(uint16_t code, const char *reason);

#ifdef __cplusplus
}
#endif
