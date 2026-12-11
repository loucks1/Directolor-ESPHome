#include "directolor_cover.h"
#include "esphome/components/directolor_radio/directolor_radio.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esphome/core/version.h"
#include <cmath>
#include <cstring>

// ESPHome 2026.11 stores entity names in flash. A "%s" log argument has to be
// LOG_STR_ARG(get_log_name()). Older releases still expose a RAM C string, and
// each call site keeps the expression it used before (name_ or get_name()).
#if ESPHOME_VERSION_CODE >= VERSION_CODE(2026, 11, 0)
#define DIRECTOROLOR_LOG_NAME(legacy_name) LOG_STR_ARG(this->get_log_name())
#else
#define DIRECTOROLOR_LOG_NAME(legacy_name) legacy_name
#endif

namespace esphome
{
    namespace directolor_cover
    {
        static const char *TAG = "directolor_cover";
        static constexpr uint32_t PROGRESS_LOG_MS = directolor_radio::POSITION_PUBLISH_INTERVAL_MS;

        using directolor_radio::BlindAction;
        using directolor_radio::TxFrameEvent;
        using directolor_radio::directolor_close;
        using directolor_radio::directolor_duplicate;
        using directolor_radio::directolor_join;
        using directolor_radio::directolor_open;
        using directolor_radio::directolor_remove;
        using directolor_radio::directolor_stop;
        using directolor_radio::directolor_tiltClose;
        using directolor_radio::directolor_tiltOpen;

        float position_from_elapsed(float start, float direction, uint32_t elapsed_ms, uint32_t duration_ms)
        {
            float value = start;
            if (duration_ms != 0)
                value = start + direction * (static_cast<float>(elapsed_ms) / static_cast<float>(duration_ms));
            if (value < 0.0f)
                return 0.0f;
            if (value > 1.0f)
                return 1.0f;
            return value;
        }

        void DirectolorCover::dump_config()
        {
            ESP_LOGCONFIG(TAG, "Directolor Cover '%s'", DIRECTOROLOR_LOG_NAME(this->name_.c_str()));
            char code_hex[16];
            ESP_LOGCONFIG(TAG, "  Radio Code: %s",
                          format_hex_pretty_to(code_hex, this->radio_code_.data(), this->radio_code_.size()));
            ESP_LOGCONFIG(TAG, "  Movement Duration: %.2f seconds", this->movement_duration_ms_ / 1000.0f);
            ESP_LOGCONFIG(TAG, "  Tilt Duration: %.2f seconds", this->tilt_duration_ms_ / 1000.0f);
            ESP_LOGCONFIG(TAG, "  Tilt Supported: %s", this->tilt_supported_ ? "Yes" : "No");
            ESP_LOGCONFIG(TAG, "  Channel: %d", this->channel_);
            ESP_LOGCONFIG(TAG, "  Restore Mode: %s",
                          this->restore_mode_ == DIRECTOLOR_COVER_RESTORE ? "RESTORE" : "NO_RESTORE");
        }

        cover::CoverTraits DirectolorCover::get_traits()
        {
            auto traits = cover::CoverTraits();
            traits.set_supports_position(this->movement_duration_ms_ != 0);
            traits.set_supports_tilt(this->tilt_supported_);
            traits.set_supports_stop(true);
            traits.set_is_assumed_state(true);
            return traits;
        }

        void DirectolorCover::setup()
        {
            ESP_LOGCONFIG(TAG, "Setting up Directolor Cover '%s'", DIRECTOROLOR_LOG_NAME(this->get_name().c_str()));
            this->disable_loop();
            if (this->hub_ != nullptr)
            {
                this->hub_->add_tx_listener([this](const TxFrameEvent &event) { this->on_radio_tx_(event); });
            }

            // restore_state_() also binds the RTC preference so later publish_state()
            // calls keep saving. apply() copies position and tilt and publishes.
            // It does not call control(), so boot never transmits or moves the blind.
            auto restore = this->restore_state_();
            if (this->restore_mode_ != DIRECTOLOR_COVER_RESTORE || !restore.has_value())
                return;

            ESP_LOGI(TAG, "Restored '%s' to position %.0f%% tilt %.0f%% without sending a command",
                     DIRECTOROLOR_LOG_NAME(this->get_name().c_str()), restore->position * 100.0f, restore->tilt * 100.0f);
            restore->apply(this);
        }

        bool DirectolorCover::event_is_for_this_(const TxFrameEvent &event) const
        {
            if (std::memcmp(event.radio_code, this->radio_code_.data(), this->radio_code_.size()) != 0)
                return false;
            for (uint8_t i = 0; i < event.channel_count; i++)
            {
                if (event.channels[i] == this->channel_)
                    return true;
            }
            return false;
        }

        bool DirectolorCover::freeze_motion_()
        {
            this->cancel_timeout("delayed_stop");
            const bool was = this->timing_active_ || this->track_pending_;
            if (this->timing_active_)
                this->recompute_motion_();
            this->timing_active_ = false;
            this->track_pending_ = false;
            this->current_operation = cover::COVER_OPERATION_IDLE;
            if (!was)
                this->disable_loop();
            return was;
        }

        void DirectolorCover::recompute_motion_()
        {
            if (!this->timing_active_)
                return;
            const uint32_t now = millis();
            const uint32_t elapsed = now - this->move_start_ms_;
            const float value = position_from_elapsed(this->track_start_, this->track_direction_, elapsed, this->track_duration_ms_);
            if (this->track_axis_ == MotionAxis::TILT)
                this->tilt = value;
            else
                this->position = value;
        }

        void DirectolorCover::finish_motion_(bool publish)
        {
            this->cancel_timeout("delayed_stop");
            if (this->timing_active_)
                this->recompute_motion_();
            this->timing_active_ = false;
            this->track_pending_ = false;
            this->current_operation = cover::COVER_OPERATION_IDLE;
            this->disable_loop();
            if (publish)
                this->publish_state();
        }

        void DirectolorCover::arm_motion_(MotionAxis axis, BlindAction action, cover::CoverOperation operation, float start,
                                          float target, uint32_t duration_ms, bool endpoint)
        {
            const float delta = target - start;
            this->track_pending_ = true;
            this->timing_active_ = false;
            this->track_axis_ = axis;
            this->track_action_ = action;
            this->track_operation_ = operation;
            this->track_start_ = start;
            this->track_target_ = target;
            this->track_direction_ = delta < 0.0f ? -1.0f : 1.0f;
            this->track_duration_ms_ = duration_ms;
            this->track_endpoint_ = endpoint;
            const float distance = delta < 0.0f ? -delta : delta;
            this->track_travel_ms_ = static_cast<uint32_t>(static_cast<float>(duration_ms) * distance);
        }

        void DirectolorCover::on_radio_tx_(const TxFrameEvent &event)
        {
            // Finish events mark the end of the burst, not the end of blind travel.
            if (!event.started || !this->event_is_for_this_(event))
                return;
            if (!this->track_pending_ || event.action != this->track_action_)
                return;

            this->track_pending_ = false;
            if (this->track_duration_ms_ == 0 || this->track_travel_ms_ == 0)
            {
                if (this->track_axis_ == MotionAxis::TILT)
                    this->tilt = this->track_target_;
                else
                    this->position = this->track_target_;
                this->current_operation = cover::COVER_OPERATION_IDLE;
                this->publish_state();
                return;
            }

            this->timing_active_ = true;
            this->move_start_ms_ = event.time_ms;
            this->last_publish_ms_ = event.time_ms;
            this->current_operation = this->track_operation_;
            this->recompute_motion_();

            if (!this->track_endpoint_)
            {
                const uint32_t now = millis();
                const uint32_t elapsed = now - event.time_ms;
                const uint32_t delay = this->track_travel_ms_ > elapsed ? this->track_travel_ms_ - elapsed : 0;
                this->set_timeout("delayed_stop", delay, [this]() {
                    this->recompute_motion_();
                    ESP_LOGD(TAG, "Scheduled stop executed for %s", DIRECTOROLOR_LOG_NAME(this->get_name().c_str()));
                    // issue_shade_command freezes the estimated position, then Stop
                    // supersedes whatever move is still on the air.
                    this->issue_shade_command(directolor_stop);
                });
            }

            this->enable_loop();
            this->publish_state();
            ESP_LOGD(TAG, "%s motion started at TX (%s -> %.2f)", DIRECTOROLOR_LOG_NAME(this->get_name().c_str()),
                     this->hub_ != nullptr ? this->hub_->blind_action_to_string(this->track_action_) : "?",
                     this->track_target_);
        }

        void DirectolorCover::loop()
        {
            if (!this->timing_active_)
            {
                this->disable_loop();
                return;
            }

            this->recompute_motion_();
            const float current = this->track_axis_ == MotionAxis::TILT ? this->tilt : this->position;
            const bool reached = this->track_endpoint_ &&
                                 ((this->track_operation_ == cover::COVER_OPERATION_OPENING && current >= this->track_target_) ||
                                  (this->track_operation_ == cover::COVER_OPERATION_CLOSING && current <= this->track_target_));
            if (reached)
            {
                if (this->track_axis_ == MotionAxis::TILT)
                    this->tilt = this->track_target_;
                else
                    this->position = this->track_target_;
                this->finish_motion_(true);
                return;
            }

            this->publish_progress_();
        }

        void DirectolorCover::publish_progress_()
        {
            const uint32_t now = millis();
            if (now - this->last_publish_ms_ < PROGRESS_LOG_MS)
                return;
            this->last_publish_ms_ = now;
            this->publish_state(false);
        }

        bool DirectolorCover::enqueue_command_(BlindAction action)
        {
            if (this->hub_ == nullptr)
            {
                ESP_LOGE(TAG, "No radio hub for '%s'", DIRECTOROLOR_LOG_NAME(this->get_name().c_str()));
                return false;
            }

            ESP_LOGI(TAG, "Issuing shade command for '%s': action=%s", DIRECTOROLOR_LOG_NAME(this->get_name().c_str()),
                     this->hub_->blind_action_to_string(action));

            // Join/remove are one-shot and always followed by a duplicate pairing frame.
            // Repeating them can re-trigger programming on the blind, and their frames
            // are not multi-channel motion packets, so they are not merged.
            if (action == directolor_join || action == directolor_remove)
            {
                bool ok = this->hub_->submit_command(this->radio_code_.data(), this->channel_, action, 1);
                if (!ok)
                    ESP_LOGW(TAG, "Failed to enqueue command for '%s' (queue full)", DIRECTOROLOR_LOG_NAME(this->get_name().c_str()));
                if (!this->hub_->submit_command(this->radio_code_.data(), this->channel_, directolor_duplicate, 1))
                {
                    ESP_LOGW(TAG, "Failed to enqueue command for '%s' (queue full)", DIRECTOROLOR_LOG_NAME(this->get_name().c_str()));
                    ok = false;
                }
                return ok;
            }

            const uint8_t attempts = this->hub_->get_code_attempts();
            if (!this->hub_->submit_command(this->radio_code_.data(), this->channel_, action, attempts))
            {
                ESP_LOGW(TAG, "Failed to enqueue command for '%s' (queue full)", DIRECTOROLOR_LOG_NAME(this->get_name().c_str()));
                return false;
            }
            return true;
        }

        void DirectolorCover::issue_shade_command(BlindAction blind_action)
        {
            const bool changed = this->freeze_motion_();
            this->enqueue_command_(blind_action);
            if (changed)
                this->publish_state();
        }

        void DirectolorCover::control(const cover::CoverCall &call)
        {
            if (call.get_stop())
            {
                this->issue_shade_command(directolor_stop);
                this->publish_state();
                return;
            }

            if (call.get_position().has_value())
            {
                const float pos = *call.get_position();
                const bool was_moving = this->timing_active_ || this->track_pending_;
                this->freeze_motion_();
                const float start = this->position;
                const bool endpoint = pos == cover::COVER_OPEN || pos == cover::COVER_CLOSED;

                if (!endpoint && pos == start)
                {
                    ESP_LOGI(TAG, "Shade '%s' already at requested position.", DIRECTOROLOR_LOG_NAME(this->get_name().c_str()));
                    if (was_moving)
                        this->enqueue_command_(directolor_stop);
                }
                else if (this->movement_duration_ms_ == 0 && !endpoint)
                {
                    // No travel time to integrate. Send the direction the caller asked for
                    // and a stop; position updates when that move frame goes out.
                    const BlindAction action = pos < start ? directolor_close : directolor_open;
                    if (this->enqueue_command_(action))
                        this->arm_motion_(MotionAxis::POSITION, action,
                                          pos < start ? cover::COVER_OPERATION_CLOSING : cover::COVER_OPERATION_OPENING, start, pos,
                                          0, false);
                }
                else
                {
                    BlindAction action = directolor_open;
                    cover::CoverOperation operation = cover::COVER_OPERATION_OPENING;
                    if (pos == cover::COVER_CLOSED || pos < start)
                    {
                        action = directolor_close;
                        operation = cover::COVER_OPERATION_CLOSING;
                    }
                    if (this->enqueue_command_(action))
                    {
                        this->arm_motion_(MotionAxis::POSITION, action, operation, start, pos, this->movement_duration_ms_, endpoint);
                        if (this->tilt_supported_)
                            this->tilt = 0;
                    }
                }
                this->publish_state();
            }

            if (call.get_tilt().has_value())
            {
                const float tilt_val = *call.get_tilt();
                const bool was_moving = this->timing_active_ || this->track_pending_;
                this->freeze_motion_();
                const float start = this->tilt;
                const bool endpoint = tilt_val == 0.0f || tilt_val == 1.0f;

                if (!endpoint && tilt_val == start)
                {
                    ESP_LOGD(TAG, "Current tilt matches requested tilt.");
                    if (was_moving)
                        this->enqueue_command_(directolor_stop);
                    this->publish_state();
                    return;
                }

                BlindAction action = tilt_val < start ? directolor_tiltClose : directolor_tiltOpen;
                cover::CoverOperation operation =
                    tilt_val < start ? cover::COVER_OPERATION_CLOSING : cover::COVER_OPERATION_OPENING;
                if (this->enqueue_command_(action))
                    this->arm_motion_(MotionAxis::TILT, action, operation, start, tilt_val, this->tilt_duration_ms_, endpoint);
                this->publish_state();
            }
        }

    } // namespace directolor_cover
} // namespace esphome

#undef DIRECTOROLOR_LOG_NAME
