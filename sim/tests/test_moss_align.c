#include "orb_test.h"
#include "apps/moss/orb_moss_align.h"
#include "apps/moss/orb_moss_subtitle.h"

#include <cJSON.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    EV_AUDIO_STARTED = 0,
    EV_AUDIO_CHUNK,
    EV_AUDIO_DONE,
    EV_AUDIO_STOP,
    EV_INTERRUPTED,
    EV_TEXT_UPDATED,
    EV_TEXT_DONE,
} probe_ev_type_t;

typedef struct {
    double          t_s;
    probe_ev_type_t type;
    char            run_id[80];
    uint32_t        duration_ms;
    char            text[512];
} probe_ev_t;

static size_t load_probe_events_for_run(const char *run_id_target,
                                        probe_ev_t *out, size_t max_out)
{
    char path[512];
    if (!orb_test_find_repo_file("docs/probe-logs/live_probe.jsonl", path, sizeof(path))) {
        return 0;
    }

    FILE *fp = fopen(path, "r");
    if (!fp) return 0;

    size_t count = 0;
    char line[4096];
    while (fgets(line, sizeof(line), fp) && count < max_out) {
        cJSON *root = cJSON_Parse(line);
        if (!root) continue;

        const cJSON *jact = cJSON_GetObjectItemCaseSensitive(root, "action");
        const cJSON *jt   = cJSON_GetObjectItemCaseSensitive(root, "t_rel_s");
        const cJSON *jmsg = cJSON_GetObjectItemCaseSensitive(root, "message");
        const cJSON *jdat = cJSON_IsObject(jmsg)
                            ? cJSON_GetObjectItemCaseSensitive(jmsg, "data") : NULL;
        const cJSON *jrid = cJSON_IsObject(jdat)
                            ? cJSON_GetObjectItemCaseSensitive(jdat, "run_id") : NULL;

        if (!cJSON_IsString(jact) || !cJSON_IsNumber(jt) ||
            !cJSON_IsString(jrid) || !jrid->valuestring) {
            cJSON_Delete(root);
            continue;
        }
        if (strcmp(jrid->valuestring, run_id_target) != 0) {
            cJSON_Delete(root);
            continue;
        }

        const char *act = jact->valuestring;
        probe_ev_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.t_s = jt->valuedouble;
        snprintf(ev.run_id, sizeof(ev.run_id), "%s", jrid->valuestring);

        bool keep = false;
        if (strcmp(act, "response.audio.started") == 0) {
            ev.type = EV_AUDIO_STARTED;
            keep = true;
        } else if (strcmp(act, "response.audio.context") == 0) {
            const cJSON *jdur = cJSON_GetObjectItemCaseSensitive(jdat, "duration_ms");
            ev.type = EV_AUDIO_CHUNK;
            ev.duration_ms = cJSON_IsNumber(jdur) ? (uint32_t)(jdur->valuedouble + 0.5) : 0U;
            keep = true;
        } else if (strcmp(act, "response.audio.done") == 0) {
            ev.type = EV_AUDIO_DONE;
            keep = true;
        } else if (strcmp(act, "response.audio.stop") == 0) {
            ev.type = EV_AUDIO_STOP;
            keep = true;
        } else if (strcmp(act, "response.interrupted") == 0) {
            const cJSON *jtxt = cJSON_GetObjectItemCaseSensitive(jdat, "text");
            ev.type = EV_INTERRUPTED;
            if (cJSON_IsString(jtxt) && jtxt->valuestring) {
                snprintf(ev.text, sizeof(ev.text), "%s", jtxt->valuestring);
            }
            keep = true;
        } else if (strcmp(act, "output.transcript.updated") == 0 ||
                   strcmp(act, "output.transcript.done") == 0) {
            const cJSON *jtxt = cJSON_GetObjectItemCaseSensitive(jdat, "text");
            ev.type = (strcmp(act, "output.transcript.done") == 0) ? EV_TEXT_DONE : EV_TEXT_UPDATED;
            if (cJSON_IsString(jtxt) && jtxt->valuestring) {
                snprintf(ev.text, sizeof(ev.text), "%s", jtxt->valuestring);
            }
            keep = true;
        }

        if (keep) {
            out[count++] = ev;
        }
        cJSON_Delete(root);
    }

    fclose(fp);
    return count;
}

static void test_char_weights(void)
{
    /* Hanzi: 1.0 */
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight(0x597DU), 1.0, 1e-4); /* 好 */
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight(0x5706U), 1.0, 1e-4); /* 圆 */

    /* English: 3 letters = 1.0 */
    size_t n = 0;
    float w_en = orb_moss_align_measure_text("abc", &n);
    ORB_TEST_EQ_INT(n, 3);
    ORB_TEST_NEAR(w_en, 1.0, 1e-4);

    /* Digits: 0.6 each */
    float w_dig = orb_moss_align_measure_text("2026", &n);
    ORB_TEST_EQ_INT(n, 4);
    ORB_TEST_NEAR(w_dig, 2.4, 1e-4);

    /* Comma / dunhao: 1.5; period / question / exclamation: 2.5 */
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight(0xFF0CU), 1.5, 1e-4); /* ， */
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight(0x3001U), 1.5, 1e-4); /* 、 */
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight(0x3002U), 2.5, 1e-4); /* 。 */
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight(0xFF1FU), 2.5, 1e-4); /* ？ */
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight(0xFF01U), 2.5, 1e-4); /* ！ */

    /* Whitespace: 0.0 */
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight(' '), 0.0, 1e-4);
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight('\t'), 0.0, 1e-4);
    ORB_TEST_NEAR(orb_moss_align_codepoint_weight(0x3000U), 0.0, 1e-4);

    /* Mixed sentence: "好呀，AI 2026！" -> 1+1+1.5+0.6667+0+2.4+2.5 = 9.0667 */
    float w_mix = orb_moss_align_measure_text("好呀，AI 2026！", &n);
    ORB_TEST_EQ_INT(n, 11);
    ORB_TEST_NEAR(w_mix, 1.0 + 1.0 + 1.5 + (2.0 / 3.0) + 0.0 + 2.4 + 2.5, 1e-3);
}

static void test_live_probe_replay_long_run(void)
{
    static probe_ev_t evs[512];
    const char *rid = "run-c4f96e43-fd48-43c9-9af5-3bcaf28fee2d";
    size_t n_ev = load_probe_events_for_run(rid, evs, 512);
    ORB_TEST_CHECK_MSG(n_ev > 150, "expected >150 probe events, got %zu", n_ev);

    double t0 = evs[0].t_s;
    orb_moss_align_t align;
    orb_moss_align_reset(&align);

    size_t ev_idx = 0;
    size_t prev_spoken = 0;
    size_t arrived_chars = 0;
    uint32_t recv_audio_ms = 0;
    uint32_t total_audio_ms = 0;
    bool audio_done = false;
    size_t nonzero_ticks = 0;

    /* Replay from t=0..17.0s in 50 ms ticks; playback starts 150 ms after audio.started */
    for (uint32_t step = 0; step <= 340; step++) {
        double sim_t = (double)step * 0.05;
        while (ev_idx < n_ev && (evs[ev_idx].t_s - t0) <= sim_t) {
            const probe_ev_t *e = &evs[ev_idx++];
            switch (e->type) {
                case EV_AUDIO_STARTED:
                    orb_moss_align_start_run(&align, e->run_id);
                    break;
                case EV_AUDIO_CHUNK:
                    recv_audio_ms += e->duration_ms;
                    orb_moss_align_on_audio_chunk(&align, e->run_id, e->duration_ms);
                    break;
                case EV_AUDIO_DONE:
                    audio_done = true;
                    total_audio_ms = recv_audio_ms;
                    orb_moss_align_on_audio_done(&align, e->run_id);
                    break;
                case EV_TEXT_UPDATED:
                case EV_TEXT_DONE:
                    (void)orb_moss_align_measure_text(e->text, &arrived_chars);
                    orb_moss_align_on_text(&align, e->run_id, e->text,
                                           e->type == EV_TEXT_DONE);
                    break;
                default:
                    break;
            }
        }

        uint32_t played_ms = 0;
        if (sim_t > 0.15) {
            played_ms = (uint32_t)((sim_t - 0.15) * 1000.0);
        }
        if (played_ms > recv_audio_ms) played_ms = recv_audio_ms;
        if (audio_done && played_ms > total_audio_ms) played_ms = total_audio_ms;

        size_t spoken = orb_moss_align_update(&align, played_ms, 50U);

        /* Monotonic non-decreasing and never ahead of arrived text */
        ORB_TEST_CHECK_MSG(spoken >= prev_spoken,
                           "step=%u spoken=%zu < prev=%zu", step, spoken, prev_spoken);
        ORB_TEST_CHECK_MSG(spoken <= arrived_chars,
                           "step=%u spoken=%zu > arrived=%zu", step, spoken, arrived_chars);
        /* Rate-limited: no abrupt huge jump in a single 50 ms tick */
        ORB_TEST_CHECK_MSG(spoken - prev_spoken <= 3U,
                           "step=%u jump=%zu", step, spoken - prev_spoken);
        if (spoken > 0 && spoken < arrived_chars) {
            nonzero_ticks++;
        }
        prev_spoken = spoken;
    }

    ORB_TEST_CHECK(audio_done);
    ORB_TEST_EQ_INT(arrived_chars, 69);
    ORB_TEST_EQ_INT(prev_spoken, 69);
    ORB_TEST_CHECK_MSG(nonzero_ticks > 100, "expected progressive tracking, got %zu", nonzero_ticks);

    /* Also replay Run 2 (backchannel "嗯", where audio.done arrives before text) */
    const char *rid2 = "run-2edd1a79-0d44-4ebf-a3b6-ec8f88a765bc";
    size_t n_ev2 = load_probe_events_for_run(rid2, evs, 512);
    ORB_TEST_CHECK(n_ev2 >= 6);
    double t2_0 = evs[0].t_s;
    ev_idx = 0;
    prev_spoken = 0;
    arrived_chars = 0;
    recv_audio_ms = 0;
    audio_done = false;

    for (uint32_t step = 0; step <= 40; step++) {
        double sim_t = (double)step * 0.05;
        while (ev_idx < n_ev2 && (evs[ev_idx].t_s - t2_0) <= sim_t) {
            const probe_ev_t *e = &evs[ev_idx++];
            if (e->type == EV_AUDIO_STARTED) {
                orb_moss_align_start_run(&align, e->run_id);
            } else if (e->type == EV_AUDIO_CHUNK) {
                recv_audio_ms += e->duration_ms;
                orb_moss_align_on_audio_chunk(&align, e->run_id, e->duration_ms);
            } else if (e->type == EV_AUDIO_DONE) {
                audio_done = true;
                orb_moss_align_on_audio_done(&align, e->run_id);
            } else if (e->type == EV_TEXT_UPDATED || e->type == EV_TEXT_DONE) {
                (void)orb_moss_align_measure_text(e->text, &arrived_chars);
                orb_moss_align_on_text(&align, e->run_id, e->text, e->type == EV_TEXT_DONE);
            }
        }
        uint32_t played_ms = (uint32_t)(sim_t * 1000.0);
        if (played_ms > recv_audio_ms) played_ms = recv_audio_ms;
        size_t spoken = orb_moss_align_update(&align, played_ms, 50U);
        ORB_TEST_CHECK(spoken >= prev_spoken);
        ORB_TEST_CHECK(spoken <= arrived_chars);
        prev_spoken = spoken;
    }
    ORB_TEST_EQ_INT(arrived_chars, 1);
    ORB_TEST_EQ_INT(prev_spoken, 1);
}

static void test_live_probe_barge_in_freeze(void)
{
    static probe_ev_t evs[128];
    const char *rid = "run-03f4951d-606b-4cfe-822f-4591decb7ef8";
    size_t n_ev = load_probe_events_for_run(rid, evs, 128);
    ORB_TEST_CHECK(n_ev >= 20);

    orb_moss_align_t align;
    orb_moss_align_reset(&align);

    bool stopped = false;
    size_t frozen_pos = 0;

    for (size_t i = 0; i < n_ev; i++) {
        const probe_ev_t *e = &evs[i];
        switch (e->type) {
            case EV_AUDIO_STARTED:
                orb_moss_align_start_run(&align, e->run_id);
                break;
            case EV_AUDIO_CHUNK:
                orb_moss_align_on_audio_chunk(&align, e->run_id, e->duration_ms);
                break;
            case EV_TEXT_UPDATED:
            case EV_TEXT_DONE:
                orb_moss_align_on_text(&align, e->run_id, e->text, e->type == EV_TEXT_DONE);
                break;
            case EV_AUDIO_STOP:
                /* Simulate device only played 300 ms when barge-in stop arrived */
                frozen_pos = orb_moss_align_freeze(&align, e->run_id, 300U);
                stopped = true;
                break;
            case EV_INTERRUPTED: {
                /* Server says interrupted.text = "那我再" (3 chars > frozen_pos):
                 * must NOT advance past frozen_pos! */
                size_t after = orb_moss_align_on_interrupted_text(&align, e->run_id, e->text);
                ORB_TEST_EQ_INT(after, frozen_pos);
                break;
            }
            default:
                break;
        }
    }

    ORB_TEST_CHECK(stopped);
    ORB_TEST_CHECK_MSG(frozen_pos >= 1 && frozen_pos < 3,
                       "expected frozen between 1..2 chars at 300ms, got %zu", frozen_pos);

    /* Subsequent ticks and late text updates must keep position strictly frozen */
    orb_moss_align_on_text(&align, rid, "那我再讲一个超长笑话吧", true);
    ORB_TEST_EQ_INT(orb_moss_align_update(&align, 5000U, 500U), frozen_pos);

    /* Interrupted calibration with shorter text clamps down without advancing */
    orb_moss_align_start_run(&align, "run-clamp");
    orb_moss_align_on_audio_chunk(&align, "run-clamp", 2000U);
    orb_moss_align_on_text(&align, "run-clamp", "一二三四五六", false);
    for (uint32_t t = 100; t <= 1200; t += 100) {
        (void)orb_moss_align_update(&align, t, 100U);
    }
    size_t f = orb_moss_align_freeze(&align, "run-clamp", 1200U);
    ORB_TEST_CHECK(f >= 3);
    /* Longer interrupted text does not advance */
    ORB_TEST_EQ_INT(orb_moss_align_on_interrupted_text(&align, "run-clamp", "一二三四五六"), f);
    /* Shorter interrupted text clamps down */
    ORB_TEST_EQ_INT(orb_moss_align_on_interrupted_text(&align, "run-clamp", "一二"), 2);
}

static void test_revision_shortening(void)
{
    orb_moss_align_t align;
    orb_moss_align_start_run(&align, "run-rev");

    orb_moss_align_on_audio_chunk(&align, "run-rev", 2000U);
    orb_moss_align_on_text(&align, "run-rev", "今天天气真的很不错呀", false); /* 10 chars */

    size_t pos = 0;
    for (uint32_t t = 200; t <= 1800; t += 200) {
        pos = orb_moss_align_update(&align, t, 200U);
    }
    ORB_TEST_CHECK(pos >= 7 && pos <= 10);

    /* Snapshot revised shorter to 4 chars: spoken_chars MUST clamp to <= 4 */
    orb_moss_align_on_text(&align, "run-rev", "今天真好", false);
    ORB_TEST_CHECK(align.spoken_chars <= 4);
    size_t after_short = orb_moss_align_update(&align, 1900U, 100U);
    ORB_TEST_CHECK(after_short <= 4);

    /* Then grows again cleanly */
    orb_moss_align_on_audio_chunk(&align, "run-rev", 1000U);
    orb_moss_align_on_text(&align, "run-rev", "今天真好呀我们走吧", true);
    orb_moss_align_on_audio_done(&align, "run-rev");
    for (uint32_t t = 2000; t <= 3000; t += 100) {
        after_short = orb_moss_align_update(&align, t, 100U);
    }
    ORB_TEST_EQ_INT(after_short, 9);
}

static void test_rate_limit_and_underrun_pause(void)
{
    orb_moss_align_t align;
    orb_moss_align_start_run(&align, "run-rate");

    /* Burst of 20 Hanzi at 500 ms audio */
    orb_moss_align_on_audio_chunk(&align, "run-rate", 500U);
    orb_moss_align_on_text(&align, "run-rate",
                           "一二三四五六七八九十一二三四五六七八九十", false);

    /* Single 100 ms tick jumping P to 500 ms -> max step = 8.0 * 0.1 = 0.8 weighted chars */
    size_t s1 = orb_moss_align_update(&align, 500U, 100U);
    ORB_TEST_CHECK_MSG(s1 <= 2U, "expected rate-limited <=2 chars, got %zu", s1);
    ORB_TEST_CHECK(align.cur_w <= 0.81f);

    /* Buffer underrun: P stays stalled at 500 ms while !audio_done -> MUST stay paused! */
    for (int i = 0; i < 10; i++) {
        size_t s_stall = orb_moss_align_update(&align, 500U, 100U);
        ORB_TEST_EQ_INT(s_stall, s1);
    }

    /* Playback resumes: P advances 100 ms per tick -> advances at <= 8 w/s */
    orb_moss_align_on_audio_chunk(&align, "run-rate", 3000U);
    size_t prev = s1;
    for (uint32_t p = 600; p <= 2000; p += 100) {
        size_t cur = orb_moss_align_update(&align, p, 100U);
        ORB_TEST_CHECK(cur >= prev);
        ORB_TEST_CHECK(cur - prev <= 2U);
        prev = cur;
    }
    ORB_TEST_CHECK(prev > s1);
}

static void test_run_switch_and_reset(void)
{
    orb_moss_align_t align;
    orb_moss_align_start_run(&align, "run-1");
    orb_moss_align_on_audio_chunk(&align, "run-1", 1000U);
    orb_moss_align_on_text(&align, "run-1", "第一轮测试", true);
    (void)orb_moss_align_update(&align, 800U, 800U);
    ORB_TEST_CHECK(align.spoken_chars > 0);

    /* Switching to run-2 clears old progress & duration */
    orb_moss_align_start_run(&align, "run-2");
    ORB_TEST_EQ_INT(align.spoken_chars, 0);
    ORB_TEST_EQ_INT(align.char_count, 0);
    ORB_TEST_EQ_INT(align.recv_audio_ms, 0);

    /* Stale events from run-1 are ignored */
    orb_moss_align_on_audio_chunk(&align, "run-1", 500U);
    orb_moss_align_on_text(&align, "run-1", "过期文本", true);
    ORB_TEST_EQ_INT(align.recv_audio_ms, 0);
    ORB_TEST_EQ_INT(align.char_count, 0);

    /* Reset clears active flag */
    orb_moss_align_reset(&align);
    ORB_TEST_CHECK(!align.active);
    ORB_TEST_EQ_INT(orb_moss_align_update(&align, 1000U, 100U), 0);
}

static size_t copy_utf8_prefix(const char *src, size_t max_chars, char *dst, size_t dst_cap)
{
    size_t chars = 0;
    size_t i = 0;
    while (src[i] != '\0' && chars < max_chars) {
        unsigned char c = (unsigned char)src[i];
        size_t step = (c < 0x80U) ? 1U
                    : ((c & 0xE0U) == 0xC0U) ? 2U
                    : ((c & 0xF0U) == 0xE0U) ? 3U
                    : ((c & 0xF8U) == 0xF0U) ? 4U : 1U;
        if (i + step >= dst_cap) break;
        memcpy(dst + i, src + i, step);
        i += step;
        chars++;
    }
    dst[i] = '\0';
    return chars;
}

static size_t ground_truth_char_idx(const orb_moss_align_t *ref, uint32_t played_ms, uint32_t total_ms)
{
    if (ref->char_count == 0 || total_ms == 0 || played_ms == 0) return 0;
    if (played_ms >= total_ms) return ref->char_count;
    float w = ((float)played_ms / (float)total_ms) * ref->total_w;
    size_t idx = 0;
    for (size_t i = 1; i <= ref->char_count; i++) {
        if (ref->cum_w[i - 1U] < w - 1e-4f) {
            idx = i;
        } else {
            break;
        }
    }
    return idx;
}

static void test_real_live_log_accuracy_regression(void)
{
    /* Real MOSS Live run-df8fcdc5 (107 chars, 24,080 ms audio) 500 ms telemetry replay */
    static const char *const k_full_text =
        "好呀，那我讲一个暖暖的企鹅故事。在南极的冰雪上，有只小企鹅叫豆豆。"
        "天黑了，他找不到妈妈，急得直掉眼泪。这时一颗星星落下来，轻轻盖在他身上，"
        "像一条暖暖的被子。豆豆闭上眼睛，梦见妈妈正抱着他，一起数天上的星星。晚安呀。";
    const uint32_t k_total_audio_ms = 24080U;

    typedef struct {
        uint32_t t_ms;
        uint32_t played_ms;
        uint32_t recv_ms;
        size_t   arrived_chars;
        uint8_t  audio_done;
    } live_sample_t;

    static const live_sample_t k_samples[] = {
        {17797, 360, 1735, 1, 0}, {18338, 700, 2600, 4, 0}, {18856, 1020, 2800, 5, 0},
        {19393, 1360, 3300, 8, 0}, {19941, 1720, 3600, 9, 0}, {20492, 2080, 4035, 12, 0},
        {21011, 2420, 4336, 14, 0}, {21560, 2800, 4700, 16, 0}, {22068, 3140, 5057, 17, 0},
        {22572, 3460, 5400, 18, 0}, {23122, 3820, 5735, 21, 0}, {23664, 4160, 6035, 22, 0},
        {24208, 4520, 6436, 24, 0}, {24754, 4880, 6800, 25, 0}, {25305, 5280, 7200, 27, 0},
        {25818, 5600, 7500, 28, 0}, {26326, 5940, 7835, 29, 0}, {26835, 6300, 8235, 31, 0},
        {27379, 6640, 8600, 33, 0}, {27900, 6980, 8900, 33, 0}, {28403, 7300, 9200, 33, 0},
        {28952, 7680, 9600, 35, 0}, {29505, 8020, 9935, 37, 0}, {30042, 8360, 10300, 38, 0},
        {30587, 8720, 10600, 40, 0}, {31134, 9100, 11000, 42, 0}, {31679, 9460, 11400, 44, 0},
        {32217, 9840, 11735, 45, 0}, {32723, 10200, 12035, 47, 0}, {33251, 10560, 12500, 49, 0},
        {33776, 10960, 12800, 51, 0}, {34281, 11280, 13200, 51, 0}, {34816, 11640, 13600, 53, 0},
        {35351, 12000, 13935, 55, 0}, {35891, 12360, 14300, 57, 0}, {36395, 12720, 14600, 58, 0},
        {36931, 13080, 15000, 61, 0}, {37431, 13420, 15300, 61, 0}, {37975, 13800, 15735, 63, 0},
        {38523, 14160, 16035, 65, 0}, {39029, 14480, 16436, 67, 0}, {39575, 14840, 16800, 69, 0},
        {40116, 15200, 17157, 69, 0}, {40664, 15540, 17500, 71, 0}, {41167, 15880, 17735, 72, 0},
        {41676, 16180, 18035, 75, 0}, {42213, 16540, 18500, 76, 0}, {42763, 16900, 18800, 78, 0},
        {43303, 17240, 19200, 78, 0}, {43814, 17520, 19500, 79, 0}, {44374, 17880, 19835, 81, 0},
        {44909, 18240, 20135, 82, 0}, {45464, 18560, 20500, 85, 0}, {45972, 18880, 20800, 85, 0},
        {46472, 19200, 21157, 87, 0}, {47013, 19580, 21500, 89, 0}, {47548, 19920, 21835, 90, 0},
        {48089, 20300, 22235, 92, 0}, {48608, 20640, 22500, 94, 0}, {49141, 20980, 22900, 94, 0},
        {49680, 21340, 23300, 96, 0}, {50232, 21720, 23600, 97, 0}, {50792, 22060, 23935, 98, 0},
        {51301, 22360, 24080, 100, 1}, {51842, 22720, 24080, 101, 1}, {52343, 23040, 24080, 103, 1},
        {52893, 23440, 24080, 103, 1}, {53446, 23800, 24080, 105, 1}, {54003, 24080, 24080, 107, 1},
    };
    const size_t n_samples = sizeof(k_samples) / sizeof(k_samples[0]);

    /* Precompute full-text cumulative weight reference for ground truth */
    orb_moss_align_t ref;
    orb_moss_align_reset(&ref);
    orb_moss_align_start_run(&ref, "ref");
    orb_moss_align_on_text(&ref, "ref", k_full_text, true);
    ORB_TEST_EQ_INT(ref.char_count, 107);

    orb_moss_align_t align;
    orb_moss_align_reset(&align);
    orb_moss_align_start_run(&align, "run-df8fcdc5");

    uint32_t prev_t = 0;
    uint32_t prev_recv = 0;
    bool sent_done = false;
    size_t prev_spoken = 0;
    double abs_err_sum = 0.0;
    size_t mid_count = 0;
    int max_lag = 0;
    char prefix_buf[512];

    for (size_t i = 0; i < n_samples; i++) {
        const live_sample_t *s = &k_samples[i];
        uint32_t dt_ms = (i == 0) ? 500U : (s->t_ms - prev_t);
        prev_t = s->t_ms;

        if (s->recv_ms > prev_recv) {
            orb_moss_align_on_audio_chunk(&align, "run-df8fcdc5", s->recv_ms - prev_recv);
            prev_recv = s->recv_ms;
        }
        if (s->audio_done && !sent_done) {
            orb_moss_align_on_audio_done(&align, "run-df8fcdc5");
            sent_done = true;
        }
        size_t got = copy_utf8_prefix(k_full_text, s->arrived_chars, prefix_buf, sizeof(prefix_buf));
        ORB_TEST_EQ_INT(got, s->arrived_chars);
        orb_moss_align_on_text(&align, "run-df8fcdc5", prefix_buf, s->arrived_chars == 107U);

        size_t spoken = orb_moss_align_update(&align, s->played_ms, dt_ms);

        /* Strict invariants: monotonic & never ahead of arrived text */
        ORB_TEST_CHECK_MSG(spoken >= prev_spoken,
                           "i=%zu spoken=%zu < prev=%zu", i, spoken, prev_spoken);
        ORB_TEST_CHECK_MSG(spoken <= s->arrived_chars,
                           "i=%zu spoken=%zu > arrived=%zu", i, spoken, s->arrived_chars);
        prev_spoken = spoken;

        if (s->played_ms > 0 && s->played_ms < k_total_audio_ms) {
            size_t gt = ground_truth_char_idx(&ref, s->played_ms, k_total_audio_ms);
            int lag = (int)gt - (int)spoken;
            if (lag > max_lag) max_lag = lag;
            abs_err_sum += fabs((double)spoken - (double)gt);
            mid_count++;
        }
    }

    double mean_abs_err = abs_err_sum / (double)mid_count;
    printf("  [run-df8fcdc5 regression] mean_abs_err=%.2f chars (<=2.0), max_lag=%d chars (<=4)\n",
           mean_abs_err, max_lag);

    ORB_TEST_CHECK_MSG(mean_abs_err <= 2.0,
                       "mean_abs_err=%.2f exceeded 2.0 chars", mean_abs_err);
    ORB_TEST_CHECK_MSG(max_lag <= 4,
                       "max_lag=%d exceeded 4 chars", max_lag);
    ORB_TEST_EQ_INT(prev_spoken, 107);
}

static void test_i2_ema_learns_only_after_natural_local_playback(void)
{
    orb_moss_align_t align;
    orb_moss_align_reset(&align);
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), ORB_MOSS_ALIGN_DEFAULT_RATE_WPS, 1e-4);

    /* Round 0: server audio.done arrives at played=0, then barge-in stops before playback ends.
     * EMA MUST NOT learn at audio.done or after interruption! */
    orb_moss_align_start_run(&align, "run-r0-abort");
    orb_moss_align_on_audio_chunk(&align, "run-r0-abort", 2000U);
    orb_moss_align_on_text(&align, "run-r0-abort", "一二三四", true);
    orb_moss_align_on_audio_done(&align, "run-r0-abort");
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), ORB_MOSS_ALIGN_DEFAULT_RATE_WPS, 1e-4);
    (void)orb_moss_align_update(&align, 500U, 500U);
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), ORB_MOSS_ALIGN_DEFAULT_RATE_WPS, 1e-4);
    (void)orb_moss_align_freeze(&align, "run-r0-abort", 600U);
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), ORB_MOSS_ALIGN_DEFAULT_RATE_WPS, 1e-4);

    /* Round 1: slower speaker (20 Hanzi = 20.0 W over 5000 ms -> observed 4.0 w/s).
     * Rate stays at run-initial rate through audio.done and mid-playback; updates ONLY
     * once local playback reaches total_audio_ms naturally. */
    orb_moss_align_start_run(&align, "run-r1");
    orb_moss_align_on_audio_chunk(&align, "run-r1", 5000U);
    orb_moss_align_on_text(&align, "run-r1", "一二三四五六七八九十一二三四五六七八九十", true);
    orb_moss_align_on_audio_done(&align, "run-r1");
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), ORB_MOSS_ALIGN_DEFAULT_RATE_WPS, 1e-4);

    for (uint32_t t = 500; t <= 4500; t += 500) {
        (void)orb_moss_align_update(&align, t, 500U);
        ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), ORB_MOSS_ALIGN_DEFAULT_RATE_WPS, 1e-4);
    }
    (void)orb_moss_align_update(&align, 5000U, 500U);

    float expected_r1 = (1.0f - ORB_MOSS_ALIGN_RATE_EMA_ALPHA) * ORB_MOSS_ALIGN_DEFAULT_RATE_WPS
                      + ORB_MOSS_ALIGN_RATE_EMA_ALPHA * 4.0f;
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), expected_r1, 1e-3);

    /* Next run in same session preserves updated EMA rate */
    orb_moss_align_start_run(&align, "run-r2");
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), expected_r1, 1e-3);
    ORB_TEST_NEAR(align.run_rate_wps, expected_r1, 1e-3);

    /* Short backchannel (< 1500 ms) must NOT pollute session rate even after natural playback */
    orb_moss_align_on_audio_chunk(&align, "run-r2", 560U);
    orb_moss_align_on_text(&align, "run-r2", "嗯", true);
    orb_moss_align_on_audio_done(&align, "run-r2");
    (void)orb_moss_align_update(&align, 560U, 560U);
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), expected_r1, 1e-3);

    /* Interrupted run (even frozen at full duration) must NOT pollute session rate */
    orb_moss_align_start_run(&align, "run-r3");
    orb_moss_align_on_audio_chunk(&align, "run-r3", 3000U);
    orb_moss_align_on_text(&align, "run-r3", "被打断的一段话不该学习语速", true);
    orb_moss_align_on_audio_done(&align, "run-r3");
    (void)orb_moss_align_freeze(&align, "run-r3", 3000U);
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), expected_r1, 1e-3);

    /* Dropped-audio run must NOT pollute session rate even after natural playback ends */
    orb_moss_align_start_run(&align, "run-r4-drop");
    orb_moss_align_on_audio_chunk(&align, "run-r4-drop", 2000U);
    orb_moss_align_mark_audio_dropped(&align, "run-r4-drop");
    orb_moss_align_on_text(&align, "run-r4-drop", "一二三四五六七八九十", true);
    orb_moss_align_on_audio_done(&align, "run-r4-drop");
    (void)orb_moss_align_update(&align, 2000U, 2000U);
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), expected_r1, 1e-3);

    /* Late output.transcript.done arriving after natural local playback completed DOES learn */
    orb_moss_align_start_run(&align, "run-r5-late-text");
    orb_moss_align_on_audio_chunk(&align, "run-r5-late-text", 4000U);
    orb_moss_align_on_text(&align, "run-r5-late-text", "一二三四五六七八九十", false);
    orb_moss_align_on_audio_done(&align, "run-r5-late-text");
    (void)orb_moss_align_update(&align, 4000U, 4000U);
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), expected_r1, 1e-3); /* text not final yet */
    orb_moss_align_on_text(&align, "run-r5-late-text", "一二三四五六七八九十一二三四五六七八九十", true);
    float expected_r5 = (1.0f - ORB_MOSS_ALIGN_RATE_EMA_ALPHA) * expected_r1
                      + ORB_MOSS_ALIGN_RATE_EMA_ALPHA * 5.0f;
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), expected_r5, 1e-3);

    /* Session reset restores default initial rate */
    orb_moss_align_reset(&align);
    ORB_TEST_NEAR(orb_moss_align_get_rate_wps(&align), ORB_MOSS_ALIGN_DEFAULT_RATE_WPS, 1e-4);
}

static void test_b2_align_bind_audio_preserves_early_text(void)
{
    orb_moss_align_t align;
    orb_moss_align_reset(&align);

    /* Text arrives before audio.started for the same run_id */
    orb_moss_align_on_text(&align, "run-early", "提前到达", true);
    ORB_TEST_EQ_INT(align.char_count, 4);
    ORB_TEST_CHECK(!align.audio_started);
    /* Must not advance before audio actually starts */
    ORB_TEST_EQ_INT(orb_moss_align_update(&align, 500U, 500U), 0);

    /* Same-run audio.started binds audio without wiping arrived text */
    orb_moss_align_bind_audio_start(&align, "run-early");
    ORB_TEST_CHECK(align.audio_started);
    ORB_TEST_EQ_INT(align.char_count, 4);
    ORB_TEST_CHECK(align.text_done);

    orb_moss_align_on_audio_chunk(&align, "run-early", 1000U);
    orb_moss_align_on_audio_done(&align, "run-early");
    size_t s1 = orb_moss_align_update(&align, 300U, 300U);
    ORB_TEST_CHECK(s1 >= 1 && s1 <= 4);
    size_t s2 = orb_moss_align_update(&align, 1000U, 700U);
    ORB_TEST_EQ_INT(s2, 4);
}

static void test_i3_align_interrupted_null_or_empty_preserves_frozen(void)
{
    orb_moss_align_t align;
    orb_moss_align_reset(&align);
    orb_moss_align_start_run(&align, "run-i3");
    orb_moss_align_on_audio_chunk(&align, "run-i3", 2000U);
    orb_moss_align_on_text(&align, "run-i3", "第一轮没有说完", false);
    (void)orb_moss_align_update(&align, 800U, 800U);
    size_t frozen = orb_moss_align_freeze(&align, "run-i3", 800U);
    ORB_TEST_CHECK(frozen >= 2);

    /* Missing (NULL) or empty interrupted text must NOT clamp frozen count to 0 */
    ORB_TEST_EQ_INT(orb_moss_align_on_interrupted_text(&align, "run-i3", NULL), frozen);
    ORB_TEST_EQ_INT(orb_moss_align_on_interrupted_text(&align, "run-i3", ""), frozen);
    /* Valid shorter prefix still clamps down */
    ORB_TEST_EQ_INT(orb_moss_align_on_interrupted_text(&align, "run-i3", "第一"), 2);
}

static void test_b4_align_covers_511_codepoints_and_utf8_boundary(void)
{
    /* 1. 260 ASCII characters (> old 256 limit, well within 511-byte ticker cap) */
    char ascii260[261];
    for (size_t i = 0; i < 260U; i++) {
        ascii260[i] = (char)('a' + (i % 26U));
    }
    ascii260[260] = '\0';

    char clean[ORB_MOSS_ALIGN_MAX_CHARS + 1U];
    size_t clean_bytes = orb_moss_sanitize_subtitle(ascii260, clean, sizeof(clean));
    ORB_TEST_EQ_INT(clean_bytes, 260);

    orb_moss_align_t align;
    orb_moss_align_reset(&align);
    orb_moss_align_start_run(&align, "run-b4-260");
    orb_moss_align_on_audio_chunk(&align, "run-b4-260", 20000U);
    orb_moss_align_on_text(&align, "run-b4-260", clean, true);
    orb_moss_align_on_audio_done(&align, "run-b4-260");
    ORB_TEST_EQ_INT(align.char_count, 260);

    size_t spoken = 0;
    for (uint32_t t = 500; t <= 22000; t += 500) {
        spoken = orb_moss_align_update(&align, t > 20000 ? 20000 : t, 500U);
    }
    ORB_TEST_EQ_INT(spoken, 260);

    /* 2. Maximum 511 ASCII codepoints (exact ORB_MOSS_TICKER_TEXT_CAP - 1 boundary) */
    char ascii550[551];
    for (size_t i = 0; i < 550U; i++) {
        ascii550[i] = (char)('A' + (i % 26U));
    }
    ascii550[550] = '\0';
    clean_bytes = orb_moss_sanitize_subtitle(ascii550, clean, sizeof(clean));
    ORB_TEST_EQ_INT(clean_bytes, 511);

    orb_moss_align_start_run(&align, "run-b4-511");
    orb_moss_align_on_audio_chunk(&align, "run-b4-511", 35000U);
    orb_moss_align_on_text(&align, "run-b4-511", clean, true);
    orb_moss_align_on_audio_done(&align, "run-b4-511");
    ORB_TEST_EQ_INT(align.char_count, 511);
    for (uint32_t t = 500; t <= 38000; t += 500) {
        spoken = orb_moss_align_update(&align, t > 35000 ? 35000 : t, 500U);
    }
    ORB_TEST_EQ_INT(spoken, 511);

    /* 3. Mixed CJK + ASCII + emojis straddling 511-byte cap: must truncate strictly at
     *    UTF-8 boundary without dropping a 3-byte char to append a later 1-byte char. */
    char mixed[768];
    size_t pos = 0;
    /* Leading emojis (stripped cleanly) */
    const char *lead = "🎉😀";
    memcpy(mixed + pos, lead, strlen(lead));
    pos += strlen(lead);
    /* 169 Hanzi ("好", 3 B each = 507 B) + 1 Hanzi ("圆", 3 B => 510 B) + 1 Hanzi ("星", 3 B => 513 B, overflows!) + "Z" */
    for (size_t i = 0; i < 169U; i++) {
        memcpy(mixed + pos, "好", 3);
        pos += 3;
    }
    memcpy(mixed + pos, "圆星Z", 7);
    pos += 7;
    mixed[pos] = '\0';

    clean_bytes = orb_moss_sanitize_subtitle(mixed, clean, sizeof(clean));
    ORB_TEST_EQ_INT(clean_bytes, 510); /* 170 Hanzi * 3 B; '星' stopped loop so trailing 'Z' is NOT appended */
    ORB_TEST_CHECK(clean[clean_bytes - 1] != 'Z');
    size_t measured_chars = 0;
    (void)orb_moss_align_measure_text(clean, &measured_chars);
    ORB_TEST_EQ_INT(measured_chars, 170);

    orb_moss_align_start_run(&align, "run-b4-mix");
    orb_moss_align_on_text(&align, "run-b4-mix", clean, true);
    ORB_TEST_EQ_INT(align.char_count, 170);

    /* 4. Mixed CJK + ASCII exceeding 256 codepoints while fitting under 511 bytes:
     *    60 Hanzi (180 B) + 240 ASCII (240 B) + emoji -> 300 codepoints in 420 B */
    pos = 0;
    for (size_t i = 0; i < 60U; i++) {
        memcpy(mixed + pos, "中", 3);
        pos += 3;
    }
    memcpy(mixed + pos, "😊", 4);
    pos += 4;
    for (size_t i = 0; i < 240U; i++) {
        mixed[pos++] = (char)('a' + (i % 26U));
    }
    mixed[pos] = '\0';
    clean_bytes = orb_moss_sanitize_subtitle(mixed, clean, sizeof(clean));
    ORB_TEST_EQ_INT(clean_bytes, 420);
    orb_moss_align_start_run(&align, "run-b4-mix300");
    orb_moss_align_on_audio_chunk(&align, "run-b4-mix300", 30000U);
    orb_moss_align_on_text(&align, "run-b4-mix300", clean, true);
    orb_moss_align_on_audio_done(&align, "run-b4-mix300");
    ORB_TEST_EQ_INT(align.char_count, 300);
    for (uint32_t t = 500; t <= 33000; t += 500) {
        spoken = orb_moss_align_update(&align, t > 30000 ? 30000 : t, 500U);
    }
    ORB_TEST_EQ_INT(spoken, 300);
}

int main(void)
{
    ORB_TEST_RUN(test_char_weights);
    ORB_TEST_RUN(test_live_probe_replay_long_run);
    ORB_TEST_RUN(test_live_probe_barge_in_freeze);
    ORB_TEST_RUN(test_revision_shortening);
    ORB_TEST_RUN(test_rate_limit_and_underrun_pause);
    ORB_TEST_RUN(test_run_switch_and_reset);
    ORB_TEST_RUN(test_real_live_log_accuracy_regression);
    ORB_TEST_RUN(test_i2_ema_learns_only_after_natural_local_playback);
    ORB_TEST_RUN(test_b4_align_covers_511_codepoints_and_utf8_boundary);
    ORB_TEST_RUN(test_b2_align_bind_audio_preserves_early_text);
    ORB_TEST_RUN(test_i3_align_interrupted_null_or_empty_preserves_frozen);
    ORB_TEST_SUMMARY("test_moss_align");
}
