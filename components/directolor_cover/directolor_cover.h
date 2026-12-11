#pragma once
#include "esphome/core/component.h"
#include "esphome/components/cover/cover.h"
#include "esphome/components/directolor_radio/directolor_radio_types.h"
#include <array>
#include <cstdint>
#include <vector>
#include <algorithm>

namespace esphome
{
  namespace directolor_radio
  {
    class DirectolorRadio;
  }

  namespace directolor_cover
  {
    /// Estimated position after `elapsed_ms` of travel.
    /// `direction` is +1 opening and -1 closing. Result is clamped to 0..1.
    /// A zero duration leaves `start` unchanged (still clamped).
    float position_from_elapsed(float start, float direction, uint32_t elapsed_ms, uint32_t duration_ms);

    /// How a cover treats its saved position at boot.
    /// RESTORE republishes that position and does not transmit or move.
    /// There is no restore-and-call mode: calling control() would send RF.
    enum DirectolorCoverRestoreMode : uint8_t
    {
      DIRECTOLOR_COVER_NO_RESTORE = 0,
      DIRECTOLOR_COVER_RESTORE,
    };

    class DirectolorCover : public cover::Cover, public Component
    {
    public:
      void set_radio_hub(directolor_radio::DirectolorRadio *hub) { this->hub_ = hub; }
      void set_restore_mode(DirectolorCoverRestoreMode mode) { this->restore_mode_ = mode; }
      void set_radio_code(const std::vector<uint8_t> &code)
      {
        for (size_t i = 0; i < std::min(code.size(), radio_code_.size()); i++)
        {
          radio_code_[i] = code[i];
        }
      }
      void set_movement_duration(float seconds) { this->movement_duration_ms_ = static_cast<uint32_t>(seconds * 1000.0f); }
      void set_tilt_duration(uint32_t milliseconds) { this->tilt_duration_ms_ = milliseconds; }
      void set_tilt_supported(bool tilt_support) { this->tilt_supported_ = tilt_support; }
      void set_channel(int channel) { this->channel_ = channel; }

      void issue_shade_command(directolor_radio::BlindAction blind_action);

      void dump_config() override;
      cover::CoverTraits get_traits() override;
      void control(const cover::CoverCall &call) override;
      void setup() override;
      void loop() override;

    protected:
      enum class MotionAxis : uint8_t
      {
        NONE = 0,
        POSITION,
        TILT,
      };

      bool enqueue_command_(directolor_radio::BlindAction action);
      /// Recompute an in-progress move and clear tracking. Does not transmit.
      bool freeze_motion_();
      void arm_motion_(MotionAxis axis, directolor_radio::BlindAction action, cover::CoverOperation operation,
                       float start, float target, uint32_t duration_ms, bool endpoint);
      void on_radio_tx_(const directolor_radio::TxFrameEvent &event);
      bool event_is_for_this_(const directolor_radio::TxFrameEvent &event) const;
      void recompute_motion_();
      void finish_motion_(bool publish);
      void publish_progress_();

      directolor_radio::DirectolorRadio *hub_{nullptr};
      std::array<uint8_t, 4> radio_code_{{0x06, 0x04, 0x05, 0x12}};
      uint32_t movement_duration_ms_{0};
      uint32_t tilt_duration_ms_{5000};
      bool tilt_supported_{false};
      uint8_t channel_{1};
      DirectolorCoverRestoreMode restore_mode_{DIRECTOLOR_COVER_RESTORE};

      bool track_pending_{false};
      bool timing_active_{false};
      bool track_endpoint_{false};
      MotionAxis track_axis_{MotionAxis::NONE};
      directolor_radio::BlindAction track_action_{directolor_radio::directolor_open};
      cover::CoverOperation track_operation_{cover::COVER_OPERATION_IDLE};
      float track_start_{0};
      float track_target_{0};
      float track_direction_{0};
      uint32_t track_duration_ms_{0};
      uint32_t track_travel_ms_{0};
      uint32_t move_start_ms_{0};
      uint32_t last_publish_ms_{0};
    };
  }; // namespace directolor_cover
} // namespace esphome
