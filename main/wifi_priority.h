#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Minimum RSSI required to proactively preempt a lower-priority connected AP. */
#define WIFI_PREEMPT_MIN_RSSI_DBM       (-75)

/** Consecutive scan hits required before preempting to a higher-priority AP. */
#define WIFI_PREEMPT_CONSECUTIVE_HITS   2

typedef struct {
    char ssid[APP_SSID_MAX_LEN + 1];
    int8_t rssi;
    uint8_t channel;
    bool encrypted;
} wifi_scanned_ap_t;

typedef struct {
    int64_t backoff_until_ms[APP_MAX_WIFI_PROFILES];
    int preempt_candidate_idx;
    uint8_t preempt_hit_count;
} wifi_roam_state_t;

void wifi_roam_state_init(wifi_roam_state_t *st);

/** Mark a profile index as temporarily failed (cooldown backoff_ms). */
void wifi_roam_mark_failure(wifi_roam_state_t *st, int profile_idx,
                            int64_t now_ms, int64_t backoff_ms);

/** Clear backoff for a profile index (e.g. on successful connection or forced rescan). */
void wifi_roam_clear_all_backoffs(wifi_roam_state_t *st);

/**
 * Select the best enabled profile from profiles[0..profile_count-1] given scan results.
 * Ordering:
 *   1. Enabled and NOT currently in backoff (unless ignore_backoff is true)
 *   2. Lowest priority number (1 = highest priority)
 *   3. Strongest RSSI on priority ties
 * Returns profile index (0..profile_count-1), or -1 if no configured SSID is visible.
 */
int wifi_roam_select_best(const wifi_profile_t *profiles, size_t profile_count,
                          const wifi_scanned_ap_t *aps, size_t ap_count,
                          const wifi_roam_state_t *st, int64_t now_ms,
                          bool ignore_backoff, int8_t *out_best_rssi);

/**
 * Evaluate whether an already-connected lower-priority AP should be preempted by a
 * higher-priority visible AP.
 *
 * Returns target profile index (>= 0) when preemption should happen now, or -1 otherwise.
 * Rules:
 *   - Never preempts when link_is_busy == true (prevents interrupting active touch/USB traffic).
 *   - Candidate must have strictly higher priority (smaller priority number) than current_priority.
 *   - Candidate RSSI must be >= WIFI_PREEMPT_MIN_RSSI_DBM.
 *   - Requires WIFI_PREEMPT_CONSECUTIVE_HITS consecutive detections (unless force_immediate == true).
 */
int wifi_roam_check_preempt(wifi_roam_state_t *st,
                            const wifi_profile_t *profiles, size_t profile_count,
                            uint8_t current_priority,
                            const wifi_scanned_ap_t *aps, size_t ap_count,
                            int64_t now_ms, bool link_is_busy, bool force_immediate);

#ifdef __cplusplus
}
#endif
