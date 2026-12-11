#pragma once

#include "esphome/core/component.h"
#include "esphome/components/directolor_radio/payload_queue.h"
#include "esphome/components/directolor_radio/directolor_radio_types.h"
#include "esphome/components/nrf24/nrf24.h"
#include "esphome/components/switch/switch.h"
#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#ifdef USE_ESP32
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

namespace esphome
{
    namespace directolor_radio
    {
        /**
         * @brief States for remote sniffing and learning
         */
        enum RemoteLearnState
        {
            REMOTE_STATE_NOT_STARTED = 0, ///< Normal operation, not sniffing
            REMOTE_STATE_LEARNING = 1,    ///< Listening for broad patterns to find a remote
            REMOTE_STATE_CAPTURED = 2,    ///< Remote pattern found, waiting for full payload
        };

        class DirectolorRadio;

        /**
         * @brief Home Assistant switch for RF24-style TX pipelining.
         *
         * Boots OFF. setup() only publishes that state and does not call
         * write_state(), so a reboot never reconfigures the radio or transmits.
         */
        class DirectolorTxPipeliningSwitch : public switch_::Switch, public Component
        {
        public:
            void set_parent(DirectolorRadio *parent) { this->parent_ = parent; }
            void setup() override;
            void write_state(bool state) override;

        protected:
            DirectolorRadio *parent_{nullptr};
        };

        /**
         * @brief Core component for managing NRF24 communication for Directolor shades.
         *
         * Transmit bursts run on a dedicated FreeRTOS task (ESP32) so the ESPHome
         * loop, which is pinned to core 1, never writes the 513-packet sequence.
         * The task is pinned to core 0 at priority 2 with an 8192-byte stack.
         * Priority 2 is above loopTask (1) and below the Wi-Fi task, and core 0 is
         * the core loopTask is not using. See tx_task_main_() for the full note.
         * SPI is confined to that task: the main loop only enqueues commands and
         * drains TxFrameEvent callbacks. Host unit tests have no FreeRTOS task, so
         * loop() runs one worker slice instead.
         */
        class DirectolorRadio : public Component
        {
        public:
            /** @brief Sets the parent NRF24 radio component */
            void set_nrf24(nrf24::NRF24Component *parent) { this->radio_ = parent; }
            /** @brief Sets the number of times to attempt sending a code */
            void set_directolor_code_attempts(uint8_t attempts) { this->code_attempts_ = attempts; }
            /** @brief Sets the number of packet repeats per send attempt */
            void set_message_send_repeats(uint16_t repeats) { this->message_send_repeats_ = repeats; }
            /** @brief Sets the cooldown time (ms) between distinct queued payloads */
            void set_cooldown(uint16_t cooldown) { this->cooldown_ = cooldown; }

            /** @brief ESPHome component setup phase */
            void setup() override;
            /** @brief Drains TX events onto the main loop. Does not transmit on ESP32. */
            void loop() override;
            /** @brief Dumps configuration to log */
            void dump_config() override;

            /**
             * @brief Queue a shade command.
             *
             * A different action for the same radio and channel supersedes a queued
             * or in-flight entry: that channel is removed, and an entry or burst
             * with no channels left is dropped. Stop is then placed at the head of
             * the queue. Mergeable actions (open/close/stop/tilt/to-favorite) for
             * the same 4-byte radio and the same action still share one frame.
             *
             * Returns as soon as the command is queued. The transmit task does the
             * SPI work.
             *
             * @param code_attempts Distinct random/CRC payloads to transmit for this command
             * @return false if a new queue slot was required and the queue was full
             */
            bool submit_command(const uint8_t radio_code[4], uint8_t channel, BlindAction action, uint8_t code_attempts);

            uint8_t get_code_attempts() const { return this->code_attempts_; }

            /// Main-loop callback for TxFrameEvent. Invoked only from loop().
            void add_tx_listener(std::function<void(const TxFrameEvent &)> listener);

            /** @brief Copy a queued request. Index 0 is the next one to transmit. */
            bool copy_pending(uint8_t index, PayloadEntry &out) const;
            /** @brief Copy the command currently being repeated, if one is active. */
            bool copy_inflight(PayloadEntry &out) const;
            void set_command_random(uint8_t value);

            /**
             * @brief Requests RX listening. Applied only while no TX burst is active,
             * so a toggle cannot power the radio down mid-burst.
             */
            void set_listening(bool listening);
            bool is_listening() const;

            /**
             * @brief Opt into RF24 writeFast-style TX pipelining.
             *
             * Off (the default, and the boot state) leaves write_fast on the
             * historical CE-per-packet pulse. On also enables dynamic ACK, which
             * pipelined multicast writes no longer set by themselves. Register
             * writes are deferred until the current burst finishes.
             */
            void set_tx_pipelining_enabled(bool enabled);
            bool tx_pipelining_enabled() const;

            /** @brief Whether a remote address has been sniffed (diagnostics / tests) */
            bool has_sniffed_code() const;
            /** @brief Last sniffed 4-byte remote address */
            std::array<uint8_t, 4> get_sniffed_remote_code() const;
            /** @brief Number of payloads waiting to be transmitted */
            uint8_t pending_payload_count() const;
            /** @brief Accepted RX frames (past debounce), for tests */
            uint32_t rx_accept_count() const { return this->rx_accept_count_; }
            /** @brief Channel of the last accepted RX frame, for tests */
            uint8_t last_rx_channel() const { return this->last_rx_channel_; }

            /**
             * Host tests break a burst after this many packets so a later command can
             * land mid-transmission. 0 sends the whole burst in one slice. ESP32
             * keeps this at 0 so on-air timing stays continuous.
             */
            void set_tx_slice_packet_limit(uint16_t packets) { this->tx_slice_packet_limit_ = packets; }

            /**
             * @brief Converts a BlindAction enum to a human-readable string
             */
            const char *blind_action_to_string(BlindAction action);

        protected:
            nrf24::NRF24Component *radio_{nullptr};

            bool enterRemoteSearchMode();
            void process_incoming_packet(const uint8_t *data, uint8_t len);
            void enterRemoteCaptureMode();
            /// stop_listening() plus toggle_all_pipes(false). PR #8 no longer closes pipes 1-5.
            void stop_listening_and_close_pipes_();
            void ensure_dynamic_ack_();
            bool finish_tx_standby_(const char *reason);
            bool enqueue_logical_(const uint8_t radio_code[4], const uint8_t *channels, uint8_t channel_count,
                                  BlindAction action, uint8_t code_attempts, bool mergeable);
            bool merge_motion_(const uint8_t radio_code[4], uint8_t channel, BlindAction action, uint8_t code_attempts);
            void supersede_channel_(const uint8_t radio_code[4], uint8_t channel, BlindAction action);
            void prioritize_queued_stops_(const uint8_t radio_code[4]);
            bool prepare_current_payload_();
            void restart_inflight_(PayloadEntry &entry, uint8_t code_attempts);
            void announce_tx_start_locked_();
            void post_tx_event_locked_(const TxFrameEvent &event);
            void drain_tx_events_();
            void apply_pipelining_locked_();
            bool apply_listening_locked_();
            void poll_rx_();
            void maybe_recover_radio_();
            void note_not_ready_locked_();
            void transmit_burst_();
            void finish_payload_locked_();
            /// One step of the TX/RX worker. Returns how long the caller should wait, or
            /// UINT32_MAX to sleep until the next command.
            uint32_t tx_worker_slice_();
            void notify_worker_();
            bool burst_in_progress_locked_() const;

#ifdef USE_ESP32
            static void tx_task_trampoline_(void *param);
            void tx_task_main_();
            TaskHandle_t tx_task_{nullptr};
            bool tx_task_ok_{false};
#endif

            /// User's requested RX mode. Applied by the worker when no burst is active.
            bool listening_desired_{true};
            bool listening_applied_{false};
            bool listening_dirty_{true};
            /// Runtime A/B flag. Stays false until the pipelining switch is turned on.
            bool tx_pipelining_{false};
            bool pipelining_apply_pending_{false};
            /// FEATURE EN_DYN_ACK has been written for the pipelined multicast path.
            bool dynamic_ack_latched_{false};
            bool continue_current_{false};
            bool current_active_{false};
            /// Worker is inside write_fast / tx_standby. Main-thread SPI must wait.
            bool burst_spi_active_{false};
            /// In-flight command was dropped; the worker powers the radio down.
            bool abort_requested_{false};
            uint32_t inflight_gen_{0};
            uint8_t command_random_{0};

            RemoteLearnState CaptureState_{REMOTE_STATE_NOT_STARTED};

            uint16_t cooldown_{100};
            unsigned long last_rx_millis_{0};
            uint8_t last_rx_action_{0xFF};
            uint8_t last_rx_channel_{0};
            uint32_t rx_accept_count_{0};
            unsigned long last_payload_finish_ms_{0};
            unsigned long radio_power_up_ms_{0};
            uint32_t last_not_ready_warn_ms_{0};
            bool not_ready_warn_valid_{false};
            uint32_t last_recovery_ms_{0};
            uint32_t last_watchdog_ms_{0};

            uint8_t code_attempts_{3};
            uint16_t message_send_repeats_{513};
            uint16_t tx_slice_packet_limit_{0};

            std::array<uint8_t, 4> sniffed_remote_code_{{0x00, 0x00, 0x00, 0x00}};
            bool has_sniffed_code_{false};

            PayloadQueue queue_;
            PayloadEntry current_sending_payload_{};

            static constexpr uint8_t TX_EVENT_CAP = 8;
            TxFrameEvent tx_events_[TX_EVENT_CAP]{};
            uint8_t tx_event_head_{0};
            uint8_t tx_event_tail_{0};
            uint8_t tx_event_count_{0};
            std::vector<std::function<void(const TxFrameEvent &)>> tx_listeners_;

            // Recursive so a worker step that already holds the lock can re-enter while
            // finishing a payload (capture mode) or announcing an event. The TX burst
            // itself drops the lock before write_fast, so submit_command does not wait
            // out the 513-packet sequence.
            mutable std::recursive_mutex state_mu_;
        };

    } // namespace directolor_radio
} // namespace esphome
