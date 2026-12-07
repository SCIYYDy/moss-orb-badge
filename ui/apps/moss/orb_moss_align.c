#include "orb_moss_align.h"

#include <stdio.h>
#include <string.h>

#define ALIGN_EPS          1e-4f
#define ALIGN_BLEND_WIN_MS 1000.0f

static uint32_t utf8_decode_next(const char *p, const char **next)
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

static bool run_id_matches(const orb_moss_align_t *a, const char *run_id)
{
    if (!a || !a->active) return false;
    if (!run_id || run_id[0] == '\0' || a->run_id[0] == '\0') return true;
    return (strcmp(a->run_id, run_id) == 0);
}

static size_t weight_to_char_idx(const orb_moss_align_t *a, float w)
{
    if (!a || a->char_count == 0) return 0;
    if (w <= ALIGN_EPS) return 0;
    if (w >= a->total_w - ALIGN_EPS) return a->char_count;

    /* Reveal every character whose cumulative start weight is strictly below `w`,
     * so the newest visible character is the one currently being spoken. */
    size_t idx = 0;
    for (size_t i = 1; i <= a->char_count; i++) {
        if (a->cum_w[i - 1U] < w - ALIGN_EPS) {
            idx = i;
        } else {
            break;
        }
    }
    return idx;
}

static void compact_anchors(orb_moss_align_t *a)
{
    if (a->anchor_count < ORB_MOSS_ALIGN_MAX_ANCHORS) return;
    /* Keep anchor 0 and downsample interior anchors by 2x to retain full timeline span */
    size_t dst = 1U;
    for (size_t i = 2U; i + 1U < a->anchor_count; i += 2U) {
        a->anchors[dst++] = a->anchors[i];
    }
    a->anchors[dst++] = a->anchors[a->anchor_count - 1U];
    a->anchor_count = dst;
}

static void maybe_update_session_rate(orb_moss_align_t *a)
{
    if (!a || !a->active || a->frozen || a->rate_updated_for_run) return;
    if (!a->audio_done || !a->text_done) return;
    if (a->total_audio_ms < ORB_MOSS_ALIGN_MIN_RATE_SAMPLE_MS || a->total_w < 4.0f) {
        return;
    }

    float observed = a->total_w / ((float)a->total_audio_ms * 0.001f);
    if (observed < ORB_MOSS_ALIGN_MIN_RATE_WPS) {
        observed = ORB_MOSS_ALIGN_MIN_RATE_WPS;
    }
    if (observed > ORB_MOSS_ALIGN_MAX_EST_RATE_WPS) {
        observed = ORB_MOSS_ALIGN_MAX_EST_RATE_WPS;
    }

    float cur = a->rate_inited ? a->rate_wps : ORB_MOSS_ALIGN_DEFAULT_RATE_WPS;
    a->rate_wps = (1.0f - ORB_MOSS_ALIGN_RATE_EMA_ALPHA) * cur
                + ORB_MOSS_ALIGN_RATE_EMA_ALPHA * observed;
    a->rate_inited          = true;
    a->rate_updated_for_run = true;
}

float orb_moss_align_get_rate_wps(const orb_moss_align_t *a)
{
    if (!a || !a->rate_inited) {
        return ORB_MOSS_ALIGN_DEFAULT_RATE_WPS;
    }
    return a->rate_wps;
}

float orb_moss_align_codepoint_weight(uint32_t cp)
{
    /* Whitespace: 0 */
    if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' ||
        cp == 0x00A0U || cp == 0x3000U) {
        return 0.0f;
    }

    /* Sentence-ending punctuation (strong pause): 2.5 */
    if (cp == 0x3002U || /* 。 */
        cp == 0xFF1FU || /* ？ */
        cp == 0xFF01U || /* ！ */
        cp == '.' || cp == '?' || cp == '!' ||
        cp == 0x2026U) { /* … */
        return 2.5f;
    }

    /* Clause punctuation (medium pause): 1.5 */
    if (cp == 0xFF0CU || /* ， */
        cp == 0x3001U || /* 、 */
        cp == ',' ||
        cp == 0xFF1AU || /* ： */
        cp == ':' ||
        cp == 0xFF1BU || /* ； */
        cp == ';') {
        return 1.5f;
    }

    /* Digits: 0.6 per digit */
    if ((cp >= '0' && cp <= '9') || (cp >= 0xFF10U && cp <= 0xFF19U)) {
        return 0.6f;
    }

    /* Latin letters: 1.0 per 3 letters */
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
        (cp >= 0xFF21U && cp <= 0xFF3AU) || (cp >= 0xFF41U && cp <= 0xFF5AU)) {
        return 1.0f / 3.0f;
    }

    /* Lightweight brackets, quotes, dashes: small weight */
    if (cp == '"' || cp == '\'' || cp == '(' || cp == ')' ||
        cp == '[' || cp == ']' || cp == '{' || cp == '}' ||
        cp == '-' || cp == '_' || cp == '/' || cp == '~' ||
        (cp >= 0x2013U && cp <= 0x201FU) ||
        (cp >= 0x3008U && cp <= 0x3011U) ||
        cp == 0xFF08U || cp == 0xFF09U || cp == 0x00B7U) {
        return 0.2f;
    }

    /* CJK ideographs and other spoken characters: 1.0 */
    return 1.0f;
}

float orb_moss_align_measure_text(const char *utf8_text, size_t *out_chars)
{
    size_t count = 0;
    float total = 0.0f;
    const char *p = utf8_text;
    while (p && *p != '\0') {
        const char *next = p;
        uint32_t cp = utf8_decode_next(p, &next);
        if (cp == 0) break;
        total += orb_moss_align_codepoint_weight(cp);
        count++;
        p = next;
    }
    if (out_chars) *out_chars = count;
    return total;
}

void orb_moss_align_reset(orb_moss_align_t *a)
{
    if (!a) return;
    memset(a, 0, sizeof(*a));
    a->rate_wps    = ORB_MOSS_ALIGN_DEFAULT_RATE_WPS;
    a->rate_inited = true;
}

void orb_moss_align_start_run(orb_moss_align_t *a, const char *run_id)
{
    if (!a) return;
    float saved_rate = a->rate_inited ? a->rate_wps : ORB_MOSS_ALIGN_DEFAULT_RATE_WPS;
    memset(a, 0, sizeof(*a));
    a->rate_wps    = saved_rate;
    a->rate_inited = true;
    a->active      = true;
    if (run_id && run_id[0] != '\0') {
        snprintf(a->run_id, sizeof(a->run_id), "%s", run_id);
    }
    a->anchors[0].audio_ms = 0;
    a->anchors[0].w_text   = 0.0f;
    a->anchor_count        = 1U;
}

void orb_moss_align_on_audio_chunk(orb_moss_align_t *a, const char *run_id,
                                   uint32_t duration_ms)
{
    if (!a || duration_ms == 0) return;
    if (!a->active) {
        orb_moss_align_start_run(a, run_id);
    } else if (!run_id_matches(a, run_id)) {
        return;
    }
    if (a->frozen) return;
    a->recv_audio_ms += duration_ms;
}

void orb_moss_align_on_audio_done(orb_moss_align_t *a, const char *run_id)
{
    if (!a || !run_id_matches(a, run_id)) return;
    a->audio_done     = true;
    a->total_audio_ms = a->recv_audio_ms;
    if (!a->has_played_at_audio_done) {
        a->played_at_audio_done_ms  = a->has_last_played ? a->last_played_ms : 0U;
        a->has_played_at_audio_done = true;
    }
    maybe_update_session_rate(a);
}

void orb_moss_align_on_text(orb_moss_align_t *a, const char *run_id,
                            const char *utf8_text, bool is_final)
{
    if (!a || !utf8_text) return;
    if (!a->active) {
        orb_moss_align_start_run(a, run_id);
    } else if (!run_id_matches(a, run_id)) {
        return;
    }
    if (a->frozen) {
        return;
    }

    size_t count = 0;
    float cum = 0.0f;
    a->cum_w[0] = 0.0f;

    const char *p = utf8_text;
    while (*p != '\0' && count < ORB_MOSS_ALIGN_MAX_CHARS) {
        const char *next = p;
        uint32_t cp = utf8_decode_next(p, &next);
        if (cp == 0) break;
        cum += orb_moss_align_codepoint_weight(cp);
        count++;
        a->cum_w[count] = cum;
        p = next;
    }

    a->char_count = count;
    a->total_w    = cum;
    if (is_final) {
        a->text_done = true;
    }

    /* Maintain auxiliary (A_recv, W_text) anchors (never used to drag position backward) */
    if (a->anchor_count == 0) {
        a->anchors[0].audio_ms = 0;
        a->anchors[0].w_text   = 0.0f;
        a->anchor_count        = 1U;
    }

    uint32_t cur_a = a->recv_audio_ms;
    orb_moss_align_anchor_t *last = &a->anchors[a->anchor_count - 1U];
    if (cur_a == 0U) {
        /* Keep anchor 0 pinned at (0, 0). */
    } else if (cur_a == last->audio_ms) {
        last->w_text = cum;
    } else if (cur_a > last->audio_ms) {
        if (a->anchor_count >= ORB_MOSS_ALIGN_MAX_ANCHORS) {
            compact_anchors(a);
        }
        a->anchors[a->anchor_count].audio_ms = cur_a;
        a->anchors[a->anchor_count].w_text   = cum;
        a->anchor_count++;
    }

    /* If text was revised shorter, keep anchor weights non-decreasing and clamp progress */
    for (size_t i = 0; i < a->anchor_count; i++) {
        if (a->anchors[i].w_text > cum) {
            a->anchors[i].w_text = cum;
        }
    }
    if (a->cur_w > cum) {
        a->cur_w = cum;
    }
    if (a->spoken_chars > count) {
        a->spoken_chars = count;
    }

    maybe_update_session_rate(a);
}

size_t orb_moss_align_update(orb_moss_align_t *a, uint32_t played_ms, uint32_t dt_ms)
{
    if (!a || !a->active || a->char_count == 0) {
        return a ? a->spoken_chars : 0U;
    }
    if (a->frozen) {
        return a->spoken_chars;
    }

    uint32_t prev_p = a->has_last_played ? a->last_played_ms : 0U;
    uint32_t p = (a->has_last_played && played_ms < prev_p) ? prev_p : played_ms;

    bool playback_finished = (a->audio_done && a->total_audio_ms > 0 && p >= a->total_audio_ms);
    bool playback_advanced = (!a->has_last_played && p > 0) ||
                             (a->has_last_played && p > prev_p);

    a->last_played_ms  = p;
    a->has_last_played = true;

    /* Pause when playback buffer underruns (played_ms stopped advancing mid-run) */
    if (!playback_advanced && !playback_finished) {
        return a->spoken_chars;
    }

    /* 1. Primary estimate: session-adapted weighted speech rate * played_ms.
     *    Arrived text is strictly an upper bound; arrival anchors never drag backward. */
    float rate = a->rate_inited ? a->rate_wps : ORB_MOSS_ALIGN_DEFAULT_RATE_WPS;
    float w_est = rate * ((float)p * 0.001f);
    float w_target = w_est;

    /* 2. End-of-run correction after response.audio.done:
     *    When both T and full text are known, smoothly converge to (P / T) * W_full.
     *    If audio.done arrived before output.transcript.done, never let partial W_arrived
     *    pull w_target below w_est (only take max so end reaches W_arrived as P -> T). */
    if (a->audio_done) {
        if (a->total_audio_ms > 0) {
            float ratio = (float)p / (float)a->total_audio_ms;
            if (ratio > 1.0f) ratio = 1.0f;
            float w_end = ratio * a->total_w;

            if (a->text_done) {
                uint32_t p0 = a->has_played_at_audio_done ? a->played_at_audio_done_ms : 0U;
                float alpha = 1.0f;
                if (a->total_audio_ms > p0) {
                    float blend_win = (float)(a->total_audio_ms - p0);
                    if (blend_win > ALIGN_BLEND_WIN_MS) blend_win = ALIGN_BLEND_WIN_MS;
                    alpha = (p > p0) ? ((float)(p - p0) / blend_win) : 0.0f;
                    if (alpha > 1.0f) alpha = 1.0f;
                }
                w_target = (1.0f - alpha) * w_est + alpha * w_end;
            } else {
                w_target = (w_est > w_end) ? w_est : w_end;
            }
        } else {
            w_target = a->total_w;
        }
    }

    /* Hard upper bound: never exceed arrived text */
    if (w_target > a->total_w) {
        w_target = a->total_w;
    }

    /* Monotonic non-decreasing + rate limit (<= 8.0 weighted chars/sec) */
    if (w_target > a->cur_w) {
        uint32_t step_ms = dt_ms;
        if (step_ms == 0 && playback_advanced) {
            step_ms = p - prev_p;
        }
        float max_step = ORB_MOSS_ALIGN_MAX_RATE_WPS * ((float)step_ms * 0.001f);
        if (w_target > a->cur_w + max_step) {
            w_target = a->cur_w + max_step;
        }
        a->cur_w = w_target;
    }

    if (a->cur_w > a->total_w) {
        a->cur_w = a->total_w;
    }

    size_t next_chars = weight_to_char_idx(a, a->cur_w);
    if (next_chars > a->spoken_chars) {
        a->spoken_chars = next_chars;
    }
    if (a->spoken_chars > a->char_count) {
        a->spoken_chars = a->char_count;
    }
    return a->spoken_chars;
}

size_t orb_moss_align_freeze(orb_moss_align_t *a, const char *run_id, uint32_t played_ms)
{
    if (!a || !run_id_matches(a, run_id)) {
        return a ? a->spoken_chars : 0U;
    }
    if (!a->frozen) {
        uint32_t prev_p = a->has_last_played ? a->last_played_ms : 0U;
        if (played_ms > prev_p || (!a->has_last_played && played_ms > 0)) {
            uint32_t delta = (played_ms > prev_p) ? (played_ms - prev_p) : played_ms;
            (void)orb_moss_align_update(a, played_ms, delta);
        }
        a->frozen = true;
    }
    return a->spoken_chars;
}

size_t orb_moss_align_on_interrupted_text(orb_moss_align_t *a, const char *run_id,
                                          const char *interrupted_text)
{
    if (!a || !run_id_matches(a, run_id)) {
        return a ? a->spoken_chars : 0U;
    }
    a->frozen = true;
    if (!interrupted_text) {
        return a->spoken_chars;
    }

    size_t int_chars = 0;
    (void)orb_moss_align_measure_text(interrupted_text, &int_chars);

    /* Never advance past the frozen spoken position; only clamp down if server
     * reports fewer actually-spoken characters. */
    if (int_chars < a->spoken_chars) {
        a->spoken_chars = int_chars;
        if (int_chars <= a->char_count) {
            a->cur_w = a->cum_w[int_chars];
        }
    }
    return a->spoken_chars;
}
