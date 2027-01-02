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
#ifndef DIAG_HELPER_H
#define DIAG_HELPER_H

#include <Arduino.h>
#include <atomic>
#include <cstdio>
#include "defines.h"

#if defined(ESP32)
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

namespace DIAG {
    struct Stats {
        uint32_t boot_count = 1;
        const char* reset_reason = "UNKNOWN";

        // RX metrics (written from main loop after snapshotting ISR counters)
        uint32_t rx_frame_end = 0;
        uint32_t rx_ok = 0;
        uint32_t rx_inv = 0;
        uint32_t rx_ovf = 0;
        uint32_t rx_drop = 0;
        uint32_t rx_lat_max_ms = 0;
        uint32_t ring_count = 0;

        // Outbox & MQTT metrics
        uint32_t pub_try = 0;
        uint32_t pub_ok = 0;
        uint32_t pub_fail = 0;
        uint32_t drop_ttl = 0;
        uint32_t drop_full = 0;
        uint32_t drop_retry = 0;
        uint32_t drop_nc = 0;
        uint32_t mqtt_ok = 0;
        uint32_t mqtt_fail = 0;
        uint32_t mqtt_disc = 0;
        uint32_t sub_fail = 0;
        int16_t last_mqtt_err = 0;
        int16_t last_mqtt_rc = 0;
        int32_t last_tls_err = 0;
        uint32_t tls_ms_last = 0;
        uint32_t tls_ms_max = 0;

        // WiFi metrics (updated safely from event callback via atomics)
        std::atomic<uint32_t> wifi_disc{0};
        std::atomic<uint8_t> last_wifi_reason{0};
    };

    inline Stats stats;

#if defined(ESP32)
    extern const char* reset_reason_str(esp_reset_reason_t reason);
#endif

    void init();

    inline size_t format_json(char* buf, size_t cap, bool mqtt_connected, uint8_t outbox_queued, int32_t rssi) {
        if (buf == nullptr || cap == 0) {
            return 0;
        }
#if defined(ESP32)
        uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        uint32_t heap_free = heap_caps_get_free_size(caps);
        uint32_t heap_min = heap_caps_get_minimum_free_size(caps);
        uint32_t heap_blk = heap_caps_get_largest_free_block(caps);
        uint32_t stack_hwm = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(NULL));
#else
        uint32_t heap_free = 0;
        uint32_t heap_min = 0;
        uint32_t heap_blk = 0;
        uint32_t stack_hwm = 0;
#endif
        int written = snprintf(
            buf, cap,
            "{\"ver\":\"%s\",\"up_s\":%lu,\"boot\":%lu,\"rst\":\"%s\","
            "\"rx_end\":%lu,\"rx_ok\":%lu,\"rx_inv\":%lu,\"rx_ovf\":%lu,\"rx_drop\":%lu,"
            "\"rx_lat_max\":%lu,\"ring\":%lu,"
            "\"mqtt_conn\":%s,\"outbox_q\":%u,"
            "\"pub_try\":%lu,\"pub_ok\":%lu,\"pub_fail\":%lu,"
            "\"drop_ttl\":%lu,\"drop_full\":%lu,\"drop_retry\":%lu,\"drop_nc\":%lu,"
            "\"mqtt_ok\":%lu,\"mqtt_fail\":%lu,\"mqtt_disc\":%lu,\"sub_fail\":%lu,"
            "\"mqtt_err\":%d,\"mqtt_rc\":%d,\"tls_err\":%ld,"
            "\"tls_ms\":%lu,\"tls_ms_max\":%lu,"
            "\"wifi_disc\":%lu,\"wifi_reason\":%u,\"rssi\":%ld,"
            "\"heap\":%lu,\"heap_min\":%lu,\"heap_blk\":%lu,\"stack_hwm\":%lu}",
            GDOOR_VERSION,
            static_cast<unsigned long>(millis() / 1000UL),
            static_cast<unsigned long>(stats.boot_count),
            stats.reset_reason,
            static_cast<unsigned long>(stats.rx_frame_end),
            static_cast<unsigned long>(stats.rx_ok),
            static_cast<unsigned long>(stats.rx_inv),
            static_cast<unsigned long>(stats.rx_ovf),
            static_cast<unsigned long>(stats.rx_drop),
            static_cast<unsigned long>(stats.rx_lat_max_ms),
            static_cast<unsigned long>(stats.ring_count),
            mqtt_connected ? "true" : "false",
            static_cast<unsigned>(outbox_queued),
            static_cast<unsigned long>(stats.pub_try),
            static_cast<unsigned long>(stats.pub_ok),
            static_cast<unsigned long>(stats.pub_fail),
            static_cast<unsigned long>(stats.drop_ttl),
            static_cast<unsigned long>(stats.drop_full),
            static_cast<unsigned long>(stats.drop_retry),
            static_cast<unsigned long>(stats.drop_nc),
            static_cast<unsigned long>(stats.mqtt_ok),
            static_cast<unsigned long>(stats.mqtt_fail),
            static_cast<unsigned long>(stats.mqtt_disc),
            static_cast<unsigned long>(stats.sub_fail),
            static_cast<int>(stats.last_mqtt_err),
            static_cast<int>(stats.last_mqtt_rc),
            static_cast<long>(stats.last_tls_err),
            static_cast<unsigned long>(stats.tls_ms_last),
            static_cast<unsigned long>(stats.tls_ms_max),
            static_cast<unsigned long>(stats.wifi_disc.load()),
            static_cast<unsigned>(stats.last_wifi_reason.load()),
            static_cast<long>(rssi),
            static_cast<unsigned long>(heap_free),
            static_cast<unsigned long>(heap_min),
            static_cast<unsigned long>(heap_blk),
            static_cast<unsigned long>(stack_hwm)
        );
        if (written < 0) {
            buf[0] = '\0';
            return 0;
        }
        return (static_cast<size_t>(written) >= cap) ? (cap - 1) : static_cast<size_t>(written);
    }
}

#endif
