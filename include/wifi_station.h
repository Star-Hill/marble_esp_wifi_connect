#ifndef WIFI_STATION_H
#define WIFI_STATION_H

#include <stdint.h>
#include <stdbool.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <esp_event.h>
#include <esp_timer.h>
#include <esp_netif.h>
#include <esp_wifi_types_generic.h>

#include "ssid_manager.h"

/* Power save modes */
typedef enum {
    WIFI_POWER_SAVE_LOW_POWER,   /* WIFI_PS_MAX_MODEM */
    WIFI_POWER_SAVE_BALANCED,    /* WIFI_PS_MIN_MODEM */
    WIFI_POWER_SAVE_PERFORMANCE, /* WIFI_PS_NONE      */
} wifi_power_save_level_t;

/* Extended AP record that also carries credentials */
typedef struct {
    char ssid[33];
    char password[65];
    int  channel;
    wifi_auth_mode_t authmode;
    uint8_t bssid[6];
} wifi_ap_record_ex_t;

/* Callbacks */
typedef void (*wifi_station_scan_begin_cb_t)(void *ctx);
typedef void (*wifi_station_connect_cb_t)(const char *ssid, void *ctx);
typedef void (*wifi_station_connected_cb_t)(const char *ssid, void *ctx);
typedef void (*wifi_station_disconnected_cb_t)(int reason, void *ctx);

typedef struct {
    EventGroupHandle_t event_group;
    esp_timer_handle_t timer_handle;
    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    esp_netif_t *station_netif;

    char ssid[33];
    char password[65];
    char ip_address[16];

    int8_t  max_tx_power;
    uint8_t remember_bssid;
    int     reconnect_count;

    /* Exponential backoff scan interval (microseconds) */
    int scan_min_interval_us;
    int scan_max_interval_us;
    int scan_current_interval_us;

    /* Callbacks */
    wifi_station_scan_begin_cb_t  on_scan_begin;
    void                         *on_scan_begin_ctx;
    wifi_station_connect_cb_t     on_connect;
    void                         *on_connect_ctx;
    wifi_station_connected_cb_t   on_connected;
    void                         *on_connected_ctx;
    wifi_station_disconnected_cb_t on_disconnected;
    void                          *on_disconnected_ctx;

    /* Connect queue (filled after scan, consumed by StartConnect) */
    wifi_ap_record_ex_t connect_queue[MAX_WIFI_SSID_COUNT];
    int connect_queue_head;
    int connect_queue_count;

    bool was_connected;
} wifi_station_t;

wifi_station_t *wifi_station_create(void);
void            wifi_station_destroy(wifi_station_t *sta);

void  wifi_station_add_auth(wifi_station_t *sta, const char *ssid, const char *password);
void  wifi_station_start(wifi_station_t *sta);
void  wifi_station_stop(wifi_station_t *sta);
bool  wifi_station_is_connected(wifi_station_t *sta);
bool  wifi_station_wait_for_connected(wifi_station_t *sta, int timeout_ms);
int8_t wifi_station_get_rssi(wifi_station_t *sta);
uint8_t wifi_station_get_channel(wifi_station_t *sta);
const char *wifi_station_get_ssid(const wifi_station_t *sta);
const char *wifi_station_get_ip_address(const wifi_station_t *sta);
void  wifi_station_set_power_save_level(wifi_station_t *sta, wifi_power_save_level_t level);
void  wifi_station_set_scan_interval_range(wifi_station_t *sta,
                                           int min_interval_seconds,
                                           int max_interval_seconds);

void wifi_station_on_scan_begin(wifi_station_t *sta,
                                wifi_station_scan_begin_cb_t cb, void *ctx);
void wifi_station_on_connect(wifi_station_t *sta,
                             wifi_station_connect_cb_t cb, void *ctx);
void wifi_station_on_connected(wifi_station_t *sta,
                               wifi_station_connected_cb_t cb, void *ctx);
void wifi_station_on_disconnected(wifi_station_t *sta,
                                  wifi_station_disconnected_cb_t cb, void *ctx);

#endif /* WIFI_STATION_H */
