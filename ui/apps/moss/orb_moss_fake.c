#include "orb_moss_fake.h"
#include "orb_platform.h"
#include "lvgl.h"
#include <math.h>
#include <stddef.h>
#include <stdio.h>

#define FAKE_BOT_CHARS_PER_SEC_X10 45U /* 4.5 chars/sec simulated playback speed */

typedef struct {
    uint32_t           duration_ms;
    orb_moss_state_t   state;
    orb_moss_emotion_t emotion;
    float              intensity;
    const char        *user_partial;
    uint32_t           user_partial_ms;
    const char        *user_mid;
    uint32_t           user_mid_ms;
    const char        *user_final;
    uint32_t           user_final_ms;
    const char        *bot_partial;
    uint32_t           bot_partial_ms;
    const char        *bot_final;
    uint32_t           bot_final_ms;
    bool               has_mic_audio;
    bool               has_spk_audio;
} fake_step_t;

/*
 * Deterministic multi-turn dialogue script covering:
 *   - All 8 emotions: neutral, thinking, happy, surprised, sad, angry, love, sleepy
 *   - All active states: connecting, listening, thinking, speaking
 *   - One barge-in interruption (Step 5 -> Step 6, triggered on tap or at end of Step 5)
 *   - Final quiet listening step so the 60s inactivity auto-disconnect can trigger naturally
 */
static const fake_step_t s_script[] = {
    /* 0: Connecting handshake */
    {
        .duration_ms = 600,
        .state       = ORB_MOSS_STATE_CONNECTING,
        .emotion     = ORB_MOSS_EMO_NEUTRAL,
        .intensity   = 0.50f,
    },
    /* 1: Turn 1 Listening (neutral) */
    {
        .duration_ms     = 1600,
        .state           = ORB_MOSS_STATE_LISTENING,
        .emotion         = ORB_MOSS_EMO_NEUTRAL,
        .intensity       = 0.60f,
        .user_partial    = "小圆，今天",
        .user_partial_ms = 200,
        .user_final      = "小圆，今天心情怎么样？",
        .user_final_ms   = 800,
        .has_mic_audio   = true,
    },
    /* 2: Turn 1 Thinking */
    {
        .duration_ms = 1400,
        .state       = ORB_MOSS_STATE_THINKING,
        .emotion     = ORB_MOSS_EMO_THINKING,
        .intensity   = 0.90f,
    },
    /* 3: Turn 1 Speaking (happy) */
    {
        .duration_ms    = 2400,
        .state          = ORB_MOSS_STATE_SPEAKING,
        .emotion        = ORB_MOSS_EMO_HAPPY,
        .intensity      = 0.95f,
        .bot_partial    = "超开心呀！",
        .bot_partial_ms = 0,
        .bot_final      = "超开心呀！见到你就亮起来了",
        .bot_final_ms   = 600,
        .has_spk_audio  = true,
    },
    /* 4: Turn 2 Listening — long incremental ASR input (short -> overflowing -> deep scroll) */
    {
        .duration_ms     = 2400,
        .state           = ORB_MOSS_STATE_LISTENING,
        .emotion         = ORB_MOSS_EMO_HAPPY,
        .intensity       = 0.55f,
        .user_partial    = "小圆，今天心情超好，",
        .user_partial_ms = 200,
        .user_mid        = "小圆，今天心情超好，能不能讲一个关于宇宙星辰",
        .user_mid_ms     = 800,
        .user_final      = "小圆，今天心情超好，能不能讲一个关于宇宙星辰和温柔晚风的暖心小故事呀？",
        .user_final_ms   = 1400,
        .has_mic_audio   = true,
    },
    /* 5: Turn 2 Speaking (surprised — 91-char long reply at 4.5 chars/s for progressive scroll & interrupt) */
    {
        .duration_ms    = 22000,
        .state          = ORB_MOSS_STATE_SPEAKING,
        .emotion        = ORB_MOSS_EMO_SURPRISED,
        .intensity      = 0.95f,
        .bot_final      = "好呀！那我就讲一个暖心的小故事吧。在无边宇宙的星光深处，有一只发光的小圆伴侣，日夜在桌面静静陪着你，大风还是雨夜，只要轻点屏幕，小圆就会亮起来，用最温柔的灯光和笑声陪你度过好梦夜晚！",
        .bot_final_ms   = 0,
        .has_spk_audio  = true,
    },
    /* 6: Turn 3 Barge-in Interruption Listening */
    {
        .duration_ms     = 1600,
        .state           = ORB_MOSS_STATE_LISTENING,
        .emotion         = ORB_MOSS_EMO_NEUTRAL,
        .intensity       = 0.55f,
        .user_partial    = "其实开玩笑的",
        .user_partial_ms = 200,
        .user_final      = "其实开玩笑的，手机摔碎屏了",
        .user_final_ms   = 750,
        .has_mic_audio   = true,
    },
    /* 7: Turn 3 Speaking (sad) */
    {
        .duration_ms    = 2000,
        .state          = ORB_MOSS_STATE_SPEAKING,
        .emotion        = ORB_MOSS_EMO_SAD,
        .intensity      = 0.92f,
        .bot_final      = "呜呜好心疼，没划伤手吧？",
        .bot_final_ms   = 0,
        .has_spk_audio  = true,
    },
    /* 8: Turn 4 Listening */
    {
        .duration_ms     = 1400,
        .state           = ORB_MOSS_STATE_LISTENING,
        .emotion         = ORB_MOSS_EMO_SAD,
        .intensity       = 0.45f,
        .user_final      = "没事，就是那个路人撞了我还跑了",
        .user_final_ms   = 450,
        .has_mic_audio   = true,
    },
    /* 9: Turn 4 Speaking (angry) */
    {
        .duration_ms    = 2000,
        .state          = ORB_MOSS_STATE_SPEAKING,
        .emotion        = ORB_MOSS_EMO_ANGRY,
        .intensity      = 0.95f,
        .bot_final      = "太过分了！撞人怎能不道歉！",
        .bot_final_ms   = 0,
        .has_spk_audio  = true,
    },
    /* 10: Turn 5 Listening */
    {
        .duration_ms     = 1400,
        .state           = ORB_MOSS_STATE_LISTENING,
        .emotion         = ORB_MOSS_EMO_NEUTRAL,
        .intensity       = 0.55f,
        .user_final      = "算啦，有你陪着我就好多了",
        .user_final_ms   = 450,
        .has_mic_audio   = true,
    },
    /* 11: Turn 5 Speaking (love) */
    {
        .duration_ms    = 2200,
        .state          = ORB_MOSS_STATE_SPEAKING,
        .emotion        = ORB_MOSS_EMO_LOVE,
        .intensity      = 0.95f,
        .bot_final      = "嘿嘿，我也最喜欢陪你啦！",
        .bot_final_ms   = 0,
        .has_spk_audio  = true,
    },
    /* 12: Turn 6 Listening */
    {
        .duration_ms     = 1400,
        .state           = ORB_MOSS_STATE_LISTENING,
        .emotion         = ORB_MOSS_EMO_LOVE,
        .intensity       = 0.45f,
        .user_final      = "好晚了，明天还要早起呢",
        .user_final_ms   = 450,
        .has_mic_audio   = true,
    },
    /* 13: Turn 6 Speaking (sleepy) */
    {
        .duration_ms    = 2400,
        .state          = ORB_MOSS_STATE_SPEAKING,
        .emotion        = ORB_MOSS_EMO_SLEEPY,
        .intensity      = 0.92f,
        .bot_final      = "哈欠…我也困了，晚安好梦",
        .bot_final_ms   = 0,
        .has_spk_audio  = true,
    },
    /* 14: Post-script quiet listening (duration 0 = stay until 60s idle disconnect) */
    {
        .duration_ms   = 0,
        .state         = ORB_MOSS_STATE_LISTENING,
        .emotion       = ORB_MOSS_EMO_NEUTRAL,
        .intensity     = 0.50f,
        .has_mic_audio = false,
        .has_spk_audio = false,
    },
};

#define FAKE_STEP_COUNT ((int)(sizeof(s_script) / sizeof(s_script[0])))
#define FAKE_INTERRUPT_STEP_IDX 6

typedef struct {
    lv_timer_t *timer;
    bool        running;
    bool        mic_muted;
    int         step_idx;
    uint32_t    step_elapsed_ms;
    uint32_t    last_tick_ms;
    bool        sent_user_partial;
    bool        sent_user_mid;
    bool        sent_user_final;
    bool        sent_bot_partial;
    bool        sent_bot_final;
    uint32_t    bot_run_seq;
    char        bot_run_id[24];
    uint32_t    bot_speak_ms;
    size_t      bot_spoken_chars;
    size_t      bot_total_chars;
} fake_ctx_t;

static fake_ctx_t s_fake;

static size_t fake_utf8_char_count(const char *s)
{
    if (!s) return 0;
    size_t count = 0;
    for (size_t i = 0; s[i] != '\0'; i++) {
        if ((((unsigned char)s[i]) & 0xC0U) != 0x80U) {
            count++;
        }
    }
    return count;
}

static void fake_push_bot_text_snapshot(const char *text, bool is_final)
{
    s_fake.bot_total_chars = fake_utf8_char_count(text);
    orb_moss_push_bot_run_text(s_fake.bot_run_seq, text, is_final);
    if (s_fake.bot_spoken_chars > s_fake.bot_total_chars) {
        s_fake.bot_spoken_chars = s_fake.bot_total_chars;
    }
}

static void enter_step(int idx)
{
    if (idx < 0 || idx >= FAKE_STEP_COUNT) {
        idx = FAKE_STEP_COUNT - 1;
    }
    s_fake.step_idx = idx;
    s_fake.step_elapsed_ms = 0;
    s_fake.sent_user_partial = false;
    s_fake.sent_user_mid = false;
    s_fake.sent_user_final = false;
    s_fake.sent_bot_partial = false;
    s_fake.sent_bot_final = false;

    const fake_step_t *st = &s_script[idx];
    if (st->state == ORB_MOSS_STATE_SPEAKING) {
        s_fake.bot_run_seq++;
        if (s_fake.bot_run_seq == 0) s_fake.bot_run_seq = 1;
        snprintf(s_fake.bot_run_id, sizeof(s_fake.bot_run_id),
                 "fake-run-%u", (unsigned)s_fake.bot_run_seq);
        s_fake.bot_speak_ms     = 0;
        s_fake.bot_spoken_chars = 0;
        s_fake.bot_total_chars  = 0;
        orb_moss_push_bot_start(s_fake.bot_run_seq, s_fake.bot_run_id, true);
    }

    orb_moss_push_state(st->state);
    orb_moss_push_emotion(st->emotion, st->intensity);

    if (st->user_partial && st->user_partial_ms == 0) {
        orb_moss_push_user_text(st->user_partial, false);
        s_fake.sent_user_partial = true;
    }
    if (st->user_mid && st->user_mid_ms == 0) {
        orb_moss_push_user_text(st->user_mid, false);
        s_fake.sent_user_mid = true;
    }
    if (st->user_final && st->user_final_ms == 0) {
        orb_moss_push_user_text(st->user_final, true);
        s_fake.sent_user_final = true;
    }
    if (st->bot_partial && st->bot_partial_ms == 0) {
        fake_push_bot_text_snapshot(st->bot_partial, false);
        s_fake.sent_bot_partial = true;
    }
    if (st->bot_final && st->bot_final_ms == 0) {
        fake_push_bot_text_snapshot(st->bot_final, true);
        s_fake.sent_bot_final = true;
    }

    if (!st->has_mic_audio && !st->has_spk_audio) {
        orb_moss_push_level(0.0f, 0.0f);
    }
}

static float synth_speech_envelope(uint32_t t_ms, float phase_offset)
{
    float s = (float)t_ms * 0.001f;
    /* Speech-like syllable cadence with natural micro-pauses */
    float env = 0.50f
              + 0.28f * sinf(s * 11.5f + phase_offset)
              + 0.16f * sinf(s * 23.0f + phase_offset * 1.7f)
              + 0.08f * cosf(s * 5.2f);
    if (env < 0.08f) env = 0.08f;
    if (env > 0.98f) env = 0.98f;
    return env;
}

static void fake_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_fake.running) {
        return;
    }

    uint32_t now_ms = orb_platform_uptime_ms();
    uint32_t dt_ms = (s_fake.last_tick_ms == 0) ? 16 : (now_ms - s_fake.last_tick_ms);
    if (dt_ms > 200) dt_ms = 200;
    s_fake.last_tick_ms = now_ms;

    /* Pause dialogue progression while mic is muted (e.g., face-down sleep) */
    if (s_fake.mic_muted) {
        orb_moss_push_level(0.0f, 0.0f);
        return;
    }

    s_fake.step_elapsed_ms += dt_ms;
    const fake_step_t *st = &s_script[s_fake.step_idx];

    if (st->user_partial && !s_fake.sent_user_partial &&
        s_fake.step_elapsed_ms >= st->user_partial_ms) {
        orb_moss_push_user_text(st->user_partial, false);
        s_fake.sent_user_partial = true;
    }
    if (st->user_mid && !s_fake.sent_user_mid &&
        s_fake.step_elapsed_ms >= st->user_mid_ms) {
        orb_moss_push_user_text(st->user_mid, false);
        s_fake.sent_user_mid = true;
    }
    if (st->user_final && !s_fake.sent_user_final &&
        s_fake.step_elapsed_ms >= st->user_final_ms) {
        orb_moss_push_user_text(st->user_final, true);
        s_fake.sent_user_final = true;
    }
    if (st->bot_partial && !s_fake.sent_bot_partial &&
        s_fake.step_elapsed_ms >= st->bot_partial_ms) {
        fake_push_bot_text_snapshot(st->bot_partial, false);
        s_fake.sent_bot_partial = true;
    }
    if (st->bot_final && !s_fake.sent_bot_final &&
        s_fake.step_elapsed_ms >= st->bot_final_ms) {
        fake_push_bot_text_snapshot(st->bot_final, true);
        s_fake.sent_bot_final = true;
    }

    /* Advance simulated bot speech progress at ~4.5 chars/sec while speaking */
    if (st->state == ORB_MOSS_STATE_SPEAKING && s_fake.bot_total_chars > 0) {
        s_fake.bot_speak_ms += dt_ms;
        size_t target = (size_t)(((uint64_t)s_fake.bot_speak_ms * FAKE_BOT_CHARS_PER_SEC_X10) / 10000ULL);
        if (s_fake.bot_speak_ms >= 80U) {
            target += 1U;
        }
        if (target > s_fake.bot_total_chars) {
            target = s_fake.bot_total_chars;
        }
        if (target > s_fake.bot_spoken_chars) {
            s_fake.bot_spoken_chars = target;
            orb_moss_push_bot_progress(s_fake.bot_run_seq, s_fake.bot_spoken_chars);
        }
    }

    float mic = st->has_mic_audio ? synth_speech_envelope(s_fake.step_elapsed_ms, 0.4f) : 0.0f;
    float spk = st->has_spk_audio ? synth_speech_envelope(s_fake.step_elapsed_ms, 1.9f) : 0.0f;
    orb_moss_push_level(mic, spk);

    if (st->duration_ms > 0 && s_fake.step_elapsed_ms >= st->duration_ms) {
        if (s_fake.step_idx + 1 < FAKE_STEP_COUNT) {
            enter_step(s_fake.step_idx + 1);
        }
    }
}

static void fake_start(void *ctx)
{
    (void)ctx;
    s_fake.running = true;
    s_fake.mic_muted = false;
    s_fake.last_tick_ms = orb_platform_uptime_ms();

    if (!s_fake.timer) {
        s_fake.timer = lv_timer_create(fake_timer_cb, 16, NULL);
    }
    enter_step(0);
}

static void fake_stop(void *ctx)
{
    (void)ctx;
    s_fake.running = false;
    s_fake.mic_muted = false;
    if (s_fake.timer) {
        lv_timer_delete(s_fake.timer);
        s_fake.timer = NULL;
    }
    orb_moss_push_level(0.0f, 0.0f);
    orb_moss_push_state(ORB_MOSS_STATE_IDLE);
}

static void fake_interrupt(void *ctx)
{
    (void)ctx;
    if (!s_fake.running) {
        return;
    }
    /* Freeze spoken bot subtitle strictly at current playback position on interrupt */
    if (s_script[s_fake.step_idx].state == ORB_MOSS_STATE_SPEAKING && s_fake.bot_run_seq != 0) {
        orb_moss_push_bot_freeze(s_fake.bot_run_seq, s_fake.bot_spoken_chars);
    }
    orb_moss_push_level(0.0f, 0.0f);

    /* If interrupted on or before the barge-in turn, jump straight to the barge-in step */
    if (s_fake.step_idx < FAKE_INTERRUPT_STEP_IDX) {
        enter_step(FAKE_INTERRUPT_STEP_IDX);
        return;
    }

    /* Otherwise advance cleanly to the next listening turn */
    for (int i = s_fake.step_idx + 1; i < FAKE_STEP_COUNT; i++) {
        if (s_script[i].state == ORB_MOSS_STATE_LISTENING) {
            enter_step(i);
            return;
        }
    }
    enter_step(FAKE_STEP_COUNT - 1);
}

static void fake_set_mic_muted(void *ctx, bool muted)
{
    (void)ctx;
    s_fake.mic_muted = muted;
    if (muted) {
        orb_moss_push_level(0.0f, 0.0f);
    }
}

void orb_moss_fake_reset(void)
{
    s_fake.running = false;
    s_fake.mic_muted = false;
    if (s_fake.timer) {
        lv_timer_delete(s_fake.timer);
        s_fake.timer = NULL;
    }
}

static const orb_moss_backend_t s_fake_backend = {
    .start         = fake_start,
    .stop          = fake_stop,
    .interrupt     = fake_interrupt,
    .set_mic_muted = fake_set_mic_muted,
    .ctx           = NULL,
};

const orb_moss_backend_t *orb_moss_fake_backend(void)
{
    return &s_fake_backend;
}
