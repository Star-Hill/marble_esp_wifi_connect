#ifndef WIFI_CONFIGURATION_AP_H
#define WIFI_CONFIGURATION_AP_H

#include <stdint.h>
#include <stdbool.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <esp_http_server.h>
#include <esp_event.h>
#include <esp_timer.h>
#include <esp_netif.h>
#include <esp_wifi_types_generic.h>

#include "dns_server.h"
#include "sdkconfig.h"

typedef void (*wifi_config_ap_exit_cb_t)(void *ctx);

typedef struct {
    SemaphoreHandle_t mutex;
    dns_server_t     *dns_server;
    httpd_handle_t    server;
    EventGroupHandle_t event_group;

    char ssid_prefix[32];
    char language[16];

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    esp_timer_handle_t scan_timer;
    bool is_connecting;
    esp_netif_t *ap_netif;

    /* Scanned AP list (dynamic, protected by mutex) */
    wifi_ap_record_t *ap_records;
    uint16_t          ap_record_count;

    /* Advanced settings (NVS) */
    char   ota_url[256];
    int8_t max_tx_power;
    bool   remember_bssid;
    bool   sleep_mode;

    /* Exit callback */
    wifi_config_ap_exit_cb_t on_exit_requested;
    void                    *on_exit_requested_ctx;

#if !CONFIG_IDF_TARGET_ESP32P4
    esp_event_handler_instance_t sc_event_instance;
#endif
} wifi_configuration_ap_t;

wifi_configuration_ap_t *wifi_config_ap_create(void);
void wifi_config_ap_destroy(wifi_configuration_ap_t *ap);

void wifi_config_ap_set_ssid_prefix(wifi_configuration_ap_t *ap, const char *prefix);
void wifi_config_ap_set_language(wifi_configuration_ap_t *ap, const char *language);
void wifi_config_ap_on_exit_requested(wifi_configuration_ap_t *ap,
                                      wifi_config_ap_exit_cb_t cb, void *ctx);

void wifi_config_ap_start(wifi_configuration_ap_t *ap);
void wifi_config_ap_stop(wifi_configuration_ap_t *ap);

bool wifi_config_ap_connect_to_wifi(wifi_configuration_ap_t *ap,
                                    const char *ssid, const char *password);
void wifi_config_ap_save(wifi_configuration_ap_t *ap,
                         const char *ssid, const char *password);

/* Returns SSID string (written into out_ssid, len >= 32) */
void wifi_config_ap_get_ssid(wifi_configuration_ap_t *ap, char *out_ssid, size_t len);
/* Returns web server URL string */
const char *wifi_config_ap_get_web_url(void);

#if !CONFIG_IDF_TARGET_ESP32P4
void wifi_config_ap_start_smartconfig(wifi_configuration_ap_t *ap);
#endif

#endif /* WIFI_CONFIGURATION_AP_H */
