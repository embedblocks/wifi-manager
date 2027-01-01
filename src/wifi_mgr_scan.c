/**
 * @file wifi_mgr_scan.c
 * @brief WiFi scan sub-module implementation for wifi_manager.
 *
 * See 06_scan_flow.md for the authoritative description of each function.
 */

#include "wifi_mgr_scan.h"
#include "wifi_mgr_ctx.h"
#include "wifi_mgr_state.h"
#include "wifi_mgr_events.h"
#include "ap_records.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "string.h"

static const char *TAG = "wifi_mgr";

/* ── AP matching ─────────────────────────────────────────────────────────── */

/**
 * @brief Determine whether a visible AP matches a stored credential.
 *
 * Priority:
 *   1. BSSID exact match (6-byte) — if stored BSSID is non-zero.
 *   2. SSID string match — fallback for zero-BSSID records and BSSID changes
 *      (roaming controller, MAC randomization, hardware replacement).
 *
 * The BSSID fallback to SSID prevents permanent reconnect failure when an
 * AP's BSSID changes while its SSID and password are unchanged.
 */
static bool ap_matches(const ap_info_t *stored, const wifi_ap_record_t *visible)
{
    static const uint8_t zero_bssid[6] = {0};

    if (memcmp(stored->bssid, zero_bssid, 6) != 0) {
        if (memcmp(stored->bssid, visible->bssid, 6) == 0) {
            return true;
        }
        /* BSSID mismatch — AP may have changed BSSID. Fall through to SSID. */
    }

    return strcmp(stored->ssid, (const char *)visible->ssid) == 0;
}

/* ── Ranking ─────────────────────────────────────────────────────────────── */

uint8_t wifi_mgr_scan_build_connect_list(const wifi_ap_record_t *visible,
                                         uint16_t count, const char *last_ssid)
{
    static const uint8_t zero_bssid[6] = {0};

    /* Snapshot: ap_records_get_all() holds its mutex only for the memcpy, so
     * concurrent add/remove calls from other tasks cannot affect this copy. */
    ap_info_t stored[CONFIG_MAX_AP_COUNT];
    uint8_t   stored_count = 0;
    ap_records_get_all(stored, &stored_count);

    wifi_mgr_candidate_t *list = CTX->connect_list;
    uint8_t n = 0;

    for (uint8_t i = 0; i < stored_count; i++) {
        /* Several routers can share one SSID: mesh nodes, extenders,
         * dual-band routers, or a neighbour's with the same default name.
         * Find the strongest one, and the saved one. */
        int best  = -1;
        int saved = -1;
        for (uint16_t j = 0; j < count; j++) {
            if (!ap_matches(&stored[i], &visible[j])) {
                continue;
            }
            if (best < 0 || visible[j].rssi > visible[best].rssi) {
                best = (int)j;
            }
            if (memcmp(stored[i].bssid, zero_bssid, 6) != 0 &&
                memcmp(stored[i].bssid, visible[j].bssid, 6) == 0) {
                saved = (int)j;
            }
        }
        if (best < 0) {
            continue; /* not in range */
        }

        wifi_mgr_candidate_t c;
        c.ap = stored[i];
        /* Lock to the saved router only when it is in this scan. This copy
         * only; the stored record keeps its BSSID. */
        if (saved < 0) {
            memset(c.ap.bssid, 0, sizeof(c.ap.bssid));
        }
        memcpy(c.best_bssid, visible[best].bssid, sizeof(c.best_bssid));
        /* Rank by the router the first attempt will use, see
         * wifi_mgr_connect_attempt(). */
        c.rssi = (CTX->config.max_connect_attempts <= 1 && saved >= 0)
               ? visible[saved].rssi : visible[best].rssi;

        /* Insert by signal, then by use_count */
        int k = (int)n - 1;
        while (k >= 0 && (list[k].rssi < c.rssi ||
                          (list[k].rssi == c.rssi &&
                           list[k].ap.use_count < c.ap.use_count))) {
            list[k + 1] = list[k];
            k--;
        }
        list[k + 1] = c;
        n++;
    }

    /* Reconnecting: stay with the last network if it is nearly as strong as
     * the best one, so that the device normally keeps its IP address. */
    if (last_ssid != NULL && last_ssid[0] != '\0') {
        for (uint8_t i = 1; i < n; i++) {
            if (strcmp(list[i].ap.ssid, last_ssid) != 0) {
                continue;
            }
            if ((int)list[0].rssi - (int)list[i].rssi <= CONFIG_WIFI_LAST_AP_MARGIN_DB) {
                const wifi_mgr_candidate_t last = list[i];
                memmove(&list[1], &list[0], i * sizeof(list[0]));
                list[0] = last;
            }
            break;
        }
    }

    for (uint8_t i = 0; i < n; i++) {
        ESP_LOGI(TAG, "Candidate %u/%u: %s (%d dBm)",
                 i + 1, n, list[i].ap.ssid, list[i].rssi);
    }

    CTX->connect_list_count = n;
    CTX->connect_list_index = 0;
    CTX->connect_retry      = 0;
    return n;
}

/* ── Public functions ────────────────────────────────────────────────────── */

esp_err_t wifi_mgr_scan_start(void)
{
    wifi_scan_config_t scan_cfg = {
#ifdef CONFIG_WIFI_SCAN_HIDDEN
        .show_hidden = true,
#else
        .show_hidden = false,
#endif
        .scan_type   = WIFI_SCAN_TYPE_ACTIVE,
    };

    esp_err_t ret = esp_wifi_scan_start(&scan_cfg, /*block=*/false);
    /* Returns ESP_OK or error. Never waits. Caller must NOT enter
     * xTaskNotifyWait expecting SCAN_DONE if this returns an error. */
    return ret;
}

bool wifi_mgr_scan_handle_results(void)
{
    wifi_mgr_state_t state = wifi_mgr_state_get();

    /* Step 1: fetch result count */
    uint16_t fetched = 0;
    esp_wifi_scan_get_ap_num(&fetched);

    uint16_t count = (fetched > CONFIG_WIFI_SCAN_MAX_RESULTS)
                   ? CONFIG_WIFI_SCAN_MAX_RESULTS
                   : fetched;

    /* Truncation warning — once per SCANNING or TW_ACTIVE entry.
     * CTX->scan_truncation_warned is cleared by wifi_mgr_state_set(). */
    if (fetched > CONFIG_WIFI_SCAN_MAX_RESULTS && !CTX->scan_truncation_warned) {
        ESP_LOGW(TAG, "Scan results truncated: %u APs visible, only %u fetched "
                 "(CONFIG_WIFI_SCAN_MAX_RESULTS=%u). Credentials for APs ranked "
                 "below position %u by signal strength are not evaluated this "
                 "cycle. Raise CONFIG_WIFI_SCAN_MAX_RESULTS if this is the "
                 "target deployment environment. See L2 in 01_overview.md.",
                 fetched, count, CONFIG_WIFI_SCAN_MAX_RESULTS,
                 CONFIG_WIFI_SCAN_MAX_RESULTS);
        CTX->scan_truncation_warned = true;
    }

    /* Step 2: fetch records into stack buffer */
    wifi_ap_record_t scan_buf[CONFIG_WIFI_SCAN_MAX_RESULTS];
    memset(scan_buf, 0, sizeof(scan_buf));

    uint16_t actual = count;
    esp_wifi_scan_get_ap_records(&actual, scan_buf);
    /* actual now holds how many records were written */
    count = actual;

    /* Step 3: no live APs */
    if (count == 0) {
        if (state == WIFI_MGR_STATE_TW_ACTIVE) {
            xTimerStop(CTX->tw_timer, 0);
            wifi_mgr_state_set(WIFI_MGR_STATE_SCANNING);
            wifi_mgr_events_post(WIFI_MGR_EVENT_SCANNING, NULL, 0);
            return true; /* state changed */
        }
        /* state == SCANNING: no change */
        return false;
    }

    /* Step 4: count > 0 — at least one live AP visible. List the stored
     * networks in range, strongest first. */
    const uint8_t known_count =
        wifi_mgr_scan_build_connect_list(scan_buf, count, NULL);

    /* Step 5: build and post scan result event.
     * Report the raw fetched count (not capped) for accurate telemetry. */
    wifi_mgr_scan_result_t result = {
        .total_live_aps    = fetched,
        .known_aps_visible = known_count,
    };

    /* Step 6: known APs found → begin connecting */
    if (known_count > 0) {
        /* Start tw_timer exactly once per TW_ACTIVE entry.
         * Do NOT restart if already TW_ACTIVE — that would extend the hard deadline. */
        if (state == WIFI_MGR_STATE_SCANNING) {
            wifi_mgr_tw_window_reset();
            xTimerStart(CTX->tw_timer, 0);
            wifi_mgr_state_set(WIFI_MGR_STATE_TW_ACTIVE);
        }
        /* Remembered for tw expiry: KNOWN_AP_UNREACHABLE vs NO_KNOWN_AP_IN_TW */
        CTX->tw_known_seen = true;

        wifi_mgr_events_post(WIFI_MGR_EVENT_LIVE_APS_FOUND,
                             &result, sizeof(result));
        return true; /* state changed or connect_list updated */
    }

    /* Step 7: live APs exist but none are known */
    wifi_mgr_events_post(WIFI_MGR_EVENT_LIVE_APS_FOUND,
                         &result, sizeof(result));

    if (state == WIFI_MGR_STATE_SCANNING) {
        wifi_mgr_tw_window_reset();
        xTimerStart(CTX->tw_timer, 0);
        wifi_mgr_state_set(WIFI_MGR_STATE_TW_ACTIVE);
        return true; /* state changed */
    }

    /* state == TW_ACTIVE, no known APs yet: tw_timer still running.
     * Caller will wait inter_scan_delay_ms then rescan. */
    return false;
}
