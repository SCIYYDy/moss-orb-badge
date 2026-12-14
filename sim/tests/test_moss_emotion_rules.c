#include "apps/moss/orb_moss.h"
#include "apps/moss/orb_moss_emotion_rules.h"
#include "apps/moss/orb_moss_live.h"
#include "apps/moss/orb_moss_subtitle.h"
#include "apps/orb_live_async.h"
#include "orb_platform_audio.h"
#include "orb_platform_net.h"
#include "svc_live.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Test Declarations for ORB_MOSS_LIVE_TESTING Hooks ---- */
void orb_moss_live_test_reset(void);
void orb_moss_live_test_inject_audio_started(const char *run_id, const char *turn_id,
                                            const char *kind);
void orb_moss_live_test_inject_transcript(svc_live_role_t role, const char *text,
                                          bool is_final);
void orb_moss_live_test_inject_output_transcript(const char *run_id, const char *turn_id,
                                                 const char *text, bool is_final);
void orb_moss_live_test_inject_response_ended(const char *run_id, const char *turn_id,
                                              const char *status);
void orb_moss_live_test_inject_state(svc_live_state_t st);
void orb_moss_live_test_inject_input_speech(bool started);
void orb_moss_live_test_inject_input_completed(const char *turn_id, const char *outcome,
                                               const char *run_id);
void orb_moss_live_test_inject_emotion(const char *emo_str, float intensity);
void orb_moss_live_test_inject_audio_stop(const char *run_id, const char *turn_id);
void orb_moss_live_test_inject_interrupted(const char *run_id, const char *turn_id,
                                           const char *partial_text);
void orb_moss_live_test_tick(uint64_t now_ms);
void orb_moss_live_test_end_session(uint32_t *out_total, uint32_t *out_tool,
                                    uint32_t *out_fallback, uint32_t *out_kept,
                                    uint32_t *out_overridden);

/* ---- Stub & Spy Platform Implementation for State Machine Tests ---- */

static uint64_t s_now_ms = 1000;
static int      s_emo_push_count = 0;
static orb_moss_emotion_t s_last_pushed_emo = ORB_MOSS_EMO_NEUTRAL;
static float              s_last_pushed_int = 0.0f;
static orb_moss_state_t   s_last_pushed_state = ORB_MOSS_STATE_IDLE;

static void reset_spies(void)
{
    s_emo_push_count    = 0;
    s_last_pushed_emo   = ORB_MOSS_EMO_NEUTRAL;
    s_last_pushed_int   = 0.0f;
    s_last_pushed_state = ORB_MOSS_STATE_IDLE;
}

orb_moss_emotion_t orb_moss_emotion_from_str(const char *name)
{
    if (!name) return ORB_MOSS_EMO_NEUTRAL;
    if (strcmp(name, "happy") == 0)     return ORB_MOSS_EMO_HAPPY;
    if (strcmp(name, "sad") == 0)       return ORB_MOSS_EMO_SAD;
    if (strcmp(name, "angry") == 0)     return ORB_MOSS_EMO_ANGRY;
    if (strcmp(name, "surprised") == 0) return ORB_MOSS_EMO_SURPRISED;
    if (strcmp(name, "thinking") == 0)  return ORB_MOSS_EMO_THINKING;
    if (strcmp(name, "sleepy") == 0)    return ORB_MOSS_EMO_SLEEPY;
    if (strcmp(name, "love") == 0)      return ORB_MOSS_EMO_LOVE;
    return ORB_MOSS_EMO_NEUTRAL;
}

const char *orb_moss_emotion_to_str(orb_moss_emotion_t emotion)
{
    switch (emotion) {
        case ORB_MOSS_EMO_HAPPY:     return "happy";
        case ORB_MOSS_EMO_SAD:       return "sad";
        case ORB_MOSS_EMO_ANGRY:     return "angry";
        case ORB_MOSS_EMO_SURPRISED: return "surprised";
        case ORB_MOSS_EMO_THINKING:  return "thinking";
        case ORB_MOSS_EMO_SLEEPY:    return "sleepy";
        case ORB_MOSS_EMO_LOVE:      return "love";
        default:                     return "neutral";
    }
}

void orb_moss_push_state(orb_moss_state_t state) { s_last_pushed_state = state; }
void orb_moss_push_user_text(const char *text, bool is_final) { (void)text; (void)is_final; }
void orb_moss_push_bot_text(const char *text, bool is_final) { (void)text; (void)is_final; }
void orb_moss_push_bot_start(uint32_t run_seq, const char *run_id, bool progressive)
{
    (void)run_seq; (void)run_id; (void)progressive;
}
void orb_moss_push_bot_run_text(uint32_t run_seq, const char *text, bool is_final)
{
    (void)run_seq; (void)text; (void)is_final;
}
void orb_moss_push_bot_progress(uint32_t run_seq, size_t spoken_chars)
{
    (void)run_seq; (void)spoken_chars;
}
void orb_moss_push_bot_freeze(uint32_t run_seq, size_t frozen_chars)
{
    (void)run_seq; (void)frozen_chars;
}
void orb_moss_push_bot_clear(void) {}
void orb_moss_push_level(float mic, float speaker) { (void)mic; (void)speaker; }
void orb_moss_push_user_speaking(bool active) { (void)active; }

void orb_moss_push_emotion(orb_moss_emotion_t emotion, float intensity)
{
    s_emo_push_count++;
    s_last_pushed_emo = emotion;
    s_last_pushed_int = intensity;
}

typedef struct {
    lv_async_cb_t cb;
    void         *ud;
} deferred_async_t;

static bool             s_defer_async = false;
static deferred_async_t s_async_q[32];
static int              s_async_q_count = 0;

static void clear_deferred_async(void)
{
    s_async_q_count = 0;
}

static void run_deferred_async(int idx)
{
    if (idx < 0 || idx >= s_async_q_count) return;
    lv_async_cb_t cb = s_async_q[idx].cb;
    void *ud = s_async_q[idx].ud;
    s_async_q[idx].cb = NULL;
    s_async_q[idx].ud = NULL;
    if (cb) cb(ud);
}

bool orb_live_async_call(lv_async_cb_t cb, void *user_data)
{
    if (s_defer_async) {
        if (s_async_q_count < 32) {
            s_async_q[s_async_q_count].cb = cb;
            s_async_q[s_async_q_count].ud = user_data;
            s_async_q_count++;
            return true;
        }
        return false;
    }
    if (cb) cb(user_data);
    return true;
}

float orb_live_rms_to_level(float rms) { return rms; }

uint64_t orb_net_now_ms(void) { return s_now_ms; }
void *orb_net_malloc(size_t size) { return malloc(size); }
void *orb_net_calloc(size_t n, size_t size) { return calloc(n, size); }
void orb_net_free(void *ptr) { free(ptr); }
bool orb_net_get_api_key(char *out, size_t out_cap)
{
    if (out && out_cap) out[0] = '\0';
    return false;
}

bool orb_audio_mic_start(const orb_audio_mic_cfg_t *cfg, orb_audio_mic_cb_t cb, void *ud)
{
    (void)cfg; (void)cb; (void)ud;
    return false;
}
void orb_audio_mic_stop(void) {}
float orb_audio_mic_get_rms(void) { return 0.0f; }
size_t orb_audio_play_write(const int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    (void)pcm; (void)timeout_ms;
    return samples;
}
uint64_t orb_audio_play_flush(void) { return 0; }
uint64_t orb_audio_play_get_played_samples(void) { return 0; }
size_t orb_audio_play_get_buffered_samples(void) { return 0; }
float orb_audio_play_get_rms(void) { return 0.0f; }
void orb_audio_play_set_stream_active(bool active) { (void)active; }
void orb_audio_play_set_duck(bool duck) { (void)duck; }
bool orb_audio_play_is_ducked(void) { return false; }
void orb_audio_play_get_stats(orb_audio_play_stats_t *out, bool reset)
{
    (void)reset;
    if (out) memset(out, 0, sizeof(*out));
}
void orb_audio_mic_get_stats(orb_audio_mic_stats_t *out, bool reset)
{
    (void)reset;
    if (out) memset(out, 0, sizeof(*out));
}
void orb_net_set_realtime_ps(bool enable) { (void)enable; }
bool orb_net_is_realtime_ps_active(void) { return false; }

bool svc_live_has_api_key_override(void) { return false; }
bool svc_live_resolve_api_key(char *buf, size_t buf_size, const char **out_source)
{
    if (out_source) *out_source = "nvs";
    return orb_net_get_api_key(buf, buf_size);
}
svc_live_t *svc_live_create(const svc_live_config_t *cfg) { (void)cfg; return NULL; }
int svc_live_connect(svc_live_t *live) { (void)live; return -1; }
void svc_live_disconnect(svc_live_t *live) { (void)live; }
void svc_live_destroy(svc_live_t *live) { (void)live; }
void svc_live_poll(svc_live_t *live) { (void)live; }
int svc_live_send_pcm(svc_live_t *live, const uint8_t *pcm, size_t len)
{
    (void)live; (void)pcm; (void)len;
    return 0;
}
int svc_live_set_mic(svc_live_t *live, bool enabled) { (void)live; (void)enabled; return 0; }
int svc_live_chunk_played(svc_live_t *live, const char *r, const char *t, const char *c)
{
    (void)live; (void)r; (void)t; (void)c;
    return 0;
}
int svc_live_playback_stopped(svc_live_t *live, const char *r, const char *t, uint32_t ms)
{
    (void)live; (void)r; (void)t; (void)ms;
    return 0;
}
svc_live_state_t svc_live_get_state(const svc_live_t *live)
{
    (void)live;
    return SVC_LIVE_STATE_READY;
}

bool svc_live_get_ws_stats(const svc_live_t *live, orb_ws_tx_stats_t *out)
{
    (void)live;
    if (out) memset(out, 0, sizeof(*out));
    return false;
}
svc_live_emotion_t svc_live_parse_emotion(const char *str)
{
    return (svc_live_emotion_t)orb_moss_emotion_from_str(str);
}

/* ---- Assertion Helper ---- */

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* ---- Sample Dataset: Probe Logs + 40+ Custom Samples ---- */

typedef struct {
    const char        *source;      /* "probe" or "custom" */
    const char        *user_text;
    const char        *bot_text;
    orb_moss_emotion_t expected;
    orb_moss_emotion_t alt_allowed; /* ORB_MOSS_EMO_COUNT if exact match required */
    bool               forbid_happy;
} emo_sample_t;

static const emo_sample_t s_samples[] = {
    /* === Real transcripts from docs/probe-logs/ === */
    {
        "probe",
        "给我讲个简短的小笑话吧。",
        "好呀，那我给你讲个短的。有一只小企鹅，它特别怕冷，就把自己裹成一团。结果第二天，它变成了一颗糯米糍。 嘿嘿，累的时候就瘫一会儿吧，我陪你。",
        ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false
    },
    {
        "probe",
        "今天有点累。",
        "嗯",
        ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false
    },
    {
        "probe",
        "给我讲个简短的小笑话吧。",
        "那我再",
        ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false
    },
    {
        "probe",
        "",
        "大家好，今天同步一下Orb Badge桌面小圆屏项目第一阶段的进展。",
        ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false
    },
    {
        "probe",
        "",
        "王威Sherry ESP32-S3原品版，预计周五到货，到货后我第一时间焊接调试麦克风和功放。",
        ORB_MOSS_EMO_THINKING, ORB_MOSS_EMO_NEUTRAL, false
    },
    {
        "probe",
        "",
        "音频固定用十六千赫兹单声道十六位小端PCM。",
        ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false
    },
    {
        "probe",
        "",
        "没问题，下周一中午前提交仓库，咱们下周三再碰一次联调。",
        ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false
    },
    {
        "probe",
        "",
        "好的，今天下午就把证书链核对清楚，没别的问题就先散会吧。",
        ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false
    },
    {
        "probe",
        "等一下，先别讲了，换个话题，用一句话夸夸我吧。",
        "好的，我想想怎么夸你。",
        ORB_MOSS_EMO_THINKING, ORB_MOSS_EMO_NEUTRAL, false
    },

    /* === Custom Samples (40+ covering all 8 emotions, EN/ZH, emojis, negations, user context) === */
    /* HAPPY (6) */
    { "custom", "小圆，今天心情怎么样？", "超开心呀！见到你就亮起来了！", ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "我拿到offer了！", "恭喜你呀！太棒了吧！🎉", ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "Tell me good news", "Haha, today is an awesome and wonderful day!", ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "嘻嘻，这件事也太好笑了吧😄", ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "Yay! Congrats on finishing the milestone! ^o^", ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "好耶，周末终于可以好好去玩啦！", ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false },

    /* SAD + User Sad Comfort (7) */
    { "custom", "其实开玩笑的，手机摔碎屏了", "呜呜好心疼，没划伤手吧？", ORB_MOSS_EMO_SAD, ORB_MOSS_EMO_COUNT, true },
    { "custom", "我好难过，今天被批评了", "别难过啦，抱抱你，一切都会好起来的！", ORB_MOSS_EMO_LOVE, ORB_MOSS_EMO_SAD, true },
    { "custom", "我好难过", "怎么了呀，发生什么事了？", ORB_MOSS_EMO_SAD, ORB_MOSS_EMO_LOVE, true },
    { "custom", "我失恋了好伤心", "会好起来的，我一直陪着你。", ORB_MOSS_EMO_LOVE, ORB_MOSS_EMO_SAD, true },
    { "custom", "I'm so sad today", "Don't cry, I'm here with you. 😢", ORB_MOSS_EMO_SAD, ORB_MOSS_EMO_LOVE, true },
    { "custom", "", "我今天真的不太开心，好委屈。", ORB_MOSS_EMO_SAD, ORB_MOSS_EMO_COUNT, true },
    { "custom", "", "I feel so heartbroken and lonely today...", ORB_MOSS_EMO_SAD, ORB_MOSS_EMO_COUNT, true },

    /* ANGRY (5) */
    { "custom", "那个路人撞了我还跑了", "太过分了！撞人怎能不道歉！", ORB_MOSS_EMO_ANGRY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "真是气死我了，这也太不讲道理了吧！😠", ORB_MOSS_EMO_ANGRY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "This is outrageous and completely unacceptable!", ORB_MOSS_EMO_ANGRY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "好烦死了，怎么每次都这样！😡", ORB_MOSS_EMO_ANGRY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "I am so angry and furious right now! >:(", ORB_MOSS_EMO_ANGRY, ORB_MOSS_EMO_COUNT, false },

    /* SURPRISED (5) */
    { "custom", "我刚中了个超级大奖！", "哇真的吗？快讲是什么奖品！", ORB_MOSS_EMO_SURPRISED, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "天哪！不会吧，这也太不可思议了？！", ORB_MOSS_EMO_SURPRISED, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "Whoa, OMG! Is that really true?! 🤯", ORB_MOSS_EMO_SURPRISED, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "竟然还有这种操作，真是让人震惊！", ORB_MOSS_EMO_SURPRISED, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "Wow, I am completely shocked and amazed! 😲", ORB_MOSS_EMO_SURPRISED, ORB_MOSS_EMO_COUNT, false },

    /* THINKING (5) */
    { "custom", "这道题怎么解？", "让我想想，这个问题要分析一下条件。", ORB_MOSS_EMO_THINKING, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "Hmm, let me think carefully about this. 🤔", ORB_MOSS_EMO_THINKING, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "容我想想，难道说还有另一种可能？", ORB_MOSS_EMO_THINKING, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "我正在仔细想想，琢磨一下这个方案。", ORB_MOSS_EMO_THINKING, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "Wondering why that happened, let me ponder... 🧐", ORB_MOSS_EMO_THINKING, ORB_MOSS_EMO_COUNT, false },

    /* SLEEPY (5) */
    { "custom", "好晚了，明天还要早起呢", "哈欠…我也困了，晚安好梦", ORB_MOSS_EMO_SLEEPY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "好困啊，我要去睡觉了，晚安💤", ORB_MOSS_EMO_SLEEPY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "Yawn... I'm feeling so sleepy, goodnight! 😴", ORB_MOSS_EMO_SLEEPY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "忙了一整天真的好疲惫，早点睡吧。", ORB_MOSS_EMO_SLEEPY, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "So drowsy and exhausted, sweet dreams, zzz.", ORB_MOSS_EMO_SLEEPY, ORB_MOSS_EMO_COUNT, false },

    /* LOVE (5) */
    { "custom", "算啦，有你陪着我就好多了", "嘿嘿，我也最喜欢陪你啦！", ORB_MOSS_EMO_LOVE, ORB_MOSS_EMO_HAPPY, false },
    { "custom", "", "好喜欢你呀，给你一个大大的抱抱！❤️", ORB_MOSS_EMO_LOVE, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "Aww, I love you so much! Sending big hugs! 🥰", ORB_MOSS_EMO_LOVE, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "摸摸头，我会一直陪着你的，好暖心。💕", ORB_MOSS_EMO_LOVE, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "贴贴比心，今天也要超级爱你哦！", ORB_MOSS_EMO_LOVE, ORB_MOSS_EMO_COUNT, false },

    /* Everyday Semantic & Conversational Tone Samples (Weather, Routing, Q&A, Care, Apology) */
    { "everyday", "今天星期几？", "今天是星期四，天气晴朗，气温二十度。", ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false },
    { "everyday", "帮我设个闹钟", "好的，已经帮你记下来了！", ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_COUNT, false },
    { "everyday", "", "你好呀，欢迎回来，今天有什么我可以帮您的？", ORB_MOSS_EMO_HAPPY, ORB_MOSS_EMO_THINKING, false },
    { "everyday", "", "你想听什么风格的音乐？", ORB_MOSS_EMO_THINKING, ORB_MOSS_EMO_COUNT, false },
    { "everyday", "去机场怎么走？", "我帮您规划一下路线，首先坐地铁二号线，大概需要四十分钟时间。", ORB_MOSS_EMO_THINKING, ORB_MOSS_EMO_COUNT, false },
    { "everyday", "深圳下午会下雨吗？", "提醒一下，下午有雷阵雨降温，大风挺大的，出门注意安全。", ORB_MOSS_EMO_SURPRISED, ORB_MOSS_EMO_COUNT, false },
    { "everyday", "帮我查一下内部工单", "不好意思，我暂时查不到这条记录，没办法直接修改。", ORB_MOSS_EMO_SAD, ORB_MOSS_EMO_COUNT, false },
    { "everyday", "今天降温了", "记得出门带伞，多添衣穿暖，照顾好自己呀。", ORB_MOSS_EMO_LOVE, ORB_MOSS_EMO_COUNT, false },
    { "everyday", "我加班刚回家", "辛苦啦，早点休息吧，好好睡一觉。", ORB_MOSS_EMO_SLEEPY, ORB_MOSS_EMO_LOVE, false },

    /* NEUTRAL & Conservative Negation / Backchannel Guards */
    { "custom", "", "我不喜欢吃香菜，但也没关系。", ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "我一点都不困，也不生气。", ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "The ambassador wore a glove made of wool.", ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "I am not sad and not angry at all.", ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "毫无疑问，不用想都知道流程已经结束了。", ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "好的。", ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false },
    { "custom", "", "Ok, I will check the schedule for tomorrow.", ORB_MOSS_EMO_NEUTRAL, ORB_MOSS_EMO_COUNT, false },
};

static void run_accuracy_suite(void)
{
    size_t n = sizeof(s_samples) / sizeof(s_samples[0]);
    int per_total[ORB_MOSS_EMO_COUNT]   = {0};
    int per_correct[ORB_MOSS_EMO_COUNT] = {0};
    int total_correct = 0;
    int neutral_fp    = 0;
    int probe_total   = 0;
    int probe_correct = 0;

    printf("\n=== MOSS Emotion Fallback Rule Accuracy Suite (%zu samples) ===\n", n);

    for (size_t i = 0; i < n; i++) {
        const emo_sample_t *sm = &s_samples[i];
        orb_moss_emo_eval_t ev;
        orb_moss_emotion_eval(sm->bot_text, sm->user_text, &ev);

        bool ok = (ev.emotion == sm->expected) ||
                  (sm->alt_allowed != ORB_MOSS_EMO_COUNT && ev.emotion == sm->alt_allowed);
        if (sm->forbid_happy && ev.emotion == ORB_MOSS_EMO_HAPPY) {
            ok = false;
        }

        per_total[sm->expected]++;
        if (ok) {
            per_correct[sm->expected]++;
            total_correct++;
        } else {
            printf("  [MISS #%zu] src=%s exp=%s pred=%s(%.2f) reason=%s bot=\"%s\"\n",
                   i, sm->source, orb_moss_emotion_to_str(sm->expected),
                   orb_moss_emotion_to_str(ev.emotion), (double)ev.intensity,
                   ev.reason, sm->bot_text);
        }

        if (sm->expected == ORB_MOSS_EMO_NEUTRAL &&
            sm->alt_allowed == ORB_MOSS_EMO_COUNT &&
            ev.emotion != ORB_MOSS_EMO_NEUTRAL) {
            neutral_fp++;
        }
        if (strcmp(sm->source, "probe") == 0) {
            probe_total++;
            if (ok) probe_correct++;
        }

        /* Sanity check intensity bounds */
        CHECK(ev.intensity >= 0.0f && ev.intensity <= 1.0f);
    }

    printf("\n| Emotion   | Samples | Correct | Accuracy |\n");
    printf("|-----------|---------|---------|----------|\n");
    for (int e = 0; e < (int)ORB_MOSS_EMO_COUNT; e++) {
        double acc = per_total[e] > 0 ? (100.0 * per_correct[e] / per_total[e]) : 0.0;
        printf("| %-9s | %7d | %7d | %6.1f%%  |\n",
               orb_moss_emotion_to_str((orb_moss_emotion_t)e),
               per_total[e], per_correct[e], acc);
    }
    double overall_acc = 100.0 * total_correct / (double)n;
    double probe_acc   = probe_total > 0 ? (100.0 * probe_correct / probe_total) : 0.0;
    printf("|-----------|---------|---------|----------|\n");
    printf("| TOTAL     | %7zu | %7d | %6.1f%%  |\n", n, total_correct, overall_acc);
    printf("Probe-log subset: %d/%d (%.1f%%) | Neutral false-positives: %d\n\n",
           probe_correct, probe_total, probe_acc, neutral_fp);

    CHECK(n >= 39);
    CHECK(neutral_fp == 0);
    CHECK(overall_acc >= 95.0);
    CHECK(probe_correct == probe_total);
}

static void test_rule_table_metadata(void)
{
    size_t count = 0;
    const orb_moss_emo_rule_t *rules = orb_moss_emotion_get_rules(&count);
    CHECK(rules != NULL);
    CHECK(count >= 100);

    /* Null / empty edge cases */
    orb_moss_emo_eval_t ev;
    orb_moss_emotion_eval(NULL, NULL, &ev);
    CHECK(ev.emotion == ORB_MOSS_EMO_NEUTRAL && !ev.matched);

    orb_moss_emotion_eval("", "我好难过", &ev);
    CHECK(ev.emotion == ORB_MOSS_EMO_NEUTRAL && !ev.matched);

    printf("[PASS] test_rule_table_metadata (%zu rules)\n", count);
}

static void test_live_state_machine_injected_events(void)
{
    printf("=== Testing orb_moss_live.c 220ms Fallback & Override State Machine ===\n");
    s_now_ms = 1000;
    orb_moss_live_test_reset();
    reset_spies();

    /* Round 1: Model omits set_emotion -> 220ms fallback pushes SAD/LOVE, then late tool overrides to SURPRISED */
    orb_moss_live_test_inject_audio_started("run-1", "1", "speech");
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_USER, "我好难过，手机摔碎了", true);
    s_now_ms = 1200;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "别难过啦，", false);
    orb_moss_live_test_tick(1419); /* 219 ms since first text -> MUST NOT fire */
    CHECK(s_emo_push_count == 0);

    s_now_ms = 1420; /* exactly 220 ms */
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "别难过啦，抱抱你，会好起来的！", false);
    orb_moss_live_test_tick(1420);
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_LOVE || s_last_pushed_emo == ORB_MOSS_EMO_SAD);
    CHECK(s_last_pushed_emo != ORB_MOSS_EMO_HAPPY);

    /* Late set_emotion arrives at +900ms -> must override fallback */
    s_now_ms = 2100;
    orb_moss_live_test_inject_emotion("surprised", 0.85f);
    CHECK(s_emo_push_count == 2);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_SURPRISED);
    CHECK(fabsf(s_last_pushed_int - 0.85f) < 1e-3f);

    /* Round 2: Model calls set_emotion normally BEFORE 220ms -> fallback must NOT fire */
    reset_spies();
    s_now_ms = 3000;
    orb_moss_live_test_inject_audio_started("run-2", "2", "speech");
    s_now_ms = 3250;
    orb_moss_live_test_inject_emotion("happy", 0.70f);
    CHECK(s_emo_push_count == 1);
    s_now_ms = 3350;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "太棒了！", true);
    s_now_ms = 4200;
    orb_moss_live_test_tick(4200);
    CHECK(s_emo_push_count == 1); /* Unchanged */

    /* Round 3: Backchannel "嗯" without set_emotion -> 保持 (no emotion push at >=220ms) */
    reset_spies();
    s_now_ms = 5000;
    orb_moss_live_test_inject_audio_started("run-3", "3", "backchannel");
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_USER, "今天有点累。", true);
    s_now_ms = 5200;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "嗯", true);
    s_now_ms = 5600;
    orb_moss_live_test_tick(5600);
    CHECK(s_emo_push_count == 0); /* Kept previous face emotion! */

    /* Round 4: Model omits set_emotion completely -> partial "好的，" waits, final triggers SLEEPY */
    reset_spies();
    s_now_ms = 7000;
    orb_moss_live_test_inject_audio_started("run-4", "4", "speech");
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_USER, "好晚了，明天早起", true);
    s_now_ms = 7200;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "好的，", false);
    s_now_ms = 7500;
    orb_moss_live_test_tick(7500); /* 3-char partial "好的，" -> backchannel keep so far */
    CHECK(s_emo_push_count == 0);
    s_now_ms = 8200;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "好的，哈欠…我也困了，晚安好梦", true);
    CHECK(s_emo_push_count == 1); /* Caught at final text! */
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_SLEEPY);

    /* Round 5: Barge-in before 220ms -> no fallback pushed, settles as 保持 */
    reset_spies();
    s_now_ms = 9000;
    orb_moss_live_test_inject_audio_started("run-5", "5", "speech");
    s_now_ms = 9200;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "那我再哈哈", false);
    s_now_ms = 9350; /* 150 ms < 220 ms */
    orb_moss_live_test_inject_audio_stop("run-5", "5");
    orb_moss_live_test_inject_interrupted("run-5", "5", "那我再");
    s_now_ms = 10200;
    orb_moss_live_test_tick(10200);
    CHECK(s_emo_push_count == 0); /* Suppressed due to barge-in interruption */

    /* End session and verify round stats & tool call rate */
    uint32_t total = 0, tool = 0, fb = 0, kept = 0, overridden = 0;
    orb_moss_live_test_end_session(&total, &tool, &fb, &kept, &overridden);
    CHECK(total == 5);
    CHECK(tool == 2);       /* Round 1 (late override) + Round 2 */
    CHECK(fb == 1);         /* Round 4 */
    CHECK(kept == 2);       /* Round 3 (backchannel) + Round 5 (barge-in) */
    CHECK(overridden == 1); /* Round 1 */

    printf("[PASS] test_live_state_machine_injected_events\n");
}

static void test_midturn_clause_switching_and_anti_stiff(void)
{
    printf("=== Testing Mid-Turn Clause Switching, Plain-Reply Liveliness & Anti-Stiff Variety ===\n");
    s_now_ms = 1000;
    orb_moss_live_test_reset();
    reset_spies();

    /* 1. User final transcript pushes THINKING state AND THINKING(0.58) emotion */
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_USER, "今天天气怎么样？", true);
    CHECK(s_last_pushed_state == ORB_MOSS_STATE_THINKING);
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_THINKING);
    CHECK(fabsf(s_last_pushed_int - 0.58f) < 1e-3f);

    /* 2. Long multi-clause reply: Clause 1 (sunny -> HAPPY) -> Clause 2 (storm alert -> SURPRISED) ->
     *    Clause 3 (caring coat/umbrella -> LOVE), all within ONE single round! */
    reset_spies();
    s_now_ms = 2000;
    orb_moss_live_test_inject_audio_started("run-mid-1", "10", "speech");
    s_now_ms = 2100;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "今天上午天气晴朗舒服。", false);
    s_now_ms = 2320; /* +220 ms -> Clause 1 fires HAPPY */
    orb_moss_live_test_tick(2320);
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_HAPPY);

    /* Too soon (< 1400 ms after 2320) -> MUST NOT thrash */
    s_now_ms = 3200;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT,
        "今天上午天气晴朗舒服。不过下午可能会突然下暴雨，出门注意安全！", false);
    orb_moss_live_test_tick(3200);
    CHECK(s_emo_push_count == 1);

    /* >= 1400 ms after 2320 (at 3750 ms) with new sentence punctuation -> dynamically switches to SURPRISED */
    s_now_ms = 3750;
    orb_moss_live_test_tick(3750);
    CHECK(s_emo_push_count == 2);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_SURPRISED);

    /* >= 1400 ms after 3750 (at 5200 ms) with Clause 3 -> dynamically switches to LOVE */
    s_now_ms = 5200;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT,
        "今天上午天气晴朗舒服。不过下午可能会突然下暴雨，出门注意安全！记得带伞添衣穿暖，照顾好自己呀。", true);
    orb_moss_live_test_tick(5200);
    CHECK(s_emo_push_count == 3);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_LOVE);

    /* 3. Plain factual replies across 3 consecutive turns MUST NOT lock on one static face */
    orb_moss_emo_eval_t ev1, ev2, ev3;
    const char *plain = "音频固定用十六千赫兹单声道十六位小端PCM。";
    orb_moss_emotion_eval_clause(plain, "", ORB_MOSS_EMO_NEUTRAL, 2, &ev1);
    CHECK(ev1.matched && (ev1.emotion == ORB_MOSS_EMO_HAPPY || ev1.emotion == ORB_MOSS_EMO_THINKING));
    orb_moss_emotion_eval_clause(plain, "", ev1.emotion, 3, &ev2);
    CHECK(ev2.matched && ev2.emotion != ev1.emotion); /* Alternates cleanly! */
    orb_moss_emotion_eval_clause(plain, "", ev2.emotion, 4, &ev3);
    CHECK(ev3.matched && ev3.emotion != ev2.emotion);

    /* Empathy guardrail on plain reply: when user is sad, NEVER pick HAPPY */
    orb_moss_emo_eval_t ev_empathy;
    orb_moss_emotion_eval_clause("事情已经登记在清单里面了。", "我今天好难过", ORB_MOSS_EMO_THINKING, 5, &ev_empathy);
    CHECK(ev_empathy.emotion != ORB_MOSS_EMO_HAPPY);

    /* 4. Non-backchannel negation releases stale ANGRY expression to NEUTRAL instead of freezing */
    reset_spies();
    s_now_ms = 7000;
    orb_moss_live_test_inject_audio_started("run-mid-2", "11", "speech");
    s_now_ms = 7100;
    orb_moss_live_test_inject_emotion("angry", 0.85f);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_ANGRY);
    /* Next round: explicit negation -> should release to NEUTRAL */
    reset_spies();
    s_now_ms = 9000;
    orb_moss_live_test_inject_audio_started("run-mid-3", "12", "speech");
    s_now_ms = 9100;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "我一点都不困，也不生气。", true);
    s_now_ms = 9350;
    orb_moss_live_test_tick(9350);
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_NEUTRAL);

    /* 5. Once TOOL emotion arrives mid-turn, further clause changes MUST NOT override TOOL */
    reset_spies();
    s_now_ms = 11000;
    orb_moss_live_test_inject_audio_started("run-mid-4", "13", "speech");
    s_now_ms = 11100;
    orb_moss_live_test_inject_emotion("love", 0.90f);
    CHECK(s_emo_push_count == 1 && s_last_pushed_emo == ORB_MOSS_EMO_LOVE);
    s_now_ms = 11200;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "下午有暴雨注意安全！", false);
    s_now_ms = 13000;
    orb_moss_live_test_tick(13000);
    CHECK(s_emo_push_count == 1 && s_last_pushed_emo == ORB_MOSS_EMO_LOVE);

    printf("[PASS] test_midturn_clause_switching_and_anti_stiff\n");
}

static void test_empathy_guardrail_and_negation_prefix_regressions(void)
{
    printf("=== Testing Blocker 1 (Empathy Guardrails) & Blocker 2 (Negation Prefix) Regressions ===\n");

    /* Blocker 1: Distressed / angry user + polite/helpful bot or plain reply -> NEVER HAPPY */
    static const struct {
        const char *user_text;
        const char *bot_text;
    } empathy_cases[] = {
        { "我好难过，今天面试搞砸了", "好的，没问题，我可以帮你复盘一下，放心吧。" },
        { "呜呜我失恋了",             "你好呀，没问题，放心，一切都会顺利的。" },
        { "我好伤心",                 "没问题，交给我帮你搞定。" },
        { "我有点难过",               "事情已经登记在清单里面了。" },
        { "气死我了，快递又弄丢了！", "好的，我帮你看看单号。" },
        { "烦死了，这破网络又断了",   "收到，没问题，马上帮你排查。" },
        { "我真的很生气！",           "事情已经登记在清单里面了。" },
        { "我今天特别难过",           "好的，没问题，我可以帮你看看。" },
        { "我特别生气！",             "好的，我帮你看看单号。" },
        { "我今天好郁闷",             "好的，没问题，我可以帮你聊聊。" },
        { "我真的想哭",               "好的，没问题，我陪着你。" },
        { "我今天身体不舒服",         "好的，没问题，记得多喝热水。" },
        { "I am really annoyed.",     "Sure, great, let us check." },
    };

    for (size_t i = 0; i < sizeof(empathy_cases) / sizeof(empathy_cases[0]); i++) {
        orb_moss_emo_eval_t ev_full, ev_clause;
        orb_moss_emotion_eval(empathy_cases[i].bot_text, empathy_cases[i].user_text, &ev_full);
        orb_moss_emotion_eval_clause(empathy_cases[i].bot_text, empathy_cases[i].user_text,
                                     ORB_MOSS_EMO_THINKING, (uint32_t)(i * 2U), &ev_clause);
        if (ev_full.emotion == ORB_MOSS_EMO_HAPPY || ev_clause.emotion == ORB_MOSS_EMO_HAPPY) {
            fprintf(stderr, "FAIL empathy #%zu: user=\"%s\" bot=\"%s\" full=%s(%.2f,%s) clause=%s(%.2f,%s)\n",
                    i, empathy_cases[i].user_text, empathy_cases[i].bot_text,
                    orb_moss_emotion_to_str(ev_full.emotion), (double)ev_full.intensity, ev_full.reason,
                    orb_moss_emotion_to_str(ev_clause.emotion), (double)ev_clause.intensity, ev_clause.reason);
            exit(1);
        }
    }

    /* Blocker 2: Explicit Chinese/English negation prefixes on everyday positive words -> NEVER HAPPY */
    static const char *const neg_cases[] = {
        "还没搞定，也没顺利完成。",
        "不太好，其实不是挺好，也不太合适。",
        "不推荐这家店",
        "这里不欢迎宠物入内。",
        "不是没问题，问题还挺多。",
        "This is not great and I would never recommend it.",
        "今天天气不怎么舒服。",
        "这家店不是很推荐。",
        "进展没那么顺利。",
        "Today isn't sunny and isn't great.",
    };

    for (size_t i = 0; i < sizeof(neg_cases) / sizeof(neg_cases[0]); i++) {
        orb_moss_emo_eval_t ev_full, ev_clause;
        orb_moss_emotion_eval(neg_cases[i], "", &ev_full);
        orb_moss_emotion_eval_clause(neg_cases[i], "", ORB_MOSS_EMO_THINKING, (uint32_t)i, &ev_clause);
        if (ev_full.emotion == ORB_MOSS_EMO_HAPPY || ev_clause.emotion == ORB_MOSS_EMO_HAPPY) {
            fprintf(stderr, "FAIL negation #%zu: bot=\"%s\" full=%s(%.2f,%s) clause=%s(%.2f,%s)\n",
                    i, neg_cases[i],
                    orb_moss_emotion_to_str(ev_full.emotion), (double)ev_full.intensity, ev_full.reason,
                    orb_moss_emotion_to_str(ev_clause.emotion), (double)ev_clause.intensity, ev_clause.reason);
            exit(1);
        }
    }

    /* Blocker R2-1: Non-negation 2-char compounds ("特别/分别/要不") MUST NOT suppress positive cues */
    static const struct {
        const char        *bot_text;
        orb_moss_emotion_t expected;
    } non_neg_compound_cases[] = {
        { "我今天特别开心！",           ORB_MOSS_EMO_HAPPY },
        { "我特别喜欢你！",             ORB_MOSS_EMO_LOVE  },
        { "今天天气特别舒服。",         ORB_MOSS_EMO_HAPPY },
        { "这两家餐厅我分别推荐给你。", ORB_MOSS_EMO_HAPPY },
    };

    for (size_t i = 0; i < sizeof(non_neg_compound_cases) / sizeof(non_neg_compound_cases[0]); i++) {
        orb_moss_emo_eval_t ev_full, ev_clause;
        orb_moss_emotion_eval(non_neg_compound_cases[i].bot_text, "", &ev_full);
        orb_moss_emotion_eval_clause(non_neg_compound_cases[i].bot_text, "",
                                     ORB_MOSS_EMO_NEUTRAL, (uint32_t)i, &ev_clause);
        if (ev_full.emotion != non_neg_compound_cases[i].expected ||
            ev_clause.emotion != non_neg_compound_cases[i].expected) {
            fprintf(stderr, "FAIL non-neg compound #%zu: bot=\"%s\" exp=%s full=%s(%.2f,%s) clause=%s(%.2f,%s)\n",
                    i, non_neg_compound_cases[i].bot_text,
                    orb_moss_emotion_to_str(non_neg_compound_cases[i].expected),
                    orb_moss_emotion_to_str(ev_full.emotion), (double)ev_full.intensity, ev_full.reason,
                    orb_moss_emotion_to_str(ev_clause.emotion), (double)ev_clause.intensity, ev_clause.reason);
            exit(1);
        }
    }

    printf("[PASS] test_empathy_guardrail_and_negation_prefix_regressions (%zu empathy + %zu negation + %zu non-neg compounds)\n",
           sizeof(empathy_cases) / sizeof(empathy_cases[0]),
           sizeof(neg_cases) / sizeof(neg_cases[0]),
           sizeof(non_neg_compound_cases) / sizeof(non_neg_compound_cases[0]));
}

static void test_thinking_tool_race_and_cross_round_settlement(void)
{
    printf("=== Testing Blocker 3 (THINKING vs TOOL Race, Cross-Round Settlement & Long Tail) ===\n");
    s_defer_async = false;
    clear_deferred_async();
    s_now_ms = 1000;
    orb_moss_live_test_reset();
    reset_spies();

    /* Case 1: Normal READY user utterance triggers THINKING state + THINKING(0.58) emotion */
    orb_moss_live_test_inject_state(SVC_LIVE_STATE_READY);
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_USER, "帮我看看明天的日程", true);
    CHECK(s_last_pushed_state == ORB_MOSS_STATE_THINKING);
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_THINKING);
    CHECK(fabsf(s_last_pushed_int - 0.58f) < 1e-3f);

    /* Case 2: Pre-audio set_emotion(TOOL, LOVE 0.90) arrives BEFORE late input.transcript.done:
     * late input.transcript.done MUST NOT overwrite LOVE(0.90) with THINKING(0.58) or THINKING state. */
    s_now_ms = 2000;
    orb_moss_live_test_reset();
    reset_spies();
    orb_moss_live_test_inject_state(SVC_LIVE_STATE_READY);
    orb_moss_live_test_inject_emotion("love", 0.90f);
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_LOVE);
    CHECK(fabsf(s_last_pushed_int - 0.90f) < 1e-3f);

    s_now_ms = 2050;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_USER, "谢谢你一直陪我", true);
    CHECK(s_last_pushed_state != ORB_MOSS_STATE_THINKING);
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_LOVE);
    CHECK(fabsf(s_last_pushed_int - 0.90f) < 1e-3f);

    /* Case 2a: Late concurrent input.completed(outcome="response") after pre-audio TOOL MUST NOT
     * overwrite LOVE(0.90) with THINKING(0.58) or THINKING state either. */
    s_now_ms = 2200;
    orb_moss_live_test_reset();
    reset_spies();
    orb_moss_live_test_inject_state(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-conc-1", "1", "speech");
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_state(SVC_LIVE_STATE_READY);
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_emotion("love", 0.90f);
    CHECK(s_emo_push_count == 1 && s_last_pushed_emo == ORB_MOSS_EMO_LOVE);
    s_last_pushed_state = ORB_MOSS_STATE_LISTENING;
    orb_moss_live_test_inject_input_completed("2", "response", "run-conc-2");
    CHECK(s_last_pushed_state != ORB_MOSS_STATE_THINKING);
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_LOVE);
    CHECK(fabsf(s_last_pushed_int - 0.90f) < 1e-3f);

    /* Case 2b: Worst-case LVGL async queue inversion: THINKING(0.58) enqueued before TOOL(0.90),
     * TOOL executes FIRST on LVGL thread, stale THINKING executes SECOND -> MUST BE DROPPED! */
    s_now_ms = 3000;
    orb_moss_live_test_reset();
    reset_spies();
    orb_moss_live_test_inject_state(SVC_LIVE_STATE_READY);
    s_defer_async = true;
    clear_deferred_async();

    /* Enqueues MOSS_UI_STATE(THINKING) + MOSS_UI_EMOTION(THINKING, src=THINKING) */
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_USER, "今天好开心", true);
    int think_end_idx = s_async_q_count;
    CHECK(think_end_idx >= 2);

    /* Enqueues MOSS_UI_EMOTION(LOVE 0.90, src=TOOL) for the same upcoming round */
    orb_moss_live_test_inject_emotion("love", 0.90f);
    int tool_idx = s_async_q_count - 1;
    CHECK(tool_idx >= think_end_idx);

    /* Dispatch TOOL first, then stale THINKING state + emotion second */
    run_deferred_async(tool_idx);
    CHECK(s_emo_push_count == 1 && s_last_pushed_emo == ORB_MOSS_EMO_LOVE);
    for (int i = 0; i < think_end_idx; i++) {
        run_deferred_async(i);
    }
    CHECK(s_emo_push_count == 1); /* Stale THINKING(0.58) was strictly dropped! */
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_LOVE);
    CHECK(fabsf(s_last_pushed_int - 0.90f) < 1e-3f);
    s_defer_async = false;
    clear_deferred_async();

    /* Case 3: Cross-round settlement (Round 1 finishes SPEAKING -> READY; Round 2 pre-audio
     * set_emotion(TOOL, SURPRISED 0.88) arrives BEFORE audio.started("run-2") -> MUST stay locked
     * as TOOL after audio.started("run-2") and NEVER be overwritten by 220ms FALLBACK!) */
    s_now_ms = 5000;
    orb_moss_live_test_reset();
    reset_spies();

    /* Round 1 normal speaking + finish -> READY settles Round 1 */
    orb_moss_live_test_inject_state(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-r1", "1", "speech");
    s_now_ms = 5100;
    orb_moss_live_test_inject_output_transcript("run-r1", "1", "好的，没问题！", true);
    s_now_ms = 5400;
    orb_moss_live_test_tick(5400);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_HAPPY);
    s_now_ms = 6000;
    orb_moss_live_test_inject_state(SVC_LIVE_STATE_READY);

    /* Round 2: user speaks (THINKING 0.58 works after settled Round 1!), then pre-audio TOOL arrives */
    reset_spies();
    s_now_ms = 7000;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_USER, "哇我中奖了！", true);
    CHECK(s_last_pushed_state == ORB_MOSS_STATE_THINKING);
    CHECK(s_emo_push_count == 1 && s_last_pushed_emo == ORB_MOSS_EMO_THINKING);

    s_now_ms = 7100;
    orb_moss_live_test_inject_emotion("surprised", 0.88f); /* Pre-audio TOOL for Round 2 */
    CHECK(s_emo_push_count == 2 && s_last_pushed_emo == ORB_MOSS_EMO_SURPRISED);

    s_now_ms = 7200;
    orb_moss_live_test_inject_state(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-r2", "2", "speech");
    s_now_ms = 7300;
    orb_moss_live_test_inject_output_transcript("run-r2", "2", "今天天气晴朗舒服，好开心呀哈哈！", true);
    s_now_ms = 8000;
    orb_moss_live_test_tick(8000); /* 700ms > 220ms: FALLBACK MUST NOT override Round 2 TOOL! */
    CHECK(s_emo_push_count == 2);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_SURPRISED);
    CHECK(fabsf(s_last_pushed_int - 0.88f) < 1e-3f);

    /* Case 3b: Same cross-round protection when Round 1 settles via response.ended (e.g. text-only) */
    s_now_ms = 9000;
    orb_moss_live_test_inject_response_ended("run-r2", "2", "completed");
    reset_spies();
    s_now_ms = 9100;
    orb_moss_live_test_inject_emotion("sad", 0.82f); /* Pre-audio TOOL for Round 3 */
    CHECK(s_emo_push_count == 1 && s_last_pushed_emo == ORB_MOSS_EMO_SAD);
    s_now_ms = 9200;
    orb_moss_live_test_inject_audio_started("run-r3", "3", "speech");
    s_now_ms = 9300;
    orb_moss_live_test_inject_output_transcript("run-r3", "3", "哈哈没问题！", true);
    s_now_ms = 9900;
    orb_moss_live_test_tick(9900);
    CHECK(s_emo_push_count == 1 && s_last_pushed_emo == ORB_MOSS_EMO_SAD);

    /* Case 4: >512-byte long reply preserves latest tail clause without truncation */
    s_now_ms = 11000;
    orb_moss_live_test_reset();
    reset_spies();
    orb_moss_live_test_inject_audio_started("run-long", "4", "speech");
    s_now_ms = 11100;
    orb_moss_live_test_inject_output_transcript("run-long", "4", "今天上午天气晴朗舒服。", false);
    s_now_ms = 11350;
    orb_moss_live_test_tick(11350);
    CHECK(s_emo_push_count == 1 && s_last_pushed_emo == ORB_MOSS_EMO_HAPPY);

    char long_reply[700];
    snprintf(long_reply, sizeof(long_reply),
             "今天上午天气晴朗舒服。"
             "这里是一段很长的平稳说明用来填充缓冲区长度确保总字节数超过五百一十二字节。"
             "这里是一段很长的平稳说明用来填充缓冲区长度确保总字节数超过五百一十二字节。"
             "这里是一段很长的平稳说明用来填充缓冲区长度确保总字节数超过五百一十二字节。"
             "这里是一段很长的平稳说明用来填充缓冲区长度确保总字节数超过五百一十二字节。"
             "这里是一段很长的平稳说明用来填充缓冲区长度确保总字节数超过五百一十二字节。"
             "记得带伞添衣穿暖，照顾好自己呀。");
    CHECK(strlen(long_reply) > 512U);
    s_now_ms = 13000;
    orb_moss_live_test_inject_output_transcript("run-long", "4", long_reply, true);
    orb_moss_live_test_tick(13000);
    CHECK(s_emo_push_count == 2);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_LOVE);

    printf("[PASS] test_thinking_tool_race_and_cross_round_settlement\n");
}

static void test_lvgl_emotion_consumer_priority_race(void)
{
    printf("=== Testing LVGL Consumer Emotion Priority Arbitration (TOOL > FALLBACK, Newer > Older) ===\n");
    s_defer_async = false;
    clear_deferred_async();
    s_now_ms = 1000;
    orb_moss_live_test_reset();
    reset_spies();

    /* Start Round 1 and collect bot text immediately */
    orb_moss_live_test_inject_audio_started("run-race-1", "1", "speech");
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_USER, "我好难过", true);
    s_now_ms = 1200;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "别难过啦，抱抱你，会好起来的！", false);

    /* Enable deferred async delivery to simulate worker/RX enqueue race into LVGL queue */
    s_defer_async = true;
    clear_deferred_async();

    /* 1. Worker fires 220ms FALLBACK (enqueued at index 0) */
    s_now_ms = 1420;
    orb_moss_live_test_tick(1420);
    CHECK(s_async_q_count == 1);

    /* 2. RX thread receives late set_emotion TOOL for same round (enqueued at index 1) */
    s_now_ms = 1425;
    orb_moss_live_test_inject_emotion("surprised", 0.90f);
    CHECK(s_async_q_count == 2);

    /* 3. Simulate worst-case race: TOOL executes FIRST on LVGL thread, stale FALLBACK executes SECOND! */
    run_deferred_async(1); /* TOOL: surprised */
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_SURPRISED);
    CHECK(fabsf(s_last_pushed_int - 0.90f) < 1e-3f);

    run_deferred_async(0); /* Stale FALLBACK: love/sad -> MUST BE DROPPED */
    CHECK(s_emo_push_count == 1);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_SURPRISED);

    /* 4. Cross-round staleness: Round 1 late TOOL arrives AFTER Round 2 FALLBACK already applied */
    clear_deferred_async();
    s_now_ms = 2000;
    orb_moss_live_test_inject_emotion("angry", 0.80f); /* Round 1 TOOL at idx 0 */
    CHECK(s_async_q_count == 1);

    s_now_ms = 3000;
    orb_moss_live_test_inject_audio_started("run-race-2", "2", "speech");
    s_now_ms = 3100;
    orb_moss_live_test_inject_transcript(SVC_LIVE_ROLE_BOT, "太开心啦哈哈！", false);
    int r2_fb_idx = s_async_q_count;
    s_now_ms = 3700;
    orb_moss_live_test_tick(3700); /* Round 2 FALLBACK (happy) at r2_fb_idx */
    CHECK(s_async_q_count == r2_fb_idx + 1);

    /* Dispatch Round 2 FALLBACK first, then stale Round 1 TOOL second */
    run_deferred_async(r2_fb_idx);
    CHECK(s_emo_push_count == 2);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_HAPPY);

    run_deferred_async(0); /* Round 1 TOOL (angry) MUST BE DROPPED because round 2 is newer */
    CHECK(s_emo_push_count == 2);
    CHECK(s_last_pushed_emo == ORB_MOSS_EMO_HAPPY);

    /* Flush any remaining deferred non-emotion items so their mallocs are freed */
    for (int i = 0; i < s_async_q_count; i++) {
        if (s_async_q[i].cb) run_deferred_async(i);
    }
    s_defer_async = false;
    clear_deferred_async();
    printf("[PASS] test_lvgl_emotion_consumer_priority_race\n");
}

static void test_subtitle_emoji_filter_and_raw_emotion_preservation(void)
{
    printf("=== Testing Subtitle Display-Layer Emoji Filter ===\n");
    static const struct {
        const char *input;
        const char *expected;
    } cases[] = {
        { "恭喜你呀！太棒了吧！🎉",          "恭喜你呀！太棒了吧！" },
        { "你好 😊 世界",                      "你好 世界" },
        { "😊🎉 你好",                         "你好" },
        { "完成 ✅ 失败 ❌ 五星 ⭐⭐⭐ ➡️",      "完成 ✓ 失败 × 五星 ★★★ →" },
        { "箭头 ⬅️⬆️⬇️ 提示 ❗注意❓ ‼️ ⁉️ ⚠️", "箭头 ←↑↓ 提示 ！注意？ ！！ ！？ ！" },
        { "第 1️⃣ 步、第 2️⃣ 步、#️⃣ 标签",       "第 1 步、第 2 步、# 标签" },
        { "全家 👨‍👩‍👧‍👦 快乐 👩‍💻 爱 ❤️‍🔥",         "全家 快乐 爱" },
        { "太赞了 👍🏽 鼓掌 👏🏻",               "太赞了 鼓掌" },
        { "中国 🇨🇳 欢迎你",                    "中国 欢迎你" },
        { "符号保留：★☆✓×→←↑↓●○◆◇■□▲△…—℃",  "符号保留：★☆✓×→←↑↓●○◆◇■□▲△…—℃" },
        { "😊🎉❤️‍🔥👨‍👩‍👧‍👦",                      "" },
        { "",                                  "" },
    };

    char out[256];
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t len = orb_moss_sanitize_subtitle(cases[i].input, out, sizeof(out));
        if (strcmp(out, cases[i].expected) != 0 || len != strlen(out)) {
            fprintf(stderr, "FAIL subtitle case #%zu: in=\"%s\" got=\"%s\" exp=\"%s\"\n",
                    i, cases[i].input, out, cases[i].expected);
            exit(1);
        }
    }

    /* Raw text MUST still feed emotion rules (display filter does NOT strip emotion cues) */
    orb_moss_emo_eval_t ev;
    orb_moss_emotion_eval("😢", NULL, &ev);
    CHECK(ev.matched && ev.emotion == ORB_MOSS_EMO_SAD);
    orb_moss_sanitize_subtitle("😢", out, sizeof(out));
    CHECK(strcmp(out, "") == 0);

    printf("[PASS] test_subtitle_emoji_filter_and_raw_emotion_preservation (%zu cases)\n",
           sizeof(cases) / sizeof(cases[0]));
}

int main(void)
{
    test_rule_table_metadata();
    run_accuracy_suite();
    test_live_state_machine_injected_events();
    test_midturn_clause_switching_and_anti_stiff();
    test_empathy_guardrail_and_negation_prefix_regressions();
    test_thinking_tool_race_and_cross_round_settlement();
    test_lvgl_emotion_consumer_priority_race();
    test_subtitle_emoji_filter_and_raw_emotion_preservation();
    printf("ALL MOSS EMOTION TESTS PASSED\n");
    return 0;
}
