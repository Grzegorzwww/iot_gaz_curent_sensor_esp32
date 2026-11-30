/*
 * Czujnik temperatury: jeden albo dwa czujniki DS18B20 na XIAO ESP32-S3 (D0 = GPIO1, D1 = GPIO2).
 * Liczba czujnikow (1 / 2) jest ustawiana w konfiguracji (strona WWW).
 * Co REPORT_PERIOD_S urzadzenie odczytuje czujniki i publikuje temperatury po MQTT:
 *     <token>/czujnik_temperatury/temp1   (D0)
 *     <token>/czujnik_temperatury/temp2   (D1, tylko w trybie dwoch czujnikow)
 *
 * Urzadzenie jest zasilane z sieci, wiec nie uzywa deep sleep: WiFi i MQTT sa stale polaczone.
 *
 *   start --> okno konfiguracji STARTUP_PORTAL_S (siec AP + strona WWW) po zasilaniu / przycisku reset
 *             (D8 zwarte z GND przy starcie => dluzszy tryb konfiguracji)
 *         --> laczenie z WiFi + MQTT, odczyt i raport co REPORT_PERIOD_S
 *
 * Restart programowy (po zapisaniu ustawien, po utracie polaczenia) oraz awaria nie otwieraja okna
 * konfiguracji - urzadzenie od razu wraca do pracy.
 * Brak polaczenia dluzej niz OFFLINE_RESTART_S => restart.
 */
#include <cstdio>
#include <memory>
#include <string>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "config_portal/config_portal.hpp"
#include "configuration/Configuration.hpp"
#include "mqtt/mqtt.hpp"
#include "storage/storage.hpp"
#include "temperature_sensor/temperature_sensor.hpp"
#include "wifi_manager.h"

static const char *TAG = "MAIN";

// Zwarcie D8 (GPIO7 na XIAO ESP32-S3) z GND przy starcie => tryb konfiguracji (siec AP + strona WWW).
static constexpr gpio_num_t CONFIG_GPIO = GPIO_NUM_7;

static constexpr int WIFI_CONNECT_TIMEOUT_MS = 20000;
static constexpr int64_t WIFI_RETRY_S = 30;    // przerwa miedzy nieudanymi probami polaczenia
static constexpr int64_t REPORT_PERIOD_S = 15; // co ile odczytujemy czujniki i publikujemy dane
static constexpr int64_t OFFLINE_RESTART_S = 15 * 60;

static int64_t uptime_s()
{
    return esp_timer_get_time() / 1000000;
}

static bool config_jumper_closed()
{
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << CONFIG_GPIO;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);

    vTaskDelay(pdMS_TO_TICKS(10)); // ustalenie pull-upa
    for (int i = 0; i < 5; ++i)    // 5 x 10 ms zwarcia z rzedu
    {
        if (gpio_get_level(CONFIG_GPIO) != 0)
            return false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

// Okno konfiguracji tylko po zasilaniu / przycisku reset. Restart programowy (np. po zapisaniu ustawien
// w portalu) i awarie wracaja od razu do pracy.
static bool startup_portal_wanted()
{
    switch (esp_reset_reason())
    {
    case ESP_RST_SW:
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        return false;
    default:
        return true;
    }
}

// Odczytuje aktywne czujniki i publikuje temperatury. Czujnik z bledem odczytu jest pomijany.
static bool report(Mqtt &mqtt)
{
    bool ok = true;
    char buf[16];
    const int count = TemperatureSensors::count();
    float temp[TemperatureSensors::MAX_COUNT];

    for (int i = 0; i < count; ++i)
    {
        if (!TemperatureSensors::read(i, temp[i]))
        {
            temp[i] = -1000.0f;
            ok = false;
            continue;
        }
        snprintf(buf, sizeof(buf), "%.1f", temp[i]);
        const std::string subtopic = "temp" + std::to_string(i + 1);
        ok = mqtt.publish(subtopic, buf, 0, true) && ok;
    }

    if (count == 1)
        ESP_LOGI(TAG, "Raport: temp1 = %.1f C, %s", temp[0], ok ? "OK" : "BLAD");
    else
        ESP_LOGI(TAG, "Raport: temp1 = %.1f C, temp2 = %.1f C, %s", temp[0], temp[1], ok ? "OK" : "BLAD");
    return ok;
}

static void run_online(const DeviceConfig &cfg)
{
    std::unique_ptr<Mqtt> mqtt;
    int64_t last_report = -REPORT_PERIOD_S;
    int64_t offline_since = uptime_s();
    int64_t next_wifi_try = 0;

    if (cfg.wifi_ssid.empty())
        ESP_LOGW(TAG, "Brak SSID WiFi - ustaw WiFi w trybie konfiguracji (okno po starcie lub zwarcie D8-GND przy starcie)");
    if (cfg.main_topic.empty())
        ESP_LOGW(TAG, "Brak tokenu urzadzenia - dane nie beda publikowane. Zeskanuj/wklej token z api.warcgr.pl w trybie konfiguracji");

    for (;;)
    {
        const int64_t now = uptime_s();

        if (mqtt && mqtt->is_connected())
        {
            offline_since = now;
            if (now - last_report >= REPORT_PERIOD_S)
            {
                report(*mqtt);
                last_report = now;
            }
        }
        else if (!cfg.wifi_ssid.empty() && !cfg.main_topic.empty())
        {
            // WiFi laczy sie ponownie samo; tutaj tylko pierwsze polaczenie po starcie.
            if (!mqtt && now >= next_wifi_try)
            {
                ESP_LOGI(TAG, "WiFi: ssid='%s', broker: %s", cfg.wifi_ssid.c_str(), cfg.mqtt_broker.c_str());
                if (wifi_manager_connect_sta(cfg.wifi_ssid.c_str(), cfg.wifi_pass.c_str(), WIFI_CONNECT_TIMEOUT_MS))
                {
                    mqtt = std::make_unique<Mqtt>(cfg);
                    if (!mqtt->start())
                        mqtt.reset();
                }
                if (!mqtt)
                    next_wifi_try = uptime_s() + WIFI_RETRY_S;
            }

            if (now - offline_since >= OFFLINE_RESTART_S)
            {
                ESP_LOGE(TAG, "Brak polaczenia od %lld s - restart", (long long)(now - offline_since));
                esp_restart();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

extern "C" void app_main(void)
{
    Storage::GetInstance(); // inicjalizuje NVS

    DeviceConfig cfg = Configuration::load();

    if (!TemperatureSensors::init(cfg.sensor_count))
        ESP_LOGE(TAG, "Czujniki temperatury niedostepne - raporty beda niepelne");

    if (config_jumper_closed())
    {
        ESP_LOGW(TAG, "D8 zwarte z GND - tryb konfiguracji (siec '%s')", config_defaults::AP_SSID);
        ConfigPortal::run(config_defaults::CONFIG_MODE_TIMEOUT_S); // po zapisaniu ustawien restartuje urzadzenie
        cfg = Configuration::load();
    }
    else if (startup_portal_wanted())
    {
        ESP_LOGI(TAG, "Okno konfiguracji %d s (siec '%s')", config_defaults::STARTUP_PORTAL_S, config_defaults::AP_SSID);
        ConfigPortal::run(config_defaults::STARTUP_PORTAL_S);
        cfg = Configuration::load();
    }

    run_online(cfg);
}
