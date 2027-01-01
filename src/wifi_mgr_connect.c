/**
 * @file wifi_mgr_connect.c
 * @brief WiFi connection attempt sub-module for wifi_manager.
 *
 * See 07_connect_flow.md and the implementation plan Phase 4 for details.
 */

#include "wifi_mgr_connect.h"
#include "wifi_mgr_ctx.h"
#include "wifi_mgr_events.h"
#include "wifi_mgr_prov.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "string.h"

static const char *TAG = "wifi_mgr";

/**
 * @brief Router to lock this attempt to, or NULL to let the driver choose by SSID.
 *
 *   Round 1:  the strongest router with this SSID.
 *   Round 2:  the saved one, if it is in the scan and was not just tried. It
 *             protects against a neighbour's stronger router with the same name.
 *   Round 3+: SSID only.
 *
 * With a single attempt there is no second round, so it goes to the saved
 * router straight away, or to SSID only.
 */
static const uint8_t *attempt_bssid(const wifi_mgr_candidate_t *c)
{
    static const uint8_t zero_bssid[6] = {0};
    const bool have_saved = memcmp(c->ap.bssid, zero_bssid, 6) != 0;

    if (CTX->config.max_connect_attempts <= 1) {
        return have_saved ? c->ap.bssid : NULL;
    }
    if (CTX->connect_retry == 0) {
        return c->best_bssid;
    }
    if (CTX->connect_retry == 1 && have_saved &&
        memcmp(c->ap.bssid, c->best_bssid, 6) != 0) {
        return c->ap.bssid;
    }
    return NULL;
}

void wifi_mgr_connect_attempt(void)
{
    const wifi_mgr_candidate_t *cand = &CTX->connect_list[CTX->connect_list_index];
    const ap_info_t *ap = &cand->ap;

    CTX->attempt_joined = false;

    /* Safe point for a deferred wipe of an unverified password left in the
     * driver's NVS by a failed provisioning session: the station is not
     * connected here, and this is normally seconds after the failure — the
     * only safe point that comes soon on a device that then resumes normal
     * operation for weeks. Costs nothing when nothing is pending. */
    wifi_mgr_driver_wipe_if_pending();

    /* Build wifi_config from stored credential */
    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));

    /* sta.ssid holds 32 bytes and needs no terminator at full length */
    memcpy(wifi_cfg.sta.ssid, ap->ssid,
           strnlen(ap->ssid, sizeof(wifi_cfg.sta.ssid)));
    strncpy((char *)wifi_cfg.sta.password, ap->password,
            sizeof(wifi_cfg.sta.password) - 1);

    const uint8_t *bssid = attempt_bssid(cand);
    if (bssid != NULL) {
        wifi_cfg.sta.bssid_set = true;
        memcpy(wifi_cfg.sta.bssid, bssid, 6);
    }

    esp_err_t ret = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(ret));
        /* Still arm connect_timer: the manager task waits for an outcome
         * with portMAX_DELAY, and without the timer this attempt would
         * never produce one. The timeout then takes the normal failure
         * path (retry / next AP). */
        xTimerChangePeriod(CTX->connect_timer,
                           pdMS_TO_TICKS(CTX->config.connect_timeout_ms), 0);
        xTimerStart(CTX->connect_timer, 0);
        return;
    }

    /* Post CONNECTING event once per AP (not once per round) */
    if (CTX->connect_retry == 0) {
        wifi_mgr_connect_info_t info;
        memset(&info, 0, sizeof(info));
        strncpy(info.ssid, ap->ssid, sizeof(info.ssid) - 1);
        memcpy(info.bssid, wifi_cfg.sta.bssid, 6); /* zeros if not locked */
        info.ap_index = (uint8_t)(CTX->connect_list_index + 1); /* 1-based */
        wifi_mgr_events_post(WIFI_MGR_EVENT_CONNECTING, &info, sizeof(info));
        ESP_LOGI(TAG, "Connecting to AP #%u: %s (BSSID lock: %s)",
                 info.ap_index, ap->ssid,
                 wifi_cfg.sta.bssid_set ? "yes" : "no");
    } else {
        ESP_LOGI(TAG, "Round %u/%u: trying %s (BSSID lock: %s)",
                 CTX->connect_retry + 1, CTX->config.max_connect_attempts,
                 ap->ssid, wifi_cfg.sta.bssid_set ? "yes" : "no");
    }

    ret = esp_wifi_connect();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(ret));
        /* connect_timer still armed below — timeout will trigger failure path */
    }

    /* Arm connect_timer. On expiry → NOTIFY_CONNECT_TIMEOUT → on_connect_failure() */
    xTimerChangePeriod(CTX->connect_timer,
                       pdMS_TO_TICKS(CTX->config.connect_timeout_ms),
                       0);
    xTimerStart(CTX->connect_timer, 0);
}
