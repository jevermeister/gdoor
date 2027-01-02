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
#include "diag_helper.h"

namespace DIAG {
#if defined(ESP32)
    static constexpr uint32_t RTC_BOOT_MAGIC = 0x47445231UL;
    RTC_NOINIT_ATTR static uint32_t rtc_boot_magic;
    RTC_NOINIT_ATTR static uint32_t rtc_boot_counter;

    const char* reset_reason_str(esp_reset_reason_t reason) {
        switch (reason) {
            case ESP_RST_POWERON:   return "POWERON";
            case ESP_RST_SW:        return "SW";
            case ESP_RST_PANIC:     return "PANIC";
            case ESP_RST_INT_WDT:   return "INT_WDT";
            case ESP_RST_TASK_WDT:  return "TASK_WDT";
            case ESP_RST_WDT:       return "WDT";
            case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
            case ESP_RST_BROWNOUT:  return "BROWNOUT";
            case ESP_RST_EXT:       return "EXT";
            default:                return "UNKNOWN";
        }
    }
#endif

    void init() {
#if defined(ESP32)
        esp_reset_reason_t r = esp_reset_reason();
        stats.reset_reason = reset_reason_str(r);
        if (r == ESP_RST_POWERON || rtc_boot_magic != RTC_BOOT_MAGIC) {
            rtc_boot_magic = RTC_BOOT_MAGIC;
            rtc_boot_counter = 1;
        } else {
            rtc_boot_counter += 1;
        }
        stats.boot_count = rtc_boot_counter;
#else
        stats.boot_count = 1;
        stats.reset_reason = "HOST";
#endif
    }
}
