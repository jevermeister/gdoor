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
#include "mqtt_helper.h"
#include "diag_helper.h"
#include "printer_helper.h"
#include "gdoor_data.h"
#include <MQTT.h>
#include <WiFi.h>
#include <NetworkClientSecure.h>
#include <LittleFS.h>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <new>
#include <strings.h>

#if __has_include("mqtt_ca_cert.h")
#include "mqtt_ca_cert.h"
#else
#define GDOOR_HAS_EMBEDDED_MQTT_CA 0
static const char *const GDOOR_MQTT_CA_CERT = nullptr;
#endif

#ifdef GDOOR_MQTT_TLS_INSECURE
#warning "GDOOR_MQTT_TLS_INSECURE is enabled! TLS certificate verification is disabled (DEBUG ONLY)."
#endif

/** 
 * Constructor for MQTT_PRINTER.
 * @param mqttClient the parent mqttClient, used to publish data
*/
MQTT_PRINTER::MQTT_PRINTER(MQTTClient *mqttClient) {
    this->mqttClient = mqttClient;
    this->buffer[0] = '\0';
}

/**
 * Sends out the collected data via Serial and MQTT (if available).
 * @param topic The MQTT topic to which the collected data is send.
*/
void MQTT_PRINTER::publish(const char *topic) {
    JSONDEBUG("MQTT_PRINTER publish()");
    const char *payload = this->read();
    if (topic != nullptr && topic[0] != '\0' && this->mqttClient->connected()) {
        this->mqttClient->publish(topic, payload);
    }
    PRINT(payload);
}

/**
 * Arduino IDE specific write function to implement print().
 * @param byte: Byte to write
 * @return Number of bytes written
*/
size_t MQTT_PRINTER::write(uint8_t byte) {
    if (index < BUFFER_SIZE) {
        this->buffer[index] = (char) byte;
        index = index + 1;
        return 1;
    } else {
        JSONDEBUG("!!WARNING MQTT_PRINTER OUTPUT OVERFLOW, LOSING DATA!!");
    }
    return 0;
}

/**
 * Function which returns collected data and resets the buffer.
 * @return null-terminated string of collected data
*/
char* MQTT_PRINTER::read() {
    JSONDEBUG("MQTT_PRINTER read()");
    if (this->index <= BUFFER_SIZE) {
        this->buffer[this->index] = '\0';
    } else {
        this->buffer[BUFFER_SIZE] = '\0';
    }
    this->index = 0;
    return this->buffer;
}

namespace MQTT_HELPER { //Namespace as we can only use it once
    struct OutboxItem {
        char payload[MQTT_OUTBOX_PAYLOAD_MAX + 1];
        unsigned long queued_ms;
        unsigned long next_try_ms;
        uint8_t attempts;
        bool send_idle_after;
    };

    WiFiClient plainClient;
    NetworkClientSecure* secureClient = nullptr;
    MQTTClient mqttClient(MQTT_READ_BUF_SIZE, MQTT_WRITE_BUF_SIZE);

    char broker_host[MQTT_SERVER_MAX_LEN + 1] = {};
    int broker_port = DEFAULT_MQTT_PLAIN_PORT;
    bool tls_enabled = false;
    bool tls_ready = false;
    bool mqtt_configured = false;

    char safe_rx_topic[MQTT_TOPIC_MAX_LEN + 1] = DEFAULT_MQTT_TOPIC_BUS_TX;
    char safe_tx_topic[MQTT_TOPIC_MAX_LEN + 1] = DEFAULT_MQTT_TOPIC_BUS_RX;
    const char* rx_topic_name = safe_rx_topic; // Which callback topic (to bus)
    const char* tx_topic_name = safe_tx_topic; // Validated outgoing bus topic

    const char* user = nullptr;     // Username
    const char* password = nullptr; // Password
    char* runtime_ca_cert = nullptr;
    char mqtt_client_id[32] = "gdoor";

    MQTT_PRINTER printer(&mqttClient); // Printer, so that code can use the Arduino print functions

    OutboxItem outbox[MQTT_OUTBOX_SLOTS];
    uint8_t outbox_head = 0;
    uint8_t outbox_tail = 0;
    uint8_t outbox_len = 0;

    String received_mqtt_payload; // Global variable which stores received MQTT payload
    String empty("");             // Empty string, useful as global and fixed allocated value
    String availability_topic;    // Topic where availability is shown
    String last_sta_ip;           // Track IP to ignore redundant GOT_IP events

    bool new_string_available = false;
    bool needs_connect = true;
    bool new_connection_established = false;
    bool has_attempted_connect = false;
    bool ha_discovery_enabled = true;
    bool ha_online = false;

    unsigned long last_connect_attempt_ms = 0;
    unsigned long new_connection_at_ms = 0;
    unsigned long last_availability_ms = 0;
    uint32_t reconnect_delay_ms = MQTT_RECONNECT_INITIAL_MS;

    std::atomic<bool> wifi_got_ip{false};
    std::atomic<bool> wifi_disconnected{false};

    /**
     * Escapes a string for safe inclusion inside a JSON string literal.
     */
    String json_escape(const String &in) {
        String out;
        out.reserve(in.length() + 8);
        for (size_t i = 0; i < in.length(); i++) {
            unsigned char c = static_cast<unsigned char>(in[i]);
            switch (c) {
                case '\"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char esc[7];
                        snprintf(esc, sizeof(esc), "\\u%04x", c);
                        out += esc;
                    } else {
                        out += static_cast<char>(c);
                    }
                    break;
            }
        }
        return out;
    }

    /**
     * Validates an MQTT publish/subscribe topic (no wildcards or control/JSON-breaking chars).
     */
    bool is_valid_topic(const char* topic) {
        if (topic == nullptr || topic[0] == '\0') {
            return false;
        }
        size_t len = strnlen(topic, MQTT_TOPIC_MAX_LEN + 1);
        if (len == 0 || len > MQTT_TOPIC_MAX_LEN) {
            return false;
        }
        for (size_t i = 0; i < len; i++) {
            unsigned char c = static_cast<unsigned char>(topic[i]);
            if (c < 0x20 || c == 0x7F || c == '+' || c == '#' || c == '"' || c == '\\') {
                return false;
            }
        }
        return true;
    }

    void copy_validated_topic(char* dest, size_t dest_size, const char* candidate, const char* fallback, const char* label) {
        const char* chosen = candidate;
        if (!is_valid_topic(candidate)) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Invalid MQTT %s topic; falling back to default", label);
            JSONPRINT(msg);
            chosen = fallback;
        }
        strncpy(dest, chosen, dest_size - 1);
        dest[dest_size - 1] = '\0';
    }

    /**
     * Validates an ASCII PEM certificate buffer (rejects PRIVATE KEY and malformed input).
     */
    bool validate_ca_pem(const char* buf, size_t len) {
        if (buf == nullptr || len == 0 || len > MQTT_CA_MAX_SIZE) {
            return false;
        }
        for (size_t i = 0; i < len; i++) {
            unsigned char c = static_cast<unsigned char>(buf[i]);
            if (c != '\n' && c != '\r' && (c < 0x20 || c > 0x7E)) {
                return false;
            }
        }
        if (strstr(buf, "PRIVATE KEY") != nullptr) {
            return false;
        }
        if (strstr(buf, "-----BEGIN CERTIFICATE-----") == nullptr ||
            strstr(buf, "-----END CERTIFICATE-----") == nullptr) {
            return false;
        }
        return true;
    }

    /**
     * Loads an optional runtime Root CA PEM override from LittleFS (/mqtt_ca.pem).
     * Does NOT format LittleFS on failure.
     */
    void load_runtime_ca_from_littlefs() {
        if (runtime_ca_cert != nullptr) {
            delete[] runtime_ca_cert;
            runtime_ca_cert = nullptr;
        }

        if (!LittleFS.begin(false)) {
            return;
        }

        if (LittleFS.exists(MQTT_CA_LITTLEFS_PATH)) {
            File file = LittleFS.open(MQTT_CA_LITTLEFS_PATH, FILE_READ);
            if (file && !file.isDirectory()) {
                size_t size = file.size();
                if (size > 0 && size <= MQTT_CA_MAX_SIZE) {
                    char* buf = new (std::nothrow) char[size + 1];
                    if (buf != nullptr) {
                        size_t read_bytes = file.readBytes(buf, size);
                        buf[read_bytes] = '\0';
                        if (read_bytes == size && validate_ca_pem(buf, read_bytes)) {
                            runtime_ca_cert = buf;
                            char msg[96];
                            snprintf(msg, sizeof(msg), "Loaded MQTT Root CA from LittleFS (%u bytes)", static_cast<unsigned>(read_bytes));
                            JSONPRINT(msg);
                        } else {
                            delete[] buf;
                            JSONPRINT("ERROR: LittleFS MQTT CA file failed validation and was rejected");
                        }
                    } else {
                        JSONPRINT("ERROR: Out of memory loading MQTT CA from LittleFS");
                    }
                } else {
                    JSONPRINT("ERROR: LittleFS MQTT CA file size invalid");
                }
                file.close();
            } else {
                if (file) {
                    file.close();
                }
                JSONPRINT("ERROR: Could not open LittleFS MQTT CA file");
            }
        }

        LittleFS.end();
    }

    /**
     * Parses broker host/scheme and validates port.
     */
    void parse_broker_endpoint(const char* raw_server, int raw_port, bool use_tls) {
        tls_enabled = use_tls;
        broker_port = raw_port;
        broker_host[0] = '\0';
        mqtt_configured = false;

        if (raw_server == nullptr) {
            return;
        }

        // Trim leading whitespace
        while (*raw_server != '\0' && isspace(static_cast<unsigned char>(*raw_server))) {
            raw_server++;
        }

        bool scheme_forced_tls = false;
        if (strncasecmp(raw_server, "mqtts://", 8) == 0) {
            raw_server += 8;
            scheme_forced_tls = true;
        } else if (strncasecmp(raw_server, "tls://", 6) == 0) {
            raw_server += 6;
            scheme_forced_tls = true;
        } else if (strncasecmp(raw_server, "ssl://", 6) == 0) {
            raw_server += 6;
            scheme_forced_tls = true;
        } else if (strncasecmp(raw_server, "mqtt://", 7) == 0) {
            raw_server += 7;
        } else if (strncasecmp(raw_server, "tcp://", 6) == 0) {
            raw_server += 6;
        }

        if (scheme_forced_tls) {
            tls_enabled = true;
            if (!use_tls && (broker_port <= 0 || broker_port == DEFAULT_MQTT_PLAIN_PORT)) {
                broker_port = DEFAULT_MQTT_TLS_PORT;
                JSONPRINT("MQTT TLS scheme detected; upgrading port to 8883");
            }
        }

        // Copy up to path separator or max length
        size_t i = 0;
        while (raw_server[i] != '\0' && raw_server[i] != '/' && i < MQTT_SERVER_MAX_LEN) {
            broker_host[i] = raw_server[i];
            i++;
        }
        broker_host[i] = '\0';

        // Trim trailing whitespace
        while (i > 0 && isspace(static_cast<unsigned char>(broker_host[i - 1]))) {
            broker_host[i - 1] = '\0';
            i--;
        }

        if (broker_port < 1 || broker_port > 65535) {
            broker_port = tls_enabled ? DEFAULT_MQTT_TLS_PORT : DEFAULT_MQTT_PLAIN_PORT;
            char msg[80];
            snprintf(msg, sizeof(msg), "Invalid MQTT port; defaulting to %d", broker_port);
            JSONPRINT(msg);
        } else if (tls_enabled && broker_port == DEFAULT_MQTT_PLAIN_PORT) {
            JSONPRINT("WARNING: MQTT TLS enabled with port 1883 (expected 8883?)");
        }

        if (broker_host[0] != '\0' && strcmp(broker_host, DEFAULT_MQTT_SERVER) != 0) {
            mqtt_configured = true;
        } else {
            JSONPRINT("MQTT server not configured; skipping broker connections");
        }
    }

    void update_availability_and_client_id() {
        String mac = WiFi.macAddress();
        String mac_clean = mac;
        mac_clean.replace(":", "");
        mac_clean.toUpperCase();
        if (mac_clean.length() > 0 && mac_clean != "000000000000") {
            snprintf(mqtt_client_id, sizeof(mqtt_client_id), "gdoor-%s", mac_clean.c_str());
        } else {
            strncpy(mqtt_client_id, "gdoor", sizeof(mqtt_client_id) - 1);
            mqtt_client_id[sizeof(mqtt_client_id) - 1] = '\0';
        }

        String mac_under = mac;
        mac_under.replace(":", "_");
        availability_topic = "homeassistant/sensor/gdoor/data/config/" + mac_under;
    }

    void record_tls_error() {
        if (tls_enabled && secureClient != nullptr) {
            char tls_err[128] = {};
            int err_code = secureClient->lastError(tls_err, sizeof(tls_err));
            DIAG::stats.last_tls_err = static_cast<int32_t>(err_code);
            if (err_code != 0) {
                for (size_t i = 0; tls_err[i] != '\0'; i++) {
                    if (tls_err[i] == '"' || tls_err[i] == '\\' || tls_err[i] == '\r' || tls_err[i] == '\n') {
                        tls_err[i] = ' ';
                    }
                }
                char tmsg[192];
                snprintf(tmsg, sizeof(tmsg), "TLS lastError=%d %s", err_code, tls_err);
                JSONPRINT(tmsg);
            }
        }
    }

    bool publish_direct_no_serial(const char* payload) {
        if (payload == nullptr || payload[0] == '\0' || tx_topic_name[0] == '\0') {
            return false;
        }
        if (!mqttClient.connected()) {
            DIAG::stats.drop_nc += 1;
            return false;
        }
        DIAG::stats.pub_try += 1;
        bool ok = mqttClient.publish(tx_topic_name, payload);
        if (ok) {
            DIAG::stats.pub_ok += 1;
        } else {
            DIAG::stats.pub_fail += 1;
            DIAG::stats.last_mqtt_err = static_cast<int16_t>(mqttClient.lastError());
            record_tls_error();
        }
        return ok;
    }

    void publish_idle_after_event() {
        GDOOR_DATA_PROTOCOL idle_msg(NULL, true);
        printer.print("{");
        printer.print(idle_msg);
        printer.println("}");
        publish_direct(printer.read());
    }

    void evict_expired_outbox(unsigned long now) {
        while (outbox_len > 0 && (now - outbox[outbox_head].queued_ms > MQTT_OUTBOX_TTL_MS)) {
            outbox_head = static_cast<uint8_t>((outbox_head + 1) % MQTT_OUTBOX_SLOTS);
            outbox_len -= 1;
            DIAG::stats.drop_ttl += 1;
        }
    }

    void drain_outbox(unsigned long now) {
        evict_expired_outbox(now);
        if (outbox_len == 0 || !mqttClient.connected()) {
            return;
        }

        OutboxItem& head = outbox[outbox_head];
        if (static_cast<int32_t>(now - head.next_try_ms) < 0) {
            return;
        }

        DIAG::stats.pub_try += 1;
        bool ok = mqttClient.publish(tx_topic_name, head.payload, false, 1);
        if (ok) {
            DIAG::stats.pub_ok += 1;
            bool send_idle = head.send_idle_after;
            outbox_head = static_cast<uint8_t>((outbox_head + 1) % MQTT_OUTBOX_SLOTS);
            outbox_len -= 1;
            if (send_idle) {
                publish_idle_after_event();
            }
        } else {
            DIAG::stats.pub_fail += 1;
            DIAG::stats.last_mqtt_err = static_cast<int16_t>(mqttClient.lastError());
            record_tls_error();
            head.attempts += 1;
            if (head.attempts >= MQTT_OUTBOX_MAX_ATTEMPTS) {
                outbox_head = static_cast<uint8_t>((outbox_head + 1) % MQTT_OUTBOX_SLOTS);
                outbox_len -= 1;
                DIAG::stats.drop_retry += 1;
            } else {
                head.next_try_ms = now + MQTT_OUTBOX_RETRY_MS;
            }
        }
    }

    /**
     * Publishes Home Assistant MQTT discovery configuration with JSON escaping.
    */
    void send_ha_discovery() {
        String mac = WiFi.macAddress();
        String mac_clean = mac;
        mac_clean.replace(":", "_");
        availability_topic = "homeassistant/sensor/gdoor/data/config/" + mac_clean;

        String ip = WiFi.localIP().toString();

        String message;
        message.reserve(512);
        message += "{";
        message += "\"name\":\"Bus Data\",";
        message += "\"force_update\":true,";
        message += "\"icon\":\"mdi:door\",";
        message += "\"value_template\":\"{{ value_json.action }}\",";
        message += "\"device\":{";
        message += "\"name\":\"GDoor Adapter\",";
        message += "\"manufacturer\":\"GDoor Project\",";
        message += "\"sw_version\":\"" + json_escape(String(GDOOR_VERSION)) + "\",";
        message += "\"model\":\"ESP32 (" + json_escape(mac) + ")\",";
        message += "\"configuration_url\":\"http://" + json_escape(ip) + "\",";
        message += "\"ids\":\"gdoor_" + json_escape(mac_clean) + "\"";
        message += "},";
        message += "\"availability_topic\":\"" + json_escape(availability_topic) + "\",";
        message += "\"uniq_id\":\"gdoor_data_" + json_escape(mac_clean) + "\",";
        message += "\"state_topic\":\"" + json_escape(String(tx_topic_name)) + "\",";
        message += "\"json_attributes_topic\":\"" + json_escape(String(tx_topic_name)) + "\",";
        message += "\"command_topic\":\"" + json_escape(String(rx_topic_name)) + "\"";
        message += "}";

        mqttClient.publish("homeassistant/sensor/gdoor/data/config", message, true, 1);
    }

    void setWill() {
        update_availability_and_client_id();
        mqttClient.setWill(availability_topic.c_str(), "offline", true, 1);
    }

    /**
     * MQTT Callback function,
     * executes when a new String is received via a subscribed topic.
    */
    void on_message_received(String &topic, String &payload) {
        if (topic == "homeassistant/status") {
            if (ha_discovery_enabled && payload == "online") {
                ha_online = true;
            }
            return; // Never forward HA status messages to the door bus!
        }

        if (topic != rx_topic_name) {
            return;
        }

        if (payload.length() > (MAX_WORDLEN * 2 + 16)) {
            JSONDEBUG("Dropping oversized MQTT bus_tx payload");
            return;
        }

        received_mqtt_payload = payload;
        received_mqtt_payload.trim();
        if (received_mqtt_payload.length() > 0) {
            new_string_available = true;
        }
    }

    /**
     * Internal WiFi event callback (runs in WiFi event task context).
     * Keep minimal: only set atomic flags.
    */
    void on_wifi_event(WiFiEvent_t event, WiFiEventInfo_t info) {
        (void)info;
        if (event == WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_GOT_IP) {
            wifi_got_ip.store(true);
        } else if (event == WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
            wifi_disconnected.store(true);
        }
    }

    /**
     * Setup MQTT (plain TCP or TLS with Root CA verification).
     * Note: SNTP (configTime) is intentionally omitted because CONFIG_MBEDTLS_HAVE_TIME_DATE
     * is disabled in the prebuilt Arduino-ESP32 3.3.x SDK libraries.
    */
    void setup(const char* server, int port, bool use_tls, bool enable_ha_discovery, const char* username, const char* pw, const char* rx_topic, const char* tx_topic) {
        WiFi.onEvent(on_wifi_event, WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_GOT_IP);
        WiFi.onEvent(on_wifi_event, WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

        copy_validated_topic(safe_rx_topic, sizeof(safe_rx_topic), rx_topic, DEFAULT_MQTT_TOPIC_BUS_TX, "bus_tx");
        copy_validated_topic(safe_tx_topic, sizeof(safe_tx_topic), tx_topic, DEFAULT_MQTT_TOPIC_BUS_RX, "bus_rx");
        rx_topic_name = safe_rx_topic;
        tx_topic_name = safe_tx_topic;

        ha_discovery_enabled = enable_ha_discovery;
        JSONPRINT(ha_discovery_enabled ? "Home Assistant MQTT discovery enabled" : "Home Assistant MQTT discovery disabled");

        user = username;
        password = pw;

        parse_broker_endpoint(server, port, use_tls);
        update_availability_and_client_id();

        outbox_head = 0;
        outbox_tail = 0;
        outbox_len = 0;
        last_sta_ip = "";

        tls_ready = false;
        Client* transport = &plainClient;

        if (tls_enabled) {
            if (secureClient == nullptr) {
                secureClient = new (std::nothrow) NetworkClientSecure();
            }
            if (secureClient == nullptr) {
                JSONPRINT("ERROR: Out of memory allocating NetworkClientSecure");
                return;
            }

            // Arduino-ESP32 v3.x units:
            //   setConnectionTimeout -> milliseconds (TCP connect + SO_RCVTIMEO/SO_SNDTIMEO)
            //   setTimeout           -> milliseconds (Stream read timeout)
            //   setHandshakeTimeout  -> SECONDS (multiplied by 1000 internally!)
            secureClient->setConnectionTimeout(MQTT_TCP_TIMEOUT_MS);
            secureClient->setTimeout(MQTT_IO_TIMEOUT_MS);
            secureClient->setHandshakeTimeout(MQTT_TLS_HANDSHAKE_TIMEOUT_SEC);

            load_runtime_ca_from_littlefs();

            const char* active_ca = nullptr;
            if (runtime_ca_cert != nullptr) {
                active_ca = runtime_ca_cert;
            }
#if GDOOR_HAS_EMBEDDED_MQTT_CA
            else {
                active_ca = GDOOR_MQTT_CA_CERT;
            }
#endif

            if (active_ca != nullptr) {
                secureClient->setCACert(active_ca);
                tls_ready = true;
                JSONPRINT("MQTT TLS enabled with Root CA + SNI/hostname verification");
            } else {
#ifdef GDOOR_MQTT_TLS_INSECURE
                secureClient->setInsecure();
                tls_ready = true;
                JSONPRINT("WARNING: GDOOR_MQTT_TLS_INSECURE active - certificate validation DISABLED!");
#else
                tls_ready = false;
                JSONPRINT("ERROR: MQTT TLS requested but no Root CA found (fail closed). Provide certs/mqtt-ca.crt at build time or /mqtt_ca.pem on LittleFS.");
#endif
            }
            transport = secureClient;
        } else {
            JSONPRINT("MQTT configured in plaintext TCP mode (TLS disabled)");
        }

        mqttClient.begin(broker_host, broker_port, *transport);
        mqttClient.setOptions(MQTT_KEEPALIVE_SEC, true, MQTT_IO_TIMEOUT_MS);
        mqttClient.onMessage(on_message_received);

        needs_connect = true;
        has_attempted_connect = false;
        reconnect_delay_ms = MQTT_RECONNECT_INITIAL_MS;
    }

    /**
     * MQTT loop function,
     * needs to be executed in main loop().
    */
    void loop() {
        if (wifi_disconnected.exchange(false)) {
            if (tls_enabled && secureClient != nullptr) {
                secureClient->stop();
            }
            DIAG::stats.mqtt_disc += 1;
            needs_connect = true;
            new_connection_established = false;
            last_sta_ip = "";
        }

        if (wifi_got_ip.exchange(false)) {
            String cur_ip = WiFi.localIP().toString();
            if (!mqttClient.connected() || cur_ip != last_sta_ip) {
                needs_connect = true;
                has_attempted_connect = false;
                reconnect_delay_ms = MQTT_RECONNECT_INITIAL_MS;
            }
        }

        if (!mqtt_configured) {
            return;
        }

        if (tls_enabled && !tls_ready) {
            return; // Fail closed: never connect unverified without explicit debug flag
        }

        if (WiFi.getMode() != WIFI_MODE_STA || WiFi.status() != WL_CONNECTED) {
            return;
        }

        const unsigned long now = millis();

        if (needs_connect) {
            if (has_attempted_connect && (now - last_connect_attempt_ms < reconnect_delay_ms)) {
                return;
            }

            if (tls_enabled) {
                uint32_t max_alloc = ESP.getMaxAllocHeap();
                if (max_alloc < MQTT_MIN_TLS_HEAP_BYTES) {
                    char msg[96];
                    snprintf(msg, sizeof(msg), "WARNING: Low heap (%u max block) for TLS handshake; backing off", static_cast<unsigned>(max_alloc));
                    JSONPRINT(msg);
                    has_attempted_connect = true;
                    last_connect_attempt_ms = now;
                    reconnect_delay_ms = (reconnect_delay_ms >= MQTT_RECONNECT_MAX_MS / 2)
                                             ? MQTT_RECONNECT_MAX_MS
                                             : (reconnect_delay_ms * 2);
                    return;
                }
            }

            unsigned long connect_start = millis();
            JSONDEBUG("Attempting MQTT connection");
            update_availability_and_client_id();
            if (ha_discovery_enabled) {
                setWill();
            } else {
                mqttClient.clearWill();
            }

            if (mqttClient.connect(mqtt_client_id, user, password)) {
                unsigned long connect_ms = millis() - connect_start;
                DIAG::stats.mqtt_ok += 1;
                DIAG::stats.tls_ms_last = static_cast<uint32_t>(connect_ms);
                if (connect_ms > DIAG::stats.tls_ms_max) {
                    DIAG::stats.tls_ms_max = static_cast<uint32_t>(connect_ms);
                }
                DIAG::stats.last_mqtt_err = 0;
                DIAG::stats.last_mqtt_rc = static_cast<int16_t>(mqttClient.returnCode());
                DIAG::stats.last_tls_err = 0;
                last_sta_ip = WiFi.localIP().toString();

                JSONDEBUG("Successfully connected MQTT");
                if (!mqttClient.subscribe(rx_topic_name)) {
                    DIAG::stats.sub_fail += 1;
                    JSONPRINT("WARNING: Failed to subscribe to MQTT bus_tx command topic");
                }
                if (ha_discovery_enabled) {
                    if (!mqttClient.subscribe("homeassistant/status")) {
                        DIAG::stats.sub_fail += 1;
                        JSONPRINT("WARNING: Failed to subscribe to homeassistant/status");
                    }
                    send_ha_discovery();
                    mqttClient.publish(availability_topic, "online", true, 1);
                }

                needs_connect = false;
                has_attempted_connect = false;
                new_connection_established = true;
                new_connection_at_ms = millis();
                last_availability_ms = new_connection_at_ms;
                reconnect_delay_ms = MQTT_RECONNECT_INITIAL_MS;
            } else {
                unsigned long connect_ms = millis() - connect_start;
                DIAG::stats.mqtt_fail += 1;
                DIAG::stats.tls_ms_last = static_cast<uint32_t>(connect_ms);
                if (connect_ms > DIAG::stats.tls_ms_max) {
                    DIAG::stats.tls_ms_max = static_cast<uint32_t>(connect_ms);
                }
                DIAG::stats.last_mqtt_err = static_cast<int16_t>(mqttClient.lastError());
                DIAG::stats.last_mqtt_rc = static_cast<int16_t>(mqttClient.returnCode());

                // Measure backoff from the END of the failed attempt and log the actual pause
                uint32_t wait_ms = reconnect_delay_ms;
                has_attempted_connect = true;
                last_connect_attempt_ms = millis();

                char msg[160];
                snprintf(msg, sizeof(msg), "MQTT connect failed (lwmqtt=%d rc=%d retry_in_ms=%lu)",
                         static_cast<int>(DIAG::stats.last_mqtt_err),
                         static_cast<int>(DIAG::stats.last_mqtt_rc),
                         static_cast<unsigned long>(wait_ms));
                JSONPRINT(msg);

                if (tls_enabled && secureClient != nullptr) {
                    record_tls_error();
                    secureClient->stop(); // Release mbedTLS buffers cleanly
                }

                reconnect_delay_ms = (reconnect_delay_ms >= MQTT_RECONNECT_MAX_MS / 2)
                                         ? MQTT_RECONNECT_MAX_MS
                                         : (reconnect_delay_ms * 2);
                return;
            }
        }

        mqttClient.loop();
        if (!mqttClient.connected()) {
            JSONDEBUG("MQTT lost connection");
            DIAG::stats.mqtt_disc += 1;
            DIAG::stats.last_mqtt_err = static_cast<int16_t>(mqttClient.lastError());
            record_tls_error();
            if (tls_enabled && secureClient != nullptr) {
                secureClient->stop();
            }
            needs_connect = true;
            new_connection_established = false;
            has_attempted_connect = true;
            last_connect_attempt_ms = millis();
            reconnect_delay_ms = MQTT_RECONNECT_INITIAL_MS;
        } else {
            drain_outbox(millis());

            if (ha_discovery_enabled) {
                unsigned long post_now = millis();
                if (post_now - last_availability_ms >= MQTT_AVAILABILITY_INTERVAL_MS) {
                    last_availability_ms = post_now;
                    mqttClient.publish(availability_topic, "online", true, 1);
                }

                // Re-announce discovery and resend idle state when Home Assistant comes online
                if (ha_online) {
                    ha_online = false;
                    send_ha_discovery();
                    mqttClient.publish(availability_topic, "online", true, 1);
                    new_connection_established = true;
                    new_connection_at_ms = post_now;
                }
            } else {
                ha_online = false;
            }
        }
    }

    /**
     * Returns validated outgoing bus_rx topic (single source of truth matching HA discovery).
     */
    const char* bus_rx_topic() {
        return tx_topic_name;
    }

    /**
     * Prints a valid bus event to Serial and enqueues it for confirmed QoS-1 delivery.
     * Oversized payloads (e.g., debug raw arrays) bypass the fixed outbox via QoS 0.
     */
    bool enqueue_bus_event(const char* payload, bool is_ring) {
        if (payload == nullptr || payload[0] == '\0') {
            return false;
        }
        PRINT(payload);
        if (is_ring) {
            DIAG::stats.ring_count += 1;
        }

        size_t len = strlen(payload);
        if (len > MQTT_OUTBOX_PAYLOAD_MAX) {
            return publish_direct_no_serial(payload);
        }

        unsigned long now = millis();
        evict_expired_outbox(now);
        if (outbox_len >= MQTT_OUTBOX_SLOTS) {
            DIAG::stats.drop_full += 1;
            return false;
        }

        OutboxItem& slot = outbox[outbox_tail];
        memcpy(slot.payload, payload, len + 1);
        slot.queued_ms = now;
        slot.next_try_ms = now;
        slot.attempts = 0;
        slot.send_idle_after = true;
        outbox_tail = static_cast<uint8_t>((outbox_tail + 1) % MQTT_OUTBOX_SLOTS);
        outbox_len += 1;
        return true;
    }

    /**
     * Prints payload to Serial and sends it immediately with QoS 0 (non-queued).
     */
    bool publish_direct(const char* payload) {
        if (payload == nullptr || payload[0] == '\0') {
            return false;
        }
        PRINT(payload);
        return publish_direct_no_serial(payload);
    }

    bool is_connected() {
        return mqttClient.connected();
    }

    uint8_t outbox_count() {
        return outbox_len;
    }

    /**
     * If a new MQTT message is received, it can be retrieved via this function.
     * Trailing whitespaces of received data are removed.
     * @return String, if nothing was received, returns an empty String.
    */
    String& receive() {
        if (new_string_available) {
            new_string_available = false;
            return received_mqtt_payload;
        }
        return empty;
    }

    /** Returns true once after MQTT connection/HA restart after a short settle delay. */
    bool isNewConnection() {
        if (new_connection_established && (millis() - new_connection_at_ms >= MQTT_NEW_CONN_DELAY_MS)) {
            new_connection_established = false;
            return true;
        }
        return false;
    }

};
