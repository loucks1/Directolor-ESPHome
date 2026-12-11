#include "directolor_radio.h"
#include "directolor_packet.h"

#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esp_random.h"
#include <cstring>

namespace esphome
{
    namespace directolor_radio
    {
        static const char *TAG = "directolor_radio";
        static const uint8_t MATCHPATTERN[4] = {0xC0, 0X11, 0X00, 0X05}; // this is what we use to find out the codes for a new remote

        // How long the worker sleeps between idle RX polls. The main loop does not poll SPI.
        static constexpr uint32_t TX_IDLE_RX_POLL_MS = 10;
        // Back off while the nRF24 driver reports not ready, without touching SPI.
        static constexpr uint32_t TX_NOT_READY_RETRY_MS = 1000;
        static constexpr uint32_t TX_RECOVERY_INTERVAL_MS = 15000;
        static constexpr uint32_t NOT_READY_LOG_INTERVAL_MS = 10000;
        // ulTaskNotifyTake stays blocked until submit_command / set_listening notifies.
        static constexpr uint32_t TX_WAIT_FOREVER = 0xFFFFFFFFu;

        // ESP-IDF xTaskCreate takes the stack depth in bytes. 8192 covers the burst
        // locals plus ESP_LOG. Priority 2 sits above ESPHome's loopTask (priority 1)
        // and below the Wi-Fi task (typically 23).
        static constexpr uint32_t TX_TASK_STACK_BYTES = 8192;
        static constexpr uint32_t TX_TASK_PRIORITY = 2;
        // esphome/components/esp32/core.cpp pins loopTask to core 1 on dual-core
        // chips (xTaskCreateStaticPinnedToCore(..., 1)). The burst runs on core 0
        // so it cannot stall the API / ESPHome loop. Wi-Fi also lives on core 0 and
        // preempts this priority. Single-core targets are not pinned.
        static constexpr int TX_TASK_CORE = 0;

        namespace
        {
            bool insert_channel_sorted(uint8_t *channels, uint8_t &count, uint8_t channel, uint8_t cap)
            {
                for (uint8_t i = 0; i < count; i++)
                {
                    if (channels[i] == channel)
                        return false;
                    if (channels[i] > channel)
                    {
                        if (count >= cap)
                            return false;
                        for (uint8_t j = count; j > i; j--)
                            channels[j] = channels[j - 1];
                        channels[i] = channel;
                        count++;
                        return true;
                    }
                }
                if (count >= cap)
                    return false;
                channels[count++] = channel;
                return true;
            }

            bool same_channels(const PayloadEntry &entry, const uint8_t *channels, uint8_t count)
            {
                if (entry.channel_count != count)
                    return false;
                return count == 0 || std::memcmp(entry.channels, channels, count) == 0;
            }

            bool entry_has_channel(const PayloadEntry &entry, uint8_t channel)
            {
                for (uint8_t i = 0; i < entry.channel_count; i++)
                {
                    if (entry.channels[i] == channel)
                        return true;
                }
                return false;
            }

            bool same_radio(const PayloadEntry &entry, const uint8_t radio_code[4])
            {
                return std::memcmp(entry.radio_code, radio_code, 4) == 0;
            }

            bool remove_channel(PayloadEntry &entry, uint8_t channel)
            {
                uint8_t kept = 0;
                bool removed = false;
                for (uint8_t i = 0; i < entry.channel_count; i++)
                {
                    if (entry.channels[i] == channel)
                    {
                        removed = true;
                        continue;
                    }
                    entry.channels[kept++] = entry.channels[i];
                }
                if (!removed)
                    return false;
                entry.channel_count = kept;
                if (kept < REMOTE_CHANNELS)
                    std::memset(entry.channels + kept, 0, REMOTE_CHANNELS - kept);
                entry.payload_ready = false;
                return true;
            }
        } // namespace

        /**
         * @brief Component setup, registers radio data callback and configures CRC
         */
        void DirectolorRadio::setup()
        {
            this->current_sending_payload_.send_attempts = 0;
            this->current_active_ = false;
            this->continue_current_ = false;
            this->abort_requested_ = false;
            this->burst_spi_active_ = false;
            this->command_random_ = static_cast<uint8_t>(esp_random() & 0xFF);

            this->radio_->add_on_data_callback([this](const uint8_t *data, uint8_t len)
                                               { this->process_incoming_packet(data, len); });
            this->radio_->set_auto_ack(false);
            this->radio_->set_crc_length(nRF24L01::RF24_CRC_DISABLED);
            // nrf24::loop() is the RX poll and the 15 s watchdog, both SPI. RX polling
            // and recovery run on the TX worker instead so the chip has one caller.
            this->radio_->disable_loop();

#ifdef USE_ESP32
#if defined(CONFIG_FREERTOS_UNICORE) && CONFIG_FREERTOS_UNICORE
            const BaseType_t created = xTaskCreate(DirectolorRadio::tx_task_trampoline_, "directolor_tx",
                                                   TX_TASK_STACK_BYTES, this, TX_TASK_PRIORITY, &this->tx_task_);
#else
            const BaseType_t created = xTaskCreatePinnedToCore(DirectolorRadio::tx_task_trampoline_, "directolor_tx",
                                                               TX_TASK_STACK_BYTES, this, TX_TASK_PRIORITY, &this->tx_task_,
                                                               TX_TASK_CORE);
#endif
            this->tx_task_ok_ = created == pdPASS && this->tx_task_ != nullptr;
            if (!this->tx_task_ok_)
            {
                ESP_LOGE(TAG, "Failed to start TX task; bursts will run on the ESPHome loop");
            }
            else
            {
                ESP_LOGI(TAG, "TX task on core %d, priority %u, stack %u bytes", TX_TASK_CORE,
                         static_cast<unsigned>(TX_TASK_PRIORITY), static_cast<unsigned>(TX_TASK_STACK_BYTES));
            }
#endif
        }

        void DirectolorTxPipeliningSwitch::setup()
        {
            // ALWAYS_OFF is not enough on its own: Switch::restore() would call
            // write_state(), and write_state(true) enables dynamic ACK on the radio.
            // Publishing here only updates Home Assistant.
            this->publish_state(false);
        }

        void DirectolorTxPipeliningSwitch::write_state(bool state)
        {
            if (this->parent_ != nullptr)
                this->parent_->set_tx_pipelining_enabled(state);
            this->publish_state(state);
        }

        void DirectolorRadio::set_tx_pipelining_enabled(bool enabled)
        {
            bool changed = false;
            bool waiting = false;
            bool deferred = false;
            {
                std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
                changed = enabled != this->tx_pipelining_;
                this->tx_pipelining_ = enabled;
                if (this->radio_ == nullptr)
                    return;
                if (this->burst_spi_active_)
                {
                    this->pipelining_apply_pending_ = true;
                    deferred = true;
                }
                else
                {
                    this->radio_->set_tx_pipelining(enabled);
                    if (enabled)
                        this->ensure_dynamic_ack_();
                    waiting = enabled && !this->dynamic_ack_latched_;
                }
            }
            if (deferred)
                this->notify_worker_();
            if (!changed && !waiting)
                return;
            if (waiting)
            {
                ESP_LOGW(TAG, "NRF24 TX pipelining requested; dynamic ACK waits until the radio is ready");
                return;
            }
            if (changed && !deferred)
                ESP_LOGI(TAG, "NRF24 TX pipelining %s", enabled ? "on" : "off");
        }

        void DirectolorRadio::apply_pipelining_locked_()
        {
            this->pipelining_apply_pending_ = false;
            if (this->radio_ == nullptr)
                return;
            this->radio_->set_tx_pipelining(this->tx_pipelining_);
            if (this->tx_pipelining_)
                this->ensure_dynamic_ack_();
            ESP_LOGI(TAG, "NRF24 TX pipelining %s", this->tx_pipelining_ ? "on" : "off");
        }

        void DirectolorRadio::ensure_dynamic_ack_()
        {
            if (this->dynamic_ack_latched_ || this->radio_ == nullptr || !this->radio_->is_ready())
                return;
            // Pipelined write_fast(..., multicast=true) does not set EN_DYN_ACK.
            // The legacy pulse still sets that bit itself, so this runs only while opted in.
            this->radio_->enable_dynamic_ack();
            this->dynamic_ack_latched_ = true;
            ESP_LOGI(TAG, "NRF24 dynamic ACK enabled for TX pipelining");
        }

        void DirectolorRadio::stop_listening_and_close_pipes_()
        {
            this->radio_->stop_listening();
            // nrf24_espidf PR #8 leaves pipes 1-5 enabled. The previous library closed
            // all six pipes inside stop_listening(). Close them so the next
            // open_reading_pipe / open_writing_pipe is the only pipe left open.
            this->radio_->toggle_all_pipes(false);
        }

        bool DirectolorRadio::finish_tx_standby_(const char *reason)
        {
            if (this->radio_->tx_standby())
                return true;
            ESP_LOGW(TAG, "tx_standby failed (%s)", reason);
            return false;
        }

        void DirectolorRadio::loop()
        {
            this->drain_tx_events_();
#if !defined(USE_ESP32)
            // Host unit tests have no FreeRTOS task. One worker slice per loop(),
            // then deliver the events that slice posted. Device builds do not
            // transmit here.
            this->tx_worker_slice_();
            this->drain_tx_events_();
#else
            if (!this->tx_task_ok_)
            {
                this->tx_worker_slice_();
                this->drain_tx_events_();
            }
            else
            {
                bool idle = false;
                {
                    std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
                    idle = this->tx_event_count_ == 0;
                }
                // Cover callbacks already ran. Sleep until the worker posts another event.
                if (idle)
                    this->disable_loop();
            }
#endif
        }

        void DirectolorRadio::notify_worker_()
        {
#ifdef USE_ESP32
            if (this->tx_task_ok_ && this->tx_task_ != nullptr)
            {
                xTaskNotifyGive(this->tx_task_);
                return;
            }
#endif
            this->enable_loop_soon_any_context();
        }

#ifdef USE_ESP32
        void DirectolorRadio::tx_task_trampoline_(void *param)
        {
            static_cast<DirectolorRadio *>(param)->tx_task_main_();
        }

        void DirectolorRadio::tx_task_main_()
        {
            for (;;)
            {
                const uint32_t wait = this->tx_worker_slice_();
                if (wait == 0)
                {
                    // More work is ready. Yield so Wi-Fi (higher priority, same core)
                    // and any same-priority task can run between bursts. Packet
                    // spacing inside a burst is unchanged: that loop does not yield.
                    taskYIELD();
                    continue;
                }
                const TickType_t ticks = (wait == TX_WAIT_FOREVER) ? portMAX_DELAY : pdMS_TO_TICKS(wait);
                ulTaskNotifyTake(pdTRUE, ticks);
            }
        }
#endif

        bool DirectolorRadio::burst_in_progress_locked_() const
        {
            return this->burst_spi_active_ ||
                   (this->current_active_ && this->current_sending_payload_.send_attempts > 0);
        }

        void DirectolorRadio::add_tx_listener(std::function<void(const TxFrameEvent &)> listener)
        {
            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            this->tx_listeners_.push_back(std::move(listener));
        }

        void DirectolorRadio::post_tx_event_locked_(const TxFrameEvent &event)
        {
            if (this->tx_event_count_ == TX_EVENT_CAP)
            {
                this->tx_event_head_ = static_cast<uint8_t>((this->tx_event_head_ + 1) % TX_EVENT_CAP);
                this->tx_event_count_--;
            }
            this->tx_events_[this->tx_event_tail_] = event;
            this->tx_event_tail_ = static_cast<uint8_t>((this->tx_event_tail_ + 1) % TX_EVENT_CAP);
            this->tx_event_count_++;
            this->enable_loop_soon_any_context();
        }

        void DirectolorRadio::drain_tx_events_()
        {
            TxFrameEvent batch[TX_EVENT_CAP];
            uint8_t count = 0;
            std::vector<std::function<void(const TxFrameEvent &)>> listeners;
            {
                std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
                count = this->tx_event_count_;
                for (uint8_t i = 0; i < count; i++)
                {
                    batch[i] = this->tx_events_[this->tx_event_head_];
                    this->tx_event_head_ = static_cast<uint8_t>((this->tx_event_head_ + 1) % TX_EVENT_CAP);
                }
                this->tx_event_count_ = 0;
                listeners = this->tx_listeners_;
            }
            for (uint8_t i = 0; i < count; i++)
            {
                for (size_t c = 0; c < listeners.size(); c++)
                {
                    if (listeners[c])
                        listeners[c](batch[i]);
                }
            }
        }

        void DirectolorRadio::announce_tx_start_locked_()
        {
            PayloadEntry &entry = this->current_sending_payload_;
            if (entry.tx_start_announced)
                return;
            entry.tx_start_announced = true;
            TxFrameEvent event{};
            event.action = entry.action;
            event.started = true;
            event.time_ms = millis();
            event.channel_count = entry.channel_count;
            if (event.channel_count > REMOTE_CHANNELS)
                event.channel_count = REMOTE_CHANNELS;
            std::memcpy(event.radio_code, entry.radio_code, 4);
            if (event.channel_count > 0)
                std::memcpy(event.channels, entry.channels, event.channel_count);
            this->post_tx_event_locked_(event);
        }

        bool DirectolorRadio::copy_pending(uint8_t index, PayloadEntry &out) const
        {
            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            return this->queue_.copy_at(index, out);
        }

        bool DirectolorRadio::copy_inflight(PayloadEntry &out) const
        {
            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            if (!this->current_active_)
                return false;
            out = this->current_sending_payload_;
            return true;
        }

        void DirectolorRadio::set_command_random(uint8_t value)
        {
            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            this->command_random_ = value;
        }

        void DirectolorRadio::set_listening(bool listening)
        {
            {
                std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
                this->listening_desired_ = listening;
                this->listening_dirty_ = true;
            }
            this->notify_worker_();
        }

        bool DirectolorRadio::is_listening() const
        {
            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            return this->listening_desired_;
        }

        bool DirectolorRadio::tx_pipelining_enabled() const
        {
            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            return this->tx_pipelining_;
        }

        bool DirectolorRadio::has_sniffed_code() const
        {
            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            return this->has_sniffed_code_;
        }

        std::array<uint8_t, 4> DirectolorRadio::get_sniffed_remote_code() const
        {
            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            return this->sniffed_remote_code_;
        }

        uint8_t DirectolorRadio::pending_payload_count() const
        {
            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            return this->queue_.size();
        }

        const char *DirectolorRadio::blind_action_to_string(BlindAction action)
        {
            switch (action)
            {
            case directolor_open:
                return "Open";
            case directolor_close:
                return "Close";
            case directolor_stop:
                return "Stop";
            case directolor_join:
                return "Join";
            case directolor_remove:
                return "Remove";
            case directolor_duplicate:
                return "Duplicate";
            case directolor_setFav:
                return "Set Favorite";
            case directolor_tiltOpen:
                return "Tilt Open";
            case directolor_tiltClose:
                return "Tilt Close";
            case directolor_toFav:
                return "To Favorite";
            default:
                return "unknown";
            }
        }

        /**
         * @brief Processes an incoming payload received from the NRF24 radio.
         * CRC is off, so the length byte is not trusted until it is range-checked.
         */
        void DirectolorRadio::process_incoming_packet(const uint8_t *payload, uint8_t bytes)
        {
            // bytes >= 9 and payload[0] >= 5 before any index. expected is wide so
            // payload[0] + 4 cannot wrap the way a uint8_t sum would.
            if (payload == nullptr || bytes < 9 || payload[0] < 5)
                return;

            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);

            if (this->CaptureState_ == REMOTE_STATE_LEARNING)
            {
                char packet_hex[32 * 3];
                ESP_LOGV(TAG, "Checking payload for match: %s", format_hex_pretty_to(packet_hex, payload, bytes));

                const int length = static_cast<int>(bytes);
                for (int idx = 2; idx + 8 < length; idx++)
                {
                    if (std::memcmp(&payload[idx], MATCHPATTERN, 4) == 0)
                    {
                        this->sniffed_remote_code_[0] = payload[idx - 2];
                        this->sniffed_remote_code_[1] = payload[idx - 1];
                        this->sniffed_remote_code_[2] = payload[idx + 7];
                        this->sniffed_remote_code_[3] = payload[idx + 8];

                        this->has_sniffed_code_ = true;
                        this->CaptureState_ = REMOTE_STATE_CAPTURED;

                        ESP_LOGI(TAG, "Found Remote with address: [0x%02X, 0x%02X, 0x%02X, 0x%02X]",
                                 this->sniffed_remote_code_[0], this->sniffed_remote_code_[1],
                                 this->sniffed_remote_code_[2], this->sniffed_remote_code_[3]);

                        this->enterRemoteCaptureMode();
                        return;
                    }
                }
                return;
            }

            const uint16_t expected = static_cast<uint16_t>(payload[0]) + 4;
            if (expected > MAX_NRF_PAYLOAD_SIZE || expected > bytes)
                return;

            const char *command = "ERROR";
            uint8_t action_byte = 0xFF;
            uint8_t channel = 0;

            if (payload[4] == 0xFF && payload[5] == 0xFF &&
                payload[6] == this->sniffed_remote_code_[2] &&
                payload[7] == this->sniffed_remote_code_[3] && payload[8] == 0x86)
            {
                action_byte = payload[expected - 5];
                command = this->blind_action_to_string(static_cast<BlindAction>(action_byte));
                // Motion frames carry the first channel at the prototype's channel slot.
                if (expected > 11)
                    channel = payload[11];
            }

            if (payload[4] == 0xFF && payload[5] == 0xFF &&
                payload[6] == this->sniffed_remote_code_[2] &&
                payload[7] == this->sniffed_remote_code_[3] && payload[8] == 0x08)
            {
                action_byte = payload[expected - 4];
                command = this->blind_action_to_string(static_cast<BlindAction>(action_byte));
                channel = payload[expected - 5];
            }

            if (expected > 18 && payload[0] == 0x12 && payload[1] == 0x80 && payload[2] == 0x0D &&
                payload[4] == 0xFF && payload[5] == 0xFF &&
                payload[16] == this->sniffed_remote_code_[2] &&
                payload[17] == this->sniffed_remote_code_[3] && payload[18] == 0xC8)
            {
                action_byte = directolor_duplicate;
                command = "Duplicate";
            }

            if (std::strcmp(command, "ERROR") == 0)
                return;

            const uint32_t now = millis();
            if (action_byte == this->last_rx_action_ && channel == this->last_rx_channel_ &&
                (now - this->last_rx_millis_ < RX_DEBOUNCE_MS))
            {
                return;
            }
            this->last_rx_millis_ = now;
            this->last_rx_action_ = action_byte;
            this->last_rx_channel_ = channel;
            this->rx_accept_count_++;

            char addr_buffer[12];
            ESP_LOGI(TAG, "Received %s from: %s channel %u", command,
                     format_hex_pretty_to(addr_buffer, this->sniffed_remote_code_.data(), 4),
                     static_cast<unsigned>(channel));
        }

        void DirectolorRadio::dump_config()
        {
            ESP_LOGCONFIG(TAG, "Directolor Radio:");
            ESP_LOGCONFIG(TAG, "  Code Attempts: %d", this->code_attempts_);
            ESP_LOGCONFIG(TAG, "  Message Send Repeats: %d", this->message_send_repeats_);
            ESP_LOGCONFIG(TAG, "  Inter-payload Cooldown: %d ms", this->cooldown_);
            ESP_LOGCONFIG(TAG, "  TX Pipelining: %s", this->tx_pipelining_ ? "ON" : "OFF");
#ifdef USE_ESP32
            ESP_LOGCONFIG(TAG, "  TX Task: core %d, priority %u, stack %u bytes", TX_TASK_CORE,
                          static_cast<unsigned>(TX_TASK_PRIORITY), static_cast<unsigned>(TX_TASK_STACK_BYTES));
#else
            ESP_LOGCONFIG(TAG, "  TX Task: inline worker (no FreeRTOS)");
#endif
        }

        bool DirectolorRadio::enterRemoteSearchMode()
        {
            if (this->radio_->is_chip_connected())
            {
                ESP_LOGI(TAG, "attempting to start listening");
                this->stop_listening_and_close_pipes_();
                this->radio_->set_address_width(5);
                this->radio_->open_reading_pipe(1, 0x5555555555); // always uses pipe 0
                ESP_LOGI(TAG, "searching for remote");
                this->radio_->start_listening(); // put radio in RX mode
                this->CaptureState_ = REMOTE_STATE_LEARNING;
                ESP_LOGI(TAG, "started listening - press a button on your remote");
                if (ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE)
                    this->radio_->dump_config();
                return true;
            }
            return false;
        }

        void DirectolorRadio::enterRemoteCaptureMode()
        {
            if (!this->listening_desired_)
            {
                this->CaptureState_ = REMOTE_STATE_NOT_STARTED;
                this->stop_listening_and_close_pipes_();
                this->radio_->power_down();
                this->listening_applied_ = false;
                return;
            }
            if (this->has_sniffed_code_)
            {
                this->stop_listening_and_close_pipes_();
                this->radio_->set_address_width(3);

                uint8_t capture_addr[3];
                capture_addr[2] = this->sniffed_remote_code_[0];
                capture_addr[1] = this->sniffed_remote_code_[1];
                capture_addr[0] = 0xC0;
                this->radio_->open_reading_pipe(1, capture_addr);

                this->radio_->start_listening(); // put radio in RX mode
                this->CaptureState_ = REMOTE_STATE_CAPTURED;
                this->listening_applied_ = true;
                ESP_LOGI(TAG, "Now listening for 3-byte payloads on address: [%02X, %02X, %02X]",
                         capture_addr[0], capture_addr[1], capture_addr[2]);
            }
            else if (this->CaptureState_ == REMOTE_STATE_LEARNING)
            {
                this->enterRemoteSearchMode();
            }
            else
            {
                this->radio_->power_down();
            }
        }

        bool DirectolorRadio::apply_listening_locked_()
        {
            if (this->burst_in_progress_locked_())
                return false;

            const bool need_on = this->listening_desired_ && this->CaptureState_ == REMOTE_STATE_NOT_STARTED;
            const bool need_off = !this->listening_desired_ &&
                                  (this->listening_applied_ || this->CaptureState_ != REMOTE_STATE_NOT_STARTED);
            if (!this->listening_dirty_ && !need_on && !need_off)
                return false;
            if (this->radio_ == nullptr)
                return false;

            if (need_on)
            {
                if (!this->radio_->is_ready())
                    return false;
                if (!this->enterRemoteSearchMode())
                {
                    this->listening_dirty_ = true;
                    return false;
                }
                this->listening_dirty_ = false;
                this->listening_applied_ = true;
                return true;
            }

            if (need_off)
            {
                this->listening_dirty_ = false;
                this->stop_listening_and_close_pipes_();
                this->radio_->power_down();
                this->CaptureState_ = REMOTE_STATE_NOT_STARTED;
                this->listening_applied_ = false;
                ESP_LOGI(TAG, "stopped listening - will not capture remote codes until re-enabled");
                return true;
            }

            this->listening_dirty_ = false;
            this->listening_applied_ = this->listening_desired_;
            return false;
        }

        void DirectolorRadio::note_not_ready_locked_()
        {
            // The chip lost its registers. The next ready slice re-enables dynamic ACK
            // once, which is a single SPI write rather than a check every packet.
            this->dynamic_ack_latched_ = false;
            const uint32_t now = millis();
            if (this->not_ready_warn_valid_ && (now - this->last_not_ready_warn_ms_ < NOT_READY_LOG_INTERVAL_MS))
                return;
            this->last_not_ready_warn_ms_ = now;
            this->not_ready_warn_valid_ = true;
            ESP_LOGW(TAG, "NRF24 not ready; command remains queued");
        }

        void DirectolorRadio::maybe_recover_radio_()
        {
            if (this->radio_ == nullptr)
                return;
            const uint32_t now = millis();
            if (!this->radio_->is_ready())
            {
                if (now - this->last_recovery_ms_ < TX_RECOVERY_INTERVAL_MS)
                    return;
                this->last_recovery_ms_ = now;
                this->dynamic_ack_latched_ = false;
                this->pipelining_apply_pending_ = this->tx_pipelining_;
                ESP_LOGW(TAG, "NRF24 not ready for %u ms; re-running setup", static_cast<unsigned>(TX_RECOVERY_INTERVAL_MS));
                this->radio_->setup();
                return;
            }
            if (now - this->last_watchdog_ms_ < TX_RECOVERY_INTERVAL_MS)
                return;
            this->last_watchdog_ms_ = now;
            if (this->radio_->is_chip_connected())
                return;
            this->dynamic_ack_latched_ = false;
            this->pipelining_apply_pending_ = this->tx_pipelining_;
            ESP_LOGW(TAG, "NRF24 connection lost; re-running setup");
            this->radio_->setup();
        }

        void DirectolorRadio::poll_rx_()
        {
            if (this->radio_ == nullptr || !this->radio_->is_ready())
                return;
            for (uint8_t packets = 0; packets < 3 && this->radio_->available(); packets++)
            {
                uint8_t len = this->radio_->get_payload_size();
                if (len == 0 || len > MAX_NRF_PAYLOAD_SIZE)
                    break;
                uint8_t buffer[MAX_NRF_PAYLOAD_SIZE];
                this->radio_->read(buffer, len);
                this->process_incoming_packet(buffer, len);
            }
        }

        bool DirectolorRadio::enqueue_logical_(const uint8_t radio_code[4], const uint8_t *channels, uint8_t channel_count,
                                               BlindAction action, uint8_t code_attempts, bool mergeable)
        {
            if (channel_count > REMOTE_CHANNELS)
                channel_count = REMOTE_CHANNELS;

            PayloadEntry entry{};
            entry.logical = true;
            entry.mergeable = mergeable;
            entry.payload_ready = false;
            entry.tx_start_announced = false;
            entry.send_attempts = 0;
            entry.action = action;
            entry.channel_count = channel_count;
            entry.code_attempts_left = code_attempts == 0 ? 1 : code_attempts;
            std::memcpy(entry.radio_code, radio_code, 4);
            if (channels != nullptr && channel_count > 0)
                std::memcpy(entry.channels, channels, channel_count);

            if (!this->queue_.enqueue_entry(entry))
            {
                ESP_LOGW(TAG, "Payload queue full (capacity=%u); dropping command",
                         static_cast<unsigned>(PayloadQueue::capacity()));
                return false;
            }
            return true;
        }

        bool DirectolorRadio::prepare_current_payload_()
        {
            PayloadEntry &entry = this->current_sending_payload_;
            if (!entry.logical)
                return false;

            const int built = build_on_air_payload(entry.payload, entry.radio_code, entry.channels, entry.channel_count,
                                                   entry.action, this->command_random_);
            if (built <= 0)
            {
                ESP_LOGE(TAG, "Failed to build radio payload");
                entry.send_attempts = 0;
                entry.payload_ready = false;
                return false;
            }
            entry.payload_ready = true;
            entry.send_attempts = this->message_send_repeats_;
            return true;
        }

        void DirectolorRadio::restart_inflight_(PayloadEntry &entry, uint8_t code_attempts)
        {
            entry.code_attempts_left = code_attempts == 0 ? 1 : code_attempts;
            entry.payload_ready = false;
            entry.tx_start_announced = false;
            this->inflight_gen_++;
            if (entry.send_attempts > 0)
            {
                const int built = build_on_air_payload(entry.payload, entry.radio_code, entry.channels, entry.channel_count,
                                                       entry.action, this->command_random_);
                if (built <= 0)
                {
                    entry.send_attempts = 0;
                    this->current_active_ = false;
                    this->continue_current_ = false;
                    this->abort_requested_ = true;
                    return;
                }
                entry.payload_ready = true;
                entry.send_attempts = this->message_send_repeats_;
                return;
            }

            this->continue_current_ = true;
            this->current_active_ = true;
        }

        void DirectolorRadio::supersede_channel_(const uint8_t radio_code[4], uint8_t channel, BlindAction action)
        {
            for (int index = static_cast<int>(this->queue_.size()) - 1; index >= 0; index--)
            {
                PayloadEntry entry{};
                if (!this->queue_.copy_at(static_cast<uint8_t>(index), entry))
                    continue;
                if (!entry.logical || entry.action == action || !same_radio(entry, radio_code))
                    continue;
                if (!remove_channel(entry, channel))
                    continue;
                if (entry.channel_count == 0)
                    this->queue_.remove_at(static_cast<uint8_t>(index));
                else
                    this->queue_.update_at(static_cast<uint8_t>(index), entry);
            }

            if (!this->current_active_)
                return;
            PayloadEntry &inflight = this->current_sending_payload_;
            if (!inflight.logical || inflight.action == action || !same_radio(inflight, radio_code))
                return;
            if (!remove_channel(inflight, channel))
                return;
            if (inflight.channel_count == 0)
            {
                inflight.send_attempts = 0;
                inflight.logical = false;
                this->current_active_ = false;
                this->continue_current_ = false;
                this->abort_requested_ = true;
                this->inflight_gen_++;
                return;
            }
            const uint8_t attempts = inflight.code_attempts_left == 0 ? 1 : inflight.code_attempts_left;
            this->restart_inflight_(inflight, attempts);
        }

        void DirectolorRadio::prioritize_queued_stops_(const uint8_t radio_code[4])
        {
            bool moved = true;
            while (moved)
            {
                moved = false;
                uint8_t seen_stops = 0;
                for (uint8_t index = 0; index < this->queue_.size(); index++)
                {
                    PayloadEntry entry{};
                    if (!this->queue_.copy_at(index, entry))
                        continue;
                    const bool ours = entry.logical && entry.action == directolor_stop && same_radio(entry, radio_code);
                    if (!ours)
                        continue;
                    if (index != seen_stops)
                    {
                        this->queue_.remove_at(index);
                        if (!this->queue_.insert_at(seen_stops, entry))
                            this->queue_.enqueue_entry(entry);
                        moved = true;
                        break;
                    }
                    seen_stops++;
                }
            }
        }

        bool DirectolorRadio::merge_motion_(const uint8_t radio_code[4], uint8_t channel, BlindAction action,
                                            uint8_t code_attempts)
        {
            if (code_attempts == 0)
                code_attempts = 1;

            struct Slot
            {
                bool in_flight;
                uint8_t queue_index;
            };

            Slot slots[PAYLOAD_QUEUE_SIZE + 1];
            uint8_t slot_count = 0;

            auto matches = [&](const PayloadEntry &entry) {
                return entry.logical && entry.mergeable && entry.action == action && same_radio(entry, radio_code);
            };
            auto load_slot = [&](const Slot &slot, PayloadEntry &out) {
                if (slot.in_flight)
                {
                    out = this->current_sending_payload_;
                    return this->current_active_;
                }
                return this->queue_.copy_at(slot.queue_index, out);
            };
            auto store_slot = [&](const Slot &slot, const PayloadEntry &entry) {
                if (slot.in_flight)
                    this->current_sending_payload_ = entry;
                else
                    this->queue_.update_at(slot.queue_index, entry);
            };

            if (this->current_active_ && matches(this->current_sending_payload_))
            {
                slots[slot_count].in_flight = true;
                slots[slot_count].queue_index = 0;
                slot_count++;
            }
            for (uint8_t i = 0; i < this->queue_.size(); i++)
            {
                PayloadEntry queued{};
                if (!this->queue_.copy_at(i, queued) || !matches(queued))
                    continue;
                slots[slot_count].in_flight = false;
                slots[slot_count].queue_index = i;
                slot_count++;
            }

            uint8_t all[PAYLOAD_QUEUE_SIZE * REMOTE_CHANNELS + 1];
            uint8_t all_count = 0;
            for (uint8_t s = 0; s < slot_count; s++)
            {
                PayloadEntry entry{};
                if (!load_slot(slots[s], entry))
                    continue;
                for (uint8_t c = 0; c < entry.channel_count; c++)
                    insert_channel_sorted(all, all_count, entry.channels[c], sizeof(all));
            }

            const bool added = insert_channel_sorted(all, all_count, channel, sizeof(all));
            if (!added)
            {
                for (uint8_t s = 0; s < slot_count; s++)
                {
                    PayloadEntry entry{};
                    if (!load_slot(slots[s], entry) || !entry_has_channel(entry, channel))
                        continue;
                    entry.code_attempts_left = code_attempts;
                    entry.payload_ready = false;
                    if (slots[s].in_flight)
                        this->restart_inflight_(entry, code_attempts);
                    store_slot(slots[s], entry);
                    return true;
                }
                return true;
            }

            const uint8_t packets_needed =
                static_cast<uint8_t>((all_count + REMOTE_CHANNELS - 1) / REMOTE_CHANNELS);
            const uint8_t new_slots = packets_needed > slot_count ? static_cast<uint8_t>(packets_needed - slot_count) : 0;
            if (static_cast<size_t>(this->queue_.size()) + new_slots > PayloadQueue::capacity())
            {
                ESP_LOGW(TAG, "Payload queue full (capacity=%u); dropping command",
                         static_cast<unsigned>(PayloadQueue::capacity()));
                return false;
            }

            for (uint8_t p = 0; p < packets_needed && p < slot_count; p++)
            {
                const uint8_t begin = static_cast<uint8_t>(p * REMOTE_CHANNELS);
                const uint8_t count = static_cast<uint8_t>(
                    (all_count - begin) > REMOTE_CHANNELS ? REMOTE_CHANNELS : (all_count - begin));
                PayloadEntry entry{};
                if (!load_slot(slots[p], entry))
                    continue;
                if (same_channels(entry, all + begin, count))
                    continue;

                std::memcpy(entry.channels, all + begin, count);
                if (count < REMOTE_CHANNELS)
                    std::memset(entry.channels + count, 0, REMOTE_CHANNELS - count);
                entry.channel_count = count;
                entry.payload_ready = false;
                entry.code_attempts_left = code_attempts;
                if (slots[p].in_flight)
                    this->restart_inflight_(entry, code_attempts);
                store_slot(slots[p], entry);
            }

            if (slot_count > packets_needed)
            {
                uint8_t remove_idx[PAYLOAD_QUEUE_SIZE];
                uint8_t remove_n = 0;
                for (uint8_t s = packets_needed; s < slot_count; s++)
                {
                    if (!slots[s].in_flight)
                        remove_idx[remove_n++] = slots[s].queue_index;
                }
                for (uint8_t i = 0; i < remove_n; i++)
                {
                    for (uint8_t j = static_cast<uint8_t>(i + 1); j < remove_n; j++)
                    {
                        if (remove_idx[j] > remove_idx[i])
                        {
                            const uint8_t tmp = remove_idx[i];
                            remove_idx[i] = remove_idx[j];
                            remove_idx[j] = tmp;
                        }
                    }
                }
                for (uint8_t i = 0; i < remove_n; i++)
                    this->queue_.remove_at(remove_idx[i]);
            }

            for (uint8_t p = slot_count; p < packets_needed; p++)
            {
                const uint8_t begin = static_cast<uint8_t>(p * REMOTE_CHANNELS);
                const uint8_t count = static_cast<uint8_t>(
                    (all_count - begin) > REMOTE_CHANNELS ? REMOTE_CHANNELS : (all_count - begin));
                if (!this->enqueue_logical_(radio_code, all + begin, count, action, code_attempts, true))
                    return false;
            }

            ESP_LOGD(TAG, "Combined %s into %u channel(s) across %u packet(s)",
                     this->blind_action_to_string(action), static_cast<unsigned>(all_count),
                     static_cast<unsigned>(packets_needed));
            return true;
        }

        bool DirectolorRadio::submit_command(const uint8_t radio_code[4], uint8_t channel, BlindAction action,
                                             uint8_t code_attempts)
        {
            if (radio_code == nullptr)
                return false;
            bool queued = false;
            {
                std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
                if (code_attempts == 0)
                    code_attempts = 1;

                this->supersede_channel_(radio_code, channel, action);
                if (!action_is_mergeable(action))
                {
                    uint8_t channels[1] = {channel};
                    const uint8_t count =
                        (action == directolor_join || action == directolor_remove) ? static_cast<uint8_t>(1) : static_cast<uint8_t>(0);
                    queued = this->enqueue_logical_(radio_code, channels, count, action, code_attempts, false);
                }
                else
                {
                    queued = this->merge_motion_(radio_code, channel, action, code_attempts);
                    if (queued && action == directolor_stop)
                        this->prioritize_queued_stops_(radio_code);
                }
            }
            this->notify_worker_();
            return queued;
        }

        void DirectolorRadio::finish_payload_locked_()
        {
            PayloadEntry &entry = this->current_sending_payload_;
            this->last_payload_finish_ms_ = millis();
            ESP_LOGV(TAG, "send code complete");

            const bool logical = entry.logical;
            BlindAction action = entry.action;
            uint8_t radio_code[4];
            uint8_t channels[REMOTE_CHANNELS];
            uint8_t channel_count = entry.channel_count;
            std::memcpy(radio_code, entry.radio_code, 4);
            if (channel_count > REMOTE_CHANNELS)
                channel_count = REMOTE_CHANNELS;
            if (channel_count > 0)
                std::memcpy(channels, entry.channels, channel_count);

            if (logical && entry.code_attempts_left > 0)
                entry.code_attempts_left--;
            if (logical && entry.code_attempts_left > 0)
            {
                entry.payload_ready = false;
                entry.send_attempts = 0;
                this->continue_current_ = true;
                this->current_active_ = true;
                this->radio_->power_down();
                return;
            }

            if (logical)
            {
                TxFrameEvent event{};
                event.action = action;
                event.started = false;
                event.time_ms = this->last_payload_finish_ms_;
                event.channel_count = channel_count;
                std::memcpy(event.radio_code, radio_code, 4);
                if (channel_count > 0)
                    std::memcpy(event.channels, channels, channel_count);
                this->post_tx_event_locked_(event);
            }

            this->continue_current_ = false;
            this->current_active_ = false;
            entry.logical = false;
            entry.send_attempts = 0;
            this->inflight_gen_++;
            if (this->queue_.isEmpty())
                this->enterRemoteCaptureMode();
            else
                this->radio_->power_down();
        }

        void DirectolorRadio::transmit_burst_()
        {
            uint8_t payload[MAX_NRF_PAYLOAD_SIZE];
            uint16_t attempts = 0;
            uint32_t generation = 0;
            {
                std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
                if (!this->current_active_ || this->current_sending_payload_.send_attempts <= 0 || this->abort_requested_)
                    return;
                std::memcpy(payload, this->current_sending_payload_.payload, MAX_NRF_PAYLOAD_SIZE);
                attempts = static_cast<uint16_t>(this->current_sending_payload_.send_attempts);
                generation = this->inflight_gen_;
                this->announce_tx_start_locked_();
            }

            bool stop = false;
            bool ended = false;
            uint16_t sent_this_slice = 0;
            while (attempts > 0)
            {
                if (this->tx_slice_packet_limit_ != 0 && sent_this_slice >= this->tx_slice_packet_limit_)
                    break;

                {
                    std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
                    if (!this->current_active_ || this->abort_requested_)
                    {
                        stop = true;
                        break;
                    }
                    if (this->inflight_gen_ != generation)
                    {
                        std::memcpy(payload, this->current_sending_payload_.payload, MAX_NRF_PAYLOAD_SIZE);
                        attempts = static_cast<uint16_t>(this->current_sending_payload_.send_attempts);
                        generation = this->inflight_gen_;
                        this->announce_tx_start_locked_();
                        if (attempts == 0)
                        {
                            stop = true;
                            break;
                        }
                    }
                }

                ESP_LOGV(TAG, "sending code (attempts left: %d)", attempts);
                const bool queued = this->radio_->write_fast(payload, this->radio_->get_payload_size(), true);
                if (!queued)
                {
                    ESP_LOGW(TAG, "write_fast returned false; recovering TX FIFO");
                    this->finish_tx_standby_("after write_fast");
                }
                attempts--;
                sent_this_slice++;

                if (attempts == 0)
                {
                    this->finish_tx_standby_("end of payload");
                    ended = true;
                    break;
                }
                if (attempts % 3 == 0)
                    this->finish_tx_standby_("TX FIFO flush");
            }

            std::lock_guard<std::recursive_mutex> lock(this->state_mu_);
            if (stop || this->abort_requested_ || !this->current_active_)
            {
                this->abort_requested_ = false;
                this->current_active_ = false;
                this->continue_current_ = false;
                this->current_sending_payload_.send_attempts = 0;
                if (this->radio_ != nullptr)
                    this->radio_->power_down();
                return;
            }
            if (this->inflight_gen_ != generation)
                return;
            if (ended)
            {
                this->current_sending_payload_.send_attempts = 0;
                this->finish_payload_locked_();
                return;
            }
            this->current_sending_payload_.send_attempts = attempts;
        }

        uint32_t DirectolorRadio::tx_worker_slice_()
        {
            std::unique_lock<std::recursive_mutex> lock(this->state_mu_);

            if (this->abort_requested_ && !this->burst_spi_active_)
            {
                this->abort_requested_ = false;
                this->current_active_ = false;
                this->continue_current_ = false;
                this->current_sending_payload_.send_attempts = 0;
                if (this->radio_ != nullptr)
                    this->radio_->power_down();
            }

            // Recovery touches SPI only after TX_RECOVERY_INTERVAL_MS, so a short
            // not-ready window (and the host tests) never probe the chip.
            if (!this->burst_spi_active_)
                this->maybe_recover_radio_();

            const bool in_burst = this->current_active_ && this->current_sending_payload_.send_attempts > 0;
            if (!in_burst && !this->burst_spi_active_)
            {
                if (this->pipelining_apply_pending_)
                    this->apply_pipelining_locked_();
                if (this->apply_listening_locked_())
                    return 0;
            }

            if (this->radio_ == nullptr)
                return TX_WAIT_FOREVER;

            const bool have_command = in_burst || (this->continue_current_ && this->current_active_) || !this->queue_.isEmpty();
            if (!this->radio_->is_ready())
            {
                if (have_command)
                    this->note_not_ready_locked_();
                return have_command ? TX_NOT_READY_RETRY_MS
                                    : (this->listening_desired_ ? TX_IDLE_RX_POLL_MS : TX_WAIT_FOREVER);
            }

            if (!in_burst && this->tx_pipelining_ && !this->dynamic_ack_latched_)
                this->ensure_dynamic_ack_();

            const uint32_t now = millis();
            if (in_burst)
            {
                if (now - this->radio_power_up_ms_ < TX_POWER_UP_SETTLE_MS)
                {
                    const uint32_t remain = TX_POWER_UP_SETTLE_MS - static_cast<uint32_t>(now - this->radio_power_up_ms_);
                    return remain == 0 ? 1 : remain;
                }

                this->burst_spi_active_ = true;
                lock.unlock();
                this->transmit_burst_();
                lock.lock();
                this->burst_spi_active_ = false;

                const bool still_sending = this->current_active_ && this->current_sending_payload_.send_attempts > 0;
                if (!still_sending && this->pipelining_apply_pending_)
                    this->apply_pipelining_locked_();
                if (!still_sending)
                    this->apply_listening_locked_();
                if (still_sending)
                    return 0;
                if (this->last_payload_finish_ms_ != 0 && this->cooldown_ > 0)
                {
                    const uint32_t elapsed = static_cast<uint32_t>(millis() - this->last_payload_finish_ms_);
                    if (elapsed < this->cooldown_)
                        return this->cooldown_ - elapsed;
                }
                if (!this->current_active_ && this->queue_.isEmpty())
                    return this->listening_desired_ ? TX_IDLE_RX_POLL_MS : TX_WAIT_FOREVER;
                return 0;
            }

            if (this->last_payload_finish_ms_ != 0 &&
                (now - this->last_payload_finish_ms_ < this->cooldown_))
            {
                return this->cooldown_ - static_cast<uint32_t>(now - this->last_payload_finish_ms_);
            }

            if (this->continue_current_ && this->current_active_)
            {
                if (!this->prepare_current_payload_())
                {
                    this->current_active_ = false;
                    this->continue_current_ = false;
                    return 0;
                }
            }
            else if (!this->queue_.dequeue(this->current_sending_payload_))
            {
                if (this->listening_applied_ && this->CaptureState_ != REMOTE_STATE_NOT_STARTED &&
                    !this->burst_spi_active_)
                {
                    this->burst_spi_active_ = true;
                    lock.unlock();
                    this->poll_rx_();
                    lock.lock();
                    this->burst_spi_active_ = false;
                }
                return this->listening_desired_ ? TX_IDLE_RX_POLL_MS : TX_WAIT_FOREVER;
            }
            else
            {
                this->current_active_ = true;
                this->continue_current_ = false;
                this->abort_requested_ = false;
                if (!this->prepare_current_payload_())
                {
                    this->current_active_ = false;
                    return 0;
                }
            }

            char payload_hex[MAX_NRF_PAYLOAD_SIZE * 3];
            ESP_LOGV(TAG, "Processing - send_attempts: %d: %s",
                     this->current_sending_payload_.send_attempts,
                     format_hex_pretty_to(payload_hex, this->current_sending_payload_.payload, MAX_NRF_PAYLOAD_SIZE));

            this->radio_->power_up();
            this->radio_power_up_ms_ = now;
            this->stop_listening_and_close_pipes_();
            this->radio_->set_address_width(3);
            static const uint8_t DIRECTOLOR_TX_ADDR[5] = {0x00, 0x00, 0x06, 0x04, 0x06};  // exact bytes the pre-PR#3 library wrote for 0x060406; byte-array form is independent of nrf24_espidf's uint64 byte order
            this->radio_->open_writing_pipe(DIRECTOLOR_TX_ADDR);

            if (ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE)
            {
                this->dump_config();
                this->radio_->dump_config();
            }
            return TX_POWER_UP_SETTLE_MS == 0 ? 1 : TX_POWER_UP_SETTLE_MS;
        }

    } // namespace directolor_radio
} // namespace esphome
