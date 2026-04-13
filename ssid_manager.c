#include "ssid_manager.h"

#include <string.h>
#include <stdlib.h>
#include <esp_log.h>
#include <nvs_flash.h>
#include <nvs.h>

#define TAG          "SsidManager"
#define NVS_NAMESPACE "wifi"

/* ---------- private helpers ---------- */

static void ssid_manager_load_from_nvs(ssid_manager_t *mgr)
{
    mgr->count = 0;

    nvs_handle_t handle;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "NVS namespace '%s' doesn't exist", NVS_NAMESPACE);
        return;
    }

    for (int i = 0; i < MAX_WIFI_SSID_COUNT; i++) {
        char ssid_key[16];
        char pwd_key[16];

        if (i == 0) {
            snprintf(ssid_key, sizeof(ssid_key), "ssid");
            snprintf(pwd_key,  sizeof(pwd_key),  "password");
        } else {
            snprintf(ssid_key, sizeof(ssid_key), "ssid%d", i);
            snprintf(pwd_key,  sizeof(pwd_key),  "password%d", i);
        }

        char ssid[33] = {0};
        char pwd[65]  = {0};
        size_t ssid_len = sizeof(ssid);
        size_t pwd_len  = sizeof(pwd);

        if (nvs_get_str(handle, ssid_key, ssid, &ssid_len) != ESP_OK) {
            continue;
        }
        if (nvs_get_str(handle, pwd_key, pwd, &pwd_len) != ESP_OK) {
            continue;
        }

        strncpy(mgr->list[mgr->count].ssid,     ssid, 32);
        strncpy(mgr->list[mgr->count].password, pwd,  64);
        mgr->list[mgr->count].ssid[32]     = '\0';
        mgr->list[mgr->count].password[64] = '\0';
        mgr->count++;
    }

    nvs_close(handle);
}

static void ssid_manager_save_to_nvs(const ssid_manager_t *mgr)
{
    nvs_handle_t handle;
    ESP_ERROR_CHECK(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle));

    for (int i = 0; i < MAX_WIFI_SSID_COUNT; i++) {
        char ssid_key[16];
        char pwd_key[16];

        if (i == 0) {
            snprintf(ssid_key, sizeof(ssid_key), "ssid");
            snprintf(pwd_key,  sizeof(pwd_key),  "password");
        } else {
            snprintf(ssid_key, sizeof(ssid_key), "ssid%d", i);
            snprintf(pwd_key,  sizeof(pwd_key),  "password%d", i);
        }

        if (i < mgr->count) {
            nvs_set_str(handle, ssid_key, mgr->list[i].ssid);
            nvs_set_str(handle, pwd_key,  mgr->list[i].password);
        } else {
            nvs_erase_key(handle, ssid_key);
            nvs_erase_key(handle, pwd_key);
        }
    }

    nvs_commit(handle);
    nvs_close(handle);
}

/* ---------- public API ---------- */

ssid_manager_t *ssid_manager_get_instance(void)
{
    static ssid_manager_t s_instance;
    static bool s_loaded = false;

    if (!s_loaded) {
        memset(&s_instance, 0, sizeof(s_instance));
        ssid_manager_load_from_nvs(&s_instance);
        s_loaded = true;
    }
    return &s_instance;
}

void ssid_manager_add_ssid(ssid_manager_t *mgr, const char *ssid, const char *password)
{
    /* If SSID already exists, just update the password */
    for (int i = 0; i < mgr->count; i++) {
        ESP_LOGI(TAG, "compare [%s:%d] [%s:%d]",
                 mgr->list[i].ssid, (int)strlen(mgr->list[i].ssid),
                 ssid, (int)strlen(ssid));
        if (strcmp(mgr->list[i].ssid, ssid) == 0) {
            ESP_LOGW(TAG, "SSID %s already exists, overwrite it", ssid);
            strncpy(mgr->list[i].password, password, 64);
            mgr->list[i].password[64] = '\0';
            ssid_manager_save_to_nvs(mgr);
            return;
        }
    }

    /* List full: remove the last (oldest) entry */
    if (mgr->count >= MAX_WIFI_SSID_COUNT) {
        ESP_LOGW(TAG, "SSID list is full, pop one");
        mgr->count--;
    }

    /* Shift all entries one position to the right */
    for (int i = mgr->count; i > 0; i--) {
        mgr->list[i] = mgr->list[i - 1];
    }

    /* Insert new entry at front */
    strncpy(mgr->list[0].ssid,     ssid,     32);
    strncpy(mgr->list[0].password, password, 64);
    mgr->list[0].ssid[32]     = '\0';
    mgr->list[0].password[64] = '\0';
    mgr->count++;

    ssid_manager_save_to_nvs(mgr);
}

void ssid_manager_remove_ssid(ssid_manager_t *mgr, int index)
{
    if (index < 0 || index >= mgr->count) {
        ESP_LOGW(TAG, "Invalid index %d", index);
        return;
    }

    for (int i = index; i < mgr->count - 1; i++) {
        mgr->list[i] = mgr->list[i + 1];
    }
    mgr->count--;

    ssid_manager_save_to_nvs(mgr);
}

void ssid_manager_set_default_ssid(ssid_manager_t *mgr, int index)
{
    if (index < 0 || index >= mgr->count) {
        ESP_LOGW(TAG, "Invalid index %d", index);
        return;
    }

    ssid_item_t item = mgr->list[index];

    for (int i = index; i > 0; i--) {
        mgr->list[i] = mgr->list[i - 1];
    }
    mgr->list[0] = item;

    ssid_manager_save_to_nvs(mgr);
}

void ssid_manager_clear(ssid_manager_t *mgr)
{
    mgr->count = 0;
    ssid_manager_save_to_nvs(mgr);
}

const ssid_item_t *ssid_manager_get_list(const ssid_manager_t *mgr, int *out_count)
{
    if (out_count) {
        *out_count = mgr->count;
    }
    return mgr->list;
}
