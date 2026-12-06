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

int main(void)
{
    ORB_TEST_RUN(test_asr_probe_jsonl_replay);
    ORB_TEST_RUN(test_asr_partial_revision_gating_and_done_override);
    ORB_TEST_RUN(test_asr_pcm_chunking_and_stop_payload);
    ORB_TEST_RUN(test_asr_backpressure_tail_and_stop_retry_and_control_quota);
    ORB_TEST_SUMMARY("test_svc_asr_rt");
}
