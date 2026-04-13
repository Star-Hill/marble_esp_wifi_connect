#ifndef SSID_MANAGER_H
#define SSID_MANAGER_H

#include <stdint.h>
#include <stdbool.h>

#define MAX_WIFI_SSID_COUNT 10

typedef struct {
    char ssid[33];
    char password[65];
} ssid_item_t;

typedef struct {
    ssid_item_t list[MAX_WIFI_SSID_COUNT];
    int count;
} ssid_manager_t;

/**
 * Get the singleton instance (lazy init, loads from NVS on first call).
 */
ssid_manager_t *ssid_manager_get_instance(void);

void ssid_manager_add_ssid(ssid_manager_t *mgr, const char *ssid, const char *password);
void ssid_manager_remove_ssid(ssid_manager_t *mgr, int index);
void ssid_manager_set_default_ssid(ssid_manager_t *mgr, int index);
void ssid_manager_clear(ssid_manager_t *mgr);

/**
 * Returns pointer to internal list and writes count to *out_count.
 * Caller must NOT free the returned pointer.
 */
const ssid_item_t *ssid_manager_get_list(const ssid_manager_t *mgr, int *out_count);

#endif /* SSID_MANAGER_H */
