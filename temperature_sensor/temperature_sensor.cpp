#include "temperature_sensor/temperature_sensor.hpp"

#include <cmath>
#include <cstdint>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "TEMP_SENSOR";

// XIAO ESP32-S3: D0 = GPIO1, D1 = GPIO2.
static constexpr gpio_num_t PINS[TemperatureSensors::MAX_COUNT] = {GPIO_NUM_1, GPIO_NUM_2};

static int s_count = TemperatureSensors::MAX_COUNT;

static constexpr uint8_t CMD_SKIP_ROM = 0xCC;
static constexpr uint8_t CMD_READ_ROM = 0x33;
static constexpr uint8_t CMD_CONVERT_T = 0x44;
static constexpr uint8_t CMD_READ_SCRATCHPAD = 0xBE;

static constexpr int CONVERSION_TIMEOUT_MS = 1000; // 12 bit: typowo 750 ms
static constexpr int READ_ATTEMPTS = 3;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

// ---- 1-Wire (bit-banging, linia open-drain z podciagnieciem) ----
// Czasy szczelin sa krytyczne (mikrosekundy), wiec kazdy bit jest wykonywany z wylaczonymi przerwaniami.

static inline void line_low(gpio_num_t pin) { gpio_set_level(pin, 0); }
static inline void line_release(gpio_num_t pin) { gpio_set_level(pin, 1); }
static inline int line_read(gpio_num_t pin) { return gpio_get_level(pin); }

// Impuls reset; zwraca true, gdy jakis czujnik odpowiedzial impulsem obecnosci.
static bool ow_reset(gpio_num_t pin)
{
    bool present = false;
    portENTER_CRITICAL(&s_mux);
    line_low(pin);
    esp_rom_delay_us(480);
    line_release(pin);
    esp_rom_delay_us(70);
    present = (line_read(pin) == 0);
    portEXIT_CRITICAL(&s_mux);
    esp_rom_delay_us(410);
    return present && line_read(pin) == 1; // po resecie linia musi wrocic na wysoki
}

static void ow_write_bit(gpio_num_t pin, int bit)
{
    portENTER_CRITICAL(&s_mux);
    line_low(pin);
    if (bit)
    {
        esp_rom_delay_us(6);
        line_release(pin);
        esp_rom_delay_us(64);
    }
    else
    {
        esp_rom_delay_us(60);
        line_release(pin);
        esp_rom_delay_us(10);
    }
    portEXIT_CRITICAL(&s_mux);
}

static int ow_read_bit(gpio_num_t pin)
{
    int bit;
    portENTER_CRITICAL(&s_mux);
    line_low(pin);
    esp_rom_delay_us(3);
    line_release(pin);
    esp_rom_delay_us(10);
    bit = line_read(pin);
    esp_rom_delay_us(53);
    portEXIT_CRITICAL(&s_mux);
    return bit;
}

static void ow_write_byte(gpio_num_t pin, uint8_t value)
{
    for (int i = 0; i < 8; ++i)
        ow_write_bit(pin, (value >> i) & 1); // LSB first
}

static uint8_t ow_read_byte(gpio_num_t pin)
{
    uint8_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= (uint8_t)(ow_read_bit(pin) << i);
    return value;
}

// CRC-8 Dallas/Maxim (wielomian x^8 + x^5 + x^4 + 1). Dla ciagu razem z bajtem CRC wynik to 0.
static uint8_t crc8(const uint8_t *data, int len)
{
    uint8_t crc = 0;
    for (int i = 0; i < len; ++i)
    {
        uint8_t b = data[i];
        for (int j = 0; j < 8; ++j)
        {
            const uint8_t mix = (crc ^ b) & 1;
            crc >>= 1;
            if (mix)
                crc ^= 0x8C;
            b >>= 1;
        }
    }
    return crc;
}

// Pojedyncza proba pomiaru jednego czujnika na pinie (konwersja + odczyt scratchpadu).
static bool ds18b20_measure(gpio_num_t pin, float &temperature_c)
{
    if (!ow_reset(pin))
        return false;
    ow_write_byte(pin, CMD_SKIP_ROM);
    ow_write_byte(pin, CMD_CONVERT_T);

    // W trakcie konwersji czujnik trzyma linie w stanie niskim (odczyt bitu = 0), po zakonczeniu zwraca 1.
    int waited_ms = 0;
    while (ow_read_bit(pin) == 0)
    {
        if (waited_ms >= CONVERSION_TIMEOUT_MS)
            return false;
        vTaskDelay(pdMS_TO_TICKS(10));
        waited_ms += 10;
    }

    if (!ow_reset(pin))
        return false;
    ow_write_byte(pin, CMD_SKIP_ROM);
    ow_write_byte(pin, CMD_READ_SCRATCHPAD);

    uint8_t sp[9];
    for (int i = 0; i < 9; ++i)
        sp[i] = ow_read_byte(pin);

    if (crc8(sp, 9) != 0)
        return false;

    const int16_t raw = (int16_t)((sp[1] << 8) | sp[0]);
    temperature_c = raw / 16.0f; // 12 bit: 1/16 st. C na LSB
    return true;
}

// Symulacja: czujnik 1 cykl 20 min w zakresie ok. 5-35 st. C, czujnik 2 chlodniejszy o 3-9 st. C,
// do tego szum +-0,2 st. C.
static float simulated_celsius(int index)
{
    const double t = esp_timer_get_time() / 1e6;
    const double base = 20.0 + 15.0 * std::sin(2.0 * M_PI * t / 1200.0);
    const double diff = 6.0 + 3.0 * std::sin(2.0 * M_PI * t / 300.0);
    const double noise = ((int)(esp_random() % 41) - 20) / 100.0;
    return (float)((index == 0 ? base : base - diff) + noise);
}

int TemperatureSensors::count()
{
    return s_count;
}

bool TemperatureSensors::init(int count)
{
    s_count = count < 1 ? 1 : (count > MAX_COUNT ? MAX_COUNT : count);

    if (SIMULATE)
    {
        ESP_LOGW(TAG, "SYMULACJA czujnikow temperatury - piny 1-Wire nieuzywane, dane sa sztuczne");
        return true;
    }

    ESP_LOGI(TAG, "Liczba czujnikow: %d", s_count);

    int found = 0;
    for (int i = 0; i < s_count; ++i)
    {
        gpio_config_t io = {};
        io.pin_bit_mask = 1ULL << PINS[i];
        io.mode = GPIO_MODE_INPUT_OUTPUT_OD;
        io.pull_up_en = GPIO_PULLUP_ENABLE; // tylko pomocniczo - wymagany zewnetrzny 4,7 kOhm
        io.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&io);
        line_release(PINS[i]);
    }
    vTaskDelay(pdMS_TO_TICKS(10)); // ustalenie poziomu linii

    for (int i = 0; i < s_count; ++i)
    {
        if (!ow_reset(PINS[i]))
        {
            ESP_LOGW(TAG, "Czujnik %d (GPIO%d): brak odpowiedzi - sprawdz zasilanie VDD i rezystor 4,7k DQ-3V3", i + 1,
                     (int)PINS[i]);
            continue;
        }

        ow_write_byte(PINS[i], CMD_READ_ROM);
        uint8_t rom[8];
        for (int b = 0; b < 8; ++b)
            rom[b] = ow_read_byte(PINS[i]);

        if (crc8(rom, 8) != 0)
        {
            ESP_LOGW(TAG, "Czujnik %d (GPIO%d): odpowiada, ale ROM ma zly CRC (zaklocenia / zly pull-up)", i + 1,
                     (int)PINS[i]);
            continue;
        }

        ESP_LOGI(TAG, "Czujnik %d (GPIO%d): %s, ROM %02X%02X%02X%02X%02X%02X%02X%02X", i + 1, (int)PINS[i],
                 rom[0] == 0x28 ? "DS18B20" : "nieznany typ (nie DS18B20?)", rom[0], rom[1], rom[2], rom[3], rom[4],
                 rom[5], rom[6], rom[7]);
        ++found;
    }
    return found > 0;
}

bool TemperatureSensors::read(int index, float &temperature_c)
{
    if (index < 0 || index >= s_count)
        return false;

    if (SIMULATE)
    {
        temperature_c = simulated_celsius(index);
        return true;
    }

    for (int attempt = 1; attempt <= READ_ATTEMPTS; ++attempt)
    {
        if (ds18b20_measure(PINS[index], temperature_c))
        {
            ESP_LOGD(TAG, "Czujnik %d: %.2f C", index + 1, temperature_c);
            return true;
        }
        ESP_LOGD(TAG, "Czujnik %d: proba %d nieudana", index + 1, attempt);
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    ESP_LOGW(TAG, "Czujnik %d (GPIO%d): odczyt nieudany (brak odpowiedzi lub zly CRC)", index + 1, (int)PINS[index]);
    return false;
}
