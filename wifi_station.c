#include "wifi_station.h"

#include <string.h>
#include <stdlib.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <esp_log.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "ssid_manager.h"

#define TAG                    "WifiStation"
#define WIFI_EVENT_CONNECTED   BIT0
#define WIFI_EVENT_STOPPED     BIT1
#define WIFI_EVENT_SCAN_DONE   BIT2
#define MAX_RECONNECT_COUNT    5

/* ---------- forward declarations ---------- */
static void wifi_station_handle_scan_result(wifi_station_t *sta);
static void wifi_station_start_connect(wifi_station_t *sta);
static void wifi_station_update_scan_interval(wifi_station_t *sta);
static void wifi_station_wifi_event_handler(void *arg, esp_event_base_t base,
                                            int32_t id, void *data);
static void wifi_station_ip_event_handler(void *arg, esp_event_base_t base,
                                          int32_t id, void *data);
static void wifi_station_scan_timer_cb(void *arg);

/* ---------- public API ---------- */

wifi_station_t *wifi_station_create(void)
{
    wifi_station_t *sta = (wifi_station_t *)calloc(1, sizeof(wifi_station_t));
    if (!sta) {
        return NULL;
    }

    sta->event_group = xEventGroupCreate();

    /* Default scan backoff: 10 s – 300 s */
    sta->scan_min_interval_us     = 10  * 1000 * 1000;
    sta->scan_max_interval_us     = 300 * 1000 * 1000;
    sta->scan_current_interval_us = 10  * 1000 * 1000;

    /* Read optional NVS overrides */
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_i8(nvs, "max_tx_power", &sta->max_tx_power);
        nvs_get_u8(nvs, "remember_bssid", &sta->remember_bssid);
        nvs_close(nvs);
    }

    return sta;
}

void wifi_station_destroy(wifi_station_t *sta)
{
    if (!sta) return;
    wifi_station_stop(sta);
    if (sta->event_group) {
        vEventGroupDelete(sta->event_group);
    }
    free(sta);
}

void wifi_station_add_auth(wifi_station_t *sta, const char *ssid, const char *password)
{
    ssid_manager_add_ssid(ssid_manager_get_instance(), ssid, password);
}

void wifi_station_start(wifi_station_t *sta)
{
    xEventGroupClearBits(sta->event_group,
                         WIFI_EVENT_STOPPED | WIFI_EVENT_SCAN_DONE);

    sta->station_netif = esp_netif_create_default_wifi_sta();

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID,
        wifi_station_wifi_event_handler, sta, &sta->instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP,
        wifi_station_ip_event_handler, sta, &sta->instance_got_ip));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    if (sta->max_tx_power != 0) {
        ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(sta->max_tx_power));
    }

    esp_timer_create_args_t timer_args = {
        .callback       = wifi_station_scan_timer_cb,
        .arg            = sta,
        .dispatch_method = ESP_TIMER_TASK,
        .name           = "WiFiScanTimer",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &sta->timer_handle));
}

void wifi_station_stop(wifi_station_t *sta)
{
    if (!sta) return;
    ESP_LOGI(TAG, "Stopping WiFi station");

    if (sta->instance_any_id) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              sta->instance_any_id);
        sta->instance_any_id = NULL;
    }
    if (sta->instance_got_ip) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              sta->instance_got_ip);
        sta->instance_got_ip = NULL;
    }

    if (sta->timer_handle) {
        esp_timer_stop(sta->timer_handle);
        esp_timer_delete(sta->timer_handle);
        sta->timer_handle = NULL;
    }

    esp_wifi_scan_stop();
    esp_wifi_disconnect();
    esp_wifi_stop();

    if (sta->station_netif) {
        esp_netif_destroy_default_wifi(sta->station_netif);
        sta->station_netif = NULL;
    }

    sta->was_connected = false;
    xEventGroupClearBits(sta->event_group, WIFI_EVENT_CONNECTED);
    xEventGroupSetBits(sta->event_group, WIFI_EVENT_STOPPED);
}

bool wifi_station_is_connected(wifi_station_t *sta)
{
    return (xEventGroupGetBits(sta->event_group) & WIFI_EVENT_CONNECTED) != 0;
}

bool wifi_station_wait_for_connected(wifi_station_t *sta, int timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(
        sta->event_group,
        WIFI_EVENT_CONNECTED | WIFI_EVENT_STOPPED,
        pdFALSE, pdFALSE,
        timeout_ms / portTICK_PERIOD_MS);
    return (bits & WIFI_EVENT_CONNECTED) != 0;
}

int8_t wifi_station_get_rssi(wifi_station_t *sta)
{
    if (!wifi_station_is_connected(sta)) return 0;
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK) return 0;
    return ap_info.rssi;
}

uint8_t wifi_station_get_channel(wifi_station_t *sta)
{
    if (!wifi_station_is_connected(sta)) return 0;
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK) return 0;
    return ap_info.primary;
}

const char *wifi_station_get_ssid(const wifi_station_t *sta)
{
    return sta->ssid;
}

const char *wifi_station_get_ip_address(const wifi_station_t *sta)
{
    return sta->ip_address;
}

void wifi_station_set_power_save_level(wifi_station_t *sta, wifi_power_save_level_t level)
{
    wifi_ps_type_t ps;
    switch (level) {
    case WIFI_POWER_SAVE_LOW_POWER:
        ps = WIFI_PS_MAX_MODEM;
        ESP_LOGI(TAG, "Setting WiFi power save: LOW_POWER");
        break;
    case WIFI_POWER_SAVE_BALANCED:
        ps = WIFI_PS_MIN_MODEM;
        ESP_LOGI(TAG, "Setting WiFi power save: BALANCED");
        break;
    case WIFI_POWER_SAVE_PERFORMANCE:
    default:
        ps = WIFI_PS_NONE;
        ESP_LOGI(TAG, "Setting WiFi power save: PERFORMANCE");
        break;
    }
    ESP_ERROR_CHECK(esp_wifi_set_ps(ps));
}

void wifi_station_set_scan_interval_range(wifi_station_t *sta,
                                          int min_s, int max_s)
{
    sta->scan_min_interval_us     = min_s * 1000 * 1000;
    sta->scan_max_interval_us     = max_s * 1000 * 1000;
    sta->scan_current_interval_us = sta->scan_min_interval_us;
}

void wifi_station_on_scan_begin(wifi_station_t *sta,
                                wifi_station_scan_begin_cb_t cb, void *ctx)
{
    sta->on_scan_begin     = cb;
    sta->on_scan_begin_ctx = ctx;
}

void wifi_station_on_connect(wifi_station_t *sta,
                             wifi_station_connect_cb_t cb, void *ctx)
{
    sta->on_connect     = cb;
    sta->on_connect_ctx = ctx;
}

void wifi_station_on_connected(wifi_station_t *sta,
                               wifi_station_connected_cb_t cb, void *ctx)
{
    sta->on_connected     = cb;
    sta->on_connected_ctx = ctx;
}

void wifi_station_on_disconnected(wifi_station_t *sta,
                                  wifi_station_disconnected_cb_t cb, void *ctx)
{
    sta->on_disconnected     = cb;
    sta->on_disconnected_ctx = ctx;
}

/* ---------- private ---------- */

static void wifi_station_scan_timer_cb(void *arg)
{
    (void)arg;
    esp_wifi_scan_start(NULL, false);
}

static int cmp_rssi_desc(const void *a, const void *b)
{
    const wifi_ap_record_t *ra = (const wifi_ap_record_t *)a;
    const wifi_ap_record_t *rb = (const wifi_ap_record_t *)b;
    return (int)rb->rssi - (int)ra->rssi; /* descending */
}

static void wifi_station_handle_scan_result(wifi_station_t *sta)
{
    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);

    wifi_ap_record_t *records = (wifi_ap_record_t *)malloc(
        ap_num * sizeof(wifi_ap_record_t));
    if (!records) return;

    esp_wifi_scan_get_ap_records(&ap_num, records);

    /* Sort by RSSI descending */
    qsort(records, ap_num, sizeof(wifi_ap_record_t), cmp_rssi_desc);

    int ssid_count = 0;
    const ssid_item_t *ssid_list = ssid_manager_get_list(
        ssid_manager_get_instance(), &ssid_count);

    sta->connect_queue_head  = 0;
    sta->connect_queue_count = 0;

    for (int i = 0; i < ap_num; i++) {
        for (int j = 0; j < ssid_count; j++) {
            if (strcmp((char *)records[i].ssid, ssid_list[j].ssid) == 0) {
                ESP_LOGI(TAG,
                         "Found AP: %s, BSSID: %02x:%02x:%02x:%02x:%02x:%02x,"
                         " RSSI: %d, Channel: %d, Authmode: %d",
                         (char *)records[i].ssid,
                         records[i].bssid[0], records[i].bssid[1],
                         records[i].bssid[2], records[i].bssid[3],
                         records[i].bssid[4], records[i].bssid[5],
                         records[i].rssi, records[i].primary,
                         records[i].authmode);

                if (sta->connect_queue_count < MAX_WIFI_SSID_COUNT) {
                    int qi = sta->connect_queue_count;
                    strncpy(sta->connect_queue[qi].ssid,     ssid_list[j].ssid,     32);
                    strncpy(sta->connect_queue[qi].password, ssid_list[j].password, 64);
                    sta->connect_queue[qi].ssid[32]     = '\0';
                    sta->connect_queue[qi].password[64] = '\0';
                    sta->connect_queue[qi].channel  = records[i].primary;
                    sta->connect_queue[qi].authmode = records[i].authmode;
                    memcpy(sta->connect_queue[qi].bssid, records[i].bssid, 6);
                    sta->connect_queue_count++;
                }
                break;
            }
        }
    }
    free(records);

    if (sta->connect_queue_count == 0) {
        ESP_LOGI(TAG, "No AP found, next scan in %d seconds",
                 sta->scan_current_interval_us / 1000 / 1000);
        esp_timer_start_once(sta->timer_handle, sta->scan_current_interval_us);
        wifi_station_update_scan_interval(sta);
        return;
    }

    wifi_station_start_connect(sta);
}

static void wifi_station_start_connect(wifi_station_t *sta)
{
    /* Dequeue front element */
    wifi_ap_record_ex_t ap = sta->connect_queue[sta->connect_queue_head];
    sta->connect_queue_head++;
    sta->connect_queue_count--;

    strncpy(sta->ssid,     ap.ssid,     32); sta->ssid[32]     = '\0';
    strncpy(sta->password, ap.password, 64); sta->password[64] = '\0';

    if (sta->on_connect) {
        sta->on_connect(sta->ssid, sta->on_connect_ctx);
    }

    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));
    strncpy((char *)wifi_cfg.sta.ssid,     ap.ssid,     31);
    strncpy((char *)wifi_cfg.sta.password, ap.password, 63);

    if (sta->remember_bssid) {
        wifi_cfg.sta.channel  = (uint8_t)ap.channel;
        memcpy(wifi_cfg.sta.bssid, ap.bssid, 6);
        wifi_cfg.sta.bssid_set = true;
    }
    wifi_cfg.sta.listen_interval = 10;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));

    sta->reconnect_count = 0;
    ESP_ERROR_CHECK(esp_wifi_connect());
}

static void wifi_station_update_scan_interval(wifi_station_t *sta)
{
    if (sta->scan_current_interval_us < sta->scan_max_interval_us) {
        sta->scan_current_interval_us *= 2;
        if (sta->scan_current_interval_us > sta->scan_max_interval_us) {
            sta->scan_current_interval_us = sta->scan_max_interval_us;
        }
    }
}

static void wifi_station_wifi_event_handler(void *arg, esp_event_base_t base,
                                            int32_t id, void *data)
{
    wifi_station_t *sta = (wifi_station_t *)arg;

    if (id == WIFI_EVENT_STA_START) {
        esp_wifi_scan_start(NULL, false);
        if (sta->on_scan_begin) {
            sta->on_scan_begin(sta->on_scan_begin_ctx);
        }
    } else if (id == WIFI_EVENT_SCAN_DONE) {
        xEventGroupSetBits(sta->event_group, WIFI_EVENT_SCAN_DONE);
        wifi_station_handle_scan_result(sta);
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(sta->event_group, WIFI_EVENT_CONNECTED);

        bool was_connected = sta->was_connected;
        sta->was_connected = false;

        wifi_event_sta_disconnected_t *evt =
            (wifi_event_sta_disconnected_t *)data;
        ESP_LOGI(TAG, "WiFi disconnected, reason: %d", evt->reason);

        if (was_connected && sta->on_disconnected) {
            sta->on_disconnected(evt->reason, sta->on_disconnected_ctx);
        }

        if (sta->reconnect_count < MAX_RECONNECT_COUNT) {
            esp_wifi_connect();
            sta->reconnect_count++;
            ESP_LOGI(TAG, "Reconnecting %s (attempt %d / %d)",
                     sta->ssid, sta->reconnect_count, MAX_RECONNECT_COUNT);
            return;
        }

        if (sta->connect_queue_count > 0) {
            wifi_station_start_connect(sta);
            return;
        }

        ESP_LOGI(TAG, "No more AP to connect, next scan in %d seconds",
                 sta->scan_current_interval_us / 1000 / 1000);
        esp_timer_start_once(sta->timer_handle, sta->scan_current_interval_us);
        wifi_station_update_scan_interval(sta);

    } else if (id == WIFI_EVENT_STA_CONNECTED) {
        /* Intentionally empty – wait for IP */
    }
}

static void wifi_station_ip_event_handler(void *arg, esp_event_base_t base,
                                          int32_t id, void *data)
{
    wifi_station_t *sta = (wifi_station_t *)arg;
    ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;

    esp_ip4addr_ntoa(&evt->ip_info.ip, sta->ip_address, sizeof(sta->ip_address));
    ESP_LOGI(TAG, "Got IP: %s", sta->ip_address);

    xEventGroupSetBits(sta->event_group, WIFI_EVENT_CONNECTED);
    sta->was_connected = true;

    if (sta->on_connected) {
        sta->on_connected(sta->ssid, sta->on_connected_ctx);
    }

    /* Clear connect queue – no more candidates needed */
    sta->connect_queue_head  = 0;
    sta->connect_queue_count = 0;
    sta->reconnect_count     = 0;

    /* Reset scan interval to minimum for fast reconnect after future disconnect */
    sta->scan_current_interval_us = sta->scan_min_interval_us;
}
