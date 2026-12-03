#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Compute required buffer size (including NUL terminator) for Base64 encoding `in_len` bytes. */
size_t svc_base64_encoded_size(size_t in_len);

/** Base64-encode `in[0..in_len)` into `out` (NUL-terminated). Returns encoded char length. */
size_t svc_base64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap);

/** URL percent-encode `src` into `dst` (NUL-terminated). Returns written length or 0 if truncated. */
size_t svc_url_encode(const char *src, char *dst, size_t dst_cap);

/** Standard IEEE 802.3 CRC32 (matches ORBM v1 trailer). */
uint32_t svc_crc32_update(uint32_t crc, const uint8_t *data, size_t len);
uint32_t svc_crc32(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
