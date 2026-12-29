#include <algorithm>
#include <cstdint>
#include <cstring>
#include "esphome/core/component_iterator.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/components/light/color_mode.h"
#include "esphome/components/light/light_state.h"
#include "fastcon_color_helpers.h"
#include "fastcon_controller.h"
#include "protocol.h"

#ifndef FASTCON_VERSION
#define FASTCON_VERSION "0.3.2-dev"
#endif

namespace esphome {
namespace fastcon {

static const char *const TAG = "fastcon.controller";

light::LightState *FastconController::find_light(uint8_t light_id) const {
  for (auto &entry : lights_)
    if (entry.first == light_id)
      return entry.second;
  return nullptr;
}

void FastconController::set_group_members(uint8_t group_id, const std::vector<uint8_t> &light_ids) {
  std::bitset<256> members;
  for (uint8_t id : light_ids)
    members.set(id);
  group_members_.emplace_back(TARGET_APP_GROUP + group_id, members);
}

void FastconController::queue_group(uint8_t group_id, const std::vector<uint8_t> &light_data, bool required) {
  // [data length + 3 | 3] [device type 43050, little-endian] [group number] [light data]. The app sends the
  // RGBCW type for groups of every lamp type.
  std::vector<uint8_t> payload(12, 0);
  payload[0] = static_cast<uint8_t>((((light_data.size() + 3) & 0x0F) << 4) | 0x03);
  payload[1] = 0x2A;
  payload[2] = 0xA8;
  payload[3] = group_id;
  std::copy_n(light_data.begin(), std::min<size_t>(light_data.size(), 8), payload.begin() + 4);
  this->queueCommand(TARGET_APP_GROUP + group_id, this->generate_command(5, 0, payload, true), required);
}

bool FastconController::target_covers_(uint32_t wide, uint32_t narrow) const {
  const bool narrow_is_light = narrow >= 1 && narrow <= 255;
  if (wide == TARGET_BROADCAST)
    return narrow_is_light || narrow == TARGET_GROUPS || narrow >= TARGET_APP_GROUP;
  if (wide < TARGET_APP_GROUP || !narrow_is_light)
    return false;
  for (auto &group : group_members_)
    if (group.first == wide)
      return group.second.test(narrow);
  return false;
}

bool FastconController::shares_lamps_(uint32_t a, uint32_t b) const {
  // Temporary groups are picked by a mask, so they may hold any lamp of an app group.
  if ((a == TARGET_GROUPS && b >= TARGET_APP_GROUP) || (b == TARGET_GROUPS && a >= TARGET_APP_GROUP))
    return true;
  return target_covers_(a, b) || target_covers_(b, a);
}

bool FastconController::must_wait_(const Slot &slot) const {
  const uint32_t order = slot.submissions.front().order;
  return std::any_of(slots_.begin(), slots_.end(), [&](const Slot &other) {
    return !other.submissions.empty() && other.submissions.front().order < order &&
           shares_lamps_(slot.target, other.target);
  });
}

bool FastconController::keep_required_(Submission &sub) {
  size_t last_required = SIZE_MAX;
  if (!sub.first_pass_done) {
    for (size_t i = sub.cursor; i < sub.packets.size(); i++) {
      if (sub.packets[i].required && !sub.packets[i].sent)
        last_required = i;
    }
  }
  if (last_required == SIZE_MAX)
    return false;
  // Keep it up to its last required packet; the state after that is superseded.
  sub.packets.resize(last_required + 1);
  sub.rounds_left = 1;
  return true;
}

void FastconController::queueCommand(uint32_t target, const std::vector<uint8_t> &data, bool required,
                                     uint32_t owner) {
  std::lock_guard<std::mutex> lock(queue_mutex_);
  if (owner == 0)
    owner = target;

  auto it = std::find_if(slots_.begin(), slots_.end(), [target](const Slot &s) { return s.target == target; });
  if (it == slots_.end()) {
    slots_.push_back(Slot{target, 0, {}});
    it = slots_.end() - 1;
  }
  Slot &slot = *it;

  if (slot.tick != tick_ || slot.submissions.empty() || slot.submissions.back().owner != owner) {
    // A new state from this owner. Its older submissions are superseded: drop them, unless one still
    // holds a required packet that has not been sent yet. Those, and other owners' submissions
    // that have not been sent completely, are kept but sent only once.
    std::deque<Submission> kept;
    for (auto &sub : slot.submissions) {
      if (sub.owner != owner) {
        if (!sub.first_pass_done || sub.cursor != 0) {
          sub.rounds_left = 1;
          kept.push_back(std::move(sub));
        } else {
          dropped_count_++;
        }
        continue;
      }
      if (keep_required_(sub)) {
        kept.push_back(std::move(sub));
      } else {
        dropped_count_++;
      }
    }
    slot.submissions = std::move(kept);
    slot.submissions.push_back(Submission{owner, next_order_++, {}, 0, repeats_, false});
    slot.tick = tick_;

    // A group or broadcast command also replaces what is pending for the lamps it reaches; otherwise a
    // repeat of an older single light command could undo it. next_packet_() removes emptied slots.
    for (auto &other : slots_) {
      if (!target_covers_(target, other.target))
        continue;
      std::deque<Submission> still_needed;
      for (auto &sub : other.submissions) {
        if (keep_required_(sub))
          still_needed.push_back(std::move(sub));
        else
          dropped_count_++;
      }
      other.submissions = std::move(still_needed);
    }
  }

  slot.submissions.back().packets.push_back(Packet{data, required, false});

  // Bound memory: if far too much is pending, drop the oldest submissions first.
  size_t total = 0;
  for (auto &s : slots_)
    for (auto &sub : s.submissions)
      total += sub.packets.size();
  while (total > max_queue_size_) {
    Slot *oldest = nullptr;
    for (auto &s : slots_)
      if (s.submissions.size() > 1 && (oldest == nullptr || s.submissions.size() > oldest->submissions.size()))
        oldest = &s;
    if (oldest == nullptr)
      break;
    total -= oldest->submissions.front().packets.size();
    oldest->submissions.pop_front();
    dropped_count_++;
    ESP_LOGW(TAG, "Too many pending commands, dropped an old one for target %u", (unsigned) oldest->target);
  }
}

void FastconController::clear_queue() {
  std::lock_guard<std::mutex> lock(queue_mutex_);
  slots_.clear();
  next_slot_ = 0;
}

size_t FastconController::get_queue_size() const {
  std::lock_guard<std::mutex> lock(queue_mutex_);
  size_t total = 0;
  for (auto &s : slots_)
    for (auto &sub : s.submissions)
      total += sub.packets.size() - sub.cursor;
  return total;
}

void FastconController::setup() {}

void FastconController::dump_config() {
  ESP_LOGCONFIG(TAG, "FastCon BLE Controller:");
  ESP_LOGCONFIG(TAG, "  Advertisement interval: %u-%u (x0.625ms)", adv_interval_min_, adv_interval_max_);
  ESP_LOGCONFIG(TAG, "  Advertisement duration: %ums, gap: %ums", adv_duration_, adv_gap_);
  ESP_LOGCONFIG(TAG, "  Repeats per command: %u", repeats_);
}

bool FastconController::next_packet_(std::vector<uint8_t> &out) {
  std::lock_guard<std::mutex> lock(queue_mutex_);

  // Drop finished targets.
  for (auto &slot : slots_) {
    while (!slot.submissions.empty() && slot.submissions.front().packets.empty())
      slot.submissions.pop_front();
  }
  // Remove empty slots, keeping the round-robin position on the same target.
  size_t kept = 0;
  const size_t old_next = next_slot_;
  for (size_t i = 0; i < slots_.size(); i++) {
    if (slots_[i].submissions.empty()) {
      if (i < old_next && next_slot_ > 0)
        next_slot_--;
      continue;
    }
    if (kept != i)
      slots_[kept] = std::move(slots_[i]);
    kept++;
  }
  slots_.resize(kept);
  if (slots_.empty())
    return false;

  // Round-robin over targets, but every target's first transmission goes before any repeat, so a
  // large change (many lights at once) reaches every lamp once as fast as possible. A command waits for
  // older ones that reach the same lamps (group, then one of its lights), so the newest state wins. The
  // oldest command never waits, so there is always one to send.
  const size_t count = slots_.size();
  size_t pick = count;
  for (size_t i = 0; i < count; i++) {
    const size_t idx = (next_slot_ + i) % count;
    const bool first_pass = !slots_[idx].submissions.front().first_pass_done;
    if ((!first_pass && pick != count) || must_wait_(slots_[idx]))
      continue;
    pick = idx;
    if (first_pass)
      break;
  }
  if (pick == count)
    return false;

  Slot &slot = slots_[pick];
  Submission &sub = slot.submissions.front();
  Packet &packet = sub.packets[sub.cursor];
  out = packet.data;
  packet.sent = true;

  sub.cursor++;
  if (sub.cursor >= sub.packets.size()) {
    sub.cursor = 0;
    sub.first_pass_done = true;
    if (sub.rounds_left <= 1) {
      slot.submissions.pop_front();
    } else {
      sub.rounds_left--;
    }
  }
  next_slot_ = pick + 1;
  return true;
}

bool FastconController::start_advertising_(const std::vector<uint8_t> &data) {
  esp_ble_adv_params_t adv_params = {
      .adv_int_min = adv_interval_min_,
      .adv_int_max = adv_interval_max_,
      .adv_type = ADV_TYPE_NONCONN_IND,
      .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
      .peer_addr = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
      .peer_addr_type = BLE_ADDR_TYPE_PUBLIC,
      .channel_map = ADV_CHNL_ALL,
      .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
  };

  uint8_t adv_data_raw[31] = {0};
  uint8_t adv_data_len = 0;

  // Flags
  adv_data_raw[adv_data_len++] = 2;
  adv_data_raw[adv_data_len++] = ESP_BLE_AD_TYPE_FLAG;
  adv_data_raw[adv_data_len++] = ESP_BLE_ADV_FLAG_BREDR_NOT_SPT | ESP_BLE_ADV_FLAG_GEN_DISC;

  // Manufacturer data
  const size_t len = std::min<size_t>(data.size(), sizeof(adv_data_raw) - 7);
  adv_data_raw[adv_data_len++] = len + 3;
  adv_data_raw[adv_data_len++] = ESP_BLE_AD_MANUFACTURER_SPECIFIC_TYPE;
  adv_data_raw[adv_data_len++] = MANUFACTURER_DATA_ID & 0xFF;
  adv_data_raw[adv_data_len++] = (MANUFACTURER_DATA_ID >> 8) & 0xFF;
  memcpy(&adv_data_raw[adv_data_len], data.data(), len);
  adv_data_len += len;

  esp_err_t err = esp_ble_gap_config_adv_data_raw(adv_data_raw, adv_data_len);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Error setting raw advertisement data: %s", esp_err_to_name(err));
    return false;
  }
  err = esp_ble_gap_start_advertising(&adv_params);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Error starting advertisement: %s", esp_err_to_name(err));
    return false;
  }
  return true;
}

void FastconController::loop() {
  const uint32_t now = millis();
  if (this->pairing_)
    this->pairing_loop_(now);
  {
    // Everything queued during one pass of the main loop (one write_state() call) is one
    // submission; packets queued after this point start a new one.
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (++tick_ == 0)
      tick_ = 1;
  }
  switch (adv_state_) {
    case AdvertiseState::IDLE: {
      std::vector<uint8_t> data;
      if (!next_packet_(data))
        return;
      if (!start_advertising_(data))
        return;
      sent_count_++;
      adv_state_ = AdvertiseState::ADVERTISING;
      state_start_time_ = now;
      break;
    }
    case AdvertiseState::ADVERTISING: {
      if (now - state_start_time_ >= adv_duration_) {
        esp_ble_gap_stop_advertising();
        adv_state_ = AdvertiseState::GAP;
        state_start_time_ = now;
      }
      break;
    }
    case AdvertiseState::GAP: {
      if (now - state_start_time_ >= adv_gap_) {
        adv_state_ = AdvertiseState::IDLE;
      }
      break;
    }
  }
}

std::vector<uint8_t> FastconController::get_light_data(light::LightState *state) {
  // Lamps with a color temperature range have cold/warm white LEDs.
  return fastcon_light_data(state->current_values, state->get_traits().get_min_mireds() > 0.0f);
}

std::vector<uint8_t> FastconController::get_white_light_data(light::LightState *state) {
  // WHITE mode (RGBW lamps): the app's whiteCommand, warm = cold = 127.
  return fastcon_light_data(state->current_values, false);
}

std::vector<uint8_t> FastconController::single_control(uint32_t light_id_, const std::vector<uint8_t> &light_data) {
  std::vector<uint8_t> result_data(12);
  result_data[0] = 2 | (((0x0FFFFFF & (light_data.size() + 1)) << 4));
  result_data[1] = light_id_;
  std::copy(light_data.begin(), light_data.end(), result_data.begin() + 2);

#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE
  const auto hex_vec = vector_to_hex_string(result_data);
  const std::string hex(hex_vec.begin(), hex_vec.end());
  ESP_LOGV(TAG, "Inner Payload v%s (%zu bytes): %s", FASTCON_VERSION, result_data.size(), hex.c_str());
#endif

  return this->generate_command(5, light_id_, result_data, true);
}

std::vector<uint8_t> FastconController::generate_command(uint8_t n, uint32_t light_id_, const std::vector<uint8_t> &data, bool forward) {
  return this->generate_command_with_key(n, light_id_, data, forward, this->mesh_key_, this->mesh_key_[3]);
}

std::vector<uint8_t> FastconController::generate_command_with_key(uint8_t n, uint32_t light_id, const std::vector<uint8_t> &data,
                                                                  bool forward, const std::array<uint8_t, 4> &key,
                                                                  uint8_t safe_key) {
  // Create command body with header
  std::vector<uint8_t> body(data.size() + 4);
  uint8_t i2 = (light_id / 256);

  // Header
  body[0] = (i2 & 0b1111) | ((n & 0b111) << 4) | (forward ? 0x80 : 0);
  body[1] = this->sequence_++;
  if (this->sequence_ >= 255) this->sequence_ = 1;
  body[2] = safe_key;

  // Copy data
  std::copy(data.begin(), data.end(), body.begin() + 4);

  // Checksum
  uint8_t checksum = 0;
  for (size_t i = 0; i < body.size(); i++) {
    if (i != 3) checksum = checksum + body[i];
  }
  body[3] = checksum;

  // Encrypt header and data
  for (size_t i = 0; i < 4; i++) {
    body[i] = DEFAULT_ENCRYPT_KEY[i & 3] ^ body[i];
  }
  for (size_t i = 0; i < data.size(); i++) {
    body[4 + i] = key[i & 3] ^ body[4 + i];
  }

  // RF protocol formatting
  std::vector<uint8_t> addr = {DEFAULT_BLE_FASTCON_ADDRESS.begin(), DEFAULT_BLE_FASTCON_ADDRESS.end()};
  return prepare_payload(addr, body);
}

} // namespace fastcon
} // namespace esphome
