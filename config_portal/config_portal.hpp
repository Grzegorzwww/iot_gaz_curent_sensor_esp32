#ifndef CONFIG_PORTAL_H
#define CONFIG_PORTAL_H

class ConfigPortal
{
public:
    // Wystawia siec WiFi (AP) i prosta strone konfiguracyjna pod adresem 192.168.4.1
    // na timeout_s sekund. Dziala jako captive portal (DNS + przekierowania HTTP), wiec telefon
    // sam proponuje otwarcie strony; reczne wejscie na 192.168.4.1 dziala nadal.
    // Po zapisaniu ustawien urzadzenie sie restartuje.
    // Po uplywie czasu bez zapisu funkcja konczy sie i wylacza siec, DNS i serwer HTTP.
    static void run(int timeout_s);
};

#endif
