#pragma once
#include <set>
#include "light_color_values.h"
namespace esphome { namespace light {
class LightTraits {
 public:
  void set_supported_color_modes(std::set<ColorMode> modes) { modes_ = modes; }
  bool supports_color_mode(ColorMode mode) const { return modes_.count(mode) > 0; }
  void set_min_mireds(float v) { min_mireds_ = v; }
  void set_max_mireds(float) {}
  float get_min_mireds() const { return min_mireds_; }
 protected:
  std::set<ColorMode> modes_;
  float min_mireds_{0};
};
class LightState;
class LightOutput {
 public:
  virtual LightTraits get_traits() = 0;
  virtual void setup_state(LightState *state) {}
  virtual void write_state(LightState *state) = 0;
};
class LightState {
 public:
  explicit LightState(LightOutput *output = nullptr) : output_(output) {}
  LightColorValues current_values, remote_values;
  LightTraits get_traits() { return output_ == nullptr ? LightTraits() : output_->get_traits(); }
  void publish_state() { published++; }
  int published{0};
 protected:
  LightOutput *output_;
};
}}
