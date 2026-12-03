#include "orb_live_async.h"
#include "moss/orb_moss.h"
#include "moss/orb_moss_live.h"
#include "meeting/orb_meeting.h"
#include "meeting/orb_meeting_live.h"
#include "frame/orb_frame.h"
#include "frame/orb_frame_live.h"

static orb_lvgl_lock_fn   s_lock_fn   = NULL;
static orb_lvgl_unlock_fn s_unlock_fn = NULL;

void orb_live_set_lvgl_lock(orb_lvgl_lock_fn lock_fn, orb_lvgl_unlock_fn unlock_fn)
{
    s_lock_fn   = lock_fn;
    s_unlock_fn = unlock_fn;
}

bool orb_live_async_call(lv_async_cb_t cb, void *user_data)
{
    if (!cb) return false;
    if (s_lock_fn) {
        if (!s_lock_fn(2000)) {
            return false;
        }
    }
    lv_result_t r = lv_async_call(cb, user_data);
    if (s_unlock_fn) {
        s_unlock_fn();
    }
    return (r == LV_RESULT_OK);
}

void orb_live_register_all(void)
{
    orb_moss_set_backend(orb_moss_live_backend());
    orb_meeting_set_backend(orb_meeting_live_backend());
    orb_frame_set_backend(orb_frame_live_backend());
}

void orb_live_use_fake_all(void)
{
    orb_moss_set_backend(NULL);
    orb_meeting_set_backend(NULL);
    orb_frame_set_backend(NULL);
}

void orb_live_shutdown_all(void)
{
    orb_moss_live_shutdown();
    orb_meeting_live_shutdown();
    orb_frame_live_shutdown();
}

float orb_live_rms_to_level(float rms)
{
    const float gate = 0.012f;
    if (rms <= gate) return 0.0f;
    float v = (rms - gate) * 4.5f;
    if (v > 1.0f) v = 1.0f;
    return v;
}
