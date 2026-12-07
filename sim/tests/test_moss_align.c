#include "orb_test.h"
#include "apps/moss/orb_moss_align.h"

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
                /* Simulate device only played 600 ms when barge-in stop arrived */
                frozen_pos = orb_moss_align_freeze(&align, e->run_id, 600U);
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
                       "expected frozen between 1..2 chars at 600ms, got %zu", frozen_pos);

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

    /* Switching to run-2 clears old anchors & progress */
    orb_moss_align_start_run(&align, "run-2");
    ORB_TEST_EQ_INT(align.spoken_chars, 0);
    ORB_TEST_EQ_INT(align.char_count, 0);
    ORB_TEST_EQ_INT(align.anchor_count, 1);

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

int main(void)
{
    ORB_TEST_RUN(test_char_weights);
    ORB_TEST_RUN(test_live_probe_replay_long_run);
    ORB_TEST_RUN(test_live_probe_barge_in_freeze);
    ORB_TEST_RUN(test_revision_shortening);
    ORB_TEST_RUN(test_rate_limit_and_underrun_pause);
    ORB_TEST_RUN(test_run_switch_and_reset);
    ORB_TEST_SUMMARY("test_moss_align");
}
