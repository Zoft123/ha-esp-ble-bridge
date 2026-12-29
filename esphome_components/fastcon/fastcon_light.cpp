
#include <algorithm>
#include "esphome/core/log.h"
#include "esphome/components/light/light_state.h"
#include "fastcon_controller.h"
#include "fastcon_light.h"

#ifndef FASTCON_VERSION
#define FASTCON_VERSION "0.3.3-dev"
#endif

namespace esphome {
namespace fastcon {

static const char *const TAG = "fastcon.light";

static const uint8_t KIND_CCT = 1;
static const uint8_t KIND_DIMMABLE = 2;

light::LightTraits FastconLight::get_traits() {
  light::LightTraits t;
  if (this->kind_ == KIND_DIMMABLE) {
    t.set_supported_color_modes({light::ColorMode::BRIGHTNESS});
    return t;
  }
  if (this->kind_ == KIND_CCT) {
    t.set_supported_color_modes({light::ColorMode::COLD_WARM_WHITE});
    t.set_min_mireds(153.0f);
    t.set_max_mireds(500.0f);
    return t;
  }
  if (this->color_interlock_) {
    if (this->supports_cwww_) {
      t.set_supported_color_modes({light::ColorMode::RGB, light::ColorMode::COLD_WARM_WHITE});
    } else {
      t.set_supported_color_modes({light::ColorMode::RGB, light::ColorMode::WHITE});
    }
  } else {
    if (this->supports_cwww_) {
      t.set_supported_color_modes({light::ColorMode::RGB_COLD_WARM_WHITE});
    } else {
      t.set_supported_color_modes({light::ColorMode::RGB_WHITE});
    }
  }

  if (this->supports_cwww_) {
    t.set_min_mireds(153.0f);
    t.set_max_mireds(500.0f);
  }
  
  return t;
}

void FastconLight::setup_state(light::LightState *state) {
  if (this->controller_ == nullptr)
    return;
  if (this->group_id_ != 0) {
    this->controller_->set_group_members(this->group_id_, this->member_ids_);
  } else {
    this->controller_->register_light(this->light_id_, state);
  }
}

std::vector<uint8_t> FastconLight::encode_(light::LightState *state) {
  auto &values = state->current_values;
  if (this->kind_ == KIND_DIMMABLE) {
    // Brightness-only lamps take a single byte: 0x80 | brightness (7 bit), or 0 for off.
    if (!values.is_on())
      return {0x00};
    uint8_t bri = static_cast<uint8_t>(std::min(values.get_brightness() * 127.0f + 0.5f, 127.0f));
    return {static_cast<uint8_t>(0x80 | (bri == 0 ? 1 : bri))};
  }
  if (values.get_color_mode() == light::ColorMode::WHITE)
    return this->controller_->get_white_light_data(state);
  return this->controller_->get_light_data(state);
}

void FastconLight::write_group_(light::LightState *state, const std::vector<uint8_t> &light_bytes) {
  const auto &values = state->current_values;
  std::vector<light::LightState *> members;
  bool all_on = this->group_on_ && this->seen_all_off_ == this->controller_->get_all_off_count();
  for (uint8_t id : this->member_ids_) {
    auto *member = this->controller_->find_light(id);
    if (member == nullptr) {
      all_on = false;  // on another controller: it may be off, so send the power command to be safe
      continue;
    }
    members.push_back(member);
    all_on = all_on && member->remote_values.is_on();
  }

  // Lamps go from off to on with a 1 byte power command, like the app sends; repeating it while they are
  // on would briefly bring back their previous state. The brightness byte of dimmable lamps is one itself.
  if (values.is_on() && !all_on && this->kind_ != KIND_DIMMABLE)
    this->controller_->queue_group(this->group_id_, {0x80}, true);
  this->controller_->queue_group(this->group_id_, light_bytes);
  this->group_on_ = values.is_on();
  if (!this->group_on_)
    this->controller_->note_group_off();
  this->seen_all_off_ = this->controller_->get_all_off_count();

  // Show the new state on the members' entities, without sending anything for them.
  for (auto *member : members) {
    if (member->get_traits().supports_color_mode(values.get_color_mode())) {
      member->remote_values = values;
    } else {
      member->remote_values.set_state(values.is_on());
      member->remote_values.set_brightness(values.get_brightness());
    }
    member->current_values = member->remote_values;
    member->publish_state();
  }
  ESP_LOGD(TAG, "Group %u: %s", this->group_id_, values.is_on() ? "on" : "off");
}

void FastconLight::write_state(light::LightState *state) {
  if (this->controller_ == nullptr) {
    ESP_LOGW(TAG, "No controller bound; dropping command");
    return;
  }

  // The first write is the state restored at boot. Sending it would switch every lamp whenever the
  // ESP32 restarts, so skip it (the lamps keep whatever state they are in).
  if (this->first_write_) {
    this->first_write_ = false;
    return;
  }

  const std::vector<uint8_t> light_bytes = this->encode_(state);
  if (this->group_id_ != 0) {
    this->write_group_(state, light_bytes);
    return;
  }

  // Wrap into inner payload for this light_id
  std::vector<uint8_t> payload = this->controller_->single_control(this->light_id_, light_bytes);

  // Queue it for advertisement
  this->controller_->queueCommand(this->light_id_, payload);

  ESP_LOGV(TAG, "Queued state v%s: light_id=%u, payload_len=%d",
           FASTCON_VERSION, (unsigned)this->light_id_, (int)payload.size());
}

}  // namespace fastcon
}  // namespace esphome
