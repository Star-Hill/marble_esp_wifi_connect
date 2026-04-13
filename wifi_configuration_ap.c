#include "wifi_configuration_ap.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <esp_err.h>
#include <esp_event.h>
#include <esp_wifi.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <lwip/ip_addr.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <cJSON.h>
#if !CONFIG_IDF_TARGET_ESP32P4
#include <esp_smartconfig.h>
#endif

#include "ssid_manager.h"
#include "sdkconfig.h"

#define TAG              "WifiConfigurationAp"
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

/* Embedded HTML pages */
extern const char index_html_start[] asm("_binary_wifi_configuration_html_start");
extern const char done_html_start[]  asm("_binary_wifi_configuration_done_html_start");

/* ---------- forward declarations ---------- */
static void ap_start_access_point(wifi_configuration_ap_t *ap);
static void ap_start_web_server(wifi_configuration_ap_t *ap);
static void ap_wifi_event_handler(void *arg, esp_event_base_t base,
                                  int32_t id, void *data);
static void ap_ip_event_handler(void *arg, esp_event_base_t base,
                                int32_t id, void *data);
static void ap_scan_timer_cb(void *arg);
static void exit_config_task(void *ctx);

#if !CONFIG_IDF_TARGET_ESP32P4
static void ap_smartconfig_event_handler(void *arg, esp_event_base_t base,
                                         int32_t id, void *data);
static void smartconfig_exit_task(void *ctx);
#endif

/* ======================================================================
 * HTTP handler context helper
 * ====================================================================== */
typedef struct {
    wifi_configuration_ap_t *ap;
} ap_ctx_t;

/* ======================================================================
 * HTTP handlers (static, named functions – replacing C++ lambdas)
 * ====================================================================== */

static esp_err_t handler_index_html(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, index_html_start, strlen(index_html_start));
    return ESP_OK;
}

static esp_err_t handler_done_html(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, done_html_start, strlen(done_html_start));
    return ESP_OK;
}

static esp_err_t handler_saved_list(httpd_req_t *req)
{
    int count = 0;
    const ssid_item_t *list = ssid_manager_get_list(
        ssid_manager_get_instance(), &count);

    /* Build JSON array */
    char *json = (char *)malloc(count * 40 + 8);
    if (!json) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    int pos = 0;
    pos += sprintf(json + pos, "[");
    for (int i = 0; i < count; i++) {
        pos += snprintf(json + pos, 36, "\"%s\"", list[i].ssid);
        if (i < count - 1) {
            json[pos++] = ',';
        }
    }
    json[pos++] = ']';
    json[pos]   = '\0';

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return ESP_OK;
}

static esp_err_t handler_saved_set_default(httpd_req_t *req)
{
    int index = -1;
    const char *pos = strstr(req->uri, "?index=");
    if (pos) {
        sscanf(pos + 7, "%d", &index);
        ESP_LOGI(TAG, "Set default item %d", index);
        ssid_manager_set_default_ssid(ssid_manager_get_instance(), index);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, "{}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t handler_saved_delete(httpd_req_t *req)
{
    int index = -1;
    const char *pos = strstr(req->uri, "?index=");
    if (pos) {
        sscanf(pos + 7, "%d", &index);
        ESP_LOGI(TAG, "Delete saved list item %d", index);
        ssid_manager_remove_ssid(ssid_manager_get_instance(), index);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, "{}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t handler_scan(httpd_req_t *req)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)req->user_ctx;

    bool support_5g = false;
#ifdef CONFIG_SOC_WIFI_SUPPORT_5G
    support_5g = true;
#endif

    xSemaphoreTake(self->mutex, portMAX_DELAY);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr_chunk(req, "{\"support_5g\":");
    httpd_resp_sendstr_chunk(req, support_5g ? "true" : "false");
    httpd_resp_sendstr_chunk(req, ",\"aps\":[");

    for (int i = 0; i < (int)self->ap_record_count; i++) {
        ESP_LOGI(TAG, "SSID: %s, RSSI: %d, Authmode: %d",
                 (char *)self->ap_records[i].ssid,
                 self->ap_records[i].rssi,
                 self->ap_records[i].authmode);
        char buf[128];
        snprintf(buf, sizeof(buf), "{\"ssid\":\"%s\",\"rssi\":%d,\"authmode\":%d}",
                 (char *)self->ap_records[i].ssid,
                 self->ap_records[i].rssi,
                 self->ap_records[i].authmode);
        httpd_resp_sendstr_chunk(req, buf);
        if (i < (int)self->ap_record_count - 1) {
            httpd_resp_sendstr_chunk(req, ",");
        }
    }
    httpd_resp_sendstr_chunk(req, "]}");
    httpd_resp_sendstr_chunk(req, NULL);

    xSemaphoreGive(self->mutex);
    return ESP_OK;
}

static esp_err_t handler_submit(httpd_req_t *req)
{
    size_t buf_len = req->content_len;
    if (buf_len > 1024) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Payload too large");
        return ESP_FAIL;
    }

    char *buf = (char *)malloc(buf_len + 1);
    if (!buf) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    int ret = httpd_req_recv(req, buf, buf_len);
    if (ret <= 0) {
        free(buf);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            httpd_resp_send_408(req);
        } else {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive");
        }
        return ESP_FAIL;
    }
    buf[ret] = '\0';

    cJSON *json = cJSON_Parse(buf);
    free(buf);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *ssid_item = cJSON_GetObjectItemCaseSensitive(json, "ssid");
    cJSON *pwd_item  = cJSON_GetObjectItemCaseSensitive(json, "password");

    if (!cJSON_IsString(ssid_item) || !ssid_item->valuestring ||
        strlen(ssid_item->valuestring) >= 33) {
        cJSON_Delete(json);
        httpd_resp_send(req,
            "{\"success\":false,\"error\":\"Invalid SSID\"}",
            HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    const char *ssid = ssid_item->valuestring;
    const char *pwd  = "";
    if (cJSON_IsString(pwd_item) && pwd_item->valuestring &&
        strlen(pwd_item->valuestring) < 65) {
        pwd = pwd_item->valuestring;
    }

    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)req->user_ctx;
    if (!wifi_config_ap_connect_to_wifi(self, ssid, pwd)) {
        cJSON_Delete(json);
        httpd_resp_send(req,
            "{\"success\":false,\"error\":\"Failed to connect to the Access Point\"}",
            HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    wifi_config_ap_save(self, ssid, pwd);
    cJSON_Delete(json);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t handler_exit(httpd_req_t *req)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)req->user_ctx;

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);

    ESP_LOGI(TAG, "Exiting config mode...");
    xTaskCreate(exit_config_task, "exit_config_task", 4096, self, 5, NULL);
    return ESP_OK;
}

static esp_err_t handler_captive_portal(httpd_req_t *req)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)req->user_ctx;
    char url[128];
    snprintf(url, sizeof(url), "%s/?lang=%s&_=%lld",
             wifi_config_ap_get_web_url(),
             self->language,
             (long long)esp_timer_get_time());

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", url);
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handler_advanced_config(httpd_req_t *req)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)req->user_ctx;

    cJSON *json = cJSON_CreateObject();
    if (!json) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    if (self->ota_url[0] != '\0') {
        cJSON_AddStringToObject(json, "ota_url", self->ota_url);
    }
    cJSON_AddNumberToObject(json, "max_tx_power",  self->max_tx_power);
    cJSON_AddBoolToObject(json, "remember_bssid",  self->remember_bssid);
    cJSON_AddBoolToObject(json, "sleep_mode",      self->sleep_mode);

    char *json_str = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!json_str) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, json_str, strlen(json_str));
    free(json_str);
    return ESP_OK;
}

static esp_err_t handler_advanced_submit(httpd_req_t *req)
{
    size_t buf_len = req->content_len;
    if (buf_len > 1024) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Payload too large");
        return ESP_FAIL;
    }

    char *buf = (char *)malloc(buf_len + 1);
    if (!buf) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    int ret = httpd_req_recv(req, buf, buf_len);
    if (ret <= 0) {
        free(buf);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            httpd_resp_send_408(req);
        } else {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive");
        }
        return ESP_FAIL;
    }
    buf[ret] = '\0';

    cJSON *json = cJSON_Parse(buf);
    free(buf);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)req->user_ctx;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open("wifi", NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        cJSON_Delete(json);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    cJSON *ota_url = cJSON_GetObjectItem(json, "ota_url");
    if (cJSON_IsString(ota_url) && ota_url->valuestring) {
        strncpy(self->ota_url, ota_url->valuestring, sizeof(self->ota_url) - 1);
        self->ota_url[sizeof(self->ota_url) - 1] = '\0';
        nvs_set_str(nvs, "ota_url", self->ota_url);
    }

    cJSON *max_tx_power = cJSON_GetObjectItem(json, "max_tx_power");
    if (cJSON_IsNumber(max_tx_power)) {
        self->max_tx_power = (int8_t)max_tx_power->valueint;
        err = esp_wifi_set_max_tx_power(self->max_tx_power);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set WiFi power: %d", err);
            nvs_close(nvs);
            cJSON_Delete(json);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        nvs_set_i8(nvs, "max_tx_power", self->max_tx_power);
    }

    cJSON *remember_bssid = cJSON_GetObjectItem(json, "remember_bssid");
    if (cJSON_IsBool(remember_bssid)) {
        self->remember_bssid = cJSON_IsTrue(remember_bssid);
        nvs_set_u8(nvs, "remember_bssid", self->remember_bssid ? 1 : 0);
    }

    cJSON *sleep_mode = cJSON_GetObjectItem(json, "sleep_mode");
    if (cJSON_IsBool(sleep_mode)) {
        self->sleep_mode = cJSON_IsTrue(sleep_mode);
        nvs_set_u8(nvs, "sleep_mode", self->sleep_mode ? 1 : 0);
    }

    err = nvs_commit(nvs);
    nvs_close(nvs);
    cJSON_Delete(json);

    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "Failed to save configuration");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Saved settings: ota_url=%s, max_tx_power=%d, "
             "remember_bssid=%d, sleep_mode=%d",
             self->ota_url, self->max_tx_power,
             self->remember_bssid, self->sleep_mode);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ======================================================================
 * Tasks
 * ====================================================================== */

static void exit_config_task(void *ctx)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)ctx;
    vTaskDelay(pdMS_TO_TICKS(200));
    if (self->on_exit_requested) {
        self->on_exit_requested(self->on_exit_requested_ctx);
    }
    vTaskDelete(NULL);
}

#if !CONFIG_IDF_TARGET_ESP32P4
static void smartconfig_exit_task(void *ctx)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)ctx;
    ESP_LOGI(TAG, "Exiting config mode in 1 second");
    vTaskDelay(pdMS_TO_TICKS(1000));
    if (self->on_exit_requested) {
        self->on_exit_requested(self->on_exit_requested_ctx);
    }
    vTaskDelete(NULL);
}
#endif

/* ======================================================================
 * Private helpers
 * ====================================================================== */

static void ap_scan_timer_cb(void *arg)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)arg;
    if (!self->is_connecting) {
        esp_wifi_scan_start(NULL, false);
    }
}

static void ap_start_access_point(wifi_configuration_ap_t *ap)
{
    ap->ap_netif = esp_netif_create_default_wifi_ap();

    esp_netif_ip_info_t ip_info;
    IP4_ADDR(&ip_info.ip,      192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw,      192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(ap->ap_netif);
    esp_netif_set_ip_info(ap->ap_netif, &ip_info);
    esp_netif_dhcps_start(ap->ap_netif);

    ap->dns_server = dns_server_create();
    dns_server_start(ap->dns_server, ip_info.gw);

    char ssid[32];
    wifi_config_ap_get_ssid(ap, ssid, sizeof(ssid));

    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));
    strncpy((char *)wifi_cfg.ap.ssid, ssid, sizeof(wifi_cfg.ap.ssid) - 1);
    wifi_cfg.ap.ssid_len       = (uint8_t)strlen(ssid);
    wifi_cfg.ap.max_connection = 4;
    wifi_cfg.ap.authmode       = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());

#ifdef CONFIG_SOC_WIFI_SUPPORT_5G
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
#else
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_2G_ONLY));
#endif

    ESP_LOGI(TAG, "Access Point started with SSID %s", ssid);

    /* Load advanced settings from NVS */
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        size_t sz = sizeof(ap->ota_url);
        nvs_get_str(nvs, "ota_url", ap->ota_url, &sz);

        esp_err_t err = nvs_get_i8(nvs, "max_tx_power", &ap->max_tx_power);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "WiFi max tx power from NVS: %d", ap->max_tx_power);
            ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(ap->max_tx_power));
        } else {
            esp_wifi_get_max_tx_power(&ap->max_tx_power);
        }

        uint8_t tmp = 0;
        if (nvs_get_u8(nvs, "remember_bssid", &tmp) == ESP_OK) {
            ap->remember_bssid = (tmp != 0);
        }
        tmp = 0;
        if (nvs_get_u8(nvs, "sleep_mode", &tmp) == ESP_OK) {
            ap->sleep_mode = (tmp != 0);
        } else {
            ap->sleep_mode = true;
        }

        nvs_close(nvs);
    }
}

static void ap_start_web_server(wifi_configuration_ap_t *ap)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers  = 24;
    cfg.uri_match_fn      = httpd_uri_match_wildcard;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;
    ESP_ERROR_CHECK(httpd_start(&ap->server, &cfg));

    /* GET / */
    httpd_uri_t uri_index = {
        .uri = "/", .method = HTTP_GET,
        .handler = handler_index_html, .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_index));

    /* GET /saved/list */
    httpd_uri_t uri_saved_list = {
        .uri = "/saved/list", .method = HTTP_GET,
        .handler = handler_saved_list, .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_saved_list));

    /* GET /saved/set_default */
    httpd_uri_t uri_set_default = {
        .uri = "/saved/set_default", .method = HTTP_GET,
        .handler = handler_saved_set_default, .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_set_default));

    /* GET /saved/delete */
    httpd_uri_t uri_saved_delete = {
        .uri = "/saved/delete", .method = HTTP_GET,
        .handler = handler_saved_delete, .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_saved_delete));

    /* GET /scan */
    httpd_uri_t uri_scan = {
        .uri = "/scan", .method = HTTP_GET,
        .handler = handler_scan, .user_ctx = ap
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_scan));

    /* POST /submit */
    httpd_uri_t uri_submit = {
        .uri = "/submit", .method = HTTP_POST,
        .handler = handler_submit, .user_ctx = ap
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_submit));

    /* GET /done.html */
    httpd_uri_t uri_done = {
        .uri = "/done.html", .method = HTTP_GET,
        .handler = handler_done_html, .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_done));

    /* POST /exit */
    httpd_uri_t uri_exit = {
        .uri = "/exit", .method = HTTP_POST,
        .handler = handler_exit, .user_ctx = ap
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_exit));

    /* GET /advanced/config */
    httpd_uri_t uri_adv_config = {
        .uri = "/advanced/config", .method = HTTP_GET,
        .handler = handler_advanced_config, .user_ctx = ap
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_adv_config));

    /* POST /advanced/submit */
    httpd_uri_t uri_adv_submit = {
        .uri = "/advanced/submit", .method = HTTP_POST,
        .handler = handler_advanced_submit, .user_ctx = ap
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_adv_submit));

    /* Captive portal redirects */
    static const char *captive_urls[] = {
        "/hotspot-detect.html",
        "/generate_204*",
        "/mobile/status.php",
        "/check_network_status.txt",
        "/ncsi.txt",
        "/fwlink/",
        "/connectivity-check.html",
        "/success.txt",
        "/portal.html",
        "/library/test/success.html",
        NULL
    };
    for (int i = 0; captive_urls[i] != NULL; i++) {
        httpd_uri_t uri_captive = {
            .uri     = captive_urls[i],
            .method  = HTTP_GET,
            .handler = handler_captive_portal,
            .user_ctx = ap
        };
        ESP_ERROR_CHECK(httpd_register_uri_handler(ap->server, &uri_captive));
    }

    ESP_LOGI(TAG, "Web server started");
}

/* ======================================================================
 * Event handlers
 * ====================================================================== */

static void ap_wifi_event_handler(void *arg, esp_event_base_t base,
                                  int32_t id, void *data)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)arg;

    if (id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *evt =
            (wifi_event_ap_staconnected_t *)data;
        ESP_LOGI(TAG, "Station " MACSTR " joined, AID=%d",
                 MAC2STR(evt->mac), evt->aid);
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *evt =
            (wifi_event_ap_stadisconnected_t *)data;
        ESP_LOGI(TAG, "Station " MACSTR " left, AID=%d",
                 MAC2STR(evt->mac), evt->aid);
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
        xEventGroupSetBits(self->event_group, WIFI_CONNECTED_BIT);
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupSetBits(self->event_group, WIFI_FAIL_BIT);
    } else if (id == WIFI_EVENT_SCAN_DONE) {
        xSemaphoreTake(self->mutex, portMAX_DELAY);

        uint16_t ap_num = 0;
        esp_wifi_scan_get_ap_num(&ap_num);

        if (self->ap_records) {
            free(self->ap_records);
        }
        self->ap_records = (wifi_ap_record_t *)malloc(
            ap_num * sizeof(wifi_ap_record_t));
        self->ap_record_count = ap_num;
        if (self->ap_records) {
            esp_wifi_scan_get_ap_records(&ap_num, self->ap_records);
        }

        xSemaphoreGive(self->mutex);

        /* Reschedule periodic scan in 10 seconds */
        esp_timer_start_once(self->scan_timer, 10 * 1000000ULL);
    }
}

static void ap_ip_event_handler(void *arg, esp_event_base_t base,
                                int32_t id, void *data)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)arg;
    if (id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP:" IPSTR, IP2STR(&evt->ip_info.ip));
        xEventGroupSetBits(self->event_group, WIFI_CONNECTED_BIT);
    }
}

#if !CONFIG_IDF_TARGET_ESP32P4
static void ap_smartconfig_event_handler(void *arg, esp_event_base_t base,
                                         int32_t id, void *data)
{
    wifi_configuration_ap_t *self = (wifi_configuration_ap_t *)arg;

    if (base == SC_EVENT) {
        switch (id) {
        case SC_EVENT_SCAN_DONE:
            ESP_LOGI(TAG, "SmartConfig scan done");
            break;
        case SC_EVENT_FOUND_CHANNEL:
            ESP_LOGI(TAG, "Found SmartConfig channel");
            break;
        case SC_EVENT_GOT_SSID_PSWD: {
            ESP_LOGI(TAG, "Got SmartConfig credentials");
            smartconfig_event_got_ssid_pswd_t *evt =
                (smartconfig_event_got_ssid_pswd_t *)data;
            char ssid[32], password[64];
            memcpy(ssid,     evt->ssid,     sizeof(evt->ssid));
            memcpy(password, evt->password, sizeof(evt->password));
            ESP_LOGI(TAG, "SmartConfig SSID: %s, Password: %s",
                     ssid, password);
            wifi_config_ap_save(self, ssid, password);
            xTaskCreate(smartconfig_exit_task, "exit_config_task",
                        4096, self, 5, NULL);
            break;
        }
        case SC_EVENT_SEND_ACK_DONE:
            ESP_LOGI(TAG, "SmartConfig ACK sent");
            esp_smartconfig_stop();
            break;
        }
    }
}
#endif /* !CONFIG_IDF_TARGET_ESP32P4 */

/* ======================================================================
 * Public API
 * ====================================================================== */

wifi_configuration_ap_t *wifi_config_ap_create(void)
{
    wifi_configuration_ap_t *ap = (wifi_configuration_ap_t *)
        calloc(1, sizeof(wifi_configuration_ap_t));
    if (!ap) return NULL;

    ap->mutex       = xSemaphoreCreateMutex();
    ap->event_group = xEventGroupCreate();
    strncpy(ap->language, "zh-CN", sizeof(ap->language) - 1);
    ap->sleep_mode = false;
    return ap;
}

void wifi_config_ap_destroy(wifi_configuration_ap_t *ap)
{
    if (!ap) return;
    wifi_config_ap_stop(ap);
    if (ap->mutex)       { vSemaphoreDelete(ap->mutex); }
    if (ap->event_group) { vEventGroupDelete(ap->event_group); }
    free(ap);
}

void wifi_config_ap_set_ssid_prefix(wifi_configuration_ap_t *ap, const char *prefix)
{
    strncpy(ap->ssid_prefix, prefix, sizeof(ap->ssid_prefix) - 1);
    ap->ssid_prefix[sizeof(ap->ssid_prefix) - 1] = '\0';
}

void wifi_config_ap_set_language(wifi_configuration_ap_t *ap, const char *language)
{
    strncpy(ap->language, language, sizeof(ap->language) - 1);
    ap->language[sizeof(ap->language) - 1] = '\0';
}

void wifi_config_ap_on_exit_requested(wifi_configuration_ap_t *ap,
                                      wifi_config_ap_exit_cb_t cb, void *ctx)
{
    ap->on_exit_requested     = cb;
    ap->on_exit_requested_ctx = ctx;
}

void wifi_config_ap_start(wifi_configuration_ap_t *ap)
{
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID,
        ap_wifi_event_handler, ap, &ap->instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP,
        ap_ip_event_handler, ap, &ap->instance_got_ip));

    ap_start_access_point(ap);
    ap_start_web_server(ap);

    esp_wifi_scan_start(NULL, false);

    esp_timer_create_args_t timer_args = {
        .callback        = ap_scan_timer_cb,
        .arg             = ap,
        .dispatch_method = ESP_TIMER_TASK,
        .name            = "wifi_scan_timer",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &ap->scan_timer));
}

void wifi_config_ap_stop(wifi_configuration_ap_t *ap)
{
    if (!ap) return;

#if !CONFIG_IDF_TARGET_ESP32P4
    if (ap->sc_event_instance) {
        esp_event_handler_instance_unregister(SC_EVENT, ESP_EVENT_ANY_ID,
                                              ap->sc_event_instance);
        ap->sc_event_instance = NULL;
    }
    esp_smartconfig_stop();
#endif

    if (ap->scan_timer) {
        esp_timer_stop(ap->scan_timer);
        esp_timer_delete(ap->scan_timer);
        ap->scan_timer = NULL;
    }

    if (ap->server) {
        httpd_stop(ap->server);
        ap->server = NULL;
    }

    if (ap->dns_server) {
        dns_server_stop(ap->dns_server);
        dns_server_destroy(ap->dns_server);
        ap->dns_server = NULL;
    }

    if (ap->instance_any_id) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              ap->instance_any_id);
        ap->instance_any_id = NULL;
    }
    if (ap->instance_got_ip) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              ap->instance_got_ip);
        ap->instance_got_ip = NULL;
    }

    esp_wifi_stop();

    if (ap->ap_netif) {
        esp_netif_destroy_default_wifi(ap->ap_netif);
        ap->ap_netif = NULL;
    }

    if (ap->ap_records) {
        free(ap->ap_records);
        ap->ap_records      = NULL;
        ap->ap_record_count = 0;
    }

    ESP_LOGI(TAG, "Wifi configuration AP stopped");
}

bool wifi_config_ap_connect_to_wifi(wifi_configuration_ap_t *ap,
                                    const char *ssid, const char *password)
{
    if (!ssid || ssid[0] == '\0') {
        ESP_LOGE(TAG, "SSID cannot be empty");
        return false;
    }
    if (strlen(ssid) > 32) {
        ESP_LOGE(TAG, "SSID too long");
        return false;
    }
    if (strlen(password) > 64) {
        ESP_LOGE(TAG, "Password too long");
        return false;
    }

    ap->is_connecting = true;
    esp_wifi_scan_stop();
    xEventGroupClearBits(ap->event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));
    strlcpy((char *)wifi_cfg.sta.ssid,     ssid,     32);
    strlcpy((char *)wifi_cfg.sta.password, password, 64);
    wifi_cfg.sta.scan_method      = WIFI_ALL_CHANNEL_SCAN;
    wifi_cfg.sta.failure_retry_cnt = 1;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));

    esp_err_t ret = esp_wifi_connect();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to connect to WiFi: %d", ret);
        ap->is_connecting = false;
        return false;
    }
    ESP_LOGI(TAG, "Connecting to WiFi %s", ssid);

#ifdef CONFIG_SOC_WIFI_SUPPORT_5G
    const int timeout_ms = 25000;
#else
    const int timeout_ms = 10000;
#endif

    EventBits_t bits = xEventGroupWaitBits(
        ap->event_group,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdTRUE, pdFALSE,
        pdMS_TO_TICKS(timeout_ms));

    ap->is_connecting = false;

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Connected to WiFi %s", ssid);
        esp_wifi_disconnect();
        return true;
    }

    ESP_LOGE(TAG, "Failed to connect to WiFi %s", ssid);
    return false;
}

void wifi_config_ap_save(wifi_configuration_ap_t *ap,
                         const char *ssid, const char *password)
{
    ESP_LOGI(TAG, "Save SSID %s", ssid);
    ssid_manager_add_ssid(ssid_manager_get_instance(), ssid, password);
}

void wifi_config_ap_get_ssid(wifi_configuration_ap_t *ap,
                             char *out_ssid, size_t len)
{
    uint8_t mac[6];
#if CONFIG_IDF_TARGET_ESP32P4
    esp_wifi_get_mac(WIFI_IF_AP, mac);
#else
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
#endif
    snprintf(out_ssid, len, "%s-%02X%02X", ap->ssid_prefix, mac[4], mac[5]);
}

const char *wifi_config_ap_get_web_url(void)
{
    return "http://192.168.4.1";
}

#if !CONFIG_IDF_TARGET_ESP32P4
void wifi_config_ap_start_smartconfig(wifi_configuration_ap_t *ap)
{
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        SC_EVENT, ESP_EVENT_ANY_ID,
        ap_smartconfig_event_handler, ap, &ap->sc_event_instance));

    smartconfig_start_config_t cfg = SMARTCONFIG_START_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_smartconfig_start(&cfg));
    ESP_LOGI(TAG, "SmartConfig started");
}
#endif
