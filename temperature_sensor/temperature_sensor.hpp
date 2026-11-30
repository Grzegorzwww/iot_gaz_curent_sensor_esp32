#ifndef TEMPERATURE_SENSOR_H
#define TEMPERATURE_SENSOR_H

/*
 * Jeden lub dwa czujniki temperatury DS18B20 (cyfrowy, 1-Wire, 12 bit = 0,0625 st. C, -55..125 st. C).
 * Liczba czujnikow (1 albo 2) jest ustawiana w konfiguracji urzadzenia.
 * Kazdy czujnik ma wlasna linie danych (jeden czujnik na pin), obsluga 1-Wire jest zrealizowana programowo.
 *
 * Podlaczenie do XIAO ESP32-S3 (kazdy czujnik osobno):
 *     DS18B20 VDD  -> 3V3
 *     DS18B20 GND  -> GND
 *     czujnik 1 DQ -> D0 (GPIO1)  + rezystor 4,7 kOhm miedzy DQ a 3V3
 *     czujnik 2 DQ -> D1 (GPIO2)  + rezystor 4,7 kOhm miedzy DQ a 3V3 (tylko w trybie dwoch czujnikow)
 *
 * Uwagi:
 *  - Rezystor podciagajacy 4,7 kOhm (dla dlugich kabli 2,2-3,3 kOhm) jest wymagany; wewnetrzny pull-up
 *    ESP32 (~45 kOhm) jest za slaby i sluzy tylko pomocniczo.
 *  - Zasilanie czujnika musi byc podlaczone do VDD (tryb pasozytniczy, VDD do GND, nie jest obslugiwany).
 *  - Kolejnosc nozek TO-92 patrzac na plaska strone: GND, DQ, VDD (od lewej). Odwrocone zasilanie
 *    mocno rozgrzewa i niszczy czujnik.
 */
class TemperatureSensors
{
public:
    static constexpr int MAX_COUNT = 2;

    // true = symulacja: piny D0/D1 nie sa uzywane (mozna odlaczyc czujniki), a odczyty to wolno
    // zmieniajaca sie temperatura z lekkim szumem.
    static constexpr bool SIMULATE = false;

    // Konfiguruje piny 1-Wire pierwszych `count` czujnikow (1..MAX_COUNT) i wykrywa je (loguje numery ROM).
    // Zwraca false, gdy zaden czujnik nie odpowiada. Brak czujnika nie blokuje pracy - read() dla niego
    // zwraca false.
    static bool init(int count);

    // Liczba aktywnych czujnikow ustawiona w init().
    static int count();

    // Odczyt czujnika index (0 = D0, 1 = D1) w st. C. Trwa do ok. 750 ms (konwersja 12 bit).
    // Zwraca false, gdy czujnik jest nieaktywny, nie odpowiada lub dane maja zly CRC.
    static bool read(int index, float &temperature_c);
};

#endif
