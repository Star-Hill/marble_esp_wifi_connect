#include "wifi_manager.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <esp_log.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_mac.h>
#include <nvs_flash.h>

#define TAG "WifiManager"

/* ---------- forward declarations ---------- */
static void wifi_manager_notify_event(wifi_manager_t *mgr,
                                      wifi_manager_event_t event,
                                      const char *data);

/* ======================================================================
 * Singleton
 * ====================================================================== */

wifi_manager_t *wifi_manager_get_instance(void)
{
    static wifi_manager_t s_instance;
    static bool s_inited = false;

    if (!s_inited) {
        memset(&s_instance, 0, sizeof(s_instance));
        s_instance.mutex = xSemaphoreCreateMutex();

        /* Default config */
        strncpy(s_instance.config.ssid_prefix, "ESP32",  sizeof(s_instance.config.ssid_prefix)  - 1);
        strncpy(s_instance.config.language,    "zh-CN",  sizeof(s_instance.config.language)       - 1);
        s_instance.config.station_scan_min_interval_seconds = 10;
        s_instance.config.station_scan_max_interval_seconds = 300;

        s_inited = true;
    }
    return &s_instance;
}

/* ======================================================================
 * Lifecycle
 * ====================================================================== */

bool wifi_manager_initialize(wifi_manager_t *mgr,
                             const wifi_manager_config_t *config)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);

    if (mgr->initialized) {
        ESP_LOGW(TAG, "Already initialized");
        xSemaphoreGive(mgr->mutex);
        return true;
    }

    if (config) {
        mgr->config = *config;
    }

    ESP_LOGI(TAG, "Initializing...");

    /* NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS...");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(ret));
        xSemaphoreGive(mgr->mutex);
        return false;
    }

    /* Netif */
    ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Netif init failed: %s", esp_err_to_name(ret));
        xSemaphoreGive(mgr->mutex);
        return false;
    }

    /* Event loop */
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Event loop create failed: %s", esp_err_to_name(ret));
        xSemaphoreGive(mgr->mutex);
        return false;
    }

    /* WiFi driver */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = false;
    ret = esp_wifi_init(&cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "WiFi init failed: %s", esp_err_to_name(ret));
        xSemaphoreGive(mgr->mutex);
        return false;
    }

    mgr->station   = wifi_station_create();
    mgr->config_ap = wifi_config_ap_create();

    mgr->initialized = true;
    ESP_LOGI(TAG, "Initialized");

    xSemaphoreGive(mgr->mutex);
    return true;
}

bool wifi_manager_is_initialized(const wifi_manager_t *mgr)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    bool v = mgr->initialized;
    xSemaphoreGive(mgr->mutex);
    return v;
}

/* ======================================================================
 * Station mode
 * ====================================================================== */

/* Callback bridges – these capture mgr via user_ctx */
typedef struct { wifi_manager_t *mgr; } mgr_ctx_t;

/* Because C has no closures, we store the manager pointer in each callback
   context.  We allocate one per callback type during StartStation and keep
   them alive until StopStation. */
static mgr_ctx_t s_cb_ctx; /* Single static is safe – only one manager */

static void on_scan_begin_bridge(void *ctx)
{
    wifi_manager_t *mgr = ((mgr_ctx_t *)ctx)->mgr;
    wifi_manager_notify_event(mgr, WIFI_MANAGER_EVENT_SCANNING, "");
}

static void on_connect_bridge(const char *ssid, void *ctx)
{
    wifi_manager_t *mgr = ((mgr_ctx_t *)ctx)->mgr;
    wifi_manager_notify_event(mgr, WIFI_MANAGER_EVENT_CONNECTING, ssid);
}

static void on_connected_bridge(const char *ssid, void *ctx)
{
    wifi_manager_t *mgr = ((mgr_ctx_t *)ctx)->mgr;
    wifi_manager_notify_event(mgr, WIFI_MANAGER_EVENT_CONNECTED, ssid);
}

static void on_disconnected_bridge(int reason, void *ctx)
{
    wifi_manager_t *mgr = ((mgr_ctx_t *)ctx)->mgr;
    char reason_str[16];
    snprintf(reason_str, sizeof(reason_str), "%d", reason);
    wifi_manager_notify_event(mgr, WIFI_MANAGER_EVENT_DISCONNECTED, reason_str);
}

static void on_config_exit_bridge(void *ctx)
{
    wifi_manager_t *mgr = ((mgr_ctx_t *)ctx)->mgr;
    wifi_manager_stop_config_ap(mgr);
}

void wifi_manager_start_station(wifi_manager_t *mgr)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);

    if (!mgr->initialized) {
        ESP_LOGE(TAG, "Not initialized");
        xSemaphoreGive(mgr->mutex);
        return;
    }
    if (mgr->station_active) {
        ESP_LOGW(TAG, "Station already active");
        xSemaphoreGive(mgr->mutex);
        return;
    }

    if (mgr->config_mode_active) {
        ESP_LOGI(TAG, "Stopping config AP before starting station");
        wifi_config_ap_stop(mgr->config_ap);
        mgr->config_mode_active = false;
        xSemaphoreGive(mgr->mutex);
        wifi_manager_notify_event(mgr, WIFI_MANAGER_EVENT_CONFIG_MODE_EXIT, "");
        xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    }

    ESP_LOGI(TAG, "Starting station");

    wifi_station_set_scan_interval_range(mgr->station,
        mgr->config.station_scan_min_interval_seconds,
        mgr->config.station_scan_max_interval_seconds);

    s_cb_ctx.mgr = mgr;
    wifi_station_on_scan_begin(mgr->station,   on_scan_begin_bridge,   &s_cb_ctx);
    wifi_station_on_connect(mgr->station,      on_connect_bridge,      &s_cb_ctx);
    wifi_station_on_connected(mgr->station,    on_connected_bridge,    &s_cb_ctx);
    wifi_station_on_disconnected(mgr->station, on_disconnected_bridge, &s_cb_ctx);

    wifi_station_start(mgr->station);
    mgr->station_active = true;

    xSemaphoreGive(mgr->mutex);
}

void wifi_manager_stop_station(wifi_manager_t *mgr)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);

    if (!mgr->station_active) {
        xSemaphoreGive(mgr->mutex);
        return;
    }

    ESP_LOGI(TAG, "Stopping station");
    wifi_station_stop(mgr->station);
    ESP_LOGI(TAG, "Station stopped");
    mgr->station_active = false;

    xSemaphoreGive(mgr->mutex);
    wifi_manager_notify_event(mgr, WIFI_MANAGER_EVENT_DISCONNECTED, "");
}

bool wifi_manager_is_connected(const wifi_manager_t *mgr)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    bool v = mgr->station_active && mgr->station &&
             wifi_station_is_connected(mgr->station);
    xSemaphoreGive(mgr->mutex);
    return v;
}

void wifi_manager_get_ssid(const wifi_manager_t *mgr, char *out, size_t len)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    if (mgr->station_active && mgr->station) {
        strncpy(out, wifi_station_get_ssid(mgr->station), len - 1);
        out[len - 1] = '\0';
    } else {
        out[0] = '\0';
    }
    xSemaphoreGive(mgr->mutex);
}

void wifi_manager_get_ip_address(const wifi_manager_t *mgr, char *out, size_t len)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    if (mgr->station_active && mgr->station) {
        strncpy(out, wifi_station_get_ip_address(mgr->station), len - 1);
        out[len - 1] = '\0';
    } else {
        out[0] = '\0';
    }
    xSemaphoreGive(mgr->mutex);
}

int wifi_manager_get_rssi(const wifi_manager_t *mgr)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    int v = 0;
    if (mgr->station_active && mgr->station &&
        wifi_station_is_connected(mgr->station)) {
        v = wifi_station_get_rssi(mgr->station);
    }
    xSemaphoreGive(mgr->mutex);
    return v;
}

int wifi_manager_get_channel(const wifi_manager_t *mgr)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    int v = 0;
    if (mgr->station_active && mgr->station &&
        wifi_station_is_connected(mgr->station)) {
        v = wifi_station_get_channel(mgr->station);
    }
    xSemaphoreGive(mgr->mutex);
    return v;
}

void wifi_manager_get_mac_address(wifi_manager_t *mgr, char *out, size_t len)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    if (mgr->mac_address[0] == '\0') {
        uint8_t mac[6];
        if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
            snprintf(mgr->mac_address, sizeof(mgr->mac_address),
                     "%02X:%02X:%02X:%02X:%02X:%02X",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }
    }
    strncpy(out, mgr->mac_address, len - 1);
    out[len - 1] = '\0';
    xSemaphoreGive(mgr->mutex);
}

/* ======================================================================
 * Config AP mode
 * ====================================================================== */

void wifi_manager_start_config_ap(wifi_manager_t *mgr)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);

    if (!mgr->initialized) {
        ESP_LOGE(TAG, "Not initialized");
        xSemaphoreGive(mgr->mutex);
        return;
    }
    if (mgr->config_mode_active) {
        ESP_LOGW(TAG, "Config AP already active");
        xSemaphoreGive(mgr->mutex);
        return;
    }

    if (mgr->station_active) {
        ESP_LOGI(TAG, "Stopping station before starting config AP");
        wifi_station_stop(mgr->station);
        mgr->station_active = false;
        xSemaphoreGive(mgr->mutex);
        wifi_manager_notify_event(mgr, WIFI_MANAGER_EVENT_DISCONNECTED, "");
        xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    }

    ESP_LOGI(TAG, "Starting config AP");

    wifi_config_ap_set_ssid_prefix(mgr->config_ap, mgr->config.ssid_prefix);
    wifi_config_ap_set_language(mgr->config_ap, mgr->config.language);

    s_cb_ctx.mgr = mgr;
    wifi_config_ap_on_exit_requested(mgr->config_ap,
                                     on_config_exit_bridge, &s_cb_ctx);

    wifi_config_ap_start(mgr->config_ap);
    mgr->config_mode_active = true;

    xSemaphoreGive(mgr->mutex);
    wifi_manager_notify_event(mgr, WIFI_MANAGER_EVENT_CONFIG_MODE_ENTER, "");
}

void wifi_manager_stop_config_ap(wifi_manager_t *mgr)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);

    if (!mgr->config_mode_active) {
        xSemaphoreGive(mgr->mutex);
        return;
    }

    ESP_LOGI(TAG, "Stopping config AP");
    wifi_config_ap_stop(mgr->config_ap);
    mgr->config_mode_active = false;

    xSemaphoreGive(mgr->mutex);
    wifi_manager_notify_event(mgr, WIFI_MANAGER_EVENT_CONFIG_MODE_EXIT, "");
}

bool wifi_manager_is_config_mode(const wifi_manager_t *mgr)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    bool v = mgr->config_mode_active;
    xSemaphoreGive(mgr->mutex);
    return v;
}

void wifi_manager_get_ap_ssid(const wifi_manager_t *mgr, char *out, size_t len)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    if (mgr->config_mode_active && mgr->config_ap) {
        wifi_config_ap_get_ssid(mgr->config_ap, out, len);
    } else {
        out[0] = '\0';
    }
    xSemaphoreGive(mgr->mutex);
}

const char *wifi_manager_get_ap_web_url(const wifi_manager_t *mgr)
{
    if (!mgr->config_mode_active || !mgr->config_ap) return "";
    return wifi_config_ap_get_web_url();
}

/* ======================================================================
 * Power
 * ====================================================================== */

void wifi_manager_set_power_save_level(wifi_manager_t *mgr,
                                       wifi_power_save_level_t level)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    if (mgr->station_active && mgr->station) {
        wifi_station_set_power_save_level(mgr->station, level);
    }
    xSemaphoreGive(mgr->mutex);
}

/* ======================================================================
 * Event callback
 * ====================================================================== */

void wifi_manager_set_event_callback(wifi_manager_t *mgr,
                                     wifi_manager_event_cb_t cb, void *ctx)
{
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    mgr->event_callback     = cb;
    mgr->event_callback_ctx = ctx;
    xSemaphoreGive(mgr->mutex);
}

/* ---------- private ---------- */

static void wifi_manager_notify_event(wifi_manager_t *mgr,
                                      wifi_manager_event_t event,
                                      const char *data)
{
    /* Copy callback under lock, invoke without lock to avoid deadlock */
    xSemaphoreTake(mgr->mutex, portMAX_DELAY);
    wifi_manager_event_cb_t cb  = mgr->event_callback;
    void                   *ctx = mgr->event_callback_ctx;
    xSemaphoreGive(mgr->mutex);

    if (cb) {
        cb(event, data, ctx);
    }
}
