/* 
 * This file is part of the GDoor distribution (https://github.com/gdoor-org).
 * Copyright (c) 2024 GDoor authors.
 * 
 * This program is free software: you can redistribute it and/or modify  
 * it under the terms of the GNU General Public License as published by  
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful, but 
 * WITHOUT ANY WARRANTY; without even the implied warranty of 
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU 
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License 
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */
#include "defines.h"
#include "wifi_helper.h"
#include "diag_helper.h"
#include "mqtt_helper.h"
#include <esp_wifi.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <LittleFS.h>
#include "printer_helper.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

/**
 * Overridden WiFiManager class,
 * to enable back button in web gui.
*/
class MyCustomWifiManager: public WiFiManager {
    public:
        void setBackButton(bool enable) {
            _showBack = enable;
        }
};

/**
 * Custom WiFiManager parameter which
 * allows a HTML select menu.
*/
class CheckSelectParameter : public WiFiManagerParameter {
public:
    static constexpr uint32_t MAX_SELECT_VALUES = 4;
    String myid;
    String label;
    const char* selectvalues[MAX_SELECT_VALUES] = {};
    uint32_t selectlength = 0;

    /**
     * Default constructor.
    */
    CheckSelectParameter()
        : WiFiManagerParameter("") {
    }

    /**
     * Main Constructor
     * @param id ID String
     * @param placeholder Label in GUI
     * @param values a String array with selectable values
     * @param len_values Number of values
     * @param maxlen How much memory to reserve, biggest entry of values.
    */
    CheckSelectParameter(const char *id, const char *placeholder, const char* const* values, uint32_t len_values, uint32_t maxlen)
        : WiFiManagerParameter("") {
        selectInit(id, placeholder, values, len_values, maxlen);
    }

    /** 
     * Override setValue with safe zeroing, bounds check, and guaranteed NUL termination.
    */
    void setValue(const char *defaultValue, int length) {
        if (_value == nullptr || _length <= 0) {
            return;
        }
        memset(_value, 0, _length + 1);
        if (defaultValue == nullptr || length <= 0) {
            return;
        }
        size_t copy_len = static_cast<size_t>(length);
        if (copy_len > static_cast<size_t>(_length)) {
            copy_len = static_cast<size_t>(_length);
        }
        strncpy(_value, defaultValue, copy_len);
        _value[_length] = '\0';
    }

    /** Mainly the logic of the constructor,
     * separated as it is easier to use for child classes.
     * 
     * @param id ID String
     * @param placeholder Label in GUI
     * @param values a String array with selectable values
     * @param len_values Number of values
     * @param maxlen How much memory to reserve, biggest entry of values.
    */
    void selectInit(const char *id, const char *placeholder, const char* const* values, uint32_t len_values, uint32_t maxlen) {
        myid = id;
        label = placeholder;
        selectlength = (len_values > MAX_SELECT_VALUES) ? MAX_SELECT_VALUES : len_values;

        for (uint32_t i = 0; i < MAX_SELECT_VALUES; i++) {
            selectvalues[i] = (i < selectlength && values != nullptr) ? values[i] : nullptr;
        }

        if (_value != nullptr) {
            delete[] _value;
            _value = nullptr;
        }
        _value = new char[maxlen + 1];
        memset(_value, 0, maxlen + 1);
        _length = static_cast<int>(maxlen);

        if (selectlength > 0 && selectvalues[0] != nullptr) {
            strncpy(_value, selectvalues[0], maxlen);
            _value[maxlen] = '\0';
        }
    }

    /**
     * Overridden WiFiManager function to render select.
    */
    virtual const char *getCustomHTML() const {
        static String pre_select;
        pre_select = "";
        pre_select.reserve(256);
        pre_select += "<br/><label for='" + myid + "'>" + label + "</label>";
        pre_select += "<select name='" + myid + "' id='" + myid + "'>";

        for (uint32_t i = 0; i < selectlength; i++) {
            if (selectvalues[i] == nullptr) {
                continue;
            }
            const char *selected = (_value != nullptr && strcmp(_value, selectvalues[i]) == 0) ? " selected" : "";
            pre_select += "<option value='";
            pre_select += selectvalues[i];
            pre_select += "'";
            pre_select += selected;
            pre_select += ">";
            pre_select += selectvalues[i];
            pre_select += "</option>";
        }
        pre_select += "</select>";

        return pre_select.c_str();
    }

};

/**
 * Custom WiFiManager parameter which
 * allows a HTML enable/disable parameter.
*/
class EnableDisableParameter : public CheckSelectParameter {
public:
    
    EnableDisableParameter(const char *id, const char *placeholder, bool default_enabled = false)
        : CheckSelectParameter() {
        static const char* const endis[] = {"disabled", "enabled"};
        selectInit(id, placeholder, endis, 2, 10);
        if (default_enabled) {
            setValue("enabled", 10);
        }
    }
};

/**
 * Custom WiFiManager parameter which
 * allows to return a nullptr, if the value is empty.
*/
class NullableParameter : public WiFiManagerParameter {
public:
    
    NullableParameter(const char *id, const char *label, const char *defaultValue, int length, const char *custom = "")
        : WiFiManagerParameter(id, label, defaultValue, length, custom) {
    }

    const char* getNullableValue() {
        const char* value = getValue();
        if (value == nullptr || value[0] == '\0') {
            return nullptr;
        } else {
            return value;
        }
    }
};

/**
 * First-in-chain WebServer middleware enforcing Tasmota-style HTTP Basic Auth
 * across every WiFiManager route and multipart OTA upload (/u) without modifying
 * the WiFiManager library.
 *
 * IMPORTANT (Arduino-ESP32 WebServer::Parsing.cpp ordering):
 *   canHandle() runs BEFORE HTTP headers are parsed.
 *   canUpload(), upload(), and handle() run AFTER Authorization is parsed.
 * Therefore authentication MUST only be checked in canUpload() and handle().
 */
class WebAuthGuardHandler : public RequestHandler {
public:
    using PasswordGetter = const char* (*)();
    using PortalStateGetter = bool (*)();
    using ApIpGetter = String (*)();

    WebAuthGuardHandler(const char* user,
                        PasswordGetter get_pass,
                        PortalStateGetter is_config_portal_active,
                        ApIpGetter get_ap_ip)
        : _user(user),
          _get_pass(get_pass),
          _is_config_portal_active(is_config_portal_active),
          _get_ap_ip(get_ap_ip) {}

    bool canHandle(WebServer &server, HTTPMethod requestMethod, const String &requestUri) override {
        (void)server;
        (void)requestMethod;
        (void)requestUri;
        _upload_checked = false;
        _upload_authed = false;
        _upload_delegate = nullptr;
        return current_password() != nullptr;
    }

    bool canUpload(WebServer &server, const String &requestUri) override {
        const char* pass = current_password();
        if (pass == nullptr) {
            return false;
        }
        if (!_upload_checked) {
            _upload_checked = true;
            _upload_authed = server.authenticate(_user, pass);
            _upload_delegate = nullptr;
            if (_upload_authed) {
                for (RequestHandler *h = this->next(); h != nullptr; h = h->next()) {
                    if (h->canUpload(server, requestUri)) {
                        _upload_delegate = h;
                        break;
                    }
                }
            }
        }
        // When unauthenticated, claim the upload so upload() discards every chunk
        // before WiFiManager::handleUpdating() / Update.begin() can ever execute.
        return !_upload_authed || (_upload_delegate != nullptr);
    }

    void upload(WebServer &server, const String &requestUri, HTTPUpload &upload) override {
        if (_upload_authed && _upload_delegate != nullptr) {
            _upload_delegate->upload(server, requestUri, upload);
        }
        // Otherwise silently discard incoming multipart chunk.
    }

    bool handle(WebServer &server, HTTPMethod requestMethod, const String &requestUri) override {
        const char* pass = current_password();
        if (pass != nullptr) {
            // Preserve OS captive portal redirect to AP IP before prompting for login
            if (_is_config_portal_active != nullptr && _is_config_portal_active() && _get_ap_ip != nullptr) {
                String ap_ip = _get_ap_ip();
                String host = server.hostHeader();
                if (ap_ip.length() > 0 && ap_ip != "0.0.0.0" && host != ap_ip) {
                    server.sendHeader(F("Location"), String(F("http://")) + ap_ip, true);
                    server.send(302, F("text/plain"), "");
                    server.client().stop();
                    return true;
                }
            }
            if (!server.authenticate(_user, pass)) {
                server.requestAuthentication(BASIC_AUTH, "GDoor", "Authentication required");
                return true;
            }
        }

        for (RequestHandler *h = this->next(); h != nullptr; h = h->next()) {
            if (h->canHandle(server, requestMethod, requestUri)) {
                return h->handle(server, requestMethod, requestUri);
            }
        }
        return false; // Let WebServer fall back to WiFiManager::handleNotFound()
    }

private:
    const char* current_password() const {
        if (_get_pass == nullptr) {
            return nullptr;
        }
        const char* pass = _get_pass();
        return (pass != nullptr && pass[0] != '\0') ? pass : nullptr;
    }

    const char* _user = "admin";
    PasswordGetter _get_pass = nullptr;
    PortalStateGetter _is_config_portal_active = nullptr;
    ApIpGetter _get_ap_ip = nullptr;
    bool _upload_checked = false;
    bool _upload_authed = false;
    RequestHandler* _upload_delegate = nullptr;
};

namespace WIFI_HELPER { //Namespace as we can only use it once
    struct SecretScrubber {
        char* ptr;
        size_t len;
        SecretScrubber(char* p, size_t n) : ptr(p), len(n) {}
        ~SecretScrubber() {
            if (ptr != nullptr) {
                volatile char* v = ptr;
                for (size_t i = 0; i < len; i++) {
                    v[i] = 0;
                }
            }
        }
    };

    struct WifiRamStorageGuard {
        bool active = false;
        WifiRamStorageGuard() {
            active = (esp_wifi_set_storage(WIFI_STORAGE_RAM) == ESP_OK);
        }
        ~WifiRamStorageGuard() {
            if (active) {
                esp_wifi_set_storage(WIFI_STORAGE_FLASH);
            }
        }
    };

    bool shouldSaveConfig = false;
    std::atomic<bool> wifi_needs_unpin{false};
    unsigned long last_wifi_recovery_ms = 0;

    char saved_mqtt_password[MQTT_PASSWORD_MAX_LEN + 1] = {};
    char saved_web_password[WEB_AUTH_PASSWORD_MAX_LEN + 1] = {};

    const char* rx_pin_select_values[] = RX_PIN_CHOICES;    
    const char* rx_sensitivity_select_values[] = RX_SENS_CHOICES;    

    MyCustomWifiManager wifiManager;
    // Parameter index order must match param_<idx> IDs used by WiFiManager::doParamSave()!
    // Password fields always render empty (value='') so stored secrets are never exposed in HTML.
    WiFiManagerParameter   custom_mqtt_server("mqtt_server", "MQTT Server (host or mqtts://host)", DEFAULT_MQTT_SERVER, MQTT_SERVER_MAX_LEN);
    WiFiManagerParameter   custom_mqtt_port("mqtt_port", "MQTT Port (1883 plain / 8883 TLS)", DEFAULT_MQTT_PORT, MQTT_PORT_MAX_LEN, "type='number' min=1 max=65535");
    EnableDisableParameter custom_mqtt_tls("param_2", "MQTT TLS (requires Root CA)");
    NullableParameter      custom_mqtt_user("mqtt_user", "MQTT Username (optional)", "", MQTT_USER_MAX_LEN);
    NullableParameter      custom_mqtt_password("mqtt_password", "MQTT Password (empty=keep, -=clear)", "", MQTT_PASSWORD_MAX_LEN, "type='password'");
    WiFiManagerParameter   custom_mqtt_topic_bus_rx("mqtt_topic_bus_rx", "MQTT Topic - from bus", DEFAULT_MQTT_TOPIC_BUS_RX, MQTT_TOPIC_MAX_LEN);
    WiFiManagerParameter   custom_mqtt_topic_bus_tx("mqtt_topic_bus_tx", "MQTT Topic - to bus", DEFAULT_MQTT_TOPIC_BUS_TX, MQTT_TOPIC_MAX_LEN);
    EnableDisableParameter custom_ha_discovery("param_7", "Home Assistant Discovery", true);
    EnableDisableParameter custom_debug("param_8", "Debug Mode");
    CheckSelectParameter   custom_rx_pin("param_9", "RX Input", rx_pin_select_values, RX_PIN_CHOICES_LEN, 40); 
    CheckSelectParameter   custom_rx_sens("param_10", "IO22 Sensitivity", rx_sensitivity_select_values, RX_SENS_CHOICES_LEN, 40);
    NullableParameter      custom_web_password("web_password", "Web Admin Password (user: admin; empty=keep, -=clear)", "", WEB_AUTH_PASSWORD_MAX_LEN, "type='password'");

    const char* get_web_password() {
        return (saved_web_password[0] != '\0') ? saved_web_password : nullptr;
    }

    void scrub_buffer(char* buf, size_t len) {
        if (buf == nullptr) {
            return;
        }
        volatile char* v = buf;
        for (size_t i = 0; i < len; i++) {
            v[i] = 0;
        }
    }

    bool is_config_portal_active() {
        return wifiManager.getConfigPortalActive();
    }

    String get_soft_ap_ip() {
        return WiFi.softAPIP().toString();
    }

    /**
     * Safely extracts SSID (up to 32 bytes, not necessarily NUL-terminated) and
     * PSK (up to 64 bytes, not necessarily NUL-terminated) from wifi_config_t.
     */
    void extract_sta_credentials(const wifi_config_t &conf, char* ssid_out, size_t ssid_out_size, char* pass_out, size_t pass_out_size) {
        size_t ssid_len = strnlen(reinterpret_cast<const char*>(conf.sta.ssid), sizeof(conf.sta.ssid));
        if (ssid_len >= ssid_out_size) {
            ssid_len = ssid_out_size - 1;
        }
        memcpy(ssid_out, conf.sta.ssid, ssid_len);
        ssid_out[ssid_len] = '\0';

        size_t pass_len = strnlen(reinterpret_cast<const char*>(conf.sta.password), sizeof(conf.sta.password));
        if (pass_len >= pass_out_size) {
            pass_len = pass_out_size - 1;
        }
        memcpy(pass_out, conf.sta.password, pass_len);
        pass_out[pass_len] = '\0';
    }

    /**
     * Rejects APs whose authentication mode is incompatible with the stored credential
     * (prevents downgrading to rogue open APs or selecting Enterprise EAP networks).
     */
    bool is_auth_compatible(wifi_auth_mode_t auth, bool has_password) {
        if (auth == WIFI_AUTH_WPA2_ENTERPRISE) {
            return false;
        }
        if (has_password) {
            return auth != WIFI_AUTH_OPEN;
        }
        return auth == WIFI_AUTH_OPEN;
    }

    /**
     * Migrates any previously persisted BSSID/channel pinning out of NVS.
     * Must be called AFTER WiFi driver initialization (e.g., after autoConnect()).
     */
    void migrate_saved_ap_policy() {
        WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
        WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);

        wifi_config_t conf;
        memset(&conf, 0, sizeof(conf));
        if (esp_wifi_get_config(WIFI_IF_STA, &conf) != ESP_OK) {
            return;
        }

        bool needs_migration = conf.sta.bssid_set ||
                               conf.sta.channel != 0 ||
                               conf.sta.scan_method != WIFI_ALL_CHANNEL_SCAN ||
                               conf.sta.sort_method != WIFI_CONNECT_AP_BY_SIGNAL;

        if (conf.sta.ssid[0] != '\0' && needs_migration) {
            conf.sta.bssid_set = false;
            memset(conf.sta.bssid, 0, sizeof(conf.sta.bssid));
            conf.sta.channel = 0;
            conf.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
            conf.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
            if (esp_wifi_set_storage(WIFI_STORAGE_FLASH) == ESP_OK &&
                esp_wifi_set_config(WIFI_IF_STA, &conf) == ESP_OK) {
                JSONPRINT("Migrated saved WiFi config to unpinned ALL_CHANNEL_SCAN + BY_SIGNAL");
            }
        }
    }

    /**
     * Clears any temporary RAM-only BSSID/channel lock so auto-reconnect can roam freely.
     * Uses explicit WIFI_STORAGE_RAM guard so NVS flash is never written on disconnect.
     */
    void clear_ram_bssid_pin() {
        WifiRamStorageGuard ram_guard;
        if (!ram_guard.active) {
            return;
        }
        wifi_config_t conf;
        memset(&conf, 0, sizeof(conf));
        if (esp_wifi_get_config(WIFI_IF_STA, &conf) != ESP_OK) {
            return;
        }
        if (conf.sta.bssid_set || conf.sta.channel != 0) {
            conf.sta.bssid_set = false;
            memset(conf.sta.bssid, 0, sizeof(conf.sta.bssid));
            conf.sta.channel = 0;
            conf.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
            conf.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
            if (esp_wifi_set_config(WIFI_IF_STA, &conf) == ESP_OK) {
                JSONDEBUG("Cleared temporary RAM BSSID/channel pin");
            }
        }
    }

    void on_wifi_event(WiFiEvent_t event, WiFiEventInfo_t info) {
        if (event == WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
            DIAG::stats.wifi_disc.fetch_add(1);
            DIAG::stats.last_wifi_reason.store(info.wifi_sta_disconnected.reason);
            wifi_needs_unpin.store(true);
        }
    }

    /**
     * One-shot boot-time BSSID optimization with:
     *  - bounded NUL-safe credential extraction (no password leakage)
     *  - directed active scan including hidden SSIDs
     *  - auth compatibility check (rejects open/Enterprise mismatches)
     *  - channel validation (2.4 GHz ch 1..14)
     *  - immediate scanDelete() before reconnect to free heap
     *  - RSSI hysteresis to prevent AP flapping
     *  - non-persistent BSSID connect with mandatory unpinned fallback
     */
    void optimize_best_bssid_for_current_ssid() {
        if (WiFi.getMode() != WIFI_MODE_STA || WiFi.status() != WL_CONNECTED) {
            JSONPRINT("WiFi not connected in STA mode, skipping BSSID optimization");
            return;
        }

        wifi_config_t conf;
        memset(&conf, 0, sizeof(conf));
        if (esp_wifi_get_config(WIFI_IF_STA, &conf) != ESP_OK) {
            JSONPRINT("Could not read saved WiFi config");
            return;
        }

        char target_ssid[33] = {};
        char target_pass[65] = {};
        SecretScrubber pass_guard(target_pass, sizeof(target_pass));
        extract_sta_credentials(conf, target_ssid, sizeof(target_ssid), target_pass, sizeof(target_pass));

        if (target_ssid[0] == '\0') {
            JSONPRINT("No saved SSID, skipping BSSID optimization");
            return;
        }
        bool has_password = (target_pass[0] != '\0');

        const uint8_t* cur_bssid_ptr = WiFi.BSSID();
        if (cur_bssid_ptr == nullptr) {
            JSONPRINT("Current BSSID unavailable, skipping BSSID optimization");
            return;
        }
        uint8_t current_bssid[6];
        memcpy(current_bssid, cur_bssid_ptr, sizeof(current_bssid));
        int32_t current_rssi = WiFi.RSSI();
        if (current_rssi >= WIFI_BSSID_GOOD_RSSI_DBM) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Current RSSI %ld dBm >= %d dBm; skipping BSSID scan",
                     static_cast<long>(current_rssi), WIFI_BSSID_GOOD_RSSI_DBM);
            JSONPRINT(msg);
            return;
        }

        char logbuf[128];
        snprintf(logbuf, sizeof(logbuf), "Scanning for best BSSID (current RSSI %ld dBm)", static_cast<long>(current_rssi));
        JSONPRINT(logbuf);

        // Directed active scan including hidden SSIDs to minimize airtime & heap usage
        int16_t n = WiFi.scanNetworks(false, true, false, WIFI_SCAN_MAX_MS_PER_CHAN, 0, target_ssid);
        if (n == WIFI_SCAN_RUNNING) {
            JSONPRINT("WiFi scan already running, skipping BSSID optimization");
            return;
        }
        if (n <= 0) {
            JSONPRINT(n == WIFI_SCAN_FAILED ? "WiFi scan failed" : "No matching SSID found during scan");
            WiFi.scanDelete();
            return;
        }

        int16_t count = (n > 255) ? 255 : n;
        bool found_best = false;
        int32_t best_rssi = -1000;
        int32_t best_channel = 0;
        uint8_t best_bssid[6] = {};

        for (int16_t i = 0; i < count; i++) {
            uint8_t idx = static_cast<uint8_t>(i);
            const uint8_t* cand_bssid = WiFi.BSSID(idx);
            if (cand_bssid == nullptr) {
                continue;
            }

            int32_t cand_ch = WiFi.channel(idx);
            if (cand_ch < 1 || cand_ch > 14) {
                continue;
            }

            if (WiFi.SSID(idx) != target_ssid) {
                continue;
            }

            wifi_auth_mode_t auth = WiFi.encryptionType(idx);
            if (!is_auth_compatible(auth, has_password)) {
                snprintf(logbuf, sizeof(logbuf),
                         "Ignoring incompatible AP %02X:%02X:%02X:%02X:%02X:%02X auth=%d",
                         cand_bssid[0], cand_bssid[1], cand_bssid[2],
                         cand_bssid[3], cand_bssid[4], cand_bssid[5],
                         static_cast<int>(auth));
                JSONDEBUG(logbuf);
                continue;
            }

            int32_t cand_rssi = WiFi.RSSI(idx);
            snprintf(logbuf, sizeof(logbuf),
                     "Candidate %02X:%02X:%02X:%02X:%02X:%02X ch=%ld rssi=%ld",
                     cand_bssid[0], cand_bssid[1], cand_bssid[2],
                     cand_bssid[3], cand_bssid[4], cand_bssid[5],
                     static_cast<long>(cand_ch), static_cast<long>(cand_rssi));
            JSONPRINT(logbuf);

            if (!found_best || cand_rssi > best_rssi) {
                found_best = true;
                best_rssi = cand_rssi;
                best_channel = cand_ch;
                memcpy(best_bssid, cand_bssid, sizeof(best_bssid));
            }
        }

        // Release scan result memory BEFORE reconnecting
        WiFi.scanDelete();

        if (!found_best) {
            JSONPRINT("No compatible BSSID candidate found during scan");
            return;
        }

        if (memcmp(current_bssid, best_bssid, sizeof(current_bssid)) == 0) {
            JSONPRINT("Already connected to best BSSID");
            return;
        }

        if (best_rssi < current_rssi + WIFI_BSSID_SWITCH_HYSTERESIS_DBM) {
            snprintf(logbuf, sizeof(logbuf),
                     "Keeping current BSSID (current=%ld dBm, best=%ld dBm, hysteresis=%d dB)",
                     static_cast<long>(current_rssi), static_cast<long>(best_rssi),
                     WIFI_BSSID_SWITCH_HYSTERESIS_DBM);
            JSONPRINT(logbuf);
            return;
        }

        snprintf(logbuf, sizeof(logbuf),
                 "Switching to %02X:%02X:%02X:%02X:%02X:%02X ch=%ld rssi=%ld",
                 best_bssid[0], best_bssid[1], best_bssid[2],
                 best_bssid[3], best_bssid[4], best_bssid[5],
                 static_cast<long>(best_channel), static_cast<long>(best_rssi));
        JSONPRINT(logbuf);

        // Explicit RAM storage guard so temporary BSSID pinning is never persisted to NVS
        WifiRamStorageGuard ram_guard;
        if (!ram_guard.active) {
            JSONPRINT("WARNING: Could not switch WiFi storage to RAM; skipping BSSID switch");
            return;
        }
        WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
        WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);

        WiFi.disconnect(false, false);
        delay(200);

        WiFi.begin(target_ssid, has_password ? target_pass : nullptr, best_channel, best_bssid, true);

        unsigned long start = millis();
        while (WiFi.status() != WL_CONNECTED && (millis() - start < WIFI_BSSID_RECONNECT_TIMEOUT_MS)) {
            delay(100);
        }

        if (WiFi.status() == WL_CONNECTED) {
            const uint8_t* new_bssid = WiFi.BSSID();
            if (new_bssid != nullptr) {
                snprintf(logbuf, sizeof(logbuf),
                         "Reconnected to %02X:%02X:%02X:%02X:%02X:%02X rssi=%ld",
                         new_bssid[0], new_bssid[1], new_bssid[2],
                         new_bssid[3], new_bssid[4], new_bssid[5],
                         static_cast<long>(WiFi.RSSI()));
                JSONPRINT(logbuf);
            }
        } else {
            JSONPRINT("BSSID-specific reconnect failed; falling back to unpinned auto-select");
            WiFi.disconnect(false, false);
            delay(100);
            WiFi.begin(target_ssid, has_password ? target_pass : nullptr, 0, nullptr, true);

            start = millis();
            while (WiFi.status() != WL_CONNECTED && (millis() - start < WIFI_BSSID_RECONNECT_TIMEOUT_MS)) {
                delay(100);
            }
            if (WiFi.status() == WL_CONNECTED) {
                JSONPRINT("Unpinned fallback WiFi reconnect succeeded");
            } else {
                JSONPRINT("Unpinned fallback WiFi reconnect pending in background");
            }
        }
    }
    
    /**
     * Atomically writes a config file to LittleFS using a temporary file + rename.
     * @param filename Filename
     * @param value Value
    */
    void save_config_file(const char* filename, const char *value) {
        if (filename == nullptr || value == nullptr) {
            return;
        }
        String tmp_path = String(filename) + ".tmp";
        File file = LittleFS.open(tmp_path.c_str(), FILE_WRITE, true);
        if (!file) {
            JSONPRINT("ERROR: Could not open temp config file for write");
            return;
        }
        size_t expected = strlen(value);
        size_t written = file.print(value);
        file.flush();
        file.close();

        if (written != expected) {
            LittleFS.remove(tmp_path.c_str());
            JSONPRINT("ERROR: Incomplete config write; keeping previous file");
            return;
        }

        if (LittleFS.exists(filename)) {
            LittleFS.remove(filename);
        }
        if (!LittleFS.rename(tmp_path.c_str(), filename)) {
            LittleFS.remove(tmp_path.c_str());
            JSONPRINT("ERROR: Failed to commit config file rename");
        }
    }

    /**
     * Reads a config file's content from LittleFS with size cap and explicit close().
     * @param filename Filename
     * @param s Read Value
     * @param max_len Maximum allowed length in bytes
     * @return true if read was successful
    */
    bool read_config_file(const char* filename, String *s, size_t max_len) {
        if (filename == nullptr || s == nullptr) {
            return false;
        }
        File file = LittleFS.open(filename, FILE_READ);
        if (!file || file.isDirectory()) {
            if (file) {
                file.close();
            }
            return false;
        }
        size_t size = file.size();
        if (size == 0 || size > max_len) {
            file.close();
            return false;
        }
        *s = file.readString();
        file.close();
        while (s->endsWith("\r") || s->endsWith("\n")) {
            s->remove(s->length() - 1);
        }
        return s->length() > 0;
    }

    /**
     * WiFiManager Callback, executed when parameters changed.
    */
    void on_save() {
        shouldSaveConfig = true;
    }

    /** Returns MQTT broker host*/
    const char* mqtt_server() {
        return custom_mqtt_server.getValue();
    }

    /** Returns validated MQTT broker port*/
    int mqtt_port() {
        const char* strvalue = custom_mqtt_port.getValue();
        if (strvalue == nullptr || strvalue[0] == '\0') {
            return mqtt_tls() ? DEFAULT_MQTT_TLS_PORT : DEFAULT_MQTT_PLAIN_PORT;
        }
        char* endptr = nullptr;
        long port = strtol(strvalue, &endptr, 10);
        if (endptr == strvalue || *endptr != '\0' || port < 1 || port > 65535) {
            return mqtt_tls() ? DEFAULT_MQTT_TLS_PORT : DEFAULT_MQTT_PLAIN_PORT;
        }
        return static_cast<int>(port);
    }

    /** Returns true if MQTT TLS mode is enabled */
    bool mqtt_tls() {
        const char* value = custom_mqtt_tls.getValue();
        return value != nullptr && strcmp(value, "enabled") == 0;
    }

    /** Returns MQTT Username*/
    const char* mqtt_user() {
        return custom_mqtt_user.getNullableValue();
    }

    /** Returns MQTT Password*/
    const char* mqtt_password() {
        return (saved_mqtt_password[0] != '\0') ? saved_mqtt_password : nullptr;
    }

    /** Returns MQTT topic where bus data is sent to (bus rx, MQTT tx)*/
    const char* mqtt_topic_bus_rx() {
        return custom_mqtt_topic_bus_rx.getValue();
    }

    /** Returns MQTT topic where MQTT data is sent to the bus (MQTT rx, bus tx)*/
    const char* mqtt_topic_bus_tx() {
        return custom_mqtt_topic_bus_tx.getValue();
    }

    /** Returns true if Home Assistant MQTT Auto-Discovery is enabled */
    bool ha_discovery() {
        const char* value = custom_ha_discovery.getValue();
        return value != nullptr && strcmp(value, "enabled") == 0;
    }

    /** Returns true if debug mode is enabled */
    bool debug() {
        const char* value = custom_debug.getValue();
        return value != nullptr && strcmp(value, "enabled") == 0;
    }

    /** Returns true if Tasmota-style WebPortal HTTP Basic Auth is enabled */
    bool web_auth_enabled() {
        return get_web_password() != nullptr;
    }

    /** Clears persisted Web Admin Password via Serial recovery and restarts */
    void clear_web_password() {
        if (LittleFS.begin(false)) {
            if (LittleFS.exists("/custom_web_password")) {
                LittleFS.remove("/custom_web_password");
            }
            LittleFS.end();
        }
        scrub_buffer(saved_web_password, sizeof(saved_web_password));
        custom_web_password.setValue("", WEB_AUTH_PASSWORD_MAX_LEN);
        if (DEFAULT_WEB_AUTH_PASSWORD[0] != '\0') {
            JSONPRINT("Web Admin Password cleared via Serial (note: build-time DEFAULT_WEB_AUTH_PASSWORD is set); restarting");
        } else {
            JSONPRINT("Web Admin Password cleared via Serial; restarting");
        }
        ESP.restart();
    }

    /** Returns io number of selected RX method*/
    uint8_t rx_pin() {
        const char* value = custom_rx_pin.getValue();

        if (!strcmp(value, RX_PIN_22_NAME)) {
            return RX_PIN_22_NUM;
        } else if (!strcmp(value, RX_PIN_21_NAME)) {
            return RX_PIN_21_NUM;
        } else if (!strcmp(value, RX_PIN_12_NAME)) {
            return RX_PIN_12_NUM;
        } else if (!strcmp(value, RX_PIN_32_NAME)) {
            return RX_PIN_32_NUM;
        }
        return RX_PIN_22_NUM;
    }

    /** Returns DAC value for RX comparator*/
    float rx_sensitivity() {
        const char* value = custom_rx_sens.getValue();
        if (!strcmp(value, RX_SENS_LOW_NAME)) {
            return RX_SENS_LOW_NUM;
        } else if (!strcmp(value, RX_SENS_MED_NAME)) {
            return RX_SENS_MED_NUM;
        } else if (!strcmp(value, RX_SENS_HIGH_NAME)) {
            return RX_SENS_HIGH_NUM;
        }
        return RX_SENS_MED_NUM;
    }

    static void apply_secret_field(const char* submitted, const char* path, char* saved, size_t saved_size) {
        if (submitted == nullptr || submitted[0] == '\0') {
            return; // Empty input keeps existing secret
        }
        if (strcmp(submitted, "-") == 0) {
            scrub_buffer(saved, saved_size);
            if (LittleFS.exists(path)) {
                LittleFS.remove(path);
            }
            return;
        }
        size_t len = strnlen(submitted, saved_size - 1);
        scrub_buffer(saved, saved_size);
        memcpy(saved, submitted, len);
        saved[len] = '\0';
        save_config_file(path, saved);
    }

    void setup() {
        String filevalue;

        scrub_buffer(saved_mqtt_password, sizeof(saved_mqtt_password));
        scrub_buffer(saved_web_password, sizeof(saved_web_password));
        if (DEFAULT_WEB_AUTH_PASSWORD[0] != '\0') {
            strncpy(saved_web_password, DEFAULT_WEB_AUTH_PASSWORD, WEB_AUTH_PASSWORD_MAX_LEN);
            saved_web_password[WEB_AUTH_PASSWORD_MAX_LEN] = '\0';
        }

        // Try mounting without formatting first so transient errors never wipe config/CA
        bool filesystem_mounted = LittleFS.begin(false);
        if (!filesystem_mounted) {
            JSONPRINT("WARNING: LittleFS mount failed; attempting format");
            filesystem_mounted = LittleFS.begin(true);
        }
        if (filesystem_mounted) {
            if (read_config_file("/custom_mqtt_server", &filevalue, MQTT_SERVER_MAX_LEN)) {
                custom_mqtt_server.setValue(filevalue.c_str(), MQTT_SERVER_MAX_LEN);
            }

            if (read_config_file("/custom_mqtt_port", &filevalue, MQTT_PORT_MAX_LEN)) {
                custom_mqtt_port.setValue(filevalue.c_str(), MQTT_PORT_MAX_LEN);
            }

            if (read_config_file("/custom_mqtt_tls", &filevalue, 10)) {
                custom_mqtt_tls.setValue(filevalue.c_str(), 10);
            } else {
                custom_mqtt_tls.setValue(DEFAULT_MQTT_TLS, 10);
            }

            if (read_config_file("/custom_mqtt_user", &filevalue, MQTT_USER_MAX_LEN)) {
                custom_mqtt_user.setValue(filevalue.c_str(), MQTT_USER_MAX_LEN);
            }

            if (read_config_file("/custom_mqtt_password", &filevalue, MQTT_PASSWORD_MAX_LEN)) {
                strncpy(saved_mqtt_password, filevalue.c_str(), MQTT_PASSWORD_MAX_LEN);
                saved_mqtt_password[MQTT_PASSWORD_MAX_LEN] = '\0';
            }

            if (read_config_file("/custom_mqtt_topic_bus_rx", &filevalue, MQTT_TOPIC_MAX_LEN)) {
                custom_mqtt_topic_bus_rx.setValue(filevalue.c_str(), MQTT_TOPIC_MAX_LEN);
            }

            if (read_config_file("/custom_mqtt_topic_bus_tx", &filevalue, MQTT_TOPIC_MAX_LEN)) {
                custom_mqtt_topic_bus_tx.setValue(filevalue.c_str(), MQTT_TOPIC_MAX_LEN);
            }

            if (read_config_file("/custom_ha_discovery", &filevalue, 10)) {
                custom_ha_discovery.setValue(filevalue.c_str(), 10);
            } else {
                custom_ha_discovery.setValue(DEFAULT_HA_DISCOVERY, 10);
            }

            if (read_config_file("/custom_debug", &filevalue, 10)) {
                custom_debug.setValue(filevalue.c_str(), 10);
            }

            if (read_config_file("/custom_rx_pin", &filevalue, 40)) {
                custom_rx_pin.setValue(filevalue.c_str(), 40);
            }

            if (read_config_file("/custom_rx_sens", &filevalue, 40)) {
                custom_rx_sens.setValue(filevalue.c_str(), 40);
            }

            if (read_config_file("/custom_web_password", &filevalue, WEB_AUTH_PASSWORD_MAX_LEN)) {
                strncpy(saved_web_password, filevalue.c_str(), WEB_AUTH_PASSWORD_MAX_LEN);
                saved_web_password[WEB_AUTH_PASSWORD_MAX_LEN] = '\0';
            }

            LittleFS.end();
        } else {
            JSONPRINT("Could not mount filesystem on load");
        }

        wifiManager.setTitle("GDoor");
        
        wifiManager.setCustomHeadElement("<style>h1 { color: transparent; background-repeat: no-repeat; background-size: contain; aspect-ratio: 596 / 351; margin: auto; max-width: 260px; background-image: url(\"data:image/svg+xml,%0A%3Csvg xmlns='http://www.w3.org/2000/svg' width='595.95' height='350.96'%3E%3Cg transform='translate(-103.32 -163.52)'%3E%3Crect width='595.95' height='350.96' x='103.32' y='163.53' fill='%23f60' rx='16.72' ry='13.98'/%3E%3Crect width='160.23' height='279.15' x='151.22' y='197.69' fill='none' stroke='%23fff' stroke-dashoffset='32.13' stroke-linecap='round' stroke-linejoin='round' stroke-miterlimit='11.7' stroke-width='18.9' rx='18.9' ry='18.9'/%3E%3Cpath stroke='%23666' stroke-dashoffset='32.13' stroke-linecap='round' stroke-linejoin='round' stroke-miterlimit='11.7' stroke-width='21.92' d='M176.05 811.8h49.4v70q-11.6 3.8-23.4 5.6-11.8 1.8-26.8 1.8-22.2 0-37.4-8.8-15.2-9-23.2-25.4-7.8-16.6-7.8-39.2 0-22.4 8.8-38.8t25.2-25.4q16.6-9.2 40-9.2 12 0 22.6 2.2 10.8 2.2 20 6.2l-6.8 15.6q-7.6-3.4-17.2-5.8-9.4-2.4-19.6-2.4-25.6 0-40 15.4-14.2 15.4-14.2 42.2 0 17 5.4 30.2 5.6 13 17.4 20.4 11.8 7.2 31 7.2 9.4 0 16-1t12-2.4v-42.4h-31.4z' aria-label='G' style='shape-padding:.90503' transform='matrix(.8771 0 0 1.00886 86.59 -447.81)'/%3E%3Cpath stroke='%23e6e6e6' stroke-dashoffset='32.13' stroke-linecap='round' stroke-linejoin='round' stroke-miterlimit='11.7' stroke-width='11.77' d='M364.63 463.67q0 21.47-11.74 32.39-11.63 10.8-32.5 10.8h-23.61v-84.7h26.1q12.8 0 22.18 4.74 9.37 4.74 14.47 14 5.1 9.13 5.1 22.77zm-11.27.36q0-16.97-8.42-24.8-8.3-7.94-23.6-7.94h-13.89v66.43h11.51q34.4 0 34.4-33.7zm83.87 10.91q0 15.78-8.07 24.44-7.94 8.66-21.59 8.66-8.42 0-15.06-3.8-6.53-3.91-10.32-11.27-3.8-7.47-3.8-18.03 0-15.78 7.95-24.32 7.95-8.54 21.59-8.54 8.66 0 15.18 3.92 6.65 3.8 10.33 11.15 3.8 7.23 3.8 17.8zm-48.04 0q0 11.27 4.39 17.91 4.5 6.53 14.23 6.53 9.61 0 14.12-6.53 4.5-6.64 4.5-17.9 0-11.28-4.5-17.68-4.51-6.41-14.24-6.41-9.72 0-14.11 6.4-4.4 6.41-4.4 17.68zm119.81 0q0 15.78-8.07 24.44-7.94 8.66-21.59 8.66-8.42 0-15.06-3.8-6.53-3.91-10.32-11.27-3.8-7.47-3.8-18.03 0-15.78 7.95-24.32 7.95-8.54 21.59-8.54 8.66 0 15.18 3.92 6.65 3.8 10.32 11.15 3.8 7.23 3.8 17.8zm-48.04 0q0 11.27 4.39 17.91 4.5 6.53 14.23 6.53 9.6 0 14.12-6.53 4.5-6.64 4.5-17.9 0-11.28-4.5-17.68-4.51-6.41-14.24-6.41t-14.11 6.4q-4.4 6.41-4.4 17.68zm94.18-32.86c1.2 0 2.46.08 3.8.24 1.42.08 2.65.24 3.68.47l-1.3 9.61a34.33 34.33 0 0 0-6.89-.83c-3.24 0-6.28.91-9.13 2.73a19.1 19.1 0 0 0-6.88 7.47c-1.66 3.17-2.5 6.88-2.5 11.16v33.92H525.5v-63.58h8.54l1.19 11.62-1.86 10.93c2.05-3.48 7.04-17.41 10.28-19.94a18.15 18.15 0 0 1 11.5-3.8h0Z' aria-label='Door' transform='scale(1.12946 .88538)'/%3E%3C/g%3E%3C/svg%3E\"); }</style>");
        wifiManager.setBackButton(true);
        
        wifiManager.addParameter(&custom_mqtt_server);
        wifiManager.addParameter(&custom_mqtt_port);
        wifiManager.addParameter(&custom_mqtt_tls);
        wifiManager.addParameter(&custom_mqtt_user);
        wifiManager.addParameter(&custom_mqtt_password);
        wifiManager.addParameter(&custom_mqtt_topic_bus_rx);
        wifiManager.addParameter(&custom_mqtt_topic_bus_tx);
        wifiManager.addParameter(&custom_ha_discovery);
        wifiManager.addParameter(&custom_debug);
        wifiManager.addParameter(&custom_rx_pin);
        wifiManager.addParameter(&custom_rx_sens);
        wifiManager.addParameter(&custom_web_password);

        wifiManager.setWebServerCallback([]() {
            if (wifiManager.server) {
                // WebServer::~WebServer() takes ownership and deletes registered handlers.
                wifiManager.server->addHandler(new WebAuthGuardHandler(
                    DEFAULT_WEB_AUTH_USER,
                    get_web_password,
                    is_config_portal_active,
                    get_soft_ap_ip
                ));
                // Protected lightweight JSON diagnostics (zero continuous runtime/MQTT overhead)
                wifiManager.server->on("/diag", HTTP_GET, []() {
                    if (!wifiManager.server) {
                        return;
                    }
                    char buf[640];
                    int32_t rssi = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : 0;
                    DIAG::format_json(buf, sizeof(buf), MQTT_HELPER::is_connected(), MQTT_HELPER::outbox_count(), rssi);
                    wifiManager.server->sendHeader(F("Cache-Control"), F("no-store"));
                    wifiManager.server->send(200, F("application/json"), buf);
                });
            }
        });

        if (web_auth_enabled()) {
            JSONPRINT("WebPortal HTTP Basic Auth enabled (user: " DEFAULT_WEB_AUTH_USER ")");
        } else {
            JSONPRINT("WARNING: WebPortal HTTP Auth disabled (set Web Admin Password in /param to protect WebPortal & OTA)");
        }

        wifiManager.setSaveConfigCallback(on_save);
        wifiManager.setSaveParamsCallback(on_save);

        wifiManager.setHostname("GDoor");
        wifiManager.setShowPassword(false);
        
        wifiManager.setBreakAfterConfig(true);
        wifiManager.setConfigPortalBlocking(false);
        wifiManager.setTimeout(300);
        std::vector<const char *> menu = {"wifi", "param", "sep", "update"};
        wifiManager.setMenu(menu);
        wifiManager.setDebugOutput(debug());
        wifiManager.setCleanConnect(true);

        WiFi.onEvent(on_wifi_event, WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
        WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
        WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);

        wifiManager.autoConnect(DEFAULT_WIFI_SSID, DEFAULT_WIFI_PASSWORD);
        migrate_saved_ap_policy();
        optimize_best_bssid_for_current_ssid();
        // Ignore disconnect event triggered intentionally during BSSID switch above
        wifi_needs_unpin.store(false);
        last_wifi_recovery_ms = millis();

        wifiManager.startWebPortal();
    }

    void loop() {
        wifiManager.process();

        if (wifi_needs_unpin.exchange(false)) {
            clear_ram_bssid_pin();
        }

        if (!wifiManager.getConfigPortalActive() &&
            WiFi.getMode() == WIFI_MODE_STA &&
            WiFi.status() != WL_CONNECTED) {
            unsigned long now = millis();
            if (now - last_wifi_recovery_ms >= WIFI_RECOVERY_INTERVAL_MS) {
                last_wifi_recovery_ms = now;
                JSONDEBUG("WiFi disconnected; clearing BSSID pin and attempting reconnect");
                clear_ram_bssid_pin();
                WiFi.reconnect();
            }
        }

        if (shouldSaveConfig) {
            shouldSaveConfig = false;
            bool filesystem_mounted = LittleFS.begin(true);
            if (filesystem_mounted) {
                save_config_file("/custom_mqtt_server", custom_mqtt_server.getValue());
                save_config_file("/custom_mqtt_port", custom_mqtt_port.getValue());
                save_config_file("/custom_mqtt_tls", custom_mqtt_tls.getValue());
                save_config_file("/custom_mqtt_user", custom_mqtt_user.getValue());
                apply_secret_field(custom_mqtt_password.getValue(), "/custom_mqtt_password", saved_mqtt_password, sizeof(saved_mqtt_password));
                custom_mqtt_password.setValue("", MQTT_PASSWORD_MAX_LEN);
                save_config_file("/custom_mqtt_topic_bus_rx", custom_mqtt_topic_bus_rx.getValue());
                save_config_file("/custom_mqtt_topic_bus_tx", custom_mqtt_topic_bus_tx.getValue());
                save_config_file("/custom_ha_discovery", custom_ha_discovery.getValue());
                save_config_file("/custom_debug", custom_debug.getValue());
                save_config_file("/custom_rx_pin", custom_rx_pin.getValue());
                save_config_file("/custom_rx_sens", custom_rx_sens.getValue());
                apply_secret_field(custom_web_password.getValue(), "/custom_web_password", saved_web_password, sizeof(saved_web_password));
                custom_web_password.setValue("", WEB_AUTH_PASSWORD_MAX_LEN);
                LittleFS.end();
                ESP.restart();
            } else {
                JSONPRINT("Could not mount filesystem");
            }
        }
    }
};
