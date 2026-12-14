#include "orb_moss_emotion_rules.h"

#include <ctype.h>
#include <math.h>
#include <string.h>

#define EMO_STRONG_THRESHOLD       0.72f
#define EMO_TRIGGER_THRESHOLD      0.42f
#define EMO_AMBIGUITY_MARGIN       0.10f
#define EMO_USER_BOTH_SCALE        0.55f
#define EMO_SHORT_REPLY_MAX_CHARS  3U
#define EMO_PLAIN_MIN_CHARS        6U

typedef struct {
    orb_moss_emotion_t user_emo;
    float              user_min_score;
    orb_moss_emotion_t bot_target;
    float              bot_bonus;
    bool               suppress_happy;
} emo_context_rule_t;

/*
 * Data-driven keyword / emoji / punctuation / negation rule table.
 * Stored in `.rodata` (0 bytes internal DIRAM on ESP32-S3).
 *
 * Weight conventions:
 *   +0.80 .. +0.95 : strong unambiguous emotion cue / emoji
 *   +0.60 .. +0.75 : clear emotion cue (clears threshold alone or with boost)
 *   +0.25 .. +0.50 : mild cue (needs co-occurring cues or context to trigger)
 *   -0.60 .. -1.00 : negation / calming phrase cancelling false-positive substrings
 */
static const orb_moss_emo_rule_t s_emo_rules[] = {
    /* ================= HAPPY ================= */
    { "哈哈",             ORB_MOSS_EMO_HAPPY,     +0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "嘿嘿",             ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "嘻嘻",             ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "超开心",           ORB_MOSS_EMO_HAPPY,     +0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "好开心",           ORB_MOSS_EMO_HAPPY,     +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "太开心",           ORB_MOSS_EMO_HAPPY,     +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "太棒",             ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "太好了",           ORB_MOSS_EMO_HAPPY,     +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "真棒",             ORB_MOSS_EMO_HAPPY,     +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "棒极了",           ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "恭喜",             ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "祝贺",             ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "好耶",             ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "笑死",             ORB_MOSS_EMO_HAPPY,     +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "开心",             ORB_MOSS_EMO_HAPPY,     +0.72f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "高兴",             ORB_MOSS_EMO_HAPPY,     +0.70f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "快乐",             ORB_MOSS_EMO_HAPPY,     +0.70f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "愉快",             ORB_MOSS_EMO_HAPPY,     +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "好笑",             ORB_MOSS_EMO_HAPPY,     +0.70f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "笑话",             ORB_MOSS_EMO_HAPPY,     +0.42f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "好呀",             ORB_MOSS_EMO_HAPPY,     +0.50f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    /* Everyday friendly / positive / sunny / helpful tone (0.48..0.68 intensity band) */
    { "你好",             ORB_MOSS_EMO_HAPPY,     +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "嗨",               ORB_MOSS_EMO_HAPPY,     +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "好的",             ORB_MOSS_EMO_HAPPY,     +0.44f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "没问题",           ORB_MOSS_EMO_HAPPY,     +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "当然",             ORB_MOSS_EMO_HAPPY,     +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "可以",             ORB_MOSS_EMO_HAPPY,     +0.44f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "晴",               ORB_MOSS_EMO_HAPPY,     +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "多云",             ORB_MOSS_EMO_HAPPY,     +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "舒服",             ORB_MOSS_EMO_HAPPY,     +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "顺利",             ORB_MOSS_EMO_HAPPY,     +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "推荐",             ORB_MOSS_EMO_HAPPY,     +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "放心",             ORB_MOSS_EMO_HAPPY,     +0.50f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "欢迎",             ORB_MOSS_EMO_HAPPY,     +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "搞定",             ORB_MOSS_EMO_HAPPY,     +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "帮您",             ORB_MOSS_EMO_HAPPY,     +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "帮你",             ORB_MOSS_EMO_HAPPY,     +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不错",             ORB_MOSS_EMO_HAPPY,     +0.50f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "挺好",             ORB_MOSS_EMO_HAPPY,     +0.50f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "合适",             ORB_MOSS_EMO_HAPPY,     +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "方便",             ORB_MOSS_EMO_HAPPY,     +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "收到",             ORB_MOSS_EMO_HAPPY,     +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "hello",            ORB_MOSS_EMO_HAPPY,     +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "welcome",          ORB_MOSS_EMO_HAPPY,     +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "sunny",            ORB_MOSS_EMO_HAPPY,     +0.50f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "great",            ORB_MOSS_EMO_HAPPY,     +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "nice",             ORB_MOSS_EMO_HAPPY,     +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "recommend",        ORB_MOSS_EMO_HAPPY,     +0.50f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "sure",             ORB_MOSS_EMO_HAPPY,     +0.45f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "haha",             ORB_MOSS_EMO_HAPPY,     +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "hahaha",           ORB_MOSS_EMO_HAPPY,     +0.92f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "hehe",             ORB_MOSS_EMO_HAPPY,     +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "yay",              ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "woohoo",           ORB_MOSS_EMO_HAPPY,     +0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "congrats",         ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "congratulations",  ORB_MOSS_EMO_HAPPY,     +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "awesome",          ORB_MOSS_EMO_HAPPY,     +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "wonderful",        ORB_MOSS_EMO_HAPPY,     +0.75f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "fantastic",        ORB_MOSS_EMO_HAPPY,     +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "hilarious",        ORB_MOSS_EMO_HAPPY,     +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "happy",            ORB_MOSS_EMO_HAPPY,     +0.72f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "glad",             ORB_MOSS_EMO_HAPPY,     +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "cheerful",         ORB_MOSS_EMO_HAPPY,     +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "excited",          ORB_MOSS_EMO_HAPPY,     +0.72f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "delighted",        ORB_MOSS_EMO_HAPPY,     +0.75f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "lol",              ORB_MOSS_EMO_HAPPY,     +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "lmao",             ORB_MOSS_EMO_HAPPY,     +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "😊",               ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😄",               ORB_MOSS_EMO_HAPPY,     +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😁",               ORB_MOSS_EMO_HAPPY,     +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😆",               ORB_MOSS_EMO_HAPPY,     +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🥳",               ORB_MOSS_EMO_HAPPY,     +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🎉",               ORB_MOSS_EMO_HAPPY,     +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "^_^",              ORB_MOSS_EMO_HAPPY,     +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "^o^",              ORB_MOSS_EMO_HAPPY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { ":D",               ORB_MOSS_EMO_HAPPY,     +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { ":)",               ORB_MOSS_EMO_HAPPY,     +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    /* Happy negations -> suppress HAPPY, shift to SAD where applicable */
    { "不开心",           ORB_MOSS_EMO_HAPPY,     -1.00f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不开心",           ORB_MOSS_EMO_SAD,       +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不高兴",           ORB_MOSS_EMO_HAPPY,     -1.00f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不高兴",           ORB_MOSS_EMO_SAD,       +0.75f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不太开心",         ORB_MOSS_EMO_HAPPY,     -0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不太开心",         ORB_MOSS_EMO_SAD,       +0.75f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "开心不起来",       ORB_MOSS_EMO_HAPPY,     -1.00f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "开心不起来",       ORB_MOSS_EMO_SAD,       +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "高兴不起来",       ORB_MOSS_EMO_HAPPY,     -1.00f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "高兴不起来",       ORB_MOSS_EMO_SAD,       +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不好笑",           ORB_MOSS_EMO_HAPPY,     -0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不舒服",           ORB_MOSS_EMO_HAPPY,     -0.75f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不舒服",           ORB_MOSS_EMO_SAD,       +0.62f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不太舒服",         ORB_MOSS_EMO_HAPPY,     -0.75f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不太舒服",         ORB_MOSS_EMO_SAD,       +0.58f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不可以",           ORB_MOSS_EMO_HAPPY,     -0.55f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不方便",           ORB_MOSS_EMO_HAPPY,     -0.55f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不合适",           ORB_MOSS_EMO_HAPPY,     -0.55f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "帮不了",           ORB_MOSS_EMO_HAPPY,     -0.60f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "not happy",        ORB_MOSS_EMO_HAPPY,     -1.00f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "not happy",        ORB_MOSS_EMO_SAD,       +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "not glad",         ORB_MOSS_EMO_HAPPY,     -0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "not funny",        ORB_MOSS_EMO_HAPPY,     -0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },

    /* ================= SAD ================= */
    { "呜呜",             ORB_MOSS_EMO_SAD,       +0.92f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "好难过",           ORB_MOSS_EMO_SAD,       +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "好伤心",           ORB_MOSS_EMO_SAD,       +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "好心疼",           ORB_MOSS_EMO_SAD,       +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "难过",             ORB_MOSS_EMO_SAD,       +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "伤心",             ORB_MOSS_EMO_SAD,       +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "难受",             ORB_MOSS_EMO_SAD,       +0.76f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "心疼",             ORB_MOSS_EMO_SAD,       +0.74f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "委屈",             ORB_MOSS_EMO_SAD,       +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "流泪",             ORB_MOSS_EMO_SAD,       +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "哭了",             ORB_MOSS_EMO_SAD,       +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "痛哭",             ORB_MOSS_EMO_SAD,       +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "崩溃",             ORB_MOSS_EMO_SAD,       +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "绝望",             ORB_MOSS_EMO_SAD,       +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "失落",             ORB_MOSS_EMO_SAD,       +0.72f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "沮丧",             ORB_MOSS_EMO_SAD,       +0.74f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "郁闷",             ORB_MOSS_EMO_SAD,       +0.68f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "孤单",             ORB_MOSS_EMO_SAD,       +0.70f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "孤独",             ORB_MOSS_EMO_SAD,       +0.70f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "心碎",             ORB_MOSS_EMO_SAD,       +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "遗憾",             ORB_MOSS_EMO_SAD,       +0.60f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "抱歉",             ORB_MOSS_EMO_SAD,       +0.60f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "对不起",           ORB_MOSS_EMO_SAD,       +0.65f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    /* Everyday apology / limitation / not-found / regret cues (0.48..0.65 intensity band) */
    { "不好意思",         ORB_MOSS_EMO_SAD,       +0.58f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "暂时",             ORB_MOSS_EMO_SAD,       +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "没办法",           ORB_MOSS_EMO_SAD,       +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "查不到",           ORB_MOSS_EMO_SAD,       +0.58f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不太确定",         ORB_MOSS_EMO_SAD,       +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "可惜",             ORB_MOSS_EMO_SAD,       +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "无法",             ORB_MOSS_EMO_SAD,       +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "好惨",             ORB_MOSS_EMO_SAD,       +0.75f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "摔碎",             ORB_MOSS_EMO_SAD,       +0.72f, ORB_MOSS_RULE_USER, ORB_MOSS_MATCH_SUBSTR },
    { "失恋",             ORB_MOSS_EMO_SAD,       +0.88f, ORB_MOSS_RULE_USER, ORB_MOSS_MATCH_SUBSTR },
    { "被批评",           ORB_MOSS_EMO_SAD,       +0.78f, ORB_MOSS_RULE_USER, ORB_MOSS_MATCH_SUBSTR },
    { "心情不好",         ORB_MOSS_EMO_SAD,       +0.80f, ORB_MOSS_RULE_USER, ORB_MOSS_MATCH_SUBSTR },
    { "哭",               ORB_MOSS_EMO_SAD,       +0.65f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "heartbroken",      ORB_MOSS_EMO_SAD,       +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "devastated",       ORB_MOSS_EMO_SAD,       +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "crying",           ORB_MOSS_EMO_SAD,       +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "sobbing",          ORB_MOSS_EMO_SAD,       +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "depressed",        ORB_MOSS_EMO_SAD,       +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "miserable",        ORB_MOSS_EMO_SAD,       +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "sad",              ORB_MOSS_EMO_SAD,       +0.76f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "sadly",            ORB_MOSS_EMO_SAD,       +0.70f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "unhappy",          ORB_MOSS_EMO_SAD,       +0.75f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "lonely",           ORB_MOSS_EMO_SAD,       +0.72f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "disappointed",     ORB_MOSS_EMO_SAD,       +0.70f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "sorry",            ORB_MOSS_EMO_SAD,       +0.65f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "cry",              ORB_MOSS_EMO_SAD,       +0.68f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "tears",            ORB_MOSS_EMO_SAD,       +0.70f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "😢",               ORB_MOSS_EMO_SAD,       +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😭",               ORB_MOSS_EMO_SAD,       +0.92f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😔",               ORB_MOSS_EMO_SAD,       +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😞",               ORB_MOSS_EMO_SAD,       +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "💔",               ORB_MOSS_EMO_SAD,       +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🥺",               ORB_MOSS_EMO_SAD,       +0.75f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "T_T",              ORB_MOSS_EMO_SAD,       +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "QAQ",              ORB_MOSS_EMO_SAD,       +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { ":(",               ORB_MOSS_EMO_SAD,       +0.75f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { ":'(",              ORB_MOSS_EMO_SAD,       +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    /* Comforting / negation adjustments */
    { "别难过",           ORB_MOSS_EMO_SAD,       -0.25f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "别难过",           ORB_MOSS_EMO_LOVE,      +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不要难过",         ORB_MOSS_EMO_SAD,       -0.25f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不要难过",         ORB_MOSS_EMO_LOVE,      +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "别伤心",           ORB_MOSS_EMO_SAD,       -0.25f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "别伤心",           ORB_MOSS_EMO_LOVE,      +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "别哭",             ORB_MOSS_EMO_SAD,       -0.20f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "别哭",             ORB_MOSS_EMO_LOVE,      +0.65f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不难过",           ORB_MOSS_EMO_SAD,       -0.60f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "don't cry",        ORB_MOSS_EMO_SAD,       -0.25f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "don't cry",        ORB_MOSS_EMO_LOVE,      +0.65f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "don't be sad",     ORB_MOSS_EMO_SAD,       -0.30f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "don't be sad",     ORB_MOSS_EMO_LOVE,      +0.65f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "not sad",          ORB_MOSS_EMO_SAD,       -0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },

    /* ================= ANGRY ================= */
    { "太过分",           ORB_MOSS_EMO_ANGRY,     +0.92f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "气死",             ORB_MOSS_EMO_ANGRY,     +0.92f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "太气人",           ORB_MOSS_EMO_ANGRY,     +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "岂有此理",         ORB_MOSS_EMO_ANGRY,     +0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "忍无可忍",         ORB_MOSS_EMO_ANGRY,     +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "烦死了",           ORB_MOSS_EMO_ANGRY,     +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "可恶",             ORB_MOSS_EMO_ANGRY,     +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "混蛋",             ORB_MOSS_EMO_ANGRY,     +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "生气",             ORB_MOSS_EMO_ANGRY,     +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "愤怒",             ORB_MOSS_EMO_ANGRY,     +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "恼火",             ORB_MOSS_EMO_ANGRY,     +0.76f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "气愤",             ORB_MOSS_EMO_ANGRY,     +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "过分",             ORB_MOSS_EMO_ANGRY,     +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "讨厌",             ORB_MOSS_EMO_ANGRY,     +0.65f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "凭什么",           ORB_MOSS_EMO_ANGRY,     +0.70f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "怎能",             ORB_MOSS_EMO_ANGRY,     +0.45f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "furious",          ORB_MOSS_EMO_ANGRY,     +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "outrageous",       ORB_MOSS_EMO_ANGRY,     +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "infuriating",      ORB_MOSS_EMO_ANGRY,     +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "unacceptable",     ORB_MOSS_EMO_ANGRY,     +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "angry",            ORB_MOSS_EMO_ANGRY,     +0.80f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "mad",              ORB_MOSS_EMO_ANGRY,     +0.72f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "annoyed",          ORB_MOSS_EMO_ANGRY,     +0.70f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "annoying",         ORB_MOSS_EMO_ANGRY,     +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "hate",             ORB_MOSS_EMO_ANGRY,     +0.68f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "😠",               ORB_MOSS_EMO_ANGRY,     +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😡",               ORB_MOSS_EMO_ANGRY,     +0.92f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😤",               ORB_MOSS_EMO_ANGRY,     +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "💢",               ORB_MOSS_EMO_ANGRY,     +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🤬",               ORB_MOSS_EMO_ANGRY,     +0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { ">:(",              ORB_MOSS_EMO_ANGRY,     +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    /* Angry negations / calming */
    { "别生气",           ORB_MOSS_EMO_ANGRY,     -0.95f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "别生气",           ORB_MOSS_EMO_LOVE,      +0.45f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不要生气",         ORB_MOSS_EMO_ANGRY,     -0.95f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不要生气",         ORB_MOSS_EMO_LOVE,      +0.45f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "消消气",           ORB_MOSS_EMO_ANGRY,     -0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "消消气",           ORB_MOSS_EMO_LOVE,      +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不生气",           ORB_MOSS_EMO_ANGRY,     -0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "not angry",        ORB_MOSS_EMO_ANGRY,     -0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "not mad",          ORB_MOSS_EMO_ANGRY,     -0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },

    /* ================= SURPRISED ================= */
    { "天哪",             ORB_MOSS_EMO_SURPRISED, +0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "我的天",           ORB_MOSS_EMO_SURPRISED, +0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "哇塞",             ORB_MOSS_EMO_SURPRISED, +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不会吧",           ORB_MOSS_EMO_SURPRISED, +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "真的假的",         ORB_MOSS_EMO_SURPRISED, +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不可思议",         ORB_MOSS_EMO_SURPRISED, +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "难以置信",         ORB_MOSS_EMO_SURPRISED, +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "吓一跳",           ORB_MOSS_EMO_SURPRISED, +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "真的吗",           ORB_MOSS_EMO_SURPRISED, +0.76f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "居然",             ORB_MOSS_EMO_SURPRISED, +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "竟然",             ORB_MOSS_EMO_SURPRISED, +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "没想到",           ORB_MOSS_EMO_SURPRISED, +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "震惊",             ORB_MOSS_EMO_SURPRISED, +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "惊讶",             ORB_MOSS_EMO_SURPRISED, +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "吃惊",             ORB_MOSS_EMO_SURPRISED, +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "哇",               ORB_MOSS_EMO_SURPRISED, +0.66f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "哎呀",             ORB_MOSS_EMO_SURPRISED, +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    /* Everyday heads-up / weather shift / plot-twist / emphasis cues (0.48..0.68 intensity band) */
    { "注意",             ORB_MOSS_EMO_SURPRISED, +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "提醒",             ORB_MOSS_EMO_SURPRISED, +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "记得",             ORB_MOSS_EMO_SURPRISED, +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "下雨",             ORB_MOSS_EMO_SURPRISED, +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "小雨",             ORB_MOSS_EMO_SURPRISED, +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "大雨",             ORB_MOSS_EMO_SURPRISED, +0.58f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "暴雨",             ORB_MOSS_EMO_SURPRISED, +0.64f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "雷阵雨",           ORB_MOSS_EMO_SURPRISED, +0.60f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "降温",             ORB_MOSS_EMO_SURPRISED, +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "大风",             ORB_MOSS_EMO_SURPRISED, +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不过",             ORB_MOSS_EMO_SURPRISED, +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "但是",             ORB_MOSS_EMO_SURPRISED, +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "其实",             ORB_MOSS_EMO_SURPRISED, +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "原来",             ORB_MOSS_EMO_SURPRISED, +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "特别",             ORB_MOSS_EMO_SURPRISED, +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "突然",             ORB_MOSS_EMO_SURPRISED, +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "刚",               ORB_MOSS_EMO_SURPRISED, +0.34f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "挺大",             ORB_MOSS_EMO_SURPRISED, +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "omg",              ORB_MOSS_EMO_SURPRISED, +0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "whoa",             ORB_MOSS_EMO_SURPRISED, +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "wow",              ORB_MOSS_EMO_SURPRISED, +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "unbelievable",     ORB_MOSS_EMO_SURPRISED, +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "incredible",       ORB_MOSS_EMO_SURPRISED, +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "shocking",         ORB_MOSS_EMO_SURPRISED, +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "shocked",          ORB_MOSS_EMO_SURPRISED, +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "surprised",        ORB_MOSS_EMO_SURPRISED, +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "amazed",           ORB_MOSS_EMO_SURPRISED, +0.76f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "😮",               ORB_MOSS_EMO_SURPRISED, +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😲",               ORB_MOSS_EMO_SURPRISED, +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🤯",               ORB_MOSS_EMO_SURPRISED, +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😱",               ORB_MOSS_EMO_SURPRISED, +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😳",               ORB_MOSS_EMO_SURPRISED, +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "？！",             ORB_MOSS_EMO_SURPRISED, +0.70f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "！？",             ORB_MOSS_EMO_SURPRISED, +0.70f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "?!",               ORB_MOSS_EMO_SURPRISED, +0.70f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "!?",               ORB_MOSS_EMO_SURPRISED, +0.70f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不奇怪",           ORB_MOSS_EMO_SURPRISED, -0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "毫不意外",         ORB_MOSS_EMO_SURPRISED, -0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "not surprised",    ORB_MOSS_EMO_SURPRISED, -0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },

    /* ================= THINKING ================= */
    { "让我想想",         ORB_MOSS_EMO_THINKING,  +0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "容我想想",         ORB_MOSS_EMO_THINKING,  +0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "我想想",           ORB_MOSS_EMO_THINKING,  +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "思考一下",         ORB_MOSS_EMO_THINKING,  +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "仔细想想",         ORB_MOSS_EMO_THINKING,  +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "分析一下",         ORB_MOSS_EMO_THINKING,  +0.75f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "琢磨",             ORB_MOSS_EMO_THINKING,  +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "思考",             ORB_MOSS_EMO_THINKING,  +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "猜猜",             ORB_MOSS_EMO_THINKING,  +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "难道说",           ORB_MOSS_EMO_THINKING,  +0.66f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "为什么会",         ORB_MOSS_EMO_THINKING,  +0.55f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "好奇怪",           ORB_MOSS_EMO_THINKING,  +0.65f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    /* Everyday analytical / planning / explanation / questioning tone (0.52..0.72 intensity band) */
    { "？",               ORB_MOSS_EMO_THINKING,  +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "?",                ORB_MOSS_EMO_THINKING,  +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "吗",               ORB_MOSS_EMO_THINKING,  +0.44f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "呢",               ORB_MOSS_EMO_THINKING,  +0.34f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "分析",             ORB_MOSS_EMO_THINKING,  +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "规划",             ORB_MOSS_EMO_THINKING,  +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "建议",             ORB_MOSS_EMO_THINKING,  +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "路线",             ORB_MOSS_EMO_THINKING,  +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "首先",             ORB_MOSS_EMO_THINKING,  +0.50f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "其次",             ORB_MOSS_EMO_THINKING,  +0.50f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "然后",             ORB_MOSS_EMO_THINKING,  +0.44f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "大概",             ORB_MOSS_EMO_THINKING,  +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "可能",             ORB_MOSS_EMO_THINKING,  +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "因为",             ORB_MOSS_EMO_THINKING,  +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "所以",             ORB_MOSS_EMO_THINKING,  +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "查一下",           ORB_MOSS_EMO_THINKING,  +0.58f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "看看",             ORB_MOSS_EMO_THINKING,  +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "比如",             ORB_MOSS_EMO_THINKING,  +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "区别",             ORB_MOSS_EMO_THINKING,  +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "哪个",             ORB_MOSS_EMO_THINKING,  +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "怎么",             ORB_MOSS_EMO_THINKING,  +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "为什么",           ORB_MOSS_EMO_THINKING,  +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "多少",             ORB_MOSS_EMO_THINKING,  +0.48f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "时间",             ORB_MOSS_EMO_THINKING,  +0.44f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "suggest",          ORB_MOSS_EMO_THINKING,  +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "plan",             ORB_MOSS_EMO_THINKING,  +0.50f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "route",            ORB_MOSS_EMO_THINKING,  +0.52f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "probably",         ORB_MOSS_EMO_THINKING,  +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "because",          ORB_MOSS_EMO_THINKING,  +0.46f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "let me think",     ORB_MOSS_EMO_THINKING,  +0.90f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "thinking",         ORB_MOSS_EMO_THINKING,  +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "hmm",              ORB_MOSS_EMO_THINKING,  +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "hmmm",             ORB_MOSS_EMO_THINKING,  +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "ponder",           ORB_MOSS_EMO_THINKING,  +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "wondering",        ORB_MOSS_EMO_THINKING,  +0.74f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "curious",          ORB_MOSS_EMO_THINKING,  +0.66f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "🤔",               ORB_MOSS_EMO_THINKING,  +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🧐",               ORB_MOSS_EMO_THINKING,  +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "💭",               ORB_MOSS_EMO_THINKING,  +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不用想",           ORB_MOSS_EMO_THINKING,  -0.70f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "毫无疑问",         ORB_MOSS_EMO_THINKING,  -0.70f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },

    /* ================= SLEEPY ================= */
    { "哈欠",             ORB_MOSS_EMO_SLEEPY,    +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "好困",             ORB_MOSS_EMO_SLEEPY,    +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "困了",             ORB_MOSS_EMO_SLEEPY,    +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "困死",             ORB_MOSS_EMO_SLEEPY,    +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "好梦",             ORB_MOSS_EMO_SLEEPY,    +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "晚安",             ORB_MOSS_EMO_SLEEPY,    +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "想睡觉",           ORB_MOSS_EMO_SLEEPY,    +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "早点睡",           ORB_MOSS_EMO_SLEEPY,    +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "早点休息",         ORB_MOSS_EMO_SLEEPY,    +0.66f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "早点休息",         ORB_MOSS_EMO_LOVE,      +0.42f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "睡着",             ORB_MOSS_EMO_SLEEPY,    +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "犯困",             ORB_MOSS_EMO_SLEEPY,    +0.80f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "迷糊",             ORB_MOSS_EMO_SLEEPY,    +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "疲惫",             ORB_MOSS_EMO_SLEEPY,    +0.66f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "疲倦",             ORB_MOSS_EMO_SLEEPY,    +0.68f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "熬夜",             ORB_MOSS_EMO_SLEEPY,    +0.55f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "早起",             ORB_MOSS_EMO_SLEEPY,    +0.42f, ORB_MOSS_RULE_USER, ORB_MOSS_MATCH_SUBSTR },
    { "好累",             ORB_MOSS_EMO_SLEEPY,    +0.50f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "sleepy",           ORB_MOSS_EMO_SLEEPY,    +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "drowsy",           ORB_MOSS_EMO_SLEEPY,    +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "yawn",             ORB_MOSS_EMO_SLEEPY,    +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "goodnight",        ORB_MOSS_EMO_SLEEPY,    +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "good night",       ORB_MOSS_EMO_SLEEPY,    +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "sweet dreams",     ORB_MOSS_EMO_SLEEPY,    +0.88f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "zzz",              ORB_MOSS_EMO_SLEEPY,    +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "exhausted",        ORB_MOSS_EMO_SLEEPY,    +0.72f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "tired",            ORB_MOSS_EMO_SLEEPY,    +0.65f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "bedtime",          ORB_MOSS_EMO_SLEEPY,    +0.75f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "😴",               ORB_MOSS_EMO_SLEEPY,    +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🥱",               ORB_MOSS_EMO_SLEEPY,    +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "💤",               ORB_MOSS_EMO_SLEEPY,    +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不困",             ORB_MOSS_EMO_SLEEPY,    -0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "not sleepy",       ORB_MOSS_EMO_SLEEPY,    -0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "not tired",        ORB_MOSS_EMO_SLEEPY,    -0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },

    /* ================= LOVE ================= */
    { "最喜欢你",         ORB_MOSS_EMO_LOVE,      +0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "好喜欢你",         ORB_MOSS_EMO_LOVE,      +0.92f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "喜欢你",           ORB_MOSS_EMO_LOVE,      +0.82f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "好爱你",           ORB_MOSS_EMO_LOVE,      +0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "我爱你",           ORB_MOSS_EMO_LOVE,      +0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "爱你",             ORB_MOSS_EMO_LOVE,      +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "抱抱",             ORB_MOSS_EMO_LOVE,      +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "摸摸头",           ORB_MOSS_EMO_LOVE,      +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "比心",             ORB_MOSS_EMO_LOVE,      +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "贴贴",             ORB_MOSS_EMO_LOVE,      +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "亲亲",             ORB_MOSS_EMO_LOVE,      +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "么么",             ORB_MOSS_EMO_LOVE,      +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "陪着你",           ORB_MOSS_EMO_LOVE,      +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "陪你",             ORB_MOSS_EMO_LOVE,      +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "一直陪",           ORB_MOSS_EMO_LOVE,      +0.68f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    /* Everyday warm caring / companionship cues */
    { "带伞",             ORB_MOSS_EMO_LOVE,      +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "添衣",             ORB_MOSS_EMO_LOVE,      +0.58f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "穿暖",             ORB_MOSS_EMO_LOVE,      +0.58f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "照顾好",           ORB_MOSS_EMO_LOVE,      +0.62f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "辛苦",             ORB_MOSS_EMO_LOVE,      +0.56f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "加油",             ORB_MOSS_EMO_LOVE,      +0.54f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "保重",             ORB_MOSS_EMO_LOVE,      +0.58f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "好温暖",           ORB_MOSS_EMO_LOVE,      +0.75f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "暖心",             ORB_MOSS_EMO_LOVE,      +0.72f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "心动",             ORB_MOSS_EMO_LOVE,      +0.78f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "宠你",             ORB_MOSS_EMO_LOVE,      +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "love you",         ORB_MOSS_EMO_LOVE,      +0.92f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "adore",            ORB_MOSS_EMO_LOVE,      +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "sweetheart",       ORB_MOSS_EMO_LOVE,      +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "darling",          ORB_MOSS_EMO_LOVE,      +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "hug",              ORB_MOSS_EMO_LOVE,      +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "hugs",             ORB_MOSS_EMO_LOVE,      +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "cuddle",           ORB_MOSS_EMO_LOVE,      +0.80f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "cherish",          ORB_MOSS_EMO_LOVE,      +0.78f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "xoxo",             ORB_MOSS_EMO_LOVE,      +0.85f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "love",             ORB_MOSS_EMO_LOVE,      +0.42f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_WORD   },
    { "❤️",              ORB_MOSS_EMO_LOVE,      +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "❤",               ORB_MOSS_EMO_LOVE,      +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "💕",               ORB_MOSS_EMO_LOVE,      +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "💖",               ORB_MOSS_EMO_LOVE,      +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "💗",               ORB_MOSS_EMO_LOVE,      +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🥰",               ORB_MOSS_EMO_LOVE,      +0.90f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😍",               ORB_MOSS_EMO_LOVE,      +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "😘",               ORB_MOSS_EMO_LOVE,      +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🫶",               ORB_MOSS_EMO_LOVE,      +0.88f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "🫂",               ORB_MOSS_EMO_LOVE,      +0.85f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "<3",               ORB_MOSS_EMO_LOVE,      +0.82f, ORB_MOSS_RULE_BOT,  ORB_MOSS_MATCH_SUBSTR },
    { "不喜欢",           ORB_MOSS_EMO_LOVE,      -0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "不爱",             ORB_MOSS_EMO_LOVE,      -0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_SUBSTR },
    { "don't love",       ORB_MOSS_EMO_LOVE,      -0.95f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
    { "don't like",       ORB_MOSS_EMO_LOVE,      -0.80f, ORB_MOSS_RULE_BOTH, ORB_MOSS_MATCH_WORD   },
};

/*
 * User -> Bot joint context rules:
 * When the user clearly expresses an emotion and the bot gives a non-trivial reply
 * (not a short backchannel like "嗯"), steer the bot's predicted emotion accordingly
 * (e.g., user "我好难过" -> bot comforting leans SAD/LOVE and suppresses HAPPY).
 */
static const emo_context_rule_t s_ctx_rules[] = {
    { ORB_MOSS_EMO_SAD,       0.31f, ORB_MOSS_EMO_SAD,       +0.64f, true  },
    { ORB_MOSS_EMO_SAD,       0.31f, ORB_MOSS_EMO_LOVE,      +0.48f, false },
    { ORB_MOSS_EMO_ANGRY,     0.36f, ORB_MOSS_EMO_ANGRY,     +0.28f, true  },
    { ORB_MOSS_EMO_LOVE,      0.65f, ORB_MOSS_EMO_LOVE,      +0.35f, false },
    { ORB_MOSS_EMO_SLEEPY,    0.65f, ORB_MOSS_EMO_SLEEPY,    +0.35f, false },
    { ORB_MOSS_EMO_HAPPY,     0.75f, ORB_MOSS_EMO_HAPPY,     +0.25f, false },
};

static bool is_ascii_alnum(unsigned char c)
{
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z');
}

static bool ascii_icompare_at(const char *hay, const char *pat, size_t plen)
{
    for (size_t i = 0; i < plen; i++) {
        unsigned char a = (unsigned char)hay[i];
        unsigned char b = (unsigned char)pat[i];
        if (a == '\0') return false;
        if (a < 0x80 && b < 0x80) {
            if (tolower(a) != tolower(b)) return false;
        } else {
            if (a != b) return false;
        }
    }
    return true;
}

static bool ends_with_literal_at(const char *text, size_t pos, const char *lit, bool ascii_icase)
{
    size_t llen = strlen(lit);
    if (pos < llen) return false;
    if (ascii_icase) {
        if (!ascii_icompare_at(text + pos - llen, lit, llen)) return false;
        if (pos > llen && is_ascii_alnum((unsigned char)text[pos - llen - 1])) {
            return false;
        }
        return true;
    }
    return memcmp(text + pos - llen, lit, llen) == 0;
}

static bool starts_with_literal(const char *s, const char *lit)
{
    size_t llen = strlen(lit);
    return strncmp(s, lit, llen) == 0;
}

static bool is_punct_only_pattern(const char *pat)
{
    if (!pat || pat[0] == '\0') return false;
    return strcmp(pat, "?") == 0 || strcmp(pat, "？") == 0 ||
           strcmp(pat, "!") == 0 || strcmp(pat, "！") == 0 ||
           strcmp(pat, "?!") == 0 || strcmp(pat, "!?") == 0 ||
           strcmp(pat, "？！") == 0 || strcmp(pat, "！？") == 0;
}

static bool has_negation_prefix_at(const char *text, size_t pos, const char *pat)
{
    if (!text || !pat || pos == 0 || is_punct_only_pattern(pat)) {
        return false;
    }

    /* Patterns that already begin with a Chinese negation word (e.g. "没问题", "不错",
     * "不好意思", "别难过", "不会吧") are only negated by explicit double-negation prefixes. */
    static const char *const k_double_neg_zh[] = {
        "不是", "并非", "不算", "并不",
    };
    if (starts_with_literal(pat, "没") || starts_with_literal(pat, "不") ||
        starts_with_literal(pat, "别") || starts_with_literal(pat, "未") ||
        starts_with_literal(pat, "非")) {
        for (size_t k = 0; k < sizeof(k_double_neg_zh) / sizeof(k_double_neg_zh[0]); k++) {
            if (ends_with_literal_at(text, pos, k_double_neg_zh[k], false)) {
                return true;
            }
        }
        return false;
    }

    /* Exclude non-negation 2-character compounds ending in "别/不/非" (e.g. "特别开心",
     * "分别推荐", "要不帮你", "我特别难过") before checking single-character negation prefixes. */
    static const char *const k_non_neg_compounds_zh[] = {
        "特别", "分别", "个别", "告别", "识别", "差别", "区别", "级别", "类别",
        "要不", "岂不", "莫非", "无非", "是非", "除非",
    };
    for (size_t k = 0; k < sizeof(k_non_neg_compounds_zh) / sizeof(k_non_neg_compounds_zh[0]); k++) {
        if (ends_with_literal_at(text, pos, k_non_neg_compounds_zh[k], false)) {
            return false;
        }
    }

    /* General Chinese negation prefixes immediately preceding a positive cue */
    static const char *const k_neg_zh[] = {
        "不是很", "不怎么", "不那么", "没那么", "没什么",
        "不太", "不是", "还没", "并不", "不算", "不够", "并非",
        "没有", "不要", "不再",
        "不", "没", "未", "别", "非",
    };
    for (size_t k = 0; k < sizeof(k_neg_zh) / sizeof(k_neg_zh[0]); k++) {
        if (ends_with_literal_at(text, pos, k_neg_zh[k], false)) {
            return true;
        }
    }

    /* English negation prefixes ("not ", "no ", "never ", and common contractions) */
    static const char *const k_neg_en[] = {
        "not ", "no ", "never ",
        "isn't ", "aren't ", "wasn't ",
        "don't ", "doesn't ", "didn't ",
        "can't ", "cannot ", "won't ",
    };
    for (size_t k = 0; k < sizeof(k_neg_en) / sizeof(k_neg_en[0]); k++) {
        if (ends_with_literal_at(text, pos, k_neg_en[k], true)) {
            return true;
        }
    }

    return false;
}

static bool match_pattern_n(const char *text, size_t tlen, const char *pat,
                            orb_moss_match_mode_t mode,
                            bool check_neg, bool *out_negated)
{
    if (out_negated) *out_negated = false;
    if (!text || !pat || pat[0] == '\0') return false;
    size_t plen = strlen(pat);
    if (tlen < plen) return false;

    bool saw_negated = false;
    for (size_t i = 0; i <= tlen - plen; i++) {
        if (!ascii_icompare_at(text + i, pat, plen)) continue;
        if (mode == ORB_MOSS_MATCH_WORD) {
            if (i > 0 && is_ascii_alnum((unsigned char)text[i - 1])) continue;
            if (i + plen < tlen && is_ascii_alnum((unsigned char)text[i + plen])) continue;
        }
        if (check_neg && has_negation_prefix_at(text, i, pat)) {
            saw_negated = true;
            continue;
        }
        return true;
    }
    if (out_negated) *out_negated = saw_negated;
    return false;
}

static size_t count_utf8_nonspace_chars_n(const char *s, size_t len)
{
    if (!s || len == 0) return 0;
    size_t count = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c & 0xC0U) != 0x80U && !isspace(c)) {
            count++;
        }
    }
    return count;
}

static float count_exclamation_boost_n(const char *s, size_t len)
{
    if (!s || len == 0) return 0.0f;
    int excl = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '!') {
            excl++;
        } else if (i + 2 < len &&
                   (unsigned char)s[i] == 0xEF &&
                   (unsigned char)s[i + 1] == 0xBC &&
                   (unsigned char)s[i + 2] == 0x81) {
            excl++;
            i += 2;
        }
    }
    if (excl >= 2) return 0.10f;
    if (excl == 1) return 0.05f;
    return 0.0f;
}

static size_t sentence_delim_len_at(const char *s, size_t len, size_t pos, bool include_comma)
{
    unsigned char c = (unsigned char)s[pos];
    if (c == '!' || c == '?' || c == ';' || c == '\n') {
        return 1;
    }
    if (c == '.') {
        bool prev_d = (pos > 0 && isdigit((unsigned char)s[pos - 1]));
        bool next_d = (pos + 1 < len && isdigit((unsigned char)s[pos + 1]));
        if (!(prev_d && next_d)) return 1;
    }
    if (include_comma && c == ',') {
        return 1;
    }
    if (pos + 2 < len) {
        unsigned char c1 = (unsigned char)s[pos + 1];
        unsigned char c2 = (unsigned char)s[pos + 2];
        /* 。 (E3 80 82), ！ (EF BC 81), ？ (EF BC 9F), ； (EF BC 9B) */
        if ((c == 0xE3 && c1 == 0x80 && c2 == 0x82) ||
            (c == 0xEF && c1 == 0xBC && (c2 == 0x81 || c2 == 0x9F || c2 == 0x9B))) {
            return 3;
        }
        /* ， (EF BC 8C) */
        if (include_comma && c == 0xEF && c1 == 0xBC && c2 == 0x8C) {
            return 3;
        }
    }
    return 0;
}

/* Locate the latest active semantic clause inside `text` without heap or stack buffer copies. */
static void extract_latest_clause(const char *text, size_t tlen,
                                  const char **out_ptr, size_t *out_len)
{
    *out_ptr = text;
    *out_len = tlen;
    if (!text || tlen == 0) return;

    size_t prev_s = 0, prev_e = 0;
    size_t cur_s  = 0;
    size_t i = 0;
    int    sent_delims = 0;

    while (i < tlen) {
        size_t dlen = sentence_delim_len_at(text, tlen, i, false);
        if (dlen > 0) {
            i += dlen;
            /* Consume contiguous ending punctuation (e.g. "？！", "...") into the same clause */
            while (i < tlen) {
                size_t d2 = sentence_delim_len_at(text, tlen, i, false);
                if (d2 == 0) break;
                i += d2;
            }
            if (count_utf8_nonspace_chars_n(text + cur_s, i - cur_s) >= 2U) {
                prev_s = cur_s;
                prev_e = i;
                sent_delims++;
            }
            cur_s = i;
        } else {
            i++;
        }
    }

    if (sent_delims > 0) {
        size_t tail_len = tlen - cur_s;
        if (count_utf8_nonspace_chars_n(text + cur_s, tail_len) >= 4U) {
            *out_ptr = text + cur_s;
            *out_len = tail_len;
        } else if (prev_e > prev_s) {
            *out_ptr = text + prev_s;
            *out_len = prev_e - prev_s;
        }
        return;
    }

    /* For long comma-chained single sentences (>= 20 chars) without periods, focus on the
     * trailing comma-clause if it carries >= 6 non-space chars so mid-sentence pivots land fast. */
    if (count_utf8_nonspace_chars_n(text, tlen) >= 20U) {
        size_t last_comma_end = 0;
        for (size_t p = 0; p < tlen; ) {
            size_t dlen = sentence_delim_len_at(text, tlen, p, true);
            if (dlen > 0) {
                p += dlen;
                last_comma_end = p;
            } else {
                p++;
            }
        }
        if (last_comma_end > 0 && last_comma_end < tlen &&
            count_utf8_nonspace_chars_n(text + last_comma_end, tlen - last_comma_end) >= 6U) {
            *out_ptr = text + last_comma_end;
            *out_len = tlen - last_comma_end;
        }
    }
}

static float clamp01(float v)
{
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static float compute_intensity(orb_moss_emotion_t emo, float best_score, float excl_boost)
{
    float intensity;
    if (best_score >= EMO_STRONG_THRESHOLD) {
        float norm = clamp01((best_score - EMO_STRONG_THRESHOLD) / 0.85f);
        intensity = 0.62f + 0.30f * norm + excl_boost;
        if (intensity < 0.60f) intensity = 0.60f;
        if (intensity > 0.95f) intensity = 0.95f;
        return intensity;
    }

    /* Everyday conversational semantic intensity bands */
    float lo = 0.48f, hi = 0.68f;
    if (emo == ORB_MOSS_EMO_THINKING) {
        lo = 0.52f;
        hi = 0.72f;
    } else if (emo == ORB_MOSS_EMO_SAD) {
        lo = 0.48f;
        hi = 0.65f;
    }
    float norm = clamp01((best_score - EMO_TRIGGER_THRESHOLD) /
                         (EMO_STRONG_THRESHOLD - EMO_TRIGGER_THRESHOLD));
    intensity = lo + (hi - lo) * norm + 0.5f * excl_boost;
    if (intensity < lo) intensity = lo;
    if (intensity > hi) intensity = hi;
    return intensity;
}

static void eval_emotion_core(const char *bot_text, const char *user_text,
                              bool clause_mode, orb_moss_emotion_t prev_emo,
                              uint32_t round_seq, orb_moss_emo_eval_t *out)
{
    if (!out) return;
    out->emotion    = ORB_MOSS_EMO_NEUTRAL;
    out->intensity  = 0.50f;
    out->confidence = 0.0f;
    out->matched    = false;
    out->reason     = "neutral_default";

    if (!bot_text || bot_text[0] == '\0') {
        out->reason = "empty_bot_text";
        return;
    }

    size_t full_len = strlen(bot_text);
    size_t user_len = user_text ? strlen(user_text) : 0;
    const char *primary_ptr = bot_text;
    size_t      primary_len = full_len;
    bool        is_subclause = false;

    if (clause_mode) {
        extract_latest_clause(bot_text, full_len, &primary_ptr, &primary_len);
        is_subclause = (primary_ptr != bot_text || primary_len != full_len);
    }

    float bot_scores[ORB_MOSS_EMO_COUNT]  = {0};
    float full_scores[ORB_MOSS_EMO_COUNT] = {0};
    float user_scores[ORB_MOSS_EMO_COUNT] = {0};
    bool  bot_negation_hit = false;

    size_t n_rules = sizeof(s_emo_rules) / sizeof(s_emo_rules[0]);
    for (size_t i = 0; i < n_rules; i++) {
        const orb_moss_emo_rule_t *r = &s_emo_rules[i];
        if ((int)r->emotion <= (int)ORB_MOSS_EMO_NEUTRAL ||
            (int)r->emotion >= (int)ORB_MOSS_EMO_COUNT) {
            continue;
        }

        if (r->scope == ORB_MOSS_RULE_BOT || r->scope == ORB_MOSS_RULE_BOTH) {
            if (r->weight > 0.0f) {
                bool neg = false;
                if (match_pattern_n(primary_ptr, primary_len, r->pattern, r->mode, true, &neg)) {
                    bot_scores[r->emotion] += r->weight;
                } else if (neg) {
                    bot_negation_hit = true;
                }
                if (is_subclause) {
                    bool fneg = false;
                    if (match_pattern_n(bot_text, full_len, r->pattern, r->mode, true, &fneg)) {
                        full_scores[r->emotion] += r->weight;
                    } else if (fneg) {
                        bot_negation_hit = true;
                    }
                }
            } else {
                if (match_pattern_n(primary_ptr, primary_len, r->pattern, r->mode, false, NULL)) {
                    bot_scores[r->emotion] += r->weight;
                    bot_negation_hit = true;
                }
                if (is_subclause &&
                    match_pattern_n(bot_text, full_len, r->pattern, r->mode, false, NULL)) {
                    full_scores[r->emotion] += r->weight;
                    bot_negation_hit = true;
                }
            }
        }
        if ((r->scope == ORB_MOSS_RULE_USER || r->scope == ORB_MOSS_RULE_BOTH) && user_len > 0) {
            if (match_pattern_n(user_text, user_len, r->pattern, r->mode,
                                r->weight > 0.0f, NULL)) {
                float scale = (r->scope == ORB_MOSS_RULE_BOTH) ? EMO_USER_BOTH_SCALE : 1.0f;
                user_scores[r->emotion] += r->weight * scale;
            }
        }
    }

    /* Blend subtle full-reply tone (0.28x) when evaluating a sub-clause so context persists
     * when the latest clause is plain, while allowing strong clause shifts to win cleanly. */
    if (is_subclause) {
        for (int e = 1; e < (int)ORB_MOSS_EMO_COUNT; e++) {
            if (full_scores[e] > 0.0f) {
                bot_scores[e] += full_scores[e] * 0.28f;
            }
        }
    }

    /* Check raw bot emotion energy before user-context steering */
    float bot_raw_max = 0.0f;
    for (int e = 1; e < (int)ORB_MOSS_EMO_COUNT; e++) {
        if (bot_scores[e] > bot_raw_max) {
            bot_raw_max = bot_scores[e];
        }
    }

    /* Very short backchannels (e.g. "嗯", "哦", "好的，", "那我再") stay NEUTRAL unless
     * they carry an unambiguous strong emotion cue / emoji (>= 0.65). */
    size_t bot_chars = count_utf8_nonspace_chars_n(bot_text, full_len);
    if (bot_chars <= EMO_SHORT_REPLY_MAX_CHARS && bot_raw_max < 0.65f) {
        out->reason = "short_backchannel_keep_neutral";
        return;
    }

    /* Apply user -> bot empathy context rules (guardrail: never happy when user sad/angry) */
    bool happy_suppressed = false;
    bool applied_user_ctx = false;
    bool bot_explicit_laugh =
        match_pattern_n(primary_ptr, primary_len, "哈哈", ORB_MOSS_MATCH_SUBSTR, true, NULL) ||
        match_pattern_n(primary_ptr, primary_len, "嘿嘿", ORB_MOSS_MATCH_SUBSTR, true, NULL) ||
        match_pattern_n(primary_ptr, primary_len, "嘻嘻", ORB_MOSS_MATCH_SUBSTR, true, NULL) ||
        match_pattern_n(primary_ptr, primary_len, "haha", ORB_MOSS_MATCH_WORD, true, NULL) ||
        match_pattern_n(primary_ptr, primary_len, "hahaha", ORB_MOSS_MATCH_WORD, true, NULL);

    size_t n_ctx = sizeof(s_ctx_rules) / sizeof(s_ctx_rules[0]);
    for (size_t i = 0; i < n_ctx; i++) {
        const emo_context_rule_t *c = &s_ctx_rules[i];
        if (user_scores[c->user_emo] >= c->user_min_score) {
            if (c->suppress_happy && !happy_suppressed && !bot_explicit_laugh) {
                bot_scores[ORB_MOSS_EMO_HAPPY] = -1.0f;
                happy_suppressed = true;
            }
            if (c->bot_target == ORB_MOSS_EMO_HAPPY && happy_suppressed) {
                continue;
            }
            if (!(c->user_emo == ORB_MOSS_EMO_SAD && bot_explicit_laugh)) {
                bot_scores[c->bot_target] += c->bot_bonus;
                applied_user_ctx = true;
            }
        }
    }

    /* When user is distressed (sad), empathetic concern outranks everyday questioning ("怎么了？")
     * unless bot explicitly says strong analytical cues ("让我想想"). */
    if (user_scores[ORB_MOSS_EMO_SAD] >= 0.31f && !bot_explicit_laugh) {
        if (bot_scores[ORB_MOSS_EMO_THINKING] < 1.10f) {
            bot_scores[ORB_MOSS_EMO_THINKING] *= 0.45f;
        }
        if (match_pattern_n(bot_text, full_len, "会好", ORB_MOSS_MATCH_SUBSTR, true, NULL) ||
            match_pattern_n(bot_text, full_len, "加油", ORB_MOSS_MATCH_SUBSTR, true, NULL) ||
            match_pattern_n(bot_text, full_len, "没事", ORB_MOSS_MATCH_SUBSTR, true, NULL) ||
            match_pattern_n(bot_text, full_len, "better", ORB_MOSS_MATCH_WORD, true, NULL)) {
            bot_scores[ORB_MOSS_EMO_LOVE] += 0.30f;
            applied_user_ctx = true;
        }
    }

    /* Select highest-scoring non-neutral emotion + runner-up */
    orb_moss_emotion_t best_emo   = ORB_MOSS_EMO_NEUTRAL;
    float              best_score = 0.0f;
    orb_moss_emotion_t second_emo = ORB_MOSS_EMO_NEUTRAL;
    float              second_score = 0.0f;

    for (int e = 1; e < (int)ORB_MOSS_EMO_COUNT; e++) {
        float sc = bot_scores[e];
        if (sc > best_score) {
            second_score = best_score;
            second_emo   = best_emo;
            best_score   = sc;
            best_emo     = (orb_moss_emotion_t)e;
        } else if (sc > second_score) {
            second_score = sc;
            second_emo   = (orb_moss_emotion_t)e;
        }
    }

    if (best_score >= EMO_TRIGGER_THRESHOLD) {
        /* Tie-breaking for incompatible strong emotions (keeps opposing cues calm) */
        bool compatible_pair =
            ((best_emo == ORB_MOSS_EMO_SAD && second_emo == ORB_MOSS_EMO_LOVE) ||
             (best_emo == ORB_MOSS_EMO_LOVE && second_emo == ORB_MOSS_EMO_SAD) ||
             (best_emo == ORB_MOSS_EMO_HAPPY && second_emo == ORB_MOSS_EMO_LOVE) ||
             (best_emo == ORB_MOSS_EMO_LOVE && second_emo == ORB_MOSS_EMO_HAPPY) ||
             (best_emo == ORB_MOSS_EMO_HAPPY && second_emo == ORB_MOSS_EMO_SURPRISED) ||
             (best_emo == ORB_MOSS_EMO_SURPRISED && second_emo == ORB_MOSS_EMO_HAPPY) ||
             (best_emo == ORB_MOSS_EMO_THINKING && second_emo == ORB_MOSS_EMO_HAPPY) ||
             (best_emo == ORB_MOSS_EMO_HAPPY && second_emo == ORB_MOSS_EMO_THINKING) ||
             (best_emo == ORB_MOSS_EMO_THINKING && second_emo == ORB_MOSS_EMO_SURPRISED) ||
             (best_emo == ORB_MOSS_EMO_SURPRISED && second_emo == ORB_MOSS_EMO_THINKING) ||
             (best_emo == ORB_MOSS_EMO_LOVE && second_emo == ORB_MOSS_EMO_SLEEPY) ||
             (best_emo == ORB_MOSS_EMO_SLEEPY && second_emo == ORB_MOSS_EMO_LOVE) ||
             (best_emo == ORB_MOSS_EMO_LOVE && second_emo == ORB_MOSS_EMO_SURPRISED) ||
             (best_emo == ORB_MOSS_EMO_SURPRISED && second_emo == ORB_MOSS_EMO_LOVE));

        if (second_score >= EMO_STRONG_THRESHOLD && !compatible_pair &&
            (best_score - second_score) < EMO_AMBIGUITY_MARGIN) {
            out->reason = "ambiguous_tie_keep_neutral";
            return;
        }

        float excl_boost = count_exclamation_boost_n(primary_ptr, primary_len);
        out->emotion    = best_emo;
        out->intensity  = compute_intensity(best_emo, best_score, excl_boost);
        out->confidence = best_score;
        out->matched    = true;
        if (is_subclause) {
            out->reason = applied_user_ctx ? "clause_with_user_context" : "clause_semantic";
        } else {
            out->reason = applied_user_ctx ? "rule_with_user_context" :
                          (best_score >= EMO_STRONG_THRESHOLD ? "rule_strong" : "rule_everyday");
        }
        return;
    }

    /*
     * Plain everyday statement fallback (clause / live conversation mode only):
     * When a normal reply (>= 6 non-space chars, no explicit negation) has zero keyword cues,
     * give a subtle lively conversational expression (gentle HAPPY 0.45 or focused THINKING 0.48),
     * rotating against `prev_emo` so MOSS never freezes on a single static expression across turns.
     */
    if (clause_mode && !bot_negation_hit && bot_chars >= EMO_PLAIN_MIN_CHARS) {
        orb_moss_emotion_t pick;
        float inten;
        if (happy_suppressed) {
            pick  = ORB_MOSS_EMO_THINKING;
            inten = 0.48f;
            out->reason = "plain_empathy_thinking";
        } else if (prev_emo == ORB_MOSS_EMO_HAPPY) {
            pick  = ORB_MOSS_EMO_THINKING;
            inten = 0.48f;
            out->reason = "plain_vary_thinking";
        } else if (prev_emo == ORB_MOSS_EMO_THINKING) {
            pick  = ORB_MOSS_EMO_HAPPY;
            inten = 0.45f;
            out->reason = "plain_vary_happy";
        } else if ((round_seq & 1U) == 0U) {
            pick  = ORB_MOSS_EMO_HAPPY;
            inten = 0.45f;
            out->reason = "plain_gentle_happy";
        } else {
            pick  = ORB_MOSS_EMO_THINKING;
            inten = 0.48f;
            out->reason = "plain_gentle_thinking";
        }
        out->emotion    = pick;
        out->intensity  = inten;
        out->confidence = 0.40f;
        out->matched    = true;
        return;
    }

    out->reason = bot_negation_hit ? "negation_keep_neutral" : "below_threshold_keep_neutral";
}

void orb_moss_emotion_eval(const char *bot_text, const char *user_text,
                           orb_moss_emo_eval_t *out)
{
    eval_emotion_core(bot_text, user_text, false, ORB_MOSS_EMO_NEUTRAL, 0U, out);
}

void orb_moss_emotion_eval_clause(const char *bot_text,
                                  const char *user_text,
                                  orb_moss_emotion_t prev_emo,
                                  uint32_t round_seq,
                                  orb_moss_emo_eval_t *out)
{
    eval_emotion_core(bot_text, user_text, true, prev_emo, round_seq, out);
}

const orb_moss_emo_rule_t *orb_moss_emotion_get_rules(size_t *out_count)
{
    if (out_count) {
        *out_count = sizeof(s_emo_rules) / sizeof(s_emo_rules[0]);
    }
    return s_emo_rules;
}
