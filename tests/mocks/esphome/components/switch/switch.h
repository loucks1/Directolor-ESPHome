#pragma once

namespace esphome {
namespace switch_ {
// Host stand-in for esphome/components/switch/switch.h. Enough for the
// pipelining switch to publish state without calling into the radio.
class Switch {
 public:
  virtual ~Switch() = default;
  void publish_state(bool new_state) {
    state = new_state;
    publish_count_++;
  }
  bool state{false};
  int publish_count_{0};

 protected:
  virtual void write_state(bool) = 0;
};
}  // namespace switch_
}  // namespace esphome
