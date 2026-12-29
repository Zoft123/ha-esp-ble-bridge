
#pragma once

#include <cstdint>
#include <vector>

#include "esphome/core/component.h"
#include "esphome/components/light/light_output.h"

namespace esphome {
namespace fastcon {

class FastconController; // fwd decl

class FastconLight : public Component, public light::LightOutput {
 public:
  FastconLight() = default;
  explicit FastconLight(int light_id) { this->light_id_ = static_cast<uint8_t>(light_id); }

  void set_controller(FastconController *c) { controller_ = c; }
  void set_light_id(uint8_t id) { light_id_ = id; }
  // Makes this a group of the brMesh app instead of a single light. `light_ids`: its lamps.
  void set_group(uint8_t group_id, const std::vector<uint8_t> &light_ids) {
    group_id_ = group_id;
    member_ids_ = light_ids;
  }
  void set_supports_cwww(bool v) { supports_cwww_ = v; }
  void set_color_interlock(bool v) { color_interlock_ = v; }
  // 0 = color lamp (RGB/RGBW/RGBCW), 1 = cold/warm white only, 2 = brightness only
  void set_kind(uint8_t kind) { kind_ = kind; }

  // LightOutput interface
  light::LightTraits get_traits() override;
  void setup_state(light::LightState *state) override;
  void write_state(light::LightState *state) override;

 protected:
  std::vector<uint8_t> encode_(light::LightState *state);
  void write_group_(light::LightState *state, const std::vector<uint8_t> &light_bytes);

  FastconController *controller_{nullptr};
  uint8_t light_id_{0};
  bool supports_cwww_{false};
  bool color_interlock_{false};
  bool first_write_{true};
  uint8_t kind_{0};
  uint8_t group_id_{0};  // 0 = single light
  std::vector<uint8_t> member_ids_;
  bool group_on_{false};
  uint32_t seen_all_off_{0};
};

}  // namespace fastcon
}  // namespace esphome
