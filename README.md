# marble_esp_wifi_connect

ESP32 WiFi 连接管理组件（纯 C 语言版本），基于 [78/esp-wifi-connect](https://github.com/78/esp-wifi-connect) 重构而来。

功能与原组件完全一致，将 C++ 实现全部转换为标准 C（`.c` / `.h`），便于在纯 C 项目中使用。

## 功能

- Station 模式连接 WiFi，支持多 SSID 管理（最多 10 条）
- 断线自动重连（最多 5 次），失败后指数退避扫描（10s → 5min）
- AP 配网模式：启动热点 + Web 服务器，通过浏览器配置 WiFi 凭据
- Captive Portal 支持（自动弹出配网页面）
- SmartConfig (ESPTouch v2) 支持（非 ESP32-P4）
- WiFi 凭据持久化存储（NVS `wifi` 命名空间）
- 线程安全（FreeRTOS mutex 保护）

## 依赖

- ESP-IDF >= 5.3

## 安装

在项目的 `idf_component.yml` 中添加：

```yaml
dependencies:
  Star-Hill__marble_esp_wifi_connect:
    git: https://github.com/Star-Hill/marble_esp_wifi_connect.git
```

或克隆到项目的 `components/` 目录：

```bash
cd components
git clone https://github.com/Star-Hill/marble_esp_wifi_connect.git
```

## 使用示例

```c
#include "wifi_manager.h"
#include "ssid_manager.h"

static void wifi_event_cb(wifi_manager_event_t event, const char *data, void *ctx)
{
    switch (event) {
    case WIFI_MANAGER_EVENT_SCANNING:
        ESP_LOGI("APP", "Scanning for networks...");
        break;
    case WIFI_MANAGER_EVENT_CONNECTING:
        ESP_LOGI("APP", "Connecting to: %s", data);
        break;
    case WIFI_MANAGER_EVENT_CONNECTED:
        ESP_LOGI("APP", "Connected: %s", data);
        break;
    case WIFI_MANAGER_EVENT_DISCONNECTED:
        ESP_LOGW("APP", "Disconnected, reason: %s", data);
        break;
    case WIFI_MANAGER_EVENT_CONFIG_MODE_ENTER:
        ESP_LOGI("APP", "Config AP started");
        break;
    case WIFI_MANAGER_EVENT_CONFIG_MODE_EXIT:
        ESP_LOGI("APP", "Config AP stopped");
        break;
    }
}

void app_main(void)
{
    wifi_manager_t *mgr = wifi_manager_get_instance();

    wifi_manager_config_t config = WIFI_MANAGER_CONFIG_DEFAULT();
    /* 可选：自定义热点前缀和语言 */
    // strncpy(config.ssid_prefix, "MyDevice", sizeof(config.ssid_prefix) - 1);
    // strncpy(config.language, "zh-CN", sizeof(config.language) - 1);

    wifi_manager_initialize(mgr, &config);
    wifi_manager_set_event_callback(mgr, wifi_event_cb, NULL);

    int ssid_count = 0;
    ssid_manager_get_list(ssid_manager_get_instance(), &ssid_count);
    if (ssid_count == 0) {
        /* 没有保存的 WiFi，进入配网模式 */
        wifi_manager_start_config_ap(mgr);
    } else {
        /* 有已保存的 WiFi，直接连接 */
        wifi_manager_start_station(mgr);
    }
}
```

## NVS 存储格式

WiFi 凭据存储在 NVS 的 `wifi` 命名空间：

| Key | 说明 |
|-----|------|
| `ssid` / `password` | 第 1 条（最高优先级） |
| `ssid1` / `password1` | 第 2 条 |
| ... | ... |
| `ssid9` / `password9` | 第 10 条 |

## C++ 与 C 对照

| 原 C++ | 本组件 C |
|--------|---------|
| `WifiManager::GetInstance()` | `wifi_manager_get_instance()` |
| `mgr.Initialize(config)` | `wifi_manager_initialize(mgr, &config)` |
| `mgr.StartStation()` | `wifi_manager_start_station(mgr)` |
| `mgr.StartConfigAp()` | `wifi_manager_start_config_ap(mgr)` |
| `mgr.IsConnected()` | `wifi_manager_is_connected(mgr)` |
| `SsidManager::GetInstance()` | `ssid_manager_get_instance()` |

## License

MIT
