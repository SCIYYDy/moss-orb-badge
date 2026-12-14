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
    char             last_chunk_turn_id[80];
    char             last_chunk_id[32];
    size_t           last_chunk_pcm_len;
    uint32_t         last_chunk_dur_ms;
    uint32_t         last_chunk_sr;
    uint16_t         last_chunk_ch;
    int16_t         *capture_pcm;
    size_t           capture_samples;
    size_t           capture_cap;

    /* Expected metadata for next binary chunk (from live_probe.jsonl) */
    bool             expect_chunk;
    char             exp_run_id[80];
    char             exp_turn_id[80];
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
    char             stop_turn_id[80];
    char             stop_reason[32];
    int32_t          stop_return_played_ms;

    int              interrupted_count;
    bool             interrupted_has_text;
    char             interrupted_run_id[80];
    char             interrupted_turn_id[80];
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

    /* Extended transcript (run_id + turn_id + rejected) & response.ended observations */
    int              user_ex_count;
    int              user_ex_rejected_count;
    int              bot_ex_count;
    char             last_ex_turn[32];
    char             last_ex_text[128];
    char             last_bot_ex_run_id[80];
    char             last_bot_ex_turn[32];
    char             last_bot_ex_text[128];
    bool             last_bot_ex_final;
    bool             last_ex_rejected;

    int              response_ended_count;
    char             last_ended_run_id[80];
    char             last_ended_turn_id[32];
    char             last_ended_status[32];

    int              input_completed_count;
    char             last_ic_turn[32];
    char             last_ic_outcome[32];
    char             last_ic_run_id[80];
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
    o->last_chunk_sr = chunk->sample_rate;
    o->last_chunk_ch = chunk->channels;
    if (o->capture_pcm && chunk->pcm && chunk->pcm_len >= sizeof(int16_t)) {
        size_t ns = chunk->pcm_len / sizeof(int16_t);
        size_t rem = (o->capture_cap > o->capture_samples) ? (o->capture_cap - o->capture_samples) : 0;
        size_t take = ns < rem ? ns : rem;
        if (take > 0) {
            memcpy(o->capture_pcm + o->capture_samples, chunk->pcm, take * sizeof(int16_t));
            o->capture_samples += take;
        }
    }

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
    o->interrupted_has_text = (partial_text != NULL);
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

static void obs_on_transcript_ex(svc_live_role_t role, const char *text,
                                 const char *stable_text, const char *run_id,
                                 const char *turn_id, bool is_final,
                                 bool rejected, void *ud)
{
    (void)stable_text;
    live_obs_t *o = (live_obs_t *)ud;
    if (role == SVC_LIVE_ROLE_USER && is_final) {
        o->user_ex_count++;
        if (rejected) o->user_ex_rejected_count++;
        o->last_ex_rejected = rejected;
        snprintf(o->last_ex_turn, sizeof(o->last_ex_turn), "%s", turn_id ? turn_id : "");
        snprintf(o->last_ex_text, sizeof(o->last_ex_text), "%s", text ? text : "");
    } else if (role == SVC_LIVE_ROLE_BOT) {
        o->bot_ex_count++;
        o->last_bot_ex_final = is_final;
        snprintf(o->last_bot_ex_run_id, sizeof(o->last_bot_ex_run_id), "%s", run_id ? run_id : "");
        snprintf(o->last_bot_ex_turn, sizeof(o->last_bot_ex_turn), "%s", turn_id ? turn_id : "");
        snprintf(o->last_bot_ex_text, sizeof(o->last_bot_ex_text), "%s", text ? text : "");
    }
}

static void obs_on_response_ended(const char *run_id, const char *turn_id,
                                  const char *status, void *ud)
{
    live_obs_t *o = (live_obs_t *)ud;
    o->response_ended_count++;
    snprintf(o->last_ended_run_id, sizeof(o->last_ended_run_id), "%s", run_id ? run_id : "");
    snprintf(o->last_ended_turn_id, sizeof(o->last_ended_turn_id), "%s", turn_id ? turn_id : "");
    snprintf(o->last_ended_status, sizeof(o->last_ended_status), "%s", status ? status : "");
}

static void obs_on_input_completed(const char *turn_id, const char *outcome,
                                   const char *run_id, void *ud)
{
    live_obs_t *o = (live_obs_t *)ud;
    o->input_completed_count++;
    snprintf(o->last_ic_turn, sizeof(o->last_ic_turn), "%s", turn_id ? turn_id : "");
    snprintf(o->last_ic_outcome, sizeof(o->last_ic_outcome), "%s", outcome ? outcome : "");
    snprintf(o->last_ic_run_id, sizeof(o->last_ic_run_id), "%s", run_id ? run_id : "");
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
    /* live_probe.jsonl was recorded against api.mosi.cn (tools + media.configure + 16kHz) */
    cfg.url = "wss://api.mosi.cn/v1/realtime?model=moss-live-1.0";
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
    ORB_TEST_EQ_STR(mock_ws_last_url(),
                    "wss://api.mosi.cn/v1/realtime?model=moss-live-1.0");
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
    const char *su_mosi = find_tx_by_action("session.update", 0);
    ORB_TEST_CHECK(su_mosi != NULL);
    {
        cJSON *jsu = cJSON_Parse(su_mosi);
        ORB_TEST_CHECK(jsu != NULL);
        const cJSON *jsess = cJSON_GetObjectItemCaseSensitive(jsu, "session");
        const cJSON *jtools = jsess ? cJSON_GetObjectItemCaseSensitive(jsess, "tools") : NULL;
        ORB_TEST_CHECK(cJSON_IsArray(jtools) && cJSON_GetArraySize(jtools) == 1);
        cJSON_Delete(jsu);
    }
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
    ORB_TEST_EQ_STR(mock_ws_last_url(),
                    "wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0");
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
    ORB_TEST_EQ_STR(mock_ws_last_url(),
                    "wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0");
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

static void test_live_initial_handshake_failure_and_disconnect_cleanup(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = true;
    cfg.reply_watchdog_ms = 10000;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_watchdog_timeout = obs_on_watchdog;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);

    mock_net_set_now_ms(1000);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONNECTING);
    uint32_t g1 = svc_live_get_conn_gen(live);
    ORB_TEST_CHECK(g1 >= 1);

    /* Initial handshake fails BEFORE CONNECTED ever fires:
     * MUST enter RECONNECT_WAIT (not hang forever in CONNECTING) and trigger 1s -> 2s -> 4s backoff. */
    mock_ws_emit_closed(1006, "tls handshake failed");
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_RECONNECT_WAIT);
    ORB_TEST_EQ_INT(obs.last_state, SVC_LIVE_STATE_RECONNECT_WAIT);

    /* Stale playback receipts MUST be rejected while disconnected / reconnecting */
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-stale", "1", "1"), ORB_NET_ERR_CLOSED);
    ORB_TEST_EQ_INT(svc_live_playback_stopped(live, "run-stale", "1", 50), ORB_NET_ERR_CLOSED);

    /* Backoff 1: 1000ms */
    mock_net_advance_ms(999);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_RECONNECT_WAIT);
    mock_net_advance_ms(1);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONNECTING);
    uint32_t g2 = svc_live_get_conn_gen(live);
    ORB_TEST_CHECK(g2 > g1);

    /* Fail attempt 2 -> Backoff 2: 2000ms */
    mock_ws_emit_closed(1006, "dns failed");
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_RECONNECT_WAIT);
    mock_net_advance_ms(1999);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_RECONNECT_WAIT);
    mock_net_advance_ms(1);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONNECTING);
    uint32_t g3 = svc_live_get_conn_gen(live);
    ORB_TEST_CHECK(g3 > g2);

    /* Fail attempt 3 -> Backoff 3: 4000ms */
    mock_ws_emit_closed(1006, "tcp refused");
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_RECONNECT_WAIT);
    mock_net_advance_ms(3999);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_RECONNECT_WAIT);
    mock_net_advance_ms(1);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONNECTING);

    /* Succeed on attempt 4 -> READY resets backoff to 1000ms */
    mock_ws_emit_connected();
    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-rec\"}}";
    const char *s2 = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* Arm 10s watchdog, then drop connection -> watchdog MUST be cleared and NOT fire */
    const char *td = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"还在吗\",\"turn\":\"1\"}}";
    mock_ws_emit_text(td, strlen(td));
    mock_ws_emit_closed(1006, "socket drop");
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_RECONNECT_WAIT);

    /* Verify backoff reset to 1000ms (reconnects at +1000ms) and stale watchdog never fires */
    mock_net_advance_ms(999);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_RECONNECT_WAIT);
    mock_net_advance_ms(1);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONNECTING);
    mock_net_advance_ms(12000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 0);

    svc_live_destroy(live);
    mock_net_reset();
}

static void test_live_rejection_speech_stopped_before_transcript_done_and_ready_boundary(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    obs.stop_return_played_ms = -1; /* Async queue path like orb_moss_live.c */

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
    cfg.cbs.on_transcript = obs_on_transcript;
    cfg.cbs.on_transcript_ex = obs_on_transcript_ex;
    cfg.cbs.on_input_completed = obs_on_input_completed;
    cfg.cbs.on_input_speech = obs_on_input_speech;
    cfg.cbs.on_transcript_revised = obs_on_transcript_revised;
    cfg.cbs.on_watchdog_timeout = obs_on_watchdog;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    ORB_TEST_EQ_STR(mock_ws_last_url(),
                    "wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0");
    mock_ws_emit_connected();

    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-rej\"}}";
    const char *s2 = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    uint8_t dummy_pcm[3200];
    memset(dummy_pcm, 0x22, sizeof(dummy_pcm));

    /* Case A: Real server order (input.speech.stopped BEFORE input.transcript.done)
     * crossing the SPEAKING -> READY boundary (named turn="2"). */
    mock_net_set_now_ms(5000);
    const char *as1 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-r1\",\"turn_id\":\"1\",\"kind\":\"speech\"}}";
    const char *ac1 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-r1\",\"turn_id\":\"1\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *ad1 = "{\"action\":\"response.audio.done\",\"data\":{\"run_id\":\"run-r1\",\"turn_id\":\"1\"}}";
    const char *sp_start = "{\"action\":\"input.speech.started\",\"data\":{}}";
    const char *sp_stop  = "{\"action\":\"input.speech.stopped\",\"data\":{}}";
    const char *ic_no2   = "{\"action\":\"input.completed\",\"data\":{\"outcome\":\"no_response\",\"turn\":\"2\"}}";
    const char *ic_no_an = "{\"action\":\"input.completed\",\"data\":{\"outcome\":\"no_response\"}}";
    const char *tr_upd2  = "{\"action\":\"input.transcript.updated\",\"data\":{\"text\":\"哎呀\",\"stable_text\":\"哎呀\",\"turn\":\"2\"}}";
    const char *tr_done2 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"哎呀，我水杯放哪儿去了\",\"turn\":\"2\"}}";

    mock_ws_emit_text(as1, strlen(as1));
    mock_ws_emit_text(ac1, strlen(ac1));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);

    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(tr_upd2, strlen(tr_upd2));
    mock_ws_emit_text(sp_stop, strlen(sp_stop)); /* speech.stopped alone does NOT reject yet */
    mock_ws_emit_text(ic_no2, strlen(ic_no2));   /* input.completed(no_response) marks turn "2" rejected */

    /* Playback finishes -> state transitions to READY BEFORE trailing transcript.done arrives! */
    mock_ws_emit_text(ad1, strlen(ad1));
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-r1", "1", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* Trailing input.transcript.done for rejected turn "2" arrives in READY */
    mock_ws_emit_text(tr_done2, strlen(tr_done2));
    ORB_TEST_EQ_INT(obs.user_ex_count, 1);
    ORB_TEST_EQ_INT(obs.user_ex_rejected_count, 1);
    ORB_TEST_CHECK(obs.last_ex_rejected);
    ORB_TEST_EQ_STR(obs.last_ex_turn, "2");
    ORB_TEST_EQ_INT(obs.user_final_count, 0); /* on_transcript_ex handles delivery without double-firing */

    /* Watchdog MUST NOT fire */
    mock_net_advance_ms(12000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 0);

    /* Case B: Anonymous rejection (no transcript.updated before input.completed(no_response)) crossing SPEAKING -> READY */
    const char *as2 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-r2\",\"turn_id\":\"2\",\"kind\":\"speech\"}}";
    const char *ac2 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-r2\",\"turn_id\":\"2\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *ad2 = "{\"action\":\"response.audio.done\",\"data\":{\"run_id\":\"run-r2\",\"turn_id\":\"2\"}}";
    const char *tr_done3 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"嗯嗯\",\"turn\":\"3\"}}";

    mock_ws_emit_text(as2, strlen(as2));
    mock_ws_emit_text(ac2, strlen(ac2));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(ic_no_an, strlen(ic_no_an)); /* Anonymous rejection pending */
    mock_ws_emit_text(ad2, strlen(ad2));
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-r2", "2", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    mock_ws_emit_text(tr_done3, strlen(tr_done3));
    ORB_TEST_EQ_INT(obs.user_ex_count, 2);
    ORB_TEST_EQ_INT(obs.user_ex_rejected_count, 2);
    ORB_TEST_CHECK(obs.last_ex_rejected);
    ORB_TEST_EQ_INT(obs.user_final_count, 0);

    mock_net_advance_ms(12000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 0);

    /* Case C: Silent server-dropped rejection followed by real new user utterance in READY */
    const char *as3 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-r3\",\"turn_id\":\"3\",\"kind\":\"speech\"}}";
    const char *ac3 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-r3\",\"turn_id\":\"3\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *ad3 = "{\"action\":\"response.audio.done\",\"data\":{\"run_id\":\"run-r3\",\"turn_id\":\"3\"}}";
    const char *tr_done4 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"今天天气怎么样\",\"turn\":\"4\"}}";

    mock_ws_emit_text(as3, strlen(as3));
    mock_ws_emit_text(ac3, strlen(ac3));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(ic_no_an, strlen(ic_no_an)); /* Server declines; NO transcript.done arrives */
    mock_ws_emit_text(ad3, strlen(ad3));
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-r3", "3", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* Fresh user speech starts in READY -> clears stale anonymous rejection, arms 10s watchdog */
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(tr_done4, strlen(tr_done4));
    ORB_TEST_EQ_INT(obs.user_ex_count, 3);
    ORB_TEST_EQ_INT(obs.user_ex_rejected_count, 2);
    ORB_TEST_CHECK(!obs.last_ex_rejected);
    ORB_TEST_EQ_STR(obs.last_ex_turn, "4");
    ORB_TEST_EQ_STR(obs.last_ex_text, "今天天气怎么样");

    mock_net_advance_ms(10000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 1);

    /* Case D: Valid user utterance started in READY while a brief backchannel plays and finishes
     * before speech.stopped (matches live_probe.jsonl L591-L622) -> MUST NOT be rejected. */
    const char *as4 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-bc\",\"turn_id\":\"4\",\"kind\":\"backchannel\"}}";
    const char *ac4 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-bc\",\"turn_id\":\"4\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *ad4 = "{\"action\":\"response.audio.done\",\"data\":{\"run_id\":\"run-bc\",\"turn_id\":\"4\"}}";
    const char *tr_done5 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"查一下日程\",\"turn\":\"5\"}}";

    mock_ws_emit_text(sp_start, strlen(sp_start)); /* Started in READY! */
    mock_ws_emit_text(as4, strlen(as4));
    mock_ws_emit_text(ac4, strlen(ac4));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    mock_ws_emit_text(ad4, strlen(ad4));
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-bc", "4", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(tr_done5, strlen(tr_done5));
    ORB_TEST_CHECK(!obs.last_ex_rejected);
    mock_net_advance_ms(10000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 2);

    /* Case E: Async on_audio_stop returning -1 defers playback.stopped to caller's ACK queue */
    mock_ws_clear_tx();
    const char *as5 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-r5\",\"turn_id\":\"6\",\"kind\":\"speech\"}}";
    const char *stop5 = "{\"action\":\"response.audio.stop\",\"data\":{\"reason\":\"barge-in\",\"run_id\":\"run-r5\",\"turn_id\":\"6\"}}";
    mock_ws_emit_text(as5, strlen(as5));
    mock_ws_emit_text(stop5, strlen(stop5));
    ORB_TEST_EQ_INT(obs.stop_count, 1);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.stopped"), 0); /* Deferred by -1 return */
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* Worker drains bounded ACK queue: chunk.completed BEFORE playback.stopped */
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-r5", "6", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_live_playback_stopped(live, "run-r5", "6", 180), ORB_NET_OK);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.chunk.completed"), 1);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.stopped"), 1);
    const char *ps = find_tx_by_action("playback.stopped", 0);
    ORB_TEST_CHECK(ps != NULL);
    cJSON *jps = cJSON_Parse(ps);
    ORB_TEST_CHECK(jps != NULL);
    ORB_TEST_EQ_INT(cJSON_GetObjectItemCaseSensitive(jps, "played_audio_ms")->valueint, 180);
    cJSON_Delete(jps);

    svc_live_destroy(live);
    mock_net_reset();

    /* Case F: Legacy callback (on_transcript_ex == NULL) suppresses rejected trailing turn in READY */
    memset(&obs, 0, sizeof(obs));
    cfg.cbs.on_transcript_ex = NULL;
    live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));
    mock_ws_emit_text(as1, strlen(as1));
    mock_ws_emit_text(ac1, strlen(ac1));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(tr_upd2, strlen(tr_upd2));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(ic_no2, strlen(ic_no2));
    mock_ws_emit_text(ad1, strlen(ad1));
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-r1", "1", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    mock_ws_emit_text(tr_done2, strlen(tr_done2));
    ORB_TEST_EQ_INT(obs.user_final_count, 0); /* Suppressed for legacy callback */
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(tr_done4, strlen(tr_done4));
    ORB_TEST_EQ_INT(obs.user_final_count, 1); /* Delivered for accepted turn */
    ORB_TEST_EQ_STR(obs.last_user_text, "今天天气怎么样");

    svc_live_destroy(live);
    mock_net_reset();
}

static void test_live_rejection_speech_stopped_after_playback_finished(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    obs.stop_return_played_ms = 50;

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
    cfg.cbs.on_transcript = obs_on_transcript;
    cfg.cbs.on_transcript_ex = obs_on_transcript_ex;
    cfg.cbs.on_input_completed = obs_on_input_completed;
    cfg.cbs.on_input_speech = obs_on_input_speech;
    cfg.cbs.on_transcript_revised = obs_on_transcript_revised;
    cfg.cbs.on_watchdog_timeout = obs_on_watchdog;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    ORB_TEST_EQ_STR(mock_ws_last_url(),
                    "wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0");
    mock_ws_emit_connected();

    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-rej-pb\"}}";
    const char *s2 = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    uint8_t dummy_pcm[3200];
    memset(dummy_pcm, 0x33, sizeof(dummy_pcm));
    const char *sp_start = "{\"action\":\"input.speech.started\",\"data\":{}}";
    const char *sp_stop  = "{\"action\":\"input.speech.stopped\",\"data\":{}}";
    const char *ic_no2   = "{\"action\":\"input.completed\",\"data\":{\"outcome\":\"no_response\",\"turn\":\"2\"}}";
    const char *ic_no_an = "{\"action\":\"input.completed\",\"data\":{\"outcome\":\"no_response\"}}";
    const char *ic_no4   = "{\"action\":\"input.completed\",\"data\":{\"outcome\":\"no_response\",\"turn\":\"4\"}}";

    /* 1. Named turn="2", speech.stopped + input.completed(no_response) arrive AFTER
     *    response.audio.done + last chunk ACK (state already READY), with NO audio.stop. */
    mock_net_set_now_ms(5000);
    const char *as1 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-pb-1\",\"turn_id\":\"1\",\"kind\":\"speech\"}}";
    const char *ac1 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-pb-1\",\"turn_id\":\"1\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *ad1 = "{\"action\":\"response.audio.done\",\"data\":{\"run_id\":\"run-pb-1\",\"turn_id\":\"1\"}}";
    const char *tr_upd2  = "{\"action\":\"input.transcript.updated\",\"data\":{\"text\":\"哎呀\",\"stable_text\":\"哎呀\",\"turn\":\"2\"}}";
    const char *tr_done2 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"哎呀，我水杯放哪儿去了\",\"turn\":\"2\"}}";

    mock_ws_emit_text(as1, strlen(as1));
    mock_ws_emit_text(ac1, strlen(ac1));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);

    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(tr_upd2, strlen(tr_upd2));

    /* Playback finishes BEFORE input.speech.stopped arrives */
    mock_ws_emit_text(ad1, strlen(ad1));
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-pb-1", "1", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(ic_no2, strlen(ic_no2));
    mock_ws_emit_text(tr_done2, strlen(tr_done2));

    ORB_TEST_EQ_INT(obs.user_ex_count, 1);
    ORB_TEST_EQ_INT(obs.user_ex_rejected_count, 1);
    ORB_TEST_CHECK(obs.last_ex_rejected);
    ORB_TEST_EQ_STR(obs.last_ex_turn, "2");
    ORB_TEST_EQ_INT(obs.input_completed_count, 1);
    ORB_TEST_EQ_STR(obs.last_ic_outcome, "no_response");
    mock_net_advance_ms(12000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 0);

    /* 2. Anonymous overlapping speech whose input.completed(no_response) lands after READY */
    const char *as2 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-pb-2\",\"turn_id\":\"2\",\"kind\":\"speech\"}}";
    const char *ac2 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-pb-2\",\"turn_id\":\"2\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *ad2 = "{\"action\":\"response.audio.done\",\"data\":{\"run_id\":\"run-pb-2\",\"turn_id\":\"2\"}}";
    const char *tr_done3 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"嗯嗯\",\"turn\":\"3\"}}";

    mock_ws_emit_text(as2, strlen(as2));
    mock_ws_emit_text(ac2, strlen(ac2));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(ad2, strlen(ad2));
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-pb-2", "2", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(ic_no_an, strlen(ic_no_an));
    mock_ws_emit_text(tr_done3, strlen(tr_done3));
    ORB_TEST_EQ_INT(obs.user_ex_count, 2);
    ORB_TEST_EQ_INT(obs.user_ex_rejected_count, 2);
    ORB_TEST_CHECK(obs.last_ex_rejected);
    mock_net_advance_ms(12000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 0);

    /* 3. Real board barge-in order: speech.started (SPEAKING) -> speech.stopped ->
     *    transcript.done (BEFORE audio.stop!) -> response.audio.stop -> input.completed(response).
     *    MUST NOT be marked rejected, and MUST arm 10s watchdog once accepted! */
    const char *as3 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-pb-3\",\"turn_id\":\"3\",\"kind\":\"speech\"}}";
    const char *stop3 = "{\"action\":\"response.audio.stop\",\"data\":{\"reason\":\"barge-in\",\"run_id\":\"run-pb-3\",\"turn_id\":\"3\"}}";
    const char *tr_done4 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"赶紧救我！\",\"turn\":\"4\"}}";
    const char *ic_ok4 = "{\"action\":\"input.completed\",\"data\":{\"outcome\":\"response\",\"turn\":\"4\",\"run_id\":\"run-pb-new\"}}";

    mock_ws_emit_text(as3, strlen(as3));
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(tr_done4, strlen(tr_done4));
    ORB_TEST_EQ_INT(obs.user_ex_count, 3);
    ORB_TEST_EQ_INT(obs.user_ex_rejected_count, 2);
    ORB_TEST_CHECK(!obs.last_ex_rejected);
    ORB_TEST_EQ_STR(obs.last_ex_text, "赶紧救我！");

    mock_ws_emit_text(stop3, strlen(stop3));
    mock_ws_emit_text(ic_ok4, strlen(ic_ok4));
    ORB_TEST_EQ_STR(obs.last_ic_outcome, "response");
    ORB_TEST_EQ_STR(obs.last_ic_run_id, "run-pb-new");
    mock_net_advance_ms(10000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 1);

    /* 4. Non-overlapping speech in READY that gets input.completed(no_response) MUST disarm watchdog */
    const char *tr_done4b = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"咳嗽\",\"turn\":\"4\"}}";
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(tr_done4b, strlen(tr_done4b));
    mock_ws_emit_text(ic_no4, strlen(ic_no4));
    mock_net_advance_ms(12000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 1);

    /* 5. Genuine new speech in READY after those rejections MUST be accepted and arm watchdog */
    const char *tr_done5 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"现在几点了\",\"turn\":\"5\"}}";
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(tr_done5, strlen(tr_done5));
    ORB_TEST_EQ_INT(obs.user_ex_count, 5);
    ORB_TEST_EQ_INT(obs.user_ex_rejected_count, 2);
    ORB_TEST_CHECK(!obs.last_ex_rejected);
    mock_net_advance_ms(10000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 2);

    /* 6. Real barge-in (response.audio.stop received before speech.stopped) MUST be accepted and arm watchdog */
    const char *as4 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-pb-4\",\"turn_id\":\"5\",\"kind\":\"speech\"}}";
    const char *stop4 = "{\"action\":\"response.audio.stop\",\"data\":{\"reason\":\"barge-in\",\"run_id\":\"run-pb-4\",\"turn_id\":\"5\"}}";
    const char *tr_done6 = "{\"action\":\"input.transcript.done\",\"data\":{\"text\":\"等一下\",\"turn\":\"6\"}}";
    mock_ws_emit_text(as4, strlen(as4));
    mock_ws_emit_text(sp_start, strlen(sp_start));
    mock_ws_emit_text(stop4, strlen(stop4));
    mock_ws_emit_text(sp_stop, strlen(sp_stop));
    mock_ws_emit_text(tr_done6, strlen(tr_done6));
    ORB_TEST_EQ_INT(obs.user_ex_count, 6);
    ORB_TEST_EQ_INT(obs.user_ex_rejected_count, 2);
    ORB_TEST_CHECK(!obs.last_ex_rejected);
    mock_net_advance_ms(10000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(obs.watchdog_count, 3);

    svc_live_destroy(live);
    mock_net_reset();
}

static void test_live_ws_backpressure_preserves_ack_state_and_playback_stopped(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    obs.stop_return_played_ms = 90;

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
    cfg.cbs.on_error = obs_on_error;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    ORB_TEST_EQ_STR(mock_ws_last_url(),
                    "wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0");
    mock_ws_emit_connected();

    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-bp\"}}";
    const char *s2 = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    uint8_t dummy_pcm[3200];
    memset(dummy_pcm, 0x44, sizeof(dummy_pcm));

    /* A. playback.chunk.completed hits ORB_NET_ERR_QUEUE_FULL -> MUST NOT increment chunks_played
     *    or prematurely emit playback.completed / transition to READY. */
    mock_ws_clear_tx();
    const char *as1 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-bp-1\",\"turn_id\":\"1\",\"kind\":\"speech\"}}";
    const char *ac1 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-bp-1\",\"turn_id\":\"1\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *ac2 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-bp-1\",\"turn_id\":\"1\",\"chunk_id\":\"2\",\"duration_ms\":100}}";
    const char *ad1 = "{\"action\":\"response.audio.done\",\"data\":{\"run_id\":\"run-bp-1\",\"turn_id\":\"1\"}}";
    mock_ws_emit_text(as1, strlen(as1));
    mock_ws_emit_text(ac1, strlen(ac1));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    mock_ws_emit_text(ac2, strlen(ac2));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    mock_ws_emit_text(ad1, strlen(ad1));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);

    mock_ws_set_fail_on_substring("playback.chunk.completed", 1, ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-bp-1", "1", "1"), ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.chunk.completed"), 0);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.completed"), 0);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);

    /* Retry chunk 1 succeeds -> chunks_played is 1 (not 2!), so playback.completed NOT sent yet */
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-bp-1", "1", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.chunk.completed"), 1);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.completed"), 0);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);

    /* Now chunk 2 completes -> playback.completed sent once and state transitions to READY */
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-bp-1", "1", "2"), ORB_NET_OK);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.chunk.completed"), 2);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.completed"), 1);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* B. playback.chunk.completed succeeds, but playback.completed hits ORB_NET_ERR_QUEUE_FULL ->
     *    completed_sent stays false & state stays SPEAKING until svc_live_poll() retries and succeeds. */
    mock_ws_clear_tx();
    const char *as2 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-bp-2\",\"turn_id\":\"2\",\"kind\":\"speech\"}}";
    const char *ac21 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-bp-2\",\"turn_id\":\"2\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *ad2 = "{\"action\":\"response.audio.done\",\"data\":{\"run_id\":\"run-bp-2\",\"turn_id\":\"2\"}}";
    mock_ws_emit_text(as2, strlen(as2));
    mock_ws_emit_text(ac21, strlen(ac21));
    mock_ws_emit_binary(dummy_pcm, sizeof(dummy_pcm));
    mock_ws_emit_text(ad2, strlen(ad2));

    mock_ws_set_fail_on_substring("playback.completed", 1, ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(svc_live_chunk_played(live, "run-bp-2", "2", "1"), ORB_NET_OK);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.chunk.completed"), 1);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.completed"), 0);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_SPEAKING);

    svc_live_poll(live);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.completed"), 1);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.completed"), 1); /* No duplicate */

    /* C. Synchronous on_audio_stop playback.stopped hits ORB_NET_ERR_QUEUE_FULL ->
     *    MUST NOT be lost; retried cleanly on svc_live_poll(). */
    mock_ws_clear_tx();
    const char *as3 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-bp-3\",\"turn_id\":\"3\",\"kind\":\"speech\"}}";
    const char *stop3 = "{\"action\":\"response.audio.stop\",\"data\":{\"reason\":\"barge-in\",\"run_id\":\"run-bp-3\",\"turn_id\":\"3\"}}";
    mock_ws_emit_text(as3, strlen(as3));
    mock_ws_set_fail_on_substring("playback.stopped", 1, ORB_NET_ERR_QUEUE_FULL);
    mock_ws_emit_text(stop3, strlen(stop3));
    ORB_TEST_EQ_INT(count_tx_by_action("playback.stopped"), 0);

    svc_live_poll(live);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.stopped"), 1);
    const char *ps = find_tx_by_action("playback.stopped", 0);
    ORB_TEST_CHECK(ps != NULL);
    cJSON *jps = cJSON_Parse(ps);
    ORB_TEST_CHECK(jps != NULL);
    ORB_TEST_EQ_INT(cJSON_GetObjectItemCaseSensitive(jps, "played_audio_ms")->valueint, 90);
    cJSON_Delete(jps);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.stopped"), 1); /* No duplicate */

    /* D. Saturating audio FIFO (32 binary PCM frames) MUST NOT block control ACKs */
    mock_ws_clear_tx();
    mock_ws_enable_fifo_quota(true, 48, 32);
    uint8_t ul_pcm[1280];
    memset(ul_pcm, 0x55, sizeof(ul_pcm));
    for (int i = 0; i < 32; i++) {
        ORB_TEST_EQ_INT(svc_live_send_pcm(live, ul_pcm, sizeof(ul_pcm)), ORB_NET_OK);
    }
    ORB_TEST_EQ_INT(svc_live_send_pcm(live, ul_pcm, sizeof(ul_pcm)), ORB_NET_ERR_QUEUE_FULL);
    ORB_TEST_EQ_INT(mock_ws_fifo_audio_depth(), 32);
    /* Reserved 16 control slots still accept playback.stopped cleanly */
    ORB_TEST_EQ_INT(svc_live_playback_stopped(live, "run-bp-3", "3", 123), ORB_NET_OK);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.stopped"), 1);
    ORB_TEST_EQ_INT(mock_ws_tx_text_class(0), ORB_WS_TX_CONTROL);

    svc_live_destroy(live);
    mock_net_reset();
}

/* ---- Direct Host Tests of Firmware firmware/components/orb_net/orb_net_ws.c ---- */
#define ORB_NET_WS_HOST_TEST 1
#include "../../firmware/components/orb_net/orb_net_ws.c"

typedef struct {
    atomic_bool connected;
    atomic_int  closed_events;
    atomic_int  text_events;
    atomic_int  events_after_destroy;
    atomic_int  tx_results_after_destroy;
    atomic_bool destroy_started;
    atomic_int  tx_sent_ctrl;
    atomic_int  tx_sent_audio;
    atomic_int  tx_failed_ctrl;
    atomic_int  tx_failed_audio;
    atomic_int  tx_dropped;
    atomic_uint last_close_code;
    atomic_int  bin_events;
    uint8_t    *last_bin_buf;
    size_t      last_bin_cap;
    size_t      last_bin_len;
} fw_ws_obs_t;

static void fw_ws_test_on_event(orb_ws_t *ws, const orb_ws_event_t *evt, void *ud)
{
    (void)ws;
    fw_ws_obs_t *o = (fw_ws_obs_t *)ud;
    if (!o || !evt) return;
    if (atomic_load(&o->destroy_started)) {
        atomic_fetch_add(&o->events_after_destroy, 1);
    }
    if (evt->type == ORB_WS_EVT_CONNECTED) {
        atomic_store(&o->connected, true);
    } else if (evt->type == ORB_WS_EVT_TEXT) {
        atomic_fetch_add(&o->text_events, 1);
    } else if (evt->type == ORB_WS_EVT_BINARY) {
        if (o->last_bin_buf && evt->data && evt->len <= o->last_bin_cap) {
            memcpy(o->last_bin_buf, evt->data, evt->len);
        }
        o->last_bin_len = evt->len;
        atomic_fetch_add(&o->bin_events, 1);
    } else if (evt->type == ORB_WS_EVT_CLOSED) {
        atomic_store(&o->last_close_code, evt->close_code);
        atomic_fetch_add(&o->closed_events, 1);
    }
}

static void fw_ws_test_on_tx_result(orb_ws_t *ws, const orb_ws_tx_result_t *res, void *ud)
{
    (void)ws;
    fw_ws_obs_t *o = (fw_ws_obs_t *)ud;
    if (!o || !res) return;
    if (atomic_load(&o->destroy_started)) {
        atomic_fetch_add(&o->tx_results_after_destroy, 1);
    }
    if (res->outcome == ORB_WS_TX_OUTCOME_SENT) {
        if (res->tx_class == ORB_WS_TX_AUDIO) atomic_fetch_add(&o->tx_sent_audio, 1);
        else atomic_fetch_add(&o->tx_sent_ctrl, 1);
    } else if (res->outcome == ORB_WS_TX_OUTCOME_FAILED) {
        if (res->tx_class == ORB_WS_TX_AUDIO) atomic_fetch_add(&o->tx_failed_audio, 1);
        else atomic_fetch_add(&o->tx_failed_ctrl, 1);
    } else if (res->outcome == ORB_WS_TX_OUTCOME_DROPPED) {
        atomic_fetch_add(&o->tx_dropped, 1);
    }
}

static void test_fw_orb_net_ws_fifo_control_reservation_and_tx_outcomes(void)
{
    fw_ws_harness_reset();
    fw_ws_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    orb_ws_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = "ws://127.0.0.1:9999/realtime";
    cfg.on_event = fw_ws_test_on_event;
    cfg.on_tx_result = fw_ws_test_on_tx_result;
    cfg.user_data = &obs;

    orb_ws_t *ws = fw_orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    g_fw_ws.tracked_ws_ptr = ws;

    /* Wait for CONNECTED event */
    for (int i = 0; i < 100 && !atomic_load(&obs.connected); i++) {
        fw_ws_sleep_ms(5);
    }
    ORB_TEST_CHECK(atomic_load(&obs.connected));
    ORB_TEST_CHECK(fw_orb_ws_is_connected(ws));

    /* Hold TX task inside first send so we can saturate the queues deterministically */
    fw_ws_set_tx_gate(true);
    const char *prime = "{\"action\":\"ping\"}";
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, prime, strlen(prime)), ORB_NET_OK);
    for (int i = 0; i < 100 && atomic_load(&g_fw_ws.tx_entered_send) < 1; i++) {
        fw_ws_sleep_ms(5);
    }
    ORB_TEST_EQ_INT(atomic_load(&g_fw_ws.tx_entered_send), 1);

    /* Enqueue 18 audio frames (640 B each, seq=0..17): queue caps at ORB_WS_TX_AUDIO_MAX_ITEMS (12)
     * and drops the oldest 6 stale frames (seq=0..5), retaining seq=6..17. */
    uint8_t pcm[640];
    for (int i = 0; i < 18; i++) {
        memset(pcm, (uint8_t)i, sizeof(pcm));
        ORB_TEST_EQ_INT(fw_orb_ws_send_binary(ws, pcm, sizeof(pcm)), ORB_NET_OK);
    }
    /* Oversized single audio frame (> ORB_WS_TX_AUDIO_MAX_BYTES) MUST be rejected with QUEUE_FULL */
    uint8_t *huge_audio = (uint8_t *)calloc(1, ORB_WS_TX_AUDIO_MAX_BYTES + 64U);
    ORB_TEST_CHECK(huge_audio != NULL);
    ORB_TEST_EQ_INT(fw_orb_ws_send_binary(ws, huge_audio, ORB_WS_TX_AUDIO_MAX_BYTES + 64U),
                    ORB_NET_ERR_QUEUE_FULL);
    free(huge_audio);

    /* Enqueue control frames AFTER audio backlog: must fit independently up to ORB_WS_TX_CTRL_MAX_ITEMS (32)
     * AND preempt ALL queued audio frames on the wire! */
    const char *ctrl_stop = "{\"action\":\"playback.stopped\"}";
    const char *ctrl_mic  = "{\"action\":\"mic_state\",\"enabled\":true}";
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, ctrl_stop, strlen(ctrl_stop)), ORB_NET_OK);
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, ctrl_mic, strlen(ctrl_mic)), ORB_NET_OK);
    for (int i = 2; i < (int)ORB_WS_TX_CTRL_MAX_ITEMS; i++) {
        ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, ctrl_stop, strlen(ctrl_stop)), ORB_NET_OK);
    }
    /* Next control frame exceeds ORB_WS_TX_CTRL_MAX_ITEMS -> ORB_NET_ERR_QUEUE_FULL */
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, ctrl_stop, strlen(ctrl_stop)), ORB_NET_ERR_QUEUE_FULL);

    /* Release gate and inject 2 write failures -> verify SENT vs FAILED reporting + priority order */
    pthread_mutex_lock(&g_fw_ws.gate_mu);
    g_fw_ws.send_fail_next = 2; /* Fails prime + 1st queued ctrl */
    g_fw_ws.hold_tx_gate = false;
    pthread_cond_broadcast(&g_fw_ws.gate_cv);
    pthread_mutex_unlock(&g_fw_ws.gate_mu);

    const uint32_t expected_wire = ORB_WS_TX_CTRL_MAX_ITEMS + ORB_WS_TX_AUDIO_MAX_ITEMS + 1U;
    for (int i = 0; i < 300; i++) {
        orb_ws_tx_stats_t st;
        fw_orb_ws_get_tx_stats(ws, &st);
        if (st.sent_control + st.failed_control + st.sent_audio + st.failed_audio >= expected_wire) {
            break;
        }
        fw_ws_sleep_ms(5);
    }

    orb_ws_tx_stats_t st;
    ORB_TEST_CHECK(fw_orb_ws_get_tx_stats(ws, &st));
    ORB_TEST_EQ_INT(st.enqueued_audio, 18);
    ORB_TEST_EQ_INT(st.dropped_audio_stale, 6);
    ORB_TEST_EQ_INT(st.enqueued_control, (int)(ORB_WS_TX_CTRL_MAX_ITEMS + 1U)); /* 1 prime + 32 ctrl */
    ORB_TEST_EQ_INT(st.rejected_queue_full, 2); /* 1 huge audio + 1 overflow ctrl */
    ORB_TEST_EQ_INT(st.failed_control, 2);
    ORB_TEST_EQ_INT(st.failed_audio, 0);
    ORB_TEST_EQ_INT(st.sent_control, (int)(ORB_WS_TX_CTRL_MAX_ITEMS - 1U)); /* 31 succeeded */
    ORB_TEST_EQ_INT(st.sent_audio, (int)ORB_WS_TX_AUDIO_MAX_ITEMS); /* 12 newest succeeded */
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_dropped), 6); /* 6 stale audio evictions reported in FIFO order */

    /* Verify strict wire ordering: ALL 31 remaining control frames were sent BEFORE the 12 audio frames,
     * and the 12 audio frames are strictly seq=6..17 (oldest 0..5 evicted). */
    pthread_mutex_lock(&g_fw_ws.trace_mu);
    ORB_TEST_EQ_INT((int)g_fw_ws.sent_log_len, 31 + 12);
    for (size_t i = 0; i < 31; i++) {
        ORB_TEST_CHECK(!g_fw_ws.sent_log[i].binary);
    }
    for (size_t i = 0; i < 12; i++) {
        ORB_TEST_CHECK(g_fw_ws.sent_log[31 + i].binary);
        ORB_TEST_EQ_INT(g_fw_ws.sent_log[31 + i].len, 640);
        ORB_TEST_EQ_INT(g_fw_ws.sent_log[31 + i].first_byte, (int)(6U + i));
    }
    pthread_mutex_unlock(&g_fw_ws.trace_mu);

    /* Close -> subsequent sends and duplicate close MUST return ORB_NET_ERR_CLOSED */
    ORB_TEST_EQ_INT(fw_orb_ws_close(ws, 1000, "done"), ORB_NET_OK);
    ORB_TEST_EQ_INT(fw_orb_ws_send_text(ws, ctrl_stop, strlen(ctrl_stop)), ORB_NET_ERR_CLOSED);
    ORB_TEST_EQ_INT(fw_orb_ws_send_binary(ws, pcm, sizeof(pcm)), ORB_NET_ERR_CLOSED);
    ORB_TEST_EQ_INT(fw_orb_ws_close(ws, 1000, "dup"), ORB_NET_ERR_CLOSED);

    fw_orb_ws_destroy(ws);
    ORB_TEST_EQ_INT(atomic_load(&g_fw_ws.uaf_violations), 0);
}

static void test_fw_orb_net_ws_slow_close_over_1s_join_order_no_uaf(void)
{
    fw_ws_harness_reset();
    /* Simulate slow network matching esp_websocket_client.c:1535-1563:
     * - close frame send takes 1100 ms (> 1s)
     * - server STOPPED wait takes 2150 ms (> 1s and > 2000 ms close timeout, forcing REQUESTED_STOP_BIT)
     * - late RX DATA + CLOSED + FINISH arrive while owner is waiting in orb_ws_destroy() */
    g_fw_ws.close_send_delay_ms = 1100;
    g_fw_ws.close_stopped_wait_delay_ms = 2150;
    g_fw_ws.emit_late_rx_during_close = true;

    fw_ws_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    orb_ws_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = SVC_LIVE_DEFAULT_URL;
    cfg.on_event = fw_ws_test_on_event;
    cfg.on_tx_result = fw_ws_test_on_tx_result;
    cfg.user_data = &obs;

    orb_ws_t *ws = fw_orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    g_fw_ws.tracked_ws_ptr = ws;

    for (int i = 0; i < 100 && !atomic_load(&obs.connected); i++) {
        fw_ws_sleep_ms(5);
    }
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    /* Initiate graceful close, let TX task enter esp_websocket_client_close_with_code() */
    ORB_TEST_EQ_INT(fw_orb_ws_close(ws, 1000, "slow network close"), ORB_NET_OK);
    for (int i = 0; i < 100 && atomic_load(&g_fw_ws.tx_entered_close) < 1; i++) {
        fw_ws_sleep_ms(5);
    }
    ORB_TEST_EQ_INT(atomic_load(&g_fw_ws.tx_entered_close), 1);

    /* Owner calls destroy while slow close (> 1s send + > 2s STOPPED wait) is still in flight */
    fw_ws_sleep_ms(100);
    atomic_store(&obs.destroy_started, true);
    uint64_t t0 = fw_ws_mono_ms();
    fw_orb_ws_destroy(ws);
    uint64_t destroy_ms = fw_ws_mono_ms() - t0;

    /* Confirm slow close genuinely exceeded 1s on BOTH send and STOPPED wait, and forced-stop path ran */
    ORB_TEST_CHECK(atomic_load(&g_fw_ws.close_timeout_ms_seen) >= 2000U);
    ORB_TEST_CHECK(atomic_load(&g_fw_ws.close_elapsed_ms) >= 3000U);
    ORB_TEST_CHECK(destroy_ms >= 2800U);
    ORB_TEST_CHECK(atomic_load(&g_fw_ws.close_forced_stop));

    /* Verify strict owner teardown order:
     * close finishes -> TX joins (tx_done) -> SDK stop -> SDK destroy -> ws memory freed */
    int i_close_enter  = fw_ws_trace_index(FW_WS_TRACE_CLOSE_ENTER);
    int i_close_sent   = fw_ws_trace_index(FW_WS_TRACE_CLOSE_SENT);
    int i_close_forced = fw_ws_trace_index(FW_WS_TRACE_CLOSE_TIMEOUT_FORCED);
    int i_close_exit   = fw_ws_trace_index(FW_WS_TRACE_CLOSE_EXIT);
    int i_tx_done      = fw_ws_trace_index(FW_WS_TRACE_TX_DONE_GIVE);
    int i_stop_enter   = fw_ws_trace_index(FW_WS_TRACE_SDK_STOP_ENTER);
    int i_stop_exit    = fw_ws_trace_index(FW_WS_TRACE_SDK_STOP_EXIT);
    int i_sdk_destroy  = fw_ws_trace_index(FW_WS_TRACE_SDK_DESTROY);
    int i_ws_free      = fw_ws_trace_index(FW_WS_TRACE_WS_FREE);

    ORB_TEST_CHECK(i_close_enter >= 0);
    ORB_TEST_CHECK(i_close_enter < i_close_sent);
    ORB_TEST_CHECK(i_close_sent < i_close_forced);
    ORB_TEST_CHECK(i_close_forced < i_close_exit);
    ORB_TEST_CHECK(i_close_exit < i_tx_done);
    ORB_TEST_CHECK(i_tx_done < i_stop_enter);
    ORB_TEST_CHECK(i_stop_enter < i_stop_exit);
    ORB_TEST_CHECK(i_stop_exit < i_sdk_destroy);
    ORB_TEST_CHECK(i_sdk_destroy < i_ws_free);

    /* Zero use-after-free violations and zero user callbacks after destroy started */
    ORB_TEST_EQ_INT(atomic_load(&g_fw_ws.uaf_violations), 0);
    ORB_TEST_EQ_INT(atomic_load(&obs.events_after_destroy), 0);
    ORB_TEST_EQ_INT(atomic_load(&obs.tx_results_after_destroy), 0);
}

static void test_b2_svc_live_passes_output_transcript_run_id_and_response_ended(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = false;
    cfg.mic_enabled_on_open = true;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_transcript_ex = obs_on_transcript_ex;
    cfg.cbs.on_response_ended = obs_on_response_ended;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    ORB_TEST_EQ_STR(mock_ws_last_url(),
                    "wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0");
    mock_ws_emit_connected();

    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-b2\"}}";
    const char *s2 = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));

    const char *tu = "{\"action\":\"output.transcript.updated\",\"data\":{\"run_id\":\"run-b2-early\",\"turn_id\":\"3\",\"text\":\"提前\"}}";
    const char *td = "{\"action\":\"output.transcript.done\",\"data\":{\"run_id\":\"run-b2-early\",\"turn_id\":\"3\",\"text\":\"提前到达\"}}";
    const char *re = "{\"action\":\"response.ended\",\"data\":{\"run_id\":\"run-b2-early\",\"turn_id\":\"3\",\"status\":\"completed\"}}";

    mock_ws_emit_text(tu, strlen(tu));
    ORB_TEST_EQ_INT(obs.bot_ex_count, 1);
    ORB_TEST_EQ_STR(obs.last_bot_ex_run_id, "run-b2-early");
    ORB_TEST_EQ_STR(obs.last_bot_ex_turn, "3");
    ORB_TEST_EQ_STR(obs.last_bot_ex_text, "提前");
    ORB_TEST_CHECK(!obs.last_bot_ex_final);

    mock_ws_emit_text(td, strlen(td));
    ORB_TEST_EQ_INT(obs.bot_ex_count, 2);
    ORB_TEST_EQ_STR(obs.last_bot_ex_run_id, "run-b2-early");
    ORB_TEST_EQ_STR(obs.last_bot_ex_turn, "3");
    ORB_TEST_EQ_STR(obs.last_bot_ex_text, "提前到达");
    ORB_TEST_CHECK(obs.last_bot_ex_final);

    mock_ws_emit_text(re, strlen(re));
    ORB_TEST_EQ_INT(obs.response_ended_count, 1);
    ORB_TEST_EQ_STR(obs.last_ended_run_id, "run-b2-early");
    ORB_TEST_EQ_STR(obs.last_ended_turn_id, "3");
    ORB_TEST_EQ_STR(obs.last_ended_status, "completed");

    svc_live_destroy(live);
    mock_net_reset();
}

static void test_i3_svc_live_interrupted_missing_text_is_null(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = false;
    cfg.mic_enabled_on_open = true;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_interrupted = obs_on_interrupted;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    ORB_TEST_EQ_STR(mock_ws_last_url(),
                    "wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0");
    mock_ws_emit_connected();

    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-i3\"}}";
    const char *s2 = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));

    /* 1. Missing `text` field -> partial_text MUST be NULL (no calibration text) */
    const char *i_missing = "{\"action\":\"response.interrupted\",\"data\":{\"run_id\":\"run-i3\",\"turn_id\":\"1\",\"reason\":\"barge-in\"}}";
    mock_ws_emit_text(i_missing, strlen(i_missing));
    ORB_TEST_EQ_INT(obs.interrupted_count, 1);
    ORB_TEST_CHECK(!obs.interrupted_has_text);

    /* 2. Explicit JSON null -> partial_text MUST be NULL */
    const char *i_null = "{\"action\":\"response.interrupted\",\"data\":{\"run_id\":\"run-i3\",\"turn_id\":\"1\",\"reason\":\"barge-in\",\"text\":null}}";
    mock_ws_emit_text(i_null, strlen(i_null));
    ORB_TEST_EQ_INT(obs.interrupted_count, 2);
    ORB_TEST_CHECK(!obs.interrupted_has_text);

    /* 3. Valid string `text` -> delivered non-NULL */
    const char *i_valid = "{\"action\":\"response.interrupted\",\"data\":{\"run_id\":\"run-i3\",\"turn_id\":\"1\",\"reason\":\"barge-in\",\"text\":\"第一轮\"}}";
    mock_ws_emit_text(i_valid, strlen(i_valid));
    ORB_TEST_EQ_INT(obs.interrupted_count, 3);
    ORB_TEST_CHECK(obs.interrupted_has_text);
    ORB_TEST_EQ_STR(obs.interrupted_text, "第一轮");

    svc_live_destroy(live);
    mock_net_reset();
}

static void test_poc05_handshake_and_url_compat(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    ORB_TEST_CHECK(svc_live_url_is_poc05(SVC_LIVE_DEFAULT_URL));
    ORB_TEST_CHECK(svc_live_url_is_poc05("wss://example.com/playground/moss-live-platform/v1/realtime?model=moss-live-1.0"));
    ORB_TEST_CHECK(!svc_live_url_is_poc05("wss://api.mosi.cn/v1/realtime?model=moss-live-1.0"));
    ORB_TEST_CHECK(!svc_live_url_is_poc05(NULL));
    ORB_TEST_CHECK(!svc_live_has_api_key_override());

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = false;
    cfg.mic_enabled_on_open = true;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_error = obs_on_error;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    ORB_TEST_EQ_STR(mock_ws_last_url(),
                    "wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0");
    mock_ws_emit_connected();
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_ATTACHING);

    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-poc05\"}}";
    mock_ws_emit_text(s1, strlen(s1));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONFIGURING);

    /* P0-1: Default poc05 config (no custom persona_prompt/instructions) MUST skip session.update
     * and media.configure, immediately sending change_voice("voice-female@r1") to preserve
     * poc05 prefix-warm KV cache and avoid injecting unsupported set_emotion instructions. */
    ORB_TEST_EQ_INT(count_tx_by_action("session.update"), 0);
    ORB_TEST_EQ_INT(count_tx_by_action("media.configure"), 0);
    ORB_TEST_EQ_INT(count_tx_by_action("mic_state"), 0);
    ORB_TEST_EQ_INT(count_tx_by_action("change_voice"), 1);
    {
        const char *cv = find_tx_by_action("change_voice", 0);
        ORB_TEST_CHECK(cv != NULL);
        cJSON *jcv = cJSON_Parse(cv);
        ORB_TEST_CHECK(jcv != NULL);
        const cJSON *jvn = cJSON_GetObjectItemCaseSensitive(jcv, "voice_name");
        ORB_TEST_CHECK(cJSON_IsString(jvn) && strcmp(jvn->valuestring, SVC_LIVE_POC05_DEFAULT_VOICE) == 0);
        ORB_TEST_EQ_STR(jvn->valuestring, "voice-female@r1");
        cJSON_Delete(jcv);
    }

    const char *vc = "{\"action\":\"voice_changed\",\"data\":{\"name\":\"voice-female@r1\"}}";
    mock_ws_emit_text(vc, strlen(vc));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    ORB_TEST_EQ_INT(count_tx_by_action("mic_state"), 1);
    const char *ms = find_tx_by_action("mic_state", 0);
    ORB_TEST_CHECK(ms != NULL);
    cJSON *jms = cJSON_Parse(ms);
    ORB_TEST_CHECK(jms != NULL);
    ORB_TEST_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(jms, "enabled")));
    cJSON_Delete(jms);
    ORB_TEST_EQ_INT(obs.error_count, 0);

    svc_live_destroy(live);
    mock_net_reset();

    /* Custom persona_prompt on poc05 DOES send session.update (still omitting tools and default set_emotion instructions) */
    memset(&obs, 0, sizeof(obs));
    cfg.persona_prompt = "自定义人设";
    cfg.instructions = NULL;
    live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();
    mock_ws_emit_text(s1, strlen(s1));
    ORB_TEST_EQ_INT(count_tx_by_action("session.update"), 1);
    {
        const char *su = find_tx_by_action("session.update", 0);
        ORB_TEST_CHECK(su != NULL);
        cJSON *jsu = cJSON_Parse(su);
        ORB_TEST_CHECK(jsu != NULL);
        const cJSON *jsess = cJSON_GetObjectItemCaseSensitive(jsu, "session");
        ORB_TEST_CHECK(cJSON_IsObject(jsess));
        ORB_TEST_CHECK(cJSON_GetObjectItemCaseSensitive(jsess, "persona") != NULL);
        ORB_TEST_CHECK(cJSON_GetObjectItemCaseSensitive(jsess, "instructions") == NULL);
        ORB_TEST_CHECK(cJSON_GetObjectItemCaseSensitive(jsess, "tools") == NULL);
        cJSON_Delete(jsu);
    }
    const char *s2 = "{\"action\":\"session.updated\",\"data\":{\"error\":\"\"}}";
    mock_ws_emit_text(s2, strlen(s2));
    ORB_TEST_EQ_INT(count_tx_by_action("change_voice"), 1);
    mock_ws_emit_text(vc, strlen(vc));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    svc_live_destroy(live);
    mock_net_reset();

    /* Explicit SVC_LIVE_COMPAT_MOSI override works even with a poc05 URL: keeps full session.update + tools + media.configure */
    memset(&obs, 0, sizeof(obs));
    cfg.persona_prompt = NULL;
    cfg.instructions = NULL;
    cfg.compat_mode = SVC_LIVE_COMPAT_MOSI;
    live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();
    mock_ws_emit_text(s1, strlen(s1));
    ORB_TEST_EQ_INT(count_tx_by_action("session.update"), 1);
    {
        const char *su = find_tx_by_action("session.update", 0);
        cJSON *jsu = cJSON_Parse(su);
        const cJSON *jsess = cJSON_GetObjectItemCaseSensitive(jsu, "session");
        ORB_TEST_CHECK(cJSON_GetObjectItemCaseSensitive(jsess, "persona") != NULL);
        ORB_TEST_CHECK(cJSON_GetObjectItemCaseSensitive(jsess, "instructions") != NULL);
        ORB_TEST_CHECK(cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(jsess, "tools")));
        cJSON_Delete(jsu);
    }
    mock_ws_emit_text(s2, strlen(s2));
    ORB_TEST_EQ_INT(count_tx_by_action("change_voice"), 0);
    ORB_TEST_EQ_INT(count_tx_by_action("media.configure"), 1);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONFIGURING);
    const char *mc = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(mc, strlen(mc));
    ORB_TEST_EQ_INT(count_tx_by_action("change_voice"), 0);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    svc_live_destroy(live);
    mock_net_reset();
}

static void test_poc05_change_voice_error_fallback_and_reconnect(void)
{
    mock_net_reset();
    mock_net_set_now_ms(1000);
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = true;
    cfg.mic_enabled_on_open = true;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_error = obs_on_error;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();

    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-vc-err\"}}";
    const char *s2 = "{\"action\":\"session.updated\",\"data\":{\"error\":\"\"}}";
    mock_ws_emit_text(s1, strlen(s1));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONFIGURING);
    ORB_TEST_EQ_INT(count_tx_by_action("session.update"), 0);
    ORB_TEST_EQ_INT(count_tx_by_action("change_voice"), 1);
    ORB_TEST_EQ_INT(count_tx_by_action("mic_state"), 0);

    /* Server rejects change_voice with error -> must log warning, degrade gracefully, send mic_state(true), enter READY */
    const char *err = "{\"action\":\"error\",\"data\":{\"error\":{\"code\":\"unknown_voice\",\"message\":\"unknown voice_name\"}}}";
    mock_ws_emit_text(err, strlen(err));
    ORB_TEST_EQ_INT(obs.error_count, 1);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    ORB_TEST_EQ_INT(count_tx_by_action("mic_state"), 1);
    {
        const char *ms = find_tx_by_action("mic_state", 0);
        ORB_TEST_CHECK(ms != NULL);
        cJSON *jms = cJSON_Parse(ms);
        ORB_TEST_CHECK(jms != NULL);
        ORB_TEST_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(jms, "enabled")));
        cJSON_Delete(jms);
    }

    /* Reconnect after drop -> re-attaches session, skips session.update, and MUST send change_voice again */
    mock_ws_emit_closed(1006, "network drop");
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_RECONNECT_WAIT);
    mock_ws_clear_tx();
    obs.error_count = 0;

    mock_net_advance_ms(1000);
    svc_live_poll(live);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONNECTING);
    mock_ws_emit_connected();
    mock_ws_emit_text(s1, strlen(s1));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_CONFIGURING);
    ORB_TEST_EQ_INT(count_tx_by_action("session.update"), 0);
    ORB_TEST_EQ_INT(count_tx_by_action("change_voice"), 1);
    ORB_TEST_EQ_INT(count_tx_by_action("mic_state"), 0);

    const char *vc = "{\"action\":\"voice_changed\",\"data\":{\"name\":\"voice-female@r1\"}}";
    mock_ws_emit_text(vc, strlen(vc));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    ORB_TEST_EQ_INT(count_tx_by_action("mic_state"), 1);
    ORB_TEST_EQ_INT(obs.error_count, 0);

    svc_live_destroy(live);
    mock_net_reset();

    /* Explicit api.mosi.cn URL with SVC_LIVE_COMPAT_AUTO must NEVER send change_voice even if voice_name is set */
    memset(&obs, 0, sizeof(obs));
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = "wss://api.mosi.cn/v1/realtime?model=moss-live-1.0";
    cfg.voice_name = "voice-female@r1";
    cfg.auto_reconnect = false;
    cfg.mic_enabled_on_open = true;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_error = obs_on_error;
    cfg.user_data = &obs;

    live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(s2, strlen(s2));
    const char *mc = "{\"action\":\"media.configured\",\"data\":{\"output_audio\":{\"sample_rate\":16000,\"channels\":1}}}";
    mock_ws_emit_text(mc, strlen(mc));
    ORB_TEST_EQ_INT(count_tx_by_action("change_voice"), 0);
    ORB_TEST_EQ_INT(count_tx_by_action("media.configure"), 1);
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);
    ORB_TEST_EQ_INT(obs.error_count, 0);

    svc_live_destroy(live);
    mock_net_reset();
}

static void test_decim3_fir_unit_and_frequency_response(void)
{
    /* 1. Sample rate inference helper */
    ORB_TEST_EQ_INT(svc_live_infer_sample_rate(9600, 1, 100), 48000);
    ORB_TEST_EQ_INT(svc_live_infer_sample_rate(19200, 1, 200), 48000);
    ORB_TEST_EQ_INT(svc_live_infer_sample_rate(4800, 1, 100), 24000);
    ORB_TEST_EQ_INT(svc_live_infer_sample_rate(3200, 1, 100), 16000);
    ORB_TEST_EQ_INT(svc_live_infer_sample_rate(3200, 1, 0), 0);
    ORB_TEST_EQ_INT(svc_live_infer_sample_rate(9600, 1, 999), 0);

    /* 2. DC unity gain (steady-state constant 10000 -> exact 10000) */
    svc_live_decim3_t st;
    svc_live_decim3_reset(&st);
    int16_t dc_in[300];
    int16_t dc_out[100];
    for (size_t i = 0; i < 300; i++) dc_in[i] = 10000;
    size_t n_dc = svc_live_decim3_process(&st, dc_in, 300, dc_out, 100);
    ORB_TEST_EQ_INT(n_dc, 100);
    for (size_t i = 10; i < 100; i++) {
        ORB_TEST_EQ_INT(dc_out[i], 10000);
    }

    /* 3. Cross-frame continuity & non-multiple-of-3 boundary chunks:
     *    bit-for-bit identical to single contiguous 4800-sample pass */
    int16_t sine48[4800];
    int16_t ref16[1600];
    int16_t split16[1600];
    for (size_t i = 0; i < 4800; i++) {
        double v = 20000.0 * sin(2.0 * 3.14159265358979323846 * 1000.0 * (double)i / 48000.0);
        sine48[i] = (int16_t)llround(v);
    }
    svc_live_decim3_reset(&st);
    size_t n_ref = svc_live_decim3_process(&st, sine48, 4800, ref16, 1600);
    ORB_TEST_EQ_INT(n_ref, 1600);

    /* Measure passband RMS of 1 kHz tone (skip initial 16-sample transient) */
    double sum_in_sq = 0.0, sum_out_sq = 0.0;
    for (size_t i = 48; i < 4800; i++) sum_in_sq += (double)sine48[i] * (double)sine48[i];
    for (size_t i = 16; i < 1600; i++) sum_out_sq += (double)ref16[i] * (double)ref16[i];
    double rms_in = sqrt(sum_in_sq / (4800.0 - 48.0));
    double rms_out = sqrt(sum_out_sq / (1600.0 - 16.0));
    double pass_db = 20.0 * log10(rms_out / rms_in);
    ORB_TEST_CHECK(fabs(pass_db) < 0.5);

    /* Uneven chunk splits (including 1, 2, 7, 13, 19, 100, 101, 102, 500, remainder) */
    static const size_t splits[] = {1, 2, 7, 13, 19, 100, 101, 102, 500, 3955};
    svc_live_decim3_reset(&st);
    size_t pos_in = 0, pos_out = 0;
    for (size_t s = 0; s < sizeof(splits) / sizeof(splits[0]); s++) {
        size_t got = svc_live_decim3_process(&st, sine48 + pos_in, splits[s],
                                             split16 + pos_out, 1600 - pos_out);
        pos_in += splits[s];
        pos_out += got;
    }
    ORB_TEST_EQ_INT(pos_in, 4800);
    ORB_TEST_EQ_INT(pos_out, 1600);
    ORB_TEST_CHECK(memcmp(ref16, split16, sizeof(ref16)) == 0);

    /* 4. Anti-aliasing stopband rejection: 12 kHz & 16 kHz tones attenuated > 45 dB */
    static const double stop_freqs[] = {12000.0, 16000.0};
    for (size_t f = 0; f < 2; f++) {
        for (size_t i = 0; i < 4800; i++) {
            double v = 24000.0 * sin(2.0 * 3.14159265358979323846 * stop_freqs[f] * (double)i / 48000.0);
            sine48[i] = (int16_t)llround(v);
        }
        svc_live_decim3_reset(&st);
        size_t n_stop = svc_live_decim3_process(&st, sine48, 4800, ref16, 1600);
        ORB_TEST_EQ_INT(n_stop, 1600);
        double sq_in = 0.0, sq_out = 0.0;
        for (size_t i = 48; i < 4800; i++) sq_in += (double)sine48[i] * (double)sine48[i];
        for (size_t i = 16; i < 1600; i++) sq_out += (double)ref16[i] * (double)ref16[i];
        double atten_db = 20.0 * log10((sqrt(sq_out / (1600.0 - 16.0)) + 1e-6) / sqrt(sq_in / (4800.0 - 48.0)));
        ORB_TEST_CHECK(atten_db < -45.0);
    }

    /* 5. Worst-case full-scale alternating input never overflows int32 or wraps */
    int16_t rail_in[120];
    int16_t rail_out[40];
    for (size_t i = 0; i < 120; i++) rail_in[i] = (i & 1) ? 32767 : -32768;
    svc_live_decim3_reset(&st);
    size_t n_rail = svc_live_decim3_process(&st, rail_in, 120, rail_out, 40);
    ORB_TEST_EQ_INT(n_rail, 40);
    for (size_t i = 10; i < 40; i++) {
        /* Nyquist 24 kHz alternating rail must be near 0 after low-pass FIR */
        ORB_TEST_CHECK(abs(rail_out[i]) < 200);
    }
}

static void test_poc05_48khz_downlink_inference_and_large_frames(void)
{
    mock_net_reset();
    live_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    int16_t captured[8000];
    obs.capture_pcm = captured;
    obs.capture_cap = 8000;
    obs.stop_return_played_ms = 50;

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = false;
    cfg.mic_enabled_on_open = true;
    cfg.cbs.on_state = obs_on_state;
    cfg.cbs.on_audio_started = obs_on_audio_started;
    cfg.cbs.on_audio_chunk = obs_on_audio_chunk;
    cfg.cbs.on_audio_done = obs_on_audio_done;
    cfg.cbs.on_audio_stop = obs_on_audio_stop;
    cfg.cbs.on_interrupted = obs_on_interrupted;
    cfg.cbs.on_error = obs_on_error;
    cfg.user_data = &obs;

    svc_live_t *live = svc_live_create(&cfg);
    ORB_TEST_CHECK(live != NULL);
    ORB_TEST_EQ_INT(svc_live_connect(live), ORB_NET_OK);
    mock_ws_emit_connected();
    const char *s1 = "{\"action\":\"session_attached\",\"data\":{\"session_id\":\"s-48k\"}}";
    const char *vc = "{\"action\":\"voice_changed\",\"data\":{\"name\":\"voice-female@r1\"}}";
    mock_ws_emit_text(s1, strlen(s1));
    mock_ws_emit_text(vc, strlen(vc));
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* Generate 300ms (14400 samples @ 48kHz) 1 kHz sine; send as 9600B (100ms) + 19200B (200ms) */
    int16_t *pcm48 = (int16_t *)malloc(14400 * sizeof(int16_t));
    ORB_TEST_CHECK(pcm48 != NULL);
    for (size_t i = 0; i < 14400; i++) {
        pcm48[i] = (int16_t)llround(16000.0 * sin(2.0 * 3.14159265358979323846 * 1000.0 * (double)i / 48000.0));
    }

    const char *as = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"session-24e8646654c1412fa4aa518983c8b00b/generation/1\",\"turn_id\":\"session-24e8646654c1412fa4aa518983c8b00b/voice/1/1\",\"kind\":\"speech\"}}";
    const char *c1 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"session-24e8646654c1412fa4aa518983c8b00b/generation/1\",\"turn_id\":\"session-24e8646654c1412fa4aa518983c8b00b/voice/1/1\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *c2 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"session-24e8646654c1412fa4aa518983c8b00b/generation/1\",\"turn_id\":\"session-24e8646654c1412fa4aa518983c8b00b/voice/1/1\",\"chunk_id\":\"2\",\"duration_ms\":200}}";
    const char *ad = "{\"action\":\"response.audio.done\",\"data\":{\"run_id\":\"session-24e8646654c1412fa4aa518983c8b00b/generation/1\",\"turn_id\":\"session-24e8646654c1412fa4aa518983c8b00b/voice/1/1\"}}";

    mock_ws_emit_text(as, strlen(as));
    mock_ws_emit_text(c1, strlen(c1));
    mock_ws_emit_binary((const uint8_t *)pcm48, 4800 * sizeof(int16_t)); /* 9,600 B */
    ORB_TEST_EQ_INT(obs.chunk_count, 1);
    ORB_TEST_EQ_STR(obs.last_chunk_turn_id, "session-24e8646654c1412fa4aa518983c8b00b/voice/1/1");
    ORB_TEST_EQ_INT(obs.last_chunk_pcm_len, 3200);
    ORB_TEST_EQ_INT(obs.last_chunk_sr, 16000);
    ORB_TEST_EQ_INT(obs.last_chunk_ch, 1);
    ORB_TEST_EQ_INT(obs.last_chunk_dur_ms, 100);

    mock_ws_emit_text(c2, strlen(c2));
    mock_ws_emit_binary((const uint8_t *)(pcm48 + 4800), 9600 * sizeof(int16_t)); /* 19,200 B */
    ORB_TEST_EQ_INT(obs.chunk_count, 2);
    ORB_TEST_EQ_INT(obs.last_chunk_pcm_len, 6400);
    ORB_TEST_EQ_INT(obs.last_chunk_sr, 16000);
    ORB_TEST_EQ_INT(obs.last_chunk_dur_ms, 200);
    ORB_TEST_EQ_INT(obs.capture_samples, 4800); /* 14400 / 3 == 4800 */

    /* Playback ACKs preserve full 50-char poc05 turn_id without truncation */
    mock_ws_emit_text(ad, strlen(ad));
    ORB_TEST_EQ_INT(svc_live_chunk_played(live,
                                          "session-24e8646654c1412fa4aa518983c8b00b/generation/1",
                                          "session-24e8646654c1412fa4aa518983c8b00b/voice/1/1", "1"),
                    ORB_NET_OK);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.completed"), 0);
    ORB_TEST_EQ_INT(svc_live_chunk_played(live,
                                          "session-24e8646654c1412fa4aa518983c8b00b/generation/1",
                                          "session-24e8646654c1412fa4aa518983c8b00b/voice/1/1", "2"),
                    ORB_NET_OK);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.chunk.completed"), 2);
    ORB_TEST_EQ_INT(count_tx_by_action("playback.completed"), 1);
    {
        const char *pc = find_tx_by_action("playback.completed", 0);
        ORB_TEST_CHECK(pc != NULL);
        cJSON *jpc = cJSON_Parse(pc);
        ORB_TEST_CHECK(jpc != NULL);
        ORB_TEST_EQ_STR(cJSON_GetObjectItemCaseSensitive(jpc, "turn_id")->valuestring,
                        "session-24e8646654c1412fa4aa518983c8b00b/voice/1/1");
        cJSON_Delete(jpc);
    }
    ORB_TEST_EQ_INT(svc_live_get_state(live), SVC_LIVE_STATE_READY);

    /* Verify FIR reset on response.audio.stop / new response.audio.started:
     * Feed a non-zero impulse run, interrupt with stop, then start a zero run -> output MUST be all 0. */
    const char *as2 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-48k-2\",\"turn_id\":\"2\",\"kind\":\"speech\"}}";
    const char *c2_1 = "{\"action\":\"response.audio.context\",\"data\":{\"run_id\":\"run-48k-2\",\"turn_id\":\"2\",\"chunk_id\":\"1\",\"duration_ms\":100}}";
    const char *stop2 = "{\"action\":\"response.audio.stop\",\"data\":{\"run_id\":\"run-48k-2\",\"turn_id\":\"2\",\"reason\":\"barge-in\"}}";
    mock_ws_emit_text(as2, strlen(as2));
    mock_ws_emit_text(c2_1, strlen(c2_1));
    mock_ws_emit_binary((const uint8_t *)pcm48, 4800 * sizeof(int16_t));
    mock_ws_emit_text(stop2, strlen(stop2));

    obs.capture_samples = 0;
    int16_t zeros48[4800];
    memset(zeros48, 0, sizeof(zeros48));
    const char *as3 = "{\"action\":\"response.audio.started\",\"data\":{\"run_id\":\"run-48k-3\",\"turn_id\":\"3\",\"kind\":\"speech\"}}";
    mock_ws_emit_text(as3, strlen(as3));
    /* No response.audio.context -> poc05 fallback defaults to 48 kHz and computes duration_ms=100 */
    mock_ws_emit_binary((const uint8_t *)zeros48, sizeof(zeros48));
    ORB_TEST_EQ_INT(obs.last_chunk_pcm_len, 3200);
    ORB_TEST_EQ_INT(obs.last_chunk_sr, 16000);
    ORB_TEST_EQ_INT(obs.last_chunk_dur_ms, 100);
    for (size_t i = 0; i < obs.capture_samples; i++) {
        ORB_TEST_EQ_INT(captured[i], 0);
    }

    free(pcm48);
    svc_live_destroy(live);
    mock_net_reset();
}

static void test_fw_orb_net_ws_large_frame_and_continuation_reassembly(void)
{
    fw_ws_harness_reset();
    fw_ws_obs_t obs;
    memset(&obs, 0, sizeof(obs));
    uint8_t *recv_buf = (uint8_t *)malloc(24576);
    uint8_t *src_19k = (uint8_t *)malloc(19200);
    uint8_t *src_12k = (uint8_t *)malloc(12000);
    ORB_TEST_CHECK(recv_buf && src_19k && src_12k);
    for (size_t i = 0; i < 19200; i++) src_19k[i] = (uint8_t)((i * 37U + 11U) & 0xFFU);
    for (size_t i = 0; i < 12000; i++) src_12k[i] = (uint8_t)((i * 53U + 7U) & 0xFFU);
    obs.last_bin_buf = recv_buf;
    obs.last_bin_cap = 24576;

    orb_ws_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = SVC_LIVE_DEFAULT_URL;
    cfg.rx_buf_size = 32 * 1024;
    cfg.on_event = fw_ws_test_on_event;
    cfg.on_tx_result = fw_ws_test_on_tx_result;
    cfg.user_data = &obs;

    orb_ws_t *ws = fw_orb_ws_connect(&cfg);
    ORB_TEST_CHECK(ws != NULL);
    for (int i = 0; i < 200 && !atomic_load(&obs.connected); i++) {
        fw_ws_sleep_ms(5);
    }
    ORB_TEST_CHECK(atomic_load(&obs.connected));

    /* 1. Single 19,200 B binary frame delivered across 5 transport reads (4096 B each) */
    for (size_t off = 0; off < 19200; off += 4096) {
        size_t chunk = (19200 - off > 4096) ? 4096 : (19200 - off);
        esp_websocket_event_data_t d;
        memset(&d, 0, sizeof(d));
        d.data_ptr = (const char *)(src_19k + off);
        d.data_len = (int)chunk;
        d.op_code = 0x02;
        d.payload_len = 19200;
        d.payload_offset = (int)off;
        d.fin = true;
        ws_event_handler(ws, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_DATA, &d);
    }
    ORB_TEST_EQ_INT(atomic_load(&obs.bin_events), 1);
    ORB_TEST_EQ_INT(obs.last_bin_len, 19200);
    ORB_TEST_CHECK(memcmp(recv_buf, src_19k, 19200) == 0);

    /* 2. Multi-fragment RFC 6455 message: frame 1 (op=0x02, fin=0, 5000B) + frame 2 (op=0x00, fin=1, 7000B) */
    {
        esp_websocket_event_data_t d;
        memset(&d, 0, sizeof(d));
        d.data_ptr = (const char *)src_12k;
        d.data_len = 4096;
        d.op_code = 0x02;
        d.payload_len = 5000;
        d.payload_offset = 0;
        d.fin = false;
        ws_event_handler(ws, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_DATA, &d);

        d.data_ptr = (const char *)(src_12k + 4096);
        d.data_len = 904;
        d.payload_offset = 4096;
        ws_event_handler(ws, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_DATA, &d);
        ORB_TEST_EQ_INT(atomic_load(&obs.bin_events), 1); /* Not complete yet */

        /* Continuation frame restarts payload_offset at 0 */
        d.data_ptr = (const char *)(src_12k + 5000);
        d.data_len = 4096;
        d.op_code = 0x00;
        d.payload_len = 7000;
        d.payload_offset = 0;
        d.fin = true;
        ws_event_handler(ws, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_DATA, &d);
        ORB_TEST_EQ_INT(atomic_load(&obs.bin_events), 1);

        d.data_ptr = (const char *)(src_12k + 9096);
        d.data_len = 2904;
        d.payload_offset = 4096;
        ws_event_handler(ws, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_DATA, &d);
    }
    ORB_TEST_EQ_INT(atomic_load(&obs.bin_events), 2);
    ORB_TEST_EQ_INT(obs.last_bin_len, 12000);
    ORB_TEST_CHECK(memcmp(recv_buf, src_12k, 12000) == 0);

    fw_orb_ws_destroy(ws);
    free(recv_buf);
    free(src_19k);
    free(src_12k);
}

int main(void)
{
    ORB_TEST_RUN(test_parse_emotion_args_unit);
    ORB_TEST_RUN(test_live_probe_jsonl_replay);
    ORB_TEST_RUN(test_live_watchdog_and_fallback_binary_pairing);
    ORB_TEST_RUN(test_live_duplex_speech_and_rejection_vs_bargein);
    ORB_TEST_RUN(test_live_initial_handshake_failure_and_disconnect_cleanup);
    ORB_TEST_RUN(test_live_rejection_speech_stopped_before_transcript_done_and_ready_boundary);
    ORB_TEST_RUN(test_live_rejection_speech_stopped_after_playback_finished);
    ORB_TEST_RUN(test_live_ws_backpressure_preserves_ack_state_and_playback_stopped);
    ORB_TEST_RUN(test_fw_orb_net_ws_fifo_control_reservation_and_tx_outcomes);
    ORB_TEST_RUN(test_fw_orb_net_ws_slow_close_over_1s_join_order_no_uaf);
    ORB_TEST_RUN(test_b2_svc_live_passes_output_transcript_run_id_and_response_ended);
    ORB_TEST_RUN(test_i3_svc_live_interrupted_missing_text_is_null);
    ORB_TEST_RUN(test_poc05_handshake_and_url_compat);
    ORB_TEST_RUN(test_poc05_change_voice_error_fallback_and_reconnect);
    ORB_TEST_RUN(test_decim3_fir_unit_and_frequency_response);
    ORB_TEST_RUN(test_poc05_48khz_downlink_inference_and_large_frames);
    ORB_TEST_RUN(test_fw_orb_net_ws_large_frame_and_continuation_reassembly);
    ORB_TEST_SUMMARY("test_svc_live");
}
