#include "nzl/esp_pipeline.h"
#include <algorithm>
#include <cmath>
#include <cstring>
namespace nzl {
static float dot(Vec3f a, Vec3f b){ return a.x*b.x+a.y*b.y+a.z*b.z; }
static Vec3f sub(Vec3f a, Vec3f b){ return {a.x-b.x,a.y-b.y,a.z-b.z}; }
static Vec3f cross(Vec3f a, Vec3f b){ return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x}; }
static float len(Vec3f a){ return std::sqrt(dot(a,a)); }
static bool normalized_axis(Vec3f in, Vec3f& out) {
  if (!std::isfinite(in.x) || !std::isfinite(in.y) || !std::isfinite(in.z)) return false;
  const float magnitude = len(in);
  if (!std::isfinite(magnitude) || magnitude < 0.5f || magnitude > 1.5f) return false;
  out = {in.x / magnitude, in.y / magnitude, in.z / magnitude};
  return true;
}
static bool orthonormal_basis(Vec3f fwd, Vec3f right, Vec3f up) {
  const float orthogonal_limit = 0.20f;
  return std::fabs(dot(fwd, right)) < orthogonal_limit &&
         std::fabs(dot(fwd, up)) < orthogonal_limit &&
         std::fabs(dot(right, up)) < orthogonal_limit &&
         dot(cross(fwd, right), up) > 0.5f;
}
static bool basis_from_axes(Vec3f fwd, Vec3f right, Vec3f up,
                            Vec3f& out_fwd, Vec3f& out_right, Vec3f& out_up) {
  if (!normalized_axis(fwd, out_fwd) || !normalized_axis(right, out_right) ||
      !normalized_axis(up, out_up)) return false;
  return orthonormal_basis(out_fwd, out_right, out_up);
}
static bool basis_from_quaternion(const float q[4], Vec3f& fwd,
                                  Vec3f& right, Vec3f& up) {
  if (!q) return false;
  for (int i = 0; i < 4; ++i) if (!std::isfinite(q[i])) return false;
  const float magnitude = std::sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
  if (!std::isfinite(magnitude) || magnitude < 0.5f || magnitude > 1.5f) return false;
  const float x = q[0] / magnitude, y = q[1] / magnitude;
  const float z = q[2] / magnitude, w = q[3] / magnitude;
  fwd = {2.0f * (x*z + w*y), 2.0f * (y*z - w*x), 1.0f - 2.0f * (x*x + y*y)};
  right = {1.0f - 2.0f * (y*y + z*z), 2.0f * (x*y + w*z), 2.0f * (x*z - w*y)};
  up = {2.0f * (x*y - w*z), 1.0f - 2.0f * (x*x + z*z), 2.0f * (y*z + w*x)};
  Vec3f normalized_fwd{}, normalized_right{}, normalized_up{};
  if (!normalized_axis(fwd, normalized_fwd) || !normalized_axis(right, normalized_right) ||
      !normalized_axis(up, normalized_up) ||
      !orthonormal_basis(normalized_fwd, normalized_right, normalized_up)) return false;
  fwd = normalized_fwd; right = normalized_right; up = normalized_up;
  return true;
}
CameraBasisSelection select_camera_basis(const float quaternion_xyzw[4],
                                         const Vec3f& axis_fwd,
                                         const Vec3f& axis_right,
                                         const Vec3f& axis_up,
                                         bool prefer_quaternion) {
  CameraBasisSelection result;
  Vec3f axes_fwd{}, axes_right{}, axes_up{};
  Vec3f quat_fwd{}, quat_right{}, quat_up{};
  result.axes_valid = basis_from_axes(axis_fwd, axis_right, axis_up,
                                      axes_fwd, axes_right, axes_up);
  result.quaternion_valid = basis_from_quaternion(quaternion_xyzw,
                                                  quat_fwd, quat_right, quat_up);
  if (result.axes_valid && result.quaternion_valid) {
    result.quaternion_axis_alignment =
        (dot(quat_fwd, axes_fwd) + dot(quat_right, axes_right) + dot(quat_up, axes_up)) / 3.0f;
    result.disagreement = result.quaternion_axis_alignment < 0.90f;
  }
  if (result.quaternion_valid && prefer_quaternion &&
      (!result.axes_valid || !result.disagreement)) {
    result.fwd = quat_fwd; result.right = quat_right; result.up = quat_up;
    result.source = CameraBasisSource::Quaternion;
  } else if (result.axes_valid) {
    result.fwd = axes_fwd; result.right = axes_right; result.up = axes_up;
    result.source = CameraBasisSource::RawAxes;
  } else if (result.quaternion_valid) {
    // A valid quaternion is still safer than rendering with an invalid basis.
    result.fwd = quat_fwd; result.right = quat_right; result.up = quat_up;
    result.source = CameraBasisSource::Quaternion;
  }
  return result;
}
std::vector<PlayerSnap> snapshot_players(const IMemory& memory,
                                         const ChainResult& chain,
                                         const Offsets& offsets,
                                         const Vec3f& local_pos,
                                         uint64_t expected_character_class) {
  std::vector<PlayerSnap> players;
  if (!chain.ok || !offsets.profile_configured) return players;

  std::vector<uint64_t> seen;
  auto already_seen = [&seen](uint64_t address) {
    for (uint64_t existing : seen)
      if (existing == address) return true;
    return false;
  };
  auto collect = [&](uint64_t dictionary) {
    const auto header = read_dict(memory, dictionary, offsets);
    if (!header) return;
    // Span the entries array, not the live count: holes are skipped by
    // dict_value_at, and an entry that moved past Count still gets drawn.
    for (int index = 0; static_cast<uint32_t>(index) < header->array_length;
         ++index) {
      const auto character = dict_value_at(memory, *header, index, offsets);
      if (!character) continue;
      if (expected_character_class) {
        const auto klass = memory.ptr(*character);
        if (!klass || *klass != expected_character_class) continue;
      }
      if (already_seen(*character)) continue;

      const auto position = read_char_pos(memory, *character, offsets);
      if (!position) continue;
      PlayerSnap player;
      player.addr = *character;

      if (*character <= UINT64_MAX - offsets.char_id) {
        const auto id = memory.i32(*character + offsets.char_id);
        if (id) player.id = *id;
      }
      // The byte at char_is_dead is NOT a boolean: live values are 0x20, 0x40,
      // 0x80, 0xA0, 0xC0, 0xE0 - a flags field. Treating "non-zero" as dead
      // marked almost every living player dead, and the "hide dead" filter then
      // removed exactly the people the ESP is for. Until a real death signal
      // (health, or a confirmed bit) is validated, nothing is marked dead.
      (void)offsets.char_is_dead;

      player.pos = *position;
      player.dist = len(sub(*position, local_pos));
      if (!std::isfinite(player.dist)) continue;
      seen.push_back(*character);
      players.push_back(player);
    }
  };

  collect(chain.dict);
  // The world-entities character dictionary can be a small replication set:
  // the owner's live match had 3 entries while corpses and living players were
  // visible. BattleEntitiesModel._models is the battle's full entity list, so
  // characters are collected from it as well and deduplicated by address.
  if (offsets.battle_entities_models && plausible_ptr(chain.battle_entities) &&
      chain.battle_entities <= UINT64_MAX - offsets.battle_entities_models) {
    const auto full_list = memory.ptr(chain.battle_entities +
                                      offsets.battle_entities_models);
    if (full_list && plausible_ptr(*full_list)) collect(*full_list);
  }
  std::sort(players.begin(), players.end(),
            [](const PlayerSnap& left, const PlayerSnap& right) {
              return left.dist < right.dist;
            });
  // The same character is republished under a second entity id often enough to
  // cover the screen in doubled boxes (#112441 and #112302 stood on the exact
  // same spot in the owner's run, and five more pairs sat within 12 cm). Two
  // characters cannot occupy one point, so the closer entry wins and its twin
  // is dropped.
  constexpr float kSameSpotMetres = 0.15f;
  std::vector<PlayerSnap> unique;
  unique.reserve(players.size());
  for (auto& player : players) {
    bool duplicate = false;
    for (const auto& kept : unique) {
      const float dx = kept.pos.x - player.pos.x;
      const float dy = kept.pos.y - player.pos.y;
      const float dz = kept.pos.z - player.pos.z;
      if (dx * dx + dy * dy + dz * dz <= kSameSpotMetres * kSameSpotMetres) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) unique.push_back(player);
  }
  return unique;
}
bool camera_fov_deg_from_cot(float cot_half, float& out_deg){
  if(!std::isfinite(cot_half) || cot_half < 0.3f || cot_half > 10.0f) return false;
  const float deg = 2.0f * std::atan(1.0f / cot_half) * 57.2957795131f;
  if(!(deg > 20.0f && deg < 150.0f)) return false;
  out_deg = deg;
  return true;
}
bool world_position_plausible(const Vec3f& v, const Vec3f& local){
  if(!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
  if(std::fabs(v.x) > 20000.0f || std::fabs(v.z) > 20000.0f) return false;
  if(v.y < -100.0f || v.y > 800.0f) return false;
  const float dx = v.x - local.x, dy = v.y - local.y, dz = v.z - local.z;
  // Loot lies on the ground the owner is standing on, so the height band is
  // tight. It is also what stops a scan from matching a window that starts one
  // float into a vector: the shifted triple puts a building height into Y.
  if(std::fabs(dx) > 2000.0f || std::fabs(dz) > 2000.0f || std::fabs(dy) > 40.0f)
    return false;
  // Scene coordinates are tens of metres. A triple of 0/1/-1 values is a scale,
  // a unit vector or a rotation row, never a place on the map.
  int far_components = 0;
  for(const float value : {v.x, v.y, v.z})
    if(std::fabs(value) > 2.0f) ++far_components;
  return far_components >= 2;
}
bool scan_world_position(const uint8_t* bytes, size_t size, const Vec3f& local,
                         Vec3f& out){
  if(!bytes || size < 12) return false;
  auto plausible_at = [&](size_t offset, Vec3f& hit) {
    if(offset + 12 > size) return false;
    std::memcpy(&hit, bytes + offset, 12);
    return world_position_plausible(hit, local);
  };
  for(size_t offset = 0; offset + 12 <= size; offset += 4){
    Vec3f candidate{};
    if(!plausible_at(offset, candidate)) continue;
    // A window that starts one float into a vector still looks like a position
    // (the last float of one vector plus the first two of the next). Only accept
    // the window that has no plausible predecessor, i.e. the real vector start.
    Vec3f previous{};
    if(offset >= 4 && plausible_at(offset - 4, previous)) continue;
    out = candidate;
    return true;
  }
  return false;
}
static bool project_point(const CameraView& c, const Vec3f& w, float& sx,
                          float& sy, float& depth, bool on_screen_only){
  const bool exact = c.proj_x > 0.01f && c.proj_y > 0.01f &&
                     std::isfinite(c.proj_x) && std::isfinite(c.proj_y);
  if(c.width<=0||c.height<=0) return false;
  if(!exact && (c.fov_deg<=1||c.fov_deg>=179)) return false;
  Vec3f d = sub(w, c.pos);
  float cz = dot(d, c.fwd); depth = cz;
  if(!(cz>0.05f) || !std::isfinite(cz)) return false;
  float cx = dot(d, c.right), cy = dot(d, c.up);
  float nx, ny;
  if(exact){
    nx = (cx/cz)/c.proj_x; ny = (cy/cz)/c.proj_y;
  } else {
    float tan_half = std::tan(c.fov_deg*0.01745329252f*0.5f);
    float aspect = (float)c.width/(float)c.height;
    nx = (cx/cz)/(tan_half*aspect); ny = (cy/cz)/tan_half;
  }
  if(!std::isfinite(nx)||!std::isfinite(ny)) return false;
  sx = (nx*0.5f+0.5f)*(float)c.width; sy = (1.0f-(ny*0.5f+0.5f))*(float)c.height;
  if(!on_screen_only) return true;
  return nx>-1.2f && nx<1.2f && ny>-1.2f && ny<1.2f;
}
bool world_to_screen_loose(const CameraView& c, const Vec3f& w, float& sx,
                           float& sy, float& depth){
  return project_point(c, w, sx, sy, depth, false);
}
bool basis_from_forward(const Vec3f& fwd, Vec3f& out_fwd, Vec3f& right, Vec3f& up){
  Vec3f forward{};
  if(!normalized_axis(fwd, forward)) return false;
  const Vec3f flat{forward.z, 0.0f, -forward.x};
  const float flat_len = len(flat);
  if(!std::isfinite(flat_len) || flat_len < 0.2f) return false;
  right = {flat.x / flat_len, 0.0f, flat.z / flat_len};
  up = cross(forward, right);
  const float up_len = len(up);
  if(!std::isfinite(up_len) || up_len < 0.9f) return false;
  up = {up.x / up_len, up.y / up_len, up.z / up_len};
  // The projection only needs an orthonormal triad with dot(fwd,right) = 0 and
  // up pointing at the sky; anything else is a caller bug and is refused here
  // rather than drawn as a flipped world.
  if(!orthonormal_basis(forward, right, up) || up.y <= 0.0f) return false;
  out_fwd = forward;
  return true;
}
bool world_to_screen(const CameraView& c, const Vec3f& w, float& sx, float& sy, float& depth){
  return project_point(c, w, sx, sy, depth, true);
}
std::vector<DrawCmd> build_draw_list(const CameraView& c, const std::vector<PlayerSnap>& players, float max_dist){
  std::vector<DrawCmd> out;
  for(auto& p: players){
    if(p.dead || p.dist>max_dist) continue;
    float fx,fy,fd,hx,hy,hd;
    if(!world_to_screen(c,p.pos,fx,fy,fd)) continue;
    Vec3f head{p.pos.x, p.pos.y + c.head_height_m, p.pos.z};
    if(!world_to_screen(c,head,hx,hy,hd)) continue;
    float hgt = std::fabs(fy-hy); if(hgt<2) continue;
    float wid = hgt*0.45f;
    DrawCmd r; r.kind=DrawCmd::Rect; r.x1=hx-wid*0.5f; r.y1=hy; r.x2=hx+wid*0.5f; r.y2=fy; out.push_back(r);
    DrawCmd t; t.kind=DrawCmd::Text; t.x1=r.x1; t.y1=hy-14;
    t.text = "#" + std::to_string(p.id) + " " + std::to_string((int)p.dist) + "m";
    out.push_back(t);
  }
  return out;
}
}
