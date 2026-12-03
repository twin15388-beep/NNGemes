#pragma once
#include <cstdint>
namespace nzl_internal {
// Menu/config for internal DLL. Build-dependent offsets live in
// nzl/include/nzl/game_profile.h (single source). This struct holds only
// user toggles; features gated by unverified offsets stay off by default.
struct Config {
  bool esp_boxes = true;
  bool esp_skeleton = true;
  bool esp_hp = false;      // HP chain unverified until live check
  bool esp_armor = false;   // armor layout unverified
  bool esp_loot = false;    // loot XYZ unknown
  bool esp_radar = true;
  bool aim_enabled = false;
  float aim_fov_px = 120.0f;
  float aim_smooth = 2.0f;
  int aim_bone = 0;         // 0 head, 1 chest, 2 pelvis (heights approx, uncalibrated)
  float max_dist = 400.0f;
  bool show_dead = false;
  bool menu_open = false;   // INSERT toggles
};
} // namespace nzl_internal
