#include "svc_base64.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static const char s_b64_tbl[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t svc_base64_encoded_size(size_t in_len)
{
    return ((in_len + 2) / 3) * 4 + 1;
}

size_t svc_base64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap)
{
    if (!out || out_cap == 0) return 0;
    size_t need = svc_base64_encoded_size(in_len);
    if (out_cap < need) {
        out[0] = '\0';
        return 0;
    }

    size_t j = 0;
    for (size_t i = 0; i < in_len; i += 3) {
        uint32_t a = in[i];
        uint32_t b = (i + 1 < in_len) ? in[i + 1] : 0;
        uint32_t c = (i + 2 < in_len) ? in[i + 2] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;

        out[j++] = s_b64_tbl[(triple >> 18) & 0x3F];
        out[j++] = s_b64_tbl[(triple >> 12) & 0x3F];
        out[j++] = (i + 1 < in_len) ? s_b64_tbl[(triple >> 6) & 0x3F] : '=';
        out[j++] = (i + 2 < in_len) ? s_b64_tbl[triple & 0x3F] : '=';
    }
    out[j] = '\0';
    return j;
}

size_t svc_url_encode(const char *src, char *dst, size_t dst_cap)
{
    if (!src || !dst || dst_cap == 0) return 0;
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            if (o + 2 > dst_cap) {
                dst[0] = '\0';
                return 0;
            }
            dst[o++] = (char)c;
        } else {
            if (o + 4 > dst_cap) {
                dst[0] = '\0';
                return 0;
            }
            dst[o++] = '%';
            dst[o++] = hex[(c >> 4) & 0x0F];
            dst[o++] = hex[c & 0x0F];
        }
    }
    dst[o] = '\0';
    return o;
}

uint32_t svc_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    uint32_t c = crc ^ 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        c ^= data[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320U & (uint32_t)(-(int32_t)(c & 1U)));
        }
    }
    return c ^ 0xFFFFFFFFU;
}

uint32_t svc_crc32(const uint8_t *data, size_t len)
{
    return svc_crc32_update(0, data, len);
}
