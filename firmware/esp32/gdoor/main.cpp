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
#include <Arduino.h>
#include "src/gdoor.h"
#include "src/diag_helper.h"
#include "src/mqtt_helper.h"
#include "src/wifi_helper.h"
#include "src/printer_helper.h"
#include <cstring>

GDOOR_DATA_PROTOCOL gdoor_data_idle(NULL, true);

boolean debug = false; // Global variable to indicate if we are in debug mode (true)

/**
 * Function which parses user provided serial input
 * for commands and executes logic based on these commands.
 * @param input String with input from user.
 * @return boolean, true if a command was found, false if no valid command was found.
*/
boolean parse(String  &input) {
    if(input == "*debug") {
        debug = true;
        return true;
    } else if(input == "*normal") {
        debug = false;
        return true;
    } else if(input == "*clearwebauth") {
        WIFI_HELPER::clear_web_password();
        return true;
    }
    return false;
}

/**
 * Serializes a bus message into MQTT_HELPER::printer and returns the NUL-terminated buffer.
 */
static const char* format_bus_message(GDOOR_DATA_PROTOCOL &busmessage) {
    MQTT_HELPER::printer.print("{");
    MQTT_HELPER::printer.print(busmessage);
    MQTT_HELPER::printer.println("}");
    return MQTT_HELPER::printer.read();
}

void setup() {
    Serial.begin(115200);
    Serial.setTimeout(1);
    DIAG::init();
    JSONDEBUG("GDoor Setup start");
    
    WIFI_HELPER::setup();
    MQTT_HELPER::setup(WIFI_HELPER::mqtt_server(),
                       WIFI_HELPER::mqtt_port(),
                       WIFI_HELPER::mqtt_tls(),
                       WIFI_HELPER::ha_discovery(),
                       WIFI_HELPER::mqtt_user(),
                       WIFI_HELPER::mqtt_password(),
                       WIFI_HELPER::mqtt_topic_bus_tx(),
                       WIFI_HELPER::mqtt_topic_bus_rx());

    GDOOR::setRxThreshold(PIN_RX_THRESH, WIFI_HELPER::rx_sensitivity());
    GDOOR::setup(PIN_TX, PIN_TX_EN, WIFI_HELPER::rx_pin());

    debug = WIFI_HELPER::debug();

    JSONDEBUG("GDoor Setup done");
    JSONDEBUG("RX Pin: ");
    JSONDEBUG(WIFI_HELPER::rx_pin());
    JSONDEBUG("RX Sensitivity: ");
    JSONDEBUG(WIFI_HELPER::rx_sensitivity());
}

void loop() {
    WIFI_HELPER::loop();
    MQTT_HELPER::loop();
    GDOOR::loop();
    GDOOR_DATA* rx_data = GDOOR::read();

    // Output bus idle message on new MQTT connections to set a defined state
    if(MQTT_HELPER::isNewConnection()) {
        MQTT_HELPER::publish_direct(format_bus_message(gdoor_data_idle));
    }
    if(rx_data != NULL) {
        JSONDEBUG("Received data from bus");
        GDOOR_DATA_PROTOCOL busmessage = GDOOR_DATA_PROTOCOL(rx_data);
        if (rx_data->valid) {
            bool is_ring = (strcmp(busmessage.action, "BUTTON_RING") == 0 ||
                            strcmp(busmessage.action, "BUTTON_FLOOR") == 0);
            MQTT_HELPER::enqueue_bus_event(format_bus_message(busmessage), is_ring);
        } else if (debug) {
            MQTT_HELPER::publish_direct(format_bus_message(busmessage));
            MQTT_HELPER::publish_direct(format_bus_message(gdoor_data_idle));
        }
        JSONDEBUG("Output bus data via Serial and MQTT, done");

    } else if (!GDOOR::active()) { // Neither RX nor TX active,
        String str_received("");
        bool from_serial = false;
        if (Serial.available() > 0) { // let's check the serial port if something is in buffer
            str_received = Serial.readStringUntil('\n');
            if (str_received.length() > (MAX_WORDLEN * 2 + 16)) {
                str_received = "";
            }
            from_serial = true;
        } else {
            str_received = MQTT_HELPER::receive();
        }
        str_received.trim();    

        if(str_received.length() > 0) {
            if(from_serial && parse(str_received)) { // Serial-only commands (*debug/*normal)
                // handled
            } else {
                GDOOR::send(str_received); // Send to bus if it is not a serial command
                JSONDEBUG("Send: ");
                JSONDEBUG(str_received);
            }
        }
        
    }
}
