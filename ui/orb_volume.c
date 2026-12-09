#include "orb_volume.h"
#include "orb_platform.h"
#include "orb_platform_audio.h"

static uint8_t s_vol           = ORB_VOLUME_DEFAULT;
static int16_t s_persisted_vol = -1;
static bool    s_inited        = false;

static uint8_t clamp_vol(int v)
{
    if (v < (int)ORB_VOLUME_MIN) return ORB_VOLUME_MIN;
    if (v > (int)ORB_VOLUME_MAX) return ORB_VOLUME_MAX;
    return (uint8_t)v;
}

void orb_volume_init(void)
{
    int32_t saved = (int32_t)ORB_VOLUME_DEFAULT;
    if (orb_platform_kv_get_i32_ex(ORB_VOLUME_KV_KEY, &saved) == ORB_KV_OK &&
        saved >= (int32_t)ORB_VOLUME_MIN && saved <= (int32_t)ORB_VOLUME_MAX) {
        s_vol           = (uint8_t)saved;
        s_persisted_vol = (int16_t)s_vol;
    } else {
        s_vol           = ORB_VOLUME_DEFAULT;
        s_persisted_vol = -1;
    }
    s_inited = true;
    orb_audio_play_set_volume(s_vol);
}

uint8_t orb_volume_get(void)
{
    if (!s_inited) {
        orb_volume_init();
    }
    return s_vol;
}

uint8_t orb_volume_set_live(uint8_t percent)
{
    s_vol    = clamp_vol((int)percent);
    s_inited = true;
    orb_audio_play_set_volume(s_vol);
    return s_vol;
}

void orb_volume_commit(void)
{
    if (!s_inited) {
        return;
    }
    if (s_persisted_vol == (int16_t)s_vol) {
        return;
    }
    if (orb_platform_kv_set_i32_ex(ORB_VOLUME_KV_KEY, (int32_t)s_vol) == ORB_KV_OK) {
        s_persisted_vol = (int16_t)s_vol;
    }
}

uint8_t orb_volume_set(uint8_t percent)
{
    (void)orb_volume_set_live(percent);
    orb_volume_commit();
    return s_vol;
}

uint8_t orb_volume_step(int delta)
{
    int cur = (int)orb_volume_get();
    /* Snap to step grid before stepping if not already aligned */
    int snapped = ((cur + (int)(ORB_VOLUME_STEP / 2u)) / (int)ORB_VOLUME_STEP) * (int)ORB_VOLUME_STEP;
    int next = snapped + delta;
    return orb_volume_set(clamp_vol(next));
}

bool orb_volume_reset(void)
{
    s_vol           = ORB_VOLUME_DEFAULT;
    s_persisted_vol = -1;
    s_inited        = true;
    orb_audio_play_set_volume(s_vol);

    orb_kv_err_t er = orb_platform_kv_erase_ex(ORB_VOLUME_KV_KEY);
    if (er != ORB_KV_OK && er != ORB_KV_NOT_FOUND) {
        return false;
    }
    int32_t dummy = 0;
    return orb_platform_kv_get_i32_ex(ORB_VOLUME_KV_KEY, &dummy) == ORB_KV_NOT_FOUND;
}

int32_t orb_volume_boost_voice_sample(int16_t sample)
{
    return ((int32_t)sample * (int32_t)ORB_VOLUME_VOICE_MAKEUP_MILLE) / 1000;
}

int16_t orb_volume_soft_limit_i16(int32_t sample)
{
    const int32_t knee     = ORB_VOLUME_LIMITER_KNEE;
    const int32_t headroom = ORB_VOLUME_LIMITER_CEILING - ORB_VOLUME_LIMITER_KNEE; /* 6022 */
    int32_t sign = (sample < 0) ? -1 : 1;
    int64_t mag  = (sample < 0) ? -(int64_t)sample : (int64_t)sample;

    if (mag <= knee) {
        return (int16_t)sample;
    }

    int64_t excess = mag - knee;
    /* C1-continuous rational soft knee: slope=1 at knee, strictly < CEILING for all inputs */
    int64_t compressed = (int64_t)knee + ((int64_t)headroom * excess) / ((int64_t)headroom + excess);
    if (compressed >= ORB_VOLUME_LIMITER_CEILING) {
        compressed = ORB_VOLUME_LIMITER_CEILING - 1;
    }
    return (int16_t)(sign * (int32_t)compressed);
}
