// Groups of the brMesh app: packet layout, order against single light and broadcast commands, and the
// state shown on the members.
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>
#include "esphome/components/light/light_state.h"
#include "fastcon_controller.h"
#include "fastcon_light.h"
#include "protocol.h"
namespace esphome { uint32_t g_now = 0; }
using namespace esphome;
using fastcon::FastconController;
using Bytes = std::vector<uint8_t>;
static std::vector<Bytes> sent;
static Bytes cur;
esp_err_t esp_ble_gap_config_adv_data_raw(uint8_t *d, uint32_t n) { cur.assign(d + 7, d + n); return 0; }
esp_err_t esp_ble_gap_start_advertising(esp_ble_adv_params_t *) { sent.push_back(cur); return 0; }
esp_err_t esp_ble_gap_stop_advertising() { return 0; }
esp_err_t esp_ble_gap_set_scan_params(esp_ble_scan_params_t *) { return 0; }
esp_err_t esp_ble_gap_start_scanning(uint32_t) { return 0; }
esp_err_t esp_ble_gap_stop_scanning() { return 0; }

static const std::array<uint8_t, 4> KEY = {0x11, 0x22, 0x33, 0x44};

// The 12 byte command inside an advertised packet, as hex (undoes whitening and encryption).
static std::string inner(const Bytes &packet) {
  Bytes buf(15, 0);
  buf.insert(buf.end(), packet.begin(), packet.end());
  fastcon::WhiteningContext ctx;
  fastcon::whitening_init(0x25, ctx);
  fastcon::whitening_encode(buf, ctx);
  std::string out;
  char hex[3];
  for (size_t i = 0; i < 12; i++) {
    snprintf(hex, sizeof(hex), "%02x", buf[15 + 6 + 4 + i] ^ KEY[i & 3]);
    out += hex;
  }
  while (out.size() > 2 && out.compare(out.size() - 2, 2, "00") == 0)
    out.resize(out.size() - 2);
  return out;
}

struct Lamp {
  fastcon::FastconLight out;
  light::LightState state{&out};
  Lamp(FastconController &c, int id, uint8_t group = 0, Bytes members = {}, uint8_t kind = 0) : out(id) {
    out.set_controller(&c);
    out.set_color_interlock(true);
    out.set_kind(kind);
    if (group != 0)
      out.set_group(group, members);
    out.setup_state(&state);
    state.current_values.on = state.remote_values.on = false;
    out.write_state(&state);  // restored state at boot: not sent
  }
  void set(bool on, float r = 1, float g = 0, float b = 0) {
    auto &v = state.remote_values;
    v.on = on; v.red = r; v.green = g; v.blue = b;
    state.current_values = v;
    out.write_state(&state);
  }
};

static void run(FastconController &c, int ms) { for (int i = 0; i < ms; i++) { g_now++; c.loop(); } }
static std::string take(FastconController &c) {
  run(c, 3000);
  std::string out;
  for (auto &p : sent) out += inner(p) + " ";
  sent.clear();
  return out;
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  FastconController c;
  c.set_mesh_key(KEY);
  c.set_repeats(1);
  Lamp a(c, 1), b(c, 2), other(c, 3), group(c, 0, 2, {1, 2});
  assert(take(c).empty());

  // On: power, then red at full brightness [blue red green warm cold], one packet each for all lamps.
  group.set(true);
  std::string got = take(c);
  printf("on:      %s\n", got.c_str());
  assert(got == "432aa80280 932aa802ff00ff ");
  // The members show it, without packets of their own; lamps outside the group do not.
  assert(a.state.remote_values.on && b.state.current_values.on && a.state.published == 1);
  assert(!other.state.remote_values.on && other.state.published == 0);

  // A color change while on needs no power command.
  group.set(true, 0, 1, 0);
  got = take(c);
  printf("color:   %s\n", got.c_str());
  assert(got == "932aa802ff0000ff ");

  // One member switched off on its own: the group must power it on again.
  a.set(false);
  take(c);
  group.set(true, 0, 1, 0);
  assert(take(c) == "432aa80280 932aa802ff0000ff ");

  // The same after "All Lights" off.
  c.note_all_off();
  group.set(true, 0, 1, 0);
  assert(take(c) == "432aa80280 932aa802ff0000ff ");

  // Off.
  group.set(false);
  got = take(c);
  printf("off:     %s\n", got.c_str());
  // the off byte is 00, so the trimmed command ends at the group number
  assert(got == "432aa802 " && !a.state.remote_values.on && c.get_group_off_count() == 1);

  // Group command after a single light command: the light's pending repeats must not undo it.
  c.set_repeats(3);
  a.set(true);
  run(c, 1);
  group.set(false);
  got = take(c);
  printf("single, group: %s\n", got.c_str());
  assert(got == "7201ff00ff 432aa802 432aa802 432aa802 ");

  // Single light after its group: the light goes last. Lamps outside the group do not wait.
  group.set(false);
  run(c, 1);
  a.set(true);
  other.set(true);
  got = take(c);
  printf("group, single: %s\n", got.c_str());
  assert(got.find("7201ff00ff") > got.rfind("432aa802"));
  assert(got.find("7203ff00ff") < got.rfind("432aa802"));

  // Broadcast replaces groups and lights; a group command after it waits.
  a.set(true);
  group.set(false);
  c.queueCommand(FastconController::TARGET_BROADCAST, Bytes(24, 0xEE));
  run(c, 1);
  assert(sent.size() == 1 && sent[0] == Bytes(24, 0xEE));
  group.set(false);
  run(c, 3000);
  assert(sent.size() == 6 && sent[2] == Bytes(24, 0xEE) && sent[3] != Bytes(24, 0xEE));
  sent.clear();

  // Temporary groups: replaced by a broadcast, and an app group command waits for an older one.
  c.queueCommand(FastconController::TARGET_GROUPS, Bytes(24, 0xAA));
  run(c, 1);
  group.set(false);
  run(c, 3000);
  assert(sent.size() == 6 && sent[2] == Bytes(24, 0xAA) && sent[3] != Bytes(24, 0xAA));
  sent.clear();
  c.queueCommand(FastconController::TARGET_GROUPS, Bytes(24, 0xAA));
  c.queueCommand(FastconController::TARGET_BROADCAST, Bytes(24, 0xEE));
  run(c, 3000);
  assert(sent.size() == 3 && sent[0] == Bytes(24, 0xEE));
  sent.clear();

  // A lamp on another controller may be off, so the power command always goes along.
  c.set_repeats(1);
  Lamp split(c, 0, 4, {1, 50});
  split.set(true);
  take(c);
  split.set(true, 0, 1, 0);
  assert(take(c) == "432aa80480 932aa804ff0000ff ");

  // Dimmable lamps: one brightness byte. Clearing the pairing packets keeps group commands.
  Lamp dim(c, 0, 3, {9}, 2);
  c.set_repeats(1);
  dim.set(true);
  c.clear_pairing();
  got = take(c);
  printf("dimmable: %s\n", got.c_str());
  assert(got == "432aa803ff ");
  printf("ALL OK\n");
}
