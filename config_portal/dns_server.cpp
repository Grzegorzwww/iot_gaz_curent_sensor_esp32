#include "config_portal/dns_server.hpp"

#include <cstring>

#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "CAPTIVE_DNS";

static const uint16_t DNS_PORT = 53;
static const size_t DNS_HEADER_LEN = 12;
static const size_t DNS_MAX_PACKET = 512;
static const uint32_t DNS_TTL_S = 60;
static const uint16_t QTYPE_A = 1;
static const uint16_t QTYPE_ANY = 255;
static const uint16_t QCLASS_IN = 1;

static volatile bool s_running = false;
static volatile bool s_task_alive = false;
static uint32_t s_ip = 0; // kolejnosc sieciowa

// Buduje odpowiedz na zapytanie; zwraca dlugosc odpowiedzi albo 0, gdy pakiet nalezy zignorowac.
static size_t build_response(const uint8_t *req, size_t len, uint8_t *resp, size_t resp_size)
{
    if (len < DNS_HEADER_LEN)
        return 0;

    const uint8_t flags_hi = req[2];
    const uint16_t qdcount = (req[4] << 8) | req[5];
    if ((flags_hi & 0x80) || ((flags_hi >> 3) & 0x0F) != 0 || qdcount == 0)
        return 0; // to nie zapytanie standardowe (QUERY)

    // Pierwsze pytanie: ciag etykiet zakonczony zerem + QTYPE + QCLASS.
    size_t pos = DNS_HEADER_LEN;
    while (pos < len && req[pos] != 0)
    {
        if (req[pos] & 0xC0)
            return 0; // kompresja w pytaniu - nieobslugiwana
        pos += req[pos] + 1;
    }
    pos += 1; // koncowe zero
    if (pos + 4 > len)
        return 0;
    const uint16_t qtype = (req[pos] << 8) | req[pos + 1];
    const uint16_t qclass = (req[pos + 2] << 8) | req[pos + 3];
    pos += 4;

    const bool answer = (qtype == QTYPE_A || qtype == QTYPE_ANY) && qclass == QCLASS_IN;
    const size_t out_len = pos + (answer ? 16 : 0);
    if (out_len > resp_size)
        return 0;

    memcpy(resp, req, pos);              // naglowek + pierwsze pytanie
    resp[2] = 0x84 | (flags_hi & 0x01);  // QR=1, AA=1, RD skopiowane
    resp[3] = 0x00;                      // RA=0, RCODE=NOERROR
    resp[4] = 0; resp[5] = 1;            // QDCOUNT=1
    resp[6] = 0; resp[7] = answer ? 1 : 0; // ANCOUNT
    resp[8] = resp[9] = resp[10] = resp[11] = 0; // NSCOUNT, ARCOUNT

    // Dla AAAA i innych typow: NOERROR bez odpowiedzi - klient od razu przechodzi na IPv4.
    if (answer)
    {
        uint8_t *a = resp + pos;
        a[0] = 0xC0; a[1] = 0x0C;            // wskaznik na nazwe z pytania
        a[2] = 0; a[3] = QTYPE_A;
        a[4] = 0; a[5] = QCLASS_IN;
        a[6] = (DNS_TTL_S >> 24) & 0xFF; a[7] = (DNS_TTL_S >> 16) & 0xFF;
        a[8] = (DNS_TTL_S >> 8) & 0xFF;  a[9] = DNS_TTL_S & 0xFF;
        a[10] = 0; a[11] = 4;
        memcpy(&a[12], &s_ip, 4);
    }
    return out_len;
}

static void dns_task(void *)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0)
    {
        ESP_LOGE(TAG, "socket() failed: errno %d", errno);
        s_running = false;
    }
    else
    {
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(DNS_PORT);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
        {
            ESP_LOGE(TAG, "bind() failed: errno %d", errno);
            s_running = false;
        }

        // Limit czasu odbioru, aby petla mogla sprawdzac flage zatrzymania.
        timeval tv = {};
        tv.tv_usec = 500 * 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        uint8_t req[DNS_MAX_PACKET];
        uint8_t resp[DNS_MAX_PACKET + 16];
        while (s_running)
        {
            sockaddr_in client = {};
            socklen_t client_len = sizeof(client);
            int n = recvfrom(sock, req, sizeof(req), 0, reinterpret_cast<sockaddr *>(&client), &client_len);
            if (n <= 0)
                continue;
            size_t out = build_response(req, (size_t)n, resp, sizeof(resp));
            if (out > 0)
                sendto(sock, resp, out, 0, reinterpret_cast<sockaddr *>(&client), client_len);
        }
        close(sock);
    }

    s_task_alive = false;
    vTaskDelete(nullptr);
}

bool CaptiveDns::start(uint32_t ip)
{
    if (s_task_alive)
        return true;
    s_ip = ip;
    s_running = true;
    s_task_alive = true;
    if (xTaskCreate(dns_task, "captive_dns", 4096, nullptr, 5, nullptr) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create DNS task");
        s_running = false;
        s_task_alive = false;
        return false;
    }
    ESP_LOGI(TAG, "DNS server started (all A queries -> " IPSTR ")", IP2STR(reinterpret_cast<esp_ip4_addr_t *>(&s_ip)));
    return true;
}

void CaptiveDns::stop()
{
    s_running = false;
    for (int i = 0; i < 30 && s_task_alive; ++i) // max ok. 3 s (petla budzi sie co 0,5 s)
        vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGI(TAG, "DNS server stopped");
}
