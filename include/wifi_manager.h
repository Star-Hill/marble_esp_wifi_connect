#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include <stdint.h>
#include <stdbool.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "wifi_station.h"
#include "wifi_configuration_ap.h"

/*
 * WiFi Manager - Unified WiFi connection management (C version)
 *
 * Thread Safety:
 *   All public functions are protected by an internal mutex.
 *   Event callback is invoked without holding the mutex to avoid deadlock.
 *
 * Usage:
 *   wifi_manager_t *mgr = wifi_manager_get_instance();
 *   wifi_manager_config_t cfg = WIFI_MANAGER_CONFIG_DEFAULT();
 *   wifi_manager_initialize(mgr, &cfg);
 *   wifi_manager_set_event_callback(mgr, my_cb, NULL);
 *   wifi_manager_start_station(mgr);
 */

typedef enum {
    WIFI_MANAGER_EVENT_SCANNING,          /* Started scanning  */
    WIFI_MANAGER_EVENT_CONNECTING,        /* Connecting (data = target SSID) */
    WIFI_MANAGER_EVENT_CONNECTED,         /* Connected (data = SSID) */
    WIFI_MANAGER_EVENT_DISCONNECTED,      /* Disconnected (data = reason code string) */
    WIFI_MANAGER_EVENT_CONFIG_MODE_ENTER, /* Entered AP config mode */
    WIFI_MANAGER_EVENT_CONFIG_MODE_EXIT,  /* Exited AP config mode */
} wifi_manager_event_t;

typedef void (*wifi_manager_event_cb_t)(wifi_manager_event_t event,
                                        const char *data, void *ctx);

typedef struct {
    char ssid_prefix[32];           /* AP mode SSID prefix   */
    char language[16];              /* Web UI language code  */
    int  station_scan_min_interval_seconds; /* Default 10  */
    int  station_scan_max_interval_seconds; /* Default 300 */
} wifi_manager_config_t;

#define WIFI_MANAGER_CONFIG_DEFAULT() { \
    .ssid_prefix = "ESP32",             \
    .language    = "zh-CN",             \
    .station_scan_min_interval_seconds = 10,  \
    .station_scan_max_interval_seconds = 300, \
}

typedef struct {
    wifi_manager_config_t    config;
    wifi_station_t          *station;
    wifi_configuration_ap_t *config_ap;

    SemaphoreHandle_t mutex;
    bool initialized;
    bool station_active;
    bool config_mode_active;

    wifi_manager_event_cb_t event_callback;
    void                   *event_callback_ctx;

    char mac_address[18]; /* XX:XX:XX:XX:XX:XX\0 */
} wifi_manager_t;

/* Singleton accessor */
wifi_manager_t *wifi_manager_get_instance(void);

/* Lifecycle */
bool wifi_manager_initialize(wifi_manager_t *mgr, const wifi_manager_config_t *config);
bool wifi_manager_is_initialized(const wifi_manager_t *mgr);

/* Station mode */
void wifi_manager_start_station(wifi_manager_t *mgr);
void wifi_manager_stop_station(wifi_manager_t *mgr);
bool wifi_manager_is_connected(const wifi_manager_t *mgr);
void wifi_manager_get_ssid(const wifi_manager_t *mgr, char *out, size_t len);
void wifi_manager_get_ip_address(const wifi_manager_t *mgr, char *out, size_t len);
int  wifi_manager_get_rssi(const wifi_manager_t *mgr);
int  wifi_manager_get_channel(const wifi_manager_t *mgr);
void wifi_manager_get_mac_address(wifi_manager_t *mgr, char *out, size_t len);

/* Config AP mode */
void wifi_manager_start_config_ap(wifi_manager_t *mgr);
void wifi_manager_stop_config_ap(wifi_manager_t *mgr);
bool wifi_manager_is_config_mode(const wifi_manager_t *mgr);
void wifi_manager_get_ap_ssid(const wifi_manager_t *mgr, char *out, size_t len);
const char *wifi_manager_get_ap_web_url(const wifi_manager_t *mgr);

/* Power */
void wifi_manager_set_power_save_level(wifi_manager_t *mgr, wifi_power_save_level_t level);

/* Event callback */
void wifi_manager_set_event_callback(wifi_manager_t *mgr,
                                     wifi_manager_event_cb_t cb, void *ctx);

#endif /* WIFI_MANAGER_H */
