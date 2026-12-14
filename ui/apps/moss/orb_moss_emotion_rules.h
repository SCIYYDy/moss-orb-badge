#pragma once

#include "orb_moss.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_moss_emotion_rules.h
 * @brief Data-driven local C emotion classifier (fallback when `set_emotion` is omitted).
 *
 * Evaluates both the bot's reply transcript and the preceding user utterance using a
 * read-only rule table (strong emotion cues, everyday conversational semantics & tone,
 * emojis, emoticons, punctuation, negations, and user->bot empathy guardrails).
 */

typedef enum {
    ORB_MOSS_RULE_BOT = 0,  /**< Match in bot reply text */
    ORB_MOSS_RULE_USER,     /**< Match in user utterance text */
    ORB_MOSS_RULE_BOTH,     /**< Match in bot (1.0x weight) and user (0.55x weight) */
} orb_moss_rule_scope_t;

typedef enum {
    ORB_MOSS_MATCH_SUBSTR = 0, /**< UTF-8 substring match (ASCII case-insensitive) */
    ORB_MOSS_MATCH_WORD,       /**< ASCII case-insensitive whole-word match */
} orb_moss_match_mode_t;

typedef struct {
    const char           *pattern;
    orb_moss_emotion_t    emotion;
    float                 weight;  /**< Positive boosts emotion; negative suppresses it */
    orb_moss_rule_scope_t scope;
    orb_moss_match_mode_t mode;
} orb_moss_emo_rule_t;

typedef struct {
    orb_moss_emotion_t emotion;    /**< Predicted emotion (NEUTRAL if below threshold) */
    float              intensity;  /**< Intensity in [0.0, 1.0] (0.50 for NEUTRAL) */
    float              confidence; /**< Winning emotion score (0.0 if NEUTRAL) */
    bool               matched;    /**< True when a non-neutral emotion cleared threshold */
    const char        *reason;     /**< Static diagnostic tag describing decision path */
} orb_moss_emo_eval_t;

/**
 * Classify emotion from full `bot_text` and optional `user_text`.
 * Strong emotion cues outrank everyday conversational tone cues; explicit negations
 * and short backchannels (<= 3 non-space chars without strong cue) remain NEUTRAL.
 * Zero heap allocation; safe for PSRAM-stack worker tasks.
 */
void orb_moss_emotion_eval(const char *bot_text, const char *user_text,
                           orb_moss_emo_eval_t *out);

/**
 * Clause-aware semantic emotion classifier for streaming / multi-clause live replies.
 * Focuses on the latest semantic clause (or preceding completed clause if the trailing
 * fragment is < 4 non-space chars), blended with full-reply context and `user_text`
 * empathy guardrails so long replies shift face expression naturally across clauses.
 *
 * For plain non-negated conversational replies (>= 6 non-space chars) that contain no
 * explicit keyword cue, emits a subtle lively expression (gentle HAPPY 0.45 or focused
 * THINKING 0.48), varying against `prev_emo` and `round_seq` to prevent expression lock.
 */
void orb_moss_emotion_eval_clause(const char *bot_text,
                                  const char *user_text,
                                  orb_moss_emotion_t prev_emo,
                                  uint32_t round_seq,
                                  orb_moss_emo_eval_t *out);

/** Expose the built-in read-only rule table for inspection or testing. */
const orb_moss_emo_rule_t *orb_moss_emotion_get_rules(size_t *out_count);

#ifdef __cplusplus
}
#endif
