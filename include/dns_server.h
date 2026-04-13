#ifndef DNS_SERVER_H
#define DNS_SERVER_H

#include <stdbool.h>
#include <esp_netif_ip_addr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

typedef struct {
    int port;
    int fd;
    esp_ip4_addr_t gateway;
    volatile bool running;
    TaskHandle_t task_handle;
} dns_server_t;

dns_server_t *dns_server_create(void);
void         dns_server_destroy(dns_server_t *dns);
void         dns_server_start(dns_server_t *dns, esp_ip4_addr_t gateway);
void         dns_server_stop(dns_server_t *dns);

#endif /* DNS_SERVER_H */
