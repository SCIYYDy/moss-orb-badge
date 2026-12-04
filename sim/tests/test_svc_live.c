#include "orb_test.h"
#include "mock_orb_net.h"
#include "svc_live.h"
#include "svc_live_internal.h"

#include "cJSON.h"
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    svc_live_state_t last_state;
    int              state_changes;

    int              audio_started_count;
    int              audio_done_count;
    int              chunk_count;
    int              chunk_mismatch_count;
    char             last_chunk_run_id[80];
    char             last_chunk_turn_id[32];
    char             last_chunk_id[32];
    size_t           last_chunk_pcm_len;
    uint32_t         last_chunk_dur_ms;

    /* Expected metadata for next binary chunk (from live_probe.jsonl) */
    bool             expect_chunk;
    char             exp_run_id[80];
    char             exp_turn_id[32];
    char             exp_chunk_id[32];
    size_t           exp_pcm_len;
    uint32_t         exp_dur_ms;

    /* set_emotion observations */
    int                emotion_count;
    svc_live_emotion_t last_emotion;
    char               last_emotion_str[32];
    float              last_emotion_intensity;

    /* Barge-in / interrupt observations */
    int              stop_count;
    char             stop_run_id[80];
    char             stop_turn_id[32];
    char             stop_reason[32];
    int32_t          stop_return_played_ms;

    int              interrupted_count;
    char             interrupted_run_id[80];
    char             interrupted_turn_id[32];
    char             interrupted_reason[32];
    char             interrupted_text[128];

    int              user_final_count;
    int              bot_final_count;
    int              watchdog_count;
    int              error_count;

    /* Full-duplex input.speech.* & input.transcript.revised observations */
    int              speech_started_count;
    int              speech_stopped_count;
    int              revised_count;
    char             last_revised_text[128];
    char             last_revised_turn[32];
    int              user_partial_count;
    char             last_user_text[128];
} live_obs_t;

static void obs_on_state(svc_live_state_t st, void *ud)
{
    live_obs_t *o = (live_obs_t *)ud;
    o->last_state = st;
    o->state_changes++;
}

static void obs_on_audio_started(const char *run_id, const char *turn_id,
                                 const char *kind, void *ud)
{
    (void)run_id;
    (void)turn_id;
    (void)kind;
    live_obs_t *o = (live_obs_t *)ud;
    o->audio_started_count++;
}

static void obs_on_audio_chunk(const svc_live_audio_chunk_t *chunk, void *ud)
{
    live_obs_t *o = (live_obs_t *)ud;
    o->chunk_count++;
    snprintf(o->last_chunk_run_id, sizeof(o->last_chunk_run_id), "%s", chunk->run_id);
    snprintf(o->last_chunk_turn_id, sizeof(o->last_chunk_turn_id), "%s", chunk->turn_id);
    snprintf(o->last_chunk_id, sizeof(o->last_chunk_id), "%s", chunk->chunk_id);
    o->last_chunk_pcm_len = chunk->pcm_len;
    o->last_chunk_dur_ms = chunk->duration_ms;

    if (o->expect_chunk) {
        if (strcmp(chunk->run_id, o->exp_run_id) != 0 ||
            strcmp(chunk->turn_id, o->exp_turn_id) != 0 ||
            strcmp(chunk->chunk_id, o->exp_chunk_id) != 0 ||
            chunk->pcm_len != o->exp_pcm_len ||
            chunk->duration_ms != o->exp_dur_ms ||
            chunk->sample_rate != 16000u ||
            chunk->channels != 1u) {
            o->chunk_mismatch_count++;
        }
        o->expect_chunk = false;
    }
}

static void obs_on_audio_done(const char *run_id, const char *turn_id, void *ud)
{
    (void)run_id;
    (void)turn_id;
    live_obs_t *o = (live_obs_t *)ud;
    o->audio_done_count++;
}

static int32_t obs_on_audio_stop(const char *run_id, const char *turn_id,
                                 const char *reason, void *ud)
{
    live_obs_t *o = (live_obs_t *)ud;
    o->stop_count++;
    snprintf(o->stop_run_id, sizeof(o->stop_run_id), "%s", run_id ? run_id : "");
    snprintf(o->stop_turn_id, sizeof(o->stop_turn_id), "%s", turn_id ? turn_id : "");
    snprintf(o->stop_reason, sizeof(o->stop_reason), "%s", reason ? reason : "");
    return o->stop_return_played_ms;
}

static void obs_on_interrupted(const char *run_id, const char *turn_id,
                               const char *reason, const char *partial_text, void *ud)
{
    live_obs_t *o = (live_obs_t *)ud;
    o->interrupted_count++;
    snprintf(o->interrupted_run_id, sizeof(o->interrupted_run_id), "%s", run_id ? run_id : "");
    snprintf(o->interrupted_turn_id, sizeof(o->interrupted_turn_id), "%s", turn_id ? turn_id : "");
    snprintf(o->interrupted_reason, sizeof(o->interrupted_reason), "%s", reason ? reason : "");
    snprintf(o->interrupted_text, sizeof(o->interrupted_text), "%s", partial_text ? partial_text : "");
}

static void obs_on_transcript(svc_live_role_t role, const char *text,
                              const char *stable_text, bool is_final, void *ud)
{
    (void)stable_text;
    live_obs_t *o = (live_obs_t *)ud;
    if (role == SVC_LIVE_ROLE_USER) {
        snprintf(o->last_user_text, sizeof(o->last_user_text), "%s", text ? text : "");
        if (is_final) o->user_final_count++;
        else o->user_partial_count++;
    } else if (is_final) {
        o->bot_final_count++;
    }
}

static void obs_on_input_speech(bool started, void *ud)
{
    live_obs_t *o = (live_obs_t *)ud;
    if (started) o->speech_started_count++;
    else o->speech_stopped_count++;
}

static void obs_on_transcript_revised(const char *text, const char *stable_text,
                                      const char *turn_id, void *ud)
{
    (void)stable_text;
    live_obs_t *o = (live_obs_t *)ud;
    o->revised_count++;
    snprintf(o->last_revised_text, sizeof(o->last_revised_text), "%s", text ? text : "");
    snprintf(o->last_revised_turn, sizeof(o->last_revised_turn), "%s", turn_id ? turn_id : "");
}

static void obs_on_emotion(svc_live_emotion_t emo, const char *emo_str,
                           float intensity, void *ud)
{
    live_obs_t *o = (live_obs_t *)ud;
    o->emotion_count++;
    o->last_emotion = emo;
    snprintf(o->last_emotion_str, sizeof(o->last_emotion_str), "%s", emo_str ? emo_str : "");
    o->last_emotion_intensity = intensity;
}

static void obs_on_watchdog(void *ud)
{
    live_obs_t *o = (live_obs_t *)ud;
    o->watchdog_count++;
}

static void obs_on_error(const char *code, const char *msg, void *ud)
{
    (void)code;
    (void)msg;
    live_obs_t *o = (live_obs_t *)ud;
    o->error_count++;
}

static const char *find_tx_by_action(const char *action, size_t nth)
{
    size_t seen = 0;
    for (size_t i = 0; i < mock_ws_tx_count(); i++) {
        const char *s = mock_ws_tx_text(i);
        cJSON *root = cJSON_Parse(s);
        if (!root) continue;
        const cJSON *ja = cJSON_GetObjectItemCaseSensitive(root, "action");
        bool match = (cJSON_IsString(ja) && ja->valuestring && strcmp(ja->valuestring, action) == 0);
        cJSON_Delete(root);
        if (match) {
            if (seen == nth) return s;
            seen++;
        }
    }
    return NULL;
}

static size_t count_tx_by_action(const char *action)
{
    size_t count = 0;
    for (size_t i = 0; i < mock_ws_tx_count(); i++) {
        cJSON *root = cJSON_Parse(mock_ws_tx_text(i));
        if (!root) continue;
        const cJSON *ja = cJSON_GetObjectItemCaseSensitive(root, "action");
        if (cJSON_IsString(ja) && ja->valuestring && strcmp(ja->valuestring, action) == 0) {
            count++;
        }
        cJSON_Delete(root);
    }
    return count;
}

static void test_parse_emotion_args_unit(void)
{
    svc_live_emotion_t emo = SVC_EMO_NEUTRAL;
    char label[32];
    float intensity = 0.0f;

    /* Exact format observed in live_probe.jsonl */
    svc_live_parse_emotion_args("{\"emotion\": \"happy\", \"intensity\": 0.7}",
                                &emo, label, sizeof(label), &intensity);
    ORB_TEST_EQ_INT(emo, SVC_EMO_HAPPY);
    ORB_TEST_EQ_STR(label, "happy");
    ORB_TEST_NEAR(intensity, 0.7, 1e-5);

    /* All 8 emotions */
    static const struct { const char *name; svc_live_emotion_t expected; } table[] = {
        { "neutral",   SVC_EMO_NEUTRAL   },
        { "happy",     SVC_EMO_HAPPY     },
        { "sad",       SVC_EMO_SAD       },
        { "angry",     SVC_EMO_ANGRY     },
        { "surprised", SVC_EMO_SURPRISED },
        { "thinking",  SVC_EMO_THINKING  },
        { "sleepy",    SVC_EMO_SLEEPY    },
        { "love",      SVC_EMO_LOVE      },
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        char buf[64];
        snprintf(buf, sizeof(buf), "{\"emotion\":\"%s\",\"intensity\":0.85}", table[i].name);
        svc_live_parse_emotion_args(buf, &emo, label, sizeof(label), &intensity);
        ORB_TEST_EQ_INT(emo, table[i].expected);
        ORB_TEST_EQ_STR(label, table[i].name);
        ORB_TEST_EQ_STR(svc_live_emotion_name(emo), table[i].name);
        ORB_TEST_NEAR(intensity, 0.85, 1e-5);
    }

    /* Intensity clamping and unknown / malformed fallback */
    svc_live_parse_emotion_args("{\"emotion\":\"love\",\"intensity\":2.5}",
                                &emo, label, sizeof(label), &intensity);
    ORB_TEST_EQ_INT(emo, SVC_EMO_LOVE);
    ORB_TEST_NEAR(intensity, 1.0, 1e-5);

    svc_live_parse_emotion_args("{\"emotion\":\"sad\",\"intensity\":-0.3}",
                                &emo, label, sizeof(label), &intensity);
    ORB_TEST_EQ_INT(emo, SVC_EMO_SAD);
    ORB_TEST_NEAR(intensity, 0.0, 1e-5);

    svc_live_parse_emotion_args("{\"emotion\":\"unknown_mood\"}",
                                &emo, label, sizeof(label), &intensity);
    ORB_TEST_EQ_INT(emo, SVC_EMO_NEUTRAL);
    ORB_TEST_NEAR(intensity, 0.5, 1e-5);

    svc_live_parse_emotion_args("{broken json", &emo, label, sizeof(label), &intensity);
    ORB_TEST_EQ_INT(emo, SVC_EMO_NEUTRAL);
    ORB_TEST_EQ_STR(label, "neutral");
    ORB_TEST_NEAR(intensity, 0.5, 1e-5);

    svc_live_parse_emotion_args(NULL, &emo, label, sizeof(label), &intensity);
    ORB_TEST_EQ_INT(emo, SVC_EMO_NEUTRAL);
    ORB_TEST_NEAR(intensity, 0.5, 1e-5);
}

static void test_live_probe_jsonl_replay(void)
{
    char path[512];
    ORB_TEST_CHECK(orb_test_find_repo_file("docs/probe-logs/live_probe.jsonl", path, sizeof(path)));

    FILE *fp = fopen(path, "r");
    ORB_TEST_CHECK(fp != NULL);

    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    obs.stop_return_played_ms = 60; /* Matches live_probe.jsonl line 690 */

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = false;
    cfg.mic_enabled_on_open = true;
    cfg.reply_watchdog_ms = 10000;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_audio_started = obs_on_audio_started;
    cfg.cbs.on_audio_chunk = obs_on_audio_chunk;
    cfg.cbs.on_audio_done = obs_on_audio_done;
    cfg.cbs.on_audio_stop = obs_on_audio_stop;
    cfg.cbs.on_interrupted = obs_on_interrupted;
    cfg.cbs.on_transcript = obs_on_transcript;
    cfg.cbs.on_emotion = obs_on_emotion;
    cfg.cbs.on_watchdog_timeout = obs_on_watchdog;
    cfg.cbs.on_error = obs_on_error;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();

    char line[8192];
    uint8_t dummy_pcm[4096];
    memset(dummy_pcm, 0x5A, sizeof(dummy_pcm));
    int rx_json_fed = 0;
    int rx_bin_fed = 0;

    while (fgets(line, sizeof(line), fp)) {
        cJSON *rec = cJSON_Parse(line);
        if (!rec) continue;
        const cJSON *jlt = cJSON_GetObjectItemCaseSensitive(rec, "log_type");
        const char *lt = (cJSON_IsString(jlt) && jlt->valuestring) ? jlt->valuestring : "";

        if (strcmp(lt, "ws_rx_json") == 0) {
            const cJSON *msg = cJSON_GetObjectItemCaseSensitive(rec, "message");
            if (msg) {
                char *raw = cJSON_PrintUnformatted(msg);
                ORB_TEST_CHECK(raw != NULL);
                mock_ws_emit_text(raw, strlen(raw));
                free(raw);
                rx_json_fed++;
            }
        } else if (strcmp(lt, "ws_rx_binary") == 0) {
            const cJSON *jb = cJSON_GetObjectItemCaseSensitive(rec, "bytes");
            const cJSON *jrid = cJSON_GetObjectItemCaseSensitive(rec, "run_id");
            const cJSON *jtid = cJSON_GetObjectItemCaseSensitive(rec, "turn_id");
            const cJSON *jcid = cJSON_GetObjectItemCaseSensitive(rec, "chunk_id");
            const cJSON *jdur = cJSON_GetObjectItemCaseSensitive(rec, "duration_ms");
            size_t nbytes = cJSON_IsNumber(jb) ? (size_t)jb->valueint : 0;
            ORB_TEST_CHECK(nbytes > 0 && nbytes <= sizeof(dummy_pcm));

            obs.expect_chunk = true;
            snprintf(obs.exp_run_id, sizeof(obs.exp_run_id), "%s",
                     cJSON_IsString(jrid) ? jrid->valuestring : "");
            snprintf(obs.exp_turn_id, sizeof(obs.exp_turn_id), "%s",
                     cJSON_IsString(jtid) ? jtid->valuestring : "");
            snprintf(obs.exp_chunk_id, sizeof(obs.exp_chunk_id), "%s",
                     cJSON_IsString(jcid) ? jcid->valuestring : "");
            obs.exp_pcm_len = nbytes;
            obs.exp_dur_ms = cJSON_IsNumber(jdur) ? (uint32_t)(jdur->valuedouble + 0.5) : 0;

            mock_ws_emit_binary(dummy_pcm, nbytes);
            rx_bin_fed++;
        } else if (strcmp(lt, "ws_tx_json") == 0) {
            /* Replay client playback chunk completion timing so svc_live emits receipts */
            const cJSON *pl = cJSON_GetObjectItemCaseSensitive(rec, "payload");
            const cJSON *ja = pl ? cJSON_GetObjectItemCaseSensitive(pl, "action") : NULL;
            if (cJSON_IsString(ja) && strcmp(ja->valuestring, "playback.chunk.completed") == 0) {
                const cJSON *jrid = cJSON_GetObjectItemCaseSensitive(pl, "run_id");
                const cJSON *jtid = cJSON_GetObjectItemCaseSensitive(pl, "turn_id");
                const cJSON *jcid = cJSON_GetObjectItemCaseSensitive(pl, "chunk_id");
                ORB_TEST_EQ_INT(svc_live_chunk_played(live,
                                                      jrid ? jrid->valuestring : NULL,
                                                      jtid ? jtid->valuestring : NULL,
                                                      jcid ? jcid->valuestring : NULL),
                                ORB_NET_OK);
            }
        }
        cJSON_Delete(rec);
    }
    fclose(fp);

    /* 1. Handshake & session attachment */
    ORB_TEST_EQ_INT(rx_json_fed, 305);
    ORB_TEST_EQ_INT(rx_bin_fed, 201);
    ORB_TEST_EQ_STR(svc_live_get_session_id(live), "d575916b-db46-4bd6-a083-0c049620d598");
    ORB_TEST_CHECK(find_tx_by_action("attach_session", 0) != NULL);
    ORB_TEST_CHECK(find_tx_by_action("session.update", 0) != NULL);
    ORB_TEST_CHECK(find_tx_by_action("media.configure", 0) != NULL);
    ORB_TEST_CHECK(find_tx_by_action("mic_state", 0) != NULL);

    /* 2. set_emotion parsing & deduplication against response.done */
    ORB_TEST_EQ_INT(obs.emotion_count, 1);
    ORB_TEST_EQ_INT(obs.last_emotion, SVC_EMO_HAPPY);
    ORB_TEST_EQ_STR(obs.last_emotion_str, "happy");
    ORB_TEST_NEAR(obs.last_emotion_intensity, 0.7, 1e-5);

    /* Verify tool output receipt JSON fields */
    const char *tool_tx = find_tx_by_action("conversation.item.create", 0);
    ORB_TEST_CHECK(tool_tx != NULL);
    cJSON *jtool = cJSON_Parse(tool_tx);
    ORB_TEST_CHECK(jtool != NULL);
    const cJSON *jitem = cJSON_GetObjectItemCaseSensitive(jtool, "item");
    ORB_TEST_CHECK(cJSON_IsObject(jitem));
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jitem, "type")->valuestring,
                    "function_call_output");
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jitem, "call_id")->valuestring,
                    "call_f8e81391376f4d399e28e835");
    cJSON *jout = cJSON_Parse(cJSON_GetObjectItemCaseSensitive(jitem, "output")->valuestring);
    ORB_TEST_CHECK(jout != NULL);
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jout, "status")->valuestring, "applied");
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jout, "emotion")->valuestring, "happy");
    ORB_TEST_NEAR(cJSON_GetObjectItemCaseSensitive(jout, "intensity")->valuedouble, 0.7, 1e-2);
    cJSON_Delete(jout);
    cJSON_Delete(jtool);

    /* Verify response.create receipt JSON fields */
    const char *rc_tx = find_tx_by_action("response.create", 0);
    ORB_TEST_CHECK(rc_tx != NULL);
    cJSON *jrc = cJSON_Parse(rc_tx);
    ORB_TEST_CHECK(jrc != NULL);
    const cJSON *jresp = cJSON_GetObjectItemCaseSensitive(jrc, "response");
    const cJSON *jcids = jresp ? cJSON_GetObjectItemCaseSensitive(jresp, "call_ids") : NULL;
    ORB_TEST_CHECK(cJSON_IsArray(jcids) && cJSON_GetArraySize(jcids) == 1);
    ORB_TEST_EQ_STR(cJSON_GetArrayItem(jcids, 0)->valuestring, "call_f8e81391376f4d399e28e835");
    cJSON_Delete(jrc);

    /* 3. All 201 audio.context + binary frames paired accurately */
    ORB_TEST_EQ_INT(obs.chunk_count, 201);
    ORB_TEST_EQ_INT(obs.chunk_mismatch_count, 0);
    ORB_TEST_EQ_INT(obs.audio_started_count, 3);
    ORB_TEST_EQ_INT(obs.audio_done_count, 2);

    /* Verify playback.chunk.completed receipt JSON fields */
    ORB_TEST_EQ_INT(count_tx_by_action("playback.chunk.completed"), 182);
    const char *pcc0 = find_tx_by_action("playback.chunk.completed", 0);
    ORB_TEST_CHECK(pcc0 != NULL);
    cJSON *jpcc = cJSON_Parse(pcc0);
    ORB_TEST_CHECK(jpcc != NULL);
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jpcc, "run_id")->valuestring,
                    "run-c4f96e43-fd48-43c9-9af5-3bcaf28fee2d");
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jpcc, "turn_id")->valuestring, "2");
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jpcc, "chunk_id")->valuestring, "1");
    cJSON_Delete(jpcc);

    /* Verify playback.completed receipts sent for completed Turns 2 & 3 (NOT interrupted Turn 4) */
    ORB_TEST_EQ_INT(count_tx_by_action("playback.completed"), 2);
    const char *pc0 = find_tx_by_action("playback.completed", 0);
    const char *pc1 = find_tx_by_action("playback.completed", 1);
    ORB_TEST_CHECK(pc0 != NULL && pc1 != NULL);
    cJSON *jpc0 = cJSON_Parse(pc0);
    cJSON *jpc1 = cJSON_Parse(pc1);
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jpc0, "run_id")->valuestring,
                    "run-c4f96e43-fd48-43c9-9af5-3bcaf28fee2d");
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jpc0, "turn_id")->valuestring, "2");
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jpc1, "run_id")->valuestring,
                    "run-2edd1a79-0d44-4ebf-a3b6-ec8f88a765bc");
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jpc1, "turn_id")->valuestring, "3");
    cJSON_Delete(jpc0);
    cJSON_Delete(jpc1);

    /* 4. Barge-in / interrupt sequence (Turn 4) & playback.stopped receipt JSON */
    ORB_TEST_EQ_INT(obs.stop_count, 1);
    ORB_TEST_EQ_STR(obs.stop_run_id, "run-03f4951d-606b-4cfe-822f-4591decb7ef8");
    ORB_TEST_EQ_STR(obs.stop_turn_id, "4");
    ORB_TEST_EQ_STR(obs.stop_reason, "barge-in");

    ORB_TEST_EQ_INT(count_tx_by_action("playback.stopped"), 1);
    const char *ps = find_tx_by_action("playback.stopped", 0);
    ORB_TEST_CHECK(ps != NULL);
    cJSON *jps = cJSON_Parse(ps);
    ORB_TEST_CHECK(jps != NULL);
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jps, "action")->valuestring, "playback.stopped");
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jps, "run_id")->valuestring,
                    "run-03f4951d-606b-4cfe-822f-4591decb7ef8");
    ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jps, "turn_id")->valuestring, "4");
    ORB_TEST_EQ_INT(cJSON_GetObjectItemCaseSensitive(jps, "played_audio_ms")->valueint, 60);
    cJSON_Delete(jps);

    ORB_TEST_EQ_INT(obs.interrupted_count, 1);
    ORB_TEST_EQ_STR(obs.interrupted_run_id, "run-03f4951d-606b-4cfe-822f-4591decb7ef8");
    ORB_TEST_EQ_STR(obs.interrupted_turn_id, "4");
    ORB_TEST_EQ_STR(obs.interrupted_reason, "barge-in");
    ORB_TEST_EQ_STR(obs.interrupted_text, "那我再");
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    ORB_TEST_EQ_INT(obs.error_count, 0);

    svc_live_destroy(live);
    mock_net_reset();
}

static void test_live_watchdog_and_fallback_binary_pairing(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = false;
    cfg.reply_watchdog_ms = 10000;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_audio_chunk = obs_on_audio_chunk;
    cfg.cbs.on_watchdog_timeout = obs_on_watchdog;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();

    /* Complete minimal handshake */
    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-wd\"}}";
    const char *s2 = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* Post-barge-in silent server -> watchdog fires at +10000ms */
    mock_net_set_now_ms(5000);
    const char *td = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"换个话题\"}}";
    mock_ws_emit_text(td, strlen(td));

    mock_net_advance_ms(9999);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 0);

    mock_net_advance_ms(1);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 1);

    /* Unpaired binary frame falls back to active run_id & PCM duration estimation */
    const char *started = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-fb\",\"turn_id\":\"9\",\"kind\":\"speech\"}}";
    mock_ws_emit_text(started, strlen(started));
    uint8_t pcm[3200];
    memset(pcm, 0, sizeof(pcm));
    mock_ws_emit_binary(pcm, sizeof(pcm));
    ORB_TEST_EQ_INT(obs.chunk_count, 1);
    ORB_TEST_EQ_STR(obs.last_chunk_run_id, "run-fb");
    ORB_TEST_EQ_STR(obs.last_chunk_turn_id, "9");
    ORB_TEST_EQ_INT(obs.last_chunk_dur_ms, 100);

    svc_live_destroy(live);
    mock_net_reset();
}

static void test_live_duplex_speech_and_rejection_vs_bargein(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    obs.stop_return_played_ms = 120;

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = false;
    cfg.mic_enabled_on_open = true;
    cfg.reply_watchdog_ms = 10000;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_audio_started = obs_on_audio_started;
    cfg.cbs.on_audio_done = obs_on_audio_done;
    cfg.cbs.on_audio_stop = obs_on_audio_stop;
    cfg.cbs.on_interrupted = obs_on_interrupted;
    cfg.cbs.on_transcript = obs_on_transcript;
    cfg.cbs.on_emotion = obs_on_emotion;
    cfg.cbs.on_watchdog_timeout = obs_on_watchdog;
    cfg.cbs.on_input_speech = obs_on_input_speech;
    cfg.cbs.on_transcript_revised = obs_on_transcript_revised;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();

    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-dup\"}}";
    const char *s2 = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* Start speaking */
    const char *as = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-dup-1\",\"turn_id\":\"1\",\"kind\":\"speech\"}}";
    mock_ws_emit_text(as, strlen(as));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);

    /* Uplink PCM must succeed during SPEAKING */
    uint8_t uplink[1280];
    memset(uplink, 0x11, sizeof(uplink));
    ORB_TEST_EQ_INT(svc_live_send_pcm(live, uplink, sizeof(uplink)), ORB_NET_OK);

    /* Tool call round-trip during SPEAKING must NOT interrupt uplink or state */
    const char *fc = "{\"action\":\"response.function_call_arguments.done\",\"data\":{\"call_id\":\"c-dup-1\",\"name\":\"set_emotion\",\"arguments\":\"{\\\"emotion\\\":\\\"happy\\\",\\\"intensity\\\":0.8}\"}}";
    mock_ws_emit_text(fc, strlen(fc));
    ORB_TEST_EQ_INT(svc_live_send_pcm(live, uplink, sizeof(uplink)), ORB_NET_OK);
    const char *ic = "{\"action\":\"conversation.item.created\",\"data\":{\"item\":{\"call_id\":\"c-dup-1\"}}}";
    mock_ws_emit_text(ic, strlen(ic));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);
    ORB_TEST_EQ_INT(svc_live_send_pcm(live, uplink, sizeof(uplink)), ORB_NET_OK);

    /* Rejection sequence during SPEAKING: input.speech.started -> revised -> done -> stopped (NO audio.stop) */
    mock_net_set_now_ms(10000);
    const char *sp_start = "{\"action\":\"input.speech.started\",\"data\":{}}";
    const char *tr_rev   = "{\"action\":\"input.transcript.revised\",\"data\":{\"text\":\"嗯\",\"stable_text\":\"嗯\",\"turn\":\"2\"}}";
    const char *tr_done  = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"嗯\",\"turn\":\"2\"}}";
    const char *sp_stop  = "{\"action\":\"input.speech.stopped\",\"data\":{}}";
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(tr_rev, strlen(tr_rev));
    mock_ws_emit_text(tr_done, strlen(tr_done));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));

    ORB_TEST_EQ_INT(obs.speech_started_count, 1);
    ORB_TEST_EQ_INT(obs.speech_stopped_count, 1);
    ORB_TEST_EQ_INT(obs.revised_count, 1);
    ORB_TEST_EQ_STR(obs.last_revised_text, "嗯");
    ORB_TEST_EQ_STR(obs.last_revised_turn, "2");
    /* Playback MUST NOT stop on rejection; state stays SPEAKING; watchdog MUST NOT fire */
    ORB_TEST_EQ_INT(obs.stop_count, 0);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.stopped"), 0);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);
    mock_net_advance_ms(12000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 0);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);

    /* Real barge-in: input.speech.started -> response.audio.stop -> response.interrupted */
    mock_ws_emit_text(sp_start, strlen(sp_start));
    const char *stop = "{\"action\":\"response.audio.stop\",\"data\":{\"reason\":\"barge-in\",\"run_id\":\"run-dup-1\",\"turn_id\":\"1\"}}";
    mock_ws_emit_text(stop, strlen(stop));
    ORB_TEST_EQ_INT(obs.stop_count, 1);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.stopped"), 1);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* Uplink PCM must continue immediately after barge-in */
    ORB_TEST_EQ_INT(svc_live_send_pcm(live, uplink, sizeof(uplink)), ORB_NET_OK);

    const char *intr = "{\"action\":\"response.interrupted\",\"data\":{\"reason\":\"barge-in\",\"run_id\":\"run-dup-1\",\"turn_id\":\"1\",\"text\":\"好呀\"}}";
    mock_ws_emit_text(intr, strlen(intr));
    ORB_TEST_EQ_INT(obs.interrupted_count, 1);

    /* Now input.transcript.done arrives in READY -> arms 10s watchdog; uplink stays live during watchdog */
    const char *td2 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"换个话题\",\"turn\":\"3\"}}";
    mock_ws_emit_text(td2, strlen(td2));
    mock_net_advance_ms(5000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 0);
    ORB_TEST_EQ_INT(svc_live_send_pcm(live, uplink, sizeof(uplink)), ORB_NET_OK);
    mock_net_advance_ms(5000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 1);
    /* Uplink remains uninterrupted even after watchdog timeout */
    ORB_TEST_EQ_INT(svc_live_send_pcm(live, uplink, sizeof(uplink)), ORB_NET_OK);

    svc_live_destroy(live);

    /* Also verify input.transcript.revised falls back to on_transcript when on_transcript_revised==NULL */
    mock_net_reset();
    memset(&obs, 0, sizeof(obs));
    cfg.cbs.on_transcript_revised = NULL;
    live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));
    const char *tr_rev2 = "{\"action\":\"input.transcript.revised\",\"data\":{\"revised_text\":\"修正后的文字\",\"turn\":\"4\"}}";
    mock_ws_emit_text(tr_rev2, strlen(tr_rev2));
    ORB_TEST_EQ_INT(obs.user_partial_count, 1);
    ORB_TEST_EQ_STR(obs.last_user_text, "修正后的文字");

    svc_live_destroy(live);
    mock_net_reset();
}

int main(void)
{
    ORB_TEST_RUN(test_parse_emotion_args_unit);
    ORB_TEST_RUN(test_live_probe_jsonl_replay);
    ORB_TEST_RUN(test_live_watchdog_and_fallback_binary_pairing);
    ORB_TEST_RUN(test_live_duplex_speech_and_rejection_vs_bargein);
    ORB_TEST_SUMMARY("test_svc_live");
}
