#pragma once

#include "orb_moss.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_moss_fake.h
 * @brief Internal header for the built-in scripted MOSS fake backend.
 *
 * External callers only need `orb_moss_fake_backend()` declared in `orb_moss.h`.
 */

/** Reset fake backend state and cancel any active timer (safe to call on app exit). */
void orb_moss_fake_reset(void);

#ifdef __cplusplus
}
#endif
