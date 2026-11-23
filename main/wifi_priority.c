#include "wifi_priority.h"

#include <string.h>

void wifi_roam_state_init(wifi_roam_state_t *st)
{
    if (st == NULL) return;
    memset(st, 0, sizeof(*st));
    st->preempt_candidate_idx = -1;
}

void wifi_roam_mark_failure(wifi_roam_state_t *st, int profile_idx,
                            int64_t now_ms, int64_t backoff_ms)
{
    if (st == NULL || profile_idx < 0 || profile_idx >= APP_MAX_WIFI_PROFILES) {
        return;
    }
    st->backoff_until_ms[profile_idx] = now_ms + backoff_ms;
}

void wifi_roam_clear_all_backoffs(wifi_roam_state_t *st)
{
    if (st == NULL) return;
    memset(st->backoff_until_ms, 0, sizeof(st->backoff_until_ms));
    st->preempt_candidate_idx = -1;
    st->preempt_hit_count = 0;
}

static bool find_strongest_rssi(const char *ssid,
                                const wifi_scanned_ap_t *aps, size_t ap_count,
                                int8_t *out_rssi)
{
    bool found = false;
    int8_t best = -127;
    for (size_t i = 0; i < ap_count; i++) {
        if (strcmp(aps[i].ssid, ssid) == 0) {
            if (!found || aps[i].rssi > best) {
                best = aps[i].rssi;
                found = true;
            }
        }
    }
    if (found && out_rssi != NULL) {
        *out_rssi = best;
    }
    return found;
}

int wifi_roam_select_best(const wifi_profile_t *profiles, size_t profile_count,
                          const wifi_scanned_ap_t *aps, size_t ap_count,
                          const wifi_roam_state_t *st, int64_t now_ms,
                          bool ignore_backoff, int8_t *out_best_rssi)
{
    if (profiles == NULL || profile_count == 0 || aps == NULL || ap_count == 0) {
        return -1;
    }

    int best_idx = -1;
    uint8_t best_prio = 255;
    int8_t best_rssi = -127;

    for (size_t i = 0; i < profile_count && i < APP_MAX_WIFI_PROFILES; i++) {
        if (!profiles[i].enabled || profiles[i].ssid[0] == '\0') {
            continue;
        }
        if (!ignore_backoff && st != NULL && now_ms < st->backoff_until_ms[i]) {
            continue;
        }
        int8_t rssi = -127;
        if (!find_strongest_rssi(profiles[i].ssid, aps, ap_count, &rssi)) {
            continue;
        }
        if (best_idx < 0 ||
            profiles[i].priority < best_prio ||
            (profiles[i].priority == best_prio && rssi > best_rssi)) {
            best_idx = (int)i;
            best_prio = profiles[i].priority;
            best_rssi = rssi;
        }
    }

    if (best_idx >= 0 && out_best_rssi != NULL) {
        *out_best_rssi = best_rssi;
    }
    return best_idx;
}

int wifi_roam_check_preempt(wifi_roam_state_t *st,
                            const wifi_profile_t *profiles, size_t profile_count,
                            uint8_t current_priority,
                            const wifi_scanned_ap_t *aps, size_t ap_count,
                            int64_t now_ms, bool link_is_busy, bool force_immediate)
{
    if (st == NULL || profiles == NULL || profile_count == 0 || aps == NULL || ap_count == 0) {
        return -1;
    }
    if (link_is_busy && !force_immediate) {
        return -1;
    }

    int8_t cand_rssi = -127;
    int cand_idx = wifi_roam_select_best(profiles, profile_count, aps, ap_count,
                                         st, now_ms, force_immediate, &cand_rssi);
    if (cand_idx < 0) {
        st->preempt_candidate_idx = -1;
        st->preempt_hit_count = 0;
        return -1;
    }

    if (profiles[cand_idx].priority >= current_priority) {
        st->preempt_candidate_idx = -1;
        st->preempt_hit_count = 0;
        return -1;
    }

    if (!force_immediate && cand_rssi < WIFI_PREEMPT_MIN_RSSI_DBM) {
        st->preempt_candidate_idx = -1;
        st->preempt_hit_count = 0;
        return -1;
    }

    if (force_immediate) {
        st->preempt_candidate_idx = -1;
        st->preempt_hit_count = 0;
        return cand_idx;
    }

    if (st->preempt_candidate_idx == cand_idx) {
        st->preempt_hit_count++;
    } else {
        st->preempt_candidate_idx = cand_idx;
        st->preempt_hit_count = 1;
    }

    if (st->preempt_hit_count >= WIFI_PREEMPT_CONSECUTIVE_HITS) {
        st->preempt_candidate_idx = -1;
        st->preempt_hit_count = 0;
        return cand_idx;
    }
    return -1;
}
