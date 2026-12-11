#pragma once
#ifndef DIRECTOLOR_RADIO_TYPES_H
#define DIRECTOLOR_RADIO_TYPES_H

#include <cstdint>
#include <cstddef>

namespace esphome
{
    namespace directolor_radio
    {

        enum BlindAction
        {
            directolor_open = 0x55,
            directolor_close = 0x44,
            directolor_tiltOpen = 0x52,
            directolor_tiltClose = 0x4C,
            directolor_stop = 0x53,
            directolor_toFav = 0x48,
            directolor_setFav = 0x49,
            directolor_join = 0x01,
            directolor_remove = 0x00,
            directolor_duplicate = 0x51
        };

        // Centralized Constants
        static constexpr size_t MAX_NRF_PAYLOAD_SIZE = 32;
        /// Max channel bytes in one motion packet. A 7th channel is a separate request.
        static constexpr uint8_t REMOTE_CHANNELS = 6;
        /// nRF24 Tpd2stby: oscillator must settle after power-up before TX (ms).
        static constexpr uint32_t TX_POWER_UP_SETTLE_MS = 5;
        /// Ignore duplicate RX of the same action and channel within this window (ms).
        static constexpr uint32_t RX_DEBOUNCE_MS = 500;
        /// Max queued distinct code payloads (each cover multiplies by code_attempts).
        static constexpr size_t PAYLOAD_QUEUE_SIZE = 16;
        /// How often the main loop republishes an in-progress cover position.
        static constexpr uint32_t POSITION_PUBLISH_INTERVAL_MS = 1000;

        /// Reported from the radio worker when a command's frame starts or finishes.
        /// time_ms is captured on the worker at the event, so cover timing does not
        /// wait for the main loop to drain the queue.
        struct TxFrameEvent
        {
            BlindAction action{directolor_open};
            uint8_t radio_code[4]{};
            uint8_t channels[REMOTE_CHANNELS]{};
            uint8_t channel_count{0};
            bool started{false};
            uint32_t time_ms{0};
        };

    } // namespace directolor_radio
} // namespace esphome

#endif // DIRECTOLOR_RADIO_TYPES_H
