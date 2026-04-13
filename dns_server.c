#include "dns_server.h"

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <esp_log.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "DnsServer"

/* ---------- forward declaration ---------- */
static void dns_server_run(dns_server_t *dns);
static void dns_server_task(void *arg);

/* ---------- public API ---------- */

dns_server_t *dns_server_create(void)
{
    dns_server_t *dns = (dns_server_t *)calloc(1, sizeof(dns_server_t));
    if (!dns) {
        ESP_LOGE(TAG, "Failed to allocate dns_server_t");
        return NULL;
    }
    dns->port = 53;
    dns->fd   = -1;
    return dns;
}

void dns_server_destroy(dns_server_t *dns)
{
    if (!dns) return;
    dns_server_stop(dns);
    free(dns);
}

void dns_server_start(dns_server_t *dns, esp_ip4_addr_t gateway)
{
    if (!dns) return;

    if (dns->running) {
        dns_server_stop(dns);
    }

    ESP_LOGI(TAG, "Starting DNS server");
    dns->gateway = gateway;

    dns->fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (dns->fd < 0) {
        ESP_LOGE(TAG, "Failed to create socket");
        return;
    }

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family      = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port        = htons(dns->port);

    if (bind(dns->fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind port %d", dns->port);
        close(dns->fd);
        dns->fd = -1;
        return;
    }

    dns->running = true;
    xTaskCreate(dns_server_task, "DnsServerTask", 4096, dns, 5, &dns->task_handle);
}

void dns_server_stop(dns_server_t *dns)
{
    if (!dns || !dns->running) return;

    ESP_LOGI(TAG, "Stopping DNS server");
    dns->running = false;

    if (dns->fd >= 0) {
        shutdown(dns->fd, SHUT_RDWR);
        close(dns->fd);
        dns->fd = -1;
    }

    if (dns->task_handle) {
        vTaskDelay(pdMS_TO_TICKS(100));
        dns->task_handle = NULL;
    }
}

/* ---------- private ---------- */

static void dns_server_task(void *arg)
{
    dns_server_t *dns = (dns_server_t *)arg;
    dns_server_run(dns);
    vTaskDelete(NULL);
}

static void dns_server_run(dns_server_t *dns)
{
    char buffer[512];

    while (dns->running) {
        struct sockaddr_in client_addr;
        socklen_t client_addr_len = sizeof(client_addr);

        int len = recvfrom(dns->fd, buffer, sizeof(buffer), 0,
                           (struct sockaddr *)&client_addr, &client_addr_len);
        if (len < 0) {
            if (!dns->running) {
                break;
            }
            ESP_LOGE(TAG, "recvfrom failed, errno=%d", errno);
            continue;
        }

        if (!dns->running) break;

        /* Minimal DNS response: redirect all queries to the gateway */
        buffer[2] |= 0x80; /* QR = Response */
        buffer[3] |= 0x80; /* RA = Recursion Available */
        buffer[7]  = 1;    /* ANCOUNT = 1 */

        /* Answer section */
        memcpy(&buffer[len], "\xc0\x0c", 2);  /* Name pointer to question */
        len += 2;
        /* Type A, Class IN, TTL 28, RDLENGTH 4 */
        memcpy(&buffer[len], "\x00\x01\x00\x01\x00\x00\x00\x1c\x00\x04", 10);
        len += 10;
        memcpy(&buffer[len], &dns->gateway.addr, 4);
        len += 4;

        ESP_LOGI(TAG, "Sending DNS response to %s", inet_ntoa(dns->gateway.addr));
        sendto(dns->fd, buffer, len, 0,
               (struct sockaddr *)&client_addr, client_addr_len);
    }

    dns->task_handle = NULL;
    ESP_LOGI(TAG, "DNS server task exiting");
}
