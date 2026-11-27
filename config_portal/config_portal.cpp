#include "config_portal/config_portal.hpp"
#include "config_portal/dns_server.hpp"
#include "configuration/Configuration.hpp"
#include "energy_meter/energy_meter.hpp"
#include "wifi_manager.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static const char *TAG = "CONFIG_PORTAL";

static const size_t MAX_BODY = 1024;
static const size_t MAX_SSID = 32;
static const size_t MAX_WIFI_PASS = 63;
static const size_t MAX_FIELD = 127;
static const size_t MAX_TOKEN = 64;
static const int CLIENT_GRACE_S = 20;

static volatile bool settings_saved = false;

// Adres AP (domyslnie 192.168.4.1) - cel przekierowan captive portalu.
static char s_ap_ip[16] = "192.168.4.1";
static char s_portal_url[32] = "http://192.168.4.1/";

static std::string url_decode(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i)
    {
        char c = in[i];
        if (c == '+')
        {
            out += ' ';
        }
        else if (c == '%' && i + 2 < in.size() && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2]))
        {
            out += (char)strtol(in.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        }
        else
        {
            out += c;
        }
    }
    return out;
}

static std::map<std::string, std::string> parse_form(const std::string &body)
{
    std::map<std::string, std::string> fields;
    size_t pos = 0;
    while (pos <= body.size())
    {
        size_t end = body.find('&', pos);
        if (end == std::string::npos)
            end = body.size();
        std::string pair = body.substr(pos, end - pos);
        size_t eq = pair.find('=');
        if (eq != std::string::npos)
        {
            fields[url_decode(pair.substr(0, eq))] = url_decode(pair.substr(eq + 1));
        }
        pos = end + 1;
    }
    return fields;
}

static std::string html_escape(const std::string &in)
{
    std::string out;
    for (char c : in)
    {
        switch (c)
        {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out += c;
        }
    }
    return out;
}

static std::string input_field(const char *label, const char *name, const std::string &value,
                               const std::string &placeholder, size_t maxlen, bool password)
{
    return std::string("<label>") + label + "<input name=\"" + name + "\" type=\"" + (password ? "password" : "text") +
           "\" maxlength=\"" + std::to_string(maxlen) + "\" value=\"" + html_escape(value) +
           "\" placeholder=\"" + html_escape(placeholder) + "\" autocomplete=\"off\"></label>";
}

// Prosty escaping do osadzenia tekstu w literale JSON (cudzyslow i backslash).
static std::string json_escape(const std::string &in)
{
    std::string out;
    for (char c : in)
    {
        if (c == '"' || c == '\\')
            out += '\\';
        out += c;
    }
    return out;
}

// token_prefill - token przekazany w adresie (http://192.168.4.1/?token=...), np. z kodu QR
// zeskanowanego aparatem telefonu; pusty = pokaz zapisany token.
static std::string build_page(const std::string &message, const std::string &token_prefill)
{
    const DeviceConfig def = Configuration::defaults();
    const DeviceConfig cur = Configuration::stored();
    const std::string token = token_prefill.empty() ? cur.token : token_prefill;

    // Na gorze tylko to, co podaje sie przy pierwszym uruchomieniu (WiFi, token, stan licznika);
    // reszta w zwinietej sekcji "Ustawienia zaawansowane".
    std::string page =
        "<!DOCTYPE html><html lang=\"pl\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Konfiguracja</title><style>"
        "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,Arial,sans-serif;"
        "background:#eef2f7;color:#1e293b;margin:0;padding:1em}"
        "form{max-width:420px;margin:0 auto;background:#fff;border-radius:14px;padding:1.2em 1.4em 1.6em;"
        "box-shadow:0 4px 20px rgba(15,23,42,.08)}"
        "h2{margin:0 0 .6em;font-size:1.3em}"
        "label{display:block;margin-top:1em;font-weight:600;font-size:.9em}"
        "input,select{box-sizing:border-box;width:100%;padding:.65em;margin-top:.3em;border:1px solid #cbd5e1;"
        "border-radius:8px;font-size:1em;background:#fff;color:inherit;font-family:inherit}"
        "button{display:block;box-sizing:border-box;width:100%;margin-top:.8em;padding:.75em;border:none;"
        "border-radius:8px;font-size:1em;font-weight:600;text-align:center;background:#2563eb;color:#fff;cursor:pointer}"
        ".sec{background:#e2e8f0;color:#1e293b}"
        "small{display:block;margin-top:.4em;color:#64748b;font-size:.82em;font-weight:400}"
        "details{margin-top:1.4em;border-top:1px solid #e2e8f0;padding-top:1em}"
        "summary{cursor:pointer;font-weight:600;color:#2563eb}"
        ".msg{padding:.6em .8em;border-radius:8px;background:#dcfce7}"
        "</style></head><body><form method=\"post\" action=\"/save\">"
        "<h2>Konfiguracja urz&#261;dzenia</h2>";

    if (!message.empty())
        page += "<p class=\"msg\">" + html_escape(message) + "</p>";

    // WiFi: lista z automatycznego skanu (po wybraniu wpisuje nazwe do pola ponizej) + przycisk ponownego
    // skanu. Pole tekstowe zawsze widoczne - siec ukryta albo nieudany skan.
    page += "<label>Sie&#263; WiFi<select id=\"ssid_sel\" onchange=\"pickSsid()\">"
            "<option value=\"\">Szukam sieci...</option></select></label>"
            "<input id=\"ssid\" name=\"ssid\" type=\"text\" maxlength=\"" + std::to_string(MAX_SSID) +
            "\" value=\"" + html_escape(cur.wifi_ssid) +
            "\" placeholder=\"lub wpisz nazw\xc4\x99 sieci r\xc4\x99" "cznie\" autocomplete=\"off\" autocapitalize=\"off\">"
            "<button type=\"button\" class=\"sec\" id=\"scan_btn\" onclick=\"scanWifi()\">Skanuj sieci ponownie</button>"
            "<small id=\"wifi_status\"></small>";
    page += input_field("Has&#322;o WiFi", "wpass", "", "(bez zmian)", MAX_WIFI_PASS, true);

    // Token z api.warcgr.pl: wklejany (albo z adresu ?token=...). Bez autokorekty/wielkiej litery na
    // poczatku (klawiatury telefonow psuja token). Wklejony adres z ?token=... jest skracany do tokenu w JS.
    // pattern = to samo co Configuration::valid_token(); '\-' wymagane przez flage 'v' w nowych przegladarkach.
    page += "<label>Token urz&#261;dzenia<input id=\"token\" name=\"token\" type=\"text\" maxlength=\"" +
            std::to_string(MAX_TOKEN) + "\" value=\"" + html_escape(token) +
            "\" placeholder=\"wklej token\" autocomplete=\"off\" autocapitalize=\"off\" autocorrect=\"off\" "
            "spellcheck=\"false\" pattern=\"[A-Za-z0-9_\\-]{6,64}\" "
            "title=\"6-64 znaki: litery, cyfry, _ lub -\"></label>"
            "<small>Zeskanuj aparatem telefonu kod QR ze strony <b>api.warcgr.pl</b> (zak&#322;adka "
            "<b>Urz&#261;dzenia</b>), skopiuj odczytany kod i wklej go tutaj.</small>";

    // Stan licznika energii [kWh] - przepisz z wyswietlacza. Ukryte pole "meter_orig" pozwala wykryc, czy uzytkownik
    // faktycznie cos zmienil (dzieki temu impuls, ktory nadszedl w trakcie edycji, nie jest gubiony).
    const std::string meter =
        EnergyMeter::format_kwh(EnergyMeter::instance().pulses(), EnergyMeter::instance().imp_per_kwh());
    page += input_field("Stan licznika [kWh] (z wy&#347;wietlacza)", "meter", meter, "np. 12345,678", 14, false);
    page += "<input type=\"hidden\" name=\"meter_orig\" value=\"" + html_escape(meter) + "\">";
    page += "<button type=\"submit\" name=\"action\" value=\"save\">Zapisz</button>";

    // Ustawienia zaawansowane - po przycisku "Zapisz", wiec Enter w polu tekstowym nadal zapisuje (a nie resetuje).
    page += "<details><summary>Ustawienia zaawansowane</summary>";
    page += input_field("Impulsy diody na 1 kWh", "imp", cur.imp_per_kwh, def.imp_per_kwh, 6, false);
    page += input_field("Cena za 1 kWh [z&#322;]", "price", cur.energy_price, "np. 1,10 (puste = bez koszt\xc3\xb3w)", 8, false);

    // Strategia wysylania danych: zasilanie sieciowe (polaczenie stale) albo bateria (deep sleep + raport co okres).
    // Wartosc pola to okres w sekundach; szacunek czasu pracy liczy skrypt w przegladarce (funkcja est()).
    const std::string period_sel = cur.report_period.empty() ? def.report_period : cur.report_period;
    struct PeriodOption
    {
        const char *value;
        const char *label;
    };
    static const PeriodOption period_options[] = {
        {"0", "Zasilanie sieciowe: po&#322;&#261;czenie sta&#322;e (domy&#347;lnie)"},
        {"60", "Bateria: raport co 1 minut&#281;"},
        {"180", "Bateria: raport co 3 minuty"},
        {"300", "Bateria: raport co 5 minut"},
        {"600", "Bateria: raport co 10 minut"},
        {"3600", "Bateria: raport co 1 godzin&#281;"},
    };
    page += "<label>Strategia wysy&#322;ania danych<select id=\"period\" name=\"period\" onchange=\"est()\">";
    for (const PeriodOption &o : period_options)
    {
        page += std::string("<option value=\"") + o.value + "\"" + (period_sel == o.value ? " selected" : "") + ">" +
                o.label + "</option>";
    }
    page += "</select></label>"
            "<label>Ogniwo (tylko do szacunku)"
            "<select id=\"cap\" onchange=\"est()\"><option value=\"750\">LiPo 3,7 V 750 mAh</option></select></label>"
            "<small id=\"est\" style=\"font-weight:600;color:inherit\"></small>"
            "<small>Szacunek zak&#322;ada ok. 0,2 mAh na jeden raport (WiFi + MQTT) i 0,1 mA w u&#347;pieniu, "
            "z 80% pojemno&#347;ci ogniwa. Rzeczywisty czas zale&#380;y od zasi&#281;gu WiFi i uk&#322;adu zasilania. "
            "W trybie bateryjnym wej&#347;cie w t&#281; konfiguracj&#281; wymaga zwarcia D8 z GND i resetu p&#322;ytki.</small>";
    page += input_field("MQTT broker (URI)", "broker", cur.mqtt_broker, def.mqtt_broker, MAX_FIELD, false);
    page += "<small>Puste pole = warto&#347;&#263; domy&#347;lna (widoczna jako podpowied&#378;).</small>"
            "<button type=\"submit\" name=\"action\" value=\"save\">Zapisz</button>"
            "<button type=\"submit\" name=\"action\" value=\"reset\" class=\"sec\" "
            "onclick=\"return confirm('Przywr\\u00f3ci\\u0107 ustawienia domy\\u015blne?')\">"
            "Przywr&#243;&#263; domy&#347;lne</button>"
            "</details></form>"
            "<script>"
            "function $(i){return document.getElementById(i);}"
            // Wklejony tekst: usun biale znaki; jesli to adres z ?token=..., zostaw sam token.
            "function fixToken(){"
            "var t=$('token'),v=t.value.replace(/\\s+/g,''),m=/[?&]token=([^&#]+)/.exec(v);"
            "if(m){try{v=decodeURIComponent(m[1]);}catch(e){}}"
            "if(v!==t.value)t.value=v;}"
            "$('token').addEventListener('input',fixToken);"
            "$('token').addEventListener('change',fixToken);"
            // WiFi: skan przy otwarciu strony i na przycisk; wybor z listy wpisuje nazwe do pola tekstowego.
            "function opt(sel,v,t){var o=document.createElement('option');o.value=v;o.textContent=t;sel.appendChild(o);return o;}"
            "var scanning=false;"
            "function scanWifi(){"
            "if(scanning)return;scanning=true;"
            "var st=$('wifi_status'),sel=$('ssid_sel'),btn=$('scan_btn'),cur=$('ssid').value;"
            "sel.innerHTML='';opt(sel,'','Szukam sieci...');btn.disabled=true;st.textContent='';"
            "fetch('/wifi_scan').then(function(r){return r.json();}).then(function(list){"
            "sel.innerHTML='';"
            "opt(sel,'',list.length?'-- wybierz sie\\u0107 ('+list.length+') --':'Nie znaleziono sieci');"
            "list.forEach(function(s){var o=opt(sel,s,s);if(s===cur)o.selected=true;});"
            "if(!list.length)st.textContent='Spr\\u00f3buj ponownie albo wpisz nazw\\u0119 r\\u0119cznie.';"
            "}).catch(function(){"
            "sel.innerHTML='';opt(sel,'','B\\u0142\\u0105d skanowania');"
            "st.textContent='Spr\\u00f3buj ponownie albo wpisz nazw\\u0119 r\\u0119cznie.';"
            "}).then(function(){scanning=false;btn.disabled=false;});"
            "}"
            "function pickSsid(){var v=$('ssid_sel').value;if(v)$('ssid').value=v;}"
            "scanWifi();"
            // Szacowany czas pracy na jednym naladowaniu: Iavg = Qraport*3600/T + Isleep [mA], t = 0.8*C/Iavg.
            // Zasilanie sieciowe (T=0): urzadzenie trzyma WiFi caly czas, ok. 80 mA.
            "function est(){"
            "var T=+document.getElementById('period').value;"
            "var C=+document.getElementById('cap').value;"
            "var el=document.getElementById('est');"
            "if(!(C>0)){el.textContent='';return;}"
            "var I=T===0?80:0.2*3600/T+0.1;"
            "var h=0.8*C/I;"
            "var s=h<48?(Math.round(h*10)/10+' h'):(Math.round(h/24*10)/10+' dni');"
            "el.textContent=T===0?"
            "('To tryb dla zasilania sieciowego. Z ogniwa po\\u0142\\u0105czenie sta\\u0142e wystarczy\\u0142oby na ok. '+s+'.'):"
            "('Szacowany czas pracy na jednym na\\u0142adowaniu: ok. '+s+'.');"
            "}"
            "window.addEventListener('load',est);"
            "</script>"
            "</body></html>";
    return page;
}

static esp_err_t send_html(httpd_req_t *req, const std::string &html)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, html.c_str(), HTTPD_RESP_USE_STRLEN);
}

// Captive portal: kazde nieznane zapytanie (testy lacznosci Androida /generate_204, iOS/macOS
// /hotspot-detect.html, Windows /connecttest.txt itd.) dostaje 302 na strone konfiguracji.
// Odpowiedz inna niz oczekiwana przez system = wykryty portal => propozycja otwarcia strony.
// iOS wymaga niepustej tresci odpowiedzi.
static esp_err_t send_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", s_portal_url);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/html");
    const std::string body = std::string("<a href=\"") + s_portal_url + "\">Konfiguracja</a>";
    return httpd_resp_send(req, body.c_str(), HTTPD_RESP_USE_STRLEN);
}

static esp_err_t captive_404_handler(httpd_req_t *req, httpd_err_code_t)
{
    return send_redirect(req);
}

// Czy zapytanie przyszlo pod adresem AP (np. "192.168.4.1" lub "192.168.4.1:80").
static bool host_is_portal(httpd_req_t *req)
{
    char host[64] = {};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK)
        return true; // brak naglowka (HTTP/1.0) - nie przekierowujemy
    const size_t n = strlen(s_ap_ip);
    return strncmp(host, s_ap_ip, n) == 0 && (host[n] == '\0' || host[n] == ':');
}

// Token z adresu strony (?token=...) - np. z kodu QR zeskanowanego systemowym aparatem telefonu.
// Niepoprawny lub zbyt dlugi token jest ignorowany.
static std::string query_token(httpd_req_t *req)
{
    char query[256];
    char value[MAX_TOKEN * 3 + 1];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "token", value, sizeof(value)) != ESP_OK)
        return "";
    const std::string token = url_decode(value);
    return Configuration::valid_token(token) ? token : "";
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    // "/" pod obca domena (DNS kieruje wszystko na AP) -> przekierowanie na adres IP portalu.
    if (!host_is_portal(req))
        return send_redirect(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const std::string token = query_token(req);
    return send_html(req, build_page(token.empty() ? "" : "Token wczytany. Wybierz sie\xc4\x87 WiFi i zapisz.", token));
}

static esp_err_t wifi_scan_get_handler(httpd_req_t *req)
{
    const std::vector<std::string> networks = wifi_manager_scan_networks();
    std::string json = "[";
    for (size_t i = 0; i < networks.size(); ++i)
    {
        if (i)
            json += ',';
        json += '"';
        json += json_escape(networks[i]);
        json += '"';
    }
    json += ']';
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json.c_str(), HTTPD_RESP_USE_STRLEN);
}

static esp_err_t save_post_handler(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > MAX_BODY)
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Nieprawidlowe dane");
        return ESP_FAIL;
    }

    std::string body(req->content_len, '\0');
    size_t received = 0;
    while (received < body.size())
    {
        int r = httpd_req_recv(req, &body[received], body.size() - received);
        if (r == HTTPD_SOCK_ERR_TIMEOUT)
            continue;
        if (r <= 0)
            return ESP_FAIL;
        received += r;
    }

    std::map<std::string, std::string> form = parse_form(body);
    const std::string action = form["action"];

    DeviceConfig cfg = Configuration::stored();
    if (action == "reset")
    {
        cfg = DeviceConfig{};
    }
    else
    {
        const std::string old_ssid = cfg.wifi_ssid;
        cfg.wifi_ssid = form["ssid"];
        cfg.mqtt_broker = form["broker"];
        cfg.token = form["token"];
        // Usun biale znaki na brzegach (wklejanie ze schowka / skan QR czasem dokleja spacje/nowa linie).
        while (!cfg.token.empty() && std::isspace((unsigned char)cfg.token.front()))
            cfg.token.erase(cfg.token.begin());
        while (!cfg.token.empty() && std::isspace((unsigned char)cfg.token.back()))
            cfg.token.pop_back();
        cfg.imp_per_kwh = form["imp"];
        cfg.energy_price = form["price"];
        cfg.report_period = form["period"];

        // Puste haslo = bez zmian (ale tylko gdy SSID sie nie zmienilo).
        if (!form["wpass"].empty() || cfg.wifi_ssid != old_ssid)
            cfg.wifi_pass = form["wpass"];
    }

    if (cfg.wifi_ssid.size() > MAX_SSID || cfg.wifi_pass.size() > MAX_WIFI_PASS ||
        cfg.mqtt_broker.size() > MAX_FIELD || cfg.mqtt_login.size() > MAX_FIELD ||
        cfg.mqtt_pass.size() > MAX_FIELD || cfg.token.size() > MAX_TOKEN)
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Zbyt dlugie wartosci");
        return ESP_FAIL;
    }

    if (!cfg.token.empty() && !Configuration::valid_token(cfg.token))
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                             "Nieprawidlowy token (6-64 znaki: litery, cyfry, '_' lub '-')");
        return ESP_FAIL;
    }
    cfg.main_topic = Configuration::build_topic(cfg.token);

    double price_check = 0.0;
    if (!cfg.energy_price.empty() && !Configuration::parse_price(cfg.energy_price, price_check))
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Nieprawidlowa cena energii (np. 1,10)");
        return ESP_FAIL;
    }

    uint32_t imp_check = 0;
    if (!cfg.imp_per_kwh.empty() && !Configuration::parse_imp_per_kwh(cfg.imp_per_kwh, imp_check))
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Nieprawidlowa liczba impulsow na kWh (1-100000)");
        return ESP_FAIL;
    }

    uint32_t period_check = 0;
    if (!cfg.report_period.empty() && !Configuration::parse_report_period(cfg.report_period, period_check))
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Nieprawidlowa strategia wysylania danych");
        return ESP_FAIL;
    }

    // Stan licznika [kWh] zostaje zachowany takze przy zmianie liczby impulsow na kWh
    // (zapisane sa impulsy, wiec trzeba je przeliczyc na nowa stala).
    const uint32_t old_imp = EnergyMeter::instance().imp_per_kwh();
    const uint32_t new_imp = Configuration::imp_per_kwh(cfg);
    const bool set_meter = action != "reset" && !form["meter"].empty() && form["meter"] != form["meter_orig"];
    uint32_t new_pulses = 0;
    if (set_meter)
    {
        if (!EnergyMeter::parse_kwh(form["meter"], new_imp, new_pulses))
        {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Nieprawidlowy stan licznika (np. 12345,678)");
            return ESP_FAIL;
        }
    }
    else if (new_imp != old_imp)
    {
        const double kwh = (double)EnergyMeter::instance().pulses() / (double)old_imp;
        new_pulses = (uint32_t)(kwh * new_imp + 0.5);
    }
    const bool update_pulses = set_meter || new_imp != old_imp;

    if (Configuration::save(cfg) != ESP_OK)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Blad zapisu");
        return ESP_FAIL;
    }

    // Stan licznika: ustawiamy tylko gdy pole zostalo zmienione albo zmienila sie liczba impulsow na kWh.
    if (update_pulses)
        EnergyMeter::instance().set_pulses(new_pulses);

    ESP_LOGI(TAG, "Settings saved, restarting");
    esp_err_t res = send_html(req, "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
                                   "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"></head>"
                                   "<body style=\"font-family:sans-serif\"><h3>Zapisano. Urz\xc4\x85" "dzenie si\xc4\x99 restartuje...</h3></body></html>");
    settings_saved = true;
    return res;
}

void ConfigPortal::run(int timeout_s)
{
    settings_saved = false;
    wifi_manager_start_ap(config_defaults::AP_SSID, config_defaults::AP_PASS);

    esp_netif_ip_info_t ip_info = {};
    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap_netif && esp_netif_get_ip_info(ap_netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0)
    {
        snprintf(s_ap_ip, sizeof(s_ap_ip), IPSTR, IP2STR(&ip_info.ip));
        snprintf(s_portal_url, sizeof(s_portal_url), "http://%s/", s_ap_ip);
    }
    else
    {
        esp_netif_str_to_ip4(s_ap_ip, &ip_info.ip);
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    // Telefony otwieraja wiele polaczen naraz (testy lacznosci + mini-przegladarka portalu);
    // przy braku wolnych gniazd zamykamy najdawniej uzywane zamiast odrzucac nowe.
    config.lru_purge_enable = true;

    httpd_handle_t server = nullptr;
    if (httpd_start(&server, &config) != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        wifi_manager_stop();
        return;
    }

    httpd_uri_t root_uri = {};
    root_uri.uri = "/";
    root_uri.method = HTTP_GET;
    root_uri.handler = root_get_handler;
    httpd_register_uri_handler(server, &root_uri);

    httpd_uri_t wifi_scan_uri = {};
    wifi_scan_uri.uri = "/wifi_scan";
    wifi_scan_uri.method = HTTP_GET;
    wifi_scan_uri.handler = wifi_scan_get_handler;
    httpd_register_uri_handler(server, &wifi_scan_uri);

    httpd_uri_t save_uri = {};
    save_uri.uri = "/save";
    save_uri.method = HTTP_POST;
    save_uri.handler = save_post_handler;
    httpd_register_uri_handler(server, &save_uri);

    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, captive_404_handler);

    // DNS odpowiadajacy adresem AP na kazde zapytanie => automatyczne wykrycie portalu przez telefon.
    // Gdy sie nie uruchomi, portal nadal dziala pod recznie wpisanym adresem IP.
    if (!CaptiveDns::start(ip_info.ip.addr))
        ESP_LOGW(TAG, "Captive DNS not started - portal available only at %s", s_portal_url);

    ESP_LOGI(TAG, "Config mode for %d s: WiFi '%s', open %s", timeout_s, config_defaults::AP_SSID, s_portal_url);

    // Koniec konfiguracji: telefon polaczyl sie, a potem rozlaczyl na dluzej niz CLIENT_GRACE_S
    // (grace pozwala przetrwac chwilowe zerwanie), albo nikt sie nie polaczyl przez timeout_s.
    // Dopoki jakis klient jest polaczony, portal dziala dalej.
    int idle_ticks = 0;
    int elapsed_ticks = 0;
    bool had_client = false;
    while (!settings_saved)
    {
        vTaskDelay(100 / portTICK_PERIOD_MS);
        ++elapsed_ticks;

        if (wifi_manager_ap_clients() > 0)
        {
            had_client = true;
            idle_ticks = 0;
            continue;
        }
        ++idle_ticks;

        if (idle_ticks >= CLIENT_GRACE_S * 10 && (had_client || elapsed_ticks >= timeout_s * 10))
            break;
    }

    if (settings_saved)
    {
        vTaskDelay(1500 / portTICK_PERIOD_MS); // czas na dostarczenie odpowiedzi do przegladarki
        esp_restart();
    }

    ESP_LOGI(TAG, "Config mode finished");
    CaptiveDns::stop();
    httpd_stop(server);
    wifi_manager_stop();
}
