#ifndef CAPTIVE_DNS_SERVER_H
#define CAPTIVE_DNS_SERVER_H

#include <cstdint>

// Minimalny serwer DNS dla captive portalu: na kazde zapytanie typu A odpowiada adresem
// urzadzenia (AP), dzieki czemu testy lacznosci telefonow (Android/iOS/Windows) trafiaja
// na lokalny serwer HTTP i system proponuje otwarcie strony konfiguracji.
class CaptiveDns
{
public:
    // ip - adres IPv4 AP w kolejnosci sieciowej (esp_ip4_addr_t::addr).
    static bool start(uint32_t ip);
    static void stop();
};

#endif
