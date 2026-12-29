#pragma once

#include <array>
#include <bitset>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <esp_gap_ble_api.h>
#include "esphome/core/component.h"
#include "esphome/components/esp32_ble/ble_scan_result.h"
#include "esphome/components/text_sensor/text_sensor.h"

namespace esphome
{
    namespace light
    {
        class LightState;
    }

    namespace fastcon
    {

        // Sends FastCon/brMesh packets as BLE advertisements.
        //
        // The brMesh app replaces whatever it is advertising as soon as a newer command is sent, so
        // lamps only ever see the latest state. This controller does the same per target (light ID,
        // group or broadcast): every write_state() call becomes one "submission", a newer submission
        // for the same target cancels the repeats of older ones, and targets are served round-robin
        // so one busy light cannot starve the others. Each submission is repeated `repeats` times to
        // make up for advertisements the lamps miss.
        class FastconController : public Component
        {
        public:
            FastconController() = default;

            void setup() override;
            void loop() override;
            void dump_config() override;
            float get_setup_priority() const override { return setup_priority::AFTER_BLUETOOTH; }

            std::vector<uint8_t> get_light_data(light::LightState *state);
            std::vector<uint8_t> get_white_light_data(light::LightState *state);
            std::vector<uint8_t> single_control(uint32_t addr, const std::vector<uint8_t> &light_data);

            // Scheduler keys for targets that are not a single light ID (1..255).
            static const uint32_t TARGET_BROADCAST = 0x100;
            // All group lights share one slot: the group selector is lamp-side state, so one group's
            // selector + command must never interleave with another group's.
            static const uint32_t TARGET_GROUPS = 0x101;
            // Groups made in the brMesh app: TARGET_APP_GROUP + group number, one slot per group.
            static const uint32_t TARGET_APP_GROUP = 0x10000;

            // Queue an already encoded packet for `target`. Packets queued for the same target before
            // the controller's next loop() belong to the same submission and are sent in order.
            // A newer submission from the same `owner` (default: the target) replaces older ones;
            // submissions from other owners sharing the target are kept and sent once, in order.
            // `required` marks packets that must reach the lamps even if a newer submission arrives
            // before they were sent once (power-on transitions, group selectors).
            void queueCommand(uint32_t target, const std::vector<uint8_t> &data, bool required = false,
                              uint32_t owner = 0);

            // --- groups of the brMesh app ---
            // Every lamp stores the number of the group the app put it in, and one packet reaches all lamps
            // with that number at the same moment. `light_ids` are its lamps, to
            // keep group and single light commands in order.
            void set_group_members(uint8_t group_id, const std::vector<uint8_t> &light_ids);
            void queue_group(uint8_t group_id, const std::vector<uint8_t> &light_data, bool required = false);

            // The single lights of this controller, so a group can show its state on its members.
            void register_light(uint8_t light_id, light::LightState *state) { lights_.emplace_back(light_id, state); }
            light::LightState *find_light(uint8_t light_id) const;
            // Counts the "off" commands to all lamps: groups must send a power-on after one.
            void note_all_off() { all_off_count_++; }
            uint32_t get_all_off_count() const { return all_off_count_; }
            // The same for groups: the "All Lights" light must send a power-on after one.
            void note_group_off() { group_off_count_++; }
            uint32_t get_group_off_count() const { return group_off_count_; }

            void clear_queue();
            bool is_queue_empty() const
            {
                std::lock_guard<std::mutex> lock(queue_mutex_);
                return slots_.empty();
            }
            size_t get_queue_size() const;
            void set_max_queue_size(size_t size) { max_queue_size_ = size; }

            void set_mesh_key(std::array<uint8_t, 4> key) { mesh_key_ = key; }
            const std::array<uint8_t, 4> &get_mesh_key() const { return mesh_key_; }
            void set_adv_interval_min(uint16_t val) { adv_interval_min_ = val; }
            void set_adv_interval_max(uint16_t val)
            {
                adv_interval_max_ = val;
                if (adv_interval_max_ < adv_interval_min_)
                {
                    adv_interval_max_ = adv_interval_min_;
                }
            }
            void set_adv_duration(uint16_t val) { adv_duration_ = val; }
            void set_adv_gap(uint16_t val) { adv_gap_ = val; }
            void set_repeats(uint8_t val) { repeats_ = val < 1 ? 1 : val; }

            // --- pairing (fastcon_pairing.cpp) ---
            // Pairs reset lamps the way the brMesh app does: broadcast a discovery request, answer each
            // lamp that replies with its new light ID and this controller's mesh key (encrypted with
            // the key the lamp sent), and wait for the lamp's heartbeat from that ID.
            // `light_ids` are the IDs the lamps may get, in order; the caller knows which are free.
            // `known_lamps` lists device IDs (12 hex digits, comma separated) of lamps the caller already
            // has: paired lamps answer the discovery request too, and these are ignored.
            void start_pairing(const std::vector<int32_t> &light_ids, int32_t seconds,
                               const std::string &known_lamps = "");
            void stop_pairing();
            // Stops pairing and forgets the lamps found, so the status sensor reads "off|".
            void clear_pairing();
            bool is_pairing() const { return pairing_; }
            void set_pairing_sensor(text_sensor::TextSensor *sensor) { pairing_sensor_ = sensor; }
            // Called by esp32_ble for every advertisement heard while scanning.
            void gap_scan_event_handler(const esp32_ble::BLEScanResult &scan_result);
            void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param);

            // Scheduler key of the pairing packets (discovery request and replies).
            static const uint32_t TARGET_PAIRING = 0x102;

        protected:
            struct Packet
            {
                std::vector<uint8_t> data;
                bool required{false};
                bool sent{false};
            };

            struct Submission
            {
                uint32_t owner{0};
                uint32_t order{0};  // rises with every submission
                std::vector<Packet> packets;
                size_t cursor{0};
                uint8_t rounds_left{1};
                bool first_pass_done{false};
            };

            struct Slot
            {
                uint32_t target{0};
                uint32_t tick{0};
                std::deque<Submission> submissions;
            };

            // Picks the next packet to advertise, or returns false if nothing is pending.
            bool next_packet_(std::vector<uint8_t> &out);
            bool start_advertising_(const std::vector<uint8_t> &data);
            // True if every lamp that `narrow` reaches is also reached by `wide` (a group or broadcast).
            bool target_covers_(uint32_t wide, uint32_t narrow) const;
            bool shares_lamps_(uint32_t a, uint32_t b) const;
            // True if a slot that shares lamps with `slot` holds an older command.
            bool must_wait_(const Slot &slot) const;
            // Cuts a submission that a newer command replaces down to what must still be sent.
            // Returns false if nothing is left of it.
            static bool keep_required_(Submission &sub);

            std::vector<std::pair<uint32_t, std::bitset<256>>> group_members_;
            std::vector<std::pair<uint8_t, light::LightState *>> lights_;
            uint32_t all_off_count_{0};
            uint32_t group_off_count_{0};

            std::vector<Slot> slots_;
            uint32_t next_order_{0};
            size_t next_slot_{0};
            uint32_t tick_{1};
            mutable std::mutex queue_mutex_;
            size_t max_queue_size_{100};

            enum class AdvertiseState
            {
                IDLE,
                ADVERTISING,
                GAP
            };

            AdvertiseState adv_state_{AdvertiseState::IDLE};
            uint32_t state_start_time_{0};
            uint32_t sent_count_{0};
            uint32_t dropped_count_{0};

            // Protocol implementation
            std::vector<uint8_t> generate_command(uint8_t n, uint32_t light_id_, const std::vector<uint8_t> &data, bool forward = true);
            // Same, with the body encrypted with `key` and `safe_key` in the header (pairing packets).
            std::vector<uint8_t> generate_command_with_key(uint8_t n, uint32_t light_id, const std::vector<uint8_t> &data,
                                                           bool forward, const std::array<uint8_t, 4> &key,
                                                           uint8_t safe_key);
            uint8_t sequence_{0};

            // --- pairing state ---
            struct PairingLamp
            {
                std::array<uint8_t, 6> did{};
                std::array<uint8_t, 4> key{};
                uint16_t type{0};
                uint16_t light_id{0};
                // offered: reply being sent; ok: heartbeat received; nofree: no light ID left;
                // unsupported: lamp needs the extended (new protocol) reply, not implemented.
                enum class State : uint8_t { OFFERED, OK, NO_FREE_ID, UNSUPPORTED } state{State::OFFERED};
                uint32_t last_change{0};
            };
            void pairing_loop_(uint32_t now);
            void pairing_handle_frame_(const uint8_t *frame, size_t len, bool new_protocol);
            void pairing_set_scanning_(bool on);
            // Removes the pairing packets (targets TARGET_PAIRING and up) from the scheduler.
            void pairing_drop_packets_();
            void pairing_publish_();
            std::vector<PairingLamp> pairing_lamps_;
            std::deque<uint16_t> pairing_free_ids_;
            std::vector<std::array<uint8_t, 6>> pairing_known_;
            // What the scan picked up in this session, for the status sensor: without it nobody can tell
            // "the lamps do not answer" from "the ESP32 does not hear them".
            struct PairingHeard
            {
                uint32_t adverts{0};     // every advertisement
                uint32_t fastcon{0};     // manufacturer data of company 0xfff0
                uint32_t answers{0};     // discovery answers, known lamps included
                uint32_t heartbeats{0};  // heartbeats of this mesh key
                uint32_t other_mesh{0};  // heartbeats that do not decrypt with this mesh key
                uint32_t scan_restarts{0};
            } pairing_heard_;
            uint32_t pairing_stats_time_{0};
            uint32_t pairing_scan_check_time_{0};
            uint32_t pairing_scan_check_count_{0};
            text_sensor::TextSensor *pairing_sensor_{nullptr};
            bool pairing_{false};
            bool scanning_{false};
            bool pairing_dirty_{false};
            uint32_t pairing_until_{0};
            uint32_t pairing_last_send_{0};

            std::array<uint8_t, 4> mesh_key_{};

            uint16_t adv_interval_min_{0x20};
            uint16_t adv_interval_max_{0x28};
            uint16_t adv_duration_{40};
            uint16_t adv_gap_{5};
            uint8_t repeats_{3};

            static const uint16_t MANUFACTURER_DATA_ID = 0xfff0;
        };

    } // namespace fastcon
} // namespace esphome
