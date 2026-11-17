#include "wifi_manager.h"

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "cJSON.h"
#include "json_helpers.h"
#include "persistent_dict.h"

#include <string.h>
#include <strings.h>
#include <stdlib.h>

static const char *TAG = "wifi_manager";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1
/* Matches boot.py's WIFIManager(block=True, timeout=20). */
#define WIFI_CONNECT_TIMEOUT_MS 20000

static EventGroupHandle_t wifi_event_group = NULL;
static wifi_state_t current_state = WIFI_STATE_DISCONNECTED;
static char ip_address[16] = "";
static char connected_ssid[33] = "";
static bool initialized = false;
static bool wifi_started = false;
static esp_netif_t *sta_netif = NULL;
static int retry_count = 0;
static bool manual_disconnect = false;
#define MAX_RETRY 5

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (manual_disconnect) {
            /* Caller explicitly requested this disconnect (e.g. before
             * reconfiguring/reconnecting for a hostname change) — don't
             * fight it with an automatic reconnect. */
            ESP_LOGI(TAG, "Disconnected (manual), not retrying");
        } else if (retry_count < MAX_RETRY) {
            esp_wifi_connect();
            retry_count++;
            ESP_LOGI(TAG, "Retry connection (%d/%d)", retry_count, MAX_RETRY);
        } else {
            current_state = WIFI_STATE_FAILED;
            xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
        }

    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        snprintf(ip_address, sizeof(ip_address), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Got IP: %s", ip_address);
        current_state = WIFI_STATE_CONNECTED;
        retry_count = 0;
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

esp_err_t wifi_manager_init(void)
{
    if (initialized) {
        return ESP_OK;
    }

    wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    initialized = true;
    ESP_LOGI(TAG, "WiFi manager initialized");
    return ESP_OK;
}

esp_err_t wifi_manager_set_hostname(const char *hostname)
{
    if (!sta_netif || !hostname) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = esp_netif_set_hostname(sta_netif, hostname);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Hostname set to '%s'", hostname);
    } else {
        ESP_LOGW(TAG, "Failed to set hostname: %s", esp_err_to_name(ret));
    }
    return ret;
}

/* Powers on the radio (without a config) so a scan/connect can proceed,
 * mirroring comms.py's sta_if.active(True). Idempotent. */
static esp_err_t ensure_radio_started(void)
{
    if (!initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        wifi_started = true;

        /* Disable STA power-save. The default modem-sleep mode only wakes
         * the radio on DTIM beacon intervals, so it frequently misses
         * unsolicited multicast mDNS queries (arriving between those
         * windows) -- the classic cause of "<hostname>.local resolves
         * sometimes but not reliably" on ESP32. Mirrors the AP-side
         * esp_wifi_set_ps(WIFI_PS_NONE) in captive_portal.c. */
        esp_err_t ps_ret = esp_wifi_set_ps(WIFI_PS_NONE);
        if (ps_ret != ESP_OK) {
            ESP_LOGW(TAG, "Could not disable STA power-save: %s", esp_err_to_name(ps_ret));
        }
    }
    return ESP_OK;
}

/* Configures and connects to an already-resolved (exact-case, as broadcast)
 * SSID, then blocks until connected or timeout. */
static esp_err_t connect_with_resolved_ssid(const char *resolved_ssid, const char *password)
{
    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, resolved_ssid, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    retry_count = 0;
    manual_disconnect = false;
    current_state = WIFI_STATE_CONNECTING;
    xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    ESP_LOGI(TAG, "Connecting to '%s'...", resolved_ssid);
    esp_wifi_connect();

    /* Wait for connection or failure */
    EventBits_t bits = xEventGroupWaitBits(
        wifi_event_group,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE, pdFALSE,
        pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));

    if (bits & WIFI_CONNECTED_BIT) {
        strncpy(connected_ssid, resolved_ssid, sizeof(connected_ssid) - 1);
        connected_ssid[sizeof(connected_ssid) - 1] = '\0';
        return ESP_OK;
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGW(TAG, "Connection failed after %d retries", MAX_RETRY);
        return ESP_FAIL;
    }

    /* Timeout */
    ESP_LOGW(TAG, "Connection timeout");
    current_state = WIFI_STATE_FAILED;
    return ESP_ERR_TIMEOUT;
}

esp_err_t wifi_manager_connect_known(const cJSON *networks, char *out_ssid, size_t out_ssid_size)
{
    if (out_ssid && out_ssid_size > 0) {
        out_ssid[0] = '\0';
    }
    if (!networks || !cJSON_IsArray(networks) || cJSON_GetArraySize(networks) == 0) {
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t ret = ensure_radio_started();
    if (ret != ESP_OK) {
        return ret;
    }

    /* One scan, matched case-insensitively against every saved network,
     * connecting with the SSID's exact broadcast case. */
    wifi_scan_config_t scan_config = {0};
    esp_err_t scan_ret = esp_wifi_scan_start(&scan_config, true);
    if (scan_ret != ESP_OK) {
        ESP_LOGW(TAG, "SSID scan failed (%s)", esp_err_to_name(scan_ret));
        return ESP_FAIL;
    }

    uint16_t ap_count = 0;
    esp_wifi_scan_get_ap_num(&ap_count);
    if (ap_count == 0) {
        ESP_LOGW(TAG, "No visible networks");
        return ESP_ERR_NOT_FOUND;
    }

    wifi_ap_record_t *records = malloc(sizeof(wifi_ap_record_t) * ap_count);
    if (!records) {
        return ESP_ERR_NO_MEM;
    }
    if (esp_wifi_scan_get_ap_records(&ap_count, records) != ESP_OK) {
        free(records);
        return ESP_FAIL;
    }

    /* esp_wifi_scan_get_ap_records() returns results strongest-RSSI-first,
     * so the first saved-network match found while walking them in order
     * is the strongest one actually in range -- no separate RSSI
     * comparison needed. */
    char ssid_copy[33] = "";
    char password_copy[65] = "";
    bool found = false;
    for (int i = 0; i < ap_count && !found; i++) {
        for (cJSON *net = networks->child; net; net = net->next) {
            const char *saved_ssid = json_get_string(net, "ssid", NULL);
            if (saved_ssid && strcasecmp((const char *)records[i].ssid, saved_ssid) == 0) {
                strncpy(ssid_copy, (const char *)records[i].ssid, sizeof(ssid_copy) - 1);
                strncpy(password_copy, json_get_string(net, "password", ""), sizeof(password_copy) - 1);
                found = true;
                break;
            }
        }
    }
    free(records);

    if (!found) {
        ESP_LOGW(TAG, "None of the saved networks are visible");
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "Matched saved network '%s'", ssid_copy);
    esp_err_t connect_ret = connect_with_resolved_ssid(ssid_copy, password_copy);
    if (connect_ret == ESP_OK && out_ssid && out_ssid_size > 0) {
        strncpy(out_ssid, ssid_copy, out_ssid_size - 1);
        out_ssid[out_ssid_size - 1] = '\0';
    }
    return connect_ret;
}

esp_err_t wifi_manager_disconnect(void)
{
    manual_disconnect = true;
    esp_wifi_disconnect();
    current_state = WIFI_STATE_DISCONNECTED;
    ip_address[0] = '\0';
    connected_ssid[0] = '\0';
    return ESP_OK;
}

const char *wifi_manager_get_ip(void)
{
    return ip_address;
}

const char *wifi_manager_get_connected_ssid(void)
{
    return connected_ssid;
}

bool wifi_manager_is_connected(void)
{
    return current_state == WIFI_STATE_CONNECTED;
}

void wifi_manager_save_network(const char *ssid, const char *password)
{
    if (!ssid || !ssid[0]) {
        return;
    }

    persistent_dict_t *sys = persistent_dict_open(STORAGE_SYSTEM_SETTINGS_FILE);
    if (!sys) {
        return;
    }
    cJSON *wifi = persistent_dict_get_dup(sys, "wifi");
    if (!wifi) {
        wifi = cJSON_CreateObject();
    }

    cJSON *networks = json_get_array(wifi, "networks");
    if (!networks) {
        networks = cJSON_CreateArray();
        cJSON_DeleteItemFromObject(wifi, "networks");
        cJSON_AddItemToObject(wifi, "networks", networks);
    }

    /* Update in place if this SSID is already saved, rather than storing a
     * duplicate with a possibly-stale password. */
    bool updated = false;
    for (cJSON *net = networks->child; net; net = net->next) {
        const char *saved_ssid = json_get_string(net, "ssid", NULL);
        if (saved_ssid && strcasecmp(saved_ssid, ssid) == 0) {
            cJSON_DeleteItemFromObject(net, "password");
            cJSON_AddStringToObject(net, "password", password ? password : "");
            updated = true;
            break;
        }
    }
    if (!updated) {
        cJSON *net = cJSON_CreateObject();
        cJSON_AddStringToObject(net, "ssid", ssid);
        cJSON_AddStringToObject(net, "password", password ? password : "");
        cJSON_AddItemToArray(networks, net);
    }

    if (!cJSON_HasObjectItem(wifi, "blink_on_connect")) {
        cJSON_AddBoolToObject(wifi, "blink_on_connect", true);
    }
    if (!cJSON_HasObjectItem(wifi, "print_on_connect")) {
        cJSON_AddBoolToObject(wifi, "print_on_connect", true);
    }

    persistent_dict_set(sys, "wifi", wifi);
    persistent_dict_mark_dirty(sys);
    persistent_dict_save(sys);
}
