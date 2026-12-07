#include "orb_moss_subtitle.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Decode one UTF-8 codepoint from `p`. Advances `*next` by 1..4 bytes.
 * Returns 0 on NUL; returns 0xFFFD on malformed byte (advancing 1 byte). */
static uint32_t utf8_next(const char *p, const char **next)
{
    const unsigned char *s = (const unsigned char *)p;
    if (!s || s[0] == 0) {
        if (next) *next = p;
        return 0;
    }

    unsigned char c0 = s[0];
    if (c0 < 0x80U) {
        if (next) *next = p + 1;
        return (uint32_t)c0;
    }
    if ((c0 & 0xE0U) == 0xC0U && (s[1] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(c0 & 0x1FU) << 6) | (uint32_t)(s[1] & 0x3FU);
        if (cp >= 0x80U) {
            if (next) *next = p + 2;
            return cp;
        }
    } else if ((c0 & 0xF0U) == 0xE0U &&
               (s[1] & 0xC0U) == 0x80U &&
               (s[2] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(c0 & 0x0FU) << 12) |
                      ((uint32_t)(s[1] & 0x3FU) << 6) |
                      (uint32_t)(s[2] & 0x3FU);
        if (cp >= 0x800U && !(cp >= 0xD800U && cp <= 0xDFFFU)) {
            if (next) *next = p + 3;
            return cp;
        }
    } else if ((c0 & 0xF8U) == 0xF0U &&
               (s[1] & 0xC0U) == 0x80U &&
               (s[2] & 0xC0U) == 0x80U &&
               (s[3] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(c0 & 0x07U) << 18) |
                      ((uint32_t)(s[1] & 0x3FU) << 12) |
                      ((uint32_t)(s[2] & 0x3FU) << 6) |
                      (uint32_t)(s[3] & 0x3FU);
        if (cp >= 0x10000U && cp <= 0x10FFFFU) {
            if (next) *next = p + 4;
            return cp;
        }
    }

    if (next) *next = p + 1;
    return 0xFFFDU;
}

static bool is_variation_selector(uint32_t cp)
{
    return (cp == 0xFE0EU || cp == 0xFE0FU);
}

static bool is_skin_tone_modifier(uint32_t cp)
{
    return (cp >= 0x1F3FBU && cp <= 0x1F3FFU);
}

static bool is_regional_indicator(uint32_t cp)
{
    return (cp >= 0x1F1E6U && cp <= 0x1F1FFU);
}

static bool is_tag_char(uint32_t cp)
{
    return (cp >= 0xE0020U && cp <= 0xE007FU);
}

static bool is_keycap_base(uint32_t cp)
{
    return (cp >= '0' && cp <= '9') || cp == '#' || cp == '*';
}

/* Glyphs explicitly compiled into orb_font_ui_{20,26,36}.bin (tools/fonts/build_charset.py)
 * that sit inside BMP symbol ranges and must NEVER be stripped. */
static bool is_supported_font_symbol(uint32_t cp)
{
    switch (cp) {
        case 0x2605U: /* ★ */
        case 0x2606U: /* ☆ */
        case 0x2713U: /* ✓ */
        case 0x25A0U: /* ■ */
        case 0x25A1U: /* □ */
        case 0x25B2U: /* ▲ */
        case 0x25B3U: /* △ */
        case 0x25C6U: /* ◆ */
        case 0x25C7U: /* ◇ */
        case 0x25CBU: /* ○ */
        case 0x25CFU: /* ● */
        case 0x2190U: /* ← */
        case 0x2191U: /* ↑ */
        case 0x2192U: /* → */
        case 0x2193U: /* ↓ */
            return true;
        default:
            return false;
    }
}

/* Map common semantic emoji codepoints to supported glyphs present in orb_font_ui_{20,26,36}.bin */
static const char *map_emoji_to_supported_glyph(uint32_t cp)
{
    switch (cp) {
        case 0x2705U: /* White heavy check mark */
        case 0x2714U: /* Heavy check mark */
        case 0x2611U: /* Ballot box with check */
            return "✓";

        case 0x274CU: /* Cross mark */
        case 0x2716U: /* Heavy multiplication X */
        case 0x2717U: /* Ballot X (not in NotoSansSC binfont) */
        case 0x2718U: /* Heavy ballot X */
        case 0x2715U: /* Multiplication X */
        case 0x274EU: /* Negative squared cross mark */
            return "×";

        case 0x2B50U: /* White medium star */
        case 0x2728U: /* Sparkles */
        case 0x1F31FU: /* Glowing star */
        case 0x1F4ABU: /* Dizzy star */
            return "★";

        case 0x27A1U: /* Rightwards black arrow */
            return "→";
        case 0x2B05U: /* Leftwards black arrow */
            return "←";
        case 0x2B06U: /* Upwards black arrow */
            return "↑";
        case 0x2B07U: /* Downwards black arrow */
            return "↓";

        case 0x2757U: /* Heavy exclamation mark */
        case 0x2755U: /* White exclamation mark */
        case 0x26A0U: /* Warning sign */
            return "！";

        case 0x2753U: /* Black question mark ornament */
        case 0x2754U: /* White question mark ornament */
            return "？";

        case 0x203CU: /* Double exclamation mark */
            return "！！";

        case 0x2049U: /* Exclamation question mark */
            return "！？";

        default:
            return NULL;
    }
}

static bool is_emoji_base(uint32_t cp)
{
    if (is_supported_font_symbol(cp)) {
        return false;
    }
    if (cp >= 0x1F000U && cp <= 0x1FAFFU) return true; /* All supplementary emoji blocks */
    if (cp >= 0xE0000U && cp <= 0xE007FU) return true; /* Unicode tag sequences */
    if (cp >= 0x2600U  && cp <= 0x27BFU)  return true; /* Misc symbols & dingbats */
    if (cp >= 0x2300U  && cp <= 0x23FFU)  return true; /* Misc technical (watch, hourglass, etc.) */
    if (cp == 0x203CU  || cp == 0x2049U)  return true; /* !! / !? emoji */
    if (cp == 0x24C2U)                    return true; /* Circled M */
    if (cp == 0x25AAU  || cp == 0x25ABU || cp == 0x25B6U || cp == 0x25C0U ||
        (cp >= 0x25FBU && cp <= 0x25FEU)) return true; /* Play/stop/small squares */
    if (cp == 0x2934U  || cp == 0x2935U ||
        (cp >= 0x2B05U && cp <= 0x2B07U) ||
        cp == 0x2B1BU  || cp == 0x2B1CU || cp == 0x2B50U || cp == 0x2B55U) {
        return true;
    }
    if (cp == 0x3030U || cp == 0x303DU || cp == 0x3297U || cp == 0x3299U) {
        return true;
    }
    return false;
}

static bool is_stray_emoji_control(uint32_t cp)
{
    return is_variation_selector(cp) ||
           is_skin_tone_modifier(cp) ||
           cp == 0x200DU || /* ZWJ */
           cp == 0x20E3U || /* Combining enclosing keycap */
           is_tag_char(cp);
}

/* Consume trailing emoji grapheme extenders (VS, skin tone, keycap, tags)
 * and chained ZWJ sequences starting at `*pp`. Sets `*had_zwj` if ZWJ seen. */
static void consume_emoji_cluster_tail(const char **pp, bool *had_zwj)
{
    const char *p = *pp;
    while (*p != '\0') {
        const char *next = p;
        uint32_t cp = utf8_next(p, &next);
        if (is_variation_selector(cp) || is_skin_tone_modifier(cp) ||
            cp == 0x20E3U || is_tag_char(cp)) {
            p = next;
            continue;
        }
        if (cp == 0x200DU) { /* ZWJ: consume joiner + next joined component */
            if (had_zwj) *had_zwj = true;
            p = next;
            if (*p != '\0') {
                const char *after_joined = p;
                (void)utf8_next(p, &after_joined);
                p = after_joined;
                continue;
            }
            break;
        }
        break;
    }
    *pp = p;
}

static bool append_bytes(char *dst, size_t dst_cap, size_t *out_len,
                         const char *src, size_t n)
{
    if (n == 0) {
        return true;
    }
    if (*out_len + n >= dst_cap) {
        return false;
    }
    memcpy(dst + *out_len, src, n);
    *out_len += n;
    return true;
}

size_t orb_moss_sanitize_subtitle(const char *src, char *dst, size_t dst_cap)
{
    if (!dst || dst_cap == 0) return 0;
    dst[0] = '\0';
    if (!src || src[0] == '\0') return 0;

    size_t out_len = 0;
    bool stripped_any = false;
    bool last_was_stripped = false;

    const char *p = src;
    while (*p != '\0') {
        const char *next = p;
        uint32_t cp = utf8_next(p, &next);
        if (cp == 0) break;

        /* Drop malformed stray UTF-8 bytes so align & ticker always agree on codepoints */
        if (cp == 0xFFFDU && (size_t)(next - p) == 1U) {
            p = next;
            stripped_any = true;
            continue;
        }

        /* 1. Keycap sequence: [0-9#*] + optional FE0F + 20E3 -> emit base ASCII char */
        if (is_keycap_base(cp)) {
            const char *q = next;
            const char *q2 = q;
            uint32_t c1 = utf8_next(q, &q2);
            if (is_variation_selector(c1)) {
                q = q2;
                c1 = utf8_next(q, &q2);
            }
            if (c1 == 0x20E3U) {
                char ch = (char)cp;
                if (!append_bytes(dst, dst_cap, &out_len, &ch, 1)) {
                    break;
                }
                p = q2;
                last_was_stripped = false;
                continue;
            }
        }

        /* 2. Regional-indicator flag pair (e.g. 🇨🇳) -> consume whole pair and strip */
        if (is_regional_indicator(cp)) {
            const char *q = next;
            uint32_t c2 = utf8_next(q, &q);
            if (is_regional_indicator(c2)) {
                p = q;
            } else {
                p = next;
            }
            stripped_any = true;
            last_was_stripped = true;
            continue;
        }

        /* 3. Emoji base + full grapheme cluster (VS, skin tone, tags, ZWJ chains) */
        if (is_emoji_base(cp)) {
            bool had_zwj = false;
            p = next;
            consume_emoji_cluster_tail(&p, &had_zwj);

            const char *mapped = had_zwj ? NULL : map_emoji_to_supported_glyph(cp);
            if (mapped) {
                if (!append_bytes(dst, dst_cap, &out_len, mapped, strlen(mapped))) {
                    break;
                }
                last_was_stripped = false;
            } else {
                stripped_any = true;
                last_was_stripped = true;
            }
            continue;
        }

        /* 4. Standalone variation selector / ZWJ / skin-tone / tag / keycap combiner */
        if (is_stray_emoji_control(cp)) {
            p = next;
            stripped_any = true;
            continue;
        }

        /* Normalize CR/LF to single ASCII space (strictly single-line, matching ticker) */
        if (cp == '\r' || cp == '\n') {
            cp = ' ';
        }

        /* 5. Collapse duplicate ASCII space left behind right after stripping an emoji */
        if (cp == ' ' && last_was_stripped) {
            if (out_len == 0 || dst[out_len - 1] == ' ') {
                p = next;
                continue;
            }
        }

        /* 6. Normal character: copy UTF-8 bytes verbatim (or normalized space); stop cleanly at boundary */
        if (cp == ' ') {
            char sp = ' ';
            if (!append_bytes(dst, dst_cap, &out_len, &sp, 1)) {
                break;
            }
        } else {
            size_t clen = (size_t)(next - p);
            if (!append_bytes(dst, dst_cap, &out_len, p, clen)) {
                break;
            }
        }
        p = next;
        last_was_stripped = false;

        /* Consume any trailing variation selector attached to a normal glyph (e.g. ©️, ★️) */
        const char *vs_next = p;
        uint32_t vs_cp = utf8_next(p, &vs_next);
        if (is_variation_selector(vs_cp)) {
            p = vs_next;
        }
    }

    /* Trim trailing spaces introduced by stripping trailing emojis */
    if (stripped_any) {
        while (out_len > 0 && dst[out_len - 1] == ' ') {
            out_len--;
        }
    }

    dst[out_len] = '\0';
    return out_len;
}
