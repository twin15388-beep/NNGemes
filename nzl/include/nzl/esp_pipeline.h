#pragma once
// NZL ESP pipeline: memory -> snapshot -> projection -> draw commands.
// No Windows/D3D here: draw commands are plain data the overlay renders.
#include "nzl/chain.h"
#include <cmath>
#include <string>
#include <vector>
namespace nzl {
struct CameraView {
  Vec3f pos{}, fwd{0,0,1}, right{1,0,0}, up{0,1,0};
  float fov_deg = 90.0f;
  float head_height_m = 1.80f;
  int width = 1920, height = 1080;
  // Projection terms taken from the game's own projection matrix (m00 and
  // m11). When both are set world_to_screen uses them instead of a guessed
  // FOV and a guessed aspect ratio, which is what put boxes off the player.
  float proj_x = 0.0f, proj_y = 0.0f;
};
enum class CameraBasisSource { Invalid, RawAxes, Quaternion };
struct CameraBasisSelection {
  Vec3f fwd{}, right{}, up{};
  CameraBasisSource source = CameraBasisSource::Invalid;
  float quaternion_axis_alignment = -1.0f; // mean dot product: 1 = identical bases
  bool axes_valid = false;
  bool quaternion_valid = false;
  bool disagreement = false;
};
// Cross-check the profile-verified Forward/Right/Up vectors against the
// lower-confidence LookAtOrientation quaternion. Prefer the quaternion only
// when requested and it agrees with a valid raw basis (mean dot >= 0.90).
CameraBasisSelection select_camera_basis(const float quaternion_xyzw[4],
                                         const Vec3f& axis_fwd,
                                         const Vec3f& axis_right,
                                         const Vec3f& axis_up,
                                         bool prefer_quaternion);
struct PlayerSnap {
  uint64_t addr = 0; int32_t id = 0; Vec3f pos{}; bool dead = false; float dist = 0;
  int32_t hp = -1;    // -1 = unknown (HP chain marked unverified until live check)
  int32_t maxhp = 0;
  bool armor = false; // HasArmor primitive (unverified layout, live check)
  int32_t role = -2;  // Settler0 Robber1 Cop2 Citizen3 Prisoner4 via description Index (unverified)
  // True when the character has an InVehicleModel child (BattleCharacterModel
  // +0x1C8 in the owner's 2026-11-28 dump). That is the game's own answer, so
  // the aim does not have to guess from car distances.
  bool in_vehicle = false;
};
struct DrawCmd {
  enum Kind { Line, Rect, Text } kind = Line;
  float x1 = 0, y1 = 0, x2 = 0, y2 = 0; // Line/Rect coords; Text at (x1,y1)
  std::string text;                      // Text only
  uint32_t color = 0xFFB388FF;           // NZL purple RGBA
};
// Enumerate _battleCharacters dict -> player snapshots (positions via Transform).
std::vector<PlayerSnap> snapshot_players(const IMemory& m, const ChainResult& chain,
                                         const Offsets& o, const Vec3f& local_pos,
                                         uint64_t expected_character_class = 0);
// Unity LH, Y-up, +Z forward, vertical FOV. 20% NDC margin like reference.
// BattleCameraModel keeps the vertical field of view as the projection term
// cot(vFov/2) - the same number Unity feeds into m11. Convert it to the degrees
// world_to_screen() wants. Values outside a plausible lens are rejected so a
// garbage read can never blank the ESP.
bool camera_fov_deg_from_cot(float cot_half, float& out_deg);

// Loot and vehicle models in this build publish their transform through a
// description sub-object whose field layout is still unknown, so the position is
// located by scanning a bounded blob for a triple of floats that is a real place
// in the live scene. Every hit is validated against the owner's own coordinates,
// which is what keeps a scan from inventing markers.
bool world_position_plausible(const Vec3f& v, const Vec3f& local);
bool scan_world_position(const uint8_t* bytes, size_t size, const Vec3f& local,
                         Vec3f& out);

bool world_to_screen(const CameraView& c, const Vec3f& w, float& sx, float& sy, float& depth);
// Same projection without the on-screen gate. A box is drawn from feet to head,
// and for somebody standing right in front of the owner one of those two points
// is often outside the frame - rejecting it deleted the whole box, which is the
// other half of "the box is not on the person".
// A lens is described by one angle plus the aspect ratio: the horizontal field
// is wider than the vertical one by exactly the aspect, i.e.
//   tan(hFov/2) = aspect * tan(vFov/2).
// The game stores one of the two at cam+0x58 and nothing in memory says which,
// so both directions live here and the caller decides (overlay setting
// fov_mode). Getting this pair backwards squeezes every point towards the
// crosshair by the aspect ratio squared - boxes stay correct dead ahead and
// drift off the further the target is from the centre of the screen.
inline float vertical_fov_from_horizontal(float hfov_deg, float aspect) {
  if (!(aspect > 0.01f)) return hfov_deg;
  const float half = hfov_deg * 0.5f * 0.0174532925199433f;
  return 2.0f * std::atan(std::tan(half) / aspect) / 0.0174532925199433f;
}
inline float horizontal_fov_from_vertical(float vfov_deg, float aspect) {
  const float half = vfov_deg * 0.5f * 0.0174532925199433f;
  return 2.0f * std::atan(std::tan(half) * aspect) / 0.0174532925199433f;
}
bool world_to_screen_loose(const CameraView& c, const Vec3f& w, float& sx,
                           float& sy, float& depth);
// Rebuild a camera basis around a forward axis that has been moved (lead,
// extrapolation, re-aim). The game is Unity-style with +Y up, so
// right = (fwd.z, 0, -fwd.x) and up = fwd x right. The multiplication order is
// not cosmetic: right x fwd points DOWN, and a basis built that way projects
// every head below its own feet - characters upside-down and an aim assist that
// walks away from the target instead of onto it.
bool basis_from_forward(const Vec3f& fwd, Vec3f& out_fwd, Vec3f& right, Vec3f& up);
// Box (feet->head 1.8m) + name/dist text commands for on-screen players.
std::vector<DrawCmd> build_draw_list(const CameraView& c, const std::vector<PlayerSnap>& players, float max_dist);
}
