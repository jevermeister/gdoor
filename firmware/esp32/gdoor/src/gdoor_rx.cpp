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
#include "gdoor_rx.h"
#include "gdoor_data.h"
#include "gdoor_utils.h"
#include "diag_helper.h"
#include "printer_helper.h"

namespace GDOOR_RX {

    struct RxSlot {
        uint16_t counts[MAX_RAW_PULSES];
        uint16_t len;
        uint32_t done_ms;
        bool overflow;
    };

    portMUX_TYPE rx_mux = portMUX_INITIALIZER_UNLOCKED;

    RxSlot slots[RX_FRAME_SLOTS];
    volatile uint8_t wr_idx = 0; // Written only by ISR (after slot commit)
    volatile uint8_t rd_idx = 0; // Written only by loop()

    volatile uint16_t isr_cnt = 0;        // Interrupt counter (counting RX edges)
    volatile uint16_t bitcounter = 0;     // Current pulse index inside active slot
    volatile bool frame_overflow = false; // Current frame exceeded MAX_RAW_PULSES

    volatile uint32_t isr_frame_end_cnt = 0;
    volatile uint32_t isr_ovf_cnt = 0;
    volatile uint32_t isr_drop_cnt = 0;

    volatile uint16_t rx_state = 0; // State machine flags

    GDOOR_DATA retval;

    hw_timer_t * timer_bit_received = NULL;
    hw_timer_t * timer_bitstream_received = NULL;

    uint8_t pin_rx = 0;

    static inline void store_pulse_isr() {
        if (bitcounter < MAX_RAW_PULSES) {
            slots[wr_idx].counts[bitcounter] = isr_cnt;
            bitcounter = bitcounter + 1;
        } else if (!frame_overflow) {
            frame_overflow = true;
            isr_ovf_cnt = isr_ovf_cnt + 1;
        }
        isr_cnt = 0;
    }

    /*
    * We received a 60kHz pulse, so start timeout timer (for bit and whole bitstream) and increment bit pulse count,
    * so that logic knows how many pulses were in this bit pulse-train.
    */
    void ARDUINO_ISR_ATTR isr_extint_rx() {
        portENTER_CRITICAL_ISR(&rx_mux);
        rx_state |= (uint16_t)FLAG_RX_ACTIVE;
        if (isr_cnt < 0xFFFF) {
            isr_cnt = isr_cnt + 1;
        }
        portEXIT_CRITICAL_ISR(&rx_mux);

        timerWrite(timer_bit_received, 0);
        timerWrite(timer_bitstream_received, 0);
        timerStart(timer_bit_received);
        timerStart(timer_bitstream_received);
    }

    /*
    * If this timer fires, the rx 60kHz pulse-train stopped,
    * so we read out how many pulses we got for this bit (to decide 1 or 0).
    */
    void ARDUINO_ISR_ATTR isr_timer_bit_received() {
        portENTER_CRITICAL_ISR(&rx_mux);
        store_pulse_isr();
        portEXIT_CRITICAL_ISR(&rx_mux);
        timerStop(timer_bit_received);
    }

    /*
    * If this timer fires, rx bit stream is over; commit active slot and advance ring buffer
    * so back-to-back frames cannot merge or overwrite a frame awaiting parsing in loop().
    */
    void ARDUINO_ISR_ATTR isr_timer_bitstream_received() {
        timerStop(timer_bitstream_received);
        timerStop(timer_bit_received);

        portENTER_CRITICAL_ISR(&rx_mux);
        if (isr_cnt > 0) {
            store_pulse_isr();
        }
        isr_frame_end_cnt = isr_frame_end_cnt + 1;

        if (bitcounter > 0) {
            uint8_t next_wr = static_cast<uint8_t>((wr_idx + 1) % RX_FRAME_SLOTS);
            if (next_wr != rd_idx) {
                slots[wr_idx].len = bitcounter;
                slots[wr_idx].done_ms = millis();
                slots[wr_idx].overflow = frame_overflow;
                wr_idx = next_wr;
                rx_state |= (uint16_t)FLAG_BITSTREAM_RECEIVED;
            } else {
                isr_drop_cnt = isr_drop_cnt + 1;
            }
        }

        bitcounter = 0;
        frame_overflow = false;
        rx_state &= (uint16_t)~FLAG_RX_ACTIVE;
        portEXIT_CRITICAL_ISR(&rx_mux);
    }

    /*
    * Internal function to reset only the active in-progress slot state.
    * Does not discard completed slots waiting in the ring buffer.
    */
    void reset_active() {
        portENTER_CRITICAL(&rx_mux);
        bitcounter = 0;
        isr_cnt = 0;
        frame_overflow = false;
        rx_state &= (uint16_t)~FLAG_RX_ACTIVE;
        portEXIT_CRITICAL(&rx_mux);
    }

    /*
    * Enable RX interrupt.
    */
    void enable() {
        reset_active();
        attachInterrupt(pin_rx, isr_extint_rx, FALLING);
    }

    /*
    * Disable RX interrupt during TX so we do not receive our own message.
    */
    void disable() {
        if (timer_bitstream_received != NULL) {
            timerStop(timer_bitstream_received);
        }
        if (timer_bit_received != NULL) {
            timerStop(timer_bit_received);
        }
        detachInterrupt(pin_rx);
        reset_active();
    }

    /*
    * Function called by user to setup everything needed for GDoor RX.
    * @param rxpin Pin number where pulses from bus are received
    */
    void setup(uint8_t rxpin) {
        pin_rx = rxpin;
        pinMode(pin_rx, INPUT);

        portENTER_CRITICAL(&rx_mux);
        wr_idx = 0;
        rd_idx = 0;
        bitcounter = 0;
        isr_cnt = 0;
        frame_overflow = false;
        isr_frame_end_cnt = 0;
        isr_ovf_cnt = 0;
        isr_drop_cnt = 0;
        rx_state = 0;
        portEXIT_CRITICAL(&rx_mux);

        retval.len = 0;
        retval.raw_len = 0;
        retval.valid = 0;

        // Set bit_received timer frequency to 120kHz
        timer_bit_received = timerBegin(120000);
        // Set bitstream_received timer frequency to 120kHz
        timer_bitstream_received = timerBegin(120000);

        if (timer_bit_received == NULL || timer_bitstream_received == NULL) {
            JSONPRINT("ERROR: Failed to allocate RX hardware timers");
            return;
        }

        // Attach timer ISRs
        timerAttachInterrupt(timer_bit_received, &isr_timer_bit_received);
        timerAttachInterrupt(timer_bitstream_received, &isr_timer_bitstream_received);

        // 20 120kHz Cycles (=10 60kHz Cycles)
        timerAlarm(timer_bit_received, 20, true, 0);
        // 6*STARTBIT_MIN_LEN 120kHz Cycles (=3 * STARTBIT_MIN_LEN 60kHz Cycles)
        timerAlarm(timer_bitstream_received, 6 * STARTBIT_MIN_LEN, true, 0);

        // Ensure timers start stopped before enabling GPIO interrupt
        timerWrite(timer_bit_received, 0);
        timerWrite(timer_bitstream_received, 0);
        timerStop(timer_bitstream_received);
        timerStop(timer_bit_received);

        enable();
    }

    /*
    * Function called in main loop to drain queued raw frames from the ISR ring buffer.
    */
    void loop() {
        uint32_t frame_ends = 0;
        uint32_t ovfs = 0;
        uint32_t drops = 0;
        bool has_slot = false;
        uint8_t cur_rd = 0;

        portENTER_CRITICAL(&rx_mux);
        frame_ends = isr_frame_end_cnt;
        ovfs = isr_ovf_cnt;
        drops = isr_drop_cnt;
        isr_frame_end_cnt = 0;
        isr_ovf_cnt = 0;
        isr_drop_cnt = 0;

        if (!(rx_state & FLAG_DATA_READY) && rd_idx != wr_idx) {
            cur_rd = rd_idx;
            has_slot = true;
        }
        portEXIT_CRITICAL(&rx_mux);

        DIAG::stats.rx_frame_end += frame_ends;
        DIAG::stats.rx_ovf += ovfs;
        DIAG::stats.rx_drop += drops;

        if (!has_slot) {
            return;
        }

        // Safe to read slots[cur_rd] lock-free: ISR never advances wr_idx onto rd_idx.
        uint32_t lat = millis() - slots[cur_rd].done_ms;
        if (lat > DIAG::stats.rx_lat_max_ms) {
            DIAG::stats.rx_lat_max_ms = lat;
        }

        bool parsed = false;
        if (slots[cur_rd].overflow) {
            DIAG::stats.rx_inv += 1;
            JSONDEBUG("Gira RX frame overflow dropped");
        } else {
            JSONDEBUG("Gira RX done");
            parsed = retval.parse(slots[cur_rd].counts, slots[cur_rd].len);
            if (parsed) {
                if (retval.valid) {
                    DIAG::stats.rx_ok += 1;
                } else {
                    DIAG::stats.rx_inv += 1;
                }
                JSONDEBUG("Gira RX was successfully parsed");
            }
        }

        portENTER_CRITICAL(&rx_mux);
        rd_idx = static_cast<uint8_t>((cur_rd + 1) % RX_FRAME_SLOTS);
        if (rd_idx == wr_idx) {
            rx_state &= (uint16_t)~FLAG_BITSTREAM_RECEIVED;
        } else {
            rx_state |= (uint16_t)FLAG_BITSTREAM_RECEIVED;
        }
        if (parsed) {
            rx_state |= (uint16_t)FLAG_DATA_READY;
        }
        portEXIT_CRITICAL(&rx_mux);
    }

    /**
    * User function, called to see if new data is available.
    * @return Data pointer as GDOOR_DATA* or NULL if no data is available
    */
    GDOOR_DATA* read() {
        bool ready = false;
        portENTER_CRITICAL(&rx_mux);
        if (rx_state & FLAG_DATA_READY) {
            rx_state &= (uint16_t)~FLAG_DATA_READY;
            ready = true;
        }
        portEXIT_CRITICAL(&rx_mux);
        return ready ? &retval : NULL;
    }
}
