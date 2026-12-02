#include "nzl/esp_pipeline.h"
#include <cmath>
#include <cstring>
#include <cstdio>
static int fails=0;
#define C(x) do{ if(!(x)){ std::printf("FAIL %s\n",#x); fails++; } else std::printf("ok: %s\n",#x); }while(0)
int main(){
  const nzl::Vec3f fwd{0,0,1}, right{1,0,0}, up{0,1,0};
  const float identity_q[4] = {0,0,0,1};
  const auto aligned_basis = nzl::select_camera_basis(identity_q, fwd, right, up, true);
  C(aligned_basis.source==nzl::CameraBasisSource::Quaternion);
  C(aligned_basis.axes_valid && aligned_basis.quaternion_valid);
  C(aligned_basis.quaternion_axis_alignment>0.99f && !aligned_basis.disagreement);
  const float yaw90_q[4] = {0,0.70710678f,0,0.70710678f};
  const auto mismatched_basis = nzl::select_camera_basis(yaw90_q, fwd, right, up, true);
  C(mismatched_basis.source==nzl::CameraBasisSource::RawAxes);
  C(mismatched_basis.disagreement && mismatched_basis.quaternion_axis_alignment<0.90f);
  C(mismatched_basis.fwd.z>0.99f);
  const auto axis_preference = nzl::select_camera_basis(identity_q, fwd, right, up, false);
  C(axis_preference.source==nzl::CameraBasisSource::RawAxes);
  const float invalid_q[4] = {0,0,0,0};
  const auto axes_fallback = nzl::select_camera_basis(invalid_q, fwd, right, up, true);
  C(axes_fallback.source==nzl::CameraBasisSource::RawAxes && !axes_fallback.quaternion_valid);
  const auto quat_fallback = nzl::select_camera_basis(identity_q, {}, {}, {}, true);
  C(quat_fallback.source==nzl::CameraBasisSource::Quaternion && !quat_fallback.axes_valid);
  const auto invalid_basis = nzl::select_camera_basis(invalid_q, {}, {}, {}, true);
  C(invalid_basis.source==nzl::CameraBasisSource::Invalid);

  nzl::FakeMemory m; nzl::Offsets o;
  auto blob=[&](uint64_t a){ m.bytes[a]=std::vector<uint8_t>(0x400,0); };
  uint64_t ue=0x100000, game=0x200000, gm=0x300000, bm=0x400000, be=0x500000, we=0x600000, dict=0x700000, entries=0x800000, cam=0x900000, ch=0xA00000, tr=0xB00000;
  for(auto a:{ue,game,gm,bm,be,we,dict,entries,cam,ch,tr}) blob(a);
  m.put<uint64_t>(ue+o.unity_entry_game,game); m.put<uint64_t>(game+o.game_model,gm); m.put<uint64_t>(gm+o.game_battle,bm);
  m.put<uint64_t>(bm+0x90,be); m.put<uint64_t>(be+0x60,we); m.put<uint64_t>(we+0x18,dict); m.put<uint64_t>(bm+0x358,cam);
  m.put<uint64_t>(dict+0x18,entries); m.put<int32_t>(dict+0x20,1);
  m.put<uint64_t>(entries+0x18,1); // x64 IL2CPP array max_length
  uint64_t e0=entries+0x20; m.put<int32_t>(e0,1); m.put<int32_t>(e0+8,42); m.put<uint64_t>(e0+0x10,ch);
  m.put<uint64_t>(ch+0x58,tr); m.put<float>(tr+0x10,0.f); m.put<float>(tr+0x14,0.f); m.put<float>(tr+0x18,10.f);
  m.put<int32_t>(ch+0x38,7); m.put<uint8_t>(ch+0xF0,0);
  auto chain=nzl::resolve_chain(m,ue,o); C(chain.ok);
  auto snaps=nzl::snapshot_players(m,chain,o,{0,0,0}); C(snaps.size()==1); C(snaps[0].id==7); C(snaps[0].dist>9.9f&&snaps[0].dist<10.1f);
  // Second character source: BattleEntitiesModel._models is merged in and
  // deduplicated, so a character that only lives there is not lost.
  {
    uint64_t full=0xC00000, fullEntries=0xD00000, ch2=0xE00000, tr2=0xF00000;
    for(auto a:{full,fullEntries,ch2,tr2}) blob(a);
    m.put<uint64_t>(be+o.battle_entities_models,full);
    m.put<uint64_t>(full+0x18,fullEntries); m.put<int32_t>(full+0x20,2);
    m.put<uint64_t>(fullEntries+0x18,4);
    // slot 0 repeats the character from the first dictionary, slot 3 is new
    uint64_t f0=fullEntries+0x20;
    m.put<int32_t>(f0,1); m.put<uint64_t>(f0+0x10,ch);
    uint64_t f3=fullEntries+0x20+3*o.dict_stride;
    m.put<int32_t>(f3,1); m.put<uint64_t>(f3+0x10,ch2);
    m.put<uint64_t>(ch2+0x58,tr2);
    m.put<float>(tr2+0x10,0.f); m.put<float>(tr2+0x14,0.f); m.put<float>(tr2+0x18,40.f);
    m.put<int32_t>(ch2+0x38,8); m.put<uint8_t>(ch2+0xF0,0);
    const auto merged=nzl::snapshot_players(m,chain,o,{0,0,0});
    C(merged.size()==2);
    C(merged[0].id==7 || merged[0].id==8);
    C(merged[1].id==7 || merged[1].id==8);
    C(merged[0].addr!=merged[1].addr);
  }

  // The roster republishes one character under a second entity id: #112441 and
  // #112302 stood on the exact same point in the owner's run. A twin within
  // 15 cm must not produce a second box.
  {
    uint64_t full=0x1100000, fullEntries=0x1200000;
    uint64_t real=0x1300000, realTr=0x1400000, twin=0x1500000, twinTr=0x1600000;
    for(auto a:{full,fullEntries,real,realTr,twin,twinTr}) blob(a);
    m.put<uint64_t>(be+o.battle_entities_models,full);
    m.put<uint64_t>(full+0x18,fullEntries); m.put<int32_t>(full+0x20,2);
    m.put<uint64_t>(fullEntries+0x18,4);
    uint64_t f0=fullEntries+0x20, f3=fullEntries+0x20+3*o.dict_stride;
    m.put<int32_t>(f0,1); m.put<uint64_t>(f0+0x10,real);
    m.put<uint64_t>(real+0x58,realTr);
    m.put<float>(realTr+0x10,0.f); m.put<float>(realTr+0x14,0.f); m.put<float>(realTr+0x18,40.f);
    m.put<int32_t>(real+0x38,8); m.put<uint8_t>(real+0xF0,0);
    m.put<int32_t>(f3,1); m.put<uint64_t>(f3+0x10,twin);
    m.put<uint64_t>(twin+0x58,twinTr);
    m.put<float>(twinTr+0x10,0.05f); m.put<float>(twinTr+0x14,0.f); m.put<float>(twinTr+0x18,40.f);
    m.put<int32_t>(twin+0x38,99); m.put<uint8_t>(twin+0xF0,0);
    const auto deduped=nzl::snapshot_players(m,chain,o,{0,0,0});
    C(deduped.size()==2);
    bool saw99=false; for(const auto& p:deduped) saw99 = saw99 || p.id==99;
    C(!saw99);
  }
  // The lens: BattleCameraModel stores cot(vFov/2). 1.956 was the live value in
  // two separate matches, i.e. ~54 degrees vertical, not the 90 we assumed.
  {
    float deg=0; C(nzl::camera_fov_deg_from_cot(1.9558f,deg)); C(deg>53.5f&&deg<55.0f);
    C(!nzl::camera_fov_deg_from_cot(0.0f,deg));
    C(!nzl::camera_fov_deg_from_cot(-3.0f,deg));
    C(!nzl::camera_fov_deg_from_cot(1e9f,deg));
    C(!nzl::camera_fov_deg_from_cot(std::nanf(""),deg));
  }

  // Loot/vehicle positions come out of a blob scan that must never invent a
  // marker: only a triple of floats that is a real place near the owner passes.
  {
    const nzl::Vec3f local{-24.98f, 31.30f, 15.04f};
    C(nzl::world_position_plausible({-30.0f, 31.4f, 18.0f}, local));
    C(!nzl::world_position_plausible({0.0f, 0.0f, 0.0f}, local));
    C(!nzl::world_position_plausible({1.0f, 1.0f, 1.0f}, local));
    C(!nzl::world_position_plausible({0.0f, 1.0f, 0.0f}, local));
    C(!nzl::world_position_plausible({5000.0f, 31.0f, 15.0f}, local));
    C(!nzl::world_position_plausible({-24.0f, 900.0f, 15.0f}, local));
    C(!nzl::world_position_plausible({std::nanf(""), 31.0f, 15.0f}, local));
    // Not `blob`: that name is already a lambda at the top of this function and
    // MSVC says so (C4456, "declaration hides previous local declaration"). It is
    // a warning for now, but with /W4 + warnings-as-errors it is a build stop, so
    // the shadowing goes away while it is still cheap.
    std::vector<uint8_t> probe_block(0x60, 0);
    const float row[3] = {-31.5f, 31.42f, 17.25f};
    std::memcpy(probe_block.data() + 0x28, row, sizeof(row));
    nzl::Vec3f hit{};
    C(nzl::scan_world_position(probe_block.data(), probe_block.size(), local, hit));
    C(std::fabs(hit.x + 31.5f) < 0.001f && std::fabs(hit.z - 17.25f) < 0.001f);
    std::vector<uint8_t> empty(0x60, 0);
    C(!nzl::scan_world_position(empty.data(), empty.size(), local, hit));
  }

  // Rebuilding the basis around a moved forward axis must keep the world the
  // right way up. The first version used right x fwd, which is DOWN: every box
  // came out head-under-feet while the camera turned, and the aim walked away
  // from the target instead of onto it.
  {
    const nzl::Vec3f forwards[5] = {{0, 0, 1}, {1, 0, 0}, {-0.7f, -0.04f, 0.72f},
                                    {0, 0.4f, 0.9f}, {0.3f, -0.9f, 0.2f}};
    for (const auto& f : forwards) {
      nzl::Vec3f unit{}, r{}, u{};
      C(nzl::basis_from_forward(f, unit, r, u));
      C(u.y > 0.0f);
      C(std::fabs(unit.x * r.x + unit.y * r.y + unit.z * r.z) < 0.02f);
      C(std::fabs(std::sqrt(unit.x * unit.x + unit.y * unit.y + unit.z * unit.z) -
                  1.0f) < 0.02f);
      // A body 8 m away along the view axis still has its head above its feet.
      nzl::CameraView v; v.width = 1920; v.height = 1080; v.pos = {0, 0, 0};
      v.fwd = unit; v.right = r; v.up = u; v.proj_x = 1.0f; v.proj_y = 0.6f;
      const nzl::Vec3f feet{unit.x * 8.0f, unit.y * 8.0f, unit.z * 8.0f};
      const nzl::Vec3f head{feet.x, feet.y + 2.0f, feet.z};
      float fx = 0, fy = 0, fd = 0, hx = 0, hy = 0, hd = 0;
      C(nzl::world_to_screen_loose(v, feet, fx, fy, fd));
      C(nzl::world_to_screen_loose(v, head, hx, hy, hd));
      C(hy < fy);
    }
    nzl::Vec3f r{}, u{}, unit{};
    C(!nzl::basis_from_forward({0, 1, 0}, unit, r, u));
  }

  nzl::CameraView c; c.width=1920; c.height=1080; c.fov_deg=90;
  auto cmds=nzl::build_draw_list(c,snaps,400.f); C(cmds.size()==2); C(cmds[0].kind==nzl::DrawCmd::Rect); C(cmds[1].kind==nzl::DrawCmd::Text);
  // A close player has their head off the top of the frame; the box must still
  // exist, which is what the loose projection is for.
  {
    nzl::CameraView near_view; near_view.width=1920; near_view.height=1080;
    near_view.fov_deg=54.0f; near_view.pos={0,0,0}; near_view.fwd={0,0,1};
    near_view.right={1,0,0}; near_view.up={0,1,0};
    float sx=0, sy=0, depth=0;
    C(nzl::world_to_screen(near_view, {0.1f, 0.3f, 3.0f}, sx, sy, depth));
    // Feet on screen, head far above it: the strict call refuses the head, the
    // loose one still returns the pixel the box needs.
    C(!nzl::world_to_screen(near_view, {0.1f, 1.7f, 1.2f}, sx, sy, depth));
    float lx=0, ly=0, ld=0;
    C(nzl::world_to_screen_loose(near_view, {0.1f, 1.7f, 1.2f}, lx, ly, ld));
    C(ly < 0.0f);
  }
  nzl::PlayerSnap behind=snaps[0]; behind.pos={0,0,-5};
  auto none=nzl::build_draw_list(c,{behind},400.f); C(none.empty());
  if(fails){ std::printf("%d FAILED\n",fails); return 1; } std::printf("ALL PIPELINE TESTS PASSED\n"); return 0;
}
