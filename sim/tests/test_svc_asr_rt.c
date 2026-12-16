#include "orb_test.h"
#include "mock_orb_net.h"
#include "svc_asr_rt.h"
#include "svc_asr_rt_internal.h"

#include "cJSON.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SEGS 32

typedef struct {
    char   segment_id[32];
    int    partial_count;
    int    last_rev;
    int    done_count;
    char   speaker_history[8][32];
    int    speaker_history_len;
    char   final_speaker[32];
    char   final_speaker_status[32];
    char   final_text[512];
} seg_obs_t;

typedef struct {
    int    ready_count;
    char   session_id[96];
    char   task_id[96];

    int    total_partials;
    int    total_dones;
    int    rev_monotonic_violations;

    seg_obs_t segs[MAX_SEGS];
    int       seg_count;

    int    completed_count;
    int    completed_seg_count;
    double completed_dur_s;
    int    error_count;
    int    audio_drop_events;
    size_t audio_drop_bytes;
} asr_obs_t;

static seg_obs_t *obs_find_seg(asr_obs_t *o, const char *seg_id, bool create)
{
    for (int i = 0; i < o->seg_count; i++) {
        if (strcmp(o->segs[i].segment_id, seg_id) == 0) {
            return &o->segs[i];
        }
    }
    if (!create || o->seg_count >= MAX_SEGS) return NULL;
    seg_obs_t *s = &o->segs[o->seg_count++];
    memset(s, 0, sizeof(*s));
    s->last_rev = -1;
    snprintf(s->segment_id, sizeof(s->segment_id), "%s", seg_id);
    return s;
}

static void obs_on_ready(const char *session_id, const char *task_id, void *ud)
{
    asr_obs_t *o = (asr_obs_t *)ud;
    o->ready_count++;
    snprintf(o->session_id, sizeof(o->session_id), "%s", session_id ? session_id : "");
    snprintf(o->task_id, sizeof(o->task_id), "%s", task_id ? task_id : "");
}

static void obs_on_segment(const svc_asr_segment_t *seg, void *ud)
{
    asr_obs_t *o = (asr_obs_t *)ud;
    seg_obs_t *s = obs_find_seg(o, seg->segment_id, true);
    if (!s) return;

    if (!seg->is_final) {
        o->total_partials++;
        if (seg->revision <= s->last_rev) {
            o->rev_monotonic_violations++;
        }
        s->last_rev = seg->revision;
        s->partial_count++;
    } else {
        o->total_dones++;
        s->done_count++;
        snprintf(s->final_speaker, sizeof(s->final_speaker), "%s", seg->speaker);
        snprintf(s->final_speaker_status, sizeof(s->final_speaker_status), "%s", seg->speaker_status);
        snprintf(s->final_text, sizeof(s->final_text), "%s", seg->text ? seg->text : "");
    }

    if (seg->speaker[0] != '\0') {
        bool changed = (s->speaker_history_len == 0) ||
                       (strcmp(s->speaker_history[s->speaker_history_len - 1], seg->speaker) != 0);
        if (changed && s->speaker_history_len < 8) {
            snprintf(s->speaker_history[s->speaker_history_len++], 32, "%s", seg->speaker);
        }
    }
}

static void obs_on_completed(int seg_count, double dur_s, void *ud)
{
    asr_obs_t *o = (asr_obs_t *)ud;
    o->completed_count++;
    o->completed_seg_count = seg_count;
    o->completed_dur_s = dur_s;
}

static void obs_on_error(const char *code, const char *msg, void *ud)
{
    (void)code;
    (void)msg;
    asr_obs_t *o = (asr_obs_t *)ud;
    o->error_count++;
}

static void obs_on_audio_drop(size_t dropped_pcm_bytes, void *ud)
{
    asr_obs_t *o = (asr_obs_t *)ud;
    o->audio_drop_events++;
    o->audio_drop_bytes += dropped_pcm_bytes;
}

static void assert_session_stop_json_no_event_id(const char *json_str)
{
    ORB_TEST_CHECK(json_str != NULL);
    ORB_TEST_CHECK(strstr(json_str, "event_id") == NULL);

    cJSON *root = cJSON_Parse(json_str);
    ORB_TEST_CHECK(root != NULL);
    ORB_TEST_CHECK(cJSON_IsObject(root));

    const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(root, "type");
    ORB_TEST_CHECK(cJSON_IsString(jtype));
    ORB_TEST_EQ_STR(jtype->valuestring, "session.stop");
    ORB_TEST_CHECK(cJSON_GetObjectItemCaseSensitive(root, "event_id") == NULL);
    ORB_TEST_EQ_INT(cJSON_GetArraySize(root), 1);

    cJSON_Delete(root);
}

static void test_asr_probe_jsonl_replay(void)
{
    char path[512];
    ORB_TEST_CHECK(orb_test_find_repo_file("docs/probe-logs/asr_probe.jsonl", path, sizeof(path)));

    FILE *fp = fopen(path, "r");
    ORB_TEST_CHECK(fp != NULL);

    mock_net_reset();
    asr_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    static const char *k_terms[] = { "Orb Badge", "ESP32-S3", "PCM", "Markdown" };
    svc_asr_rt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.keyterms = k_terms;
    cfg.keyterm_count = 4;
    cfg.cbs.on_ready = obs_on_ready;
    cfg.cbs.on_segment = obs_on_segment;
    cfg.cbs.on_completed = obs_on_completed;
    cfg.cbs.on_error = obs_on_error;
    cfg.user_data = &obs;

    svc_asr_rt_t *asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);
    ORB_TEST_CHECK(strstr(mock_ws_last_url(), "moss-transcribe-diarize-flash-2026-09-02") != NULL);
    ORB_TEST_CHECK(strstr(mock_ws_last_url(), "keyterms=") != NULL);

    char line[8192];
    int rx_events = 0;
    while (fgets(line, sizeof(line), fp)) {
        cJSON *rec = cJSON_Parse(line);
        if (!rec) continue;
        const cJSON *jlt = cJSON_GetObjectItemCaseSensitive(rec, "log_type");
        const char *lt = (cJSON_IsString(jlt) && jlt->valuestring) ? jlt->valuestring : "";

        if (strcmp(lt, "ws_rx_json") == 0) {
            const cJSON *evt = cJSON_GetObjectItemCaseSensitive(rec, "event");
            if (evt) {
                char *raw = cJSON_PrintUnformatted(evt);
                ORB_TEST_CHECK(raw != NULL);
                mock_ws_emit_text(raw, strlen(raw));
                free(raw);
                rx_events++;
            }
        } else if (strcmp(lt, "ws_tx_json") == 0) {
            const cJSON *evt = cJSON_GetObjectItemCaseSensitive(rec, "event");
            const cJSON *jt = evt ? cJSON_GetObjectItemCaseSensitive(evt, "type") : NULL;
            if (cJSON_IsString(jt) && strcmp(jt->valuestring, "session.stop") == 0) {
                ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
            }
        }
        cJSON_Delete(rec);
    }
    fclose(fp);

    /* 1. Session ready & completed */
    ORB_TEST_CHECK(rx_events >= 90);
    ORB_TEST_EQ_INT(obs.ready_count, 1);
    ORB_TEST_EQ_STR(obs.session_id, "session_b2bb4b0a-a592-46b3-acd5-c78983976732");
    ORB_TEST_EQ_STR(obs.task_id, "b2bb4b0a-a592-46b3-acd5-c78983976732");
    ORB_TEST_CHECK(svc_asr_rt_is_ready(asr));
    ORB_TEST_EQ_INT(obs.completed_count, 1);
    ORB_TEST_EQ_INT(obs.completed_seg_count, 15);
    ORB_TEST_NEAR(obs.completed_dur_s, 65.88, 1e-3);
    ORB_TEST_CHECK(svc_asr_rt_is_completed(asr));
    ORB_TEST_EQ_INT(obs.error_count, 0);

    /* 2. All 15 segments finalized with done overwrite & monotonic revisions */
    ORB_TEST_EQ_INT(obs.seg_count, 15);
    ORB_TEST_EQ_INT(obs.total_dones, 15);
    ORB_TEST_EQ_INT(obs.rev_monotonic_violations, 0);
    for (int i = 0; i < obs.seg_count; i++) {
        ORB_TEST_EQ_INT(obs.segs[i].done_count, 1);
        ORB_TEST_CHECK(obs.segs[i].final_text[0] != '\0');
    }

    /* 3. Verify done overwrote partial text on seg_0001 and seg_0015 */
    seg_obs_t *s1 = obs_find_seg(&obs, "seg_0001", false);
    ORB_TEST_CHECK(s1 != NULL);
    ORB_TEST_EQ_INT(s1->partial_count, 8);
    ORB_TEST_EQ_STR(s1->final_text, "大家好，今天同步一下Orb Badge桌面小圆屏项目第一阶段的进展。");
    ORB_TEST_EQ_STR(s1->final_speaker, "S01");

    seg_obs_t *s15 = obs_find_seg(&obs, "seg_0015", false);
    ORB_TEST_CHECK(s15 != NULL);
    ORB_TEST_EQ_INT(s15->partial_count, 7);
    ORB_TEST_EQ_STR(s15->final_text, "好的，今天下午就把证书链核对清楚，没别的问题就先散会吧。");
    ORB_TEST_EQ_STR(s15->final_speaker, "S03");
    ORB_TEST_EQ_STR(s15->final_speaker_status, "unresolved");

    /* 4. Verify mid-segment speaker corrections: S03 -> S01 on seg_0004 & seg_0009 */
    seg_obs_t *s4 = obs_find_seg(&obs, "seg_0004", false);
    ORB_TEST_CHECK(s4 != NULL);
    ORB_TEST_EQ_INT(s4->speaker_history_len, 2);
    ORB_TEST_EQ_STR(s4->speaker_history[0], "S03");
    ORB_TEST_EQ_STR(s4->speaker_history[1], "S01");
    ORB_TEST_EQ_STR(s4->final_speaker, "S01");

    seg_obs_t *s9 = obs_find_seg(&obs, "seg_0009", false);
    ORB_TEST_CHECK(s9 != NULL);
    ORB_TEST_EQ_INT(s9->speaker_history_len, 2);
    ORB_TEST_EQ_STR(s9->speaker_history[0], "S03");
    ORB_TEST_EQ_STR(s9->speaker_history[1], "S01");
    ORB_TEST_EQ_STR(s9->final_speaker, "S01");

    /* 5. Verify speaker + speaker_status:"unresolved" coexistence on seg_0007 */
    seg_obs_t *s7 = obs_find_seg(&obs, "seg_0007", false);
    ORB_TEST_CHECK(s7 != NULL);
    ORB_TEST_EQ_STR(s7->final_speaker, "S03");
    ORB_TEST_EQ_STR(s7->final_speaker_status, "unresolved");

    /* 6. Verify session.stop wire payload has NO event_id */
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 1);
    assert_session_stop_json_no_event_id(mock_ws_tx_text(0));

    svc_asr_rt_destroy(asr);
    mock_net_reset();
}

static void test_asr_partial_revision_gating_and_done_override(void)
{
    mock_net_reset();
    asr_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    svc_asr_rt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cbs.on_segment = obs_on_segment;
    cfg.user_data = &obs;

    svc_asr_rt_t *asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);

    /* rev 1 -> accepted */
    const char *p1 = "{\"type\":\"transcript.segment.partial\",\"segment_id\":\"seg_0001\",\"revision\":1,\"start\":0,\"end\":1.0,\"text\":\"你好\"}";
    svc_asr_rt_handle_text_event(asr, p1, strlen(p1));
    ORB_TEST_EQ_INT(obs.total_partials, 1);

    /* rev 3 with S03 -> accepted */
    const char *p3 = "{\"type\":\"transcript.segment.partial\",\"segment_id\":\"seg_0001\",\"revision\":3,\"start\":0,\"end\":2.0,\"text\":\"你好世界\",\"speaker\":\"S03\"}";
    svc_asr_rt_handle_text_event(asr, p3, strlen(p3));
    ORB_TEST_EQ_INT(obs.total_partials, 2);

    /* Duplicate rev 3 -> MUST BE REJECTED */
    const char *p3_dup = "{\"type\":\"transcript.segment.partial\",\"segment_id\":\"seg_0001\",\"revision\":3,\"start\":0,\"end\":2.0,\"text\":\"重复旧版\",\"speaker\":\"S03\"}";
    svc_asr_rt_handle_text_event(asr, p3_dup, strlen(p3_dup));
    ORB_TEST_EQ_INT(obs.total_partials, 2);

    /* Out-of-order older rev 2 -> MUST BE REJECTED */
    const char *p2_old = "{\"type\":\"transcript.segment.partial\",\"segment_id\":\"seg_0001\",\"revision\":2,\"start\":0,\"end\":1.5,\"text\":\"倒退版本\"}";
    svc_asr_rt_handle_text_event(asr, p2_old, strlen(p2_old));
    ORB_TEST_EQ_INT(obs.total_partials, 2);

    /* Strictly larger rev 4 with speaker correction S03 -> S01 -> accepted */
    const char *p4 = "{\"type\":\"transcript.segment.partial\",\"segment_id\":\"seg_0001\",\"revision\":4,\"start\":0,\"end\":2.5,\"text\":\"你好世界！\",\"speaker\":\"S01\"}";
    svc_asr_rt_handle_text_event(asr, p4, strlen(p4));
    ORB_TEST_EQ_INT(obs.total_partials, 3);

    /* done (no revision field) -> ALWAYS overwrites */
    const char *d1 = "{\"type\":\"transcript.segment.done\",\"segment_id\":\"seg_0001\",\"start\":0,\"end\":3.0,\"text\":\"你好世界，定稿。\",\"speaker\":\"S01\"}";
    svc_asr_rt_handle_text_event(asr, d1, strlen(d1));
    ORB_TEST_EQ_INT(obs.total_dones, 1);

    /* Late partial rev 5 AFTER done -> MUST BE REJECTED */
    const char *p5_late = "{\"type\":\"transcript.segment.partial\",\"segment_id\":\"seg_0001\",\"revision\":5,\"start\":0,\"end\":3.1,\"text\":\"晚到草稿\",\"speaker\":\"S02\"}";
    svc_asr_rt_handle_text_event(asr, p5_late, strlen(p5_late));
    ORB_TEST_EQ_INT(obs.total_partials, 3);

    /* Independent segment seg_0002 still accepts rev 1 */
    const char *s2_p1 = "{\"type\":\"transcript.segment.partial\",\"segment_id\":\"seg_0002\",\"revision\":1,\"start\":3.2,\"end\":4.0,\"text\":\"下一句\"}";
    svc_asr_rt_handle_text_event(asr, s2_p1, strlen(s2_p1));
    ORB_TEST_EQ_INT(obs.total_partials, 4);

    seg_obs_t *seg1 = obs_find_seg(&obs, "seg_0001", false);
    ORB_TEST_CHECK(seg1 != NULL);
    ORB_TEST_EQ_INT(seg1->speaker_history_len, 2);
    ORB_TEST_EQ_STR(seg1->speaker_history[0], "S03");
    ORB_TEST_EQ_STR(seg1->speaker_history[1], "S01");
    ORB_TEST_EQ_STR(seg1->final_text, "你好世界，定稿。");
    ORB_TEST_EQ_INT(obs.rev_monotonic_violations, 0);

    svc_asr_rt_destroy(asr);
    mock_net_reset();
}

static void test_asr_pcm_chunking_and_stop_payload(void)
{
    /* Pure helper check */
    assert_session_stop_json_no_event_id(svc_asr_rt_stop_payload());

    mock_net_reset();
    svc_asr_rt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    svc_asr_rt_t *asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);

    /* Feed 3500B -> 2 full 1600B chunks sent immediately, 300B staged */
    uint8_t pcm[3500];
    for (size_t i = 0; i < sizeof(pcm); i++) pcm[i] = (uint8_t)(i & 0xFFu);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, pcm, sizeof(pcm)), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2);

    cJSON *j0 = cJSON_Parse(mock_ws_tx_text(0));
    ORB_TEST_CHECK(j0 != NULL);
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(j0, "type")->valuestring,
                    "input_audio_buffer.append");
    const cJSON *jaudio = cJSON_GetObjectItemCaseSensitive(j0, "audio");
    ORB_TEST_CHECK(cJSON_IsString(jaudio));
    ORB_TEST_EQ_INT(strlen(jaudio->valuestring), 2136); /* Base64(1600B) = ceil(1600/3)*4 */
    cJSON_Delete(j0);

    /* Stop flushes 300B tail chunk + sends bare {"type":"session.stop"} */
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 4);

    cJSON *jtail = cJSON_Parse(mock_ws_tx_text(2));
    ORB_TEST_CHECK(jtail != NULL);
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jtail, "type")->valuestring,
                    "input_audio_buffer.append");
    ORB_TEST_EQ_INT(strlen(cJSON_GetObjectItemCaseSensitive(jtail, "audio")->valuestring), 400); /* Base64(300B) */
    cJSON_Delete(jtail);

    assert_session_stop_json_no_event_id(mock_ws_tx_text(3));

    /* Feeding PCM after stop returns closed */
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, pcm, 160), ORB_NET_ERR_CLOSED);

    svc_asr_rt_destroy(asr);
    mock_net_reset();
}

static void test_asr_backpressure_tail_and_stop_retry_and_control_quota(void)
{
    uint8_t chunk[SVC_ASR_RT_CHUNK_BYTES];
    for (size_t i = 0; i < sizeof(chunk); i++) chunk[i] = (uint8_t)(i & 0xFFu);

    /* A. ASR Base64 text audio MUST use ORB_WS_TX_AUDIO and NEVER consume CONTROL quota. */
    mock_net_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);
    svc_asr_rt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    svc_asr_rt_t *asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);

    for (int i = 0; i < 32; i++) {
        ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_OK);
    }
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 32);
    for (size_t i = 0; i < 32; i++) {
        ORB_TEST_EQ_INT(mock_ws_tx_text_class(i), ORB_WS_TX_AUDIO);
    }
    /* 33rd audio chunk hits audio quota backpressure */
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(mock_ws_fifo_audio_depth(), 32);

    /* session.stop uses ORB_WS_TX_CONTROL -> MUST succeed immediately even when audio is full! */
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 33);
    ORB_TEST_EQ_INT(mock_ws_tx_text_class(32), ORB_WS_TX_CONTROL);
    assert_session_stop_json_no_event_id(mock_ws_tx_text(32));
    svc_asr_rt_destroy(asr);

    /* B. Tail PCM enqueue failure on svc_asr_rt_stop MUST keep tail & stop_sent=false for retry */
    mock_net_reset();
    asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, 300), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 0);

    mock_ws_set_fail_next_audio(1, ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 0); /* Neither tail nor session.stop sent */

    /* Retry svc_asr_rt_stop -> sends 300B tail FIRST, then bare session.stop */
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2);
    cJSON *jtail = cJSON_Parse(mock_ws_tx_text(0));
    ORB_TEST_CHECK(jtail != NULL);
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jtail, "type")->valuestring,
                    "input_audio_buffer.append");
    ORB_TEST_EQ_INT(strlen(cJSON_GetObjectItemCaseSensitive(jtail, "audio")->valuestring), 400);
    cJSON_Delete(jtail);
    assert_session_stop_json_no_event_id(mock_ws_tx_text(1));
    /* Subsequent call is idempotent */
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2);
    svc_asr_rt_destroy(asr);

    /* C. session.stop failure AFTER tail succeeds -> retry sends ONLY session.stop (no duplicate tail) */
    mock_net_reset();
    asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, 300), ORB_NET_OK);
    mock_ws_set_fail_on_substring("session.stop", 1, ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 1); /* Tail sent, stop NOT sent */

    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2); /* Only stop sent on retry */
    assert_session_stop_json_no_event_id(mock_ws_tx_text(1));
    svc_asr_rt_destroy(asr);

    /* D. feed_pcm backpressure with pre-buffered partial tail preserves buffer atomically for retry */
    mock_net_reset();
    asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, 300), ORB_NET_OK);
    mock_ws_set_fail_next_audio(1, ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 0);

    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 1);
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 3); /* 1600B chunk + 300B tail + session.stop */
    assert_session_stop_json_no_event_id(mock_ws_tx_text(2));

    svc_asr_rt_destroy(asr);
    mock_net_reset();
}

static void test_asr_stop_preemptive_tx_failure_not_overwritten(void)
{
    mock_net_reset();
    asr_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    svc_asr_rt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cbs.on_error = obs_on_error;
    cfg.user_data = &obs;

    svc_asr_rt_t *asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_IDLE);

    /* Simulate TX callback firing FAILED before orb_ws_send_text() returns to caller */
    mock_ws_set_sync_ctrl_write_fail_next(1, ORB_NET_ERR_IO);
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_ERR_IO);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 1);
    ORB_TEST_EQ_INT(obs.error_count, 1);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_FAILED);

    /* Retry MUST actually send a second session.stop (pre-fix bug overwrote stop_sent=true!) */
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_SENT);
    assert_session_stop_json_no_event_id(mock_ws_tx_text(1));

    /* Subsequent stop after confirmed SENT is an idempotent no-op */
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2);

    svc_asr_rt_destroy(asr);
    mock_net_reset();
}

static void test_asr_stop_enqueued_vs_sent_frame_correlation_and_drop_on_close(void)
{
    uint8_t chunk[SVC_ASR_RT_CHUNK_BYTES];
    memset(chunk, 0x2A, sizeof(chunk));

    /* A. Distinguish ENQUEUED vs SENT, ignore audio / mismatched control receipts, retry on wire FAILED */
    mock_net_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);
    asr_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    svc_asr_rt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cbs.on_error = obs_on_error;
    cfg.cbs.on_audio_drop = obs_on_audio_drop;
    cfg.user_data = &obs;

    svc_asr_rt_t *asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_ENQUEUED);

    /* Duplicate stop while ENQUEUED does NOT enqueue a second frame */
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 2);

    /* Failing the queued AUDIO frame MUST account dropped PCM bytes without corrupting session.stop state */
    ORB_TEST_EQ_INT(mock_ws_fifo_drain(1, true), 1);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_ENQUEUED);
    ORB_TEST_EQ_INT(obs.error_count, 0);
    ORB_TEST_EQ_INT(obs.audio_drop_events, 1);
    ORB_TEST_EQ_INT(obs.audio_drop_bytes, SVC_ASR_RT_CHUNK_BYTES);
    ORB_TEST_EQ_INT(svc_asr_rt_dropped_audio_bytes(asr), SVC_ASR_RT_CHUNK_BYTES);

    /* Mismatched-length control receipt MUST NOT match or corrupt session.stop state */
    orb_ws_tx_result_t bogus = {
        .tx_class = ORB_WS_TX_CONTROL,
        .binary = false,
        .len = 999,
        .outcome = ORB_WS_TX_OUTCOME_FAILED,
        .err_code = ORB_NET_ERR_IO,
    };
    svc_asr_rt_handle_tx_result(asr, &bogus);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_ENQUEUED);
    ORB_TEST_EQ_INT(obs.error_count, 0);

    /* Now drain the real session.stop with wire failure -> transitions to FAILED */
    ORB_TEST_EQ_INT(mock_ws_fifo_drain(1, true), 1);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_FAILED);
    ORB_TEST_EQ_INT(obs.error_count, 1);

    /* Retry enqueues fresh session.stop -> ENQUEUED -> drain SENT -> confirmed SENT */
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 3);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_ENQUEUED);
    ORB_TEST_EQ_INT(mock_ws_fifo_drain(1, false), 1);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_SENT);
    assert_session_stop_json_no_event_id(mock_ws_tx_text(2));
    svc_asr_rt_destroy(asr);

    /* B. Socket closes while session.stop is still in FIFO -> DROPPED marks FAILED & closed=true */
    mock_net_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);
    memset(&obs, 0, sizeof(obs));
    asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_ENQUEUED);
    ORB_TEST_CHECK(!svc_asr_rt_is_closed(asr));

    mock_ws_emit_closed(1006, "reset");
    ORB_TEST_CHECK(svc_asr_rt_is_closed(asr));
    ORB_TEST_EQ_INT(svc_asr_rt_stop_state(asr), SVC_ASR_STOP_FAILED);
    ORB_TEST_EQ_INT(obs.error_count, 1);
    ORB_TEST_EQ_INT(svc_asr_rt_stop(asr), ORB_NET_ERR_CLOSED);

    svc_asr_rt_destroy(asr);
    mock_net_reset();
}

static void test_asr_audio_tx_receipt_failed_dropped_and_destroy_settlement(void)
{
    uint8_t chunk[SVC_ASR_RT_CHUNK_BYTES];
    memset(chunk, 0x5A, sizeof(chunk));

    /* A. SENT = 0 drop, FAILED = exact PCM bytes, QUEUE_FULL rollback = 0 drop,
     *    close DROPPED = exact remaining queued PCM bytes (no double count on destroy) */
    mock_net_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);
    asr_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    svc_asr_rt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cbs.on_error = obs_on_error;
    cfg.cbs.on_audio_drop = obs_on_audio_drop;
    cfg.user_data = &obs;

    svc_asr_rt_t *asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);

    /* Transient QUEUE_FULL rejection must NOT count as a dropped audio frame */
    mock_ws_set_fail_next_audio(1, ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(obs.audio_drop_events, 0);
    ORB_TEST_EQ_INT(obs.audio_drop_bytes, 0);
    ORB_TEST_EQ_INT(svc_asr_rt_dropped_audio_bytes(asr), 0);

    /* Enqueue 3 full chunks (3 * 1600 B): #1 SENT, #2 FAILED, #3 DROPPED on WS close */
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_OK);
    ORB_TEST_EQ_INT(mock_ws_tx_count(), 3);

    ORB_TEST_EQ_INT(mock_ws_fifo_drain(1, false), 1); /* #1 SENT */
    ORB_TEST_EQ_INT(obs.audio_drop_events, 0);
    ORB_TEST_EQ_INT(obs.audio_drop_bytes, 0);

    ORB_TEST_EQ_INT(mock_ws_fifo_drain(1, true), 1); /* #2 FAILED -> +1600 B */
    ORB_TEST_EQ_INT(obs.audio_drop_events, 1);
    ORB_TEST_EQ_INT(obs.audio_drop_bytes, 1600);
    ORB_TEST_EQ_INT(svc_asr_rt_dropped_audio_bytes(asr), 1600);

    /* #3 still queued when socket closes -> DROPPED receipt accounts +1600 B */
    mock_ws_emit_closed(1006, "reset");
    ORB_TEST_EQ_INT(obs.audio_drop_events, 2);
    ORB_TEST_EQ_INT(obs.audio_drop_bytes, 3200);
    ORB_TEST_EQ_INT(svc_asr_rt_dropped_audio_bytes(asr), 3200);

    /* Destroy must NOT double-count frames already accounted via TX receipts */
    svc_asr_rt_destroy(asr);
    ORB_TEST_EQ_INT(obs.audio_drop_events, 2);
    ORB_TEST_EQ_INT(obs.audio_drop_bytes, 3200);

    /* B. Destroy settles unconfirmed queued FIFO audio + unflushed partial tail PCM */
    mock_net_reset();
    mock_ws_enable_fifo_quota(true, 48, 32);
    memset(&obs, 0, sizeof(obs));
    asr = svc_asr_rt_start(&cfg);
    ORB_TEST_CHECK(asr != NULL);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, sizeof(chunk)), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_asr_rt_feed_pcm(asr, chunk, 500), ORB_NET_OK);
    /* Still unconfirmed in FIFO (1600 B) + staged tail (500 B), no close event yet */
    ORB_TEST_EQ_INT(obs.audio_drop_bytes, 0);
    svc_asr_rt_destroy(asr);
    ORB_TEST_EQ_INT(obs.audio_drop_events, 1);
    ORB_TEST_EQ_INT(obs.audio_drop_bytes, 2100);
    mock_net_reset();
}

/* ---- Direct Host Tests of Firmware firmware/components/orb_net/orb_net_ws.c ---- */
#define ORB_NET_WS_HOST_TEST 1
#include "../../firmware/components/orb_net/orb_net_ws.c"

typedef struct {
    atomic_bool connected;
    atomic_int  connected_events;
    atomic_int  closed_events;
    atomic_uint last_close_code;
    atomic_int  tx_sent_ctrl;
    atomic_int  tx_sent_audio;
    atomic_int  tx_failed_ctrl;
    atomic_int  tx_failed_audio;
    atomic_int  tx_dropped_ctrl;
    atomic_int  tx_dropped_audio;
    pthread_mutex_t log_mu;
    orb_ws_tx_outcome_t outcomes[16];
    orb_ws_tx_class_t   classes[16];
    size_t              lens[16];
    size_t              outcome_count;
} fw_ws_r9_obs_t;

static void fw_ws_r9_on_event(orb_ws_t *ws, const orb_ws_event_t *evt, void *ud)
{
    (void)ws;
    fw_ws_r9_obs_t *o = (fw_ws_r9_obs_t *)ud;
    if (!o || !evt) return;
    if (evt->type == ORB_WS_EVT_CONNECTED) {
        atomic_store(&o->connected, true);
        atomic_fetch_add(&o->connected_events, 1);
    } else if (evt->type == ORB_WS_EVT_CLOSED) {
        atomic_store(&o->last_close_code, evt->close_code);
        atomic_fetch_add(&o->closed_events, 1);
    }
}

static void fw_ws_r9_on_tx_result(orb_ws_t *ws, const orb_ws_tx_result_t *res, void *ud)
{
    (void)ws;
    fw_ws_r9_obs_t *o = (fw_ws_r9_obs_t *)ud;
    if (!o || !res) return;
    pthread_mutex_lock(&o->log_mu);
    if (o->outcome_count < 16) {
        o->outcomes[o->outcome_count] = res->outcome;
        o->classes[o->outcome_count] = res->tx_class;
        o->lens[o->outcome_count] = res->len;
        o->outcome_count++;
    }
    pthread_mutex_unlock(&o->log_mu);

    if (res->outcome == ORB_WS_TX_OUTCOME_SENT) {
        if (res->tx_class == ORB_WS_TX_AUDIO) atomic_fetch_add(&o->tx_sent_audio, 1);
        else atomic_fetch_add(&o->tx_sent_ctrl, 1);
    } else if (res->outcome == ORB_WS_TX_OUTCOME_FAILED) {
        if (res->tx_class == ORB_WS_TX_AUDIO) atomic_fetch_add(&o->tx_failed_audio, 1);
        else atomic_fetch_add(&o->tx_failed_ctrl, 1);
    } else if (res->outcome == ORB_WS_TX_OUTCOME_DROPPED) {
        if (res->tx_class == ORB_WS_TX_AUDIO) atomic_fetch_add(&o->tx_dropped_audio, 1);
        else atomic_fetch_add(&o->tx_dropped_ctrl, 1);
    }
}

static void test_fw_orb_net_ws_zero_and_short_write_and_incomplete_close_receipts(void)
{
    /* A. ESP-IDF send returning 0 for positive-length frame (esp_websocket_client.c:742-768)
     *    MUST be reported as ORB_WS_TX_OUTCOME_FAILED, NOT SENT; trailing queued frame
     *    MUST be reported as ORB_WS_TX_OUTCOME_DROPPED in FIFO order. */
    fw_ws_harness_reset();
    fw_ws_r9_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    pthread_mutex_init(&obs.log_mu, NULL);

    orb_ws_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = "ws://127.0.0.1:9999/realtime";
    cfg.on_event = fw_ws_r9_on_event;
    cfg.on_tx_result = fw_ws_r9_on_tx_result;
    cfg.user_data = &obs;

    orb_ws_t *ws = fw_orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 100 && !atomic_load(&obs.connected); i++) fw_ws_sleep_ms(5);
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    const char *stop_msg = "{\"type\":\"session.stop\"}";
    const char *trail = "{\"type\":\"input_audio_buffer.append\",\"audio\":\"AAAA\"}";

    fw_ws_set_tx_gate(true);
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, stop_msg, strlen(stop_msg)), ORB_NET_OK);
    for (int i = 0; i < 100 && atomic_load(&g_fw_ws.tx_entered_send) < 1; i++) fw_ws_sleep_ms(5);
    ORB_TEST_EQ_INT(fw_orb_ws_send_text_ex(ws, trail, strlen(trail), ORB_WS_TX_AUDIO), ORB_NET_OK);

    pthread_mutex_lock(&g_fw_ws.gate_mu);
    g_fw_ws.send_return_zero_next = 1;
    g_fw_ws.hold_tx_gate = false;
    pthread_cond_broadcast(&g_fw_ws.gate_cv);
    pthread_mutex_unlock(&g_fw_ws.gate_mu);

    for (int i = 0; i < 200; i++) {
        pthread_mutex_lock(&obs.log_mu);
        size_t cnt = obs.outcome_count;
        pthread_mutex_unlock(&obs.log_mu);
        if (cnt >= 2 && atomic_load(&obs.closed_events) >= 1) break;
        fw_ws_sleep_ms(5);
    }

    orb_ws_tx_stats_t st;
    ORB_TEST_CHECK(fw_orb_ws_get_tx_stats(ws, &st));
    ORB_TEST_EQ_INT(st.sent_control, 0);
    ORB_TEST_EQ_INT(st.failed_control, 1);
    ORB_TEST_EQ_INT(st.dropped_on_close, 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_sent_ctrl), 0);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_failed_ctrl), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_dropped_audio), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.closed_events), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.last_close_code), 1006);
    /* Strict FIFO receipt order: session.stop FAILED first, trailing audio DROPPED second */
    pthread_mutex_lock(&obs.log_mu);
    ORB_TEST_EQ_INT(obs.outcome_count, 2);
    ORB_TEST_EQ_INT(obs.outcomes[0], ORB_WS_TX_OUTCOME_FAILED);
    ORB_TEST_EQ_INT(obs.classes[0], ORB_WS_TX_CONTROL);
    ORB_TEST_EQ_INT(obs.lens[0], strlen(stop_msg));
    ORB_TEST_EQ_INT(obs.outcomes[1], ORB_WS_TX_OUTCOME_DROPPED);
    ORB_TEST_EQ_INT(obs.classes[1], ORB_WS_TX_AUDIO);
    pthread_mutex_unlock(&obs.log_mu);
    fw_orb_ws_destroy(ws);
    pthread_mutex_destroy(&obs.log_mu);

    /* B. Short write (0 < r < len) MUST also be reported as FAILED, while 0-len returning 0 is SENT */
    fw_ws_harness_reset();
    memset(&obs, 0, sizeof(obs));
    pthread_mutex_init(&obs.log_mu, NULL);
    ws = fw_orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 100 && !atomic_load(&obs.connected); i++) fw_ws_sleep_ms(5);
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    /* Empty text frame (len == 0) returning 0 MUST succeed as SENT */
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, "", 0), ORB_NET_OK);
    for (int i = 0; i < 100 && atomic_load(&obs.tx_sent_ctrl) < 1; i++) fw_ws_sleep_ms(5);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_sent_ctrl), 1);

    /* Positive-length short write (r = len / 2) MUST be reported as FAILED */
    fw_ws_set_tx_gate(true);
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, stop_msg, strlen(stop_msg)), ORB_NET_OK);
    for (int i = 0; i < 100 && atomic_load(&g_fw_ws.tx_entered_send) < 2; i++) fw_ws_sleep_ms(5);
    pthread_mutex_lock(&g_fw_ws.gate_mu);
    g_fw_ws.send_short_write_next = 1;
    g_fw_ws.hold_tx_gate = false;
    pthread_cond_broadcast(&g_fw_ws.gate_cv);
    pthread_mutex_unlock(&g_fw_ws.gate_mu);
    for (int i = 0; i < 200 && atomic_load(&obs.tx_failed_ctrl) < 1; i++) fw_ws_sleep_ms(5);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_failed_ctrl), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_sent_ctrl), 1);
    fw_orb_ws_destroy(ws);
    pthread_mutex_destroy(&obs.log_mu);

    /* C. Incomplete close (close_with_code returns ESP_FAIL):
     *    must still finalize closed state with abnormal 1006 (not fake 1000) and mark disconnected */
    fw_ws_harness_reset();
    memset(&obs, 0, sizeof(obs));
    pthread_mutex_init(&obs.log_mu, NULL);
    g_fw_ws.close_fail_next = true;
    ws = fw_orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 100 && !atomic_load(&obs.connected); i++) fw_ws_sleep_ms(5);
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    ORB_TEST_EQ_INT(fw_orb_ws_close(ws, 1000, "done"), ORB_NET_OK);
    for (int i = 0; i < 200 && atomic_load(&obs.closed_events) < 1; i++) fw_ws_sleep_ms(5);
    ORB_TEST_EQ_INT(atomic_load(&obs.closed_events), 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.last_close_code), 1006);
    ORB_TEST_CHECK(!fw_orb_ws_is_connected(ws));
    fw_orb_ws_destroy(ws);
    pthread_mutex_destroy(&obs.log_mu);

    /* D. Close initiated BEFORE connection completes must NOT reopen on late CONNECTED */
    fw_ws_harness_reset();
    memset(&obs, 0, sizeof(obs));
    pthread_mutex_init(&obs.log_mu, NULL);
    fw_ws_set_connect_gate(true);
    ws = fw_orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    ORB_TEST_EQ_INT(fw_orb_ws_close(ws, 1000, "early close"), ORB_NET_OK);
    fw_ws_set_connect_gate(false);
    for (int i = 0; i < 200 && atomic_load(&obs.closed_events) < 1; i++) fw_ws_sleep_ms(5);
    ORB_TEST_EQ_INT(atomic_load(&obs.connected_events), 0);
    ORB_TEST_EQ_INT(atomic_load(&obs.closed_events), 1);
    ORB_TEST_CHECK(!fw_orb_ws_is_connected(ws));
    fw_orb_ws_destroy(ws);
    pthread_mutex_destroy(&obs.log_mu);

    ORB_TEST_EQ_INT(atomic_load(&g_fw_ws.uaf_violations), 0);
}

static void test_fw_orb_net_ws_lossless_audio_backpressure_and_fifo_order(void)
{
    /* Meeting ASR enables lossless_audio_tx = true:
     *  1. Full audio queue MUST return ORB_NET_ERR_QUEUE_FULL (0 stale evictions!)
     *  2. Control frame (session.stop) MUST still enqueue using reserved control quota
     *  3. Wire order MUST be strict FIFO: ALL queued audio frames hit wire BEFORE session.stop
     *     (preventing server close 1002 "invalid client event" and tail-word truncation)
     *  4. Abrupt close detaches queued lossless FIFO frames in FIFO order with DROPPED receipts */
    fw_ws_harness_reset();
    fw_ws_r9_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    pthread_mutex_init(&obs.log_mu, NULL);

    orb_ws_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = "ws://127.0.0.1:9999/realtime";
    cfg.on_event = fw_ws_r9_on_event;
    cfg.on_tx_result = fw_ws_r9_on_tx_result;
    cfg.user_data = &obs;
    cfg.lossless_audio_tx = true;

    orb_ws_t *ws = fw_orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 100 && !atomic_load(&obs.connected); i++) fw_ws_sleep_ms(5);
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    /* Hold TX gate on a priming audio frame so the lossless queue fills deterministically */
    fw_ws_set_tx_gate(true);
    const char *prime = "{\"type\":\"input_audio_buffer.append\",\"audio\":\"PRIME\"}";
    ORB_TEST_EQ_INT(fw_orb_ws_send_text_ex(ws, prime, strlen(prime), ORB_WS_TX_AUDIO), ORB_NET_OK);
    for (int i = 0; i < 100 && atomic_load(&g_fw_ws.tx_entered_send) < 1; i++) fw_ws_sleep_ms(5);

    /* Fill all ORB_WS_TX_LOSSLESS_AUDIO_MAX_ITEMS (24) queued audio slots with distinct first bytes */
    char audio_frame[256];
    for (uint32_t i = 0; i < ORB_WS_TX_LOSSLESS_AUDIO_MAX_ITEMS; i++) {
        int n = snprintf(audio_frame, sizeof(audio_frame),
                         "%c{\"type\":\"input_audio_buffer.append\",\"seq\":%u}",
                         (char)('A' + (i % 24U)), (unsigned)i);
        ORB_TEST_EQ_INT(fw_orb_ws_send_text_ex(ws, audio_frame, (size_t)n, ORB_WS_TX_AUDIO), ORB_NET_OK);
    }

    /* 25th queued audio frame MUST be rejected with QUEUE_FULL (NOT evicting oldest frame!) */
    const char *overflow = "Z{\"type\":\"input_audio_buffer.append\",\"seq\":99}";
    ORB_TEST_EQ_INT(fw_orb_ws_send_text_ex(ws, overflow, strlen(overflow), ORB_WS_TX_AUDIO),
                    ORB_NET_ERR_QUEUE_FULL);

    /* Reserved control quota still accepts session.stop immediately even while audio queue is full */
    const char *stop_msg = "{\"type\":\"session.stop\"}";
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, stop_msg, strlen(stop_msg)), ORB_NET_OK);

    /* Release TX gate and wait for all 25 audio + 1 control frames to hit wire */
    fw_ws_set_tx_gate(false);
    const uint32_t expected_audio = ORB_WS_TX_LOSSLESS_AUDIO_MAX_ITEMS + 1U;
    for (int i = 0; i < 300; i++) {
        if ((uint32_t)atomic_load(&obs.tx_sent_audio) >= expected_audio &&
            atomic_load(&obs.tx_sent_ctrl) >= 1) {
            break;
        }
        fw_ws_sleep_ms(5);
    }

    orb_ws_tx_stats_t st;
    ORB_TEST_CHECK(fw_orb_ws_get_tx_stats(ws, &st));
    ORB_TEST_EQ_INT(st.dropped_audio_stale, 0);
    ORB_TEST_EQ_INT(st.rejected_queue_full, 1);
    ORB_TEST_EQ_INT(st.sent_audio, (int)expected_audio);
    ORB_TEST_EQ_INT(st.sent_control, 1);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_dropped_audio), 0);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_sent_audio), (int)expected_audio);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_sent_ctrl), 1);

    /* Verify strict wire order: prime -> A..X (24 queued audio frames) -> '{' (session.stop) LAST! */
    pthread_mutex_lock(&g_fw_ws.trace_mu);
    ORB_TEST_EQ_INT(g_fw_ws.sent_log_len, expected_audio + 1U);
    ORB_TEST_EQ_INT(g_fw_ws.sent_log[0].first_byte, (uint8_t)'{'); /* prime */
    for (uint32_t i = 0; i < ORB_WS_TX_LOSSLESS_AUDIO_MAX_ITEMS; i++) {
        ORB_TEST_EQ_INT(g_fw_ws.sent_log[1U + i].first_byte, (uint8_t)('A' + (i % 24U)));
    }
    ORB_TEST_EQ_INT(g_fw_ws.sent_log[expected_audio].first_byte, (uint8_t)'{');
    ORB_TEST_EQ_INT(g_fw_ws.sent_log[expected_audio].len, (int)strlen(stop_msg));
    pthread_mutex_unlock(&g_fw_ws.trace_mu);

    fw_orb_ws_destroy(ws);
    pthread_mutex_destroy(&obs.log_mu);
    ORB_TEST_EQ_INT(atomic_load(&g_fw_ws.uaf_violations), 0);

    /* Subcase B: Abrupt write failure on lossless FIFO detaches queued audio + stop in strict FIFO order */
    fw_ws_harness_reset();
    memset(&obs, 0, sizeof(obs));
    pthread_mutex_init(&obs.log_mu, NULL);
    ws = fw_orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 100 && !atomic_load(&obs.connected); i++) fw_ws_sleep_ms(5);
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    fw_ws_set_tx_gate(true);
    ORB_TEST_EQ_INT(fw_orb_ws_send_text_ex(ws, prime, strlen(prime), ORB_WS_TX_AUDIO), ORB_NET_OK);
    for (int i = 0; i < 100 && atomic_load(&g_fw_ws.tx_entered_send) < 1; i++) fw_ws_sleep_ms(5);
    const char *a2 = "{\"type\":\"input_audio_buffer.append\",\"audio\":\"BBBB\"}";
    ORB_TEST_EQ_INT(fw_orb_ws_send_text_ex(ws, a2, strlen(a2), ORB_WS_TX_AUDIO), ORB_NET_OK);
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, stop_msg, strlen(stop_msg)), ORB_NET_OK);

    pthread_mutex_lock(&g_fw_ws.gate_mu);
    g_fw_ws.send_return_zero_next = 1; /* Aborts connection on prime frame */
    g_fw_ws.hold_tx_gate = false;
    pthread_cond_broadcast(&g_fw_ws.gate_cv);
    pthread_mutex_unlock(&g_fw_ws.gate_mu);

    for (int i = 0; i < 200; i++) {
        pthread_mutex_lock(&obs.log_mu);
        size_t cnt = obs.outcome_count;
        pthread_mutex_unlock(&obs.log_mu);
        if (cnt >= 3 && atomic_load(&obs.closed_events) >= 1) break;
        fw_ws_sleep_ms(5);
    }

    pthread_mutex_lock(&obs.log_mu);
    ORB_TEST_EQ_INT(obs.outcome_count, 3);
    ORB_TEST_EQ_INT(obs.outcomes[0], ORB_WS_TX_OUTCOME_FAILED);
    ORB_TEST_EQ_INT(obs.classes[0], ORB_WS_TX_AUDIO);
    ORB_TEST_EQ_INT(obs.outcomes[1], ORB_WS_TX_OUTCOME_DROPPED);
    ORB_TEST_EQ_INT(obs.classes[1], ORB_WS_TX_AUDIO);
    ORB_TEST_EQ_INT(obs.outcomes[2], ORB_WS_TX_OUTCOME_DROPPED);
    ORB_TEST_EQ_INT(obs.classes[2], ORB_WS_TX_CONTROL);
    pthread_mutex_unlock(&obs.log_mu);

    fw_orb_ws_destroy(ws);
    pthread_mutex_destroy(&obs.log_mu);
    ORB_TEST_EQ_INT(atomic_load(&g_fw_ws.uaf_violations), 0);
}

int main(void)
{
    ORB_TEST_RUN(test_asr_probe_jsonl_replay);
    ORB_TEST_RUN(test_asr_partial_revision_gating_and_done_override);
    ORB_TEST_RUN(test_asr_pcm_chunking_and_stop_payload);
    ORB_TEST_RUN(test_asr_backpressure_tail_and_stop_retry_and_control_quota);
    ORB_TEST_RUN(test_asr_stop_preemptive_tx_failure_not_overwritten);
    ORB_TEST_RUN(test_asr_stop_enqueued_vs_sent_frame_correlation_and_drop_on_close);
    ORB_TEST_RUN(test_asr_audio_tx_receipt_failed_dropped_and_destroy_settlement);
    ORB_TEST_RUN(test_fw_orb_net_ws_zero_and_short_write_and_incomplete_close_receipts);
    ORB_TEST_RUN(test_fw_orb_net_ws_lossless_audio_backpressure_and_fifo_order);
    ORB_TEST_SUMMARY("test_svc_asr_rt");
}
