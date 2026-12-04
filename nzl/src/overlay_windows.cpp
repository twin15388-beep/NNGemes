// NZL Studio overlay (Windows): persistent interactive menu + background ESP reconnect.
// UI stays responsive while the worker waits for ROB RUN, IL2CPP classes,
// and an active battle chain. The ESP window is click-through; the separate
// draggable menu window receives mouse input and releases game focus/cursor.
// INSERT toggles the menu; END exits.
// Aim: hold RIGHT MOUSE, nearest alive head to crosshair inside Aim FOV.
// Projection basis: profile-selected BattleCameraModel quaternion, with the
// profile camera axes as a sanity/fallback path. HP/armor/role/loot chains stay
// disabled; exact-build car fields use runtime class and position sanity gates
// but still need a live-match check.
#ifndef _WIN32
#error "Windows only"
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <algorithm>
#include <memory>
#include <iterator>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <windowsx.h>

#include "nzl/chain.h"
#include "nzl/na_klass.h"
#include "nzl/na_il2cpp.h"
#include "nzl/na_il2cpp_chain.h"
#include "nzl/na_profile_cache.h"
// Layout-independent class discovery, ported from Round 28: the profile's RVAs and
// the IL2CPP export anchor both depend on structures that Unity 6 changed
// (Il2CppType.data is a metadata handle, not a class pointer, and the image
// getters are folded or read the wrong field), so the classes are found by name.
#include "nzl/il2cpp_discover.h"
#include "nzl/il2cpp_names.h"
#include "nzl/discover_patch.h"
#include "nzl/nzl_version.h"
#include "nzl/nzl_diag.h"
#include "nzl/driver_memory.h"
#include "nzl/esp_pipeline.h"
#include "nzl/skeleton.h"
#include "nzl/windows_profile.h"
#include "../client/sc_client.h"

// Defined far below; the metadata timing line next to the roster
// synchronisation needs it long before that point in the file.
static void log_line(const char* fmt, ...);

// Shared worker stop flag, defined next to the g_state_mutex below. Declared
// here because find_gameassembly() (near the top of the file) reads it.
static std::atomic_bool g_stop{false};



static DWORD find_pid(const wchar_t* name) {
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (s == INVALID_HANDLE_VALUE) return 0;
  PROCESSENTRY32W e{}; e.dwSize = sizeof(e); DWORD pid = 0;
  if (Process32FirstW(s, &e)) do { if (_wcsicmp(e.szExeFile, name) == 0) { pid = e.th32ProcessID; break; } } while (Process32NextW(s, &e));
  CloseHandle(s); return pid;
}
// Reads the export name of an image region and returns true when it is
// GameAssembly.dll. Shared by the ascending and descending scans below.
static bool image_region_is_gameassembly(DWORD pid, uint64_t base) {
  uint16_t mz = 0;
  if (!NaRead(pid, base, &mz) || mz != 0x5A4D) return false;
  uint32_t lfanew = 0;
  if (!NaRead(pid, base + 0x3C, &lfanew) || !lfanew || lfanew >= 0x1000) return false;
  uint16_t magic = 0;
  if (!NaRead(pid, base + lfanew + 24, &magic)) return false;
  uint32_t dd = (magic == 0x20b) ? 112 : (magic == 0x10b) ? 96 : 0;
  if (!dd) return false;
  uint32_t erva = 0;
  if (!NaRead(pid, base + lfanew + 24 + dd, &erva) || !erva) return false;
  uint32_t nrva = 0;
  if (!NaRead(pid, base + erva + 12, &nrva) || !nrva) return false;
  char name[64] = {};
  if (!NaRead(pid, base + nrva, 63, name)) return false;
  name[63] = 0;
  return _stricmp(name, "GameAssembly.dll") == 0;
}
static uint64_t find_gameassembly(DWORD pid) {
  // The Sharedmem driver's NaQueryRegion (ZwQueryVirtualMemory under the hood)
  // works at the exe and below it, but fails at the very top of the user range
  // (live log 2026-12-03: query failed at 0x7FFFFFFF0000 i=0). So the scan is
  // anchored to the exe: first upwards (GameAssembly.dll was mapped at
  // 0x7FFE49100000 while the exe was at 0x7FF68DC20000 on this build), then
  // downwards to the low end of the user range.
  const uint64_t exe_base = NaGetBase(pid);
  if (exe_base < 0x20000000ULL) {
    log_line("[find-ga] exe base unavailable (0x%llX)\n",
             static_cast<unsigned long long>(exe_base));
    return 0;
  }
  // Pass 1: ascending from the exe to the top of the user range.
  {
    uint64_t cursor = exe_base;
    for (int i = 0; i < 16384; ++i) {
      if (g_stop.load()) return 0;
      NaRegion r{};
      if (!NaQueryRegion(pid, cursor, &r)) {
        log_line("[find-ga] ascending query failed at 0x%llX i=%d\n",
                 static_cast<unsigned long long>(cursor), i);
        break;
      }
      if (r.type == 0x1000000 && r.base &&
          image_region_is_gameassembly(pid, r.base)) {
        log_line("[find-ga] ascending found GameAssembly at 0x%llX after %d regions\n",
                 static_cast<unsigned long long>(r.base), i + 1);
        return r.base;
      }
      const uint64_t next = r.base + (r.size ? r.size : 0x1000);
      if (next <= cursor) {
        log_line("[find-ga] ascending stalled at 0x%llX i=%d\n",
                 static_cast<unsigned long long>(cursor), i);
        break;
      }
      cursor = next;
      if (i > 0 && (i & 0x3FF) == 0)
        log_line("[find-ga] ascending: i=%d addr=0x%llX\n", i,
                 static_cast<unsigned long long>(cursor));
    }
    log_line("[find-ga] ascending pass finished without a match\n");
  }
  // Pass 2: descending from the exe to the bottom of the user range.
  {
    uint64_t cursor = exe_base;
    for (int i = 0; i < 16384; ++i) {
      if (g_stop.load()) return 0;
      NaRegion r{};
      if (!NaQueryRegion(pid, cursor, &r)) {
        log_line("[find-ga] descending query failed at 0x%llX i=%d\n",
                 static_cast<unsigned long long>(cursor), i);
        break;
      }
      if (r.type == 0x1000000 && r.base &&
          image_region_is_gameassembly(pid, r.base)) {
        log_line("[find-ga] descending found GameAssembly at 0x%llX after %d regions\n",
                 static_cast<unsigned long long>(r.base), i + 1);
        return r.base;
      }
      if (r.base == 0) {
        log_line("[find-ga] descending reached the bottom at i=%d\n", i);
        break;
      }
      cursor = r.base - 1;
      if (i > 0 && (i & 0x3FF) == 0)
        log_line("[find-ga] descending: i=%d addr=0x%llX\n", i,
                 static_cast<unsigned long long>(cursor));
    }
    log_line("[find-ga] descending pass finished without a match\n");
  }
  return 0;
}
// The name STRING pointer must not be alignment-checked. IL2CPP interns class
// and namespace names in a byte pool, so name pointers are routinely
// unaligned: the owner's live run gave 0x1F18D039A06 pointing at "Game".
// plausible_ptr() demands 8-byte alignment and rejected it, which turned a
// correct profile into a false NAME_MISMATCH and would have made the overlay
// refuse to draw a valid chain.
static int klass_read_cb(void* ctx, NA_U64 va, void* out, NA_U32 size) {
  return static_cast<const nzl::IMemory*>(ctx)->read(va, out, size) ? 1 : 0;
}
static std::optional<std::string> read_klass_name(const nzl::IMemory& m,
                                                   uint64_t klass,
                                                   uint32_t name_offset) {
  if (!nzl::plausible_ptr(klass) || klass > UINT64_MAX - name_offset)
    return std::nullopt;
  auto name_ptr = m.ptr(klass + name_offset);
  if (!name_ptr) return std::nullopt;
  char name[NA_KLASS_MAX_NAME_BYTES] = {};
  if (!na_klass_read_text(klass_read_cb,
                          const_cast<void*>(static_cast<const void*>(&m)),
                          *name_ptr, name, static_cast<NA_U32>(sizeof(name))))
    return std::nullopt;
  return std::string(name);
}
static bool klass_name_is(const nzl::IMemory& m, uint64_t klass,
                          uint32_t name_offset, const char* want) {
  auto name = read_klass_name(m, klass, name_offset);
  return name && *name == want;
}
// The class name of an object, or an empty string, through the same per-class
// cache object_klass_name_is uses. Needed because an exact match is the wrong
// test for the weapon models: a decorated or trimmed name ("...ItemInHandsModel")
// made the scan skip the model entirely and report empty hands for ever.
static std::string class_name_of(const nzl::IMemory& m, uint64_t object,
                                 uint32_t name_offset,
                                 std::unordered_map<uint64_t, std::string>* cache) {
  if (!nzl::plausible_ptr(object)) return {};
  auto klass = m.ptr(object);
  if (!klass || !nzl::plausible_ptr(*klass)) return {};
  if (cache) {
    const auto found = cache->find(*klass);
    if (found != cache->end()) return found->second;
  }
  auto name = read_klass_name(m, *klass, name_offset);
  if (!name) return {};
  if (cache && cache->size() < 4096) cache->emplace(*klass, *name);
  return *name;
}
static bool object_klass_name_is(
    const nzl::IMemory& m, uint64_t object, uint32_t name_offset,
    const char* want,
    std::unordered_map<uint64_t, std::string>* class_name_cache = nullptr) {
  if (!nzl::plausible_ptr(object)) return false;
  auto klass = m.ptr(object);
  if (!klass || !nzl::plausible_ptr(*klass)) return false;
  if (!class_name_cache) return klass_name_is(m, *klass, name_offset, want);
  const auto found = class_name_cache->find(*klass);
  if (found != class_name_cache->end()) return found->second == want;
  auto name = read_klass_name(m, *klass, name_offset);
  if (!name) return false;
  class_name_cache->emplace(*klass, *name);
  return *name == want;
}
static std::optional<std::wstring> read_string_data(
    const nzl::IMemory& memory, uint64_t string_data,
    const nzl::Offsets& offsets,
    std::unordered_map<uint64_t, std::string>* class_name_cache = nullptr) {
  constexpr uint32_t kMaxNicknameCodeUnits = 64;
  constexpr uint32_t kIl2CppStringLengthOffset = 0x10;
  constexpr uint32_t kIl2CppStringCharsOffset = 0x14;
  if (!offsets.nickname_offsets_configured || !offsets.primitive_value)
    return std::nullopt;
  if (string_data > UINT64_MAX - offsets.primitive_value) return std::nullopt;
  // The class name is a fast path, not a requirement. The documented nickname
  // chain ends at a wrapper whose +0x18 holds the String, and the wrapper class
  // differs between SDK dumps ("StringData", "NicknameData", ...), so the value
  // below is validated as a real System.String either way.
  const bool named_wrapper =
      object_klass_name_is(memory, string_data, offsets.il2cpp_class_name,
                           "StringData", class_name_cache) ||
      object_klass_name_is(memory, string_data, offsets.il2cpp_class_name,
                           "NicknameData", class_name_cache);
  (void)named_wrapper;

  auto value = memory.ptr(string_data + offsets.primitive_value);
  if (!value) return std::nullopt;
  if (!*value) return std::wstring{};  // NullablePrimitiveData<string> value.
  if (!nzl::plausible_ptr(*value) ||
      !object_klass_name_is(memory, *value, offsets.il2cpp_class_name, "String",
                            class_name_cache) ||
      *value > UINT64_MAX - kIl2CppStringLengthOffset)
    return std::nullopt;

  auto length = memory.i32(*value + kIl2CppStringLengthOffset);
  if (!length || *length < 0 ||
      static_cast<uint32_t>(*length) > kMaxNicknameCodeUnits ||
      *value > UINT64_MAX - kIl2CppStringCharsOffset)
    return std::nullopt;

  std::wstring nickname;
  nickname.reserve(static_cast<size_t>(*length));
  if (*length == 0) return nickname;
  const size_t chars_bytes = static_cast<size_t>(*length) * sizeof(uint16_t);
  const uint64_t chars_address = *value + kIl2CppStringCharsOffset;
  if (chars_address > UINT64_MAX - chars_bytes) return std::nullopt;
  uint16_t chars[kMaxNicknameCodeUnits]{};
  if (!memory.read(chars_address, chars, chars_bytes))
    return std::nullopt;
  for (int32_t i = 0; i < *length; ++i) {
    const uint16_t ch = chars[i];
    // Do not let control characters or embedded NULs corrupt the GDI label.
    nickname.push_back(ch < 0x20 || ch == 0x7f ? L' ' : static_cast<wchar_t>(ch));
  }
  if (nickname.find_first_not_of(L" \t\r\n") == std::wstring::npos)
    return std::wstring{};
  return nickname;
}
// A real rig in this game is 216-257 joints (deep-3 dump: 217, 257, 216).
// The old cap of 96 silently dropped every skeleton, including the local
// player's, which is why the log said skel=0 while [rigraw] read all 226 joints
// of the same body.
inline constexpr int kSkelMaxJoints = 320;
// ---- body parts -----------------------------------------------------------
// Every aim point is a joint of the game's own skeleton, not a fraction of a
// constant-height box. That is the difference between "aim at the head" and
// "aim at 94% of two metres above wherever the model says the feet are": a
// crouching or seated player keeps his own anatomy, and a target in a car no
// longer has one point floating above the roof, which is what the owner saw.
enum AimPart {
  kPartHead = 0, kPartNeck, kPartChest, kPartPelvis,
  kPartShoulderL, kPartShoulderR, kPartElbowL, kPartElbowR,
  kPartHandL, kPartHandR, kPartKneeL, kPartKneeR, kPartFootL, kPartFootR,
  kAimPartCount
};
inline constexpr const char* kAimPartNames[kAimPartCount] = {
    "head", "neck", "chest", "pelvis", "shoulder L", "shoulder R",
    "elbow L", "elbow R", "hand L", "hand R", "knee L", "knee R", "foot L", "foot R"};
// What the menu offers. A pair name takes whichever side is closer to the
// crosshair; "Nearest" is the old behaviour over head/chest/pelvis only, because
// fifteen candidates a few pixels apart is exactly what made the reticle twitch.
struct AimTargetChoice { const char* name; int parts[3]; int count; };
inline constexpr AimTargetChoice kAimTargets[] = {
    {"Head", {kPartHead, -1, -1}, 1},
    {"Neck", {kPartNeck, -1, -1}, 1},
    {"Chest", {kPartChest, -1, -1}, 1},
    {"Pelvis", {kPartPelvis, -1, -1}, 1},
    {"Shoulders", {kPartShoulderL, kPartShoulderR, -1}, 2},
    {"Elbows", {kPartElbowL, kPartElbowR, -1}, 2},
    {"Hands", {kPartHandL, kPartHandR, -1}, 2},
    {"Knees", {kPartKneeL, kPartKneeR, -1}, 2},
    {"Feet", {kPartFootL, kPartFootR, -1}, 2},
    // Nearest is head-or-chest on purpose. The pelvis is in the list for anyone
    // who selects it explicitly, but as a fallback it is what put every box in the
    // 10:12 log on "pick=pelvis" and dragged the reticle down the body.
    {"Nearest", {kPartHead, kPartChest, -1}, 2},
};
inline constexpr int kAimTargetCount =
    static_cast<int>(sizeof(kAimTargets) / sizeof(kAimTargets[0]));
// A box point used when a body's hierarchy never resolved. Kept above the part
// range so the two can never be confused for one another.
inline constexpr int kBoxPoint = 100;
struct RenderEnt {
  float hx = 0, hy = 0, fx = 0, fy = 0; // head / feet screen
  // Box edges taken from the shoulder line in WORLD space, then projected.
  // Deriving the width from the projected height and centring it on the head
  // made the box slide off the body towards the middle of the screen, which is
  // exactly the "ESP съезжает" report.
  float lx = 0, rx = 0;
  bool box_valid = false;
  // False when the entity is behind the camera: it stays in the snapshot (the
  // radar needs it) but nothing is drawn for it.
  bool on_screen = false;
  float hh = 1.8f;                      // head height used for this entity
  nzl::Vec3f vel{};                     // m/s, for the lead prediction
  float ax = 0, ay = 0;                 // aim point screen (selected bone)
  nzl::Vec3f pos{}; int id = 0; float dist = 0; bool dead = false;
  std::wstring nickname;
  uint8_t nick_source = 0;  // where the nickname came from, for the log
  bool skeleton_valid = false;  // true only when real bones were read
  bool crouching = false;       // CommonData.IsCrouching for this body
  int hp = -1, maxhp = 0; bool armor = false;
  // ItemInHandsModel's best alphabetic string, e.g. the weapon name. Usually
  // empty: this build stores numeric ids there for everything but the local
  // player, so the label only shows it when a real word was found.
  std::wstring weapon;
  int role = -2; // PlayerRole via description Index: 0 Settler 1 Robber 2 Cop 3 Citizen 4 Prisoner (unverified mapping)
  // Role evidence, carried to the [geom] line only: every player of the same
  // role shares ONE description object, and role_raw is whatever integer sits at
  // description+0x18. Nothing is drawn from either of them yet.
  uint64_t role_desc = 0;
  int role_raw = -1;
  // True when the player stands inside a vehicle, i.e. behind its glass. The
  // aim assist skips those and the label says so.
  bool in_vehicle = false;
  // True when the nickname is in the friend list: the box turns green and the
  // aim assist refuses the target, so a teammate can never be locked by accident.
  bool friend_of_mine = false;
  // True for the owner's own body. It is kept in the snapshot (the radar needs
  // the distance) but never drawn as a box and never aimed at.
  bool self_player = false;
  // Character address, so "myself" can be decided by identity instead of distance.
  uint64_t addr = 0;
  // Seven body points projected every frame - head, neck, chest, pelvis, both
  // elbows and the knees. "Nearest" aim picks whichever sits closest to the
  // crosshair, so the reticle lands on an arm that is poking out of cover instead
  // of pulling to a fixed height above it.
  // 0..6 are the box fractions, 7..9 are the real bones (head, chest, pelvis)
  // when the rig resolved. Both lists exist so a player whose hierarchy is
  // missing still aims the old way instead of aiming at nothing.
  float point_x[10]{}, point_y[10]{};
  uint8_t point_count = 0;
  uint8_t bone_count = 0;
  // Real skeleton, projected: joints and the parent link of each one.
  float skel_x[kSkelMaxJoints]{}, skel_y[kSkelMaxJoints]{};
  // int16: a parent index above 125 does not fit in int8, and the old clamp
  // moved every such bone to bone 125.
  int16_t skel_parent[kSkelMaxJoints]{};
  uint16_t skel_count = 0;
  // Screen points of the three joints the aim actually targets (head, chest,
  // pelvis). Filled only when the rig resolved into a real body, so the reticle
  // lands on a bone instead of the middle of a constant-height box.
  float bone_x[3]{}, bone_y[3]{};
  nzl::Vec3f bone_world[3]{};   // same three joints in world space, for the lead
  bool bone_ok[3]{};
  // The whole body: every part the aim menu can name, projected this frame.
  float part_x[kAimPartCount]{}, part_y[kAimPartCount]{};
  nzl::Vec3f part_world[kAimPartCount]{};
  bool part_ok[kAimPartCount]{};
  uint8_t part_count = 0;
  // The box measured from the body itself: top is the head joint, bottom is the
  // lower of the two foot joints. Zero when the rig never resolved.
  float top_y = 0, bottom_y = 0;
  bool box_measured = false;
  // Which of the seven points the aim actually uses. Kept between frames so the
  // reticle does not hop from the chest to an elbow and back on consecutive
  // frames, which is what "аим легко срывается" feels like in practice.
  int8_t point_pick = -1;
  // The aim only chases joints of a rig that passed the solidity test; this is
  // that verdict, published so [aim] can say which of the two the reticle is on.
  bool rig_solid = false;
};
struct CarEnt { nzl::Vec3f pos{}; float dist = 0; float sx = 0, sy = 0; bool on = false; bool behind = false;
                uint64_t addr = 0;
                // "police_car_1" and friends: CarModel+0x78 CarDescription, string
                // at +0x10. A car without a name is still a car.
                char name[24]{}; };
// 0 ground loot, 1 loot node / container, 2 crate or box, 3 hiding place
struct LootEnt { nzl::Vec3f pos{}; float dist = 0; float sx = 0, sy = 0; bool on = false; bool behind = false;
                 uint64_t addr = 0;
                 uint8_t kind = 0; char name[20]{};
                 // RarityItem of the item's description: 0 none, 1 common,
                 // 2 uncommon, 3 rare, 4 epic, 5 legendary, 6 exotic.
                 uint8_t rarity = 0; };
// Town NPC: "white civilians". They come from a different dictionary than the
// players, so they need their own snapshot and their own box style.
struct NpcEnt { nzl::Vec3f pos{}; float dist = 0; float hx = 0, hy = 0, fx = 0, fy = 0; uint64_t addr = 0;
                bool on_screen = false; bool box_valid = false; bool from_dictionary = false; };
// 0 house, 1 security panel, 2 alarm module, 3 metal detector. Houses are big
// static objects; the other three are the protection modules standing on them,
// which is what the owner asked to see ("дома и модули на них").
struct StructEnt { nzl::Vec3f pos{}; float dist = 0; float sx = 0, sy = 0; bool on = false; bool behind = false;
                   uint8_t kind = 0; uint64_t addr = 0;
                   // The object's own id ("cupboard_small_interactive_2"), not a
                   // model-type label: the owner's screenshots were full of
                   // "CONTAINER" boxes that all looked identical.
                   char name[20] = {0}; };
// Loot. The two live dictionaries are WorldEntitiesModel+0xA0
// (RandomLootObjectModel, 19 in the owner's run) and +0xB0 (LootNodeModel, 59).
// Neither model carries the transform directly - the probe found BoolData,
// descriptions and PrimitiveModel children instead - so the position is located
// once by scanning those children for a triple of floats that is a real place on
// the map, and the winning path is then reused for every object.
// One row of the lobby panel and one blip on the radar. Everyone the lobby
// knows about lives here, including the players whose model the network did not
// replicate to us: the slots dictionary carries all the names, the character
// dictionary only the handful near you. dist < 0 means "name known, no body".
struct LobbyPlayer {
  int id = 0;
  nzl::Vec3f pos{};
  float dist = -1.0f;
  int role = -2, hp = -1, maxhp = 0;
  bool dead = false, armor = false, in_vehicle = false, crouching = false;
  bool self = false, friend_of_mine = false;
  bool positioned = false;
  char role_name[16] = {};
  std::wstring nickname, weapon;
};
struct LootPath {
  uint32_t field = 0;   // loot object -> child
  uint32_t inner = 0;   // child -> grandchild (0 when the vector sits in the child)
  uint32_t vector = 0;  // offset of the Vec3 inside the object that holds it
  bool valid = false;
};
// Three dictionaries can hold a house (a robbery scene uses BuildingModel, a
// plot scene uses PlotContainerModel / PlotModel), three hold protection
// modules, and two hold what the owner asked for next: the bag a player drops on
// death (ContainerModel) and the crate a despawned car leaves (VehicleLootModel).
inline constexpr int kStructureSources = 8;
struct Ctx {
  DWORD pid = 0;
  nzl::DriverMemory* mem = nullptr;
  nzl::Offsets off;
  nzl::ChainResult chain;
  uint64_t player_class = 0;
  std::vector<RenderEnt> render;
  // Everybody in the lobby, positioned or not, sorted by distance. The radar and
  // the panel read this instead of `render`, which is culled by distance and
  // only holds bodies close enough for a box.
  std::vector<LobbyPlayer> lobby;
  int lobby_slots = 0;
  RECT dirty{};            // union of this and the previous frame's bounds
  bool dirty_valid = false;
  uint32_t dirty_frames = 0;
  std::vector<LootEnt> loot;
  std::vector<NpcEnt> npcs;
  // World objects (loot, containers, houses, NPCs) do not move. Their resolved
  // position is cached by object address for five seconds, which turns a dictionary
  // walk from hundreds of driver reads per second into a handful per minute - the
  // ESP started lagging exactly when those dictionaries were added.
  std::unordered_map<uint64_t, std::pair<nzl::Vec3f, ULONGLONG>> pos_cache;
  std::unordered_map<uint64_t, std::pair<std::string, ULONGLONG>> loot_name_cache;
  // Rarity of the same object, keyed by address with the same lifetime: the
  // description is resolved once per object, and the item does not change.
  std::unordered_map<uint64_t, std::pair<uint8_t, ULONGLONG>> loot_rarity_cache;
  // The dictionary walks (loot, NPCs, structures) used to run to completion in
  // whatever frame they started in, and one of them measured 600..690 ms in the
  // owner's run: the ESP and the aim froze, then jumped. They now stop at this
  // deadline and continue next frame with what the position cache already knows.
  // 0 = no limit.
  ULONGLONG snapshot_deadline = 0;
  std::vector<CarEnt> cars;
  std::unordered_map<uint64_t, std::string> class_name_cache;
  // One path per dictionary: ground items (RandomLootObjectModel) and crates /
  // containers (LootNodeModel) do not share a layout, and one path resolved on
  // an item used to starve every container.
  LootPath loot_paths[4]{};
  uint32_t loot_path_attempts[4] = {0, 0, 0, 0};
  uint32_t loot_dict_objects[4] = {0, 0, 0, 0};
  LootPath car_scan_path{};
  uint32_t car_scan_attempts = 0;
  // Houses and protection modules: one dictionary each, one layout search each,
  // exactly like the loot above. They are large and static, so they are collected
  // on a slow timer.
  std::vector<StructEnt> structures;
  LootPath struct_paths[kStructureSources]{};
  uint32_t struct_attempts[kStructureSources] = {};
  uint32_t struct_dict_objects[kStructureSources] = {};
  // Friend list = the owner's team. Stored lowercase. The worker owns the list,
  // publishes it for the menu and reads the two request flags the menu sets.
  std::vector<std::string> friends;
  // Optional clan tag: every nickname containing it counts as a teammate, so a
  // clan that puts its tag in the name needs no marking at all. Read from the
  // ini (`friend_tag=...`), lowercase, no brackets needed.
  std::string friend_tag;
  // Monotonic click counters instead of booleans: the worker copies this struct
  // every frame and publishes it back, so a flag could be cleared before the
  // worker ever saw it. A counter only grows, so no click is ever lost.
  uint32_t friend_mark_seq = 0;
  uint32_t friend_clear_seq = 0;
  nzl::Vec3f cam_fwd{0, 0, 1}, cam_right{1, 0, 0}, radar_cam{};
  float fov = nzl::game_profile::kOwnerProfile26866884.assumed_vertical_fov_deg;
  int width = 1920, height = 1080;
  // UI state is owned by the window thread; worker-published data is protected by g_state_mutex.
  bool menu = false;
  int menu_tab = 0;
  int menu_x = 32, menu_y = 48;
  int hover_tab = -1, hover_option = -1;
  bool hover_close = false;
  bool esp_ready = false;
  DWORD attached_pid = 0;
  std::string status = "Waiting for ROB RUN";
  HWND overlay_wnd = nullptr, menu_wnd = nullptr;
  bool auto_fov = true;
  // 0 = cam+0x58 is a VERTICAL field of view, 1 = HORIZONTAL. This is the most
  // consequential guess in the whole projection. The field measures 0.94..0.99
  // cot, i.e. 90..98 degrees, and a 92-degree VERTICAL lens is a fisheye no game
  // ships - while as a HORIZONTAL one it is an ordinary 60-degree vertical lens
  // at 16:9. Read as vertical, every point more than ~20 degrees off the
  // crosshair is pulled towards the middle of the screen, which is exactly the
  // 2026-11-29 report: "боковым зрением не видит нормально esp" - the box is on
  // the screen, just not on the man.
  // 0 vertical, 1 horizontal, 2 square - see the block that builds the view.
  // F6 cycles it live; the value is saved, so a restart keeps the right one.
  int fov_mode = 1;
  // Bumped whenever a measured default changes meaning. An ini written by an
  // older build never receives a new default on its own - the owner's file still
  // said head_height=2.05 - so a bump rewrites the geometry once and records
  // that it did.
  int settings_rev = 0;
  bool role_colors = true;
  bool box_corners = false;
  bool aim_random = false;
  bool aim_skip_vehicle = false;
  bool aim_vehicles = false;
  // Height of the box: the profile's 1.80 m guess is adjustable in the menu so
  // the box can be fitted to the body instead of floating above or cutting feet.
  // Measured from the owner's own screenshot (2026-11-29): the drawn box bottom
  // lands exactly on the soles, so the model position sits 0.45 above the ground
  // and the top of the head is 2.02 above it. With foot_offset -0.45 that is
  // head_height 2.47 - the old 1.80 put the top of the box at the shoulders,
  // which is what "он опускается" described. Same shot: the shoulders span 0.52,
  // not 0.72, so the box was a third too wide.
  // Revision 3, asked for by the owner: the feet point is the model position
  // itself (foot_offset 0). At -0.45 some models were pushed below the ground,
  // which is the "у некоторых багается вниз" he kept seeing, and at 0 the rest
  // sat right. The head is 2.02 above that point, measured on the screenshot.
  float head_height_m = 2.02f;
  float shoulder_half_m = 0.26f;
  // The entity position is not on the ground: the owner's boxes floated about
  // 0.45 m above the feet. Negative moves the whole box down.
  float foot_offset_m = 0.0f;
  float loot_range_m = 200.0f;  // world items and cars, separate from players
  float aim_react_ms = 120.0f;
  float aim_jitter_px = 0.0f;
  float aim_lead_ms = 60.0f;  // ping/velocity prediction window
  // Round 27: the head-joint lift is a live setting, not a hard guess. The rig's
  // head bone sits near the top of the skull; +0.02 m centres the reticle on the
  // head. The owner calibrates it in the menu (AIM -> Head lift) without a rebuild.
  float aim_head_lift_m = 0.02f;
  bool aim_visible_only = true; // only lock people actually inside the frame
  bool show_dead = false, show_boxes = true, show_skeleton = true,
       show_text = true, show_hp = true, show_armor = true,
       show_loot = true, show_radar = true, aim = false, basis_quat = true;
  // Town NPCs and the radar filter. The owner asked for the radar to show
  // players only, so everything else on it is optional now.
  bool show_npcs = true;
  bool radar_players_only = true;
  // The lobby panel: every name the match knows, positioned or not.
  bool show_lobby = true;
  // The big map. `show_big_map` is "always on", `map_on_m` follows the game's own
  // map key (watched, never pressed), `big_map_open` is the live state the worker
  // publishes so the paint knows whether the map is up right now.
  bool show_big_map = false;
  bool map_on_m = true;
  float map_range_m = 300.0f;
  bool big_map_open = false;
  // Placement and size of the two HUD blocks. Zero means "where it has always
  // been"; anything else is a pixel position, so both can be moved out of the
  // way of the game's own HUD and both remember it across sessions.
  int radar_x = 0, radar_y = 0, radar_size = 110;
  int lobby_x = 0, lobby_y = 0, lobby_rows = 24;
  // Own health, armour and gun in the corner: the ESP hides the owner's own box,
  // so without this there is no way to see his own state at a glance.
  bool show_self_hud = true;
  // The owner wants the screen clean: the debug block in the top-left corner is
  // off unless he asks for it or the menu is open.
  bool show_status = false;
  // Writes [geom] lines with world and screen coordinates; a screenshot next to
  // them is how the projection gets calibrated instead of guessed.
  bool diag_log = true;
  bool show_roles = true, show_cars = true, tracers = false, visible_only = false;
  // Houses, their protection modules and green teammates: all three were asked
  // for by name, so they start switched on.
  bool show_buildings = true, show_security = true, friend_colors = true;
  // The owner kept seeing his own body framed as a target ("все еще меня же
  // показывает"). Self is found by camera distance, so it can be hidden while
  // still feeding the radar.
  bool hide_self = true;
  // Escape hatch for the one thing that cannot be measured from inside the
  // process: how wide the frame really is. A target dead ahead lands on the
  // crosshair under any lens; the error only shows up off-centre, where it grows
  // with the angle. These two multiply the normalised coordinates, so
  // proj_scale_x=1.2 pushes every box a fifth further from the middle of the
  // screen and 0.8 pulls it in. Both live in the ini, both are 1.0 by default.
  float proj_scale_x = 1.0f, proj_scale_y = 1.0f;
  // The camera object can be one frame behind the picture the game has already
  // drawn, and during a fast turn that is several degrees: the boxes trail the
  // people and catch up when the camera stops, which is exactly "залагивают и
  // потом возвращаются". 0 = no prediction, 1 = one frame ahead, up to 3. It is
  // a calibration knob on purpose: how far behind the camera really is cannot be
  // read out of the process, only compared against the picture.
  int cam_lead_frames = 0;
  // Camera latency compensation (see the late camera sample in the worker).
  // Off by default: the late sample alone is measured, the lead is a guess and
  // it can overshoot while the game's own frame is still a frame old.
  bool cam_predict = false;
  float cam_lead_bias_ms = 0.0f;
  // Metres along the view direction to move the ray origin. The camera object can
  // sit behind the point the picture is drawn from, and a constant offset of that
  // kind changes a body's projected height with distance: right far away, sliding
  // down as you walk up to somebody. 0 = project from the camera exactly.
  float eye_offset_m = 0.0f;
  float max_dist = 500.0f, aim_fov = 150.0f, aim_smooth = 5.0f, radar_range = 120.0f;
  int aim_bone = 0;   // index into kAimTargets: 0 Head .. 9 Nearest
  int aim_key = 0;    // index into kAimKeys
  // Worker -> paint. True while the aim key is held with the game in front. The
  // aim FOV brackets are only drawn then: a permanent ring around the crosshair
  // is what the owner called "ugly", and it hides whatever stands behind it.
  bool aim_active = false;
  // F9 freecam. Worker-owned: the worker writes the camera and publishes these
  // for the HUD. `gated` means the camera object is not resolved, so there is
  // nothing to write and the toggle is refused visibly instead of silently.
  bool freecam_active = false;
  bool freecam_gated = false;
  int menu_key = 0;   // index into kMenuKeys
};
static const int kAimKeys[] = {VK_RBUTTON, VK_LBUTTON, VK_MENU, VK_SHIFT};
static const char* kAimKeyNames[] = {"RMB", "LMB", "ALT", "SHIFT"};
// F9 is the freecam toggle now, so it is no longer a menu hotkey candidate; F11
// takes the fourth slot. menu_key is an index, so an old ini value of 3 simply
// selects F11 from now on - no remap needed, and F9 is free for the freecam.
static const int kMenuKeys[] = {VK_INSERT, VK_DELETE, VK_HOME, VK_F11};
static const char* kMenuKeyNames[] = {"INSERT", "DELETE", "HOME", "F11"};
static const char* kBoneNames[] = {"Head", "Neck", "Chest", "Pelvis", "Shoulders",
                                  "Elbows", "Hands", "Knees", "Feet", "Nearest"};
// Body points for the aim: fraction of the box height, metres to the side. Elbow
// and knee points matter because a target behind cover often shows only a limb.
struct AimBodyPoint { float up; float side; };
// Three points, not seven. Elbows and knees were in the list so the aim could
// take an arm poking out of cover, but the crosshair then had five candidates
// within a few pixels of each other and the "nearest" rule kept re-picking
// between them: that is the jerking the owner feels every single engagement.
// Head, chest and pelvis are far enough apart to be unambiguous.
inline constexpr AimBodyPoint kAimBodyPoints[3] = {
    {0.94f, 0.00f},  // 0 head
    {0.70f, 0.00f},  // 1 chest
    {0.50f, 0.00f},  // 2 pelvis
};
// PlayerRoleDescription Index, documented by zerubeus on unknowncheats
// (2026-11-09) and read straight out of the model: -1 None, 0 Settler,
// 1 Robber, 2 Cop, 3 Citizen, 4 Prisoner. The words used to be wrong because the
// *value* was guessed from description text, not because this table was wrong;
// role_from_text() is now only a last resort after the model read failed.
// The game's own role list, in the order PlayerRoleDescriptions declares it in
// build 26866884 (InsideExploit/rob-run-sdk): Settler, Citizen, Robber, Cop,
// ClanBattleMember, Prisoner, Hubber. The old table had five entries in a
// different order, so every non-obvious role was mislabelled and "Hub" (the
// owner's screenshots are full of it) did not exist at all.
enum RoleKind {
  kRoleSettler = 0, kRoleCitizen, kRoleRobber, kRoleCop, kRoleClan,
  kRolePrisoner, kRoleHubber, kRoleCount
};
static const char* kRoleNames[] = {"SETTLER", "CITIZEN", "ROBBER", "COP",
                                   "CLAN",    "PRISONER", "HUBBER"};
// InventoryItemType (build 26866884): the category of an item, used when the id
// string is not there. Only the categories a player can hold are named; the rest
// (houses, workbenches, upgrades) return nullptr and the label stays empty
// rather than claiming something wrong.
static const wchar_t* item_type_label(uint8_t type) {
  switch (type) {
    case 0: return L"AMMO";
    case 1: return L"ARMOR";
    case 2: return L"PLATE";
    case 3: return L"RIFLE";
    case 4: return L"BACKPACK";
    case 5: return L"BELT";
    case 6: return L"PISTOL";
    case 7:
    case 8: return L"KEYS";
    case 9: return L"LOCKPICK";
    case 10: return L"RADIO";
    case 11: return L"MEDKIT";
    case 13: return L"SHOTGUN";
    case 14: return L"SMG";
    case 15: return L"CASH";
    case 16: return L"GRENADE";
    case 34: return L"BADGE";
    case 39: return L"BOLT CUTTER";
    case 40: return L"CONSUMABLE";
    default: return nullptr;
  }
}
static int32_t role_kind_from_id(const std::wstring& id) {
  std::wstring text;
  text.reserve(id.size());
  for (wchar_t ch : id)
    text.push_back(ch >= L'A' && ch <= L'Z' ? static_cast<wchar_t>(ch - L'A' + L'a') : ch);
  static const struct { const wchar_t* id; int32_t role; } kIds[] = {
      {L"settler", kRoleSettler}, {L"citizen", kRoleCitizen},
      {L"robber", kRoleRobber},   {L"cop", kRoleCop},
      {L"clan_battle_member", kRoleClan},
      {L"prisoner", kRolePrisoner}, {L"hubber", kRoleHubber}};
  for (const auto& entry : kIds)
    if (text == entry.id) return entry.role;
  return -1;
}
// Role index -> palette slot. Robber and prisoner are the criminals the owner
// asked to see in red; police blue, citizens green, settlers white.
// The owner named the four colours he wants and they are now literal:
//   синие - менты, розовые - мотель, белые - гражданские, красные - воры.
// Prisoner rides with robber (both are the criminal side), clan with the motel
// staff (both are "pink jobs" in this game's own list), and anything the role
// read cannot name stays icy white instead of taking a colour of its own.
static int role_slot(int role) {
  switch (role) {
    case kRoleRobber: case kRolePrisoner: return 0;  // red
    case kRoleCop: return 1;                          // blue
    case kRoleCitizen: return 2;                      // white
    case kRoleSettler: return 3;                      // icy white
    case kRoleHubber: case kRoleClan: return 4;       // pink - the motel
    default: return 3;                                // unnamed: icy white
  }
}
static COLORREF role_slot_color(int slot) {
  switch (slot) {
    case 0: return RGB(236, 72, 72);      // robber / prisoner - red
    case 1: return RGB(74, 146, 246);     // cop - blue
    case 2: return RGB(238, 242, 248);    // citizen - white
    case 3: return RGB(196, 206, 220);    // settler / unnamed - icy white
    case 5: return RGB(128, 128, 134);    // dead - grey
    case 6: return RGB(0, 226, 130);      // friend - green
    default: return RGB(240, 128, 190);   // hubber / clan - pink (the motel)
  }
}
// One ESP font for the whole overlay, built on first use. Segoe UI Semibold is
// the same face the menu uses, so the ESP and the menu look like one product.
static HFONT overlay_esp_font() {
  static HFONT font = CreateFontA(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
  return font ? font : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
}
static HFONT overlay_small_font() {
  static HFONT font = CreateFontA(12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
  return font ? font : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
}
// Loot rarity (RarityItem in build 26866884: 0 none, 1 common, 2 uncommon,
// 3 rare, 4 epic, 5 legendary, 6 exotic). One palette for the ESP labels and the
// map, so "orange" means the same thing in both places.
static COLORREF loot_rarity_color(uint8_t rarity) {
  static const COLORREF palette[7] = {RGB(0, 0, 0),       RGB(198, 204, 214),
                                      RGB(118, 232, 138), RGB(108, 178, 255),
                                      RGB(198, 130, 255), RGB(255, 176, 72),
                                      RGB(255, 92, 118)};
  return rarity >= 1 && rarity <= 6 ? palette[rarity] : RGB(255, 226, 130);
}
// The rarity tier as a word, so the label says "LEGENDARY" and not just an
// orange diamond. Same RarityItem enum the colour uses (build 26866884,
// InventoryItemDescription+0x30): 0 NoRare .. 6 Exotic. NoRare returns "" - most
// containers have no item behind them and a "NONE" tag on every box is noise.
static const char* loot_rarity_name(uint8_t rarity) {
  static const char* const names[7] = {"",       "COMMON",   "UNCOMMON", "RARE",
                                       "EPIC",   "LEGENDARY", "EXOTIC"};
  return rarity >= 1 && rarity <= 6 ? names[rarity] : "";
}
// The big map. The game draws its own map and the overlay never presses M for
// anybody - it watches the key the owner already presses and puts this on the
// screen for as long as he is looking at the game's map. It is north-up, centred
// on the owner, and it is not culled by distance or by the camera: a map that
// only shows what is in front of you is a radar, and there already is one.
[[maybe_unused]] static void draw_big_map(HDC dc, const Ctx& c) {
  const int width = c.width, height = c.height;
  if (width < 240 || height < 240) return;
  int side = static_cast<int>(static_cast<float>(std::min(width, height)) * 0.86f);
  if (side < 240) side = 240;
  const int cx = width / 2, cy = height / 2;
  const int left = cx - side / 2, top = cy - side / 2;
  const int right = left + side, bottom = top + side;
  // The owner is the centre of the map: his replicated body when it exists, the
  // camera when it does not (first frames after a respawn).
  float mx = c.radar_cam.x, mz = c.radar_cam.z;
  bool have_self = false;
  for (const auto& player : c.lobby) {
    if (!player.self || !player.positioned) continue;
    mx = player.pos.x;
    mz = player.pos.z;
    have_self = true;
    break;
  }
  if (!have_self) {
    for (const auto& entity : c.render) {
      if (!entity.self_player) continue;
      mx = entity.pos.x;
      mz = entity.pos.z;
      have_self = true;
      break;
    }
  }
  const float range = std::clamp(c.map_range_m, 100.0f, 2000.0f);
  const float scale = (static_cast<float>(side) * 0.5f - 12.0f) / range;
  const auto px_of = [&](float wx) {
    return cx + static_cast<int>((wx - mx) * scale);
  };
  const auto py_of = [&](float wz) {
    return cy - static_cast<int>((wz - mz) * scale);
  };
  SaveDC(dc);
  HBRUSH back = CreateSolidBrush(RGB(10, 12, 18));
  RECT panel{left, top, right, bottom};
  FillRect(dc, &panel, back);
  DeleteObject(back);
  HPEN rim = CreatePen(PS_SOLID, 2, RGB(150, 96, 210));
  HGDIOBJ old_pen = SelectObject(dc, rim);
  HGDIOBJ old_brush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
  Rectangle(dc, left, top, right, bottom);
  SelectObject(dc, old_brush);
  SelectObject(dc, old_pen);
  DeleteObject(rim);
  IntersectClipRect(dc, left + 3, top + 3, right - 3, bottom - 3);
  // Grid: metres per line, chosen so the panel never turns into graph paper.
  float grid_m = 25.0f;
  if (range > 120.0f) grid_m = 50.0f;
  if (range > 250.0f) grid_m = 100.0f;
  if (range > 600.0f) grid_m = 250.0f;
  HPEN grid_pen = CreatePen(PS_SOLID, 1, RGB(34, 40, 54));
  SelectObject(dc, grid_pen);
  const float first_x = std::floor((mx - range) / grid_m) * grid_m;
  const float first_z = std::floor((mz - range) / grid_m) * grid_m;
  for (float gx = first_x; gx <= mx + range; gx += grid_m) {
    const int x = px_of(gx);
    MoveToEx(dc, x, top + 3, nullptr);
    LineTo(dc, x, bottom - 3);
  }
  for (float gz = first_z; gz <= mz + range; gz += grid_m) {
    const int y = py_of(gz);
    MoveToEx(dc, left + 3, y, nullptr);
    LineTo(dc, right - 3, y);
  }
  SelectObject(dc, old_pen);
  DeleteObject(grid_pen);
  // Axis numbers on the top and left edges: a map without numbers is a picture.
  SetTextColor(dc, RGB(104, 112, 130));
  for (float gx = first_x; gx <= mx + range; gx += grid_m * 2.0f) {
    char label[24];
    std::snprintf(label, sizeof(label), "%.0f", gx);
    TextOutA(dc, px_of(gx) + 2, top + 4, label, static_cast<int>(std::strlen(label)));
  }
  for (float gz = first_z; gz <= mz + range; gz += grid_m * 2.0f) {
    char label[24];
    std::snprintf(label, sizeof(label), "%.0f", gz);
    TextOutA(dc, left + 5, py_of(gz) + 1, label, static_cast<int>(std::strlen(label)));
  }
  // Houses: filled squares. Protection modules on them: small red pips.
  if (c.show_buildings) {
    for (const auto& structure : c.structures) {
      if (!structure.on && structure.pos.x == 0.0f && structure.pos.z == 0.0f) continue;
      const int x = px_of(structure.pos.x), y = py_of(structure.pos.z);
      if (x < left || x > right || y < top || y > bottom) continue;
      const int size = structure.kind == 0 ? 5 : 2;
      HBRUSH brush = CreateSolidBrush(structure.kind == 0 ? RGB(76, 84, 102)
                                                         : RGB(255, 104, 104));
      RECT pip{x - size, y - size, x + size, y + size};
      FillRect(dc, &pip, brush);
      DeleteObject(brush);
    }
  }
  if (c.show_cars) {
    for (const auto& car : c.cars) {
      if (!car.on) continue;
      const int x = px_of(car.pos.x), y = py_of(car.pos.z);
      if (x < left || x > right || y < top || y > bottom) continue;
      HBRUSH brush = CreateSolidBrush(RGB(255, 190, 90));
      RECT pip{x - 4, y - 3, x + 4, y + 3};
      FillRect(dc, &pip, brush);
      DeleteObject(brush);
    }
  }
  if (c.show_loot) {
    int drawn = 0;
    for (const auto& loot : c.loot) {
      if (!loot.on || drawn >= 400) continue;
      const int x = px_of(loot.pos.x), y = py_of(loot.pos.z);
      if (x < left || x > right || y < top || y > bottom) continue;
      HBRUSH brush = CreateSolidBrush(loot_rarity_color(loot.rarity));
      RECT pip{x - 2, y - 2, x + 2, y + 2};
      FillRect(dc, &pip, brush);
      DeleteObject(brush);
      ++drawn;
    }
  }
  // Everybody the match knows, positioned or not. An unpositioned player is
  // listed as "?" in the corner instead of being silently dropped.
  int plotted = 0, unplaced = 0;
  for (const auto& player : c.lobby) {
    if (player.self) continue;
    if (!player.positioned) {
      ++unplaced;
      continue;
    }
    const int x = px_of(player.pos.x), y = py_of(player.pos.z);
    if (x < left || x > right || y < top || y > bottom) continue;
    const int slot = (player.friend_of_mine && c.friend_colors)
                         ? 6
                         : (player.dead ? 5 : (c.role_colors ? role_slot(player.role) : 4));
    const COLORREF colour = role_slot_color(slot);
    HBRUSH dot = CreateSolidBrush(colour);
    HGDIOBJ old = SelectObject(dc, dot);
    HGDIOBJ pen_old = SelectObject(dc, GetStockObject(NULL_PEN));
    if (slot == 6) {
      POINT tri[3] = {POINT{x, y - 6}, POINT{x + 5, y + 4}, POINT{x - 5, y + 4}};
      Polygon(dc, tri, 3);
    } else if (slot == 5) {
      SelectObject(dc, pen_old);
      HPEN cross = CreatePen(PS_SOLID, 2, colour);
      HGDIOBJ pen_back = SelectObject(dc, cross);
      MoveToEx(dc, x - 4, y - 4, nullptr); LineTo(dc, x + 4, y + 4);
      MoveToEx(dc, x + 4, y - 4, nullptr); LineTo(dc, x - 4, y + 4);
      SelectObject(dc, pen_back);
      DeleteObject(cross);
    } else {
      Ellipse(dc, x - 5, y - 5, x + 5, y + 5);
    }
    SelectObject(dc, old);
    DeleteObject(dot);
    // Name and distance to the right of the marker; the role sits under it when
    // the role label is on.
    SetTextColor(dc, colour);
    int ty = y - 7;
    if (!player.nickname.empty()) {
      TextOutW(dc, x + 8, ty, player.nickname.c_str(),
               static_cast<int>(player.nickname.size()));
      ty += 13;
    } else if (player.role_name[0]) {
      TextOutA(dc, x + 8, ty, player.role_name,
               static_cast<int>(std::strlen(player.role_name)));
      ty += 13;
    }
    char info[64];
    if (player.dist >= 0.0f)
      std::snprintf(info, sizeof(info), "%.0fm%s%s", player.dist,
                    player.armor ? " ARM" : "", player.in_vehicle ? " CAR" : "");
    else
      std::snprintf(info, sizeof(info), "%s", player.role_name);
    TextOutA(dc, x + 8, ty, info, static_cast<int>(std::strlen(info)));
    ++plotted;
  }
  // The owner: a white cross plus the wedge the camera is looking down, so the
  // map answers "where am I pointing" as well as "where is everybody".
  {
    HPEN self_pen = CreatePen(PS_SOLID, 2, RGB(250, 250, 250));
    HGDIOBJ pen_back = SelectObject(dc, self_pen);
    MoveToEx(dc, cx - 7, cy, nullptr); LineTo(dc, cx + 7, cy);
    MoveToEx(dc, cx, cy - 7, nullptr); LineTo(dc, cx, cy + 7);
    const float yaw = std::atan2(c.cam_fwd.x, c.cam_fwd.z);
    const float cone = 34.0f * 0.01745329252f;
    const int reach = static_cast<int>(80.0f * scale * 4.0f) + 40;
    MoveToEx(dc, cx, cy, nullptr);
    LineTo(dc, cx + static_cast<int>(std::sin(yaw - cone) * reach),
           cy - static_cast<int>(std::cos(yaw - cone) * reach));
    MoveToEx(dc, cx, cy, nullptr);
    LineTo(dc, cx + static_cast<int>(std::sin(yaw + cone) * reach),
           cy - static_cast<int>(std::cos(yaw + cone) * reach));
    SelectObject(dc, pen_back);
    DeleteObject(self_pen);
  }
  // Frame text: what this is, at what scale, and how many people it is showing.
  SetTextColor(dc, RGB(214, 218, 230));
  {
    char header[160];
    std::snprintf(header, sizeof(header), "MAP   range %.0f m   %d players on map%s",
                  range, plotted,
                  unplaced ? "  (+ names without a body)" : "");
    TextOutA(dc, left + 10, top + side - 40, header, static_cast<int>(std::strlen(header)));
    // Scale bar: one grid step, labelled. It is the only way to trust a distance
    // on a map that is not the game's own.
    const int bar_px = static_cast<int>(grid_m * scale);
    MoveToEx(dc, left + 10, top + side - 22, nullptr);
    LineTo(dc, left + 10 + bar_px, top + side - 22);
    char bar[32];
    std::snprintf(bar, sizeof(bar), "%.0f m", grid_m);
    TextOutA(dc, left + 14 + bar_px, top + side - 30, bar, static_cast<int>(std::strlen(bar)));
    SetTextColor(dc, RGB(150, 96, 210));
    static const char* const kLegend =
        "robber red  cop blue  citizen green  settler white  teammate green  dead grey  M closes";
    TextOutA(dc, left + 10, top + side - 12, kLegend, static_cast<int>(std::strlen(kLegend)));
  }
  RestoreDC(dc, -1);
}
// ---- friends / team ---------------------------------------------------------
// The nickname is the only per-player string this build gives us, so that is the
// key. Names are stored lowercase and compared case-insensitively; a player
// whose name could not be read is keyed by "#id", which is what the label shows
// anyway, so marking still works.
static std::string ascii_lower(std::string text) {
  for (char& ch : text)
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  return text;
}
static std::string friend_key(const std::wstring& nickname, int id) {
  std::string key;
  if (!nickname.empty()) {
    const int needed = WideCharToMultiByte(CP_UTF8, 0, nickname.c_str(),
                                           static_cast<int>(nickname.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed > 0) {
      key.resize(static_cast<size_t>(needed));
      WideCharToMultiByte(CP_UTF8, 0, nickname.c_str(), static_cast<int>(nickname.size()),
                          key.data(), needed, nullptr, nullptr);
    }
  }
  if (key.empty()) key = "#" + std::to_string(id);
  return ascii_lower(key);
}
static bool is_friend(const Ctx& c, const std::wstring& nickname, int id) {
  if (c.friends.empty() && c.friend_tag.empty()) return false;
  const std::string key = friend_key(nickname, id);
  for (const auto& name : c.friends)
    if (name == key) return true;
  // A clan tag is a weaker key than an exact nickname, so it only applies to a
  // nickname we actually read - never to the "#id" placeholder.
  if (!c.friend_tag.empty() && !key.empty() && key[0] != '#' &&
      key.find(c.friend_tag) != std::string::npos)
    return true;
  return false;
}
// Returns true when the list actually changed, so the caller can persist it.
static bool add_friend(Ctx& c, const std::wstring& nickname, int id) {
  const std::string key = friend_key(nickname, id);
  if (key.empty() || key == "#0") return false;
  for (const auto& name : c.friends)
    if (name == key) return false;
  if (c.friends.size() >= 32) c.friends.erase(c.friends.begin());
  c.friends.push_back(key);
  return true;
}
static bool remove_friend(Ctx& c, const std::wstring& nickname, int id) {
  const std::string key = friend_key(nickname, id);
  for (size_t i = 0; i < c.friends.size(); ++i) {
    if (c.friends[i] != key) continue;
    c.friends.erase(c.friends.begin() + static_cast<long>(i));
    return true;
  }
  return false;
}
// Aim humanization: a locked, perfectly centred snap is the one thing that makes
// an assist obvious. The offset is re-rolled every ~90 ms and the first shot
// after acquiring a target waits out a reaction delay.
static thread_local uint32_t g_aim_seed = 0x9E3779B9u;
static float aim_random_span(float span) {
  g_aim_seed ^= g_aim_seed << 13;
  g_aim_seed ^= g_aim_seed >> 17;
  g_aim_seed ^= g_aim_seed << 5;
  const float unit = static_cast<float>(g_aim_seed & 0xFFFFFFu) / static_cast<float>(0xFFFFFFu);
  return (unit * 2.0f - 1.0f) * span;
}
static std::mutex g_state_mutex;
static std::atomic_bool g_worker_done{false};
static std::atomic<uint32_t> g_overlay_paint_millifps{0};
// How long it takes from the worker publishing a frame to Windows painting it.
// The camera is sampled before the frame is published, so this is exactly the
// age of the pose the boxes are drawn from - and it is what the prediction in
// the worker replaces the old "cam_lead_frames" guess with.
static std::atomic<uint64_t> g_esp_publish_ms{0};
static std::atomic<uint32_t> g_paint_lag_ms{0};
// Boxes whose measured span was not a human height at that distance and were
// replaced by the constant column. Reported every fifteen seconds: a number that
// stays at zero means the rig is producing sane boxes and the "flies into the
// sky" complaint was something else; a number close to the player count means
// the part map is still the problem.
static std::atomic<uint32_t> g_box_rejects{0};
struct DictionaryStats {
  uint32_t count = 0, capacity = 0;
  size_t active_values = 0, class_matches = 0, read_failures = 0;
  bool header_valid = false;
};
// Read only initialized Dictionary slots, enforce the profile bounds, and
// optionally retain values whose object header matches a live class pointer.
// Stats separate raw Dictionary.Count/capacity from valid pointers and the
// expected player class so the owner can see where a small roster originates.
static std::vector<uint64_t> dict_values(Ctx& c, uint64_t dict,
                                         uint64_t expected_value_class = 0,
                                         DictionaryStats* stats = nullptr) {
  if (stats) *stats = {};
  std::vector<uint64_t> out;
  if (!c.mem || !c.off.profile_configured || !nzl::plausible_ptr(dict) ||
      dict > UINT64_MAX - c.off.dict_entries ||
      dict > UINT64_MAX - c.off.dict_count) return out;

  const auto entries = c.mem->ptr(dict + c.off.dict_entries);
  const auto count = c.mem->i32(dict + c.off.dict_count);
  if (!entries || !nzl::plausible_ptr(*entries) || !count || *count < 0 ||
      static_cast<uint32_t>(*count) > c.off.max_dict_entries ||
      *entries > UINT64_MAX - c.off.array_length) return out;

  // Il2CppArray.max_length is size_t in the x64 target; do not accept a
  // four-byte truncated capacity as a valid header.
  const auto capacity = c.mem->ptr(*entries + c.off.array_length);
  if (!capacity || *capacity > c.off.max_dict_entries ||
      static_cast<uint64_t>(*count) > *capacity || c.off.dict_stride == 0 ||
      *entries > UINT64_MAX - c.off.array_data) return out;

  if (stats) {
    stats->header_valid = true;
    stats->count = static_cast<uint32_t>(*count);
    stats->capacity = static_cast<uint32_t>(*capacity);
  }
  const uint64_t array_data = *entries + c.off.array_data;
  // The live population is *count, but the slots it occupies span the array
  // capacity. Scanning only *count slots is why players went missing.
  const int total = static_cast<int>(*capacity);
  for (int base = 0; base < total; base += 24) {
    // Only the snapshot lanes set a deadline; the player path leaves it at zero.
    if (c.snapshot_deadline && GetTickCount64() > c.snapshot_deadline) break;
    const int n = std::min(24, total - base);
    std::vector<NaItem> items;
    std::vector<uint8_t> buffer(static_cast<size_t>(n) * 16, 0);
    items.reserve(static_cast<size_t>(n) * 2);
    bool addresses_ok = true;
    for (int i = 0; i < n; ++i) {
      const uint64_t index = static_cast<uint64_t>(base + i);
      if (index > (UINT64_MAX - array_data) / c.off.dict_stride) {
        addresses_ok = false;
        break;
      }
      const uint64_t entry = array_data + index * c.off.dict_stride;
      if (entry > UINT64_MAX - c.off.dict_hash ||
          entry > UINT64_MAX - c.off.dict_value) {
        addresses_ok = false;
        break;
      }
      items.push_back(NaItem{entry + c.off.dict_hash,
                             static_cast<uint32_t>(i * 16), 4});
      items.push_back(NaItem{entry + c.off.dict_value,
                             static_cast<uint32_t>(i * 16 + 8), 8});
    }
    if (!addresses_ok ||
        !NaBatchRead(c.pid, items.data(), static_cast<uint32_t>(items.size()),
                     buffer.data(), static_cast<uint32_t>(buffer.size()))) {
      if (stats) ++stats->read_failures;
      continue;
    }

    std::vector<uint64_t> values;
    values.reserve(n);
    for (int i = 0; i < n; ++i) {
      int32_t hash = -1;
      uint64_t value = 0;
      std::memcpy(&hash, buffer.data() + static_cast<size_t>(i) * 16, 4);
      std::memcpy(&value, buffer.data() + static_cast<size_t>(i) * 16 + 8, 8);
      if (hash >= 0 && nzl::plausible_ptr(value)) values.push_back(value);
    }
    if (stats) stats->active_values += values.size();
    if (!expected_value_class) {
      out.insert(out.end(), values.begin(), values.end());
      continue;
    }

    if (values.empty()) continue;
    std::vector<NaItem> class_items;
    std::vector<uint8_t> class_buffer(values.size() * sizeof(uint64_t), 0);
    class_items.reserve(values.size());
    for (size_t i = 0; i < values.size(); ++i)
      class_items.push_back(NaItem{values[i], static_cast<uint32_t>(i * 8), 8});
    if (!NaBatchRead(c.pid, class_items.data(),
                     static_cast<uint32_t>(class_items.size()), class_buffer.data(),
                     static_cast<uint32_t>(class_buffer.size()))) {
      if (stats) ++stats->read_failures;
      continue;
    }
    for (size_t i = 0; i < values.size(); ++i) {
      uint64_t klass = 0;
      std::memcpy(&klass, class_buffer.data() + i * sizeof(klass), sizeof(klass));
      if (klass == expected_value_class) out.push_back(values[i]);
    }
  }
  if (stats) stats->class_matches = out.size();
  return out;
}
struct DictIntEntry { int32_t key = 0; uint64_t value = 0; };
// Read the int-keyed slot dictionary without losing the Entry.key/value pairing.
// This uses the same profile-bounded Dictionary layout as the player snapshot.
static std::vector<DictIntEntry> dict_int_entries(Ctx& c, uint64_t dict) {
  std::vector<DictIntEntry> out;
  if (!c.mem || !c.off.profile_configured || !nzl::plausible_ptr(dict) ||
      dict > UINT64_MAX - c.off.dict_entries ||
      dict > UINT64_MAX - c.off.dict_count) return out;

  auto entries = c.mem->ptr(dict + c.off.dict_entries);
  auto count = c.mem->i32(dict + c.off.dict_count);
  if (!entries || !nzl::plausible_ptr(*entries) || !count || *count < 0 ||
      static_cast<uint32_t>(*count) > c.off.max_dict_entries ||
      *entries > UINT64_MAX - c.off.array_length) return out;
  auto capacity = c.mem->ptr(*entries + c.off.array_length);
  if (!capacity || *capacity > c.off.max_dict_entries ||
      static_cast<uint64_t>(*count) > *capacity || !c.off.dict_stride ||
      *entries > UINT64_MAX - c.off.array_data) return out;

  const uint64_t array_data = *entries + c.off.array_data;
  // Same Count-vs-capacity rule as dict_values: the int-keyed slot dictionary
  // that carries nicknames keeps its live entries anywhere inside the entries
  // array, so scanning *count slots loses the slots that sit past it.
  const int span = static_cast<int>(*capacity);
  // Keep 3 fields per dictionary entry within NaBatchRead's 64-item limit.
  for (int base = 0; base < span; base += 21) {
    const int n = std::min(21, span - base);
    std::vector<NaItem> items;
    std::vector<uint8_t> buffer(static_cast<size_t>(n) * 16, 0);
    items.reserve(static_cast<size_t>(n) * 3);
    bool addresses_ok = true;
    for (int i = 0; i < n; ++i) {
      const uint64_t index = static_cast<uint64_t>(base + i);
      if (index > (UINT64_MAX - array_data) / c.off.dict_stride) {
        addresses_ok = false;
        break;
      }
      const uint64_t entry = array_data + index * c.off.dict_stride;
      if (entry > UINT64_MAX - c.off.dict_hash ||
          entry > UINT64_MAX - c.off.dict_key ||
          entry > UINT64_MAX - c.off.dict_value) {
        addresses_ok = false;
        break;
      }
      items.push_back(NaItem{entry + c.off.dict_hash,
                             static_cast<uint32_t>(i * 16), 4});
      items.push_back(NaItem{entry + c.off.dict_key,
                             static_cast<uint32_t>(i * 16 + 4), 4});
      items.push_back(NaItem{entry + c.off.dict_value,
                             static_cast<uint32_t>(i * 16 + 8), 8});
    }
    if (!addresses_ok ||
        !NaBatchRead(c.pid, items.data(), static_cast<uint32_t>(items.size()),
                     buffer.data(), static_cast<uint32_t>(buffer.size())))
      continue;

    for (int i = 0; i < n; ++i) {
      int32_t hash = -1, key = 0;
      uint64_t value = 0;
      const uint8_t* row = buffer.data() + static_cast<size_t>(i) * 16;
      std::memcpy(&hash, row, sizeof(hash));
      std::memcpy(&key, row + 4, sizeof(key));
      std::memcpy(&value, row + 8, sizeof(value));
      if (hash >= 0 && nzl::plausible_ptr(value)) out.push_back({key, value});
    }
  }
  return out;
}
struct BatchField { uint64_t address = 0; uint32_t size = 0; };
// The nickname chain is six gates deep and used to fail completely silently,
// which is why "нет имён" survived four reports: a wrong slot offset and an
// empty store looked identical. Every exit names itself now.
enum class NameStage {
  Disabled, BattleModel, Slots, Dictionary, Entries, SlotClass, SlotData,
  DataClass, EntityId, IdMismatch, Nickname, Ok
};
static const char* name_stage_text(NameStage stage) {
  switch (stage) {
    case NameStage::Ok: return "OK";
    case NameStage::BattleModel: return "battle-model-gate";
    case NameStage::Slots: return "character-slots-gate";
    case NameStage::Dictionary: return "slot-dictionary-gate";
    case NameStage::Entries: return "slot-dictionary-empty";
    case NameStage::SlotClass: return "slot-class-gate";
    case NameStage::SlotData: return "slot-data-gate";
    case NameStage::DataClass: return "slot-data-class-gate";
    case NameStage::EntityId: return "entity-id-gate";
    case NameStage::IdMismatch: return "entity-id-mismatch";
    case NameStage::Nickname: return "nickname-object-gate";
    default: return "offsets-unconfigured";
  }
}
struct PlayerCacheEntry {
  uint64_t character = 0, transform = 0, private_model = 0, armor_prim = 0, role_prim = 0;
  uint64_t hp_value_addr = 0, hp_max_addr = 0, armor_value_addr = 0, role_index_addr = 0;
  uint64_t role_desc = 0;  // description object: the only place strings live
  uint64_t item_desc = 0;  // InventoryItemDescription of the item in hands
  uint64_t shot_desc = 0;  // PublicData.ShotWeapon: the gun last fired
  nzl::Vec3f pos{}; int32_t id = 0, hp = -1, maxhp = 0, role = -2; bool dead = false, armor = false;
  int32_t role_raw = -1;  // the unvalidated integer behind role, for reporting
  // The game's own role id ("robber", "hubber", ...) read off
  // PlayerRoleDescription+0x10. The enum index is not trusted for the label:
  // the id is the string the game itself shows.
  char role_name[16] = {};
  bool crouching = false;   // CommonData.IsCrouching, so the box can follow
  uint8_t role_text_state = 0;  // 0 = not scanned, 1 = scanned, 2 = hit
  int32_t role_text = -2;
  std::wstring weapon;          // what the ItemInHandsModel says, if anything
  uint8_t weapon_state = 0;
  uint8_t weapon_attempts = 0;
  ULONGLONG weapon_seen_at = 0;  // last read that actually named a weapon
  bool in_vehicle = false;      // InVehicleModel child present
  uint8_t in_vehicle_state = 0;  // 0 = not read yet, 1 = read
  uint8_t dead_flags = 0;  // raw char_is_dead byte; a flags mask, not a boolean
  std::wstring nickname;
  // 0 none, 1 documented slot chain, 2 character-model scan, 3 description hint,
  // 4 dropped because another player carried the exact same string
  uint8_t nick_source = 0;
  uint8_t name_scan_state = 0;    // 0 = not scanned, 1 = scanned, 2 = found
  uint8_t name_scan_attempts = 0;
  // Real skeleton: world-space joints of the character's Transform hierarchy,
  // built by forward kinematics from the native view. Empty until the hierarchy
  // could be read.
  std::vector<nzl::Vec3f> rig_world;
  std::vector<int16_t> rig_parent;
  int16_t rig_head = -1;
  // Chest and pelvis are not named in the native hierarchy: they are the joints
  // on the spine that sit at the right height of this body. Derived once per rig
  // so the aim can use bones instead of box fractions.
  int16_t rig_chest = -1, rig_pelvis = -1;
  // Joint index per body part, -1 where this body's rig did not classify. Filled
  // once per rig refresh by classify_rig_parts().
  int16_t rig_part[kAimPartCount];
  // Vertical span of the resolved rig. Its length does not depend on whether the
  // bones are in world space or relative to the character, so it is the one
  // trustworthy measurement of how tall that model actually is.
  float rig_y_min = 0.0f, rig_y_max = 0.0f;
  uint8_t rig_state = 0;   // 0 not read, 1 read, 2 failed
  nzl::SkeletonSnapshot skeleton;
  nzl::SkeletonReadStage skeleton_stage = nzl::SkeletonReadStage::ProfileDisabled;
  bool skeleton_valid = false;
};
struct PlayerCache {
  std::vector<PlayerCacheEntry> entries;
  size_t transform_repoints = 0, transform_refresh_failures = 0;
  NameStage name_stage = NameStage::Disabled;
  size_t duplicate_names = 0;        // names dropped because several players shared them
  size_t name_class_misses = 0;      // slot data objects whose class name differed
  uint64_t name_slots_root = 0;      // resolved ClientCharacterSlotsModel route
  uint32_t name_slots_offset = 0, name_dict_offset = 0;
  uint32_t dictionary_count = 0, dictionary_capacity = 0;
  size_t dictionary_active_values = 0, dictionary_read_failures = 0;
  bool dictionary_header_valid = false;
  size_t skeleton_attempted = 0, skeleton_model_matches = 0;
  size_t skeleton_description_matches = 0, skeleton_valid = 0;
  int32_t skeleton_bone_count = 0, skeleton_head1_index = -1;
  nzl::SkeletonReadStage skeleton_last_stage = nzl::SkeletonReadStage::ProfileDisabled;
  // Description objects are shared between players and never change, so the
  // role / item id is decoded once per pointer instead of once per player per
  // pass. Bounded: a match cannot invent more than a few hundred of them.
  std::unordered_map<uint64_t, int32_t> role_by_description;
  std::unordered_map<uint64_t, std::wstring> item_by_description;
  // The lobby as the game's own slot dictionary sees it: entity id, nickname and
  // clan tag for every player in the match, not only the replicated bodies.
  struct LobbySlot {
    int32_t id = 0;
    std::wstring nickname;
    std::wstring clan;
  };
  std::vector<LobbySlot> lobby_slots;
  // The owner's own clan tag, read from his own slot, and every entity id that
  // shares it. The game knows who is in the clan; guessing from a box colour or
  // a name list never could.
  std::wstring own_clan;
  std::unordered_set<int32_t> teammates;
  ULONGLONG last_roster_check = 0, last_record_refresh = 0, last_meta_refresh = 0;
  ULONGLONG last_weapon_refresh = 0;
  ULONGLONG last_rig_refresh = 0;
  ULONGLONG last_nickname_refresh = 0, last_skeleton_refresh = 0, last_name_scan = 0;
};
// Read up to 64 independent fields per driver command, preserving one
// output slot per request. Player pointer chains are refreshed separately
// from the per-frame position batch below.
static std::vector<uint64_t> batch_read_fields(uint32_t pid, const std::vector<BatchField>& fields) {
  std::vector<uint64_t> values(fields.size(), 0);
  for (size_t base = 0; base < fields.size(); base += 64) {
    uint32_t n = (uint32_t)std::min<size_t>(64, fields.size() - base);
    std::vector<NaItem> items; items.reserve(n);
    std::vector<uint8_t> buf((size_t)n * 8, 0);
    // Round 27 root cause: the driver validates EVERY item before copying and
    // na_batch_item_ok rejects a zero-size item outright. The old code sent a
    // {address=0, size=0} placeholder for any null pointer (e.g. a remote
    // player's PrivateData, which the server never replicates), so ONE null made
    // the driver reject the WHOLE batch and every field came back zero - that is
    // the [perf] core=0 / role=-2 / veh=0 the owner saw while the probe, reading
    // each field directly, resolved the same players. Skip invalid fields instead
    // of sending them; their output slot stays zero and the rest of the batch
    // survives. The buffer offset (i*8) is kept so the layout is unchanged.
    for (uint32_t i = 0; i < n; ++i) {
      const auto& f = fields[base + i];
      if (!f.address || !f.size) continue;
      items.push_back(NaItem{f.address, i * 8, f.size});
    }
    if (items.empty()) continue;
    if (!NaBatchRead(pid, items.data(), static_cast<uint32_t>(items.size()),
                     buf.data(), n * 8))
      continue;
    for (uint32_t i = 0; i < n; ++i) std::memcpy(&values[base + i], buf.data() + i * 8, 8);
  }
  return values;
}
// Optional position reader. All field members come from the selected profile;
// the current profile leaves loot XYZ unknown and keeps this path disabled.
static void fill_positions(Ctx& c, const std::vector<uint64_t>& objs,
                           uint32_t transform_offset, uint32_t x_offset,
                           uint32_t y_offset, uint32_t z_offset,
                           std::vector<nzl::Vec3f>& positions) {
  const size_t count = objs.size();
  positions.assign(count, {});
  std::vector<uint64_t> transforms(count, 0);
  for (size_t base = 0; base < count; base += 32) {
    const uint32_t n = static_cast<uint32_t>(std::min<size_t>(32, count - base));
    std::vector<NaItem> items;
    std::vector<uint8_t> buffer(static_cast<size_t>(n) * 8, 0);
    items.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t object = objs[base + i];
      const bool valid = nzl::plausible_ptr(object) &&
                         object <= UINT64_MAX - transform_offset;
      items.push_back(NaItem{valid ? object + transform_offset : 0,
                             i * 8, valid ? 8u : 0u});
    }
    if (!NaBatchRead(c.pid, items.data(), n, buffer.data(),
                     static_cast<uint32_t>(buffer.size()))) continue;
    for (uint32_t i = 0; i < n; ++i)
      std::memcpy(&transforms[base + i], buffer.data() + i * 8, 8);
  }

  for (size_t base = 0; base < count; base += 21) {
    const uint32_t n = static_cast<uint32_t>(std::min<size_t>(21, count - base));
    std::vector<NaItem> items;
    std::vector<uint8_t> buffer(static_cast<size_t>(n) * 12, 0);
    items.reserve(static_cast<size_t>(n) * 3);
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t transform = transforms[base + i];
      const uint32_t offsets[] = {x_offset, y_offset, z_offset};
      for (uint32_t axis = 0; axis < 3; ++axis) {
        const bool valid = nzl::plausible_ptr(transform) &&
                           transform <= UINT64_MAX - offsets[axis];
        items.push_back(NaItem{valid ? transform + offsets[axis] : 0,
                               i * 12 + axis * 4, valid ? 4u : 0u});
      }
    }
    if (!NaBatchRead(c.pid, items.data(), static_cast<uint32_t>(items.size()),
                     buffer.data(), static_cast<uint32_t>(buffer.size()))) continue;
    for (uint32_t i = 0; i < n; ++i) {
      float xyz[3]{};
      std::memcpy(xyz, buffer.data() + static_cast<size_t>(i) * 12, 12);
      positions[base + i] = {xyz[0], xyz[1], xyz[2]};
    }
  }
}
static bool same_roster(const PlayerCache& cache, const std::vector<uint64_t>& chars) {
  if (cache.entries.size() != chars.size()) return false;
  for (size_t i = 0; i < chars.size(); ++i) if (cache.entries[i].character != chars[i]) return false;
  return true;
}
static bool refresh_player_records(Ctx& c, PlayerCache& cache) {
  const size_t n = cache.entries.size();
  struct RecordIndices {
    int id = -1, transform = -1, dead = -1;
    int private_model = -1, armor_primitive = -1, role_primitive = -1;
  };
  std::vector<RecordIndices> indices(n);
  std::vector<BatchField> fields;
  auto add_pointer_field = [&](uint64_t base, uint32_t offset, uint32_t size,
                               int& index) {
    if (!nzl::plausible_ptr(base) || base > UINT64_MAX - offset) return;
    index = static_cast<int>(fields.size());
    fields.push_back({base + offset, size});
  };
  const bool read_private_model = c.off.hp_chain;
  for (size_t i = 0; i < n; ++i) {
    auto& e = cache.entries[i];
    add_pointer_field(e.character, c.off.char_id, 4, indices[i].id);
    add_pointer_field(e.character, c.off.char_transform, 8, indices[i].transform);
    add_pointer_field(e.character, c.off.char_is_dead, 1, indices[i].dead);
    if (read_private_model)
      add_pointer_field(e.character, c.off.character_private_model, 8,
                        indices[i].private_model);
    if (c.off.armor_chain)
      add_pointer_field(e.character, c.off.armor_primitive, 8,
                        indices[i].armor_primitive);
    if (c.off.role_chain)
      add_pointer_field(e.character, c.off.role_primitive, 8,
                        indices[i].role_primitive);
    e.hp_value_addr = e.hp_max_addr = e.armor_value_addr = e.role_index_addr = 0;
    // Health is reset every pass: a remote's health is server-sided, so -1 is the
    // honest answer there. Role and armour are not reset here - both are constant
    // for a match, and the pass that reads them comes back empty now and then.
    // Wiping them is what made every second [core] line print role=-2 and painted
    // the radar blips "unknown"; the id check below clears them for a new body.
    e.hp = -1; e.maxhp = 0;
  }
  auto record_values = batch_read_fields(c.pid, fields);
  auto field_value = [&](int index) -> uint64_t {
    return index >= 0 && static_cast<size_t>(index) < record_values.size()
               ? record_values[static_cast<size_t>(index)]
               : 0;
  };
  for (size_t i = 0; i < n; ++i) {
    auto& e = cache.entries[i];
    const int32_t id = static_cast<int32_t>(static_cast<uint32_t>(field_value(indices[i].id)));
    if (e.id != id) {
      // A different body in the same cache slot: nothing about the old one is
      // valid any more, role and armour included.
      e.nickname.clear();
      e.role = -2;
      e.role_name[0] = 0;
      e.armor = false;
      e.weapon.clear();
      e.weapon_seen_at = 0;
    }
    e.id = id;
    e.transform = field_value(indices[i].transform);
    // The byte at char_is_dead is a flags mask (live values 0x20/0x40/0x80/
    // 0xA0/0xC0/0xE0), not a boolean. Reading it as one marked nearly every
    // living player dead, and the "hide dead" filter then removed the players
    // this ESP exists for. Kept for diagnostics only until a real death signal
    // is validated.
    e.dead_flags = static_cast<uint8_t>(field_value(indices[i].dead) & 0xFF);
    e.private_model = field_value(indices[i].private_model);
    e.armor_prim = field_value(indices[i].armor_primitive);
    e.role_prim = field_value(indices[i].role_primitive);
  }

  // The nested HP/armor/role chains run whenever the whole path is configured;
  // every value that comes back is range-checked before it is shown, so a wrong
  // SDK offset yields nothing instead of a fake purple bar. Role is read even
  // when the role label is off, because the box colour depends on it.
  fields.clear();
  std::vector<int> hp_model_i(n, -1), armor_data_i(n, -1), role_data_i(n, -1);
  for (size_t i = 0; i < n; ++i) {
    const auto& e = cache.entries[i];
    if (c.off.hp_chain)
      add_pointer_field(e.private_model, c.off.health_model, 8, hp_model_i[i]);
    if (c.off.armor_chain)
      add_pointer_field(e.armor_prim, c.off.primitive_data, 8, armor_data_i[i]);
    if (c.off.role_chain)
      add_pointer_field(e.role_prim, c.off.primitive_data, 8, role_data_i[i]);
  }
  const auto first_chain_values = batch_read_fields(c.pid, fields);
  auto first_value = [&](int index) -> uint64_t {
    return index >= 0 && static_cast<size_t>(index) < first_chain_values.size()
               ? first_chain_values[static_cast<size_t>(index)]
               : 0;
  };
  std::vector<uint64_t> hp_model(n), armor_data(n), role_data(n);
  for (size_t i = 0; i < n; ++i) {
    hp_model[i] = first_value(hp_model_i[i]);
    armor_data[i] = first_value(armor_data_i[i]);
    role_data[i] = first_value(role_data_i[i]);
  }

  fields.clear();
  std::vector<int> hp_data_i(n, -1), role_desc_i(n, -1);
  for (size_t i = 0; i < n; ++i) {
    if (c.off.hp_chain && nzl::plausible_ptr(hp_model[i])) {
      add_pointer_field(hp_model[i], c.off.health_data, 8, hp_data_i[i]);
      if (hp_model[i] <= UINT64_MAX - c.off.health_max_value)
        cache.entries[i].hp_max_addr = hp_model[i] + c.off.health_max_value;
    }
    if (c.off.armor_chain && nzl::plausible_ptr(armor_data[i]) &&
        armor_data[i] <= UINT64_MAX - c.off.primitive_value)
      cache.entries[i].armor_value_addr = armor_data[i] + c.off.primitive_value;
    if (c.off.role_chain)
      add_pointer_field(role_data[i], c.off.role_description, 8, role_desc_i[i]);
  }
  const auto second_chain_values = batch_read_fields(c.pid, fields);
  auto second_value = [&](int index) -> uint64_t {
    return index >= 0 && static_cast<size_t>(index) < second_chain_values.size()
               ? second_chain_values[static_cast<size_t>(index)]
               : 0;
  };
  for (size_t i = 0; i < n; ++i) {
    const uint64_t health_data = second_value(hp_data_i[i]);
    const uint64_t role_description = second_value(role_desc_i[i]);
    if (c.off.hp_chain && nzl::plausible_ptr(health_data) &&
        health_data <= UINT64_MAX - c.off.health_value)
      cache.entries[i].hp_value_addr = health_data + c.off.health_value;
    if (c.off.role_chain && nzl::plausible_ptr(role_description)) {
      cache.entries[i].role_desc = role_description;
      if (role_description <= UINT64_MAX - c.off.role_index)
        cache.entries[i].role_index_addr = role_description + c.off.role_index;
    }
  }
  return true;
}
// Reading DoTransform through a pointer that was cached up to three seconds
// ago is what makes boxes sit where a player used to be and then snap: the
// game repoints Transform when objects are pooled or a character re-enters the
// world. Refresh the pointer in the same frame that it is used, in one extra
// batch command, so a position is never read through a stale pointer.
static void refresh_transform_pointers(Ctx& c, PlayerCache& cache) {
  const size_t count = cache.entries.size();
  if (count == 0 || c.off.char_transform == 0) return;
  constexpr size_t kPointerChunk = 60;
  for (size_t base = 0; base < count; base += kPointerChunk) {
    const uint32_t n = static_cast<uint32_t>(
        std::min(kPointerChunk, count - base));
    std::vector<NaItem> items;
    items.reserve(n);
    std::vector<uint8_t> buffer(static_cast<size_t>(n) * 8, 0);
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t character = cache.entries[base + i].character;
      const bool valid = nzl::plausible_ptr(character) &&
                         character <= UINT64_MAX - c.off.char_transform;
      items.push_back(NaItem{valid ? character + c.off.char_transform : 0,
                             i * 8, valid ? 8u : 0u});
    }
    if (!NaBatchRead(c.pid, items.data(), static_cast<uint32_t>(items.size()),
                     buffer.data(), static_cast<uint32_t>(buffer.size()))) {
      ++cache.transform_refresh_failures;
      continue;
    }
    for (uint32_t i = 0; i < n; ++i) {
      uint64_t transform = 0;
      std::memcpy(&transform, buffer.data() + static_cast<size_t>(i) * 8, 8);
      if (!nzl::plausible_ptr(transform)) continue;
      auto& entry = cache.entries[base + i];
      if (entry.transform && entry.transform != transform)
        ++cache.transform_repoints;
      entry.transform = transform;
    }
  }
}
// A raw il2cpp System.String: klass at +0, length at +0x10, UTF-16 at +0x14.
// read_string_data() above expects the game's StringData wrapper; this one takes
// the string object itself, which is what a plain field scan finds.
static std::optional<std::wstring> read_system_string(
    const nzl::IMemory& memory, uint64_t string_object, const nzl::Offsets& offsets,
    uint32_t max_units = 48) {
  constexpr uint32_t kLengthOffset = 0x10, kCharsOffset = 0x14;
  if (!nzl::plausible_ptr(string_object)) return std::nullopt;
  if (!object_klass_name_is(memory, string_object, offsets.il2cpp_class_name, "String"))
    return std::nullopt;
  auto length = memory.i32(string_object + kLengthOffset);
  if (!length || *length <= 0 || static_cast<uint32_t>(*length) > max_units)
    return std::nullopt;
  uint16_t buffer[64]{};
  const size_t units = static_cast<size_t>(*length);
  if (!memory.read(string_object + kCharsOffset, buffer, units * sizeof(uint16_t)))
    return std::nullopt;
  std::wstring text;
  text.reserve(units);
  for (size_t i = 0; i < units; ++i) {
    const uint16_t ch = buffer[i];
    if (!ch) break;
    text.push_back(ch < 0x20 || ch > 0x7e ? L'?' : static_cast<wchar_t>(ch));
  }
  return text;
}
// The role enum chain reads nothing usable, but the description object carries
// strings. One keyword hit is enough to colour a box: ROBBER RUN spells the role
// out in its own data somewhere, we just have to find which field holds it.
static int32_t role_from_text(const std::wstring& raw) {
  std::wstring text;
  text.reserve(raw.size());
  for (wchar_t ch : raw)
    text.push_back(ch >= L'A' && ch <= L'Z' ? static_cast<wchar_t>(ch - L'A' + L'a') : ch);
  struct Keyword { const wchar_t* word; int32_t role; };
  static const Keyword kKeywords[] = {
      {L"robber", kRoleRobber},   {L"police", kRoleCop},   {L"cop", kRoleCop},
      {L"citizen", kRoleCitizen}, {L"prisoner", kRolePrisoner},
      {L"settler", kRoleSettler}, {L"hubber", kRoleHubber},
      {L"clan_battle_member", kRoleClan},
  };
  for (const auto& keyword : kKeywords)
    if (text.find(keyword.word) != std::wstring::npos) return keyword.role;
  return -2;
}
// Scan the description object's first 0x60 bytes for System.String fields and
// take the first one that names a role. Once per character, result cached.
// Nicknames are the other thing the slot chain refuses to hand over. A string
// field that looks like a nickname - 3..20 word characters - is better than the
// "#26195" placeholder the owner keeps seeing.
static bool looks_like_nickname(const std::wstring& text) {
  if (text.size() < 3 || text.size() > 20) return false;
  bool has_letter = false;
  for (wchar_t ch : text) {
    const bool letter = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
    const bool digit = ch >= L'0' && ch <= L'9';
    if (letter) has_letter = true;
    if (!letter && !digit && ch != L'_' && ch != L'-' && ch != L'.') return false;
  }
  return has_letter;
}
// The slot dictionary is not the only place a nickname lives: the character
// model itself keeps a copy as a System.String inside one of its child models -
// the owner's dump shows "uwu" (his own name) and "turd" that way, twice each,
// which is how they are told apart from the paths, sprite names and class names
// the same models also carry. The scan is latched: 30 window reads per character
// once, never again unless it found nothing.
static bool nickname_candidate_ok(const std::wstring& text) {
  if (!looks_like_nickname(text)) return false;
  for (wchar_t ch : text)
    if (ch == L'.' || ch == L'/' || ch == L'\\' || ch == L':' || ch == L' ') return false;
  char narrow[32]{};
  size_t written = 0;
  for (wchar_t ch : text) {
    if (written + 1 >= sizeof(narrow)) break;
    narrow[written++] = static_cast<char>(ch < 128 ? ch : '?');
  }
  narrow[written] = 0;
  static const char* const blocked[] = {"empty",  "default",     "car",       "window",
                                         "charset", "utf-8",      "available", "unavailable",
                                         "icon_hold", "home_2",   "null",      "none"};
  for (const char* word : blocked)
    if (std::strcmp(narrow, word) == 0) return false;
  return true;
}
static void scan_nickname_from_models(Ctx& c, PlayerCacheEntry& e) {
  if (!c.mem || !nzl::plausible_ptr(e.character)) return;
  struct Hit { std::wstring text; uint32_t rank; int count; };
  std::vector<Hit> hits;
  std::vector<uint8_t> window(0x100);
  for (uint32_t child_field = 0x10; child_field < 0x200; child_field += 8) {
    if (e.character > UINT64_MAX - child_field) break;
    const auto child = c.mem->ptr(e.character + child_field);
    if (!child || !nzl::plausible_ptr(*child)) continue;
    if (*child > UINT64_MAX - 0x10 - window.size()) continue;
    if (!c.mem->read(*child + 0x10, window.data(), window.size())) continue;
    for (uint32_t field = 0; field + 8 <= window.size(); field += 8) {
      uint64_t pointer = 0;
      std::memcpy(&pointer, window.data() + field, sizeof(pointer));
      if (!nzl::plausible_ptr(pointer)) continue;
      const auto text = read_system_string(*c.mem, pointer, c.off);
      if (!text || !nickname_candidate_ok(*text)) continue;
      const uint32_t rank = child_field + field;
      bool merged = false;
      for (auto& hit : hits) {
        if (hit.text != *text) continue;
        ++hit.count;
        hit.rank = std::min(hit.rank, rank);
        merged = true;
        break;
      }
      if (!merged) hits.push_back(Hit{*text, rank, 1});
    }
  }
  if (hits.empty()) return;
  // Most copies first, then the lowest offset: the nickname is duplicated in the
  // model, while a sprite path or a prefab id appears once.
  const Hit* best = nullptr;
  for (const auto& hit : hits) {
    if (!best || hit.count > best->count ||
        (hit.count == best->count && hit.rank < best->rank))
      best = &hit;
  }
  if (!best) return;
  if (best->count < 2 && hits.size() > 1) return;  // ambiguous, keep waiting
  e.nickname = best->text;
  e.nick_source = 2;
  e.name_scan_state = 2;
}
// ItemInHandsModel hangs off BattleCharacterModel at +0x170 in the owner's build
// and carries the held item's strings. Confirmed for four characters in the
// 2026-11-28 dump; the class name is checked before a single field is read, so a
// moved offset costs nothing.
static constexpr uint32_t kItemInHandsOffset = 0x170;
static constexpr uint32_t kWeaponModelOffset = 0x150;
static bool weapon_text_ok(const std::wstring& text) {
  if (text.size() < 3 || text.size() > 20) return false;
  bool alphabetic = false;
  for (wchar_t ch : text) {
    const bool letter = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
    if (letter) alphabetic = true;
    const bool digit = ch >= L'0' && ch <= L'9';
    if (!letter && !digit && ch != L'_') return false;
    // Item ids in this build are lower case snake_case ("lockpick_1",
    // "metal_detector_1"). The 2026-11-29 log shows what else lives next to
    // them in the model: "ProgressReload", "whiteys", "isUnlocking" - engine
    // property and event names picked up because the scan walks every child.
    // A capital letter is the cheap, safe separator: no real item id has one.
    if (ch >= L'A' && ch <= L'Z') return false;
  }
  if (!alphabetic) return false;
  static const wchar_t* const kEngineWords[] = {
      L"ready",  L"reload", L"unlock",  L"locked", L"cancel", L"interact",
      L"progress", L"state", L"visible", L"set_",  L"get_",   L"text",
      L"anim",   L"icon",   L"sprite",  L"prefab", L"audio",  L"sound",
      L"label",  L"button", L"toggle"};
  for (const wchar_t* word : kEngineWords) {
    if (text.find(word) != std::wstring::npos) return false;
  }
  return true;
}
// The second, equally deterministic item chain, straight out of probe run 33:
//   BattleCharacterModel +0x170 -> ItemInHandsModel
//   ItemInHandsModel      +0x10 -> EquipItemModel     (+0x50 is the other hand)
//   EquipItemModel        +0x30 -> ReferenceData`1    (the description wrapper)
//   ReferenceData`1       +0x18 -> *InventoryItemDescription
// The replicated CommonData+0xB8 wrapper IS this ReferenceData object: both routes
// must agree, which is what makes an empty label diagnosable - if the game says
// armed and this chain has no value, the value offset is wrong, not the player.
struct ItemChain {
  uint64_t hands = 0, equip = 0, wrapper = 0, description = 0;
};
static ItemChain item_chain_of(Ctx& c, uint64_t character) {
  ItemChain chain;
  const uint32_t hands_offset = c.off.char_item_in_hands ? c.off.char_item_in_hands
                                                         : kItemInHandsOffset;
  if (!c.mem || !nzl::plausible_ptr(character) ||
      character > UINT64_MAX - hands_offset)
    return chain;
  const auto hands = c.mem->ptr(character + hands_offset);
  if (!hands || !nzl::plausible_ptr(*hands)) return chain;
  chain.hands = *hands;
  const uint32_t slots[] = {0x10, 0x50};
  for (uint32_t slot : slots) {
    if (chain.hands > UINT64_MAX - slot) continue;
    const auto equip = c.mem->ptr(chain.hands + slot);
    if (!equip || !nzl::plausible_ptr(*equip) || *equip > UINT64_MAX - 0x30) continue;
    const auto wrapper = c.mem->ptr(*equip + 0x30);
    if (!wrapper || !nzl::plausible_ptr(*wrapper) || *wrapper > UINT64_MAX - 0x18)
      continue;
    if (!chain.equip) {
      chain.equip = *equip;
      chain.wrapper = *wrapper;
    }
    const auto value = c.mem->ptr(*wrapper + 0x18);
    if (!value || !nzl::plausible_ptr(*value)) continue;
    chain.equip = *equip;
    chain.wrapper = *wrapper;
    chain.description = *value;
    break;
  }
  return chain;
}
// The weapon's own description chain. Round 27 re-measured it on the updated
// build (owner probe 2026-12-04, [deep]/[deep2]):
//   BattleCharacterModel +0x150 -> WeaponModel
//   WeaponModel         +0x30  -> ReferenceData`1   (was +0x90 before the update;
//                                 +0x90 now holds an EquipItemModel, not the
//                                 description wrapper, which is why every weapon
//                                 label came back empty)
//   ReferenceData`1     +0x18  -> *Description
//   *Description        +0x10  -> System.String id, e.g. "dp9_m1"
// The same ReferenceData object is the replicated CommonData+0xB8 ItemInHands,
// so this model route and refresh_core_stats agree by construction.
static bool weapon_id_from(Ctx& c, uint64_t character, std::wstring& out) {
  out.clear();
  if (!c.mem || !c.off.profile_configured || !nzl::plausible_ptr(character))
    return false;
  auto field = [&](uint64_t base, uint32_t offset) -> uint64_t {
    if (!nzl::plausible_ptr(base) || base > UINT64_MAX - offset) return 0;
    const auto value = c.mem->ptr(base + offset);
    return value && nzl::plausible_ptr(*value) ? *value : 0;
  };
  auto is_weapon_model = [&](uint64_t object) {
    return object != 0 &&
           object_klass_name_is(*c.mem, object, c.off.il2cpp_class_name,
                                "WeaponModel", &c.class_name_cache);
  };
  auto id_from_description = [&](uint64_t description) -> bool {
    const uint64_t string_object = field(description, 0x10);
    if (!string_object) return false;
    const auto text = read_system_string(*c.mem, string_object, c.off, 40);
    if (!text || !weapon_text_ok(*text)) return false;
    out = *text;
    return true;
  };
  uint64_t model = field(character, c.off.char_weapon);
  if (!is_weapon_model(model)) {
    const uint64_t animation = field(character, 0x130);
    model = animation ? field(animation, 0x38) : 0;
    if (!is_weapon_model(model)) {
      // WeaponModel is not there: fall back on the hands chain before giving up.
      const ItemChain chain = item_chain_of(c, character);
      return chain.description && id_from_description(chain.description);
    }
  }
  // +0x30 is the measured reference offset on build 148396544; +0x90 is kept as
  // a legacy fallback for the pre-update layout, tried only when +0x30 yields no
  // description so a future move back does not silence the label.
  for (uint32_t ref_offset : {0x30u, 0x90u}) {
    const uint64_t reference = field(model, ref_offset);
    if (!reference) continue;
    const uint64_t description = field(reference, 0x18);
    if (description && id_from_description(description)) return true;
  }
  return false;
}
// One driver call for a whole object. The overlay used to issue one NaRead per
// field, and that is what made the weapon scan cost ~90 ms per character: two
// model roots, thirty children, thirty fields - nearly two thousand single
// reads for data that sits in a few contiguous hundred bytes.
static bool read_block(Ctx& c, uint64_t addr, void* out, uint32_t size) {
  if (!c.pid || !addr || !out || size == 0 || size > 0x1000) return false;
  NaItem item{addr, 0, size};
  return NaBatchRead(c.pid, &item, 1, out, size) != 0;
}
static void refresh_weapon_in_hands(Ctx& c, PlayerCache& cache) {
  // The gate used to be nickname_offsets_configured, which has nothing to do
  // with the weapon models: if any one of the five nickname slot offsets was
  // missing, the whole weapon and role-name pass returned here without a word -
  // the ESP showed empty hands and the log explained nothing. This scan needs the
  // profile and the Il2Cpp class-name offset, nothing else.
  if (!c.mem || !c.off.profile_configured || !c.off.il2cpp_class_name) {
    static bool reported = false;
    if (!reported) {
      reported = true;
      log_line("[weapon] scan disabled: mem=%d profile=%d class_name=0x%X\n",
               c.mem ? 1 : 0, c.off.profile_configured ? 1 : 0, c.off.il2cpp_class_name);
    }
    return;
  }
  // This is the single most expensive scan in the overlay: two model roots, up
  // to thirty children each, thirty fields per child - a couple of thousand
  // driver reads per player. Walking the whole lobby in one pass is what made
  // the metadata pass average 88..107 ms on 2026-11-29 and the ESP stutter.
  // Three players per pass is enough: a lobby fills in within a second, and
  // whoever is left is picked up on the next beat.
  int budget = 5;
  static uint64_t diag_players = 0, diag_roots = 0, diag_found = 0;
  static ULONGLONG diag_last = 0;
  for (auto& e : cache.entries) {
    if (e.weapon_state || !nzl::plausible_ptr(e.character)) continue;
    if (budget-- <= 0) break;
    e.weapon_state = 1;
    ++diag_players;
    // Verified chain first: four pointer hops, no scanning.
    {
      std::wstring id;
      if (weapon_id_from(c, e.character, id)) {
        // "kl545" -> "KL545", "fukurou_spark_8" -> "FUKUROU SPARK 8": the label
        // is drawn as it comes, so the shape is fixed here.
        std::wstring display;
        display.reserve(id.size());
        for (wchar_t ch : id) {
          if (ch == L'_') { display.push_back(L' '); continue; }
          display.push_back((ch >= L'a' && ch <= L'z')
                                ? static_cast<wchar_t>(ch - L'a' + L'A')
                                : ch);
        }
        e.weapon = std::move(display);
        ++diag_found;
        continue;
      }
    }
    // Where to look: ItemInHandsModel (what the hands hold right now) and
    // WeaponModel (the character's own weapon component). Probe run 33 shows the
    // id is NOT one level down: ItemInHandsModel -> +0x10 EquipItemModel -> the
    // description object whose +0x10 is the string. The old scan stopped after
    // one level, which is why "he holds a gun and the label is empty" could
    // happen while the data was there. This walks three levels with a node cap.
    std::vector<uint64_t> roots;
    const uint32_t offsets[] = {kItemInHandsOffset, kWeaponModelOffset};
    const char* const classes[] = {"ItemInHands", "WeaponModel"};
    for (int i = 0; i < 2; ++i) {
      const uint32_t offset = offsets[i];
      if (e.character > UINT64_MAX - offset) continue;
      const auto pointer = c.mem->ptr(e.character + offset);
      if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
      const std::string name = class_name_of(*c.mem, *pointer, c.off.il2cpp_class_name,
                                             &c.class_name_cache);
      if (name.find(classes[i]) == std::string::npos) continue;
      roots.push_back(*pointer);
    }
    diag_roots += roots.size();
    struct ModelNode { uint64_t address; uint8_t depth; };
    std::vector<ModelNode> queue;
    for (uint64_t root : roots) queue.push_back({root, 0});
    std::vector<uint64_t> seen;
    seen.reserve(32);
    std::wstring best;
    std::vector<uint8_t> block(0x100);
    int scanned = 0;
    for (size_t index = 0; index < queue.size() && scanned < 18 && best.empty(); ++index) {
      const ModelNode node = queue[index];
      bool known = false;
      for (uint64_t address : seen)
        if (address == node.address) { known = true; break; }
      if (known) continue;
      seen.push_back(node.address);
      ++scanned;
      // Deeper nodes get a smaller block: their fields are the ones that hold the
      // description, and every pointer is a class-name read either way.
      const uint32_t span = node.depth == 0 ? 0x100u : (node.depth == 1 ? 0x80u : 0x40u);
      if (node.address > UINT64_MAX - 0x10 - span) continue;
      if (!read_block(c, node.address + 0x10, block.data(), span)) continue;
      for (uint32_t field = 0; field + 8 <= span; field += 8) {
        uint64_t pointer = 0;
        std::memcpy(&pointer, block.data() + field, sizeof(pointer));
        if (!nzl::plausible_ptr(pointer)) continue;
        const auto text = read_system_string(*c.mem, pointer, c.off);
        if (text && weapon_text_ok(*text)) {
          if (text->size() >= best.size()) best = *text;
          continue;
        }
        if (node.depth < 2 && queue.size() < 40) queue.push_back({pointer, static_cast<uint8_t>(node.depth + 1)});
      }
    }
    e.weapon = best;
    if (!best.empty()) ++diag_found;
    // A weapon that could not be read on the first pass is retried a couple of
    // times (the player may have been mid-swap), then left alone.
    if (best.empty() && e.weapon_attempts < 3) {
      e.weapon_state = 0;
      ++e.weapon_attempts;
    }
    const ULONGLONG now = GetTickCount64();
    if (!diag_last || now - diag_last >= 10000) {
      diag_last = now;
      log_line("[weapon] scanned=%llu roots=%llu found=%llu (empty ids are normal: "
               "this build keeps numeric ids for everyone but the local player)\n",
               static_cast<unsigned long long>(diag_players),
               static_cast<unsigned long long>(diag_roots),
               static_cast<unsigned long long>(diag_found));
      diag_players = diag_roots = diag_found = 0;
    }
  }
}
// BattleCharacterModel+0x1C8 is InVehicleModel in the owner's dump. The child
// object exists for every character; what changes is that it is only linked
// while the player sits in a vehicle, so the pointer test IS the seat test. The
// car-radius guess that came before missed everybody in a moving car, which is
// why "машины не игнорирует" survived several rounds.
// Round 27: InVehicleModel moved to +0x1D0 on build 148396544 (the SDK's +0x1C8
// is now WeaponClickTickIndex, a PrimitiveModel`1, so the old pointer test landed
// on the wrong child). The offset is discovery-driven via off.char_in_vehicle.
static constexpr uint32_t kInVehicleOffset = 0x1D0;
static void refresh_in_vehicle(Ctx& c, PlayerCache& cache) {
  if (!c.mem || !c.off.profile_configured) return;
  const uint32_t offset = c.off.char_in_vehicle ? c.off.char_in_vehicle : kInVehicleOffset;
  for (auto& e : cache.entries) {
    // refresh_core_stats already wrote the authoritative flag from
    // CommonData.VehicleEntityId plus the public vehicle type, and it runs BEFORE
    // this pass. The old code reset e.in_vehicle=false here every beat, erasing
    // that answer - which is why the log showed veh=0 for a player the probe read
    // as vehicle=8340. This pass must never clear the flag; it only confirms
    // riding from the InVehicleModel child when the replicated data said on foot
    // AND the model carries a small positive vehicle entity id.
    if (e.in_vehicle) continue;
    if (!nzl::plausible_ptr(e.character) || e.character > UINT64_MAX - offset) continue;
    const auto model = c.mem->ptr(e.character + offset);
    if (!model || !nzl::plausible_ptr(*model)) continue;
    if (!object_klass_name_is(*c.mem, *model, c.off.il2cpp_class_name, "InVehicleModel",
                              &c.class_name_cache))
      continue;
    if (*model > UINT64_MAX - 0x10) continue;
    const auto vehicle = c.mem->i32(*model + 0x10);
    if (vehicle && *vehicle > 0 && *vehicle <= 2000000) e.in_vehicle = true;
  }
}

// --- documented field paths, read straight from the model -------------------
// Everything in this block comes from the public ROB RUN reversal thread
// (unknowncheats 779959, pages 2/4/5/8/10, November 2026) where several people
// posted the same numbers, and every one of them agrees with the owner's own
// dump. Up to now the overlay guessed these: role came from description text,
// health from a chain that never resolved, and "myself" from the camera pointer.
static constexpr uint32_t kRolePrimitiveOffset = 0x208;  // BattleCharacterModel
static constexpr uint32_t kRoleUnwrapOffset = 0x10;     // PrimitiveModel._data
static constexpr uint32_t kRoleIndexOffset = 0x18;      // EnumItem.Index
static constexpr uint32_t kCharDataOffset = 0x40;       // BattleCharacterData*
static constexpr uint32_t kCharConfigOffset = 0x48;     // BattleCharacterConfig*
static constexpr uint32_t kDataCommonOffset = 0x20;     // BattleCharacterCommonData*
static constexpr uint32_t kDataPrivateOffset = 0x28;    // BattleCharacterPrivateData*
static constexpr uint32_t kCommonDeadOffset = 0xE0;     // bool
static constexpr uint32_t kPrivateHealthOffset = 0x38;  // float
static constexpr uint32_t kConfigMaxHealthOffset = 0x28;  // float
// Field layout of build 26866884, straight out of
// github.com/InsideExploit/rob-run-sdk/blob/main/26866884/dump.cs - the same
// build the profile fingerprints. Every IPrimitiveData<T> in this game is a
// BasePrimitiveData<T>: _serializer at 0x10, _value at 0x18, so a field at
// CommonData+0xB8 is a pointer to a wrapper whose value sits another 0x18 in.
// The previous code read the *field* and treated its low byte as the value,
// which is why the death flag was noise and the role had to be guessed from
// free text.
static constexpr uint32_t kDataPublicOffset = 0x30;        // BattleCharacterPublicData*
static constexpr uint32_t kCommonRoleOffset = 0x20;        // IPrimitiveData<PlayerRoleDescription>
static constexpr uint32_t kCommonCrouchOffset = 0xA8;      // IPrimitiveData<bool>
static constexpr uint32_t kCommonItemInHandsOffset = 0xB8; // IPrimitiveData<InventoryItemDescription>
static constexpr uint32_t kCommonVehicleIdOffset = 0xF0;   // IPrimitiveData<int>
static constexpr uint32_t kPublicArmorOffset = 0x38;       // IPrimitiveData<bool> HasArmor
// The gun a player last fired is public data, so unlike ItemInHands it is
// replicated for everybody: BattleCharacterPublicData+0x30 ShotWeapon.
static constexpr uint32_t kPublicShotWeaponOffset = 0x30;  // IPrimitiveData<WeaponDescription>
static constexpr uint32_t kPrimitiveValueOffset = 0x18;    // BasePrimitiveData<T>._value
static constexpr uint32_t kDescriptionIdOffset = 0x10;
// EnumItem (base of every *Description) puts its numeric Index behind the id
// string, and InventoryItemDescription adds the item category at +0x20.
static constexpr uint32_t kEnumIndexOffset = 0x18;
static constexpr uint32_t kItemTypeOffset = 0x20;     // Identified.Id (string)
static constexpr uint32_t kBattleEntitiesPlayerOffset = 0xD0;  // PlayerEntityModel*
static constexpr uint32_t kPlayerEntityIdOffset = 0x10;        // int
static constexpr uint32_t kPlayerEntityCharacterOffset = 0x20; // BattleCharacterModel*
static constexpr uint32_t kPlayerEntityPublicIdOffset = 0x28;  // int64

// Health, max health, role and the death flag from the documented character
// data: +0x40 Data -> +0x20 CommonData (+0xE0 dead), +0x28 PrivateData (+0x38
// health), +0x48 Config (+0x28 max health), and the role primitive at +0x208.
// Three batched driver round trips for the whole lobby - the naive version cost
// nine reads per player on a 250 ms beat, which is the kind of thing that made
// the last build lag.
static void refresh_core_stats(Ctx& c, PlayerCache& cache) {
  if (!c.mem || cache.entries.empty()) return;
  const size_t count = cache.entries.size();

  // Round 27: this pass now reads exactly the chain the owner's probe proved
  // live ([esp] role/hands/shot/armor/vehicle all resolved with these offsets).
  // The previous four-round batched version returned 0 for the role/item/shot
  // wrappers on the updated build while the probe's direct reads succeeded on
  // the same objects, so the values are read per character through the same
  // pointer primitives the probe uses. Offsets come from the discovery-driven
  // secondary slots (c.off.*), not hand-pinned constants.
  auto ptr_at = [&](uint64_t base, uint32_t offset) -> uint64_t {
    if (!nzl::plausible_ptr(base) || base > UINT64_MAX - offset) return 0;
    const auto value = c.mem->ptr(base + offset);
    return value && nzl::plausible_ptr(*value) ? *value : 0;
  };
  // A description field is a wrapper whose +0x18 is the description object.
  auto description_of = [&](uint64_t base, uint32_t offset) -> uint64_t {
    const uint64_t wrapper = ptr_at(base, offset);
    if (!wrapper || wrapper > UINT64_MAX - kPrimitiveValueOffset) return 0;
    return ptr_at(wrapper, kPrimitiveValueOffset);
  };
  // An inline number/bool lives in the wrapper's +0x18 itself.
  auto inline_i32 = [&](uint64_t base, uint32_t offset) -> int32_t {
    const uint64_t wrapper = ptr_at(base, offset);
    if (!wrapper || wrapper > UINT64_MAX - kPrimitiveValueOffset) return -999;
    const auto value = c.mem->i32(wrapper + kPrimitiveValueOffset);
    return value ? *value : -999;
  };

  // The local character, read here instead of through read_self_player(): that
  // helper is defined further down, and this pass only needs the pointer.
  uint64_t self_character = 0;
  if (nzl::plausible_ptr(c.chain.battle_entities) &&
      c.chain.battle_entities <= UINT64_MAX - kBattleEntitiesPlayerOffset) {
    const auto player = c.mem->ptr(c.chain.battle_entities + kBattleEntitiesPlayerOffset);
    if (player && nzl::plausible_ptr(*player) &&
        *player <= UINT64_MAX - kPlayerEntityCharacterOffset) {
      const auto character = c.mem->ptr(*player + kPlayerEntityCharacterOffset);
      if (character && nzl::plausible_ptr(*character)) self_character = *character;
    }
  }
  for (size_t i = 0; i < count; ++i) {
    auto& e = cache.entries[i];
    if (!nzl::plausible_ptr(e.character)) continue;
    const uint64_t data = ptr_at(e.character, c.off.char_data);
    const uint64_t config = ptr_at(e.character, c.off.char_config);
    const uint64_t common = ptr_at(data, c.off.data_common);
    const uint64_t priv = ptr_at(data, c.off.data_private);
    const uint64_t pub = ptr_at(data, c.off.data_public);
    const int32_t dead_value = inline_i32(common, c.off.common_dead);
    if (dead_value == 0 || dead_value == 1) e.dead = dead_value != 0;
    const int32_t crouch_value = inline_i32(common, c.off.common_crouch);
    if (crouch_value == 0 || crouch_value == 1) e.crouching = crouch_value != 0;
    const int32_t armor_value = inline_i32(pub, c.off.public_armor);
    if (armor_value == 0 || armor_value == 1) e.armor = armor_value != 0;
    {
      // VehicleEntityId is replicated for every player. 0/-1 = on foot. A
      // non-zero id is only believed when the public vehicle type is there too,
      // so a primitive read landing on a pointer cannot tag everyone CAR.
      const int32_t vehicle_id = inline_i32(common, c.off.common_vehicle);
      bool in_vehicle = false;
      if (vehicle_id > 0 && vehicle_id <= 2000000 && pub && pub <= UINT64_MAX - 0x40) {
        const uint64_t type_wrapper = ptr_at(pub, 0x40);
        if (type_wrapper) {
          const uint64_t type_description = ptr_at(type_wrapper, kPrimitiveValueOffset);
          in_vehicle = type_description != 0;
        }
      }
      e.in_vehicle = in_vehicle;
    }
    if (config && config <= UINT64_MAX - kConfigMaxHealthOffset) {
      if (const auto maxhp = c.mem->i32(config + kConfigMaxHealthOffset);
          maxhp && *maxhp >= 1 && *maxhp <= 100000)
        e.maxhp = *maxhp;
    }
    // Health lives in PrivateData: the server sends it only for your own
    // character, so every other player would show a default. Only the local
    // body is allowed to write it - a confident "HP 100" on everybody else is
    // exactly the kind of lie this pass exists to remove.
    if (self_character && e.character == self_character) {
      const int32_t hp = inline_i32(priv, kPrivateHealthOffset);
      if (hp >= 0 && hp <= 100000) e.hp = hp;
    }
    // Role: CommonData.Role -> wrapper.Value -> PlayerRoleDescription, whose id
    // string at +0x10 is "robber" / "cop" / "hubber". The name the game itself
    // uses, not a guess from free text, and the description is shared between
    // players so the string is read once per pointer.
    const uint64_t role_description = description_of(common, c.off.common_role);
    if (role_description) {
      e.role_desc = role_description;
      int32_t kind = -2;
      const auto known = cache.role_by_description.find(role_description);
      if (known != cache.role_by_description.end()) {
        kind = known->second;
      } else if (role_description <= UINT64_MAX - kDescriptionIdOffset) {
        const auto id_object = c.mem->ptr(role_description + kDescriptionIdOffset);
        if (id_object && nzl::plausible_ptr(*id_object)) {
          if (auto id = read_system_string(*c.mem, *id_object, c.off, 32)) {
            kind = role_kind_from_id(*id);
            if (cache.role_by_description.size() < 512)
              cache.role_by_description.emplace(role_description, kind);
          }
        }
      }
      if (kind < 0 && role_description <= UINT64_MAX - kEnumIndexOffset) {
        // EnumItem.Index sits directly behind the id string: the same answer
        // without a string read, for a description whose id pointer has not
        // arrived yet.
        if (const auto index = c.mem->i32(role_description + kEnumIndexOffset)) {
          if (*index >= 0 && *index < kRoleCount) {
            kind = *index;
            if (cache.role_by_description.size() < 512)
              cache.role_by_description.emplace(role_description, kind);
          }
        }
      }
      if (kind >= 0) {
        e.role = kind;
        std::snprintf(e.role_name, sizeof(e.role_name), "%s", kRoleNames[kind]);
      }
    }
    // Item in hands: CommonData.ItemInHands -> InventoryItemDescription+0x10,
    // the same id the loot labels use. Replicated for every player, so a
    // remote player's gun no longer depends on his WeaponModel being loaded.
    const uint64_t item_description = description_of(common, c.off.common_item);
    e.item_desc = item_description;
    std::wstring item_id;
    if (item_description) {
      const auto known = cache.item_by_description.find(item_description);
      if (known != cache.item_by_description.end()) {
        item_id = known->second;
      } else if (item_description <= UINT64_MAX - kDescriptionIdOffset) {
        const auto id_object = c.mem->ptr(item_description + kDescriptionIdOffset);
        if (id_object && nzl::plausible_ptr(*id_object)) {
          if (auto text = read_system_string(*c.mem, *id_object, c.off, 40);
              text && weapon_text_ok(*text)) {
            item_id = *text;
            if (cache.item_by_description.size() < 512)
              cache.item_by_description.emplace(item_description, item_id);
          }
        }
      }
    }
    if (item_id.empty() && item_description &&
        item_description <= UINT64_MAX - kItemTypeOffset) {
      // No id string yet, but every description also carries InventoryItemType
      // at +0x20 (a byte). A category beats an empty label: "SMG" instead of
      // nothing while the reference arrives.
      if (const auto type = c.mem->u8(item_description + kItemTypeOffset)) {
        if (const wchar_t* label = item_type_label(*type)) item_id = label;
      }
    }
    // PublicData.ShotWeapon: the gun this player last fired. Unlike ItemInHands
    // it is replicated for everybody, so it is the reliable source for a remote
    // player - and the only one when his hands are empty in our snapshot.
    const uint64_t shot_description = description_of(pub, c.off.public_shot_weapon);
    e.shot_desc = shot_description;
    std::wstring shot_id;
    if (shot_description) {
      const auto known = cache.item_by_description.find(shot_description);
      if (known != cache.item_by_description.end()) {
        shot_id = known->second;
      } else if (shot_description <= UINT64_MAX - kDescriptionIdOffset) {
        const auto id_object = c.mem->ptr(shot_description + kDescriptionIdOffset);
        if (id_object && nzl::plausible_ptr(*id_object)) {
          if (auto text = read_system_string(*c.mem, *id_object, c.off, 40);
              text && weapon_text_ok(*text)) {
            shot_id = *text;
            if (cache.item_by_description.size() < 512)
              cache.item_by_description.emplace(shot_description, shot_id);
          }
        }
      }
    }
    if (item_id.empty()) item_id = shot_id;
    if (!item_id.empty()) {
      std::wstring display;
      display.reserve(item_id.size());
      for (wchar_t ch : item_id) {
        if (ch == L'_') { display.push_back(L' '); continue; }
        display.push_back((ch >= L'a' && ch <= L'z')
                              ? static_cast<wchar_t>(ch - L'a' + L'A')
                              : ch);
      }
      e.weapon = std::move(display);
      e.weapon_seen_at = GetTickCount64();
      e.weapon_state = 1;
      e.weapon_attempts = 3;
    } else if (item_description == 0) {
      // One failed read of ItemInHands used to drop the name until the next poll,
      // which is the "gun shows up and then disappears" flicker. An empty hand is
      // only believed after two seconds of consistent zeros; a real swap clears
      // the label then, not on a single missed read.
      const ULONGLONG now = GetTickCount64();
      if (e.weapon_seen_at == 0 || now - e.weapon_seen_at > 2000) e.weapon.clear();
      e.weapon_state = 1;
      e.weapon_attempts = 3;
    }
  }
}
// The local player, straight from the battle model: BattleEntitiesModel+0xD0 is
// PlayerEntityModel, which carries the entity id (+0x10), the character (+0x20)
// and the public id (+0x28). This is identity, so it also holds while sitting in
// a car - the camera heuristic never did, which is why "в машине сам себя
// показывает" kept coming back.
struct SelfPlayer {
  bool ok = false;
  int32_t id = -1;
  uint64_t character = 0;
  int64_t public_id = 0;
};
static SelfPlayer read_self_player(Ctx& c) {
  SelfPlayer self_info;
  if (!c.mem || !nzl::plausible_ptr(c.chain.battle_entities) ||
      c.chain.battle_entities > UINT64_MAX - kBattleEntitiesPlayerOffset)
    return self_info;
  const auto player = c.mem->ptr(c.chain.battle_entities + kBattleEntitiesPlayerOffset);
  if (!player || !nzl::plausible_ptr(*player)) return self_info;
  const auto id = c.mem->i32(*player + kPlayerEntityIdOffset);
  const auto character = c.mem->ptr(*player + kPlayerEntityCharacterOffset);
  if (!id || *id < 0) return self_info;
  self_info.ok = true;
  self_info.id = *id;
  if (character && nzl::plausible_ptr(*character)) self_info.character = *character;
  const auto public_id = c.mem->i64(*player + kPlayerEntityPublicIdOffset);
  if (public_id) self_info.public_id = *public_id;
  return self_info;
}
static void refresh_role_text(Ctx& c, PlayerCache& cache) {
  // Same copy-paste gate as the weapon scan: this pass reads a role description
  // and a System.String, and needs neither of the nickname slot offsets. With the
  // old gate a missing nickname offset silenced the role names completely, which
  // is why every [core] line printed role=1("").
  if (!c.mem || !c.off.profile_configured || !c.off.il2cpp_class_name) return;
  for (auto& e : cache.entries) {
    if (e.role >= 0 || e.role_text_state != 0 || !nzl::plausible_ptr(e.role_desc)) continue;
    e.role_text_state = 1;
    uint64_t pointers[10]{};
    if (!c.mem->read(e.role_desc, pointers, sizeof(pointers))) continue;
    std::wstring name_hint;
    for (uint64_t pointer : pointers) {
      if (!nzl::plausible_ptr(pointer)) continue;
      const auto text = read_system_string(*c.mem, pointer, c.off);
      if (!text) continue;
      const int32_t role = role_from_text(*text);
      if (role >= 0) {
        e.role_text = role;
        e.role_text_state = 2;
        e.role = role;  // the validated enum is unknown; this one is measured
        std::snprintf(e.role_name, sizeof(e.role_name), "%s", kRoleNames[role]);
        continue;
      }
      if (name_hint.empty() && looks_like_nickname(*text)) name_hint = *text;
    }
    if (e.nickname.empty() && !name_hint.empty()) {
      e.nickname = name_hint;
      e.nick_source = 3;
    }
  }
}
static void refresh_player_positions(Ctx& c, PlayerCache& cache) {
  const size_t count = cache.entries.size();
  const bool xyz_contiguous = c.off.ctm_x <= UINT32_MAX - 8 &&
                              c.off.ctm_y == c.off.ctm_x + 4 &&
                              c.off.ctm_z == c.off.ctm_x + 8;
  const size_t chunk_size = xyz_contiguous ? 64 : 21;
  for (size_t base = 0; base < count; base += chunk_size) {
    const uint32_t n = static_cast<uint32_t>(
        std::min<size_t>(chunk_size, count - base));
    std::vector<NaItem> items;
    std::vector<uint8_t> buffer(static_cast<size_t>(n) * 12, 0);
    items.reserve(xyz_contiguous ? n : static_cast<size_t>(n) * 3);
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t transform = cache.entries[base + i].transform;
      const uint32_t offsets[] = {c.off.ctm_x, c.off.ctm_y, c.off.ctm_z};
      const uint32_t axes = xyz_contiguous ? 1 : 3;
      for (uint32_t axis = 0; axis < axes; ++axis) {
        const uint32_t field_offset = xyz_contiguous ? c.off.ctm_x : offsets[axis];
        const uint32_t bytes = xyz_contiguous ? 12 : 4;
        const bool valid = nzl::plausible_ptr(transform) &&
                           transform <= UINT64_MAX - field_offset;
        items.push_back(NaItem{valid ? transform + field_offset : 0,
                               i * 12 + (xyz_contiguous ? 0 : axis * 4),
                               valid ? bytes : 0u});
      }
    }
    if (!NaBatchRead(c.pid, items.data(), static_cast<uint32_t>(items.size()),
                     buffer.data(), static_cast<uint32_t>(buffer.size()))) continue;
    for (uint32_t i = 0; i < n; ++i) {
      float xyz[3]{};
      std::memcpy(xyz, buffer.data() + static_cast<size_t>(i) * 12, 12);
      // A transform pointer that is momentarily stale reads back as (0,0,0) or
      // garbage. Writing that over a good position dropped the body from the
      // snapshot for a frame and the box blinked - half of the "моргание". Keep
      // the last good position unless the new one is a real place.
      auto& entry = cache.entries[base + i];
      const bool finite = std::isfinite(xyz[0]) && std::isfinite(xyz[1]) && std::isfinite(xyz[2]);
      const bool nonzero = xyz[0] != 0.0f || xyz[1] != 0.0f || xyz[2] != 0.0f;
      const bool bounded = std::fabs(xyz[0]) < 1.0e6f && std::fabs(xyz[1]) < 1.0e6f &&
                           std::fabs(xyz[2]) < 1.0e6f;
      if (finite && nonzero && bounded) entry.pos = {xyz[0], xyz[1], xyz[2]};
    }
  }
}
static void refresh_player_metadata(Ctx& c, PlayerCache& cache) {
  std::vector<BatchField> fields;
  struct Indices { int hp = -1, maxhp = -1, armor = -1, role = -1, dead = -1; };
  std::vector<Indices> ix(cache.entries.size());
  for (size_t i = 0; i < cache.entries.size(); ++i) {
    auto& e = cache.entries[i];
    if (c.show_hp && c.off.hp_chain && e.hp_value_addr) {
      ix[i].hp = static_cast<int>(fields.size()); fields.push_back({e.hp_value_addr, 4});
    }
    if (c.show_hp && c.off.hp_chain && e.hp_max_addr) {
      ix[i].maxhp = static_cast<int>(fields.size()); fields.push_back({e.hp_max_addr, 4});
    }
    if (c.off.armor_chain && e.armor_value_addr) {
      ix[i].armor = static_cast<int>(fields.size()); fields.push_back({e.armor_value_addr, 1});
    }
    if (c.off.role_chain && e.role_index_addr) {
      ix[i].role = static_cast<int>(fields.size()); fields.push_back({e.role_index_addr, 4});
    }
    if (e.character <= UINT64_MAX - c.off.char_is_dead) {
      ix[i].dead = static_cast<int>(fields.size());
      fields.push_back({e.character + c.off.char_is_dead, 1});
    }
  }
  auto values = batch_read_fields(c.pid, fields);
  for (size_t i = 0; i < cache.entries.size(); ++i) {
    auto& e = cache.entries[i]; const auto& x = ix[i];
    if (x.hp >= 0) { int32_t v = (int32_t)(uint32_t)values[x.hp]; e.hp = (v >= 0 && v <= 100000) ? v : -1; }
    else e.hp = -1;
    if (x.maxhp >= 0) { int32_t v = (int32_t)(uint32_t)values[x.maxhp]; e.maxhp = (v > 0 && v <= 100000) ? v : 0; }
    else e.maxhp = 0;
    // Armour is whatever the replicated HasArmor bool (PublicData+0x38) said in
    // the first pass. This line used to overwrite it from the armour primitive
    // chain, gated on `e.hp > 0` - and health is server-sided for everyone but the
    // local player, so the gate could only ever pass for the owner: no remote
    // could show a plate, whatever the game said. The chain value is not used as
    // an answer on its own; it resolved to a constant 1 for every player in the
    // 2026-11-29 log, which is the signature of a wrong path.
    (void)x;
    e.role_raw = (x.role >= 0) ? static_cast<int32_t>(values[x.role]) : -1;
    // Same rule as refresh_core_stats: 0 is a valid role, so an in-range read
    // proves nothing - and the role is no longer written from here at all. It
    // used to be reset to "unknown" on every pass, which erased the role the
    // text scan had found and made the label blink SETTLER / nothing / COP.
    // The text scan is now the only writer.
    if (x.dead >= 0 && static_cast<size_t>(x.dead) < values.size())
      e.dead_flags = static_cast<uint8_t>(values[static_cast<size_t>(x.dead)] & 0xFF);
  }
}
static void refresh_player_nicknames(Ctx& c, PlayerCache& cache) {
  if (!c.mem || !c.off.profile_configured || !c.off.nickname_offsets_configured) {
    cache.name_stage = NameStage::Disabled;
    return;
  }

  // Different public dumps disagree about where the character slot model
  // lives: the SDK dump says BattleModel+0x248, the 2026-11-28 class dump says
  // BattleEntitiesModel+0x80. Neither is trusted on faith - each candidate is
  // read and accepted only if the object it points at really is a
  // ClientCharacterSlotsModel. The winner is remembered until it stops
  // validating, so the scan costs a handful of reads once per match.
  auto gated_slots = [&](uint64_t root, uint32_t offset) -> uint64_t {
    if (!nzl::plausible_ptr(root) || root > UINT64_MAX - offset) return 0;
    const auto pointer = c.mem->ptr(root + offset);
    if (!pointer || !nzl::plausible_ptr(*pointer)) return 0;
    if (!object_klass_name_is(*c.mem, *pointer, c.off.il2cpp_class_name,
                              "ClientCharacterSlotsModel", &c.class_name_cache))
      return 0;
    return *pointer;
  };
  uint64_t slot_model = 0;
  if (cache.name_slots_root)
    slot_model = gated_slots(cache.name_slots_root, cache.name_slots_offset);
  if (!slot_model) {
    const uint64_t roots[] = {c.chain.battle_entities, c.chain.battle_model,
                              c.chain.world_entities};
    const uint32_t offsets[] = {0x80, c.off.battle_model_character_slots, 0x18,
                                0x10, 0x20};
    for (uint64_t root : roots) {
      if (slot_model) break;
      for (uint32_t offset : offsets) {
        if (offset == 0) continue;
        if ((slot_model = gated_slots(root, offset)) != 0) {
          cache.name_slots_root = root;
          cache.name_slots_offset = offset;
          break;
        }
      }
    }
  }
  if (!slot_model) {
    cache.name_stage = NameStage::Slots;
    return;
  }

  // Same reasoning one level down: take the first field of the slot model that
  // actually holds a non-empty int-keyed dictionary.
  std::vector<DictIntEntry> entries;
  if (cache.name_dict_offset) {
    const auto dict = c.mem->ptr(slot_model + cache.name_dict_offset);
    if (dict && nzl::plausible_ptr(*dict))
      entries = dict_int_entries(c, *dict);
  }
  if (entries.empty()) {
    const uint32_t dict_offsets[] = {c.off.client_slots_by_entity_id, 0x18, 0x10,
                                     0x20, 0x28};
    for (uint32_t offset : dict_offsets) {
      if (offset == 0 || slot_model > UINT64_MAX - offset) continue;
      const auto dict = c.mem->ptr(slot_model + offset);
      if (!dict || !nzl::plausible_ptr(*dict)) continue;
      auto candidate = dict_int_entries(c, *dict);
      if (candidate.empty()) continue;
      entries = std::move(candidate);
      cache.name_dict_offset = offset;
      break;
    }
  }
  if (entries.empty()) {
    cache.name_stage = NameStage::Entries;
    return;
  }
  std::unordered_map<int32_t, uint64_t> slot_by_entity_id;
  slot_by_entity_id.reserve(entries.size());
  for (const auto& entry : entries) slot_by_entity_id.emplace(entry.key, entry.value);

  // The whole lobby, not only the bodies whose model the network replicated to
  // us: this is the same slot dictionary the game draws its own player list
  // from, eighteen names in a match where three characters exist in the world.
  // Round 27: the full-server roster. SlotData no longer carries a nickname
  // (+0x30 is ClanTagData, +0x38 EOSProductUserIdData - a 32-hex id, NOT a name),
  // so a row is created for EVERY slot from its entity id, and the clan is read
  // from +0x30. The displayed nickname is filled below from the replicated
  // character model for the bodies the network sent us; a distant player the
  // client has no model for stays #id (the game itself only replicates names for
  // nearby players, so there is no client-side source for the rest).
  cache.lobby_slots.clear();
  for (const auto& entry : entries) {
    const uint64_t slot = entry.value;
    if (!nzl::plausible_ptr(slot) || slot > UINT64_MAX - c.off.character_slot_data)
      continue;
    const auto data = c.mem->ptr(slot + c.off.character_slot_data);
    if (!data || !nzl::plausible_ptr(*data)) continue;
    PlayerCache::LobbySlot row;
    row.id = entry.key;
    // Some builds still keep a nickname wrapper here; read it only when the
    // profile actually configured one (this build leaves it unset).
    if (c.off.character_slot_nickname &&
        *data <= UINT64_MAX - c.off.character_slot_nickname) {
      const auto nickname_data = c.mem->ptr(*data + c.off.character_slot_nickname);
      if (nickname_data && nzl::plausible_ptr(*nickname_data)) {
        if (auto nickname = read_string_data(*c.mem, *nickname_data, c.off, &c.class_name_cache);
            nickname && !nickname->empty())
          row.nickname = std::move(*nickname);
      }
    }
    // ClanTag is at +0x30 in build 148396544 (ClanTagData). The old +0x38 now
    // holds the EOS product-user id, which is why every clan came out a 32-hex
    // string; reading it as the clan also poisoned the teammate grouping.
    if (*data <= UINT64_MAX - 0x30) {
      const auto clan_data = c.mem->ptr(*data + 0x30);
      if (clan_data && nzl::plausible_ptr(*clan_data)) {
        if (auto clan = read_string_data(*c.mem, *clan_data, c.off, &c.class_name_cache);
            clan && clan->size() <= 8)
          row.clan = std::move(*clan);
      }
    }
    cache.lobby_slots.push_back(std::move(row));
  }

  // ---- the clan group ------------------------------------------------------
  // BattleCharacterSlotData.ClanTag is replicated for the whole lobby, so the
  // team is a fact, not a guess: everybody whose tag equals the owner's is a
  // teammate, coloured green and never aimed at.
  {
    int32_t own_id = -1;
    if (nzl::plausible_ptr(c.chain.battle_entities) &&
        c.chain.battle_entities <= UINT64_MAX - kBattleEntitiesPlayerOffset) {
      const auto player = c.mem->ptr(c.chain.battle_entities + kBattleEntitiesPlayerOffset);
      if (player && nzl::plausible_ptr(*player) &&
          *player <= UINT64_MAX - kPlayerEntityIdOffset) {
        if (const auto id = c.mem->i32(*player + kPlayerEntityIdOffset)) own_id = *id;
      }
    }
    cache.own_clan.clear();
    if (own_id >= 0) {
      for (const auto& slot : cache.lobby_slots) {
        if (slot.id != own_id) continue;
        std::wstring tag = slot.clan;
        while (!tag.empty() && (tag.front() == L' ' || tag.front() == L'\t')) tag.erase(tag.begin());
        while (!tag.empty() && (tag.back() == L' ' || tag.back() == L'\t')) tag.pop_back();
        cache.own_clan = tag;
        break;
      }
    }
    cache.teammates.clear();
    if (!cache.own_clan.empty()) {
      for (const auto& slot : cache.lobby_slots) {
        if (slot.clan != cache.own_clan || slot.id == own_id) continue;
        cache.teammates.insert(slot.id);
      }
    }
  }

  size_t named = 0;
  NameStage worst = NameStage::Ok;
  auto fail = [&](NameStage stage) {
    if (worst == NameStage::Ok) worst = stage;
  };
  for (auto& player : cache.entries) {
    if (player.id < 0 || !nzl::plausible_ptr(player.character) ||
        player.character > UINT64_MAX - c.off.char_id) continue;
    auto live_id = c.mem->i32(player.character + c.off.char_id);
    if (!live_id || *live_id != player.id) continue;
    const auto found = slot_by_entity_id.find(player.id);
    if (found == slot_by_entity_id.end()) { fail(NameStage::SlotClass); continue; }
    if (!object_klass_name_is(*c.mem, found->second, c.off.il2cpp_class_name,
                              "BattleCharacterSlotModel", &c.class_name_cache) ||
        found->second > UINT64_MAX - c.off.character_slot_data) {
      fail(NameStage::SlotClass);
      continue;
    }
    auto data = c.mem->ptr(found->second + c.off.character_slot_data);
    if (!data || !nzl::plausible_ptr(*data) ||
        *data > UINT64_MAX - c.off.character_slot_entity_id ||
        *data > UINT64_MAX - c.off.character_slot_nickname) {
      fail(NameStage::SlotData);
      continue;
    }
    // The class name is not a gate: the public reversal documents the chain by
    // offsets (slot +0x10 -> slot data, +0x30 nickname wrapper, wrapper +0x18
    // value) and the SDK's own names differ between dumps. Requiring
    // "BattleCharacterSlotData" by name is how nicknames stayed empty for weeks.
    if (!object_klass_name_is(*c.mem, *data, c.off.il2cpp_class_name,
                              "BattleCharacterSlotData", &c.class_name_cache)) {
      ++cache.name_class_misses;
    }
    // EntityId is an int wrapper in some builds and a plain int in others.
    auto entity_id_data = c.mem->ptr(*data + c.off.character_slot_entity_id);
    int32_t slot_entity_id = -1;
    bool have_slot_id = false;
    if (entity_id_data && nzl::plausible_ptr(*entity_id_data) &&
        *entity_id_data <= UINT64_MAX - c.off.primitive_value) {
      if (auto wrapped = c.mem->i32(*entity_id_data + c.off.primitive_value);
          wrapped && *wrapped >= 0 && *wrapped < 1000000) {
        slot_entity_id = *wrapped;
        have_slot_id = true;
      }
    }
    if (!have_slot_id) {
      if (auto plain = c.mem->i32(*data + c.off.character_slot_entity_id);
          plain && *plain >= 0 && *plain < 1000000) {
        slot_entity_id = *plain;
        have_slot_id = true;
      }
    }
    if (!have_slot_id) {
      fail(NameStage::EntityId);
      continue;
    }
    if (slot_entity_id != player.id) {
      fail(NameStage::IdMismatch);
      continue;
    }
    // Round 27: the name comes from the replicated character model, not the
    // slot (SlotData has no nickname in build 148396544). BattleCharacterModel
    // .Nickname (char+0x1C0, PrimitiveModel`1 -> StringData) is present for every
    // replicated body; PublicData.Nickname (+0x50, NicknameData) is the fallback.
    auto read_wrapper_string = [&](uint64_t base, uint32_t offset)
        -> std::optional<std::wstring> {
      if (!nzl::plausible_ptr(base) || base > UINT64_MAX - offset) return std::nullopt;
      const auto wrapper = c.mem->ptr(base + offset);
      if (!wrapper || !nzl::plausible_ptr(*wrapper)) return std::nullopt;
      return read_string_data(*c.mem, *wrapper, c.off, &c.class_name_cache);
    };
    std::optional<std::wstring> nickname;
    if (c.off.char_nickname)
      nickname = read_wrapper_string(player.character, c.off.char_nickname);
    if ((!nickname || nickname->empty()) && c.off.public_nickname) {
      const auto data_ptr = c.mem->ptr(player.character + c.off.char_data);
      if (data_ptr && nzl::plausible_ptr(*data_ptr)) {
        const auto pub = c.mem->ptr(*data_ptr + c.off.data_public);
        if (pub && nzl::plausible_ptr(*pub))
          nickname = read_wrapper_string(*pub, c.off.public_nickname);
      }
    }
    if (!nickname || nickname->empty()) { fail(NameStage::Nickname); continue; }
    player.nickname = std::move(*nickname);
    player.nick_source = 1;
    ++named;
    // Carry the name into the roster row so the player list shows it too.
    for (auto& row : cache.lobby_slots) {
      if (row.id == player.id && row.nickname.empty()) {
        row.nickname = player.nickname;
        break;
      }
    }
  }
  // The same string on two different players is a shared model string, not a
  // nickname: the owner's screenshot showed three players all labelled "hubber"
  // while the game itself drew "big A" over one of them. Drop such strings
  // instead of printing a confident lie.
  if (named > 1) {
    std::unordered_map<std::wstring, int> counts;
    for (const auto& player : cache.entries)
      if (!player.nickname.empty()) ++counts[player.nickname];
    size_t dropped = 0;
    for (auto& player : cache.entries) {
      if (player.nickname.empty()) continue;
      const auto found = counts.find(player.nickname);
      if (found == counts.end() || found->second < 2) continue;
      player.nickname.clear();
      player.nick_source = 4;
      ++dropped;
    }
    cache.duplicate_names = dropped;
  } else {
    cache.duplicate_names = 0;
  }
  cache.name_stage = named ? NameStage::Ok : worst;
}
// --- real skeleton ---------------------------------------------------------
// Measured in the 2026-11-29 dump: a BattleCharacterEntityView+0xE8 Transform
// -> +0x10 native -> +0x28 hierarchy { +0x18 matrices, +0x20 parents,
// +0x38 count }. Each 48-byte entry is { float3 position; float pad;
// quaternion rotation; float3 scale; float pad } - the pad was found by the
// quaternion norm check (offsets 4..7 give |q| = 1.0, offsets 3..6 do not).
// Forward kinematics from the root gives every joint's world position, which is
// a real skeleton instead of the stick figure the owner rejected.
struct RigTrs {
  float pos[3]{};
  float pad = 0;
  float rot[4]{0, 0, 0, 1};
  float scale[3]{1, 1, 1};
  float pad2 = 0;
};
static_assert(sizeof(RigTrs) == 48, "rig transform stride");
static nzl::Vec3f quat_rotate(const float q[4], const nzl::Vec3f& v) {
  const float x = q[0], y = q[1], z = q[2], w = q[3];
  const float tx = 2.0f * (y * v.z - z * v.y);
  const float ty = 2.0f * (z * v.x - x * v.z);
  const float tz = 2.0f * (x * v.y - y * v.x);
  return {v.x + w * tx + (y * tz - z * ty), v.y + w * ty + (z * tx - x * tz),
          v.z + w * tz + (x * ty - y * tx)};
}
static void quat_mul(const float a[4], const float b[4], float out[4]) {
  out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
  out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
  out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
  out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static bool quat_sane(const float q[4]) {
  const float norm = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
  return std::isfinite(norm) && norm > 0.5f && norm < 1.5f;
}
// Game+0x20 -> active updater list -> ... -> BattleEntitiesUpdater+0x110 is the
// view dictionary keyed by entity id (documented, and confirmed by the dump:
// seven views, one per roster entry).
static uint64_t find_view_dictionary(Ctx& c) {
  if (!c.mem || !nzl::plausible_ptr(c.chain.game) ||
      c.chain.game > UINT64_MAX - 0x20)
    return 0;
  const auto list = c.mem->ptr(c.chain.game + 0x20);
  if (!list || !nzl::plausible_ptr(*list)) return 0;
  const auto array = c.mem->ptr(*list + 0x10);
  const auto count = c.mem->i32(*list + 0x18);
  if (!array || !nzl::plausible_ptr(*array) || !count || *count <= 0 || *count > 64)
    return 0;
  for (int i = 0; i < *count; ++i) {
    if (*array > UINT64_MAX - 0x20 - static_cast<uint64_t>(i) * 8) break;
    const auto element = c.mem->ptr(*array + 0x20 + static_cast<uint64_t>(i) * 8);
    if (!element || !nzl::plausible_ptr(*element)) continue;
    const auto a = c.mem->ptr(*element + 0x50);
    if (!a || !nzl::plausible_ptr(*a)) continue;
    const auto b = c.mem->ptr(*a + 0x18);
    if (!b || !nzl::plausible_ptr(*b)) continue;
    const auto updater = c.mem->ptr(*b + 0x90);
    if (!updater || !nzl::plausible_ptr(*updater)) continue;
    const auto battle = c.mem->ptr(*updater + 0x70);
    if (!battle || *battle != c.chain.battle_model) continue;
    const auto dict = c.mem->ptr(*updater + 0x110);
    if (!dict || !nzl::plausible_ptr(*dict)) continue;
    if (dict_int_entries(c, *dict).empty()) continue;
    return *dict;
  }
  return 0;
}
// One view of the entities-updater dictionary, resolved down to the native
// transform hierarchy. Joint 0 is the root and its position is world space - it
// equals the position the game reports for that character - which is what makes
// a view matchable to a player even when the dictionary key is not that
// player's entity id.
struct RigViewChain {
  uint64_t view = 0;
  int32_t id = 0;
  int32_t count = 0;
  int32_t head_index = -1;
  uint64_t matrices = 0, parents = 0;
  nzl::Vec3f root{};
  bool used = false;
};
constexpr uint32_t kRigMaxJoints = 512;
static bool resolve_rig_chain(Ctx& c, uint64_t view, int32_t id,
                              RigViewChain& out) {
  out = RigViewChain{};
  out.view = view;
  out.id = id;
  if (!nzl::plausible_ptr(view)) return false;
  const auto head = c.mem->ptr(view + 0xE8);
  if (!head || !nzl::plausible_ptr(*head)) return false;
  const auto native = c.mem->ptr(*head + 0x10);
  if (!native || !nzl::plausible_ptr(*native)) return false;
  const auto hierarchy = c.mem->ptr(*native + 0x28);
  if (!hierarchy || !nzl::plausible_ptr(*hierarchy)) return false;
  const auto head_index = c.mem->i32(*native + 0x30);
  const auto count = c.mem->i32(*hierarchy + 0x38);
  const auto matrices = c.mem->ptr(*hierarchy + 0x18);
  const auto parents = c.mem->ptr(*hierarchy + 0x20);
  if (!count || *count <= 0 || static_cast<uint32_t>(*count) > kRigMaxJoints ||
      !matrices || !nzl::plausible_ptr(*matrices) || !parents ||
      !nzl::plausible_ptr(*parents))
    return false;
  out.count = *count;
  out.head_index = head_index ? *head_index : -1;
  out.matrices = *matrices;
  out.parents = *parents;
  RigTrs first{};
  if (!c.mem->read(out.matrices, &first, sizeof(first))) return false;
  out.root = {first.pos[0], first.pos[1], first.pos[2]};
  return std::isfinite(out.root.x) && std::isfinite(out.root.y) &&
         std::isfinite(out.root.z);
}
// Names for the bones of a body whose hierarchy carries no names.
//
// The game's rig is a plain Transform tree: there is no "Head" or "Hand_L"
// string anywhere in it, the joints are ordered, not labelled. So a joint is
// recognised by where it sits on the body: the spine is the column of joints
// near the centre of mass, and the limbs are the widest pairs at the height of
// the shoulders, elbows, hands, knees and feet. Every point is a real joint, so
// the aim and the box follow a crouch, a run or a seated pose with no
// correction term - which is exactly what a fraction of a fixed-height box
// could not do.
static void classify_rig_parts(PlayerCacheEntry& e);
static void classify_rig_parts(PlayerCacheEntry& e) {
  for (int part = 0; part < kAimPartCount; ++part) e.rig_part[part] = -1;
  const size_t n = e.rig_world.size();
  if (n < 12 || e.rig_head < 0 || static_cast<size_t>(e.rig_head) >= n) return;
  const float y_min = e.rig_y_min, y_max = e.rig_y_max;
  const float span = y_max - y_min;
  if (!(span > 1.0f && span < 3.2f)) return;
  auto joint = [&](size_t i) -> const nzl::Vec3f& { return e.rig_world[i]; };
  float cx = 0.0f, cz = 0.0f;
  for (const auto& p : e.rig_world) { cx += p.x; cz += p.z; }
  cx /= static_cast<float>(n);
  cz /= static_cast<float>(n);
  auto lateral = [&](size_t i) {
    const float dx = joint(i).x - cx, dz = joint(i).z - cz;
    return std::sqrt(dx * dx + dz * dz);
  };
  e.rig_part[kPartHead] = e.rig_head;
  // Spine: the joint nearest a wanted height that also sits close to the axis.
  auto spine_part = [&](float down, float max_lateral, int slot) {
    const float target = y_max - span * down;
    float best = 1.0e9f;
    for (size_t i = 0; i < n; ++i) {
      const float lat = lateral(i);
      if (lat > max_lateral) continue;
      const float score = std::fabs(joint(i).y - target) + lat * 0.5f;
      if (score >= best) continue;
      best = score;
      e.rig_part[slot] = static_cast<int16_t>(i);
    }
  };
  spine_part(0.30f, span * 0.18f, kPartChest);
  spine_part(0.52f, span * 0.18f, kPartPelvis);
  {
    const nzl::Vec3f& head = joint(static_cast<size_t>(e.rig_head));
    float best = 1.0e9f;
    for (size_t i = 0; i < n; ++i) {
      if (static_cast<int>(i) == e.rig_head) continue;
      const float dy = joint(i).y - head.y;
      if (dy > -0.02f || dy < -span * 0.22f) continue;
      const float dx = joint(i).x - head.x, dz = joint(i).z - head.z;
      const float score = std::sqrt(dx * dx + dz * dz) + std::fabs(dy) * 0.5f;
      if (score >= best) continue;
      best = score;
      e.rig_part[kPartNeck] = static_cast<int16_t>(i);
    }
  }
  // Limbs: the widest pair of joints inside a band of heights.
  auto limb_pair = [&](float down, float tolerance, float min_separation,
                       int left_slot, int right_slot) {
    const float target = y_max - span * down;
    int a = -1, b = -1;
    float best = -1.0e9f;
    for (size_t i = 0; i < n; ++i) {
      if (std::fabs(joint(i).y - target) > tolerance) continue;
      for (size_t j = i + 1; j < n; ++j) {
        if (std::fabs(joint(j).y - joint(i).y) > tolerance) continue;
        const float dx = joint(i).x - joint(j).x, dz = joint(i).z - joint(j).z;
        const float separation = std::sqrt(dx * dx + dz * dz);
        if (separation < min_separation || separation <= best) continue;
        best = separation;
        a = static_cast<int>(i);
        b = static_cast<int>(j);
      }
    }
    if (a < 0 || b < 0) return;
    // Left and right only decide which name is which; ordering the two by a
    // diagonal of the world keeps the slots from swapping on every refresh.
    const bool a_left = (joint(static_cast<size_t>(a)).x + joint(static_cast<size_t>(a)).z) <=
                        (joint(static_cast<size_t>(b)).x + joint(static_cast<size_t>(b)).z);
    e.rig_part[left_slot] = static_cast<int16_t>(a_left ? a : b);
    e.rig_part[right_slot] = static_cast<int16_t>(a_left ? b : a);
  };
  limb_pair(0.20f, span * 0.06f, span * 0.16f, kPartShoulderL, kPartShoulderR);
  limb_pair(0.40f, span * 0.10f, span * 0.14f, kPartElbowL, kPartElbowR);
  limb_pair(0.52f, span * 0.12f, span * 0.16f, kPartHandL, kPartHandR);
  limb_pair(0.76f, span * 0.10f, span * 0.10f, kPartKneeL, kPartKneeR);
  {
    int a = -1, b = -1;
    float best = -1.0e9f;
    for (size_t i = 0; i < n; ++i) {
      if (joint(i).y > y_min + span * 0.12f) continue;
      for (size_t j = i + 1; j < n; ++j) {
        if (joint(j).y > y_min + span * 0.12f) continue;
        const float dx = joint(i).x - joint(j).x, dz = joint(i).z - joint(j).z;
        const float separation = std::sqrt(dx * dx + dz * dz);
        if (separation < span * 0.06f || separation <= best) continue;
        best = separation;
        a = static_cast<int>(i);
        b = static_cast<int>(j);
      }
    }
    if (a >= 0 && b >= 0) {
      e.rig_part[kPartFootL] = static_cast<int16_t>(a);
      e.rig_part[kPartFootR] = static_cast<int16_t>(b);
    }
  }
  // The two slots the overlay already knew about stay in step with the table.
  if (e.rig_part[kPartChest] >= 0) e.rig_chest = e.rig_part[kPartChest];
  if (e.rig_part[kPartPelvis] >= 0) e.rig_pelvis = e.rig_part[kPartPelvis];
}

static void refresh_player_rigs(Ctx& c, PlayerCache& cache, ULONGLONG now) {
  if (!c.mem) return;
  static uint64_t view_dictionary = 0;
  static ULONGLONG last_resolve = 0;
  if (!view_dictionary || !last_resolve || now - last_resolve >= 5000) {
    last_resolve = now;
    view_dictionary = find_view_dictionary(c);
  }
  auto drop_rig = [](PlayerCacheEntry& e) {
    e.rig_world.clear();
    e.rig_parent.clear();
    e.rig_head = -1;
    e.rig_chest = -1;
    e.rig_pelvis = -1;
    for (int part = 0; part < kAimPartCount; ++part) e.rig_part[part] = -1;
    e.rig_state = 2;
  };
  if (!view_dictionary) {
    for (auto& e : cache.entries) drop_rig(e);
    return;
  }
  const auto views = dict_int_entries(c, view_dictionary);
  if (views.empty()) return;

  // Resolve every view once per pass. The old code only ever matched a view by
  // dictionary key, so exactly one player - the local one - got a skeleton and
  // every remote player logged skel=0. The key is not the entity id for remote
  // characters, but the root joint is their position, so the same view can be
  // found by proximity without another dump.
  std::vector<RigViewChain> chains;
  chains.reserve(views.size());
  for (const auto& entry : views) {
    RigViewChain chain;
    if (resolve_rig_chain(c, entry.value, entry.key, chain))
      chains.push_back(chain);
  }
  size_t by_id = 0, by_position = 0, matched = 0, missing = 0;
  for (auto& e : cache.entries) {
    RigViewChain* chain = nullptr;
    if (e.id > 0) {
      for (auto& candidate : chains) {
        if (candidate.used || candidate.id != e.id) continue;
        chain = &candidate;
        break;
      }
      if (chain) ++by_id;
    }
    if (!chain) {
      const bool have_position =
          e.pos.x != 0.0f || e.pos.y != 0.0f || e.pos.z != 0.0f;
      float best = 2.0f * 2.0f;
      if (have_position) {
        for (auto& candidate : chains) {
          if (candidate.used) continue;
          const float dx = candidate.root.x - e.pos.x;
          const float dy = candidate.root.y - e.pos.y;
          const float dz = candidate.root.z - e.pos.z;
          const float d2 = dx * dx + dy * dy + dz * dz;
          if (d2 >= best) continue;
          best = d2;
          chain = &candidate;
        }
      }
      if (chain) ++by_position;
    }
    if (!chain) {
      ++missing;
      drop_rig(e);
      continue;
    }
    ++matched;
    chain->used = true;
    const uint32_t n = static_cast<uint32_t>(chain->count);
    std::vector<RigTrs> local(n);
    std::vector<int32_t> parent(n, -1);
    // One batched driver read per character instead of 216 round trips.
    std::vector<NaItem> items;
    items.reserve(2);
    items.push_back(NaItem{chain->matrices, 0, static_cast<uint32_t>(n * sizeof(RigTrs))});
    items.push_back(NaItem{chain->parents, static_cast<uint32_t>(n * sizeof(RigTrs)), n * 4});
    std::vector<uint8_t> buffer(static_cast<size_t>(n) * sizeof(RigTrs) + n * 4, 0);
    if (!NaBatchRead(c.pid, items.data(), static_cast<uint32_t>(items.size()),
                     buffer.data(), static_cast<uint32_t>(buffer.size()))) {
      drop_rig(e);
      continue;
    }
    std::memcpy(local.data(), buffer.data(), n * sizeof(RigTrs));
    std::memcpy(parent.data(), buffer.data() + n * sizeof(RigTrs), n * 4);
    {
      // "anchor=0/1 span=0.00" over and over says the rig read produced a single
      // joint, which means the hierarchy header or the parent table is not what
      // the SDK dump promised. This prints both so the next step is not a guess.
      static ULONGLONG last_raw_log = 0;
      const ULONGLONG now_ms = GetTickCount64();
      if (!last_raw_log || now_ms - last_raw_log >= 10000) {
        last_raw_log = now_ms;
        int in_range = 0;
        int roots = 0;
        for (uint32_t i = 0; i < n; ++i) {
          const int32_t p = parent[i];
          if (p < 0 || static_cast<uint32_t>(p) >= n || static_cast<uint32_t>(p) > i) ++roots;
          else ++in_range;
        }
        log_line("[rigraw] #%d n=%u head_index=%d match=%s parents=%d,%d,%d,%d roots=%d "
                 "chained=%d local0=(%.2f,%.2f,%.2f)\n",
                 e.id, n, chain->head_index,
                 chain->id == e.id ? "id" : "pos",
                 n > 0 ? parent[0] : -1, n > 1 ? parent[1] : -1, n > 2 ? parent[2] : -1,
                 n > 3 ? parent[3] : -1, roots, in_range,
                 static_cast<double>(local[0].pos[0]),
                 static_cast<double>(local[0].pos[1]),
                 static_cast<double>(local[0].pos[2]));
      }
    }
    std::vector<nzl::Vec3f> world(n);
    std::vector<float> world_rot(n * 4);
    std::vector<uint8_t> good(n, 0);
    for (uint32_t i = 0; i < n; ++i) {
      float rot[4]{0, 0, 0, 1};
      if (quat_sane(local[i].rot)) std::memcpy(rot, local[i].rot, sizeof(rot));
      const int32_t p = parent[i];
      if (p < 0 || static_cast<uint32_t>(p) >= n || static_cast<uint32_t>(p) > i) {
        world[i] = {local[i].pos[0], local[i].pos[1], local[i].pos[2]};
        std::memcpy(&world_rot[i * 4], rot, sizeof(rot));
        good[i] = 1;
        continue;
      }
      const nzl::Vec3f offset = quat_rotate(&world_rot[p * 4],
                                            {local[i].pos[0], local[i].pos[1],
                                             local[i].pos[2]});
      world[i] = {world[p].x + offset.x, world[p].y + offset.y, world[p].z + offset.z};
      quat_mul(&world_rot[p * 4], rot, &world_rot[i * 4]);
      good[i] = 1;
    }
    e.rig_world.clear();
    e.rig_parent.clear();
    e.rig_world.reserve(n);
    e.rig_parent.reserve(n);
    // Keep the body: joints far from the root are props (weapons, bags,
    // hitboxes) and would turn the skeleton into a spider web. The limit is wide
    // because the body itself is 2.5 long units in this game, not 1.8.
    std::vector<int16_t> remap(n, -1);
    for (uint32_t i = 0; i < n; ++i) {
      if (!good[i]) continue;
      const float dx = world[i].x - world[0].x;
      const float dy = world[i].y - world[0].y;
      const float dz = world[i].z - world[0].z;
      if (dx * dx + dy * dy + dz * dz > 3.0f * 3.0f) continue;
      remap[i] = static_cast<int16_t>(e.rig_world.size());
      e.rig_world.push_back(world[i]);
    }
    e.rig_parent.resize(e.rig_world.size(), -1);
    for (uint32_t i = 0; i < n; ++i) {
      if (remap[i] < 0) continue;
      const int32_t p = parent[i];
      e.rig_parent[static_cast<size_t>(remap[i])] =
          (p >= 0 && static_cast<uint32_t>(p) < n && remap[p] >= 0) ? remap[p] : -1;
    }
    e.rig_head = (chain->head_index >= 0 && static_cast<uint32_t>(chain->head_index) < n)
                     ? remap[chain->head_index]
                     : -1;
    if (!e.rig_world.empty()) {
      e.rig_y_min = e.rig_y_max = e.rig_world[0].y;
      for (const auto& joint : e.rig_world) {
        if (joint.y < e.rig_y_min) e.rig_y_min = joint.y;
        if (joint.y > e.rig_y_max) e.rig_y_max = joint.y;
      }
    } else {
      e.rig_y_min = e.rig_y_max = 0.0f;
    }
    // Chest and pelvis: walk up the spine from the head joint and keep the joint
    // closest to the wanted height of this body. Bones, so a crouch or a seated
    // player moves the aim point with him.
    e.rig_chest = e.rig_pelvis = -1;
    for (int part = 0; part < kAimPartCount; ++part) e.rig_part[part] = -1;
    if (e.rig_head >= 0 && e.rig_world.size() > 4) {
      const float span = e.rig_y_max - e.rig_y_min;
      const float chest_target = e.rig_y_max - span * 0.30f;
      const float pelvis_target = e.rig_y_max - span * 0.52f;
      float chest_best = 1.0e9f, pelvis_best = 1.0e9f;
      int at = e.rig_head;
      for (int hop = 0; hop < 12 && at >= 0 &&
                        static_cast<size_t>(at) < e.rig_world.size();
           ++hop) {
        const float y = e.rig_world[static_cast<size_t>(at)].y;
        const float dc = std::fabs(y - chest_target);
        const float dp = std::fabs(y - pelvis_target);
        if (dc < chest_best) { chest_best = dc; e.rig_chest = static_cast<int16_t>(at); }
        if (dp < pelvis_best) { pelvis_best = dp; e.rig_pelvis = static_cast<int16_t>(at); }
        const int16_t parent_index = e.rig_parent[static_cast<size_t>(at)];
        if (parent_index < 0 || parent_index == at) break;
        at = parent_index;
      }
    }
    classify_rig_parts(e);
    e.rig_state = e.rig_world.size() > 4 ? 1 : 2;
  }
  {
    // The one line that answers "why is there no skeleton on some players":
    // views that do not resolve, players whose view was matched by position
    // because the key was not their id, and players with no view at all.
    static ULONGLONG last_summary = 0;
    if (!last_summary || now - last_summary >= 10000) {
      last_summary = now;
      log_line("[rig] views=%zu resolved=%zu by-id=%zu by-pos=%zu matched=%zu "
               "unmatched=%zu\n",
               views.size(), chains.size(), by_id, by_position, matched, missing);
    }
  }
}
static void refresh_player_skeletons(Ctx& c, PlayerCache& cache,
                                     ULONGLONG now) {
  cache.skeleton_attempted = 0;
  cache.skeleton_model_matches = 0;
  cache.skeleton_description_matches = 0;
  cache.skeleton_valid = 0;
  cache.skeleton_bone_count = 0;
  cache.skeleton_head1_index = -1;
  cache.skeleton_last_stage = c.off.skeleton_offsets_configured
                                  ? nzl::SkeletonReadStage::Ok
                                  : nzl::SkeletonReadStage::ProfileDisabled;

  for (auto& player : cache.entries) {
    player.skeleton = {};
    player.skeleton_valid = false;
    player.skeleton_stage = cache.skeleton_last_stage;
  }
  if (!c.off.skeleton_offsets_configured || !c.mem) {
    if (!c.mem && c.off.skeleton_offsets_configured)
      cache.skeleton_last_stage = nzl::SkeletonReadStage::ModelPointer;
    cache.last_skeleton_refresh = now;
    return;
  }

  for (auto& player : cache.entries) {
    ++cache.skeleton_attempted;
    if (!nzl::plausible_ptr(player.character) ||
        player.character > UINT64_MAX - c.off.skeleton_character_model) {
      player.skeleton_stage = nzl::SkeletonReadStage::ModelPointer;
      cache.skeleton_last_stage = player.skeleton_stage;
      continue;
    }
    const auto model = c.mem->ptr(player.character + c.off.skeleton_character_model);
    if (!model || !nzl::plausible_ptr(*model)) {
      player.skeleton_stage = nzl::SkeletonReadStage::ModelPointer;
      cache.skeleton_last_stage = player.skeleton_stage;
      continue;
    }
    if (!object_klass_name_is(*c.mem, *model, c.off.il2cpp_class_name,
                              "SkeletonModel", &c.class_name_cache)) {
      player.skeleton_stage = nzl::SkeletonReadStage::ModelClassMismatch;
      cache.skeleton_last_stage = player.skeleton_stage;
      continue;
    }
    ++cache.skeleton_model_matches;
    if (*model > UINT64_MAX - c.off.skeleton_model_description) {
      player.skeleton_stage = nzl::SkeletonReadStage::DescriptionPointer;
      cache.skeleton_last_stage = player.skeleton_stage;
      continue;
    }
    const auto description =
        c.mem->ptr(*model + c.off.skeleton_model_description);
    if (!description || !nzl::plausible_ptr(*description)) {
      player.skeleton_stage = nzl::SkeletonReadStage::DescriptionPointer;
      cache.skeleton_last_stage = player.skeleton_stage;
      continue;
    }
    if (!object_klass_name_is(*c.mem, *description, c.off.il2cpp_class_name,
                              "SkeletonConfig", &c.class_name_cache)) {
      player.skeleton_stage = nzl::SkeletonReadStage::DescriptionClassMismatch;
      cache.skeleton_last_stage = player.skeleton_stage;
      continue;
    }
    ++cache.skeleton_description_matches;

    auto result = nzl::read_skeleton_snapshot(*c.mem, player.character, c.off);
    player.skeleton_stage = result.stage;
    if (!result.ok()) {
      cache.skeleton_last_stage = result.stage;
      continue;
    }
    player.skeleton = std::move(result.snapshot);
    player.skeleton_valid = true;
    ++cache.skeleton_valid;
    if (cache.skeleton_bone_count == 0) {
      cache.skeleton_bone_count = player.skeleton.bones_count;
      cache.skeleton_head1_index = player.skeleton.head1_index;
    }
  }
  if (cache.skeleton_valid == cache.skeleton_attempted)
    cache.skeleton_last_stage = nzl::SkeletonReadStage::Ok;
  cache.last_skeleton_refresh = now;
}
static void clear_player_skeletons(PlayerCache& cache) {
  for (auto& player : cache.entries) {
    player.skeleton = {};
    player.skeleton_valid = false;
    player.skeleton_stage = nzl::SkeletonReadStage::ProfileDisabled;
  }
  cache.skeleton_attempted = 0;
  cache.skeleton_model_matches = 0;
  cache.skeleton_description_matches = 0;
  cache.skeleton_valid = 0;
  cache.skeleton_bone_count = 0;
  cache.skeleton_head1_index = -1;
  cache.skeleton_last_stage = nzl::SkeletonReadStage::ProfileDisabled;
  cache.last_skeleton_refresh = 0;
}
// Identity, not distance: the camera follows exactly one character, so the
// camera model must hold a pointer to the local player. Scanning its fields for a
// roster address finds the owner's own body even when a stranger stands closer to
// the camera than he does - which the closest-body test cannot tell apart.
static uint64_t self_from_camera(Ctx& c, const std::vector<nzl::PlayerSnap>& players,
                                 uint32_t& field_out) {
  if (!c.mem || !nzl::plausible_ptr(c.chain.camera_model) || players.empty()) return 0;
  for (uint32_t field = 0x10; field < 0x600; field += 8) {
    if (c.chain.camera_model > UINT64_MAX - field) break;
    const auto value = c.mem->ptr(c.chain.camera_model + field);
    if (!value) continue;
    for (const auto& player : players) {
      if (player.addr != *value) continue;
      field_out = field;
      return player.addr;
    }
  }
  return 0;
}
static std::vector<nzl::PlayerSnap> snapshot_players(Ctx& c, const nzl::Vec3f& local,
                                                      PlayerCache& cache, ULONGLONG now) {
  if (!cache.last_roster_check || now - cache.last_roster_check >= 1000) {
    DictionaryStats stats;
    auto chars = dict_values(c, c.chain.dict, c.player_class, &stats);
    // WorldEntitiesModel._characters can be a small replication set (3 entries
    // in the owner's live match, corpses included). BattleEntitiesModel._models
    // is the battle's full entity list, so characters are collected from both
    // and deduplicated by object address.
    if (c.off.battle_entities_models &&
        nzl::plausible_ptr(c.chain.battle_entities) &&
        c.chain.battle_entities <= UINT64_MAX - c.off.battle_entities_models) {
      const auto full_list =
          c.mem->ptr(c.chain.battle_entities + c.off.battle_entities_models);
      if (full_list && nzl::plausible_ptr(*full_list)) {
        for (uint64_t address : dict_values(c, *full_list, c.player_class)) {
          if (std::find(chars.begin(), chars.end(), address) == chars.end())
            chars.push_back(address);
        }
      }
    }
    cache.dictionary_header_valid = stats.header_valid;
    cache.dictionary_count = stats.count;
    cache.dictionary_capacity = stats.capacity;
    cache.dictionary_active_values = stats.active_values;
    cache.dictionary_read_failures = stats.read_failures;
    // An empty read while we already hold a roster is a failed dictionary read,
    // not "every player left the match". Clearing the entries here emptied the
    // ESP for a frame or two on every hiccup - the other half of the "моргание".
    // Keep the last good roster; the next successful check rebuilds it.
    if (chars.empty() && !cache.entries.empty()) {
      cache.last_roster_check = now;
    } else {
    bool changed = !same_roster(cache, chars);
    if (changed) {
      cache.entries.clear(); cache.entries.reserve(chars.size());
      for (uint64_t ch : chars) { PlayerCacheEntry e; e.character = ch; cache.entries.push_back(e); }
      cache.last_record_refresh = 0;
      cache.last_nickname_refresh = 0;
      cache.last_skeleton_refresh = 0;
    }
    cache.last_roster_check = now;
    }
  }
  if (cache.entries.empty()) {
    clear_player_skeletons(cache);
    if (c.show_skeleton && c.off.skeleton_offsets_configured)
      cache.skeleton_last_stage = nzl::SkeletonReadStage::Ok;
    return {};
  }
  if ((!cache.last_record_refresh || now - cache.last_record_refresh >= 3000) &&
      refresh_player_records(c, cache)) {
    cache.last_record_refresh = now;
    cache.last_meta_refresh = 0;
  }
  if (!cache.last_nickname_refresh || now - cache.last_nickname_refresh >= 1000) {
    refresh_player_nicknames(c, cache);
    cache.last_nickname_refresh = now;
  }
  refresh_transform_pointers(c, cache);
  refresh_player_positions(c, cache);
  if (!cache.last_meta_refresh || now - cache.last_meta_refresh >= 250) {
    // How long a full metadata pass takes, in the log. The probe measured the
    // driver at 10 ms per single read on 2026-11-28 (it was 0 ms the day
    // before), and at that price a few hundred reads per pass is 2-3 seconds of
    // stall inside the overlay - "лагает" without a single bug in the ESP. This
    // number separates the two causes: reads that got slow, or work that is
    // too big.
    static ULONGLONG perf_sum_ms = 0;
    static uint32_t perf_runs = 0;
    static ULONGLONG perf_step[6] = {};
    const ULONGLONG perf_begin = GetTickCount64();
    ULONGLONG step_begin = perf_begin;
    auto step_done = [&](int slot) {
      const ULONGLONG mark = GetTickCount64();
      perf_step[slot] += mark - step_begin;
      step_begin = mark;
    };
    refresh_player_metadata(c, cache);
    step_done(0);
    // The documented model read comes next and overwrites the chain guesses:
    // role from BattleCharacterModel+0x208, health/max health/dead from the
    // character data. The text scan below only fills what is still unknown.
    refresh_core_stats(c, cache);
    step_done(1);
    refresh_role_text(c, cache);
    step_done(2);
    // The model scan costs on the order of a thousand driver reads for a full
    // lobby, so it runs on its own three-second timer, not on the 250 ms metadata
    // beat. Three attempts per character, then the slot chain keeps its answer.
    if (!cache.last_name_scan || now - cache.last_name_scan >= 3000) {
      cache.last_name_scan = now;
      int name_budget = 3;  // same reason as the weapon scan
      for (auto& e : cache.entries) {
        if (!e.nickname.empty() || e.name_scan_attempts >= 3) continue;
        if (name_budget-- <= 0) break;
        ++e.name_scan_attempts;
        scan_nickname_from_models(c, e);
        if (!e.nickname.empty()) e.name_scan_state = 2;
      }
    }
    step_done(3);
    // Weapon names change only on a swap; walking every child model of every
    // character at 4 Hz was a big part of the "overlay laggy" report.
    if (!cache.last_weapon_refresh || now - cache.last_weapon_refresh >= 1000) {
      refresh_weapon_in_hands(c, cache);
      cache.last_weapon_refresh = now;
    }
    step_done(4);
    refresh_in_vehicle(c, cache);
    step_done(5);
    perf_sum_ms += GetTickCount64() - perf_begin;
    if (++perf_runs >= 40) {
      log_line("[perf] metadata pass: %u runs, avg %llu ms, players=%zu | "
               "meta=%llu core=%llu role=%llu name=%llu weapon=%llu car=%llu ms\n",
               perf_runs, static_cast<unsigned long long>(perf_sum_ms / perf_runs),
               cache.entries.size(), static_cast<unsigned long long>(perf_step[0]),
               static_cast<unsigned long long>(perf_step[1]),
               static_cast<unsigned long long>(perf_step[2]),
               static_cast<unsigned long long>(perf_step[3]),
               static_cast<unsigned long long>(perf_step[4]),
               static_cast<unsigned long long>(perf_step[5]));
      perf_runs = 0;
      perf_sum_ms = 0;
      for (auto& ms : perf_step) ms = 0;
    }
    cache.last_meta_refresh = now;
  }
  // The real skeleton is cheap now (two batched reads per character) but it
  // still does not need 60 Hz: 10 Hz tracks a running body smoothly.
  if (c.show_skeleton &&
      (!cache.last_rig_refresh || now - cache.last_rig_refresh >= 100)) {
    cache.last_rig_refresh = now;
    refresh_player_rigs(c, cache, now);
  }
  if (c.show_skeleton &&
      (!cache.last_skeleton_refresh || now - cache.last_skeleton_refresh >= 1000)) {
    refresh_player_skeletons(c, cache, now);
  } else if (!c.show_skeleton && cache.last_skeleton_refresh) {
    clear_player_skeletons(cache);
  }
  std::vector<nzl::PlayerSnap> out; out.reserve(cache.entries.size());
  for (const auto& e : cache.entries) {
    const nzl::Vec3f& p = e.pos;
    if ((p.x == 0 && p.y == 0 && p.z == 0) || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) continue;
    nzl::PlayerSnap s; s.addr = e.character; s.id = e.id; s.dead = e.dead; s.pos = p;
    float dx = p.x - local.x, dy = p.y - local.y, dz = p.z - local.z;
    s.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    s.hp = e.hp; s.maxhp = e.maxhp; s.armor = e.armor; s.role = e.role;
    s.in_vehicle = e.in_vehicle;
    out.push_back(s);
  }
  return out;
}
// The lobby as one list: the replicated bodies first (they carry position, role,
// weapon and armour) and then every name the slot dictionary knows but whose
// model never reached us. Sorted by distance, unknown positions last, which is
// the order a player list is actually read in.
static std::vector<LobbyPlayer> build_lobby(const Ctx& c, const PlayerCache& cache,
                                            const std::vector<nzl::PlayerSnap>& players,
                                            int self_id, uint64_t self_addr) {
  std::vector<LobbyPlayer> out;
  out.reserve(cache.entries.size() + cache.lobby_slots.size());
  // Round 27: the displayed nickname is the replicated character-model name
  // (BattleCharacterModel.Nickname / PublicData.Nickname), authoritative for every
  // body. SlotData no longer carries a nickname in build 148396544, so the slot
  // roster only contributes the clan tag and the full-server list. A body with no
  // slot match keeps its replicated name - the old "clear the scanned name" rule
  // belonged to the unreliable model-scan path and no longer applies. A slot a
  // body already claimed is not appended twice.
  auto lower = [](const std::wstring& text) {
    std::wstring out_text;
    out_text.reserve(text.size());
    for (wchar_t ch : text)
      out_text.push_back(ch < 128 ? static_cast<wchar_t>(::towlower(static_cast<wint_t>(ch))) : ch);
    return out_text;
  };
  std::unordered_map<int32_t, const PlayerCache::LobbySlot*> slot_by_id;
  std::unordered_map<std::wstring, const PlayerCache::LobbySlot*> slot_by_name;
  for (const auto& slot : cache.lobby_slots) {
    slot_by_id.emplace(slot.id, &slot);
    if (!slot.nickname.empty()) slot_by_name.emplace(lower(slot.nickname), &slot);
  }
  std::unordered_set<int32_t> claimed;
  for (const auto& e : cache.entries) {
    LobbyPlayer row;
    row.id = e.id;
    row.pos = e.pos;
    row.nickname = e.nickname;
    row.weapon = e.weapon;
    row.role = e.role;
    std::snprintf(row.role_name, sizeof(row.role_name), "%s", e.role_name);
    row.hp = e.hp;
    row.maxhp = e.maxhp;
    row.dead = e.dead;
    row.armor = e.armor;
    row.in_vehicle = e.in_vehicle;
    row.crouching = e.crouching;
    row.self = (self_addr && e.character == self_addr) ||
               (self_id >= 0 && e.id == self_id);
    row.friend_of_mine = is_friend(c, e.nickname, e.id) || cache.teammates.count(e.id) != 0;
    const PlayerCache::LobbySlot* matched = nullptr;
    if (!cache.lobby_slots.empty()) {
      const auto by_id = slot_by_id.find(e.id);
      if (by_id != slot_by_id.end()) {
        matched = by_id->second;
        claimed.insert(e.id);
      } else if (!e.nickname.empty()) {
        const auto by_name = slot_by_name.find(lower(e.nickname));
        if (by_name != slot_by_name.end()) {
          matched = by_name->second;
          row.id = by_name->second->id;
          claimed.insert(by_name->second->id);
        }
      }
    }
    if (matched) {
      // Keep the replicated name; only fall back to the slot copy when the body
      // has none yet, then prepend the clan tag once.
      if (row.nickname.empty()) row.nickname = matched->nickname;
      if (!matched->clan.empty() && matched->clan.size() <= 8 &&
          row.nickname.find(matched->clan) == std::wstring::npos)
        row.nickname = L"[" + matched->clan + L"] " + row.nickname;
    }
    for (const auto& snap : players) {
      if (snap.addr != e.character) continue;
      row.dist = snap.dist;
      row.positioned = true;
      break;
    }
    out.push_back(std::move(row));
  }
  for (const auto& slot : cache.lobby_slots) {
    if (claimed.count(slot.id) != 0) continue;
    bool present = false;
    for (auto& row : out) {
      if (row.id != slot.id) continue;
      present = true;
      if (row.nickname.empty()) row.nickname = slot.nickname;
      if (!slot.clan.empty() && slot.clan.size() <= 8 &&
          row.nickname.find(slot.clan) == std::wstring::npos)
        row.nickname = L"[" + slot.clan + L"] " + row.nickname;
      break;
    }
    if (present) continue;
    LobbyPlayer row;
    row.id = slot.id;
    row.nickname = (slot.clan.empty() || slot.clan.size() > 8)
                       ? slot.nickname
                       : L"[" + slot.clan + L"] " + slot.nickname;
    row.self = self_id >= 0 && slot.id == self_id;
    row.friend_of_mine = is_friend(c, slot.nickname, slot.id) ||
                         cache.teammates.count(slot.id) != 0;
    out.push_back(std::move(row));
  }
  std::stable_sort(out.begin(), out.end(), [](const LobbyPlayer& a, const LobbyPlayer& b) {
    if (a.positioned != b.positioned) return a.positioned;
    return a.dist < b.dist;
  });
  return out;
}
static std::optional<nzl::Vec3f> loot_position_from(const Ctx& c, uint64_t object,
                                                    const nzl::Vec3f& local,
                                                    const LootPath& path) {
  if (!c.mem || !nzl::plausible_ptr(object) ||
      object > UINT64_MAX - path.field)
    return std::nullopt;
  const auto child = c.mem->ptr(object + path.field);
  if (!child || !nzl::plausible_ptr(*child)) return std::nullopt;
  uint64_t holder = *child;
  if (path.inner) {
    if (holder > UINT64_MAX - path.inner) return std::nullopt;
    const auto grandchild = c.mem->ptr(holder + path.inner);
    if (!grandchild || !nzl::plausible_ptr(*grandchild)) return std::nullopt;
    holder = *grandchild;
  }
  if (holder > UINT64_MAX - path.vector) return std::nullopt;
  float vector[3]{};
  if (!c.mem->read(holder + path.vector, vector, sizeof(vector)))
    return std::nullopt;
  const nzl::Vec3f position{vector[0], vector[1], vector[2]};
  if (!nzl::world_position_plausible(position, local)) return std::nullopt;
  return position;
}
// A loot object names itself, but not directly: the id string ("lockpick_1",
// "fukurou_spark_8", "door_single_grid_02") hangs one level below the object, in
// one of its child models. The owner's dump prints exactly those, next to noise
// like "empty", "icon_hold" and full sprite paths, so the filter is strict: no
// path separators, no dots, no spaces, no known placeholder words.
static bool loot_id_ok(const std::wstring& text) {
  // 40, not 22: the real ids include "cupboard_small_interactive_2" (29) and
  // "t3_casino_safe" (14). The label is shortened later, the filter is not.
  if (text.size() < 3 || text.size() > 40) return false;
  const wchar_t first = text[0];
  const bool starts_letter = (first >= L'a' && first <= L'z') || (first >= L'A' && first <= L'Z');
  if (!starts_letter) return false;
  for (wchar_t ch : text) {
    const bool letter = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
    const bool digit = ch >= L'0' && ch <= L'9';
    if (!letter && !digit && ch != L'_' && ch != L'-') return false;
  }
  char narrow[32]{};
  size_t written = 0;
  for (wchar_t ch : text) {
    if (written + 1 >= sizeof(narrow)) break;
    narrow[written++] = static_cast<char>(ch < 128 ? ch : '?');
  }
  narrow[written] = 0;
  static const char* const blocked[] = {"empty", "default", "icon_hold", "null", "none",
                                        "car", "window", "charset", "utf-8", "available",
                                        "unavailable", "sprite", "material", "prefab"};
  for (const char* word : blocked)
    if (std::strcmp(narrow, word) == 0) return false;
  return true;
}
// The item description is reachable, not guessable. Verified against the
// owner's deep-3 dump (2026-11-30):
//   LootNodeModel         +0x68  -> InventoryItemDescription
//   RandomLootObjectModel +0x108 -> LootNodeModel (+0x68 -> the description)
//   LootNodeResetModel    +0xA8  -> InventoryItemDescription
// and every *Description class in this game starts with its id as a
// System.String at +0x10 ("lockpick_1", "t3_casino_safe",
// "cupboard_small_interactive_2"). The previous version scanned two levels of
// every pointer for any string and reported 0 named in every single run: the
// field it needed was one hop further than the scan went.
static uint64_t loot_item_description(Ctx& c, uint64_t object) {
  if (!c.mem || !nzl::plausible_ptr(object)) return 0;
  const auto ptr = [&](uint64_t base) -> uint64_t {
    if (!nzl::plausible_ptr(base)) return 0;
    const auto value = c.mem->ptr(base);
    return value && nzl::plausible_ptr(*value) ? *value : 0;
  };
  const auto is_item = [&](uint64_t address) {
    if (!address) return false;
    // InventoryItemDescription (loot nodes / hands) and LootObjectItemDescription
    // (ground random loot) both carry the item id at +0x10. The class name is
    // cached per klass, so the second test is a cache hit, not another read.
    return object_klass_name_is(*c.mem, address, c.off.il2cpp_class_name,
                                "InventoryItemDescription", &c.class_name_cache) ||
           object_klass_name_is(*c.mem, address, c.off.il2cpp_class_name,
                                "LootObjectItemDescription", &c.class_name_cache);
  };
  // Round 27: the model's Description slot moved to +0x20 on build 148396544
  // (owner probe [loot]: RandomLootObjectModel+0x20 -> RandomLootObjectDescription).
  // It is tried first, discovery-driven via off.loot_description, and accepted
  // only when it really is an InventoryItemDescription - LootNodeModel keeps its
  // item at +0x68 (id "lockpick_1"), which the loop below still resolves. The
  // pre-update offsets stay as fallbacks for a build that moves the slot back.
  const uint32_t desc_offset = c.off.loot_description ? c.off.loot_description : 0x20;
  if (object <= UINT64_MAX - desc_offset) {
    const uint64_t candidate = ptr(object + desc_offset);
    if (is_item(candidate)) return candidate;
  }
  // Round 27: ground random loot names itself through its reference chain -
  // RandomLootObjectModel+0x18 -> ReferenceData`1 -> +0x18 ->
  // LootObjectItemDescription, whose +0x10 id is the real item ("perfume_3").
  // Verified in the owner probe [walk]; this turns a generic "LOOT" diamond into
  // a named ground item instead of leaving the owner guessing what it is.
  if (object <= UINT64_MAX - 0x18) {
    const uint64_t ref = ptr(object + 0x18);
    if (ref && ref <= UINT64_MAX - 0x18) {
      const uint64_t candidate = ptr(ref + 0x18);
      if (is_item(candidate)) return candidate;
    }
  }
  for (uint32_t field : {0x68u, 0x128u, 0xA8u}) {
    if (object > UINT64_MAX - field) continue;
    const uint64_t candidate = ptr(object + field);
    if (is_item(candidate)) return candidate;
  }
  for (uint32_t field : {0x108u, 0x48u}) {
    if (object > UINT64_MAX - field) continue;
    const uint64_t node = ptr(object + field);
    if (!node || node > UINT64_MAX - 0x68) continue;
    const uint64_t candidate = ptr(node + 0x68);
    if (is_item(candidate)) return candidate;
  }
  return 0;
}
// Round 27: a readable item label instead of the raw uppercased id. The game's
// ids are lower snake_case with a numeric variant tail ("lockpick_1",
// "metal_detector_1", "cupboard_small_interactive_2"). The owner called the old
// "LOCKPICK 1" / "CUPBOARD SMALL INTERACTIVE" labels unrealistic, so the variant
// tail is dropped, underscores become spaces and each word is title-cased:
// "lockpick_1" -> "Lockpick", "metal_detector_1" -> "Metal Detector". A long id
// is cut on a word boundary so it never ends mid-word.
static void format_loot_id(const std::wstring& text, char (&out)[20]) {
  std::wstring id = text;
  // Drop a trailing "_<digits>" variant segment (but keep ids like "dp9_m1").
  const size_t last_us = id.rfind(L'_');
  if (last_us != std::wstring::npos && last_us + 1 < id.size()) {
    bool digits = true;
    for (size_t i = last_us + 1; i < id.size(); ++i)
      if (id[i] < L'0' || id[i] > L'9') { digits = false; break; }
    if (digits) id.erase(last_us);
  }
  size_t written = 0;
  bool word_start = true;
  for (wchar_t ch : id) {
    if (written + 1 >= sizeof(out)) break;
    if (ch == L'_') { out[written++] = ' '; word_start = true; continue; }
    wchar_t mapped = ch;
    if (word_start && ch >= L'a' && ch <= L'z') mapped = static_cast<wchar_t>(ch - L'a' + L'A');
    else if (!word_start && ch >= L'A' && ch <= L'Z') mapped = static_cast<wchar_t>(ch - L'A' + L'a');
    word_start = false;
    out[written++] = static_cast<char>(mapped < 128 ? mapped : '?');
  }
  out[written] = '\0';
  if (written >= sizeof(out) - 1) {
    int cut = -1;
    for (int i = static_cast<int>(written) - 1; i > 0; --i)
      if (out[i] == ' ') { cut = i; break; }
    if (cut > 0) out[cut] = '\0';
  }
}
static void loot_name_from(Ctx& c, uint64_t object, char (&out)[20]) {
  out[0] = '\0';
  if (!c.mem || !nzl::plausible_ptr(object)) return;
  auto take = [&](const std::wstring& text) { format_loot_id(text, out); };
  // Fast path: the verified chain. One description read and one string read.
  const uint64_t description = loot_item_description(c, object);
  if (description && description <= UINT64_MAX - 0x10) {
    const auto id = c.mem->ptr(description + 0x10);
    if (id) {
      if (const auto text = read_system_string(*c.mem, *id, c.off, 40);
          text && loot_id_ok(*text)) {
        format_loot_id(*text, out);
        if (out[0]) return;
      }
    }
  }
  auto scan_fields = [&](uint64_t base, uint32_t bytes) -> bool {
    std::vector<uint8_t> window(bytes, 0);
    if (base > UINT64_MAX - 0x10 - bytes) return false;
    if (!c.mem->read(base + 0x10, window.data(), window.size())) return false;
    for (uint32_t field = 0; field + 8 <= window.size(); field += 8) {
      uint64_t pointer = 0;
      std::memcpy(&pointer, window.data() + field, sizeof(pointer));
      if (!nzl::plausible_ptr(pointer)) continue;
      const auto text = read_system_string(*c.mem, pointer, c.off);
      if (!text || !loot_id_ok(*text)) continue;
      take(*text);
      return true;
    }
    return false;
  };
  if (scan_fields(object, 0x60)) return;
  // One level down: the id usually lives in the object's config/description.
  std::vector<uint8_t> children(0x100, 0);
  if (object > UINT64_MAX - 0x10 - children.size()) return;
  if (!c.mem->read(object + 0x10, children.data(), children.size())) return;
  for (uint32_t field = 0; field + 8 <= children.size(); field += 8) {
    uint64_t child = 0;
    std::memcpy(&child, children.data() + field, sizeof(child));
    if (!nzl::plausible_ptr(child)) continue;
    if (scan_fields(child, 0x60)) return;
  }
}
// Every replicated description in this game hangs off the same three objects:
// PrimitiveModel -> (+0x10) ReferenceData -> (+0x18) the description itself.
// The role chain uses it (PlayerRoleDescription), and a container keeps its
// InventoryItemDescription the same way, which is how "cupboard_small_interactive_2"
// turned up inside the loot walk. Scanning for a field whose class is a
// PrimitiveModel keeps this cheap: a handful of reads per model, and containers
// are static, so the answer is cached with the structure.
static std::optional<std::wstring> primitive_description_id(Ctx& c, uint64_t object) {
  if (!c.mem || !nzl::plausible_ptr(object)) return std::nullopt;
  const uint32_t unwrap = c.off.primitive_data ? c.off.primitive_data : 0x10;
  if (object > UINT64_MAX - 0x140) return std::nullopt;
  std::vector<uint8_t> window(0x130, 0);
  if (!c.mem->read(object + 0x10, window.data(), window.size())) return std::nullopt;
  for (uint32_t field = 0; field + 8 <= window.size(); field += 8) {
    uint64_t primitive = 0;
    std::memcpy(&primitive, window.data() + field, sizeof(primitive));
    if (!nzl::plausible_ptr(primitive)) continue;
    const auto klass = read_klass_name(*c.mem, primitive, c.off.il2cpp_class_name);
    if (!klass) continue;
    if (klass->find("PrimitiveModel") == std::string::npos) continue;
    if (primitive > UINT64_MAX - unwrap) continue;
    const auto reference = c.mem->ptr(primitive + unwrap);
    if (!reference || !nzl::plausible_ptr(*reference)) continue;
    if (*reference > UINT64_MAX - 0x18) continue;
    const auto description = c.mem->ptr(*reference + 0x18);
    if (!description || !nzl::plausible_ptr(*description)) continue;
    if (!object_klass_name_is(*c.mem, *description, c.off.il2cpp_class_name,
                              "InventoryItemDescription"))
      continue;
    if (*description > UINT64_MAX - 0x10) continue;
    const auto id_pointer = c.mem->ptr(*description + 0x10);
    if (!id_pointer) continue;
    return read_system_string(*c.mem, *id_pointer, c.off, 40);
  }
  return std::nullopt;
}

// A short, log-safe copy of a UTF-16 string: names and keys only, no quotes.
static void narrow_text(const std::wstring& text, char* out, size_t size) {
  size_t written = 0;
  for (wchar_t ch : text) {
    if (written + 1 >= size) break;
    const wchar_t plain = ch < 128 ? ch : L'?';
    out[written++] = static_cast<char>(plain);
  }
  out[written] = '\0';
}
// What a loot object really contains, printed once per session. The names the
// overlay draws come from a string scan over the first window, and the
// 2026-11-29 run shows what that costs: a quarter of the objects came out as
// "ARMOR" and three quarters had no name at all. This dumps the actual layout -
// each child model's class, every string inside it, and a few small integers -
// so the name and the rarity can be read from their real fields.
static void dump_tree(Ctx& c, uint64_t object, int depth, int max_depth) {
  if (!c.mem || !nzl::plausible_ptr(object) || depth > max_depth) return;
  char indent[16];
  int ind = depth * 2;
  if (ind > 14) ind = 14;
  for (int i = 0; i < ind; ++i) indent[i] = ' ';
  indent[ind] = '\0';
  const auto klass = read_klass_name(*c.mem, object, c.off.il2cpp_class_name);
  log_line("[lootdump] %s0x%llX %s\n", indent, static_cast<unsigned long long>(object),
           klass ? klass->c_str() : "?");
  if (object > UINT64_MAX - 0x10 - 0x60) return;
  std::vector<uint8_t> window(0x60, 0);
  if (!c.mem->read(object + 0x10, window.data(), window.size())) return;
  int shown = 0;
  for (uint32_t offset = 0; offset + 8 <= window.size() && shown < 8; offset += 8) {
    uint64_t child = 0;
    std::memcpy(&child, window.data() + offset, sizeof(child));
    if (!nzl::plausible_ptr(child)) continue;
    // Strings inside the child, at depth 1: the item id and its count live here.
    std::vector<uint8_t> inner(0x50, 0);
    std::vector<uint8_t> raw(0x40, 0);
    char text[128]{};
    size_t used = 0;
    if (depth == 0 && child <= UINT64_MAX - 0x10 - inner.size() &&
        c.mem->read(child + 0x10, inner.data(), inner.size())) {
      for (uint32_t b = 0; b + 8 <= inner.size(); b += 8) {
        uint64_t pointer = 0;
        std::memcpy(&pointer, inner.data() + b, sizeof(pointer));
        if (!nzl::plausible_ptr(pointer)) continue;
        const auto value = read_system_string(*c.mem, pointer, c.off);
        if (!value) continue;
        char plain[32]{};
        narrow_text(*value, plain, sizeof(plain));
        const int wrote = std::snprintf(text + used, sizeof(text) - used, " +0x%X=\"%s\"", 0x10 + b,
                                        plain);
        if (wrote <= 0) break;
        used += static_cast<size_t>(wrote);
      }
    }
    if (!text[0] && child <= UINT64_MAX - 0x10 - raw.size() &&
        c.mem->read(child + 0x10, raw.data(), raw.size())) {
      int32_t numbers[4]{};
      std::memcpy(numbers, raw.data(), sizeof(numbers));
      std::snprintf(text, sizeof(text), " i=%d,%d,%d,%d", numbers[0], numbers[1],
                    numbers[2], numbers[3]);
    }
    log_line("[lootdump] %s  +0x%X%s\n", indent, 0x10 + offset, text);
    ++shown;
    if (depth == 0) dump_tree(c, child, depth + 1, max_depth);
  }
}
static void dump_loot_object(Ctx& c, uint64_t object) {
  // Three levels: at depth two the live dumps showed only the entity model and a
  // count string ("4"), and the item name is below that.
  dump_tree(c, object, 0, 3);
}
// Every transformed world object in this build carries a PositionModel child,
// and the vector at its +0x10 is the object's place on the map: in the owner's
// 2026-11-28 plot dump PlotContainerModel+0x38 was a PositionModel reading
// (-471.69, 12.69, 101.87), the same triple as the plot description. That is
// exact and cheap, so it is tried before the float-triple search, which stays as
// the fallback for models that keep the vector inline (the loot does).
// True once this frame's dictionary budget is gone. Every walk below asks before
// touching the next object, so no single frame can ever block for long.
static bool snapshot_budget_spent(Ctx& c) {
  return c.snapshot_deadline && GetTickCount64() > c.snapshot_deadline;
}
// A walk that ran out of budget returns a prefix of the dictionary. Merging it
// with the previous list keeps the markers it did not reach instead of blinking
// them off for one refresh.
template <typename Ent>
static void merge_snapshot(std::vector<Ent>& into, const std::vector<Ent>& fresh) {
  if (fresh.empty()) return;
  std::unordered_set<uint64_t> seen;
  seen.reserve(fresh.size() * 2);
  for (const auto& entity : fresh) seen.insert(entity.addr);
  std::vector<Ent> merged;
  merged.reserve(fresh.size() + into.size());
  for (const auto& entity : fresh) merged.push_back(entity);
  for (const auto& entity : into)
    if (!seen.count(entity.addr)) merged.push_back(entity);
  into.swap(merged);
}
// One line per ten seconds per dictionary lane: how many passes ran, how many had
// to be cut short by the budget, and how long the worst one took. If the cuts
// stay high the lane is doing too much work per refresh and its interval has to
// grow; if the worst pass is tiny the budget never bit and this is not the lag.
static void note_snapshot_pass(const char* lane, bool partial, ULONGLONG ms) {
  struct Lane {
    const char* name;
    uint32_t passes;
    uint32_t cuts;
    ULONGLONG worst;
  };
  static Lane lanes[3] = {{"loot", 0, 0, 0}, {"npcs", 0, 0, 0}, {"structs", 0, 0, 0}};
  static ULONGLONG last_log = 0;
  for (auto& entry : lanes) {
    if (std::strcmp(entry.name, lane) != 0) continue;
    ++entry.passes;
    if (partial) ++entry.cuts;
    if (ms > entry.worst) entry.worst = ms;
  }
  const ULONGLONG now = GetTickCount64();
  if (!last_log || now - last_log < 10000) return;
  last_log = now;
  char text[256];
  int used = std::snprintf(text, sizeof(text), "[snap]");
  for (auto& entry : lanes) {
    if (used <= 0 || static_cast<size_t>(used) >= sizeof(text)) break;
    const int wrote = std::snprintf(text + used, sizeof(text) - static_cast<size_t>(used),
                                    " %s=%u passes/%u cut/worst %llums", entry.name,
                                    entry.passes, entry.cuts,
                                    static_cast<unsigned long long>(entry.worst));
    if (wrote <= 0) break;
    used += wrote;
    entry.passes = 0;
    entry.cuts = 0;
    entry.worst = 0;
  }
  log_line("%s\n", text);
}
// Loot names never change for an object, and resolving one costs a scan of the
// object plus one level of children; the same hundred objects were rescanned
// every two seconds. The cache is keyed by address with a generous lifetime.
static void loot_label_from(Ctx& c, uint64_t object, char (&out)[20]);
static void loot_name_cached(Ctx& c, uint64_t object, char (&out)[20]) {
  const ULONGLONG now = GetTickCount64();
  const auto found = c.loot_name_cache.find(object);
  if (found != c.loot_name_cache.end()) {
    if (now - found->second.second < 120000) {
      std::snprintf(out, sizeof(out), "%s", found->second.first.c_str());
      return;
    }
    c.loot_name_cache.erase(found);
  }
  loot_label_from(c, object, out);
  if (out[0]) {
    if (c.loot_name_cache.size() > 2048) c.loot_name_cache.clear();
    c.loot_name_cache.emplace(object, std::make_pair(std::string(out), now));
  }
}
// Rarity is a plain field, not a colour or a name: build 26866884,
// InventoryItemDescription +0x30 RarityItem { 0 NoRare, 1 Common, 2 Uncommon,
// 3 Rare, 4 Epic, 5 Legendary, 6 Exotic }. Disconnect colours loot by it; a name
// alone cannot tell a 30 000 rouble exotic from a lockpick.
static uint8_t loot_rarity_cached(Ctx& c, uint64_t object) {
  if (!c.mem || !nzl::plausible_ptr(object)) return 0;
  const ULONGLONG now = GetTickCount64();
  const auto found = c.loot_rarity_cache.find(object);
  if (found != c.loot_rarity_cache.end() && now - found->second.second < 120000)
    return found->second.first;
  uint8_t rarity = 0;
  const uint64_t description = loot_item_description(c, object);
  if (description && description <= UINT64_MAX - 0x30) {
    if (const auto value = c.mem->i32(description + 0x30)) {
      // NoRare (0) is a real answer - most containers have no item behind them.
      if (*value >= 0 && *value <= 6) rarity = static_cast<uint8_t>(*value);
    }
  }
  if (c.loot_rarity_cache.size() > 2048) c.loot_rarity_cache.clear();
  c.loot_rarity_cache.emplace(object, std::make_pair(rarity, now));
  return rarity;
}
// The dictionaries are not a list of items: the live dump shows
// RandomLootEntityModel, LootNodeEntityModel, PointOfInterestEntityModel and
// AreasInteractStaticEntityModel, and only a quarter of them carry an id string.
// So the label is built from what is really there - the entity model that names
// the object, plus the count held as a primitive string at +0x20 -> +0x10.
static void loot_label_from(Ctx& c, uint64_t object, char (&out)[20]) {
  out[0] = '\0';
  loot_name_from(c, object, out);
  if (out[0]) return;
  if (!c.mem || !nzl::plausible_ptr(object)) return;
  const char* tag = nullptr;
  if (object <= UINT64_MAX - 0x30) {
    const auto model = c.mem->ptr(object + 0x30);
    if (model && nzl::plausible_ptr(*model)) {
      const auto klass = read_klass_name(*c.mem, *model, c.off.il2cpp_class_name);
      if (klass) {
        if (*klass == "RandomLootEntityModel") tag = "ITEM";
        else if (*klass == "LootNodeEntityModel") tag = "NODE";
        else if (*klass == "PointOfInterestEntityModel") tag = "POI";
        else if (*klass == "AreasInteractStaticEntityModel") tag = "ZONE";
      }
    }
  }
  char count[8]{};
  if (object <= UINT64_MAX - 0x20) {
    const auto holder = c.mem->ptr(object + 0x20);
    if (holder && nzl::plausible_ptr(*holder) && *holder <= UINT64_MAX - 0x10) {
      // Round 27: in build 148396544 the +0x20 slot is the object's Description
      // (RandomLootObjectDescription), whose +0x10 string is a spawn-node id like
      // "13" - not an item count. Reading it as a count produced bogus "x13"
      // labels on ground loot. Only treat +0x20 -> +0x10 as a count when the
      // holder is a plain primitive, never a *Description object.
      const auto holder_klass = read_klass_name(*c.mem, *holder, c.off.il2cpp_class_name);
      const bool is_description =
          holder_klass && holder_klass->size() >= 11 &&
          holder_klass->compare(holder_klass->size() - 11, 11, "Description") == 0;
      if (!is_description) {
        const auto value = c.mem->ptr(*holder + 0x10);
        if (value && nzl::plausible_ptr(*value)) {
          const auto text = read_system_string(*c.mem, *value, c.off);
          if (text && text->size() > 0 && text->size() < 5) {
            bool digits = true;
            for (wchar_t ch : *text)
              if (ch < L'0' || ch > L'9') { digits = false; break; }
            if (digits) narrow_text(*text, count, sizeof(count));
          }
        }
      }
    }
  }
  if (tag && count[0]) std::snprintf(out, sizeof(out), "%s x%s", tag, count);
  else if (tag) std::snprintf(out, sizeof(out), "%s", tag);
  else if (count[0]) std::snprintf(out, sizeof(out), "x%s", count);
}
static std::optional<nzl::Vec3f> position_from_child_model(Ctx& c, uint64_t object,
                                                           const nzl::Vec3f& local,
                                                           uint32_t* field_out = nullptr) {
  if (!c.mem || !nzl::plausible_ptr(object)) return std::nullopt;
  // One window read instead of one driver round trip per field. The old loop cost
  // 31 reads per object, and a loot dictionary walks hundreds of objects every
  // second: that is what made the ESP lag once the container and car-crate
  // dictionaries were added.
  std::vector<uint8_t> window(0xF8, 0);
  if (object > UINT64_MAX - 0x10 - window.size()) return std::nullopt;
  if (!c.mem->read(object + 0x10, window.data(), window.size())) return std::nullopt;
  for (uint32_t offset = 0; offset + 8 <= window.size(); offset += 8) {
    uint64_t raw = 0;
    std::memcpy(&raw, window.data() + offset, sizeof(raw));
    if (!nzl::plausible_ptr(raw)) continue;
    const uint32_t field = 0x10 + offset;
    const uint64_t child_ptr = raw;
    const auto child = &child_ptr;
    if (!object_klass_name_is(*c.mem, *child, c.off.il2cpp_class_name, "PositionModel",
                              &c.class_name_cache))
      continue;
    if (*child > UINT64_MAX - 0x10) continue;
    float xyz[3]{};
    if (!c.mem->read(*child + 0x10, xyz, sizeof(xyz))) continue;
    const nzl::Vec3f position{xyz[0], xyz[1], xyz[2]};
    if (!nzl::world_position_plausible(position, local)) continue;
    if (field_out) *field_out = field;
    return position;
  }
  return std::nullopt;
}
static std::optional<nzl::Vec3f> cached_position(Ctx& c, uint64_t object,
                                                 const nzl::Vec3f& local) {
  const ULONGLONG now = GetTickCount64();
  const auto found = c.pos_cache.find(object);
  if (found != c.pos_cache.end() && now - found->second.second < 5000)
    return found->second.first;
  const auto position = position_from_child_model(c, object, local);
  if (!position) return std::nullopt;
  if (c.pos_cache.size() > 4096) c.pos_cache.clear();
  c.pos_cache[object] = {*position, now};
  return position;
}
// Search once per session (and again when the path stops working): walk the two
// field levels the loot models use and keep the first path whose vector passes
// the same validation the runtime reader applies.
static LootPath resolve_loot_path(Ctx& c, uint64_t object,
                                  const nzl::Vec3f& local) {
  LootPath path;
  if (!c.mem || !nzl::plausible_ptr(object)) return path;
  const uint32_t outer_fields[] = {0x10, 0x18, 0x20, 0x28, 0x30, 0x38, 0x40,
                                   0x48, 0x50, 0x58, 0x60, 0x68, 0x70, 0x78,
                                   0x80, 0x88, 0x90, 0x98, 0xA0, 0xA8, 0xB0,
                                   0xD0, 0xE0};
  const uint32_t inner_fields[] = {0x10, 0x18, 0x20, 0x28, 0x30, 0x38, 0x40, 0x48};
  uint8_t blob[0x80]{};
  for (uint32_t field : outer_fields) {
    // A layout search is the most expensive single object there is (23 outer
    // fields by 8 inner ones); if the frame's budget is gone, give up and try
    // again on the next pass instead of stalling the picture.
    if (snapshot_budget_spent(c)) return path;
    if (object > UINT64_MAX - field) break;
    const auto child = c.mem->ptr(object + field);
    if (!child || !nzl::plausible_ptr(*child)) continue;
    if (c.mem->read(*child, blob, sizeof(blob))) {
      for (uint32_t vector = 0; vector + 12 <= sizeof(blob); vector += 4) {
        nzl::Vec3f candidate{};
        std::memcpy(&candidate, blob + vector, 12);
        if (!nzl::world_position_plausible(candidate, local)) continue;
        path.field = field;
        path.inner = 0;
        path.vector = vector;
        path.valid = true;
        return path;
      }
    }
    for (uint32_t inner : inner_fields) {
      if (*child > UINT64_MAX - inner) continue;
      const auto grandchild = c.mem->ptr(*child + inner);
      if (!grandchild || !nzl::plausible_ptr(*grandchild)) continue;
      if (!c.mem->read(*grandchild, blob, sizeof(blob))) continue;
      for (uint32_t vector = 0; vector + 12 <= sizeof(blob); vector += 4) {
        nzl::Vec3f candidate{};
        std::memcpy(&candidate, blob + vector, 12);
        if (!nzl::world_position_plausible(candidate, local)) continue;
        path.field = field;
        path.inner = inner;
        path.vector = vector;
        path.valid = true;
        return path;
      }
    }
  }
  return path;
}
// Town NPCs live in their own dictionary and are not BattleCharacterModel, so
// the player roster never contained them ("белых гражданских не показывает").
// Their boxes are drawn hollow and white so they cannot be mistaken for players.
static std::vector<NpcEnt> snapshot_npcs(Ctx& c, const nzl::Vec3f& local,
                                         bool* partial = nullptr) {
  std::vector<NpcEnt> out;
  const uint32_t offset = c.off.vigilant_npc_dictionary;
  if (!c.mem || !offset || !nzl::plausible_ptr(c.chain.world_entities)) return out;
  if (c.chain.world_entities > UINT64_MAX - offset) return out;
  const auto dict = c.mem->ptr(c.chain.world_entities + offset);
  if (!dict || !nzl::plausible_ptr(*dict)) return out;
  const auto objects = dict_values(c, *dict);
  for (uint64_t object : objects) {
    if (out.size() >= 64) break;
    if (snapshot_budget_spent(c)) { if (partial) *partial = true; break; }
    const auto position = cached_position(c, object, local);
    if (!position) continue;
    const float dx = position->x - local.x;
    const float dy = position->y - local.y;
    const float dz = position->z - local.z;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (dist < 1.0f) continue;
    NpcEnt npc;
    npc.addr = object;
    npc.pos = *position;
    npc.dist = dist;
    npc.from_dictionary = true;
    out.push_back(npc);
  }
  return out;
}
static std::vector<LootEnt> snapshot_loot(Ctx& c, const nzl::Vec3f& local,
                                          bool* partial = nullptr) {
  std::vector<LootEnt> out;
  if (!c.mem || !nzl::plausible_ptr(c.chain.world_entities)) return out;
  // Four kinds, four dictionaries. They were all found in the owner's deep dump
  // of 2026-11-28:
  //   +0xA0 RandomLootObjectModel (ground items), +0xB0 LootNodeModel,
  //   +0x98 StaticLootObjectModel (crates, boxes), +0x1B0 HideObjectModel.
  struct Source { uint32_t offset; uint8_t kind; };
  const Source sources[4] = {
      {c.off.loot_dictionary, 0},
      {c.off.loot_node_dictionary, 1},
      {c.off.static_loot_dictionary, 2},
      {c.off.hide_object_dictionary, 3},
  };
  for (int slot = 0; slot < 4; ++slot) {
    c.loot_dict_objects[slot] = 0;
    const uint32_t offset = sources[slot].offset;
    if (!offset || c.chain.world_entities > UINT64_MAX - offset) continue;
    const auto dict = c.mem->ptr(c.chain.world_entities + offset);
    if (!dict || !nzl::plausible_ptr(*dict)) continue;
    const auto objects = dict_values(c, *dict);
    c.loot_dict_objects[slot] = static_cast<uint32_t>(objects.size());
    if (objects.empty()) continue;

    auto add = [&](const nzl::Vec3f& position, uint64_t object) {
      const float dx = position.x - local.x;
      const float dy = position.y - local.y;
      const float dz = position.z - local.z;
      const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
      // The old filter started at zero, so a marker could sit inside the owner's
      // own feet; nothing real is that close.
      if (dist < 1.5f) return;
      LootEnt entity;
      entity.addr = object;
      entity.pos = position;
      entity.dist = dist;
      entity.kind = sources[slot].kind;
      loot_name_cached(c, object, entity.name);
      entity.rarity = loot_rarity_cached(c, object);
      out.push_back(entity);
    };

    // Exact path first: the PositionModel child. That is where the "лут там, где
    // его нет" markers came from - the float-triple search can lock onto a
    // constant field shared by every object, and then all of them collapse onto
    // one point.
    size_t exact = 0;
    for (uint64_t object : objects) {
      if (exact >= 200) break;
      if (snapshot_budget_spent(c)) { if (partial) *partial = true; break; }
      const auto position = cached_position(c, object, local);
      if (!position) continue;
      add(*position, object);
      ++exact;
    }
    if (exact >= 2) continue;  // the model answered for the whole dictionary

    // Fallback: the layout search, kept for models that store the vector inline.
    if (!c.loot_paths[slot].valid && c.loot_path_attempts[slot] >= 4) continue;
    if (!c.loot_paths[slot].valid) {
      bool gave_up = false;
      for (uint64_t object : objects) {
        if (snapshot_budget_spent(c)) { gave_up = true; if (partial) *partial = true; break; }
        c.loot_paths[slot] = resolve_loot_path(c, object, local);
        if (c.loot_paths[slot].valid) break;
      }
      // An attempt abandoned for time is not a failed attempt: counting it would
      // make the overlay give up on a dictionary it simply never got to finish.
      if (!gave_up)
        c.loot_path_attempts[slot] = c.loot_paths[slot].valid ? 0 : c.loot_path_attempts[slot] + 1;
    }
    if (!c.loot_paths[slot].valid) continue;
    const size_t out_before = out.size();
    size_t failures = 0, resolved = 0;
    for (uint64_t object : objects) {
      if (resolved >= 200) break;
      if (snapshot_budget_spent(c)) { if (partial) *partial = true; break; }
      const auto position = loot_position_from(c, object, local, c.loot_paths[slot]);
      if (!position) { ++failures; continue; }
      const size_t size_before = out.size();
      add(*position, object);
      if (out.size() != size_before) ++resolved;
    }
    // A path that puts three or more objects on the same spot is reading a
    // constant, not a position: throw those markers away and forget the path.
    {
      size_t dropped = 0;
      for (size_t i = out_before; i < out.size(); ++i) {
        size_t same = 0;
        for (size_t j = out_before; j < out.size(); ++j) {
          const float dx = out[i].pos.x - out[j].pos.x;
          const float dz = out[i].pos.z - out[j].pos.z;
          if (dx * dx + dz * dz <= 0.25f) ++same;
        }
        if (same >= 3) ++dropped;
      }
      if (dropped >= 3) {
        out.resize(out_before);
        c.loot_paths[slot] = {};
      }
    }
    if (failures > resolved) c.loot_paths[slot] = {};
  }
  return out;
}
// The car chain is enabled only for the matching build profile. The SDK offsets
// are not live-verified; reject objects unless both model classes and resulting
// world coordinates pass runtime checks.
static std::vector<CarEnt> snapshot_cars(Ctx& c, const nzl::Vec3f& local) {
  std::vector<CarEnt> out;
  if (!c.off.cars_profile_supported || !c.mem || !c.off.cars_dictionary ||
      !c.off.car_transform || !c.off.car_position ||
      !nzl::plausible_ptr(c.chain.world_entities) ||
      c.chain.world_entities > UINT64_MAX - c.off.cars_dictionary ||
      !object_klass_name_is(*c.mem, c.chain.world_entities, c.off.il2cpp_class_name,
                            "WorldEntitiesModel", &c.class_name_cache))
    return out;
  auto dict = c.mem->ptr(c.chain.world_entities + c.off.cars_dictionary);
  if (!dict || !nzl::plausible_ptr(*dict)) return out;
  const auto all_objects = dict_values(c, *dict);
  std::vector<uint64_t> objects;
  objects.reserve(all_objects.size());
  for (uint64_t object : all_objects) {
    if (object_klass_name_is(*c.mem, object, c.off.il2cpp_class_name, "CarModel",
                             &c.class_name_cache))
      objects.push_back(object);
  }
  const size_t count = objects.size();
  std::vector<uint64_t> transforms(count, 0);
  std::vector<nzl::Vec3f> positions(count, nzl::Vec3f{});
  for (size_t base = 0; base < count; base += 32) {
    const uint32_t n = static_cast<uint32_t>(std::min<size_t>(32, count - base));
    std::vector<NaItem> transform_items;
    std::vector<uint8_t> transform_buffer(static_cast<size_t>(n) * 8, 0);
    transform_items.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t object = objects[base + i];
      const bool valid = nzl::plausible_ptr(object) &&
                         object <= UINT64_MAX - c.off.car_transform;
      transform_items.push_back(NaItem{valid ? object + c.off.car_transform : 0,
                                       i * 8, valid ? 8u : 0u});
    }
    if (!NaBatchRead(c.pid, transform_items.data(), n, transform_buffer.data(),
                     static_cast<uint32_t>(transform_buffer.size()))) continue;
    for (uint32_t i = 0; i < n; ++i) {
      uint64_t& transform = transforms[base + i];
      std::memcpy(&transform, transform_buffer.data() + i * 8, 8);
      if (!object_klass_name_is(*c.mem, transform, c.off.il2cpp_class_name,
                                "VehicleTransformModel", &c.class_name_cache))
        transform = 0;
    }

    std::vector<NaItem> position_items;
    std::vector<uint8_t> position_buffer(static_cast<size_t>(n) * 12, 0);
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t transform = transforms[base + i];
      const bool valid = nzl::plausible_ptr(transform) &&
                         transform <= UINT64_MAX - c.off.car_position;
      position_items.push_back(NaItem{valid ? transform + c.off.car_position : 0,
                                      i * 12, valid ? 12u : 0u});
    }
    if (!position_items.empty() &&
        NaBatchRead(c.pid, position_items.data(),
                    static_cast<uint32_t>(position_items.size()), position_buffer.data(),
                    static_cast<uint32_t>(position_buffer.size()))) {
      for (uint32_t i = 0; i < n; ++i) {
        if (!nzl::plausible_ptr(transforms[base + i])) continue;
        float xyz[3]{};
        std::memcpy(xyz, position_buffer.data() + static_cast<size_t>(i) * 12, 12);
        positions[base + i] = {xyz[0], xyz[1], xyz[2]};
      }
    }
  }
  // The car's own model name, read from CarDescription. Two reads per car, on
  // the 250 ms refresh - cheap next to the dictionary walk that found them.
  std::vector<std::string> names(count);
  if (!objects.empty()) {
    const uint32_t car_desc_offset = c.off.car_description ? c.off.car_description : 0x78;
    for (size_t i = 0; i < count; ++i) {
      const uint64_t object = objects[i];
      if (!nzl::plausible_ptr(object) || object > UINT64_MAX - car_desc_offset) continue;
      const auto description = c.mem->ptr(object + car_desc_offset);
      if (!description || !nzl::plausible_ptr(*description) ||
          *description > UINT64_MAX - 0x10)
        continue;
      const auto text_pointer = c.mem->ptr(*description + 0x10);
      if (!text_pointer || !nzl::plausible_ptr(*text_pointer)) continue;
      const auto text = read_system_string(*c.mem, *text_pointer, c.off, 24);
      if (!text || text->size() < 3) continue;
      std::string ascii;
      ascii.reserve(text->size());
      for (wchar_t ch : *text) {
        if (ch == L'_' || ch == L'-') { ascii.push_back(' '); continue; }
        if (ch >= L'a' && ch <= L'z') { ascii.push_back(static_cast<char>(ch - L'a' + L'A')); continue; }
        if ((ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9')) {
          ascii.push_back(static_cast<char>(ch));
          continue;
        }
        ascii.push_back(' ');
      }
      names[i] = ascii;
    }
  }
  for (size_t i = 0; i < positions.size(); ++i) {
    const auto& position = positions[i];
    constexpr float kMaxWorldCoordinate = 1.0e6f;
    if ((position.x == 0 && position.y == 0 && position.z == 0) ||
        !std::isfinite(position.x) || !std::isfinite(position.y) ||
        !std::isfinite(position.z) || std::fabs(position.x) > kMaxWorldCoordinate ||
        std::fabs(position.y) > kMaxWorldCoordinate ||
        std::fabs(position.z) > kMaxWorldCoordinate) continue;
    const float dx = position.x - local.x;
    const float dy = position.y - local.y;
    const float dz = position.z - local.z;
    CarEnt entity;
    entity.pos = position;
    entity.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (i < names.size() && !names[i].empty())
      std::snprintf(entity.name, sizeof(entity.name), "%s", names[i].c_str());
    out.push_back(entity);
  }
  // The SDK transform chain (CarModel+0xC0 -> VehicleTransformModel, +0x38) is
  // from a public dump and produced nothing in the owner's matches, so fall back
  // to the same layout search the loot uses: project nothing, find the triple of
  // floats that is a real place in this scene. Cars then work without that chain.
  // Cars carry a PositionModel as well (same model family as the plots), which is
  // exact; the float-triple search below is only for cars that do not.
  if (out.empty()) {
    for (uint64_t object : objects) {
      const auto position = position_from_child_model(c, object, local);
      if (!position) continue;
      const float dx = position->x - local.x;
      const float dy = position->y - local.y;
      const float dz = position->z - local.z;
      CarEnt entity;
      entity.pos = *position;
      entity.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
      out.push_back(entity);
      if (out.size() >= 200) break;
    }
  }
  if (out.empty()) {
    if (!c.car_scan_path.valid && c.car_scan_attempts < 4) {
      for (uint64_t object : objects) {
        c.car_scan_path = resolve_loot_path(c, object, local);
        if (c.car_scan_path.valid) break;
      }
      c.car_scan_attempts = c.car_scan_path.valid ? 0 : c.car_scan_attempts + 1;
    }
    if (c.car_scan_path.valid) {
      for (uint64_t object : objects) {
        const auto position = loot_position_from(c, object, local, c.car_scan_path);
        if (!position) continue;
        const float dx = position->x - local.x;
        const float dy = position->y - local.y;
        const float dz = position->z - local.z;
        CarEnt entity;
        entity.pos = *position;
        entity.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        out.push_back(entity);
        if (out.size() >= 200) break;
      }
    }
  }
  return out;
}
// Houses and the protection modules on them. Deep-2 gave four dictionaries that
// hold exactly these classes, but none of the models documents a transform, so
// the position is found the same way the loot finds it: a recognised float
// triple inside a child object, resolved once per dictionary and reused.
static std::vector<StructEnt> snapshot_structures(Ctx& c, const nzl::Vec3f& local,
                                                  bool* partial = nullptr) {
  std::vector<StructEnt> out;
  if (!c.mem || !nzl::plausible_ptr(c.chain.world_entities)) return out;
  struct Source { uint32_t offset; uint8_t kind; const char* klass; bool want; };
  const Source sources[kStructureSources] = {
      {c.off.building_dictionary, 0, "BuildingModel", c.show_buildings},
      {c.off.plot_container_dictionary, 0, "PlotContainerModel", c.show_buildings},
      {c.off.plot_dictionary, 0, "PlotModel", c.show_buildings},
      {c.off.security_panel_dictionary, 1, "SecurityPanelModel", c.show_security},
      {c.off.security_alarm_dictionary, 2, "SecurityAlarmModel", c.show_security},
      {c.off.metal_detector_dictionary, 3, "MetalDetectorModel", c.show_security},
      {c.off.container_dictionary, 4, "ContainerModel", c.show_loot},
      {c.off.vehicle_loot_dictionary, 5, "VehicleLootModel", c.show_loot},
  };
  for (int slot = 0; slot < kStructureSources; ++slot) {
    c.struct_dict_objects[slot] = 0;
    if (!sources[slot].offset || !sources[slot].want) continue;
    if (c.chain.world_entities > UINT64_MAX - sources[slot].offset) continue;
    const auto dict = c.mem->ptr(c.chain.world_entities + sources[slot].offset);
    if (!dict || !nzl::plausible_ptr(*dict)) continue;
    const auto values = dict_values(c, *dict);
    c.struct_dict_objects[slot] = static_cast<uint32_t>(values.size());
    std::vector<uint64_t> objects;
    for (uint64_t object : values) {
      if (object_klass_name_is(*c.mem, object, c.off.il2cpp_class_name, sources[slot].klass,
                               &c.class_name_cache))
        objects.push_back(object);
    }
    if (objects.empty()) continue;
    // PositionModel first, for every object, and only then the layout search.
    // This used to be gated on a valid layout path, so a dictionary whose objects
    // all carry PositionModel (the plots on player bases do) was skipped whole:
    // that is why houses outside town never appeared.
    auto add_position = [&](const nzl::Vec3f& position, uint64_t object) {
      const float dx = position.x - local.x;
      const float dy = position.y - local.y;
      const float dz = position.z - local.z;
      StructEnt entity;
      entity.addr = object;
      entity.pos = position;
      entity.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
      entity.kind = sources[slot].kind;
      out.push_back(entity);
    };
    size_t exact = 0;
    std::vector<uint64_t> remaining;
    for (uint64_t object : objects) {
      if (exact >= 200) break;
      if (snapshot_budget_spent(c)) { if (partial) *partial = true; break; }
      const auto position = cached_position(c, object, local);
      if (!position) { remaining.push_back(object); continue; }
      add_position(*position, object);
      ++exact;
    }
    if (remaining.empty()) continue;
    if (!c.struct_paths[slot].valid && c.struct_attempts[slot] < 6) {
      bool gave_up = false;
      for (uint64_t object : remaining) {
        if (snapshot_budget_spent(c)) { gave_up = true; if (partial) *partial = true; break; }
        c.struct_paths[slot] = resolve_loot_path(c, object, local);
        if (c.struct_paths[slot].valid) break;
      }
      if (!gave_up)
        c.struct_attempts[slot] = c.struct_paths[slot].valid ? 0 : c.struct_attempts[slot] + 1;
    }
    if (!c.struct_paths[slot].valid) continue;
    size_t resolved = 0, attempts = 0, position_models = exact;
    for (uint64_t object : remaining) {
      if (resolved >= 200 || attempts >= 400) break;
      if (snapshot_budget_spent(c)) { if (partial) *partial = true; break; }
      ++attempts;
      const auto position = loot_position_from(c, object, local, c.struct_paths[slot]);
      if (!position) continue;
      const float dx = position->x - local.x;
      const float dy = position->y - local.y;
      const float dz = position->z - local.z;
      StructEnt entity;
      entity.addr = object;
      entity.pos = *position;
      entity.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
      entity.kind = sources[slot].kind;
      out.push_back(entity);
      ++resolved;
    }
    // If nothing resolves any more the layout moved; drop the path and find it
    // again on the next pass instead of drawing ghosts.
    if (resolved == 0) c.struct_paths[slot] = {};
    // Nothing else to do: when every object came through PositionModel the
    // layout search never ran, which is the normal case on a plot map.
    (void)position_models;
  }
  // Name a container after itself instead of leaving "CONTAINER" on every box.
  // The id sits in the same PrimitiveModel -> ReferenceData -> Description place
  // as the role, containers are static, and the count is capped so a full
  // warehouse cannot turn one snapshot into thousands of driver reads.
  int named_structures = 0;
  for (auto& entity : out) {
    if (named_structures >= 60) break;
    if (entity.kind != 4 && entity.kind != 5) continue;
    if (entity.name[0] || !nzl::plausible_ptr(entity.addr)) continue;
    ++named_structures;
    const auto id = primitive_description_id(c, entity.addr);
    if (!id || id->empty()) continue;
    size_t written = 0;
    for (wchar_t ch : *id) {
      if (written + 1 >= sizeof(entity.name)) break;
      const wchar_t upper =
          (ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - L'a' + L'A') : ch;
      entity.name[written++] = upper == L'_' ? ' ' : (upper < 128 ? static_cast<char>(upper) : '?');
    }
    entity.name[written] = '\0';
    if (written + 1 >= sizeof(entity.name)) {
      for (int i = static_cast<int>(written) - 1; i > 0; --i)
        if (entity.name[i] == ' ') { entity.name[i] = '\0'; break; }
    }
  }
  return out;
}
// Settings persistence: nzl_settings.ini next to the exe, written on
// every menu change, read at startup.
static std::string settings_path() {
  char exe[MAX_PATH] = {};
  GetModuleFileNameA(nullptr, exe, MAX_PATH);
  std::string p = exe;
  size_t slash = p.find_last_of("\\/");
  return (slash == std::string::npos ? std::string("nzl_settings.ini") : p.substr(0, slash + 1) + "nzl_settings.ini");
}
// The overlay used to write only to stdout, so running nzl_overlay.exe by hand
// left no log at all - the owner could not send one ("NZL_overlay.txt хз где
// взять"). Everything worth keeping now also goes to nzl_overlay.txt next to the
// executable, and F10 writes a BMP of the screen so the geometry log and a picture
// always belong to the same frame.
static FILE* g_overlay_log = nullptr;
static std::string exe_folder() {
  char exe[MAX_PATH] = {};
  GetModuleFileNameA(nullptr, exe, MAX_PATH);
  std::string path = exe;
  const size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}
// Where the log and the screenshot go. The exe folder is the obvious place,
// but it can be read-only (Program Files, a synced folder, an antivirus), and
// then the file silently never appears - which is exactly what the owner
// reported ("чет он не записал никуда nzl_overlay.txt"). So: exe folder first,
// then %LOCALAPPDATA%\NZL, then %TEMP%, and the chosen path is printed to the
// console and written as the second line of the log.
static std::string g_artifact_folder;
static std::string fallback_folder(const char* variable, const char* sub) {
  char buffer[MAX_PATH] = {};
  const DWORD length = GetEnvironmentVariableA(variable, buffer, MAX_PATH);
  if (!length || length >= MAX_PATH) return std::string();
  std::string folder = buffer;
  for (char& ch : folder)
    if (ch == '/') ch = '\\';
  if (sub && *sub) {
    folder += "\\";
    folder += sub;
    CreateDirectoryA(folder.c_str(), nullptr);
  }
  return folder;
}
static void open_overlay_log() {
  std::string path;
  const char* tried[3] = {"exe folder", "%LOCALAPPDATA%" "\\" "NZL", "%TEMP%"};
  const std::string folders[3] = {exe_folder(), fallback_folder("LOCALAPPDATA", "NZL"),
                                  fallback_folder("TEMP", nullptr)};
  for (int i = 0; i < 3 && !g_overlay_log; ++i) {
    if (folders[i].empty()) continue;
    path = folders[i] + "nzl_overlay.txt";
    g_overlay_log = std::fopen(path.c_str(), "w");
    if (g_overlay_log) {
      g_artifact_folder = folders[i];
      break;
    }
    std::fprintf(stderr, "[NZL] cannot write %s (%s), trying next location\n",
                 path.c_str(), tried[i]);
  }
  if (!g_overlay_log) return;
  std::printf("[NZL] log: %s\n", path.c_str());
  std::fflush(stdout);
  // No setvbuf: with a null buffer and size 0 the stream can end up unusable and
  // every later write is silently dropped, which is exactly the "0 byte log" the
  // owner saw. Every write is followed by an explicit fflush instead.
  std::fputs("NZL overlay opening\n", g_overlay_log);
  std::fflush(g_overlay_log);
  SYSTEMTIME st{};
  GetLocalTime(&st);
  std::fprintf(g_overlay_log,
               "NZL overlay %04u-%02u-%02uT%02u:%02u:%02u build=%s source=%s\n",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
#ifdef NZL_BUILD_TAG
               NZL_BUILD_TAG
#else
               "dev"
#endif
               , NZL_SOURCE_ID);
  std::fprintf(g_overlay_log, "[log] %s\n", path.c_str());
  {
    // "build=dev" is what the owner's logs always say, because CMake only finds
    // git when it is in PATH on his machine. The exe's own write time is the one
    // fact that ties a log to a binary: it can be compared with the file on disk
    // without asking anybody which copy ran.
    wchar_t module[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, module, MAX_PATH)) {
      std::string narrow;
      for (const wchar_t* ch = module; *ch && narrow.size() < MAX_PATH; ++ch)
        narrow.push_back(*ch < 128 ? static_cast<char>(*ch) : '?');
      WIN32_FILE_ATTRIBUTE_DATA info{};
      if (GetFileAttributesExW(module, GetFileExInfoStandard, &info)) {
        SYSTEMTIME built{};
        FILETIME local{};
        if (FileTimeToLocalFileTime(&info.ftLastWriteTime, &local) &&
            FileTimeToSystemTime(&local, &built)) {
          std::fprintf(g_overlay_log, "[exe] %s built %04u-%02u-%02u %02u:%02u\n",
                       narrow.c_str(), built.wYear, built.wMonth, built.wDay,
                       built.wHour, built.wMinute);
          // First line of the console, before any status: a pasted log has to say
          // which binary produced it. On 2026-12-01 two pastes came from an exe
          // built from no commit of this repository and nobody could tell.
          std::printf("[NZL %s] exe %s built %04u-%02u-%02u %02u:%02u\n", NZL_SOURCE_ID,
                      narrow.c_str(), built.wYear, built.wMonth, built.wDay, built.wHour,
                      built.wMinute);
          std::fflush(stdout);
        }
      }
    }
  }
  std::fflush(g_overlay_log);
}
static void log_line(const char* fmt, ...);
// FieldInfo layout measured once per session by anchor_classes(), reused by
// retune_chain() below. Zero when the measurement failed, which is exactly the
// gate retune_chain checks.
static na_il2cpp_pe g_il2cpp_pe{};
static na_il2cpp_fieldinfo g_il2cpp_fields{};
static NA_U32 g_il2cpp_name_off = 0;
static bool g_il2cpp_ready = false;
// Which chain stages were confirmed on the live object graph, and the build the
// measurements belong to. Both feed nzl_profile_cache.ini.
static NA_U32 g_chain_resolved_mask = 0;
static uint64_t g_measured_build_size = 0;
static std::string g_measured_build_sha;
static NA_U32 g_measured_build_stamp = 0;
static uint64_t g_type_slot_rva[7] = {0, 0, 0, 0, 0, 0, 0};
static bool g_type_slot_rva_valid[7] = {false, false, false, false, false, false, false};
static bool g_cache_loaded = false;
// What the last successful cache_load() applied. cache_save() merges from it so a
// session that reused the profile RVAs (no anchor, no slot measurement) does not
// erase the slot RVAs a previous session measured.
static na_cached_profile g_cache_data{};
static bool g_cache_data_valid = false;
static bool g_cache_saved_classes = false;
static bool g_cache_saved_chain = false;

// ---------------------------------------------------------------------------
// Mirror the log into the folder the owner syncs (Dropbox / OneDrive / Yandex).
//
// A pasted line is not evidence: the last one came from an exe built from no
// commit of this repository. A file the binary wrote itself, under the version it
// prints, is. Throttled to once every 10 s and always at exit, because copying a
// few KB into a synced folder on every status change would be its own bug.
static std::string g_mirror_folder;
static bool g_mirror_checked = false;
static ULONGLONG g_mirror_last = 0;
static void mirror_log(bool force) {
  if (!g_mirror_checked) {
    g_mirror_checked = true;
    char folder[MAX_PATH * 2] = {};
    char env[64] = {};
    if (nzl_diag_mirror_folder(folder, sizeof(folder), env, sizeof(env))) {
      g_mirror_folder = folder;
      log_line("[diag] logs mirror to %s (via %s)\n", g_mirror_folder.c_str(), env);
    } else {
      log_line("[diag] no synced folder found; logs stay in %s\n",
               g_artifact_folder.empty() ? "<unknown>" : g_artifact_folder.c_str());
    }
  }
  if (g_mirror_folder.empty()) return;
  const ULONGLONG now = GetTickCount64();
  if (!force && now - g_mirror_last < 10000) return;
  g_mirror_last = now;
  if (g_overlay_log) std::fflush(g_overlay_log);
  const std::string source = g_artifact_folder + "nzl_overlay.txt";
  nzl_diag_copy(source.c_str(), g_mirror_folder.c_str(), "nzl_overlay.txt");
}

// ---------------------------------------------------------------------------
// The measured profile, persisted between sessions (na_profile_cache.h).
//
// Round 18 made the build-dependent numbers measurable; this is what stops the
// tool from measuring them again on every launch and, more to the point, what
// makes a fix survive: the owner runs `NZL.bat fix` once, the probe writes
// nzl_profile_cache.ini next to nzl_overlay.txt, and the overlay picks the same
// numbers up on the next start without a single log being pasted anywhere.
//
// The cache is applied only when its build key matches the GameAssembly.dll on
// disk - SHA-256 alone is enough, size alone never is (a repack keeps the size).
// A mismatch discards the whole file; half a profile from another build is
// worse than no profile.
static const char* const kChainStageNames[NA_CHAIN_STAGES] = {
    "Game.GameModel", "GameModel._battleModel", "BattleModel.BattleEntitiesModel",
    "BattleEntitiesModel._worldEntitiesModel", "WorldEntitiesModel._characters",
    "BattleModel.BattleCameraModel", "BattleEntitiesModel._models"};
static uint32_t* chain_slot(nzl::Offsets& off, size_t stage) {
  switch (stage) {
    case 0: return &off.game_model;
    case 1: return &off.game_battle;
    case 2: return &off.battle_entities;
    case 3: return &off.battle_world;
    case 4: return &off.wem_battle_chars;
    case 5: return &off.battle_camera;
    case 6: return &off.battle_entities_models;
    default: return nullptr;
  }
}

static std::string profile_cache_path() {
  return g_artifact_folder.empty() ? std::string()
                                   : g_artifact_folder + "nzl_profile_cache.ini";
}

// Returns true when a measurement was applied to `off`. Everything is logged
// with the [cache] tag so one glance at nzl_overlay.txt says whether the session
// ran on measured numbers or on the compiled-in profile.
static bool cache_load(nzl::Offsets& off) {
  const std::string path = profile_cache_path();
  if (path.empty()) return false;
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) {
    log_line("[cache] none at %s - numbers will be measured and saved\n", path.c_str());
    return false;
  }
  char text[NA_CACHE_MAX_BYTES + 1] = {0};
  const size_t got = std::fread(text, 1, NA_CACHE_MAX_BYTES, f);
  std::fclose(f);
  na_cached_profile cache{};
  if (!na_cache_read(text, static_cast<NA_U32>(got), &cache)) {
    log_line("[cache] unreadable (%zu bytes) - ignored, will be rewritten\n", got);
    return false;
  }
  if (!na_cache_matches_build(&cache, g_measured_build_size, g_measured_build_sha.c_str(),
                              g_measured_build_stamp)) {
    log_line("[cache] not applied: %s (cache size=%llu sha=%.12s; live size=%llu sha=%.12s) "
             "- the next measurement overwrites it\n",
             na_cache_mismatch_reason(&cache, g_measured_build_size,
                                      g_measured_build_sha.c_str(), g_measured_build_stamp),
             static_cast<unsigned long long>(cache.build_size), cache.build_sha,
             static_cast<unsigned long long>(g_measured_build_size),
             g_measured_build_sha.c_str());
    return false;
  }
  size_t applied = 0;
  if (cache.flags & NA_CACHE_HAS_CLASS_NAME) {
    off.il2cpp_class_name = cache.class_name_off;
    ++applied;
  }
  if (cache.flags & NA_CACHE_HAS_FIELDS) {
    g_il2cpp_fields.class_fields_off = cache.field_array_off;
    g_il2cpp_fields.stride = cache.field_stride;
    g_il2cpp_fields.name_off = cache.field_name_off;
    g_il2cpp_fields.offset_off = cache.field_offset_off;
    g_il2cpp_fields.name_evidence = cache.field_evidence;
    g_il2cpp_fields.offset_evidence = cache.field_evidence;
    g_il2cpp_fields.stride_evidence = cache.field_evidence;
    g_il2cpp_name_off = cache.field_name_off;
    g_il2cpp_ready = true;
    ++applied;
    log_line("[cache] field layout: klass->fields=+0x%X sizeof(FieldInfo)=0x%X "
             "name=+0x%X offset=+0x%X\n",
             static_cast<unsigned>(cache.field_array_off),
             static_cast<unsigned>(cache.field_stride),
             static_cast<unsigned>(cache.field_name_off),
             static_cast<unsigned>(cache.field_offset_off));
  }
  if (cache.flags & NA_CACHE_HAS_TYPES) {
    for (size_t i = 0; i < NA_CACHE_TYPE_SLOTS; ++i) {
      if (!cache.type_rva[i]) continue;
      g_type_slot_rva[i] = cache.type_rva[i];
      g_type_slot_rva_valid[i] = true;
    }
    ++applied;
  }
  if ((cache.flags & NA_CACHE_HAS_CHAIN) && cache.chain_resolved) {
    unsigned stages = 0;
    for (size_t i = 0; i < NA_CHAIN_STAGES; ++i) {
      if (!(cache.chain_resolved & (1u << i))) continue;
      uint32_t* const slot = chain_slot(off, i);
      if (!slot) continue;
      const uint32_t was = *slot;
      *slot = static_cast<uint32_t>(cache.chain[i]);
      if (was != *slot)
        log_line("[cache] chain %-30s = +0x%X (profile said 0x%X)\n", kChainStageNames[i],
                 static_cast<unsigned>(*slot), static_cast<unsigned>(was));
      ++stages;
    }
    g_chain_resolved_mask |= cache.chain_resolved;
    ++applied;
    log_line("[cache] chain: %u of %u stage(s) from the saved profile\n", stages,
             static_cast<unsigned>(NA_CHAIN_STAGES));
  }
  g_cache_data = cache;
  g_cache_data_valid = true;
  log_line("[cache] HIT %s (%u group(s) applied, build size=%llu sha=%s)\n", path.c_str(),
           static_cast<unsigned>(applied),
           static_cast<unsigned long long>(cache.build_size), cache.build_sha);
  return applied != 0;
}

// Writes what this session measured, keyed by the build it was measured on.
// Called once, after the classes are anchored and the chain is resolved.
static void cache_save(const nzl::Offsets& off) {
  const std::string path = profile_cache_path();
  if (path.empty() || !g_measured_build_size) return;
  na_cached_profile cache{};
  na_cache_invalidate(&cache);
  cache.build_size = g_measured_build_size;
  cache.build_timestamp = g_measured_build_stamp;
  for (size_t i = 0; i < NA_CACHE_SHA_HEX && i < g_measured_build_sha.size(); ++i)
    cache.build_sha[i] = g_measured_build_sha[i];
  {
    bool any = false;
    for (size_t i = 0; i < NA_CACHE_TYPE_SLOTS; ++i) {
      if (g_type_slot_rva_valid[i])
        cache.type_rva[i] = g_type_slot_rva[i];
      else if (g_cache_data_valid)
        cache.type_rva[i] = g_cache_data.type_rva[i];   // keep what an earlier run found
      any = any || cache.type_rva[i] != 0;
    }
    if (any) cache.flags |= NA_CACHE_HAS_TYPES;
  }
  if (off.il2cpp_class_name) {
    cache.class_name_off = off.il2cpp_class_name;
    cache.flags |= NA_CACHE_HAS_CLASS_NAME;
  }
  if (g_il2cpp_ready) {
    cache.field_array_off = g_il2cpp_fields.class_fields_off;
    cache.field_stride = g_il2cpp_fields.stride;
    cache.field_name_off = g_il2cpp_fields.name_off;
    cache.field_offset_off = g_il2cpp_fields.offset_off;
    cache.field_evidence = g_il2cpp_fields.name_evidence > g_il2cpp_fields.offset_evidence
                               ? g_il2cpp_fields.name_evidence
                               : g_il2cpp_fields.offset_evidence;
    cache.flags |= NA_CACHE_HAS_FIELDS;
  }
  if (g_chain_resolved_mask) {
    for (size_t i = 0; i < NA_CHAIN_STAGES; ++i) {
      const uint32_t* slot = chain_slot(const_cast<nzl::Offsets&>(off), i);
      cache.chain[i] = slot ? static_cast<NA_I32>(*slot) : 0;
    }
    cache.chain_resolved = g_chain_resolved_mask;
    cache.flags |= NA_CACHE_HAS_CHAIN;
  }
  if (!cache.flags) return;
  char text[NA_CACHE_MAX_BYTES] = {0};
  const NA_U32 used = na_cache_write(&cache, text, sizeof(text));
  if (!used) {
    log_line("[cache] not written: %u flag(s) do not fit %u bytes\n",
             static_cast<unsigned>(cache.flags), static_cast<unsigned>(sizeof(text)));
    return;
  }
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) {
    log_line("[cache] cannot write %s\n", path.c_str());
    return;
  }
  std::fwrite(text, 1, used, f);
  std::fclose(f);
  log_line("[cache] saved %u bytes to %s (flags=0x%X)\n", static_cast<unsigned>(used),
           path.c_str(), static_cast<unsigned>(cache.flags));
}

// A crash used to leave nothing behind but a missing file. These two handlers
// put the reason in the log: the exception code and address for an access
// violation, the message for an uncaught C++ exception.
static LONG WINAPI overlay_crash_filter(EXCEPTION_POINTERS* info) {
  const auto* record = info ? info->ExceptionRecord : nullptr;
  log_line("[fatal] unhandled exception code=0x%08lX address=%p\n",
           record ? record->ExceptionCode : 0ul, record ? record->ExceptionAddress : nullptr);
  if (g_overlay_log) std::fflush(g_overlay_log);
  return EXCEPTION_CONTINUE_SEARCH;
}
static void overlay_terminate_handler() {
  log_line("[fatal] std::terminate - an exception escaped the overlay\n");
  if (g_overlay_log) std::fflush(g_overlay_log);
  std::abort();
}
static void log_line(const char* fmt, ...) {
  char buffer[1200];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(buffer, sizeof(buffer), fmt, args);
  va_end(args);
  char line[1248];
  SYSTEMTIME st;
  GetLocalTime(&st);
  std::snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u %s", st.wHour, st.wMinute,
                st.wSecond, st.wMilliseconds, buffer);
  std::fputs(line, stdout);
  std::fflush(stdout);
  if (g_overlay_log) {
    std::fputs(line, g_overlay_log);
    std::fflush(g_overlay_log);
  }
}
static void save_screen_bmp() {
  const int width = GetSystemMetrics(SM_CXSCREEN);
  const int height = GetSystemMetrics(SM_CYSCREEN);
  if (width <= 0 || height <= 0) return;
  HDC screen = GetDC(nullptr);
  if (!screen) return;
  HDC memory = CreateCompatibleDC(screen);
  HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
  if (!memory || !bitmap) {
    if (bitmap) DeleteObject(bitmap);
    if (memory) DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return;
  }
  HGDIOBJ old = SelectObject(memory, bitmap);
  BitBlt(memory, 0, 0, width, height, screen, 0, 0, SRCCOPY);
  SelectObject(memory, old);
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;  // top-down rows
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4, 0);
  const int rows = GetDIBits(memory, bitmap, 0, static_cast<UINT>(height), pixels.data(),
                             &info, DIB_RGB_COLORS);
  DeleteObject(bitmap);
  DeleteDC(memory);
  ReleaseDC(nullptr, screen);
  if (rows == 0) return;
  const std::string path =
      (g_artifact_folder.empty() ? exe_folder() : g_artifact_folder) + "nzl_shot.bmp";
  FILE* file = std::fopen(path.c_str(), "wb");
  if (!file) return;
  BITMAPFILEHEADER header{};
  header.bfType = 0x4D42;
  header.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
  header.bfSize = header.bfOffBits + static_cast<DWORD>(pixels.size());
  std::fwrite(&header, sizeof(header), 1, file);
  std::fwrite(&info.bmiHeader, sizeof(BITMAPINFOHEADER), 1, file);
  std::fwrite(pixels.data(), 1, pixels.size(), file);
  std::fclose(file);
  // Full path, so the file can be found without guessing where the overlay runs
  // from: "пришлите bmp" failed three times because nobody could locate it.
  log_line("[shot] %dx%d -> %s\n", width, height, path.c_str());
}
static void save_settings(Ctx& c) {
  FILE* f = std::fopen(settings_path().c_str(), "w");
  if (!f) return;
  std::fprintf(f, "fov=%.1f\nmax_dist=%.1f\nradar_range=%.1f\naim_fov=%.1f\naim_smooth=%.1f\nhead_height=%.2f\n",
               c.fov, c.max_dist, c.radar_range, c.aim_fov, c.aim_smooth, c.head_height_m);
  std::fprintf(f, "foot_offset=%.2f\nshoulder_half=%.3f\nloot_range=%.0f\n",
               c.foot_offset_m, static_cast<double>(c.shoulder_half_m), c.loot_range_m);
  std::fprintf(f, "aim_head_lift=%.3f\n", static_cast<double>(c.aim_head_lift_m));
  std::fprintf(f, "auto_fov=%d\nfov_mode=%d\nproj_scale_x=%.3f\nproj_scale_y=%.3f\ncam_lead_frames=%d\ncam_predict=%d\ncam_lead_bias_ms=%.1f\neye_offset_m=%.3f\nsettings_rev=%d\nrole_colors=%d\nbox_corners=%d\naim_random=%d\naim_skip_vehicle=%d\naim_vehicles=%d\naim_react_ms=%.0f\naim_jitter_px=%.1f\naim_lead_ms=%.0f\naim_visible_only=%d\nshow_dead=%d\nboxes=%d\nskeleton=%d\nlabels=%d\nhp=%d\narmor=%d\nroles=%d\nloot=%d\ncars=%d\nradar=%d\ntracers=%d\naim=%d\nbasis_quat=%d\nvisible_only=%d\naim_bone=%d\naim_key=%d\nmenu_key=%d\n",
               c.auto_fov, c.fov_mode, static_cast<double>(c.proj_scale_x),
               static_cast<double>(c.proj_scale_y), c.cam_lead_frames,
               c.cam_predict ? 1 : 0, static_cast<double>(c.cam_lead_bias_ms),
               static_cast<double>(c.eye_offset_m), c.settings_rev, c.role_colors,
               c.box_corners, c.aim_random, c.aim_skip_vehicle, c.aim_vehicles ? 1 : 0,
               c.aim_react_ms, c.aim_jitter_px, c.aim_lead_ms, c.aim_visible_only ? 1 : 0,
               c.show_dead, c.show_boxes, c.show_skeleton, c.show_text, c.show_hp, c.show_armor,
               c.show_roles, c.show_loot, c.show_cars, c.show_radar, c.tracers, c.aim,
               c.basis_quat, c.visible_only, c.aim_bone, c.aim_key, c.menu_key);
  std::fprintf(f, "buildings=%d\nsecurity=%d\nfriend_colors=%d\nhide_self=%d\n",
               c.show_buildings ? 1 : 0, c.show_security ? 1 : 0, c.friend_colors ? 1 : 0,
               c.hide_self ? 1 : 0);
  std::fprintf(f, "npcs=%d\nradar_players_only=%d\ndiag_log=%d\nlobby_list=%d\n"
               "big_map=%d\nmap_on_m=%d\nmap_range=%.0f\n"
               "radar_x=%d\nradar_y=%d\nradar_size=%d\nlobby_x=%d\nlobby_y=%d\nlobby_rows=%d\n"
               "self_hud=%d\n",
               c.show_npcs ? 1 : 0, c.radar_players_only ? 1 : 0, c.diag_log ? 1 : 0,
               c.show_lobby ? 1 : 0, c.show_big_map ? 1 : 0, c.map_on_m ? 1 : 0,
               c.map_range_m, c.radar_x, c.radar_y, c.radar_size, c.lobby_x, c.lobby_y,
               c.lobby_rows, c.show_self_hud ? 1 : 0);
  std::fprintf(f, "show_status=%d\n", c.show_status ? 1 : 0);
  // One line per friend: the list is a nickname list, so it cannot go into the
  // numeric block above.
  for (const auto& name : c.friends) std::fprintf(f, "friend=%s\n", name.c_str());
  if (!c.friend_tag.empty()) std::fprintf(f, "friend_tag=%s\n", c.friend_tag.c_str());
  std::fclose(f);
}
static void load_settings(Ctx& c) {
  FILE* f = std::fopen(settings_path().c_str(), "r");
  if (!f) return;
  char line[128];
  while (std::fgets(line, sizeof(line), f)) {
    // Friend lines are names, not numbers, so they are read before sscanf gets
    // a chance to reject them.
    if (std::strncmp(line, "friend_tag=", 11) == 0) {
      std::string tag = line + 11;
      while (!tag.empty() && (tag.back() == '\n' || tag.back() == '\r' || tag.back() == ' '))
        tag.pop_back();
      c.friend_tag = ascii_lower(tag);
      continue;
    }
    if (std::strncmp(line, "friend=", 7) == 0) {
      std::string name = line + 7;
      while (!name.empty() && (name.back() == '\n' || name.back() == '\r' || name.back() == ' '))
        name.pop_back();
      if (name.empty() || c.friends.size() >= 32) continue;
      name = ascii_lower(name);
      bool duplicate = false;
      for (const auto& existing : c.friends)
        if (existing == name) duplicate = true;
      if (!duplicate) c.friends.push_back(name);
      continue;
    }
    char key[64]; double val;
    if (std::sscanf(line, "%63[^=]=%lf", key, &val) != 2) continue;
    std::string k = key;
    if (k == "head_height") c.head_height_m = std::clamp((float)val, 1.2f, 3.4f);
    else if (k == "shoulder_half") c.shoulder_half_m = std::clamp((float)val, 0.12f, 0.70f);
    else if (k == "foot_offset") c.foot_offset_m = std::clamp((float)val, -1.2f, 0.6f);
    else if (k == "loot_range") c.loot_range_m = std::clamp((float)val, 25.0f, 600.0f);
    else if (k == "fov") c.fov = (float)val; else if (k == "max_dist") c.max_dist = (float)val;
    else if (k == "radar_range") c.radar_range = (float)val; else if (k == "aim_fov") c.aim_fov = (float)val;
    else if (k == "aim_smooth") c.aim_smooth = (float)val;
    else if (k == "show_dead") c.show_dead = val != 0; else if (k == "boxes") c.show_boxes = val != 0;
    else if (k == "skeleton") c.show_skeleton = val != 0; else if (k == "labels") c.show_text = val != 0;
    else if (k == "hp") c.show_hp = val != 0; else if (k == "armor") c.show_armor = val != 0;
    else if (k == "roles") c.show_roles = val != 0; else if (k == "loot") c.show_loot = val != 0;
    else if (k == "cars") c.show_cars = val != 0; else if (k == "radar") c.show_radar = val != 0;
    else if (k == "tracers") c.tracers = val != 0; else if (k == "aim") c.aim = val != 0;
    else if (k == "auto_fov") c.auto_fov = val != 0;
    else if (k == "fov_mode") c.fov_mode = val < 0 ? 0 : (val > 2 ? 2 : val);
    else if (k == "proj_scale_x") c.proj_scale_x = std::clamp((float)val, 0.4f, 2.5f);
    else if (k == "proj_scale_y") c.proj_scale_y = std::clamp((float)val, 0.4f, 2.5f);
    else if (k == "cam_lead_frames") c.cam_lead_frames = (int)std::clamp((float)val, 0.0f, 3.0f);
    else if (k == "cam_predict") c.cam_predict = val != 0;
    else if (k == "cam_lead_bias_ms") c.cam_lead_bias_ms = (float)std::clamp((float)val, -30.0f, 30.0f);
    else if (k == "eye_offset_m") c.eye_offset_m = std::clamp((float)val, -4.0f, 4.0f);
    else if (k == "settings_rev") c.settings_rev = (int)val;
    else if (k == "shoulder_half") c.shoulder_half_m = std::clamp((float)val, 0.12f, 0.70f);
    else if (k == "role_colors") c.role_colors = val != 0;
    else if (k == "box_corners") c.box_corners = val != 0;
    else if (k == "aim_random") c.aim_random = val != 0;
    else if (k == "aim_skip_vehicle") c.aim_skip_vehicle = val != 0;
    else if (k == "aim_vehicles") c.aim_vehicles = val != 0;
    else if (k == "aim_react_ms") c.aim_react_ms = std::clamp((float)val, 0.0f, 1000.0f);
    else if (k == "aim_jitter_px") c.aim_jitter_px = std::clamp((float)val, 0.0f, 20.0f);
    else if (k == "aim_lead_ms") c.aim_lead_ms = std::clamp((float)val, 0.0f, 300.0f);
    else if (k == "aim_head_lift") c.aim_head_lift_m = std::clamp((float)val, -0.10f, 0.20f);
    else if (k == "aim_visible_only") c.aim_visible_only = val != 0;
    else if (k == "basis_quat") c.basis_quat = val != 0; else if (k == "visible_only") c.visible_only = val != 0;
    else if (k == "aim_bone") c.aim_bone = std::clamp((int)val, 0, 9); else if (k == "aim_key") c.aim_key = std::clamp((int)val, 0, 3);
    else if (k == "menu_key") c.menu_key = std::clamp((int)val, 0, 3);
    else if (k == "buildings") c.show_buildings = val != 0;
    else if (k == "security") c.show_security = val != 0;
    else if (k == "friend_colors") c.friend_colors = val != 0;
    else if (k == "hide_self") c.hide_self = val != 0;
    else if (k == "npcs") c.show_npcs = val != 0;
    else if (k == "radar_players_only") c.radar_players_only = val != 0;
    else if (k == "lobby_list") c.show_lobby = val != 0;
    else if (k == "big_map") c.show_big_map = val != 0;
    else if (k == "map_on_m") c.map_on_m = val != 0;
    else if (k == "map_range") c.map_range_m = (float)val;
    else if (k == "radar_x") c.radar_x = static_cast<int>(val);
    else if (k == "radar_y") c.radar_y = static_cast<int>(val);
    else if (k == "radar_size") c.radar_size = static_cast<int>(val);
    else if (k == "lobby_x") c.lobby_x = static_cast<int>(val);
    else if (k == "lobby_y") c.lobby_y = static_cast<int>(val);
    else if (k == "lobby_rows") c.lobby_rows = static_cast<int>(val);
    else if (k == "self_hud") c.show_self_hud = val != 0;
    else if (k == "diag_log") c.diag_log = val != 0;
    else if (k == "show_status") c.show_status = val != 0;
  }
  c.fov = std::clamp(c.fov, 30.0f, 140.0f);
  c.max_dist = std::clamp(c.max_dist, 25.0f, 1500.0f);
  c.aim_fov = std::clamp(c.aim_fov, 30.0f, 600.0f);
  c.aim_smooth = std::clamp(c.aim_smooth, 1.0f, 20.0f);
  c.radar_range = std::clamp(c.radar_range, 30.0f, 500.0f);
  c.map_range_m = std::clamp(c.map_range_m, 100.0f, 1500.0f);
  c.radar_size = std::clamp(c.radar_size, 70, 240);
  c.lobby_rows = std::clamp(c.lobby_rows, 4, 24);
  c.radar_x = std::clamp(c.radar_x, 0, 2200);
  c.radar_y = std::clamp(c.radar_y, 0, 1400);
  c.lobby_x = std::clamp(c.lobby_x, 0, 2200);
  c.lobby_y = std::clamp(c.lobby_y, 0, 1400);
  c.aim_bone = std::clamp(c.aim_bone, 0, 9);
  // The big map is out of the menu; an ini from an older build still says
  // big_map=1 and would keep drawing it, so it is forced off here.
  c.show_big_map = false;
  c.map_on_m = false;
  c.aim_key = std::clamp(c.aim_key, 0, 3);
  c.menu_key = std::clamp(c.menu_key, 0, 3);
  std::fclose(f);
  // Revision 2 is the first build whose box geometry was measured against a
  // screenshot instead of guessed, and the owner's ini still carried the old
  // 1.80/0.36 values because an ini always wins over a default. One rewrite, and
  // the numbers he sees from now on are the measured ones.
  if (c.settings_rev < 4) {
    // Revision 4: the projection is read straight from the game's own matrix
    // now, so the old calibration multipliers have to be neutral. An ini from an
    // earlier build still carried proj_scale_y ~1.7, which shrank every box to
    // 58% of the body - "то меньше человека то больше".
    c.proj_scale_x = 1.0f;
    c.proj_scale_y = 1.0f;
    c.auto_fov = 1;
    c.fov_mode = 1;
    c.settings_rev = 4;
    log_line("[settings] revision 4: projection scale reset to 1.000 (the lens is "
             "read from the game), auto FOV on\n");
  }
  if (c.settings_rev < 7) {
    // Revision 7: the aim targets are body parts taken from the skeleton now, and
    // the old numbering (0 Head, 1 Chest, 2 Pelvis, 3 Nearest) would have pointed
    // at a different place. Everyone starts on the head, which is also what the
    // owner asked for after the aim kept sliding down to the pelvis.
    c.aim_bone = 0;
    c.settings_rev = 7;
    log_line("[settings] revision 7: aim target reset to Head (neck, shoulders, "
             "elbows, hands, knees and feet are in the list now)\n");
  }
  if (c.settings_rev < 6) {
    // Revision 6: the prediction on top of the new late camera sample shipped
    // enabled, and together with an inverted up axis it produced exactly the
    // complaint that came back ("моргает ещё хуже", "аим уводит вниз и вверх").
    // The late sample is measured and stays; the extrapolation is off until the
    // owner turns it on in the menu.
    c.cam_predict = false;
    c.cam_lead_bias_ms = 0.0f;
    c.settings_rev = 6;
    log_line("[settings] revision 6: camera prediction off (late sample stays on)\n");
  }
  if (c.settings_rev < 5) {
    // Revision 5: the humanise switch was on by default with a three-pixel
    // drift re-rolled every 90 ms. That is a deliberately shaking crosshair, and
    // the owner read it as a broken aim - which it is, when it is on by default.
    // Old inis carried it because an ini always wins over a default.
    c.aim_random = false;
    c.aim_jitter_px = 0.0f;
    c.settings_rev = 5;
    log_line("[settings] revision 5: humanise drift off by default (jitter 0 px)\n");
  }
  if (c.settings_rev < 3) {
    // Revision 3 is what the owner asked for after using revision 2: the feet
    // point is the model position itself, the head sits 2.02 above it.
    c.head_height_m = 2.02f;
    c.foot_offset_m = 0.0f;
    c.shoulder_half_m = 0.26f;
    c.fov_mode = 1;
    c.settings_rev = 3;
    log_line("[settings] revision 3: foot offset 0, head height 2.02, shoulder "
             "half 0.26 (measured)\n");
  }
  if (c.settings_rev < 10) {
    // Revision 10: the owner's own body is not drawn. It sat three metres from the
    // third-person camera, so its frame was the largest thing on the screen and it
    // followed the camera instead of the player - half of "не удобно смотреть".
    // The skeleton comes back on, filtered (see the paint pass).
    c.hide_self = 1;
    c.show_skeleton = 1;
    // The projection scale is a fudge from the days when the field of view was a
    // guess. It is read from the game's own matrix now, and a slider left at
    // anything but 1.0 pushes every frame away from the middle of the screen -
    // nothing at the crosshair, everything off-centre, which is precisely "the ESP
    // flies off when I am not looking straight at the player". Zeroed once.
    c.proj_scale_x = 1.0f;
    c.proj_scale_y = 1.0f;
    c.settings_rev = 10;
    log_line("[settings] revision 10: own body hidden, skeleton back on\n");
  }
  if (c.settings_rev < 9) {
    // Revision 9: corner brackets instead of a closed rectangle, and the role tab
    // beside the name is gone. A four line frame around every body was the busiest
    // thing on the screen; four short strokes say the same and leave the body
    // visible.
    c.box_corners = 1;
    c.settings_rev = 9;
    log_line("[settings] revision 9: box corners on, role tab removed\n");
  }
  if (c.settings_rev < 8) {
    // Revision 8: the skeleton is off by default. The part map this build
    // inherited does not match the game's joint order, so the fourteen-point
    // figure came out as a bent sausage and the aim chased it. The box, the bars
    // and the names stay; the skeleton is a menu toggle until the joint order is
    // solved properly. The aim target is pinned back to the head as well.
    c.show_skeleton = 0;
    c.aim_bone = 0;
    c.settings_rev = 8;
    log_line("[settings] revision 8: skeleton off (the part map does not match this "
             "game's joint order), aim target = Head\n");
  }
}
static HWND g_game_wnd = nullptr;
static Ctx* g_ctx = nullptr;
static constexpr int kMenuWidth = 1280;
static constexpr int kMenuHeight = 860;
static constexpr int kSidebarWidth = 232;
// Dashboard geometry: options are packed into two columns of section cards, the
// way the reference overlay does it, instead of a grid of equal cards.
static constexpr int kRowsTop = 170;
static constexpr int kSectionHeadH = 30;
static constexpr int kRowH = 58;
static constexpr int kSectionGap = 14;
static constexpr int kNavStartY = 150;
static constexpr int kNavItemH = 36;
static constexpr int kNavItemGap = 4;
static constexpr int kNavGroupH = 26;
static constexpr int kStatusH = 74;

// Palette: near-black dashboard, cyan accent, red section markers, grey text
// hierarchy. Every colour is a constant so the whole UI reads the same.
static constexpr COLORREF kUiBg = RGB(10, 13, 17);
static constexpr COLORREF kUiSidebar = RGB(9, 12, 15);
static constexpr COLORREF kUiCard = RGB(14, 19, 24);
static constexpr COLORREF kUiCardEdge = RGB(25, 32, 39);
static constexpr COLORREF kUiRowHover = RGB(17, 23, 29);
static constexpr COLORREF kUiText = RGB(234, 241, 246);
static constexpr COLORREF kUiTextDim = RGB(112, 124, 136);
static constexpr COLORREF kUiTextFaint = RGB(84, 96, 108);
static constexpr COLORREF kUiAccent = RGB(45, 212, 238);
static constexpr COLORREF kUiAccentDim = RGB(30, 120, 136);
static constexpr COLORREF kUiRed = RGB(239, 92, 92);
static constexpr COLORREF kUiGreen = RGB(108, 222, 151);

struct MenuPage {
  int tab;              // index into page_options()
  const char* group;    // sidebar group heading
  const char* nav;      // sidebar label
  const char* kicker;   // small cyan line above the title
  const char* title;    // big title
  const char* number;   // dashboard number at the right
  const char* subtitle; // one line under the title
};
static const MenuPage kPages[] = {
    {1, "OVERVIEW", "ESP", "VISUAL SYSTEMS", "Player overlays", "01",
     "Boxes, skeleton, names and on-screen markers."},
    {0, "OVERVIEW", "Aimbot", "AIM SYSTEM", "Memory aimbot", "02",
     "Crosshair control with reaction delay and drift."},
    {2, "WORLD", "Loot", "WORLD ENTITIES", "Loot and vehicles", "03",
     "Ground items and cars around the player."},
    {3, "WORLD", "Radar", "NAVIGATION", "Radar", "04",
     "Round radar, north label, camera arrow."},
    {5, "WORLD", "Team", "TEAM", "Friend list", "06",
     "Teammates are green and never become aim targets."},
    {4, "PREFERENCES", "Config", "PREFERENCES", "Settings", "05",
     "Basis cross-check, hotkeys and persistence."},
};
static constexpr int kNavCount = static_cast<int>(sizeof(kPages) / sizeof(kPages[0]));

// Sidebar hit boxes, derived from the group headings so drawing and clicking
// can never disagree.
static RECT nav_rect(int index) {
  int y = kNavStartY;
  for (int i = 0; i <= index; ++i) {
    if (i == 0 || std::strcmp(kPages[i].group, kPages[i - 1].group) != 0)
      y += kNavGroupH;
    if (i == index) break;
    y += kNavItemH + kNavItemGap;
  }
  return RECT{16, y, kSidebarWidth - 16, y + kNavItemH};
}
static int nav_index_of(int tab) {
  for (int i = 0; i < kNavCount; ++i)
    if (kPages[i].tab == tab) return i;
  return 0;
}

enum class OptionId {
  AimEnabled, AimKey, AimBone, AimFov, AimSmooth, AimRandom, AimReact, AimJitter, AimSkipVehicle, AimLead, AimVisibleOnly,
  AimVehicles, AimHeadLift,
  AutoFov, Fov, MaxDistance, ShowDead, Boxes, CornerBox, Skeleton, Labels, Hp, Armor, Roles, Tracers, VisibleOnly, RoleColors, HeadHeight, FootOffset, LootRange,
  Loot, Cars, Radar, RadarRange, BasisQuat, MenuKey,
  Buildings, Protection, FriendColors, FriendMark, FriendClear, HideSelf,
  Npcs, RadarPlayers, DiagLog, StatusText, LobbyList,
  BigMap, MapOnM, MapRange, RadarX, RadarY, RadarSize, LobbyX, LobbyY, LobbyRows,
  SelfHud, CamPredict, CamLeadBias
};
// Action rows run once per click (mark / clear) instead of holding a state; the
// click path already calls activate_option for anything that is not a slider.
enum class OptionKind { Toggle, Slider, Cycle, Action };
struct MenuOption {
  OptionId id;
  const char* label;
  OptionKind kind;
  float minv = 0, maxv = 0, step = 1;
  const char* unit = "";     // shown after the value of a slider
  const char* hint = "";     // grey line under the label
  const char* section = "";  // card the row belongs to
};
static const MenuOption kAimOptions[] = {
  {OptionId::AimEnabled, "Aim assist", OptionKind::Toggle, 0, 0, 0, "",
   "hold the key and the crosshair follows the target", "AIM"},
  {OptionId::AimKey, "Hold key", OptionKind::Cycle, 0, 0, 0, "",
   "mouse button that arms the assist", "AIM"},
  {OptionId::AimBone, "Target point", OptionKind::Cycle, 0, 0, 0, "",
   "where the crosshair is pulled to", "AIM"},
  {OptionId::AimRandom, "Humanize", OptionKind::Toggle, 0, 0, 0, "",
   "random drift so tracking looks human", "AIM"},
  {OptionId::AimReact, "Reaction delay", OptionKind::Slider, 0, 500, 10, " ms",
   "wait before moving on a freshly acquired target", "AIM"},
  {OptionId::AimJitter, "Jitter", OptionKind::Slider, 0, 12, 1, " px",
   "drift size, re-rolled every 90 ms", "AIM"},
  {OptionId::AimLead, "Ping lead", OptionKind::Slider, 0, 300, 10, " ms",
   "aim where the body will be: velocity x this window", "AIM"},
  {OptionId::AimHeadLift, "Head lift", OptionKind::Slider, -0.10f, 0.20f, 0.01f, " m",
   "raise the head aim point off the bone; lower if it hits the skull tip", "AIM"},
  {OptionId::AimVisibleOnly, "Only visible targets", OptionKind::Toggle, 0, 0, 0, "",
   "never lock a body that is outside the frame", "AIM"},
  {OptionId::AimVehicles, "Aim at cars", OptionKind::Toggle, 0, 0, 0, "",
   "lock the vehicle itself when no body is under the crosshair - through the glass",
   "ZONE"},
  {OptionId::AimSkipVehicle, "Skip targets in cars", OptionKind::Toggle, 0, 0, 0, "",
   "leave alone anyone behind vehicle glass", "AIM"},
  {OptionId::AimFov, "Capture radius", OptionKind::Slider, 30, 600, 10, " px",
   "circle around the crosshair, drawn on screen", "ZONE"},
  {OptionId::AimSmooth, "Smoothing", OptionKind::Slider, 1, 20, 1, "",
   "higher is slower and less obvious", "ZONE"},
};
static const MenuOption kVisualOptions[] = {
  {OptionId::Boxes, "Boxes", OptionKind::Toggle, 0, 0, 0, "",
   "outlined box from feet to head", "PLAYERS"},
  {OptionId::CornerBox, "Corner boxes", OptionKind::Toggle, 0, 0, 0, "",
   "draw only the four corners", "PLAYERS"},
  {OptionId::Skeleton, "Skeleton", OptionKind::Toggle, 0, 0, 0, "",
   "proportioned figure fitted to the box; off until the real bones are decoded", "PLAYERS"},
  {OptionId::HideSelf, "Hide myself", OptionKind::Toggle, 0, 0, 0, "",
   "no box on your own body; the radar still knows where you are", "PLAYERS"},
  {OptionId::Npcs, "Town civils", OptionKind::Toggle, 0, 0, 0, "",
   "white hollow boxes on VigilantNpcModel: guards, clerks, passers-by", "PLAYERS"},
  {OptionId::DiagLog, "Geometry log", OptionKind::Toggle, 0, 0, 0, "",
   "[geom] lines in the console log: world + screen coords for calibration", "DIAGNOSTICS"},
  {OptionId::StatusText, "Debug text", OptionKind::Toggle, 0, 0, 0, "",
   "the status block in the top-left corner; also shown whenever the menu is open", "DIAGNOSTICS"},
  {OptionId::Labels, "Names", OptionKind::Toggle, 0, 0, 0, "",
   "nickname and distance above the box", "PLAYERS"},
  {OptionId::Hp, "Health bar", OptionKind::Toggle, 0, 0, 0, "",
   "vertical bar on the left of the box", "PLAYERS"},
  {OptionId::Armor, "Armor mark", OptionKind::Toggle, 0, 0, 0, "",
   "ARM tag when the plate is on", "PLAYERS"},
  {OptionId::RoleColors, "Role colours", OptionKind::Toggle, 0, 0, 0, "",
   "robber and prisoner red, police blue, citizen green", "PLAYERS"},
  {OptionId::MaxDistance, "Max distance", OptionKind::Slider, 25, 1500, 25, " m",
   "nothing further away is drawn", "RANGE"},
  {OptionId::HeadHeight, "Box height", OptionKind::Slider, 1.2f, 2.4f, 0.05f, " m",
   "fit the box to the body", "RANGE"},
  {OptionId::FootOffset, "Feet offset", OptionKind::Slider, -1.2f, 0.6f, 0.05f, " m",
   "move the whole box down until it sits on the feet", "RANGE"},
  {OptionId::AutoFov, "Auto FOV (from camera)", OptionKind::Toggle, 0, 0, 0, "",
   "read cot(vFov/2) at camera+0x60", "RANGE"},
  {OptionId::Fov, "Manual FOV", OptionKind::Slider, 30, 140, 1, "\xB0",
   "only used when Auto FOV is off", "RANGE"},
  {OptionId::ShowDead, "Corpse bags", OptionKind::Toggle, 0, 0, 0, "",
   "marker on the bag, never a box or an aim lock", "INFO"},
  {OptionId::Roles, "Role label", OptionKind::Toggle, 0, 0, 0, "",
   "SETTLER / ROBBER / COP next to the name", "INFO"},
  {OptionId::Tracers, "Snaplines", OptionKind::Toggle, 0, 0, 0, "",
   "line from the bottom of the screen to each box", "INFO"},
  {OptionId::VisibleOnly, "On-screen only", OptionKind::Toggle, 0, 0, 0, "",
   "skip anyone whose head leaves the frame", "INFO"},
  {OptionId::CamPredict, "Camera prediction", OptionKind::Toggle, 0, 0, 0, "",
   "project from a camera pose sampled right before the draw - stops the boxes "
   "sliding sideways while you turn", "RANGE"},
  {OptionId::CamLeadBias, "Prediction trim", OptionKind::Slider, -30, 30, 1, " ms",
   "boxes trail while turning: raise; boxes lead: lower", "RANGE"},
};
static const MenuOption kLootOptions[] = {
  {OptionId::Loot, "Loot ESP", OptionKind::Toggle, 0, 0, 0, "",
   "ground items from the two world dictionaries", "WORLD"},
  {OptionId::Cars, "Vehicle ESP", OptionKind::Toggle, 0, 0, 0, "",
   "cars around the player", "WORLD"},
  {OptionId::LootRange, "Loot range", OptionKind::Slider, 25, 600, 25, " m",
   "items and cars: preloaded around you so a quick turn is instant", "WORLD"},
  {OptionId::Buildings, "Houses", OptionKind::Toggle, 0, 0, 0, "",
   "BuildingModel: every house in range gets a frame and a distance", "STRUCTURES"},
  {OptionId::Protection, "Protection modules", OptionKind::Toggle, 0, 0, 0, "",
   "security panels, alarms and metal detectors on those houses", "STRUCTURES"},
};
static const MenuOption kTeamOptions[] = {
  {OptionId::FriendColors, "Teammates in green", OptionKind::Toggle, 0, 0, 0, "",
   "green + no aim; tag matching via friend_tag= in nzl_settings.ini", "TEAM"},
  {OptionId::FriendMark, "Mark player under crosshair", OptionKind::Action, 0, 0, 0, "",
   "same as F7 - adds the nearest player on screen to the friend list", "TEAM"},
  {OptionId::FriendClear, "Clear friend list", OptionKind::Action, 0, 0, 0, "",
   "same as F8 - forgets every marked name", "TEAM"},
};
static const MenuOption kRadarOptions[] = {
  {OptionId::RadarPlayers, "Players only", OptionKind::Toggle, 0, 0, 0, "",
   "radar without houses, cars and modules - players and teammates at a glance", "RADAR"},
  {OptionId::Radar, "Radar", OptionKind::Toggle, 0, 0, 0, "",
   "round radar in the top right corner", "RADAR"},
  {OptionId::RadarRange, "Radar range", OptionKind::Slider, 30, 500, 10, " m",
   "distance from the centre to the rim", "RADAR"},
  {OptionId::SelfHud, "Self HUD", OptionKind::Toggle, 0, 0, 0, "",
   "own health, armour and gun in the top-left block", "HUD"},
  {OptionId::LobbyList, "Lobby list", OptionKind::Toggle, 0, 0, 0, "",
   "every name the match knows, including players whose model is far away", "RADAR"},
  // The big map left the menu on the owner's request ("мапу убирай вообще с меню").
  // The rows, the M-key watcher and the draw call are gone; the code stays because
  // a north-up map is the only thing that can show the whole match at once, and it
  // can come back as a key bind rather than a menu row.
  {OptionId::RadarSize, "Radar size", OptionKind::Slider, 70, 240, 10, " px",
   "radius of the round radar", "LAYOUT"},
  {OptionId::RadarX, "Radar X", OptionKind::Slider, 0, 2200, 10, " px",
   "0 keeps it in the corner; anything else pins it there", "LAYOUT"},
  {OptionId::RadarY, "Radar Y", OptionKind::Slider, 0, 1400, 10, " px",
   "0 keeps it in the corner", "LAYOUT"},
  {OptionId::LobbyRows, "Players shown", OptionKind::Slider, 4, 24, 1, "",
   "rows in the player list", "LAYOUT"},
  {OptionId::LobbyX, "List X", OptionKind::Slider, 0, 2200, 10, " px",
   "0 keeps the list on the left", "LAYOUT"},
  {OptionId::LobbyY, "List Y", OptionKind::Slider, 0, 1400, 10, " px",
   "0 keeps the list under the status block", "LAYOUT"},
};
static const MenuOption kMiscOptions[] = {
  {OptionId::BasisQuat, "Prefer quaternion", OptionKind::Toggle, 0, 0, 0, "",
   "cross-check the camera basis against the quaternion", "ENGINE"},
  {OptionId::MenuKey, "Menu hotkey", OptionKind::Cycle, 0, 0, 0, "",
   "INSERT / DELETE / HOME / F11 (F9 is freecam)", "ENGINE"},
};
static const MenuOption* page_options(int tab, size_t& count) {
  switch (tab) {
    case 0: count = sizeof(kAimOptions) / sizeof(kAimOptions[0]); return kAimOptions;
    case 1: count = sizeof(kVisualOptions) / sizeof(kVisualOptions[0]); return kVisualOptions;
    case 2: count = sizeof(kLootOptions) / sizeof(kLootOptions[0]); return kLootOptions;
    case 3: count = sizeof(kRadarOptions) / sizeof(kRadarOptions[0]); return kRadarOptions;
    case 5: count = sizeof(kTeamOptions) / sizeof(kTeamOptions[0]); return kTeamOptions;
    default: count = sizeof(kMiscOptions) / sizeof(kMiscOptions[0]); return kMiscOptions;
  }
}
static void copy_config(Ctx& dst, const Ctx& src) {
  dst.show_dead = src.show_dead; dst.show_boxes = src.show_boxes; dst.show_skeleton = src.show_skeleton;
  dst.show_text = src.show_text; dst.show_hp = src.show_hp; dst.show_armor = src.show_armor;
  dst.show_loot = src.show_loot; dst.show_radar = src.show_radar; dst.aim = src.aim; dst.basis_quat = src.basis_quat;
  dst.show_roles = src.show_roles; dst.show_cars = src.show_cars; dst.tracers = src.tracers; dst.visible_only = src.visible_only;
  dst.auto_fov = src.auto_fov; dst.fov_mode = src.fov_mode;
  dst.proj_scale_x = src.proj_scale_x; dst.proj_scale_y = src.proj_scale_y;
  dst.cam_lead_frames = src.cam_lead_frames; dst.eye_offset_m = src.eye_offset_m;
  dst.cam_predict = src.cam_predict; dst.cam_lead_bias_ms = src.cam_lead_bias_ms;
  dst.role_colors = src.role_colors; dst.box_corners = src.box_corners;
  dst.aim_random = src.aim_random; dst.aim_skip_vehicle = src.aim_skip_vehicle;
  dst.aim_vehicles = src.aim_vehicles;
  dst.head_height_m = src.head_height_m; dst.foot_offset_m = src.foot_offset_m;
  dst.shoulder_half_m = src.shoulder_half_m;
  dst.loot_range_m = src.loot_range_m;
  dst.aim_react_ms = src.aim_react_ms; dst.aim_jitter_px = src.aim_jitter_px;
  dst.aim_lead_ms = src.aim_lead_ms;
  dst.aim_head_lift_m = src.aim_head_lift_m;
  dst.aim_visible_only = src.aim_visible_only;
  dst.fov = src.fov; dst.max_dist = src.max_dist; dst.aim_fov = src.aim_fov; dst.aim_smooth = src.aim_smooth; dst.radar_range = src.radar_range;
  dst.aim_bone = src.aim_bone; dst.aim_key = src.aim_key; dst.menu_key = src.menu_key;
  dst.show_buildings = src.show_buildings; dst.show_security = src.show_security;
  dst.friend_colors = src.friend_colors;
  dst.hide_self = src.hide_self;
  dst.show_npcs = src.show_npcs;
  dst.diag_log = src.diag_log;
  dst.show_status = src.show_status;
  dst.radar_players_only = src.radar_players_only;
  dst.show_lobby = src.show_lobby;
  dst.show_big_map = src.show_big_map; dst.map_on_m = src.map_on_m;
  dst.map_range_m = src.map_range_m; dst.big_map_open = src.big_map_open;
  dst.radar_x = src.radar_x; dst.radar_y = src.radar_y; dst.radar_size = src.radar_size;
  dst.lobby_x = src.lobby_x; dst.lobby_y = src.lobby_y; dst.lobby_rows = src.lobby_rows;
  dst.show_self_hud = src.show_self_hud;
  // The worker owns the list and publishes it back every frame, so copying it in
  // here only carries a menu-side change; the two click counters are compared,
  // never reset, so every click is seen exactly once.
  dst.friends = src.friends;
  dst.friend_tag = src.friend_tag;
  dst.friend_mark_seq = src.friend_mark_seq;
  dst.friend_clear_seq = src.friend_clear_seq;
  dst.width = src.width; dst.height = src.height; dst.menu = src.menu;
}
static bool option_value(const Ctx& c, OptionId id) {
  switch (id) {
    case OptionId::AimEnabled: return c.aim;
    case OptionId::ShowDead: return c.show_dead;
    case OptionId::Boxes: return c.show_boxes;
    case OptionId::Skeleton: return c.show_skeleton;
    case OptionId::Labels: return c.show_text;
    case OptionId::Hp: return c.show_hp;
    case OptionId::Armor: return c.show_armor;
    case OptionId::Roles: return c.show_roles;
    case OptionId::Tracers: return c.tracers;
    case OptionId::VisibleOnly: return c.visible_only;
    case OptionId::Loot: return c.show_loot;
    case OptionId::Cars: return c.show_cars;
    case OptionId::Radar: return c.show_radar;
    case OptionId::AutoFov: return c.auto_fov;
    case OptionId::RoleColors: return c.role_colors;
    case OptionId::CornerBox: return c.box_corners;
    case OptionId::AimRandom: return c.aim_random;
    case OptionId::AimSkipVehicle: return c.aim_skip_vehicle;
    case OptionId::AimVehicles: return c.aim_vehicles;
    // Missing from this switch, the toggle was drawn off forever: the state did
    // change on click, but the switch never showed it, which is exactly the
    // owner's "only visible не включается".
    case OptionId::AimVisibleOnly: return c.aim_visible_only;
    case OptionId::BasisQuat: return c.basis_quat;
    case OptionId::Buildings: return c.show_buildings;
    case OptionId::Protection: return c.show_security;
    case OptionId::FriendColors: return c.friend_colors;
    case OptionId::HideSelf: return c.hide_self;
    case OptionId::Npcs: return c.show_npcs;
    case OptionId::DiagLog: return c.diag_log;
    case OptionId::CamPredict: return c.cam_predict;
    case OptionId::StatusText: return c.show_status;
    case OptionId::RadarPlayers: return c.radar_players_only;
    case OptionId::LobbyList: return c.show_lobby;
    case OptionId::SelfHud: return c.show_self_hud;
    case OptionId::BigMap: return c.show_big_map;
    case OptionId::MapOnM: return c.map_on_m;
    default: return false;
  }
}
static float option_number(const Ctx& c, OptionId id) {
  switch (id) {
    case OptionId::Fov: return c.fov;
    case OptionId::MaxDistance: return c.max_dist;
    case OptionId::AimFov: return c.aim_fov;
    case OptionId::AimSmooth: return c.aim_smooth;
    case OptionId::RadarRange: return c.radar_range;
    case OptionId::MapRange: return c.map_range_m;
    case OptionId::RadarX: return static_cast<float>(c.radar_x);
    case OptionId::RadarY: return static_cast<float>(c.radar_y);
    case OptionId::RadarSize: return static_cast<float>(c.radar_size);
    case OptionId::LobbyX: return static_cast<float>(c.lobby_x);
    case OptionId::LobbyY: return static_cast<float>(c.lobby_y);
    case OptionId::LobbyRows: return static_cast<float>(c.lobby_rows);
    case OptionId::HeadHeight: return c.head_height_m;
    case OptionId::CamLeadBias: return c.cam_lead_bias_ms;
    case OptionId::FootOffset: return c.foot_offset_m;
    case OptionId::LootRange: return c.loot_range_m;
    case OptionId::AimReact: return c.aim_react_ms;
    case OptionId::AimJitter: return c.aim_jitter_px;
    case OptionId::AimLead: return c.aim_lead_ms;
    case OptionId::AimHeadLift: return c.aim_head_lift_m;
    default: return 0;
  }
}
static void set_option_number(Ctx& c, OptionId id, float value) {
  switch (id) {
    case OptionId::Fov: c.fov = value; break;
    case OptionId::MaxDistance: c.max_dist = value; break;
    case OptionId::AimFov: c.aim_fov = value; break;
    case OptionId::AimSmooth: c.aim_smooth = value; break;
    case OptionId::RadarRange: c.radar_range = value; break;
    case OptionId::MapRange: c.map_range_m = value; break;
    case OptionId::RadarX: c.radar_x = static_cast<int>(value); break;
    case OptionId::RadarY: c.radar_y = static_cast<int>(value); break;
    case OptionId::RadarSize: c.radar_size = static_cast<int>(value); break;
    case OptionId::LobbyX: c.lobby_x = static_cast<int>(value); break;
    case OptionId::LobbyY: c.lobby_y = static_cast<int>(value); break;
    case OptionId::LobbyRows: c.lobby_rows = static_cast<int>(value); break;
    case OptionId::HeadHeight: c.head_height_m = value; break;
    case OptionId::CamLeadBias: c.cam_lead_bias_ms = value; break;
    case OptionId::FootOffset: c.foot_offset_m = value; break;
    case OptionId::LootRange: c.loot_range_m = value; break;
    case OptionId::AimReact: c.aim_react_ms = value; break;
    case OptionId::AimJitter: c.aim_jitter_px = value; break;
    case OptionId::AimLead: c.aim_lead_ms = value; break;
    case OptionId::AimHeadLift: c.aim_head_lift_m = value; break;
    default: break;
  }
}
static void set_slider_from_x(Ctx& c, const MenuOption& item, int x, const RECT& row) {
  float lo = item.minv, hi = item.maxv;
  const int track_left = row.left;
  const int track_width = std::max(static_cast<int>(row.right - row.left) - 4, 1);
  float t = (float)(x - track_left) / (float)track_width;
  t = std::clamp(t, 0.0f, 1.0f);
  float value = lo + t * (hi - lo);
  value = lo + std::round((value - lo) / item.step) * item.step;
  set_option_number(c, item.id, std::clamp(value, lo, hi));
}
static void cycle_option(Ctx& c, OptionId id, int direction = 1) {
  switch (id) {
    case OptionId::AimKey: c.aim_key = (c.aim_key + direction + 4) % 4; break;
    case OptionId::AimBone:
      c.aim_bone = (c.aim_bone + direction + static_cast<int>(std::size(kBoneNames))) %
                   static_cast<int>(std::size(kBoneNames));
      break;
    case OptionId::MenuKey: c.menu_key = (c.menu_key + direction + 4) % 4; break;
    default: break;
  }
}
static void activate_option(Ctx& c, OptionId id) {
  switch (id) {
    case OptionId::AimEnabled: c.aim = !c.aim; break;
    case OptionId::ShowDead: c.show_dead = !c.show_dead; break;
    case OptionId::Boxes: c.show_boxes = !c.show_boxes; break;
    case OptionId::Skeleton: c.show_skeleton = !c.show_skeleton; break;
    case OptionId::Labels: c.show_text = !c.show_text; break;
    case OptionId::Hp: c.show_hp = !c.show_hp; break;
    case OptionId::Armor: c.show_armor = !c.show_armor; break;
    case OptionId::Roles: c.show_roles = !c.show_roles; break;
    case OptionId::Tracers: c.tracers = !c.tracers; break;
    case OptionId::VisibleOnly: c.visible_only = !c.visible_only; break;
    case OptionId::Loot: c.show_loot = !c.show_loot; break;
    case OptionId::Cars: c.show_cars = !c.show_cars; break;
    case OptionId::Radar: c.show_radar = !c.show_radar; break;
    case OptionId::AutoFov: c.auto_fov = !c.auto_fov; break;
    case OptionId::RoleColors: c.role_colors = !c.role_colors; break;
    case OptionId::CornerBox: c.box_corners = !c.box_corners; break;
    case OptionId::AimRandom: c.aim_random = !c.aim_random; break;
    case OptionId::AimSkipVehicle: c.aim_skip_vehicle = !c.aim_skip_vehicle; break;
    case OptionId::AimVehicles: c.aim_vehicles = !c.aim_vehicles; break;
    case OptionId::AimVisibleOnly: c.aim_visible_only = !c.aim_visible_only; break;
    case OptionId::BasisQuat: c.basis_quat = !c.basis_quat; break;
    case OptionId::Buildings: c.show_buildings = !c.show_buildings; break;
    case OptionId::Protection: c.show_security = !c.show_security; break;
    case OptionId::FriendColors: c.friend_colors = !c.friend_colors; break;
    case OptionId::HideSelf: c.hide_self = !c.hide_self; break;
    case OptionId::Npcs: c.show_npcs = !c.show_npcs; break;
    case OptionId::DiagLog: c.diag_log = !c.diag_log; break;
    case OptionId::CamPredict: c.cam_predict = !c.cam_predict; break;
    case OptionId::StatusText: c.show_status = !c.show_status; break;
    case OptionId::RadarPlayers: c.radar_players_only = !c.radar_players_only; break;
    case OptionId::LobbyList: c.show_lobby = !c.show_lobby; break;
    case OptionId::SelfHud: c.show_self_hud = !c.show_self_hud; break;
    case OptionId::BigMap: c.show_big_map = !c.show_big_map; break;
    case OptionId::MapOnM: c.map_on_m = !c.map_on_m; break;
    // One-shot requests: the worker owns the player list, so the menu only asks.
    case OptionId::FriendMark: ++c.friend_mark_seq; break;
    case OptionId::FriendClear: ++c.friend_clear_seq; break;
    case OptionId::AimKey: case OptionId::AimBone: case OptionId::MenuKey: cycle_option(c, id); break;
    default: break;
  }
}
// Options are grouped into section cards (PLAYERS, RANGE, INFO...) and the cards
// are packed into two columns, shortest column first - the layout the reference
// overlay uses. One pass computes every row rect, so drawing and hit-testing
// read the same numbers.
struct MenuSectionBox {
  const char* title = "";
  int left = 0, top = 0, right = 0, bottom = 0;
  size_t first = 0;
  int count = 0;
};
struct MenuLayout {
  int page = -1;
  int scroll = 0;
  RECT rows[40]{};
  MenuSectionBox boxes[10]{};
  int box_count = 0;
  int content_bottom = 0;  // last card's bottom before scrolling
};
// The window is 860 high and the option list is longer than the space left under
// the header, so the bottom of the list was simply unreachable: "некоторые
// функции не могу увидеть". One scroll offset, applied to the layout itself, so
// drawing and hit-testing keep reading the same rectangles.
static MenuLayout g_menu_raw;
static MenuLayout g_menu_layout;
static int g_menu_scroll = 0;
static int g_menu_max_scroll = 0;
static constexpr int kMenuScrollStep = kRowH * 2;
static MenuLayout& menu_layout_build(int page) {
  MenuLayout& fresh = g_menu_raw;
  fresh = MenuLayout{};
  fresh.page = page;
  size_t count = 0;
  const MenuOption* items = page_options(page, count);
  if (count > 40) count = 40;
  const int left_edge = kSidebarWidth + 22;
  const int right_edge = kMenuWidth - 22;
  const int gap = 16;
  const int col_w = (right_edge - left_edge - gap) / 2;
  const int col_x[2] = {left_edge, left_edge + col_w + gap};
  int col_y[2] = {kRowsTop, kRowsTop};
  size_t index = 0;
  while (index < count && fresh.box_count < 10) {
    const char* section = items[index].section ? items[index].section : "";
    size_t next = index;
    while (next < count && std::strcmp(items[next].section ? items[next].section : "", section) == 0)
      ++next;
    const int rows = static_cast<int>(next - index);
    const int height = kSectionHeadH + rows * kRowH;
    const int col = (col_y[0] <= col_y[1]) ? 0 : 1;
    MenuSectionBox& box = fresh.boxes[fresh.box_count++];
    box.title = section;
    box.left = col_x[col];
    box.right = col_x[col] + col_w;
    box.top = col_y[col];
    box.bottom = box.top + height;
    box.first = index;
    box.count = rows;
    for (int row = 0; row < rows; ++row) {
      const int top = box.top + kSectionHeadH + row * kRowH;
      fresh.rows[index + static_cast<size_t>(row)] =
          RECT{box.left + 12, top, box.right - 12, top + kRowH - 6};
    }
    col_y[col] = box.bottom + kSectionGap;
    index = next;
  }
  fresh.content_bottom = std::max(col_y[0], col_y[1]) - kSectionGap;
  return fresh;
}
static const MenuLayout& menu_layout(int page) {
  if (g_menu_raw.page != page) {
    menu_layout_build(page);
    g_menu_scroll = 0;
  }
  // The list may not scroll past its last card.
  const int view_bottom = kMenuHeight - 24;
  g_menu_max_scroll = std::max(0, g_menu_raw.content_bottom - view_bottom);
  if (g_menu_scroll > g_menu_max_scroll) g_menu_scroll = g_menu_max_scroll;
  if (g_menu_scroll < 0) g_menu_scroll = 0;
  if (g_menu_layout.page == page && g_menu_layout.scroll == g_menu_scroll)
    return g_menu_layout;
  g_menu_layout = g_menu_raw;
  g_menu_layout.scroll = g_menu_scroll;
  for (auto& row : g_menu_layout.rows) {
    row.top -= g_menu_scroll;
    row.bottom -= g_menu_scroll;
  }
  for (auto& box : g_menu_layout.boxes) {
    box.top -= g_menu_scroll;
    box.bottom -= g_menu_scroll;
  }
  return g_menu_layout;
}
static RECT option_rect(int page, size_t index) {
  const MenuLayout& layout = menu_layout(page);
  if (index < 40) return layout.rows[index];
  return RECT{};
}
static void draw_text(HDC dc, int x, int y, const char* text, COLORREF color) {
  SetTextColor(dc, color);
  TextOutA(dc, x, y, text, (int)std::strlen(text));
}
static void draw_fit_text(HDC dc, RECT rect, const char* text, COLORREF color, UINT flags) {
  SetTextColor(dc, color);
  DrawTextA(dc, text, -1, &rect, flags);
}
static void draw_center_text(HDC dc, RECT rect, const char* text, COLORREF color) {
  draw_fit_text(dc, rect, text, color, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
static void fill_round_rect(HDC dc, const RECT& rect, COLORREF fill,
                            COLORREF border, int radius = 10) {
  HBRUSH brush = CreateSolidBrush(fill);
  HPEN pen = CreatePen(PS_SOLID, 1, border);
  HGDIOBJ old_brush = SelectObject(dc, brush);
  HGDIOBJ old_pen = SelectObject(dc, pen);
  RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
  SelectObject(dc, old_brush);
  SelectObject(dc, old_pen);
  DeleteObject(brush);
  DeleteObject(pen);
}
static void draw_menu_option(HDC dc, const Ctx& c, const MenuOption& item,
                             size_t index, HFONT label_font, HFONT hint_font,
                             HFONT value_font) {
  const RECT r = option_rect(c.menu_tab, index);
  if (r.right <= r.left) return;
  const bool hovered = c.hover_option == static_cast<int>(index);
  if (hovered) fill_round_rect(dc, RECT{r.left - 6, r.top + 1, r.right + 6, r.bottom - 1},
                               kUiRowHover, RGB(21, 28, 35), 8);

  SelectObject(dc, label_font);
  draw_fit_text(dc, RECT{r.left, r.top + 7, r.right - 150, r.top + 29}, item.label,
                kUiText, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
  SelectObject(dc, hint_font);
  draw_fit_text(dc, RECT{r.left, r.top + 26, r.right - 20, r.top + 42}, item.hint,
                kUiTextDim, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS);

  char value[48] = {};
  if (item.kind == OptionKind::Toggle) {
    const bool on = option_value(c, item.id);
    RECT track{r.right - 48, r.top + 12, r.right - 6, r.top + 32};
    fill_round_rect(dc, track, on ? RGB(15, 58, 68) : RGB(24, 30, 37),
                    on ? kUiAccentDim : RGB(38, 46, 55), 10);
    const int knob_x = on ? track.right - 10 : track.left + 10;
    const COLORREF knob_colour = on ? kUiAccent : RGB(96, 107, 119);
    HBRUSH knob = CreateSolidBrush(knob_colour);
    HPEN knob_pen = CreatePen(PS_SOLID, 1, knob_colour);
    HGDIOBJ old_brush = SelectObject(dc, knob);
    HGDIOBJ old_pen = SelectObject(dc, knob_pen);
    Ellipse(dc, knob_x - 7, track.top + 3, knob_x + 7, track.bottom - 3);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(knob);
    DeleteObject(knob_pen);
  } else if (item.kind == OptionKind::Slider) {
    const float v = option_number(c, item.id);
    if (item.step < 1.0f) std::snprintf(value, sizeof(value), "%.2f%s", v, item.unit);
    else std::snprintf(value, sizeof(value), "%.0f%s", v, item.unit);
    SelectObject(dc, value_font);
    draw_fit_text(dc, RECT{r.right - 170, r.top + 4, r.right - 6, r.top + 24}, value,
                  RGB(196, 226, 235), DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    RECT track{r.left, r.top + 46, r.right - 6, r.top + 49};
    fill_round_rect(dc, track, RGB(26, 33, 40), RGB(26, 33, 40), 2);
    const float t = item.maxv > item.minv
        ? std::clamp((v - item.minv) / (item.maxv - item.minv), 0.0f, 1.0f)
        : 0.0f;
    RECT fill = track;
    fill.right = track.left + static_cast<int>((track.right - track.left) * t);
    if (fill.right > fill.left)
      fill_round_rect(dc, fill, RGB(34, 170, 190), RGB(34, 170, 190), 2);
    const int knob_x = track.left + static_cast<int>((track.right - track.left) * t);
    HBRUSH knob = CreateSolidBrush(RGB(226, 246, 250));
    HPEN knob_pen = CreatePen(PS_SOLID, 1, RGB(34, 170, 190));
    HGDIOBJ old_brush = SelectObject(dc, knob);
    HGDIOBJ old_pen = SelectObject(dc, knob_pen);
    Ellipse(dc, knob_x - 5, r.top + 41, knob_x + 5, r.top + 54);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(knob);
    DeleteObject(knob_pen);
  } else if (item.kind == OptionKind::Action) {
    RECT button{r.right - 96, r.top + 12, r.right - 6, r.top + 34};
    fill_round_rect(dc, button, hovered ? RGB(18, 64, 74) : RGB(15, 42, 50),
                    kUiAccentDim, 8);
    SelectObject(dc, value_font);
    draw_fit_text(dc, button, "RUN  \xBB", kUiAccent,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  } else {
    if (item.id == OptionId::AimKey)
      std::snprintf(value, sizeof(value), "%s", kAimKeyNames[std::clamp(c.aim_key, 0, 3)]);
    else if (item.id == OptionId::AimBone)
      std::snprintf(value, sizeof(value), "%s",
                    kBoneNames[std::clamp<int>(c.aim_bone, 0,
                                               static_cast<int>(std::size(kBoneNames)) - 1)]);
    else
      std::snprintf(value, sizeof(value), "%s", kMenuKeyNames[std::clamp(c.menu_key, 0, 3)]);
    RECT button{r.right - 140, r.top + 11, r.right - 6, r.top + 33};
    fill_round_rect(dc, button, hovered ? RGB(22, 30, 37) : RGB(19, 25, 31),
                    RGB(31, 42, 50), 8);
    SelectObject(dc, value_font);
    draw_center_text(dc, button, value, RGB(196, 226, 235));
  }
}
static void draw_pill(HDC dc, const RECT& r, const char* text, COLORREF text_colour,
                      COLORREF dot_colour, bool with_dot, HFONT font) {
  fill_round_rect(dc, r, RGB(15, 20, 25), RGB(27, 35, 42), 12);
  if (with_dot) {
    HBRUSH dot = CreateSolidBrush(dot_colour);
    HPEN dot_pen = CreatePen(PS_SOLID, 1, dot_colour);
    HGDIOBJ old_brush = SelectObject(dc, dot);
    HGDIOBJ old_pen = SelectObject(dc, dot_pen);
    Ellipse(dc, r.left + 10, r.top + 9, r.left + 16, r.top + 15);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(dot);
    DeleteObject(dot_pen);
  }
  SelectObject(dc, font);
  draw_text(dc, r.left + (with_dot ? 24 : 14), r.top + 7, text, text_colour);
}
static void draw_menu(HDC dc, const RECT& client, const Ctx& c) {
  HBRUSH bg = CreateSolidBrush(kUiBg);
  FillRect(dc, &client, bg);
  DeleteObject(bg);
  RECT side{0, 0, kSidebarWidth, client.bottom};
  HBRUSH side_brush = CreateSolidBrush(kUiSidebar);
  FillRect(dc, &side, side_brush);
  DeleteObject(side_brush);
  RECT divider{kSidebarWidth - 1, 0, kSidebarWidth, client.bottom};
  HBRUSH divider_brush = CreateSolidBrush(RGB(21, 27, 33));
  FillRect(dc, &divider, divider_brush);
  DeleteObject(divider_brush);
  SetBkMode(dc, TRANSPARENT);

  // Menu fonts are process-lifetime objects: creating six fonts per repaint at
  // 60 Hz was pure GDI churn.
  static HFONT f_title = CreateFontA(25, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
      CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
  static HFONT f_head = CreateFontA(18, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
      CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
  static HFONT f_body = CreateFontA(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
      CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
  static HFONT f_small = CreateFontA(12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
      CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
  static HFONT f_tiny = CreateFontA(10, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
      CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
  HGDIOBJ old_font = SelectObject(dc, f_body);

  // --- sidebar: logo, search, grouped navigation -------------------------
  RECT logo{22, 22, 48, 48};
  fill_round_rect(dc, logo, RGB(13, 52, 60), RGB(32, 120, 136), 8);
  draw_center_text(dc, logo, "N", RGB(120, 235, 250));
  SelectObject(dc, f_head);
  draw_text(dc, 58, 20, "NZL", kUiText);
  SelectObject(dc, f_tiny);
  draw_text(dc, 100, 27, "STUDIO", kUiTextFaint);
  draw_text(dc, 58, 42, "WARHAX LAYOUT", RGB(58, 160, 176));

  RECT search{18, 72, kSidebarWidth - 18, 106};
  fill_round_rect(dc, search, RGB(13, 18, 22), RGB(26, 33, 40), 8);
  SelectObject(dc, f_small);
  draw_text(dc, search.left + 12, search.top + 9, "Search settings...", RGB(72, 83, 95));

  for (int i = 0; i < kNavCount; ++i) {
    if (i == 0 || std::strcmp(kPages[i].group, kPages[i - 1].group) != 0) {
      RECT heading = nav_rect(i);
      SelectObject(dc, f_tiny);
      draw_text(dc, 24, heading.top - kNavGroupH + 4, kPages[i].group, RGB(96, 110, 124));
    }
    const RECT item = nav_rect(i);
    const bool active = kPages[i].tab == c.menu_tab;
    const bool hovered = i == c.hover_tab;
    if (active)
      fill_round_rect(dc, item, RGB(14, 26, 30), RGB(24, 46, 52), 8);
    else if (hovered)
      fill_round_rect(dc, item, RGB(15, 20, 25), RGB(26, 33, 40), 8);
    if (active) {
      RECT bar{item.left, item.top + 8, item.left + 3, item.bottom - 8};
      HBRUSH bar_brush = CreateSolidBrush(kUiAccent);
      FillRect(dc, &bar, bar_brush);
      DeleteObject(bar_brush);
    }
    HPEN icon_pen = CreatePen(PS_SOLID, 1, active ? RGB(72, 200, 220) : kUiTextFaint);
    HGDIOBJ icon_old_pen = SelectObject(dc, icon_pen);
    HGDIOBJ icon_old_brush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
    Ellipse(dc, item.left + 14, item.top + 11, item.left + 26, item.top + 23);
    SelectObject(dc, icon_old_brush);
    SelectObject(dc, icon_old_pen);
    DeleteObject(icon_pen);
    SelectObject(dc, f_body);
    draw_text(dc, item.left + 38, item.top + 9, kPages[i].nav,
              active ? RGB(236, 246, 250) : RGB(150, 160, 172));
  }

  SelectObject(dc, f_body);
  draw_text(dc, 22, client.bottom - 64, "NZL CONTROL", RGB(196, 206, 216));
  SelectObject(dc, f_tiny);
  draw_text(dc, 22, client.bottom - 44, "INSERT   open / close menu", kUiTextFaint);
  draw_text(dc, 22, client.bottom - 29, "END      exit overlay", kUiTextFaint);

  // --- top bar: status pills and the close button ------------------------
  char pill_text[64] = {};
  RECT state_pill{client.right - 372, 14, client.right - 236, 42};
  std::snprintf(pill_text, sizeof(pill_text), "%s",
                c.esp_ready ? "live" : "waiting...");
  draw_pill(dc, state_pill, pill_text, c.esp_ready ? kUiGreen : kUiRed,
            c.esp_ready ? kUiGreen : kUiRed, true, f_small);
  RECT fps_pill{client.right - 228, 14, client.right - 140, 42};
  std::snprintf(pill_text, sizeof(pill_text), "tgt %zu", c.render.size());
  draw_pill(dc, fps_pill, pill_text, kUiTextDim, kUiTextDim, false, f_small);
  RECT key_pill{client.right - 132, 14, client.right - 60, 42};
  draw_pill(dc, key_pill, kMenuKeyNames[std::clamp(c.menu_key, 0, 3)], kUiTextDim,
            kUiTextDim, false, f_small);
  RECT close{client.right - 52, 12, client.right - 20, 44};
  fill_round_rect(dc, close, c.hover_close ? RGB(70, 26, 34) : RGB(20, 26, 32),
                  c.hover_close ? kUiRed : RGB(36, 44, 52), 8);
  SelectObject(dc, f_body);
  draw_center_text(dc, close, "X", c.hover_close ? RGB(255, 226, 231) : kUiTextDim);

  // --- page heading ------------------------------------------------------
  const MenuPage& page = kPages[std::clamp(nav_index_of(c.menu_tab), 0, kNavCount - 1)];
  const int content_x = kSidebarWidth + 22;
  SelectObject(dc, f_tiny);
  draw_text(dc, content_x, 64, page.kicker, RGB(58, 160, 176));
  SelectObject(dc, f_title);
  draw_text(dc, content_x, 80, page.title, kUiText);
  SelectObject(dc, f_small);
  draw_text(dc, content_x, 118, page.subtitle, kUiTextDim);
  SelectObject(dc, f_title);
  draw_fit_text(dc, RECT{client.right - 130, 70, client.right - 56, 122}, page.number,
                RGB(32, 74, 84), DT_RIGHT | DT_TOP | DT_SINGLELINE);

  // --- section cards -----------------------------------------------------
  size_t option_count = 0;
  const MenuOption* options = page_options(c.menu_tab, option_count);
  const MenuLayout& layout = menu_layout(c.menu_tab);
  const int saved_clip = SaveDC(dc);
  IntersectClipRect(dc, kSidebarWidth, kRowsTop - 24, kMenuWidth, kMenuHeight - 8);
  for (int box_index = 0; box_index < layout.box_count; ++box_index) {
    const MenuSectionBox& box = layout.boxes[box_index];
    fill_round_rect(dc, RECT{box.left, box.top, box.right, box.bottom}, kUiCard,
                    kUiCardEdge, 12);
    HBRUSH dot = CreateSolidBrush(kUiRed);
    HPEN dot_pen = CreatePen(PS_SOLID, 1, kUiRed);
    HGDIOBJ old_brush = SelectObject(dc, dot);
    HGDIOBJ old_pen = SelectObject(dc, dot_pen);
    Ellipse(dc, box.left + 18, box.top + 12, box.left + 25, box.top + 19);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(dot);
    DeleteObject(dot_pen);
    SelectObject(dc, f_tiny);
    draw_text(dc, box.left + 34, box.top + 9, box.title, RGB(198, 208, 218));
    for (int row = 0; row < box.count; ++row) {
      const size_t option_index = box.first + static_cast<size_t>(row);
      if (option_index >= option_count) break;
      draw_menu_option(dc, c, options[option_index], option_index, f_body, f_small, f_small);
    }
  }
  RestoreDC(dc, saved_clip);
  // Scrollbar: only when there is something below the fold, so the owner can see
  // that the list continues instead of guessing.
  if (g_menu_max_scroll > 0) {
    const int track_top = kRowsTop - 16;
    const int track_bottom = kMenuHeight - 20;
    const int track_h = track_bottom - track_top;
    RECT track{kMenuWidth - 14, track_top, kMenuWidth - 8, track_bottom};
    fill_round_rect(dc, track, RGB(18, 22, 28), RGB(30, 38, 46), 3);
    const int thumb_h = std::max(40, track_h * (track_h) / (track_h + g_menu_max_scroll));
    const int thumb_y = track_top + (track_h - thumb_h) * g_menu_scroll /
                                        std::max(1, g_menu_max_scroll);
    RECT thumb{track.left, thumb_y, track.right, thumb_y + thumb_h};
    fill_round_rect(dc, thumb, RGB(196, 92, 236), RGB(196, 92, 236), 3);
  }

  // --- status strip ------------------------------------------------------
  RECT status{content_x, client.bottom - kStatusH - 12, client.right - 22,
              client.bottom - 12};
  fill_round_rect(dc, status, RGB(12, 16, 21), RGB(24, 31, 38), 10);
  SelectObject(dc, f_tiny);
  draw_fit_text(dc, RECT{status.left + 12, status.top + 8, status.right - 12, status.bottom - 6},
                c.status.c_str(), c.esp_ready ? RGB(150, 214, 178) : RGB(226, 196, 140),
                DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);

  SelectObject(dc, old_font);
  DeleteObject(f_title);
  DeleteObject(f_head);
  DeleteObject(f_body);
  DeleteObject(f_small);
  DeleteObject(f_tiny);
}
static RECT g_option_rect_drag{};
static int g_drag_option = -1;
static bool g_drag_modified = false;
static int g_menu_cursor_show_calls = 0;
static bool set_menu_visible(bool visible);
static void focus_window(HWND target) {
  if (!target || !IsWindow(target)) return;
  HWND fg = GetForegroundWindow();
  DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
  DWORD myThread = GetCurrentThreadId();
  bool attached = fgThread && fgThread != myThread && AttachThreadInput(myThread, fgThread, TRUE);
  BringWindowToTop(target);
  SetForegroundWindow(target);
  SetFocus(target);
  if (attached) AttachThreadInput(myThread, fgThread, FALSE);
}
static bool set_menu_visible(bool visible) {
  if (!g_ctx) return false;
  HWND menu = nullptr; HWND game = nullptr; int x = 32, y = 48;
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_ctx->menu == visible) return true;
    g_ctx->menu = visible;
    if (!visible) {
      g_ctx->hover_tab = -1;
      g_ctx->hover_option = -1;
      g_ctx->hover_close = false;
    }
    menu = g_ctx->menu_wnd;
    game = g_game_wnd;
    x = g_ctx->menu_x; y = g_ctx->menu_y;
  }
  ClipCursor(nullptr);
  if (visible) {
    int cursor_count = 0;
    do {
      cursor_count = ShowCursor(TRUE);
      ++g_menu_cursor_show_calls;
    } while (cursor_count < 0);
    if (menu) {
      SetWindowPos(menu, HWND_TOPMOST, x, y, kMenuWidth, kMenuHeight, SWP_SHOWWINDOW);
      focus_window(menu);
      SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
      InvalidateRect(menu, nullptr, FALSE);
    }
  } else {
    if (g_drag_option >= 0) {
      const bool save_drag = g_drag_modified;
      g_drag_option = -1;
      g_drag_modified = false;
      if (GetCapture() == menu) ReleaseCapture();
      if (save_drag) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_ctx) save_settings(*g_ctx);
      }
    }
    if (menu) ShowWindow(menu, SW_HIDE);
    while (g_menu_cursor_show_calls > 0) {
      ShowCursor(FALSE);
      --g_menu_cursor_show_calls;
    }
    if (game && IsWindow(game)) focus_window(game);
  }
  return true;
}
static LRESULT CALLBACK overlay_wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_ERASEBKGND) return 1;
  if (msg == WM_PAINT) {
    static ULONGLONG paint_window_start = 0;
    static uint32_t paint_frames = 0;
    ULONGLONG paint_now = GetTickCount64();
    if (!paint_window_start) paint_window_start = paint_now;
    ++paint_frames;
    ULONGLONG paint_elapsed = paint_now - paint_window_start;
    if (paint_elapsed >= 1000) {
      uint64_t milli_fps = (uint64_t)paint_frames * 1000000ULL / paint_elapsed;
      g_overlay_paint_millifps.store((uint32_t)milli_fps, std::memory_order_relaxed);
      paint_frames = 0; paint_window_start = paint_now;
    }
    {
      const uint64_t published = g_esp_publish_ms.load(std::memory_order_relaxed);
      if (published && paint_now >= published && paint_now - published < 200) {
        const uint32_t lag = static_cast<uint32_t>(paint_now - published);
        const uint32_t previous = g_paint_lag_ms.load(std::memory_order_relaxed);
        g_paint_lag_ms.store(previous ? (previous * 3 + lag) / 4 : lag,
                             std::memory_order_relaxed);
      }
    }
    PAINTSTRUCT ps; HDC target = BeginPaint(h, &ps);
    RECT rc{}; GetClientRect(h, &rc);
    const int paint_width = rc.right - rc.left, paint_height = rc.bottom - rc.top;
    HDC dc = target;
    // One persistent back buffer. Creating a compatible DC and a screen-sized
    // bitmap on every repaint was the largest single cost in the overlay at
    // sixty frames a second, and it is what made the ESP feel a beat behind.
    static HDC paint_buffer = nullptr;
    static HBITMAP paint_bitmap = nullptr;
    static int buffer_w = 0, buffer_h = 0;
    const bool buffer_usable = paint_width > 0 && paint_height > 0;
    if (buffer_usable && (!paint_buffer || buffer_w != paint_width || buffer_h != paint_height)) {
      if (paint_bitmap) DeleteObject(paint_bitmap);
      if (paint_buffer) DeleteDC(paint_buffer);
      paint_buffer = CreateCompatibleDC(target);
      paint_bitmap = paint_buffer ? CreateCompatibleBitmap(target, paint_width, paint_height)
                                  : nullptr;
      buffer_w = paint_width;
      buffer_h = paint_height;
      if (!paint_bitmap) {
        if (paint_buffer) DeleteDC(paint_buffer);
        paint_buffer = nullptr;
        buffer_w = buffer_h = 0;
      }
    }
    HGDIOBJ paint_old_bitmap = nullptr;
    if (paint_buffer && paint_bitmap) {
      paint_old_bitmap = SelectObject(paint_buffer, paint_bitmap);
      dc = paint_buffer;
    }
    HBRUSH black = CreateSolidBrush(RGB(0, 0, 0)); FillRect(dc, &rc, black); DeleteObject(black);
    SetBkMode(dc, TRANSPARENT);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_ctx) {
      if (!g_ctx->esp_ready && (g_ctx->show_status || g_ctx->menu)) {
        SetTextColor(dc, RGB(232, 192, 132));
        RECT status_rect{12, 12, std::max(static_cast<int>(rc.right) - 12, 13), 92};
        DrawTextA(dc, g_ctx->status.c_str(), -1, &status_rect,
                  DT_LEFT | DT_TOP | DT_NOPREFIX | DT_WORDBREAK | DT_END_ELLIPSIS);
      } else {
        HPEN pen = CreatePen(PS_SOLID, 2, RGB(216, 160, 255));
        HPEN thin = CreatePen(PS_SOLID, 1, RGB(177, 106, 244));
        // Idle colour for the aim ring: present, but quiet enough to look at for an
        // hour. It brightens to the accent colour only while the key is held.
        HPEN ring_idle = CreatePen(PS_SOLID, 1, RGB(112, 112, 126));
        HGDIOBJ oldpen = SelectObject(dc, pen); HGDIOBJ oldfont = SelectObject(dc, overlay_esp_font());
        // The debug block is opt-in: only the menu (or the toggle) brings it back.
        if (g_ctx->show_status || g_ctx->menu) {
          RECT status_rect{12, 12, std::max(static_cast<int>(rc.right) - 12, 13), 68};
          SetTextColor(dc, RGB(190, 145, 255));
          DrawTextA(dc, g_ctx->status.c_str(), -1, &status_rect,
                    DT_LEFT | DT_TOP | DT_NOPREFIX | DT_WORDBREAK | DT_END_ELLIPSIS);
        }
        // Palette: one pen per role so a hundred boxes do not cost a hundred
        // GDI objects per frame. Criminals are red, police blue, citizens green,
        // settlers white, unknown purple, corpses grey.
        HPEN role_pens[7] = {
            CreatePen(PS_SOLID, 2, RGB(238, 92, 92)),   // 0 criminal
            CreatePen(PS_SOLID, 2, RGB(104, 170, 240)), // 1 police
            CreatePen(PS_SOLID, 2, RGB(126, 214, 154)), // 2 citizen
            CreatePen(PS_SOLID, 2, RGB(226, 228, 234)), // 3 settler
            CreatePen(PS_SOLID, 2, RGB(196, 168, 236)), // 4 unknown
            CreatePen(PS_SOLID, 2, RGB(124, 126, 134)), // 5 dead
            CreatePen(PS_SOLID, 2, RGB(74, 220, 156)),  // 6 friend / teammate
        };
        HPEN outline_pen = CreatePen(PS_SOLID, 4, RGB(10, 9, 14));
        HPEN guide_pen = CreatePen(PS_SOLID, 1, RGB(96, 74, 124));
        HPEN skeleton_back_pen = CreatePen(PS_SOLID, 3, RGB(8, 8, 10));
        // Two helpers instead of more pens: GDI objects are created once per
        // frame here, so the only way to get a second accent colour for free is
        // to blend the role colour towards the panel.
        const auto dim = [](COLORREF colour, float factor) {
          return RGB(static_cast<int>(GetRValue(colour) * factor),
                     static_cast<int>(GetGValue(colour) * factor),
                     static_cast<int>(GetBValue(colour) * factor));
        };
        // Every brush and pen the player pass needs, created once per paint. The
        // pass used to create and delete eight GDI objects per player: twenty-
        // seven players at sixty frames a second is thirteen thousand objects a
        // second, and the paint lag in the run-16 log (78-105 ms) is what that
        // costs. Nothing below creates a GDI object inside the loop any more.
        // One hairline pen per role: the frame and the skeleton are drawn one pixel
        // wide now, over a dark underlay. Two-pixel coloured frames on a dark
        // shadow read as clip art, which is most of what "the visuals look
        // generated" meant.
        HBRUSH role_fill[7];
        HPEN hair_pens[7];
        for (int i = 0; i < 7; ++i) {
          role_fill[i] = CreateSolidBrush(role_slot_color(i));
          hair_pens[i] = CreatePen(PS_SOLID, 1, role_slot_color(i));
        }
        HBRUSH hp_fills[3] = {CreateSolidBrush(RGB(98, 224, 132)),
                              CreateSolidBrush(RGB(240, 196, 84)),
                              CreateSolidBrush(RGB(238, 88, 88))};
        // One shared dark for every track and underlay: the old pass used three
        // slightly different near-blacks, which is why nothing on screen lined up
        // in tone.
        HBRUSH panel_brush = CreateSolidBrush(RGB(12, 12, 14));
        HBRUSH armor_brush = CreateSolidBrush(RGB(198, 216, 238));
        // Colours come from the role and from nothing else. The id-based fallback
        // of round 10 is gone: it changed the colour of a player between matches
        // ("esp каждый раз меняет цвет") and told the owner nothing.
        for (auto& e : g_ctx->render) {
          if (!e.on_screen) continue;
          if (e.self_player && g_ctx->hide_self) continue;
          if (e.dead) {
            // The owner asked for the opposite of a corpse box: nothing on the
            // body, a marker on the bag it dropped.
            if (!g_ctx->show_dead) continue;
            const float bx = (e.hx + e.fx) * 0.5f;
            const float by = e.fy - 4.0f;
            POINT gem[4] = {{static_cast<LONG>(bx), static_cast<LONG>(by - 7)},
                            {static_cast<LONG>(bx + 6), static_cast<LONG>(by)},
                            {static_cast<LONG>(bx), static_cast<LONG>(by + 7)},
                            {static_cast<LONG>(bx - 6), static_cast<LONG>(by)}};
            SelectObject(dc, role_pens[5]);
            HGDIOBJ old_brush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
            Polygon(dc, gem, 4);
            SelectObject(dc, old_brush);
            char bag[32];
            std::snprintf(bag, sizeof(bag), "BAG %.0fm", e.dist);
            SetTextColor(dc, RGB(170, 170, 170));
            TextOutA(dc, static_cast<int>(bx) + 9, static_cast<int>(by) - 7, bag,
                     static_cast<int>(std::strlen(bag)));
            continue;
          }
          // The box is measured against the body itself: the top is the head
          // joint and the bottom is the lower of the two feet, both read from the
          // game's skeleton. This is what stops the frame from floating above a
          // crouching or seated target, and why it no longer sits a head too high
          // ("esp поднятие"). Without a rig it falls back to the projected feet
          // and head of the constant-height column.
          const int box_top = e.box_measured ? static_cast<int>(e.top_y)
                                             : static_cast<int>(e.hy);
          const int box_bottom = e.box_measured ? static_cast<int>(e.bottom_y)
                                                : static_cast<int>(e.fy);
          const float hgt = static_cast<float>(box_bottom - box_top);
          if (hgt < 2.0f) continue;
          // A teammate is green whatever the role is: role colour is a guess from
          // an unverified enum, the friend list is the owner's own answer.
          const int slot = (e.friend_of_mine && g_ctx->friend_colors) ? 6
                           : (e.dead ? 5
                                     : (g_ctx->role_colors ? role_slot(e.role) : 3));
          const COLORREF col = role_slot_color(slot);
          int top = box_top;
          int bottom = box_bottom;
          if (top >= bottom) continue;
          // The box comes from the projected shoulder line when that worked;
          // the fallback only exists so a single bad projection cannot blank a
          // player completely.
          float wid = std::max(hgt * 0.44f, 6.0f);
          int left = static_cast<int>(e.hx - wid * 0.5f);
          int right = static_cast<int>(e.hx + wid * 0.5f);
          if (e.box_valid) {
            left = static_cast<int>(e.lx);
            right = static_cast<int>(e.rx);
            wid = static_cast<float>(right - left);
            if (wid < 3.0f) { wid = 3.0f; right = left + 3; }
          }
          // A shoulder line with one unreliable endpoint comes out far too wide or
          // far too narrow - that is the box the owner saw "next to him instead of
          // on him". Anything outside human proportions is pulled back to a
          // plausible width centred on the head, which projects first and worst.
          {
            // The shoulder line only supplies the *width*; the box is always
            // centred on the head projection, which is the one point that never
            // drifts sideways. A shoulder endpoint landing on the wrong edge used
            // to push the whole box off the body ("прямоугольник рядом с ним").
            const float span = static_cast<float>(right - left);
            const float want = std::clamp(span, hgt * 0.22f, hgt * 0.55f);
            left = static_cast<int>(e.hx - want * 0.5f);
            right = static_cast<int>(e.hx + want * 0.5f);
            wid = static_cast<float>(right - left);
          }
          const float cx = (left + right) * 0.5f;
          SetTextColor(dc, col);
          if (g_ctx->tracers) {
            SelectObject(dc, guide_pen);
            MoveToEx(dc, g_ctx->width / 2, g_ctx->height, nullptr);
            LineTo(dc, static_cast<int>(e.fx), static_cast<int>(e.fy));
          }
          if (g_ctx->show_boxes) {
            HGDIOBJ oldbrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
            // Dark 4 px pass first: a thin bright line disappears against a
            // white wall or a sunset, which is half of "looks fake".
            for (int pass = 0; pass < 2; ++pass) {
              SelectObject(dc, pass == 0 ? outline_pen : hair_pens[slot]);
              if (g_ctx->box_corners) {
                const int arm_x = std::max(static_cast<int>(wid * 0.35f), 3);
                const int arm_y = std::max(static_cast<int>(hgt * 0.22f), 3);
                const int edges[8][4] = {
                    {left, top, left + arm_x, top},
                    {left, top, left, top + arm_y},
                    {right, top, right - arm_x, top},
                    {right, top, right, top + arm_y},
                    {left, bottom, left + arm_x, bottom},
                    {left, bottom, left, bottom - arm_y},
                    {right, bottom, right - arm_x, bottom},
                    {right, bottom, right, bottom - arm_y},
                };
                for (const auto& edge : edges) {
                  MoveToEx(dc, edge[0], edge[1], nullptr);
                  LineTo(dc, edge[2], edge[3]);
                }
              } else {
                Rectangle(dc, left, top, right, bottom);
              }
            }
            SelectObject(dc, oldbrush);
            // The double frame is gone. A rectangle plus a rectangle three pixels
            // inside it was the single busiest thing on the screen and it never
            // told the eye anything the outer frame did not.
          }
          if (g_ctx->show_armor && e.armor) {
            // Armour is the same bar as health, mirrored to the other side and
            // filled from the bottom: two identical instruments read as one
            // design, and the shield badge that used to sit here read as a
            // sticker glued to the box.
            const int bar_x = right + 4;
            RECT track{bar_x, top, bar_x + 3, bottom};
            FillRect(dc, &track, panel_brush);
            const int lit_h = std::max(static_cast<int>(hgt * 0.5f), 3);
            RECT lit{bar_x, bottom - lit_h, bar_x + 3, bottom};
            FillRect(dc, &lit, armor_brush);
          }
          if (g_ctx->show_hp && e.hp >= 0 && e.maxhp > 0) {
            // Magazine-style segmented bar: 3 px lit, 1 px gap. A solid block
            // tells the same number but reads as a progress bar from a desktop
            // app, not as something that belongs in this game.
            const int bar_x = left - 6;
            RECT track{bar_x, top, bar_x + 3, bottom};
            FillRect(dc, &track, panel_brush);
            const float frac = std::clamp(static_cast<float>(e.hp) / static_cast<float>(e.maxhp), 0.0f, 1.0f);
            HBRUSH fill_brush = hp_fills[frac > 0.6f ? 0 : (frac > 0.3f ? 1 : 2)];
            const int filled = std::max(static_cast<int>(hgt * frac), 1);
            RECT lit{bar_x, bottom - filled, bar_x + 3, bottom};
            FillRect(dc, &lit, fill_brush);
          }
          // Real skeleton: the game's own Transform hierarchy, forward-kinematics
          // to world space and projected with the same camera as the box. Every
          // segment is a parent -> child link, so it is the actual body, not a
          // drawing of one.
          if (g_ctx->show_skeleton) {
            // Fourteen points, one per body part, joined the way a body is
            // joined. The game's own hierarchy has well over a hundred joints
            // including fingers and props; drawing it was a cloud of dots on the
            // torso and the owner asked for the least that still reads as a
            // pose. The hierarchy is still the fallback for a body whose parts
            // did not classify (loot pose, half-spawned ragdoll).
            static const int kPartLinks[][2] = {
                {kPartHead, kPartNeck},       {kPartNeck, kPartChest},
                {kPartChest, kPartPelvis},    {kPartChest, kPartShoulderL},
                {kPartShoulderL, kPartElbowL}, {kPartElbowL, kPartHandL},
                {kPartChest, kPartShoulderR}, {kPartShoulderR, kPartElbowR},
                {kPartElbowR, kPartHandR},    {kPartPelvis, kPartKneeL},
                {kPartKneeL, kPartFootL},     {kPartPelvis, kPartKneeR},
                {kPartKneeR, kPartFootR}};
            // Drawn only when the rig passed the same test the aim uses. The
            // fourteen-point body is a good drawing of a body only if the fourteen
            // points are where the game keeps them; when the part map is wrong the
            // result is the sausage the owner described, and the game's own
            // two-hundred-joint hierarchy looks like a cloud. Neither is drawn any
            // more: an untrusted rig shows the box, which is measured and checked.
            // The part map does not match this game's joint order, so the fourteen
            // named points are useless - but the game's own hierarchy is not. Drawn
            // with a filter that is geometry, not a table: a bone is a parent-child
            // link between four and ninety pixels long whose both ends fall inside
            // the drawn frame. Fingers project to one or two pixels even up close
            // and weapons are longer than the man, so the filter removes exactly the
            // two things that made this a cloud.
            const auto inside_body = [&](float x, float y) {
              const float mx = std::max((right - left) * 0.35f, 12.0f);
              const float my = std::max(hgt * 0.15f, 10.0f);
              return x >= left - mx && x <= right + mx && y >= top - my && y <= bottom + my;
            };
            if (e.skel_count > 1) {
              for (int pass = 0; pass < 2; ++pass) {
                SelectObject(dc, pass == 0 ? skeleton_back_pen : hair_pens[slot]);
                for (int j = 0; j < e.skel_count; ++j) {
                  const int parent = e.skel_parent[j];
                  if (parent < 0 || parent >= e.skel_count) continue;
                  const float x1 = e.skel_x[parent], y1 = e.skel_y[parent];
                  const float x2 = e.skel_x[j], y2 = e.skel_y[j];
                  const float dx = x2 - x1, dy = y2 - y1;
                  const float length = std::sqrt(dx * dx + dy * dy);
                  if (length < 3.0f || length > 60.0f) continue;
                  // No single bone is longer than 40% of the body: that drops the
                  // long links that join a hand to a weapon or a foot to the ground.
                  if (length > hgt * 0.4f) continue;
                  if (!inside_body(x1, y1) || !inside_body(x2, y2)) continue;
                  MoveToEx(dc, static_cast<int>(x1), static_cast<int>(y1), nullptr);
                  LineTo(dc, static_cast<int>(x2), static_cast<int>(y2));
                }
              }
              // Joints. With two hundred joints this was a cloud; with the filtered
              // set it is two dozen and it is what makes the figure read as a
              // skeleton rather than as a wireframe.
              for (int j = 0; j < e.skel_count; ++j) {
                const int parent = e.skel_parent[j];
                if (parent < 0 || parent >= e.skel_count) continue;
                const float dx = e.skel_x[j] - e.skel_x[parent];
                const float dy = e.skel_y[j] - e.skel_y[parent];
                const float length = std::sqrt(dx * dx + dy * dy);
                if (length < 3.0f || length > 60.0f || length > hgt * 0.4f) continue;
                if (!inside_body(e.skel_x[j], e.skel_y[j])) continue;
                const int jx = static_cast<int>(e.skel_x[j]);
                const int jy = static_cast<int>(e.skel_y[j]);
                RECT joint{jx - 1, jy - 1, jx + 2, jy + 2};
                FillRect(dc, &joint, role_fill[slot]);
              }
            }
          }
          if (g_ctx->show_text) {
            // Two lines in a rounded chip: the nickname as the headline, and
            // role / distance / weapon / health as a quieter second line. One
            // long line of tags was unreadable at a glance and grew into the
            // next player's box.
            std::wstring headline = e.nickname;
            if (headline.empty()) headline = L"#" + std::to_wstring(e.id);
            if (e.friend_of_mine && g_ctx->friend_colors) headline += L"  \u00B7  TEAM";
            std::wstring meta;
            // A single middot between facts instead of the four spaces the old
            // label used: the line now reads as a set of fields rather than one
            // run-on string, and it stays narrow enough to fit over the box.
            const auto push_field = [&meta](const std::wstring& field) {
              if (field.empty()) return;
              if (!meta.empty()) meta += L"  \u00B7  ";
              meta += field;
            };
            if (g_ctx->show_roles && e.role >= 0 && e.role < kRoleCount) {
              std::wstring role_name;
              for (const char* ch = kRoleNames[e.role]; *ch; ++ch)
                role_name.push_back(static_cast<wchar_t>(*ch));
              push_field(role_name);
            }
            push_field(std::to_wstring(static_cast<int>(std::lround(e.dist))) + L"m");
            push_field(e.weapon);
            if (e.in_vehicle) push_field(L"CAR");
            if (g_ctx->show_hp && e.hp >= 0 && e.maxhp > 0) {
              const int pct = std::clamp(
                  static_cast<int>(std::lround(100.0f * static_cast<float>(e.hp) /
                                               static_cast<float>(e.maxhp))),
                  0, 100);
              push_field(L"HP " + std::to_wstring(pct) + L"%");
            } else if (g_ctx->show_hp && e.hp >= 0) {
              push_field(L"HP " + std::to_wstring(e.hp));
            }
            // No panel behind the text. A rounded dark pill under every name turned
            // the screen into a list of chat bubbles; a one pixel drop shadow keeps
            // the text readable over a white wall or a sunset without adding a
            // single shape. The role tab to the left of the name is the only accent
            // left, and it is two pixels wide.
            SIZE head_size{}, meta_size{};
            SelectObject(dc, overlay_esp_font());
            GetTextExtentPoint32W(dc, headline.c_str(), static_cast<int>(headline.size()), &head_size);
            SelectObject(dc, overlay_small_font());
            GetTextExtentPoint32W(dc, meta.c_str(), static_cast<int>(meta.size()), &meta_size);
            SetBkMode(dc, TRANSPARENT);
            // A one pixel shadow at +1/+1 disappears over a bright wall, so the text
            // is outlined on all four sides: four dark passes, then the colour. That
            // is what makes small text readable over any background.
            const auto outlined = [&](int x, int y, const std::wstring& text, COLORREF fill) {
              SetTextColor(dc, RGB(7, 7, 9));
              TextOutW(dc, x + 1, y, text.c_str(), static_cast<int>(text.size()));
              TextOutW(dc, x - 1, y, text.c_str(), static_cast<int>(text.size()));
              TextOutW(dc, x, y + 1, text.c_str(), static_cast<int>(text.size()));
              TextOutW(dc, x, y - 1, text.c_str(), static_cast<int>(text.size()));
              SetTextColor(dc, fill);
              TextOutW(dc, x, y, text.c_str(), static_cast<int>(text.size()));
            };
            // The second line is dropped on a small box: at forty metres a player is
            // twenty pixels tall and the meta line was taller than the man, which
            // is half of why a full server looked like a wall of text.
            const bool show_meta = !meta.empty() && hgt >= 34.0f;
            int name_x = static_cast<int>(cx) - head_size.cx / 2;
            if (name_x < 2) name_x = 2;
            const int block_h = head_size.cy + (show_meta ? meta_size.cy - 1 : 0);
            const int name_y = top - 6 - block_h;
            SelectObject(dc, overlay_esp_font());
            outlined(name_x, name_y, headline,
                     e.dead ? RGB(176, 176, 182) : RGB(250, 252, 255));
            if (show_meta) {
              SelectObject(dc, overlay_small_font());
              const int meta_x = static_cast<int>(cx) - meta_size.cx / 2;
              const int meta_y = name_y + head_size.cy;
              // Neutral grey, not the role colour: on a sunset or a white wall a
              // tinted small font is unreadable, and the role colour already has
              // two places of its own (the frame and the bars).
              outlined(meta_x < 2 ? 2 : meta_x, meta_y, meta, RGB(222, 224, 230));
            }
          }
        }
        for (int i = 0; i < 7; ++i) {
          DeleteObject(role_fill[i]);
          DeleteObject(hair_pens[i]);
        }
        for (HBRUSH brush : hp_fills) DeleteObject(brush);
        DeleteObject(panel_brush);
        DeleteObject(armor_brush);
        if (g_ctx->show_cars) {
          SelectObject(dc, thin);
          HGDIOBJ oldbrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
          SetTextColor(dc, RGB(255, 190, 90));
          for (auto& car : g_ctx->cars) {
            if (!car.on || car.behind) continue;
            const int x = static_cast<int>(car.sx), y = static_cast<int>(car.sy);
            Rectangle(dc, x - 9, y - 6, x + 9, y + 6);
            char text[64];
            if (car.name[0])
              std::snprintf(text, sizeof(text), "%s %.0fm", car.name, car.dist);
            else
              std::snprintf(text, sizeof(text), "CAR %.0fm", car.dist);
            TextOutA(dc, x + 12, y - 7, text, static_cast<int>(std::strlen(text)));
          }
          SelectObject(dc, oldbrush);
        }
        if (g_ctx->show_loot) {
          SelectObject(dc, thin);
          HGDIOBJ oldbrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
          // Four hundred objects live in the loot dictionaries; drawing every
          // one of them means four hundred GDI diamonds and labels per frame.
          // The nearest ones are what matters, so the count is capped.
          int loot_drawn = 0;
          for (auto& loot : g_ctx->loot) {
            if (!loot.on || loot.behind) continue;
            if (++loot_drawn > 64) break;
            // Kinds: 0 loot, 1 node/container, 2 crate/box, 3 hiding place.
            static const COLORREF kind_colour[4] = {RGB(255, 226, 130), RGB(150, 220, 255),
                                                    RGB(255, 170, 90), RGB(180, 255, 200)};
            // Rarity wins over the kind colour: orange "LEGENDARY" tells the
            // owner something, "NODE" does not.
            static const char* kind_name[4] = {"LOOT", "NODE", "BOX", "HIDE"};
            SetTextColor(dc, loot.rarity >= 1 && loot.rarity <= 6
                                 ? loot_rarity_color(loot.rarity)
                                 : kind_colour[loot.kind < 4 ? loot.kind : 0]);
            const int x = static_cast<int>(loot.sx), y = static_cast<int>(loot.sy);
            // Diamond, like a ground item marker rather than another box.
            MoveToEx(dc, x, y - 5, nullptr); LineTo(dc, x + 5, y);
            LineTo(dc, x, y + 5); LineTo(dc, x - 5, y); LineTo(dc, x, y - 5);
            char text[64];
            // The object's own id string ("LOCKPICK 1", "MEDKIT 2") beats a
            // generic "LOOT": that is what the owner kept asking for.
            std::snprintf(text, sizeof(text), "%s %.0fm",
                          loot.name[0] ? loot.name : kind_name[loot.kind < 4 ? loot.kind : 0],
                          loot.dist);
            TextOutA(dc, x + 8, y - 6, text, static_cast<int>(std::strlen(text)));
            // The rarity tier as a word under the name ("UNCOMMON", "LEGENDARY"):
            // the colour alone does not say which tier an item is, and the owner
            // asked to see the value, not just a tinted diamond. NoRare (0) draws
            // nothing - a container with no item is not "COMMON".
            if (const char* tier = loot_rarity_name(loot.rarity); tier[0]) {
              TextOutA(dc, x + 8, y + 6, tier, static_cast<int>(std::strlen(tier)));
            }
          }
          SelectObject(dc, oldbrush);
        }
        if (g_ctx->show_npcs && !g_ctx->npcs.empty()) {
          // White hollow box, no HP bar: a civilian is not a target.
          SelectObject(dc, thin);
          HGDIOBJ oldbrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
          SetTextColor(dc, RGB(244, 246, 250));
          for (auto& npc : g_ctx->npcs) {
            if (!npc.on_screen) continue;
            const int half = 8;
            const int x = static_cast<int>(npc.hx), y = static_cast<int>(npc.hy);
            int top = y - half;
            int bottom = y + half;
            if (npc.box_valid && npc.fy < npc.hy) {
              top = static_cast<int>(npc.fy);
              bottom = y;
            }
            MoveToEx(dc, x - half, top, nullptr);
            LineTo(dc, x + half, top);
            LineTo(dc, x + half, bottom);
            LineTo(dc, x - half, bottom);
            LineTo(dc, x - half, top);
            char text[48];
            std::snprintf(text, sizeof(text), "NPC %.0fm", npc.dist);
            TextOutA(dc, x + half + 4, top - 2, text, static_cast<int>(std::strlen(text)));
          }
          SelectObject(dc, oldbrush);
        }
        if (!g_ctx->structures.empty()) {
          // Houses are big, protection modules are small; both are static, so a
          // frame plus a name is all they need.
          SelectObject(dc, thin);
          HGDIOBJ oldbrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
          static const COLORREF struct_colour[6] = {RGB(214, 220, 236), RGB(255, 110, 110),
                                                    RGB(255, 172, 64), RGB(255, 232, 120),
                                                    RGB(255, 214, 128), RGB(120, 226, 255)};
          // ContainerModel covers wardrobes, stash bags and crates alike, so the
          // label is the model type; "BAG" was a lie on a wardrobe.
          static const char* struct_name[6] = {"HOUSE", "PANEL",   "ALARM",
                                               "DETECT", "CONTAINER", "CAR LOOT"};
          for (auto& structure : g_ctx->structures) {
            if (!structure.on || structure.behind) continue;
            const uint8_t kind = structure.kind < 6 ? structure.kind : 0;
            SetTextColor(dc, struct_colour[kind]);
            const int x = static_cast<int>(structure.sx), y = static_cast<int>(structure.sy);
            const int half = kind == 0 ? 9 : (kind == 5 ? 7 : 5);
            MoveToEx(dc, x - half, y - half, nullptr);
            LineTo(dc, x + half, y - half);
            LineTo(dc, x + half, y + half);
            LineTo(dc, x - half, y + half);
            LineTo(dc, x - half, y - half);
            char text[48];
            std::snprintf(text, sizeof(text), "%s %.0fm",
                          structure.name[0] ? structure.name : struct_name[kind],
                          structure.dist);
            TextOutA(dc, x + half + 4, y - 6, text, static_cast<int>(std::strlen(text)));
          }
          SelectObject(dc, oldbrush);
        }
        if (g_ctx->aim && g_ctx->aim_fov > 0.0f) {
          // The circle is back, as the owner asked. One hairline ring at exactly the
          // distance the aim picks targets at, dim grey while the key is idle and
          // the accent colour while it is held, so the ring also says whether the
          // aim is armed. A three pixel dot marks the aim point in the middle.
          const int cx = g_ctx->width / 2, cy = g_ctx->height / 2;
          const int radius = std::max(static_cast<int>(g_ctx->aim_fov), 10);
          HGDIOBJ old_brush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
          SelectObject(dc, g_ctx->aim_active ? thin : ring_idle);
          Ellipse(dc, cx - radius, cy - radius, cx + radius, cy + radius);
          SelectObject(dc, old_brush);
          RECT centre{cx - 1, cy - 1, cx + 2, cy + 2};
          HBRUSH centre_brush = CreateSolidBrush(RGB(236, 238, 244));
          FillRect(dc, &centre, centre_brush);
          DeleteObject(centre_brush);
        }
        // Freecam banner: a flown camera is disorienting without a reminder of how
        // to steer it and how to get back. Shown only while F9 freecam is on.
        if (g_ctx->freecam_active) {
          const char* banner = "FREECAM  -  WASD move  |  arrows look  |  R/F up/down  |  "
                               "Shift fast  -  F9 exit";
          SelectObject(dc, overlay_small_font());
          SIZE bs{};
          GetTextExtentPoint32A(dc, banner, static_cast<int>(std::strlen(banner)), &bs);
          const int bx = std::max(static_cast<int>((g_ctx->width - bs.cx) / 2), 8);
          const int by = 14;
          RECT chip{bx - 8, by - 4, bx + bs.cx + 8, by + bs.cy + 4};
          HBRUSH bg = CreateSolidBrush(RGB(16, 20, 26));
          FillRect(dc, &chip, bg); DeleteObject(bg);
          SetTextColor(dc, RGB(120, 220, 255));
          TextOutA(dc, bx, by, banner, static_cast<int>(std::strlen(banner)));
        }
        // Big map removed from the menu; nothing draws it any more.
        if (g_ctx->show_radar) {
          // Round, north-stable-under-camera radar: rings, cross hairs, a sweep
          // arm, role coloured blips and an arrow for the owner.
          const int radius = std::clamp(g_ctx->radar_size, 70, 240);
          const int cx = g_ctx->radar_x > 0 ? g_ctx->radar_x
                                            : g_ctx->width - radius - 18;
          const int cy = g_ctx->radar_y > 0 ? g_ctx->radar_y : radius + 18;
          // The radar was the most "painted in a template" part of the screen:
          // a saturated purple disc with brighter purple rings. Neutral slate
          // with one soft accent reads as instrumentation, and stops competing
          // with the role colours of the blips inside it.
          HBRUSH back = CreateSolidBrush(RGB(12, 13, 18));
          HGDIOBJ oldbrush = SelectObject(dc, back);
          HPEN rim = CreatePen(PS_SOLID, 1, RGB(112, 120, 144));
          HPEN grid = CreatePen(PS_SOLID, 1, RGB(44, 48, 60));
          // One brush and one pen per role for the whole radar: the blips used to
          // create and delete a brush each, which at forty contacts is eighty GDI
          // objects per frame for a picture of dots.
          HBRUSH blip_fill[7];
          HPEN blip_pen[7];
          for (int i = 0; i < 7; ++i) {
            blip_fill[i] = CreateSolidBrush(role_slot_color(i));
            blip_pen[i] = CreatePen(PS_SOLID, 1, role_slot_color(i));
          }
          SelectObject(dc, rim);
          Ellipse(dc, cx - radius, cy - radius, cx + radius, cy + radius);
          SelectObject(dc, grid);
          for (int ring = 1; ring <= 3; ++ring) {
            const int r = radius * ring / 4;
            Ellipse(dc, cx - r, cy - r, cx + r, cy + r);
          }
          MoveToEx(dc, cx - radius, cy, nullptr); LineTo(dc, cx + radius, cy);
          MoveToEx(dc, cx, cy - radius, nullptr); LineTo(dc, cx, cy + radius);
          // Eight ticks on the bezel and a slow sweep arm. The radar had no moving
          // part at all, which is a large part of why it looked like a still
          // picture of dots rather than an instrument.
          for (int tick = 0; tick < 8; ++tick) {
            if (tick % 2 == 0) continue;  // the cross hairs already mark the axes
            const float angle = static_cast<float>(tick) * 0.7853982f;
            const float cos_a = std::cos(angle), sin_a = std::sin(angle);
            MoveToEx(dc, cx + static_cast<int>(cos_a * (radius - 5)),
                     cy + static_cast<int>(sin_a * (radius - 5)), nullptr);
            LineTo(dc, cx + static_cast<int>(cos_a * (radius - 2)),
                   cy + static_cast<int>(sin_a * (radius - 2)));
          }
          // No sweep. The owner's verdict on it was "радар рисует какие-то
          // вращающиеся линии", and he is right - a radar in a game that already
          // shows the world does not need an animation, and a fan of lines is read
          // as a rendering fault rather than as a sweep.

          SelectObject(dc, oldbrush);
          DeleteObject(back);
          // Numbers on the rings and a north marker: without them the radar is a
          // picture of dots and the owner has to count pixels to know whether a
          // contact is 40 or 90 metres away.
          {
            HGDIOBJ old_font = SelectObject(dc, overlay_small_font());
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(126, 134, 152));
            for (int ring = 1; ring <= 3; ++ring) {
              const int r = radius * ring / 4;
              char label[16];
              std::snprintf(label, sizeof(label), "%.0f",
                            g_ctx->radar_range * static_cast<float>(ring) / 4.0f);
              TextOutA(dc, cx + 3, cy - r - 12, label, static_cast<int>(std::strlen(label)));
            }
            SetTextColor(dc, RGB(150, 158, 178));
            TextOutA(dc, cx - 4, cy - radius - 14, "N", 1);
            SelectObject(dc, old_font);
          }
          const float yaw = std::atan2(g_ctx->cam_fwd.x, g_ctx->cam_fwd.z);
          const float scale = (radius - 4) / std::max(g_ctx->radar_range, 1.0f);
          auto plot = [&](float wx, float wz, float& px, float& py) {
            const float dx = wx - g_ctx->radar_cam.x, dz = wz - g_ctx->radar_cam.z;
            const float rx = dx * std::cos(yaw) - dz * std::sin(yaw);
            const float rz = dx * std::sin(yaw) + dz * std::cos(yaw);
            px = cx + rx * scale;
            py = cy - rz * scale;
          };
          // The radar draws the lobby, not `render`: the old source was culled by
          // distance and skipped anyone behind the camera, so the man 300 m away
          // simply did not exist on it. Far players are pinned to the rim.
          for (const auto& e : g_ctx->lobby) {
            if (!e.positioned) continue;
            // The owner is the white arrow in the middle; drawing him again as a
            // square put a blip on his own position ("радар показывает меня").
            if (e.self) continue;
            float px = 0, py = 0;
            plot(e.pos.x, e.pos.z, px, py);
            float ox = px - cx, oy = py - cy;
            const float rim = radius - 6.0f;
            const float radius_sq = ox * ox + oy * oy;
            const bool on_rim = radius_sq > rim * rim;
            if (on_rim) {
              const float length = std::sqrt(std::max(radius_sq, 1.0e-6f));
              px = cx + ox * (rim / length);
              py = cy + oy * (rim / length);
              ox = px - cx;
              oy = py - cy;
            }
            const int slot = (e.friend_of_mine && g_ctx->friend_colors) ? 6
                             : (e.dead ? 5 : (g_ctx->role_colors ? role_slot(e.role) : 4));
            const int bx = static_cast<int>(px), by = static_cast<int>(py);
            if (on_rim) {
              // A rim blip is small and hollow: it says "there, further", not
              // "right here", which a full-size square would claim.
              RECT blip{bx - 2, by - 2, bx + 2, by + 2};
              FillRect(dc, &blip, blip_fill[slot]);
              continue;
            }
            // Shape carries meaning as well as colour, which is what makes the
            // radar readable at a glance instead of "однотипный": teammates are
            // triangles, the dead are crosses, everyone else a square.
            if (slot == 6) {
              POINT tri[3] = {POINT{bx, by - 5}, POINT{bx + 4, by + 4}, POINT{bx - 4, by + 4}};
              HGDIOBJ old = SelectObject(dc, blip_fill[slot]);
              Polygon(dc, tri, 3);
              SelectObject(dc, old);
            } else if (slot == 5) {
              HGDIOBJ old = SelectObject(dc, blip_pen[slot]);
              MoveToEx(dc, bx - 4, by - 4, nullptr); LineTo(dc, bx + 4, by + 4);
              MoveToEx(dc, bx + 4, by - 4, nullptr); LineTo(dc, bx - 4, by + 4);
              SelectObject(dc, old);
            } else {
              // A dark one pixel border around every blip: on the slate disc a warm
              // colour alone was hard to separate from the rings behind it.
              RECT halo{bx - 4, by - 4, bx + 4, by + 4};
              FillRect(dc, &halo, back);
              RECT blip{bx - 3, by - 3, bx + 3, by + 3};
              FillRect(dc, &blip, blip_fill[slot]);
            }
          }
          for (auto& structure : g_ctx->structures) {
            if (g_ctx->radar_players_only) break;  // players only, as asked
            if (!structure.on) continue;
            float px = 0, py = 0;
            plot(structure.pos.x, structure.pos.z, px, py);
            const float ox = px - cx, oy = py - cy;
            if (ox * ox + oy * oy > (radius - 5.0f) * (radius - 5.0f)) continue;
            RECT blip{static_cast<int>(px) - (structure.kind == 0 ? 2 : 1),
                      static_cast<int>(py) - (structure.kind == 0 ? 2 : 1),
                      static_cast<int>(px) + (structure.kind == 0 ? 2 : 1),
                      static_cast<int>(py) + (structure.kind == 0 ? 2 : 1)};
            FillRect(dc, &blip, blip_fill[structure.kind == 0 ? 3 : 0]);
          }
          for (auto& car : g_ctx->cars) {
            if (g_ctx->radar_players_only) break;
            if (!car.on) continue;
            float px = 0, py = 0;
            plot(car.pos.x, car.pos.z, px, py);
            const float ox = px - cx, oy = py - cy;
            if (ox * ox + oy * oy > (radius - 5.0f) * (radius - 5.0f)) continue;
            Rectangle(dc, static_cast<int>(px) - 3, static_cast<int>(py) - 2,
                      static_cast<int>(px) + 3, static_cast<int>(py) + 2);
          }
          // Owner: a triangle pointing where the camera looks. plot() already
          // rotates the world so that the camera forward is straight up, so this
          // triangle is fixed - it used to be rotated by yaw a second time and
          // swung around the disc as the owner turned.
          POINT arrow[3] = {POINT{cx, cy - 8}, POINT{cx - 5, cy + 5}, POINT{cx + 5, cy + 5}};
          HBRUSH me = CreateSolidBrush(RGB(255, 255, 255));
          HGDIOBJ me_old = SelectObject(dc, me);
          Polygon(dc, arrow, 3);
          SelectObject(dc, me_old);
          DeleteObject(me);
          DeleteObject(rim);
          DeleteObject(grid);
          for (int i = 0; i < 7; ++i) {
            DeleteObject(blip_fill[i]);
            DeleteObject(blip_pen[i]);
          }
        }
        if (g_ctx->show_self_hud) {
          const LobbyPlayer* me = nullptr;
          for (const auto& row : g_ctx->lobby) {
            if (!row.self) continue;
            me = &row;
            break;
          }
          char line[128];
          if (me) {
            char weapon[28] = {};
            if (!me->weapon.empty()) {
              const int needed = WideCharToMultiByte(
                  CP_UTF8, 0, me->weapon.c_str(), static_cast<int>(me->weapon.size()),
                  weapon, sizeof(weapon) - 1, nullptr, nullptr);
              weapon[needed > 0 ? needed : 0] = '\0';
            }
            std::snprintf(line, sizeof(line), "HP %d/%d   %s   %s%s", me->hp, me->maxhp,
                          weapon[0] ? weapon : "UNARMED",
                          me->armor ? "ARMOR" : "", me->in_vehicle ? "   CAR" : "");
          } else {
            std::snprintf(line, sizeof(line), "own state: not replicated yet");
          }
          HGDIOBJ old_font = SelectObject(dc, overlay_esp_font());
          SIZE size{};
          GetTextExtentPoint32A(dc, line, static_cast<int>(std::strlen(line)), &size);
          const int hud_y = g_ctx->lobby_y > 0 ? g_ctx->lobby_y - 26 : 70;
          const int hud_x = g_ctx->lobby_x > 0 ? g_ctx->lobby_x : 14;
          HBRUSH chip = CreateSolidBrush(RGB(9, 7, 12));
          RECT chip_rect{hud_x, hud_y, hud_x + size.cx + 12, hud_y + size.cy + 4};
          FillRect(dc, &chip_rect, chip);
          DeleteObject(chip);
          SetTextColor(dc, me ? RGB(120, 236, 150) : RGB(180, 150, 200));
          SetBkMode(dc, TRANSPARENT);
          TextOutA(dc, hud_x + 6, hud_y + 2, line, static_cast<int>(std::strlen(line)));
          SelectObject(dc, old_font);
        }
        if (g_ctx->show_lobby && !g_ctx->lobby.empty()) {
          // The players list every one of these cheats has: not the three bodies
          // near you, but everyone the lobby knows about - the man four hundred
          // metres away is a row here with his role, his gun and his car.
          constexpr int kRowH = 15, kPanelW = 268;
          const int max_rows = std::clamp(g_ctx->lobby_rows, 4, 24);
          const int shown = static_cast<int>(
              std::min<size_t>(g_ctx->lobby.size(), static_cast<size_t>(max_rows)));
          const int x = g_ctx->lobby_x > 0 ? g_ctx->lobby_x : 14;
          const int y = g_ctx->lobby_y > 0 ? g_ctx->lobby_y : 96;
          RECT panel{x, y, x + kPanelW, y + 24 + shown * kRowH + 6};
          HBRUSH back = CreateSolidBrush(RGB(14, 9, 20));
          FillRect(dc, &panel, back);
          DeleteObject(back);
          HGDIOBJ box_brush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
          HPEN box_pen = CreatePen(PS_SOLID, 1, RGB(104, 70, 140));
          SelectObject(dc, box_pen);
          Rectangle(dc, panel.left, panel.top, panel.right, panel.bottom);
          SelectObject(dc, box_brush);
          DeleteObject(box_pen);
          SetBkMode(dc, TRANSPARENT);
          char header[64];
          std::snprintf(header, sizeof(header), "PLAYERS %zu / %d",
                        g_ctx->lobby.size(), std::max(g_ctx->lobby_slots,
                                                      static_cast<int>(g_ctx->lobby.size())));
          SetTextColor(dc, RGB(206, 168, 255));
          TextOutA(dc, x + 8, y + 5, header, static_cast<int>(std::strlen(header)));
          int row_y = y + 22;
          for (int i = 0; i < shown; ++i) {
            const LobbyPlayer& row = g_ctx->lobby[i];
            const int slot = (row.friend_of_mine && g_ctx->friend_colors)
                                 ? 6
                                 : (row.dead ? 5 : (g_ctx->role_colors
                                                        ? role_slot(row.role)
                                                        : 4));
            char tag[16];
            const char* role_text = row.role_name[0]
                                        ? row.role_name
                                        : (row.role >= 0 && row.role < kRoleCount
                                               ? kRoleNames[row.role]
                                               : "?");
            std::snprintf(tag, sizeof(tag), "%.8s", role_text);
            SetTextColor(dc, role_slot_color(slot));
            TextOutA(dc, x + 8, row_y, tag, static_cast<int>(std::strlen(tag)));
            char name[40];
            if (!row.nickname.empty()) {
              const int needed = WideCharToMultiByte(
                  CP_UTF8, 0, row.nickname.c_str(), static_cast<int>(row.nickname.size()),
                  name, sizeof(name) - 1, nullptr, nullptr);
              name[needed > 0 ? needed : 0] = '\0';
            } else {
              std::snprintf(name, sizeof(name), "#%d", row.id);
            }
            char weapon[28] = {};
            if (!row.weapon.empty()) {
              const int needed = WideCharToMultiByte(
                  CP_UTF8, 0, row.weapon.c_str(), static_cast<int>(row.weapon.size()),
                  weapon, sizeof(weapon) - 1, nullptr, nullptr);
              weapon[needed > 0 ? needed : 0] = '\0';
            }
            char info[96];
            if (row.positioned)
              std::snprintf(info, sizeof(info), "%.0fm %s%s%s", row.dist, weapon,
                            row.armor ? " ARM" : "", row.in_vehicle ? " CAR" : "");
            else
              std::snprintf(info, sizeof(info), "far %s", weapon);
            SetTextColor(dc, row.dead ? RGB(120, 120, 120) : RGB(228, 228, 228));
            TextOutA(dc, x + 74, row_y, name, static_cast<int>(std::strlen(name)));
            SetTextColor(dc, row.dead ? RGB(150, 90, 90) : RGB(186, 186, 200));
            const int info_width = 150;
            SIZE info_size{};
            GetTextExtentPoint32A(dc, info, static_cast<int>(std::strlen(info)), &info_size);
            TextOutA(dc, x + kPanelW - 8 - std::min<int>(info_size.cx, info_width), row_y,
                     info, static_cast<int>(std::strlen(info)));
            row_y += kRowH;
          }
          if (static_cast<int>(g_ctx->lobby.size()) > shown) {
            char more[32];
            std::snprintf(more, sizeof(more), "+%zu more",
                          g_ctx->lobby.size() - static_cast<size_t>(shown));
            TextOutA(dc, x + 8, row_y, more, static_cast<int>(std::strlen(more)));
          }
        }
        for (HPEN palette_pen : role_pens) DeleteObject(palette_pen);
        DeleteObject(outline_pen);
        DeleteObject(guide_pen);
        SelectObject(dc, oldfont); SelectObject(dc, oldpen); DeleteObject(pen); DeleteObject(thin);
        DeleteObject(ring_idle);
      }
    }
    if (paint_buffer && paint_bitmap && paint_old_bitmap) {
      BitBlt(target, 0, 0, paint_width, paint_height, paint_buffer, 0, 0, SRCCOPY);
      SelectObject(paint_buffer, paint_old_bitmap);
    }
    EndPaint(h, &ps); return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}
static LRESULT CALLBACK menu_wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_ERASEBKGND) return 1;
  if (msg == WM_NCHITTEST) {
    POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; ScreenToClient(h, &p);
    if (p.y >= 0 && p.y < 42 && p.x >= 0 && p.x < kMenuWidth - 48) return HTCAPTION;
    return HTCLIENT;
  }
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps{};
    HDC target = BeginPaint(h, &ps);
    RECT rc{}; GetClientRect(h, &rc);
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    HDC buffer = (width > 0 && height > 0) ? CreateCompatibleDC(target) : nullptr;
    HBITMAP bitmap = buffer ? CreateCompatibleBitmap(target, width, height) : nullptr;
    if (buffer && bitmap) {
      HGDIOBJ old_bitmap = SelectObject(buffer, bitmap);
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_ctx) draw_menu(buffer, rc, *g_ctx);
      }
      BitBlt(target, 0, 0, width, height, buffer, 0, 0, SRCCOPY);
      SelectObject(buffer, old_bitmap);
    } else {
      std::lock_guard<std::mutex> lock(g_state_mutex);
      if (g_ctx) draw_menu(target, rc, *g_ctx);
    }
    if (bitmap) DeleteObject(bitmap);
    if (buffer) DeleteDC(buffer);
    EndPaint(h, &ps);
    return 0;
  }
  if (msg == WM_MOUSEWHEEL) {
    // Three rows per notch, like any list; the layout clamps the offset, so
    // scrolling past the end simply stops.
    const int delta = GET_WHEEL_DELTA_WPARAM(wp);
    if (delta != 0) {
      g_menu_scroll -= (delta > 0 ? 1 : -1) * kMenuScrollStep * 3;
      InvalidateRect(h, nullptr, FALSE);
    }
    return 0;
  }
  if (msg == WM_LBUTTONDOWN) {
    int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
    if (y < 42 && x >= kMenuWidth - 48) { set_menu_visible(false); return 0; }
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(g_state_mutex);
      if (!g_ctx) return 0;
      for (int i = 0; i < kNavCount; ++i) {
        const RECT r = nav_rect(i);
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
          g_ctx->menu_tab = kPages[i].tab;
          g_ctx->hover_option = -1;
          changed = true;
          break;
        }
      }
      if (!changed && x >= kSidebarWidth) {
        size_t count = 0; const MenuOption* items = page_options(g_ctx->menu_tab, count);
        for (size_t i = 0; i < count; ++i) {
          RECT r = option_rect(g_ctx->menu_tab, i);
          if (x < r.left || x >= r.right || y < r.top || y >= r.bottom) continue;
          if (items[i].kind == OptionKind::Slider) {
            g_drag_option = (int)i; g_option_rect_drag = r; g_drag_modified = true;
            set_slider_from_x(*g_ctx, items[i], x, r);
            SetCapture(h);
          } else {
            activate_option(*g_ctx, items[i].id);
            save_settings(*g_ctx);
          }
          changed = true; break;
        }
      }
    }
    if (changed) { InvalidateRect(h, nullptr, FALSE); if (g_ctx->overlay_wnd) InvalidateRect(g_ctx->overlay_wnd, nullptr, FALSE); }
    return 0;
  }
  if (msg == WM_MOUSEMOVE) {
    TRACKMOUSEEVENT track{};
    track.cbSize = sizeof(track);
    track.dwFlags = TME_LEAVE;
    track.hwndTrack = h;
    TrackMouseEvent(&track);

    const int x = GET_X_LPARAM(lp);
    const int y = GET_Y_LPARAM(lp);
    if (g_drag_option >= 0 && (wp & MK_LBUTTON)) {
      bool changed = false;
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_ctx) {
          size_t count = 0; const MenuOption* items = page_options(g_ctx->menu_tab, count);
          if ((size_t)g_drag_option < count && items[g_drag_option].kind == OptionKind::Slider) {
            set_slider_from_x(*g_ctx, items[g_drag_option], x, g_option_rect_drag);
            changed = true;
          }
        }
      }
      if (changed) {
        InvalidateRect(h, nullptr, FALSE);
        if (g_ctx && g_ctx->overlay_wnd) InvalidateRect(g_ctx->overlay_wnd, nullptr, FALSE);
      }
      SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32644)));
      return 0;
    }

    bool changed = false;
    bool interactive = false;
    {
      std::lock_guard<std::mutex> lock(g_state_mutex);
      if (g_ctx) {
        int hover_tab = -1;
        int hover_option = -1;
        const bool hover_close = y >= 10 && y < 42 && x >= kMenuWidth - 43 && x < kMenuWidth - 11;
        for (int i = 0; i < kNavCount; ++i) {
          const RECT r = nav_rect(i);
          if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
            hover_tab = i;
            break;
          }
        }
        if (x >= kSidebarWidth) {
          size_t count = 0;
          page_options(g_ctx->menu_tab, count);
          for (size_t i = 0; i < count; ++i) {
            const RECT r = option_rect(g_ctx->menu_tab, i);
            if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
              hover_option = static_cast<int>(i);
              break;
            }
          }
        }
        changed = g_ctx->hover_tab != hover_tab ||
                  g_ctx->hover_option != hover_option ||
                  g_ctx->hover_close != hover_close;
        g_ctx->hover_tab = hover_tab;
        g_ctx->hover_option = hover_option;
        g_ctx->hover_close = hover_close;
        interactive = hover_close || hover_tab >= 0 || hover_option >= 0;
      }
    }
    if (changed) InvalidateRect(h, nullptr, FALSE);
    SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(interactive ? 32649 : 32512)));
    return 0;
  }
  if (msg == WM_MOUSELEAVE) {
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(g_state_mutex);
      if (g_ctx) {
        changed = g_ctx->hover_tab != -1 || g_ctx->hover_option != -1 || g_ctx->hover_close;
        g_ctx->hover_tab = -1;
        g_ctx->hover_option = -1;
        g_ctx->hover_close = false;
      }
    }
    if (changed) InvalidateRect(h, nullptr, FALSE);
    return 0;
  }
  if (msg == WM_LBUTTONUP) {
    if (g_drag_option >= 0) {
      g_drag_option = -1; ReleaseCapture();
      { std::lock_guard<std::mutex> lock(g_state_mutex); if (g_ctx && g_drag_modified) save_settings(*g_ctx); }
      g_drag_modified = false; return 0;
    }
  }
  if (msg == WM_CLOSE) { set_menu_visible(false); return 0; }
  if (msg == WM_MOVE && g_ctx) {
    RECT r{}; GetWindowRect(h, &r);
    std::lock_guard<std::mutex> lock(g_state_mutex); g_ctx->menu_x = r.left; g_ctx->menu_y = r.top;
  }
  return DefWindowProcW(h, msg, wp, lp);
}
static HWND enum_candidate = nullptr;
static long enum_best_area = 0;
static BOOL CALLBACK enum_game_window(HWND h, LPARAM lp) {
  DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
  if (pid != (DWORD)lp || !IsWindowVisible(h)) return TRUE;
  RECT r{}; if (!GetClientRect(h, &r)) return TRUE;
  long area = (long)(r.right - r.left) * (long)(r.bottom - r.top);
  if (area > enum_best_area) { enum_best_area = area; enum_candidate = h; }
  return TRUE;
}
static HWND find_game_window(DWORD pid) {
  enum_candidate = nullptr; enum_best_area = 0;
  EnumWindows(enum_game_window, (LPARAM)pid);
  return enum_candidate;
}
// A dropped driver read used to flip esp_ready to false, and the next paint then
// drew the status text instead of the boxes: the whole ESP blinked at random
// moments. A transient failure now only updates the message.
static void set_paused(Ctx* ui, const std::string& status) {
  if (!ui) return;
  bool status_changed = false;
  HWND menu = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    status_changed = ui->status != status;
    ui->status = status;
    menu = ui->menu_wnd;
  }
  if (status_changed && menu) InvalidateRect(menu, nullptr, FALSE);
}
static void set_runtime(Ctx* ui, DWORD pid, bool ready, const std::string& status, bool clear_data) {
  HWND overlay = nullptr, menu = nullptr;
  bool menu_status_changed = false;
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    menu_status_changed = ui->attached_pid != pid || ui->esp_ready != ready || ui->status != status;
    ui->attached_pid = pid; ui->esp_ready = ready; ui->status = status;
    if (clear_data) {
      ui->render.clear();
      ui->loot.clear();
      ui->cars.clear();
      ui->lobby.clear();
      ui->lobby_slots = 0;
    }
    overlay = ui->overlay_wnd; menu = ui->menu_wnd;
  }
  if (menu_status_changed) {
    log_line("[NZL %s] %s\n", NZL_SOURCE_ID, status.c_str());
    std::fflush(stdout);
    mirror_log(false);
  }
  if (overlay) InvalidateRect(overlay, nullptr, FALSE);
  if (menu && menu_status_changed) InvalidateRect(menu, nullptr, FALSE);
}
// Which byte offset inside an Il2CppClass object holds its name - asked of the
// slot the profile points at, without scanning anything.
//
// "Profile class check failed: Game" was the owner's entire message after the
// 2026-12-01 patch, and it is printed by two different faults: the TypeInfo slot
// moved (needs the anchor / image scan) and only Il2CppClass::name moved (needs
// this function). The slot can be tested directly: read the class pointer from
// ga+rva and try the small offsets a class object uses for its name pointer. If
// the expected string comes back, the slot is right and the profile offset is
// stale - that is a handful of reads instead of a 148 MB scan.
//
// Returns the offset that yields `expected`, or 0. `seen` receives whatever the
// current profile offset reads, so the status line can name the real fault.
static uint32_t class_name_off_from_slot(nzl::DriverMemory& mem, uint64_t ga, uint64_t rva,
                                         const char* expected, uint32_t current_off,
                                         char* seen, size_t seen_len) {
  if (seen && seen_len) seen[0] = '\0';
  if (!ga || !rva || rva > UINT64_MAX - ga || !expected || !*expected) return 0;
  const auto class_ptr = mem.ptr(ga + rva);
  if (!class_ptr || !*class_ptr) return 0;
  struct ReadCtx { const nzl::DriverMemory* mem; };
  ReadCtx ctx{&mem};
  const na_il2cpp_read_fn read = [](void* c, NA_U64 va, void* out, NA_U32 size) -> int {
    if (!c || !out) return 0;
    return static_cast<ReadCtx*>(c)->mem->read(va, out, size) ? 1 : 0;
  };
  if (seen && seen_len > 2)
    na_il2cpp_read_name_field(read, &ctx, *class_ptr, current_off, seen,
                              static_cast<NA_U32>(seen_len));
  NA_U32 candidates[NA_IL2CPP_NAME_OFF_CANDIDATES] = {};
  na_il2cpp_name_off_candidates(candidates);
  // The profile's own offset goes first: when it is already right, one read
  // answers "the fault is not the name offset".
  candidates[0] = current_off;
  NA_U32 found = 0;
  if (na_il2cpp_sweep_class_name_off(read, &ctx, *class_ptr, candidates,
                                     NA_IL2CPP_NAME_OFF_CANDIDATES, expected, &found))
    return found;
  return 0;
}

static bool read_classes(nzl::DriverMemory& mem, uint64_t ga,
                         const nzl::Offsets& off,
                         const nzl::game_profile::GameProfile& profile,
                         uint64_t klass[7], const char*& failed,
                         size_t* failed_index = nullptr) {
  for (size_t i = 0; i < profile.type_info.size(); ++i) {
    const auto& slot = profile.type_info[i];
    if (failed_index) *failed_index = i;
    if (!slot.rva.present() || slot.rva.value > UINT64_MAX - ga) {
      failed = slot.class_name.data();
      return false;
    }
    // A cache from a previous session on this exact build knows the slot RVA the
    // anchor found; the profile in game_profile.h may still carry the old one.
    const uint64_t rva = g_type_slot_rva_valid[i] ? g_type_slot_rva[i] : slot.rva.value;
    auto class_ptr = mem.ptr(ga + rva);
    klass[i] = class_ptr ? *class_ptr : 0;
    if (!klass[i] || !klass_name_is(mem, klass[i], off.il2cpp_class_name,
                                    slot.class_name.data())) {
      failed = slot.class_name.data();
      return false;
    }
  }
  failed = nullptr;
  return true;
}

// Anchor the profile's class pointers through the IL2CPP runtime instead of
// through the profile RVAs.
//
// The image scan in relocate_classes() (kept below as a fallback) walks the
// whole 148 MB GameAssembly and asks every heap-looking qword whether it holds
// a class with the expected name. It reported "0 class pointers reachable",
// depends on a guessed Il2CppClass::name offset, and costs thousands of driver
// reads after every patch.
//
// GameAssembly exports the IL2CPP API, and five of those exports are one-line
// getters over the structures that matter, so the class list can be reached
// exactly:
//
//   il2cpp_domain_get -> domain -> assemblies[] -> assembly->image
//     -> image->name == "Assembly-CSharp.dll" -> image->types[] -> klass->name
//
// na_il2cpp.h measures every offset involved from the stub bytes and verifies
// each one against the game's own strings, so a patch that moves
// Il2CppClass::name from +0x10 to +0x18 is discovered, not guessed. Returns how
// many of the profile classes were anchored; the caller still requires the
// three essential ones (Game, BattleEntitiesModel, WorldEntitiesModel).

// ---- class discovery without a profile (ported from Round 28) --------------
//
// Why this exists, in the owner's own log terms: every profile-driven route ended
// at "Profile class check failed: Game" or at an anchor that could not even
// locate Assembly-CSharp, on a build whose PE, fingerprint and image size were
// all fine. Round 28 found the reason on this very machine - Unity 6 keeps
// Il2CppType.data as a metadata handle, so nothing in the image points at an
// Il2CppClass, and the classes exist only as heap objects identified by their own
// name strings. Its log shows the mechanism working here:
//
//   [discover] name scan: best name offset +0x10, 3 classes share image ... (8%)
//   [discover] field table of BattleEntitiesModel at +0x80, 13 fields
//   [patch] chain.battle_entities_models = 0x50 (BattleEntitiesModel._models : -)
//
// Two passes, cheap one first: the metadata / code-gen registrations, then the
// name-string scan with the driver's own value search. Both are bounded by the
// budgets inside il2cpp_names.h, so a session cannot hang in here.
struct DiscoveryReadStats { size_t classes = 0; size_t arrays_tested = 0; size_t arrays_used = 0; };
// Fast path to the global-metadata blob, without enumerating the process.
//
//   domain (from il2cpp_domain_get's global)
//     -> assemblies[] -> assembly -> image
//          -> Il2CppImage+0 == imageDefinition (Unity 6) or == name (older):
//             either way a pointer INTO global-metadata
//             -> ZwQueryVirtualMemory at that pointer returns the base of the
//                MEM_MAPPED / MEM_PRIVATE region that holds it, which is the
//                start of the metadata file mapping == the blob magic
// The enumeration path cost one driver round trip per virtual region (~7000 of
// them, ~90 s); this walk is a dozen reads plus one ZwQuery. The image is NOT
// required to be named Assembly-CSharp.dll and its layout is not decoded: any
// il2cpp image in the domain points into the same blob, and the magic at the
// candidate region base decides, so a wrong candidate cannot pass silently.
// Second fast path to the blob: the metareg/codereg headers inside GameAssembly
// hold absolute VAs of the metadata registration arrays, and those arrays live
// inside global-metadata. So any pointer in either header that the driver can
// resolve to a region whose base reads FAB11BAF is the blob. No name checks,
// no stack walking: just 16 reads and at most 32 ZwQuery calls.
static std::vector<nzl::discover::Region> find_metadata_via_registrations(
    DWORD pid, nzl::IMemory& mem, uint64_t ga) {
  std::vector<nzl::discover::Region> out;
  const uint64_t headers[] = {ga + nzl::discover::kMetaRegRva,
                              ga + nzl::discover::kCodeGenRva};
  std::unordered_set<uint64_t> seen_bases;
  for (const uint64_t header : headers) {
    uint64_t words[16] = {};
    if (!mem.read(header, words, sizeof(words))) continue;
    for (const uint64_t word : words) {
      if (!nzl::plausible_ptr(word)) continue;
      NaRegion r{};
      if (!NaQueryRegion(pid, word, &r) || r.state != 0x1000 || !r.base) continue;
      if (r.size < (8ull << 20) || r.size > (512ull << 20)) continue;
      if (!seen_bases.insert(r.base).second) continue;
      uint32_t magic = 0;
      if (!mem.read(r.base, &magic, sizeof(magic)) || magic != 0xFAB11BAFu) continue;
      log_line("[fast-meta] blob at 0x%llX size=0x%llX via registration pointer "
               "0x%llX (header 0x%llX)\n",
               static_cast<unsigned long long>(r.base),
               static_cast<unsigned long long>(r.size),
               static_cast<unsigned long long>(word),
               static_cast<unsigned long long>(header));
      out.push_back(nzl::discover::Region{r.base, r.size});
      return out;
    }
  }
  log_line("[fast-meta] no metadata region via the registration headers\n");
  return out;
}

static std::vector<nzl::discover::Region> find_metadata_via_domain(
    DWORD pid, nzl::IMemory& mem, uint64_t ga) {
  std::vector<nzl::discover::Region> out;
  struct ReadCtx { nzl::IMemory* mem; } read_ctx{&mem};
  const na_il2cpp_read_fn read = [](void* ctx, NA_U64 va, void* out, NA_U32 size) -> int {
    if (!ctx || !out) return 0;
    return static_cast<ReadCtx*>(ctx)->mem->read(va, out, size) ? 1 : 0;
  };
  na_il2cpp_pe pe{};
  na_il2cpp_layout il2cpp{};
  char why[192] = {0};
  if (!na_il2cpp_pe_parse(read, &read_ctx, ga, &pe, why, sizeof(why))) {
    log_line("[fast-meta] PE parse failed: %s\n", why);
    return out;
  }
  na_il2cpp_measure(read, &read_ctx, ga, &pe, &il2cpp, why, sizeof(why));
  if (!il2cpp.domain_va) {
    log_line("[fast-meta] no domain pointer (%s)\n", why);
    return out;
  }
  log_line("[fast-meta] domain=0x%llX, walking assemblies\n",
           static_cast<unsigned long long>(il2cpp.domain_va));
  uint8_t domain_buf[0x400] = {};
  if (!mem.read(il2cpp.domain_va, domain_buf, sizeof(domain_buf))) {
    if (!mem.read(il2cpp.domain_va, domain_buf, 0x100)) {
      log_line("[fast-meta] domain unreadable at 0x%llX\n",
               static_cast<unsigned long long>(il2cpp.domain_va));
      return out;
    }
  }
  // Bounded walk: a real Il2CppAssembly* array starts with at least two valid
  // assembly pointers, and the image pointer of an assembly sits within the
  // first 32 bytes of the object on every known runtime layout. Anything
  // looser turned this into tens of thousands of driver round trips (the
  // 45 s silence the owner saw); anything tighter finds nothing.
  const size_t kOffsets[] = {0, 8, 16, 24};
  size_t queries = 0;
  constexpr size_t kMaxQueries = 256;
  for (size_t d = 0; d + 8 <= sizeof(domain_buf) && out.empty() && queries < kMaxQueries; d += 8) {
    uint64_t arr = 0;
    std::memcpy(&arr, domain_buf + d, sizeof(arr));
    if (!nzl::plausible_ptr(arr)) continue;
    uint8_t arr_buf[0x100] = {};
    if (!mem.read(arr, arr_buf, sizeof(arr_buf))) continue;
    uint64_t first = 0, second = 0;
    std::memcpy(&first, arr_buf, sizeof(first));
    std::memcpy(&second, arr_buf + 8, sizeof(second));
    if (!nzl::plausible_ptr(first) || !nzl::plausible_ptr(second)) continue;  // not an assemblies array
    for (size_t a = 0; a < sizeof(arr_buf) / 8 && out.empty() && queries < kMaxQueries; ++a) {
      uint64_t asm_va = 0;
      std::memcpy(&asm_va, arr_buf + a * 8, sizeof(asm_va));
      if (!nzl::plausible_ptr(asm_va)) continue;
      uint8_t asm_buf[0x60] = {};
      if (!mem.read(asm_va, asm_buf, sizeof(asm_buf))) continue;
      for (const size_t off : kOffsets) {
        uint64_t img = 0;
        std::memcpy(&img, asm_buf + off, sizeof(img));
        if (!nzl::plausible_ptr(img)) continue;
        uint64_t def = 0;
        if (!mem.read(img, &def, sizeof(def)) || !nzl::plausible_ptr(def)) continue;
        if (queries >= kMaxQueries) break;
        ++queries;
        NaRegion r{};
        if (!NaQueryRegion(pid, def, &r)) continue;
        if (r.state != 0x1000 /* MEM_COMMIT */ || !r.base) continue;
        if (r.size < (8ull << 20) || r.size > (512ull << 20)) continue;
        uint32_t magic = 0;
        if (!mem.read(r.base, &magic, sizeof(magic)) || magic != 0xFAB11BAFu) continue;
        log_line("[fast-meta] blob at 0x%llX size=0x%llX via domain+0x%zX -> "
                 "assemblies+0x%zX -> image+0x%zX (imageDefinition 0x%llX)\n",
                 static_cast<unsigned long long>(r.base),
                 static_cast<unsigned long long>(r.size), d, a * 8, off,
                 static_cast<unsigned long long>(def));
        out.push_back(nzl::discover::Region{r.base, r.size});
      }
    }
  }
  if (out.empty())
    log_line("[fast-meta] no metadata region found via the domain walk (%zu ZwQuery calls)\n",
             queries);
  return out;
}

static size_t discover_classes(nzl::IMemory& mem, uint32_t pid, uint64_t ga,
                               uint32_t image_size,
                               const nzl::game_profile::GameProfile& profile,
                               uint64_t klass[7], uint32_t& class_name_offset,
                               nzl::discover::Report& discovered) {
  struct MemoryReader : nzl::discover::Reader {
    nzl::IMemory* memory = nullptr;
    bool read(uint64_t address, void* out, size_t size) override {
      return memory && memory->read(address, out, size);
    }
    // The type table holds hundreds of thousands of entries and the driver takes
    // 64 items per call; one call per entry would take minutes. NaBatchRead in
    // this branch takes (address, offset-in-result, size) items, so the words are
    // gathered into one contiguous buffer and handed back afterwards.
    bool read_words(const uint64_t* addresses, uint64_t* values, size_t count) override {
      bool ok = true;
      for (size_t base = 0; base < count; base += NA_BATCH_MAX) {
        const size_t n = std::min<size_t>(NA_BATCH_MAX, count - base);
        NaItem items[NA_BATCH_MAX] = {};
        for (size_t i = 0; i < n; ++i) {
          items[i].address = addresses[base + i];
          items[i].offset = static_cast<NA_U32>(i * 8u);
          items[i].size = 8u;
        }
        uint64_t words[NA_BATCH_MAX] = {};
        if (!NaBatchRead(memory_pid, items, static_cast<UINT32>(n), words,
                         static_cast<UINT32>(n * 8u)))
          ok = false;
        for (size_t i = 0; i < n; ++i) values[base + i] = words[i];
      }
      return ok;
    }
    uint32_t memory_pid = 0;
  } reader;
  reader.memory = &mem;
  reader.memory_pid = pid;

  std::vector<std::string> wanted;
  for (const auto& slot : profile.type_info) wanted.emplace_back(slot.class_name);
  // Round 27: the secondary chains (role/weapon/armor/nickname/vehicle on the
  // character data classes, car and loot descriptions) are re-anchored from the
  // live field table too, so a game update that moves them does not silence the
  // feature. These classes are appended after the seven primary slots: the
  // klass[7] mapping below only consumes the first seven, the rest are found so
  // their fields land in report.fields for apply_discovered_secondary().
  static const char* const kSecondaryClasses[] = {
      "BattleCharacterData", "BattleCharacterCommonData", "BattleCharacterPublicData",
      "BattleCharacterPrivateData", "CarModel", "VehicleTransformModel",
      "RandomLootObjectModel", "ClientCharacterSlotsModel", "BattleCharacterSlotData",
      // Round 27: capture the velocity model's field table too. The aim lead currently
      // uses frame-differenced position because the owner's probe was a standing
      // player (all-zero velocity floats), so the stored vector offset is unverified.
      // Logging CharacterVelocityModel's fields lets the next probe pin it by name
      // and type, after which the lead can read the game's own velocity directly.
      "CharacterVelocityModel"};
  for (const char* name : kSecondaryClasses) wanted.emplace_back(name);
  const std::vector<std::pair<std::string, uint64_t>> registrations = {
      {"metareg", nzl::discover::kMetaRegRva},
      {"codereg", nzl::discover::kCodeGenRva}};

  auto report = nzl::discover::discover(reader, ga, image_size, wanted, registrations);
  for (const auto& note : report.notes) log_line("[discover] %s\n", note.c_str());
  size_t hits = 0;
  for (const auto& hit : report.classes) {
    for (size_t i = 0; i < wanted.size() && i < 7; ++i) {
      if (hit.name != wanted[i]) continue;
      klass[i] = hit.klass;
      ++hits;
      log_line("[discover] %s klass=0x%llX slot=0x%llX name+0x%X\n", hit.name.c_str(),
               static_cast<unsigned long long>(hit.klass),
               static_cast<unsigned long long>(hit.slot), hit.name_offset);
    }
  }
  if (!report.classes.empty()) {
    // One build, one Il2CppClass layout: the shared name offset must be the one
    // the majority of hits validated at. Last-hit-wins made an odd single class
    // (Game at +0x18 while five others validate at +0x10) steal the offset the
    // whole session reads.
    uint32_t seen[16] = {};
    size_t counts[16] = {};
    size_t distinct = 0;
    for (const auto& hit : report.classes) {
      size_t i = 0;
      for (; i < distinct && seen[i] != hit.name_offset; ++i) {}
      if (i == 16) break;
      if (i == distinct) { seen[distinct] = hit.name_offset; ++distinct; }
      ++counts[i];
    }
    size_t best = 0;
    for (size_t i = 1; i < distinct; ++i)
      if (counts[i] > counts[best]) best = i;
    if (distinct > 1)
      log_line("[discover] name offsets disagree; keeping +0x%X (%zu of %zu hits)\n",
               seen[best], counts[best], report.classes.size());
    class_name_offset = seen[best];
  }
  for (const auto& field_line : report.field_lines)
    log_line("[field] %s\n", field_line.c_str());
  log_line("[discover] fields total: %zu (across the discovered classes)\n",
           report.fields.size());
  log_line("[discover] source=%s classes=%zu arrays tested=%zu used=%zu\n",
           report.source.empty() ? "none" : report.source.c_str(), report.classes.size(),
           report.arrays_tested, report.arrays_used);

  if (report.classes.size() < 3) {
    // A class object always carries a pointer to its own name string, and those
    // strings live in global-metadata, so this route cannot be hidden by a layout
    // change - only by a driver that cannot search. Hence the fallback.
    const auto enumerate_all = [&]() {
      std::vector<nzl::discover::Region> found;
      uint64_t address = 0x10000;
      int enumerated = 0;
      for (int i = 0; i < 30000 && address < 0x00007FFFFFFFFFFFull && !g_stop.load(); ++i) {
        NaRegion region{};
        if (!NaQueryRegion(pid, address, &region)) break;
        ++enumerated;
        const uint64_t next = region.base + (region.size ? region.size : 0x1000);
        if (next <= address) break;
        const uint32_t protection = region.protect & 0xFF;
        const bool readable = region.state == 0x1000 /* MEM_COMMIT */ &&
                              protection != 0x01 /* PAGE_NOACCESS */ && protection != 0x00 &&
                              !(region.protect & 0x100 /* PAGE_GUARD */);
        if (readable && region.size >= 0x800000ull)  // >= 8 MiB: blob-sized only
          found.push_back(nzl::discover::Region{region.base, region.size});
        address = next;
        if (i > 0 && (i & 0x1FF) == 0)
          log_line("[discover] enumerating regions: i=%d addr=0x%llX kept=%zu\n", i,
                   static_cast<unsigned long long>(address), found.size());
      }
      log_line("[discover] region enumeration: %d queried, %zu blob-sized kept\n",
               enumerated, found.size());
      return found;
    };
    struct NaValueFinder : nzl::discover::PointerFinder {
      uint32_t pid = 0;
      size_t find(uint64_t value, std::vector<uint64_t>& out, size_t limit) override {
        if (!pid) return 0;
        const size_t before = out.size();
        uint64_t start = 0x10000;
        uint64_t batch[256] = {};
        for (int round = 0; round < 8192 && start; ++round) {
          uint64_t next = 0;
          const uint32_t found =
              NaScan(pid, value, start, batch, static_cast<uint32_t>(std::size(batch)), &next);
          for (uint32_t i = 0; i < found && out.size() < before + limit; ++i)
            out.push_back(batch[i]);
          if (!next || next <= start) break;
          start = next;
          if (out.size() >= before + limit) break;
        }
        return out.size() - before;
      }
    } finder;
    finder.pid = pid;
    const auto scan_regions = [&](std::vector<nzl::discover::Region>& regions) -> size_t {
      if (regions.empty()) return 0;
      const size_t notes_before = report.notes.size();
      const ULONGLONG names_t0 = GetTickCount64();
      ULONGLONG last_report = names_t0;
      nzl::discover::Progress progress =
          [&](uint64_t bytes, size_t regions_done, const char* pass) {
            const ULONGLONG now = GetTickCount64();
            if (now - last_report < 2000) return;
            last_report = now;
            log_line("[name-scan] %s: %llu MiB read, %zu regions, %llums elapsed\n",
                     pass, static_cast<unsigned long long>(bytes >> 20), regions_done,
                     static_cast<unsigned long long>(now - names_t0));
          };
      log_line("[discover] registrations gave %zu classes; scanning %zu regions by name "
               "(budget 45 s)\n",
               report.classes.size(), regions.size());
      nzl::discover::discover_by_names(reader, regions, wanted, report,
                                       nzl::discover::NameScanLimits{}, progress, &finder);
      for (size_t i = notes_before; i < report.notes.size(); ++i)
        log_line("[discover] %s\n", report.notes[i].c_str());
      log_line("[discover] name scan over %zu regions took %llums, %zu classes\n",
               regions.size(), static_cast<unsigned long long>(GetTickCount64() - names_t0),
               report.classes.size());
      // Round 27's bug in this branch's terms: the scan fills report.classes, and
      // nothing copies them into klass[] unless this loop exists - the search finds
      // every class of the game and the session still says "0 relocated by name".
      size_t copied = 0;
      for (const auto& hit : report.classes) {
        for (size_t i = 0; i < wanted.size() && i < 7; ++i) {
          if (hit.name != wanted[i] || klass[i]) continue;
          klass[i] = hit.klass;
          ++copied;
          if (hit.name_offset != class_name_offset) class_name_offset = hit.name_offset;
          log_line("[discover] %s klass=0x%llX (by name, name+0x%X)\n", hit.name.c_str(),
                   static_cast<unsigned long long>(hit.klass), hit.name_offset);
        }
      }
      log_line("[discover] %zu of %zu classes usable after the name scan\n", copied,
               wanted.size());
      // The registrations path prints its field lines above; the name-scan path
      // filled the same report structure and nobody printed its lines, so every
      // live field dump of this discovery was invisible to the owner.
      for (const auto& field_line : report.field_lines)
        log_line("[field] %s\n", field_line.c_str());
      log_line("[discover] fields total: %zu\n", report.fields.size());
      return copied;
    };
    std::vector<nzl::discover::Region> regions;
    // Fastest path: walk the il2cpp domain, take any image's imageDefinition
    // pointer, and ask the driver which region holds it. ~15 calls instead of a
    // per-region ZwQuery over the whole address space. Falls back to NaScan on
    // the v39 magic qword, then to bounded enumeration.
    if (!g_stop.load()) regions = find_metadata_via_domain(pid, mem, ga);
    if (regions.empty() && !g_stop.load())
      regions = find_metadata_via_registrations(pid, mem, ga);
    bool from_magic = false;
    if (regions.empty()) {
      constexpr uint64_t kMetadataMagicQword = 0x00000027FAB11BAFull;
      uint64_t start = 0x10000;
      uint64_t candidates[16] = {};
      size_t magic_hits = 0;
      while (start && magic_hits < 16 && !g_stop.load()) {
        uint64_t next = 0;
        const uint32_t found = NaScan(pid, kMetadataMagicQword, start, candidates,
                                      16, &next);
        for (uint32_t i = 0; i < found && magic_hits < 16; ++i, ++magic_hits) {
          NaRegion region{};
          if (NaQueryRegion(pid, candidates[i], &region) && region.base && region.size)
            regions.push_back(nzl::discover::Region{region.base, region.size});
          else
            regions.push_back(nzl::discover::Region{candidates[i] & ~0xFFFull, 0x4000000ull});
        }
        if (!next || next <= start) break;
        start = next;
      }
      log_line("[discover] metadata magic scan: %zu candidate(s), %zu region(s)\n",
               magic_hits, regions.size());
      from_magic = !regions.empty();
    }
    size_t scanned_hits = scan_regions(regions);
    if (scanned_hits == 0 && !g_stop.load()) {
      // The magic qword points at MEM_MAPPED metadata the driver does not scan,
      // or at decoy copies; either way the fast path failed. The bounded
      // enumeration below always sees the real blob.
      if (from_magic)
        log_line("[discover] the magic candidates yielded no classes; falling back to "
                 "the full region enumeration\n");
      regions = enumerate_all();
      scanned_hits = scan_regions(regions);
    }
    hits = scanned_hits;
  }
  // apply_patch edits a profile copy: the compiled-in owner profile is constexpr
  // and must stay the record of what was measured offline. The copy is where the
  // live offsets land, and `discovered` carries the report back to the caller.
  {
    nzl::game_profile::GameProfile live = profile;
    const auto patch = nzl::discover::apply_patch(live, report);
    for (const auto& note : patch.notes) log_line("[patch] %s\n", note.c_str());
    if (patch.applied)
      log_line("[patch] %zu chain offsets taken from the running game\n", patch.applied);
  }
  discovered = report;
  return hits;
}

// Round 27: re-anchor the secondary chains from the live IL2CPP field table.
// BattleCharacterModel is one of the seven primary classes, so its children
// (Nickname, HasArmor, Role, InVehicleModel, Weapon, ItemInHandsModel, Velocity,
// CrouchModel, Data, Config) are already in report.fields; the data classes, car
// and loot were appended to the wanted list so their fields are here too. Each
// offset is taken from the field whose declared name matches, exactly the way
// the primary chain is retuned - a game update that moves a field is followed
// automatically instead of leaving the feature on a stale hand-pinned constant.
// A field that is not found keeps the measured profile fallback, and every
// change is logged so one run shows what was re-anchored.
static void apply_discovered_secondary(nzl::Offsets& off,
                                       const nzl::discover::Report& report) {
  if (report.fields.empty()) return;
  auto norm = [](std::string name) {
    if (name.size() >= 2 && name[0] == '<') {
      const size_t close = name.find('>');
      if (close != std::string::npos && close > 1) name = name.substr(1, close - 1);
    }
    if (!name.empty() && name[0] == '_') name.erase(0, 1);
    for (char& ch : name)
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return name;
  };
  auto find = [&](const char* owner, const char* field) -> uint32_t {
    const std::string wanted = norm(field);
    // Indexed walk with an explicit element type: the member lint resolves a
    // range-for over any "...fields" to the local std::vector<BatchField>, which
    // would flag FieldHit's real members. FieldHit lives in the discover header.
    for (size_t i = 0; i < report.fields.size(); ++i) {
      const nzl::discover::FieldHit& fh = report.fields[i];
      if (fh.owner != owner) continue;
      if (norm(fh.name) == wanted) return fh.offset;
    }
    return 0;
  };
  size_t applied = 0;
  auto take = [&](uint32_t& slot, const char* owner, const char* field,
                  const char* label) {
    const uint32_t value = find(owner, field);
    if (!value || value == slot) return;
    log_line("[patch2] %s = 0x%X (%s.%s, was 0x%X)\n", label,
             static_cast<unsigned>(value), owner, field, static_cast<unsigned>(slot));
    slot = value;
    ++applied;
  };
  // Character children: declared on BattleCharacterModel.
  take(off.char_data, "BattleCharacterModel", "Data", "char_data");
  take(off.char_config, "BattleCharacterModel", "Config", "char_config");
  take(off.char_nickname, "BattleCharacterModel", "Nickname", "char_nickname");
  take(off.char_has_armor, "BattleCharacterModel", "HasArmor", "char_has_armor");
  take(off.char_role_model, "BattleCharacterModel", "Role", "char_role_model");
  take(off.char_in_vehicle, "BattleCharacterModel", "InVehicleModel", "char_in_vehicle");
  take(off.char_weapon, "BattleCharacterModel", "Weapon", "char_weapon");
  take(off.char_item_in_hands, "BattleCharacterModel", "ItemInHandsModel", "char_item_in_hands");
  take(off.char_velocity, "BattleCharacterModel", "Velocity", "char_velocity");
  take(off.char_crouch, "BattleCharacterModel", "CrouchModel", "char_crouch");
  // BattleCharacterData -> Common/Private/Public.
  take(off.data_common, "BattleCharacterData", "CommonData", "data_common");
  take(off.data_private, "BattleCharacterData", "PrivateData", "data_private");
  take(off.data_public, "BattleCharacterData", "PublicData", "data_public");
  // CommonData fields. The C# names are matched without the leading underscore.
  take(off.common_role, "BattleCharacterCommonData", "Role", "common_role");
  take(off.common_item, "BattleCharacterCommonData", "ItemInHands", "common_item");
  take(off.common_dead, "BattleCharacterCommonData", "IsDead", "common_dead");
  take(off.common_vehicle, "BattleCharacterCommonData", "VehicleEntityId", "common_vehicle");
  take(off.common_crouch, "BattleCharacterCommonData", "Crouch", "common_crouch");
  // PublicData fields.
  take(off.public_armor, "BattleCharacterPublicData", "HasArmor", "public_armor");
  take(off.public_shot_weapon, "BattleCharacterPublicData", "ShotWeapon", "public_shot_weapon");
  take(off.public_nickname, "BattleCharacterPublicData", "Nickname", "public_nickname");
  // Car and loot descriptions.
  take(off.car_description, "CarModel", "CarDescription", "car_description");
  take(off.loot_description, "RandomLootObjectModel", "Description", "loot_description");
  if (applied)
    log_line("[patch2] %zu secondary offsets re-anchored from the running game\n", applied);
}

/* `image_confirmed` (may be null) is set to 1 only when the IL2CPP anchor
 * actually located the Assembly-CSharp image in live memory. The caller uses it
 * to decide whether a full image scan is worth starting: without a confirmed
 * image the export-derived offsets are guesses, and scanning 145 MB with a
 * guessed name offset is the 113 581-candidate run the owner's 2026-12-02 log
 * ended with ("0 of 7 found by name", every candidate printable garbage). */
static size_t anchor_classes(nzl::IMemory& mem, uint64_t ga, uint32_t image_size,
                             const nzl::game_profile::GameProfile& profile,
                             uint32_t& class_name_offset, uint64_t klass[7],
                             int* image_confirmed) {
  struct ReadCtx { const nzl::IMemory* mem; };
  ReadCtx read_ctx{&mem};
  const na_il2cpp_read_fn read = [](void* ctx, NA_U64 va, void* out, NA_U32 size) -> int {
    if (!ctx || !out) return 0;
    return static_cast<ReadCtx*>(ctx)->mem->read(va, out, size) ? 1 : 0;
  };
  char why[192] = {0};
  na_il2cpp_pe pe{};
  if (!na_il2cpp_pe_parse(read, &read_ctx, ga, &pe, why, sizeof(why))) {
    log_line("[il2cpp] anchor unavailable: %s\n", why);
    return 0;
  }
  log_line("[il2cpp] PE ok size_of_image=0x%X (profile image 0x%X) sections=%u "
           "export=0x%X+0x%X\n",
           static_cast<unsigned>(pe.size_of_image), static_cast<unsigned>(image_size),
           static_cast<unsigned>(pe.num_sections),
           static_cast<unsigned>(pe.export_rva), static_cast<unsigned>(pe.export_size));
  if (image_confirmed) *image_confirmed = 0;
  if (image_size && pe.size_of_image != image_size) {
    log_line("[il2cpp] WARNING: loaded SizeOfImage 0x%X != stored 0x%X; using the "
             "loaded value\n",
             static_cast<unsigned>(pe.size_of_image), static_cast<unsigned>(image_size));
  }

  na_il2cpp_layout il2cpp{};
  const NA_U32 measured = na_il2cpp_measure(read, &read_ctx, ga, &pe, &il2cpp, why,
                                            sizeof(why));
  log_line("[il2cpp] exports %u/5 (%u decoded to a field): class_name=+0x%X "
           "image_name=+0x%X types=+0x%X type_count=+0x%X domain=0x%llX\n",
           static_cast<unsigned>(measured),
           static_cast<unsigned>(il2cpp.exports_decode_ok),
           static_cast<unsigned>(il2cpp.class_name_off),
           static_cast<unsigned>(il2cpp.image_name_off),
           static_cast<unsigned>(il2cpp.image_types_off),
           static_cast<unsigned>(il2cpp.image_type_count_off),
           static_cast<unsigned long long>(il2cpp.domain_va));
  if (!il2cpp.exports_decode_ok)
    log_line("[il2cpp] not one getter decoded: their prologues are not "
             "`mov reg,[rcx+disp]` in this build, so every offset below is 0 and the "
             "anchor cannot work - the image scan is the only route left\n");
  if (il2cpp.image_name_decode_zero == 2)
    log_line("[il2cpp] il2cpp_image_get_name decodes to +0 WITHOUT loading anything "
             "(`xor eax,eax; ret`): the stub was constant-folded in this build, so the "
             "field cannot be read from it at all and the layout is probed instead\n");
  else if (il2cpp.image_name_decode_zero == 1)
    log_line("[il2cpp] il2cpp_image_get_name really loads Il2CppImage+0 (imageDefinition, "
             "not the name) - offset rejected, layout probed\n");
  if (il2cpp.types_decode_zero)
    log_line("[il2cpp] il2cpp_image_get_class decodes to +0 (not a types array) - "
             "probing the known Il2CppImage layouts\n");
  if (!measured) {
    log_line("[il2cpp] measurement failed: %s\n", why);
    return 0;
  }
  if (!na_il2cpp_find_image(read, &read_ctx, &il2cpp, "Assembly-CSharp.dll", why,
                            sizeof(why))) {
    log_line("[il2cpp] %s\n", why);
    /* The failure above is a sentence; this is the evidence for it. Three
     * rounds in a row ended here and each time the log said only "domain walked,
     * nothing named" - which is equally true of an unreadable domain, a domain
     * whose assemblies live behind a layer the walk never visits, and a driver
     * that answers a refused page with zeros. These lines print the bytes and
     * the pointers so the next decision is made from data, not from a story. */
    {
      na_il2cpp_digest dg{};
      char line[512] = {0};
      na_il2cpp_digest_windows(read, &read_ctx, il2cpp.domain_va, &dg);
      if (na_il2cpp_digest_line(&dg, line, sizeof(line)))
        log_line("[il2cpp] domain bytes: %s\n", line);
      if (!dg.readable)
        log_line("[il2cpp] the domain object itself is unreadable at 0x%llX: the "
                 "driver returned nothing for it, so no walk can work and the "
                 "profile's domain global is the thing to check\n",
                 static_cast<unsigned long long>(il2cpp.domain_va));
      else if (dg.name_hits)
        log_line("[il2cpp] an \"Assembly...\" string is reachable from the domain "
                 "through %u pointer(s), first \"%s\" - the list is here, the offsets "
                 "used by the walk are not\n",
                 static_cast<unsigned>(dg.name_hits), dg.name_seen);
      else
        log_line("[il2cpp] no \"Assembly...\" string within two pointer hops of the "
                 "domain: this object is not the assembly list this build uses, "
                 "whatever its field names claim\n");
    }
    return 0;
  }
  if (image_confirmed) *image_confirmed = 1;
  log_line("[il2cpp] image Assembly-CSharp.dll at 0x%llX (domain+0x%X -> assemblies, "
           "assembly+0x%X -> image, name at +0x%X)\n",
           static_cast<unsigned long long>(il2cpp.image_va),
           static_cast<unsigned>(il2cpp.domain_assemblies_off),
           static_cast<unsigned>(il2cpp.assembly_image_off),
           static_cast<unsigned>(il2cpp.image_name_off));
  if (!na_il2cpp_calibrate_types(read, &read_ctx, &il2cpp, why, sizeof(why))) {
    log_line("[il2cpp] calibrate: %s\n", why);
  }
  log_line("[il2cpp] layout: class_name=+0x%X (evidence=%u) types=+0x%X (evidence=%u) "
           "type_count=+0x%X name_field=+0x%X (evidence=%u)\n",
           static_cast<unsigned>(il2cpp.class_name_off),
           static_cast<unsigned>(il2cpp.class_name_evidence),
           static_cast<unsigned>(il2cpp.image_types_off),
           static_cast<unsigned>(il2cpp.types_evidence),
           static_cast<unsigned>(il2cpp.image_type_count_off),
           static_cast<unsigned>(il2cpp.image_name_off),
           static_cast<unsigned>(il2cpp.image_name_evidence));

  const char* names[7] = {};
  const size_t count = std::min<size_t>(profile.type_info.size(), 7);
  for (size_t i = 0; i < count; ++i) names[i] = profile.type_info[i].class_name.data();
  NA_U64 anchored[7] = {0};
  const NA_U32 found = na_il2cpp_find_classes(read, &read_ctx, &il2cpp, names,
                                              static_cast<NA_U32>(count), anchored, 0, why,
                                              sizeof(why));
  for (size_t i = 0; i < count; ++i) {
    if (!anchored[i]) {
      log_line("[il2cpp] %s NOT anchored\n", names[i]);
      continue;
    }
    klass[i] = anchored[i];
    log_line("[il2cpp] %s klass=0x%llX\n", names[i],
             static_cast<unsigned long long>(anchored[i]));
  }
  // FieldInfo layout for this build: two exported getters plus one probe of the
  // class header. Everything the chain needs later is derived from these, so a
  // patch that moves Il2CppClass::fields or sizeof(FieldInfo) does not silently
  // produce garbage offsets.
  if (found && klass[0]) {
    na_il2cpp_fieldinfo fi{};
    const NA_U32 got = na_il2cpp_measure_fieldinfo(read, &read_ctx, ga, &pe, &fi);
    char field_why[192] = {0};
    if (na_il2cpp_probe_field_array(read, &read_ctx, klass[0], &fi, field_why,
                                    sizeof(field_why))) {
      g_il2cpp_pe = pe;
      g_il2cpp_fields = fi;
      g_il2cpp_ready = true;
      log_line("[field] getters %u/2 name=+0x%X offset=+0x%X; klass->fields=+0x%X "
               "sizeof(FieldInfo)=0x%X\n",
               static_cast<unsigned>(got), static_cast<unsigned>(fi.name_off),
               static_cast<unsigned>(fi.offset_off),
               static_cast<unsigned>(fi.class_fields_off),
               static_cast<unsigned>(fi.stride));
      na_il2cpp_field fields[NA_IL2CPP_MAX_FIELDS] = {};
      const NA_U32 dumped = na_il2cpp_dump_fields(read, &read_ctx, klass[0], &fi, fields,
                                                  NA_IL2CPP_MAX_FIELDS);
      log_line("[field] %s: %u fields", names[0], static_cast<unsigned>(dumped));
      for (NA_U32 f = 0; f < dumped && f < 16u; ++f)
        log_line(" %s=+0x%X", fields[f].name, static_cast<unsigned>(fields[f].offset));
      log_line("\n");
    } else {
      log_line("[field] field array not found: %s (chain stays on the profile "
               "offsets)\n", field_why);
    }
    if (il2cpp.class_name_evidence != NA_IL2CPP_EV_NONE)
      g_il2cpp_name_off = il2cpp.class_name_off;
  }
  // The name offset the rest of the overlay validates against must be the one
  // measured here; a build that moved it would otherwise fail every later
  // class check.
  if (il2cpp.class_name_evidence != NA_IL2CPP_EV_NONE) {
    if (il2cpp.class_name_off != class_name_offset) {
      log_line("[il2cpp] Il2CppClass::name moved to +0x%X (profile said +0x%X) - "
               "using the measured offset for this session\n",
               static_cast<unsigned>(il2cpp.class_name_off),
               static_cast<unsigned>(class_name_offset));
    }
    class_name_offset = il2cpp.class_name_off;
  }
  // Turn the found klasses back into the RVAs game_profile.h stores, so one
  // session's log is enough to repin the profile without a dump.
  if (found) {
    NA_U64 rvas[7] = {0};
    const NA_U32 slots = na_il2cpp_find_slot_rvas(read, &read_ctx, ga, &pe, anchored,
                                                  static_cast<NA_U32>(count), rvas, 0);
    log_line("[il2cpp] %u of %u slot RVAs located in the writable sections; "
             "reads=%u\n",
             static_cast<unsigned>(slots), static_cast<unsigned>(count),
             static_cast<unsigned>(il2cpp.reads_used));
    for (size_t i = 0; i < count && i < 7; ++i) {
      g_type_slot_rva[i] = rvas[i];
      g_type_slot_rva_valid[i] = rvas[i] != 0;
    }
    log_line("[il2cpp] paste: %s\n", [&] {
      static char line[512];
      size_t used = 0;
      for (size_t i = 0; i < count && used + 40 < sizeof(line); ++i) {
        const int written = std::snprintf(line + used, sizeof(line) - used, "%s%s=0x%llX",
                                          used ? " " : "", names[i],
                                          static_cast<unsigned long long>(rvas[i]));
        if (written <= 0) break;
        used += static_cast<size_t>(written);
      }
      return line;
    }());
  }
  if (found < count) log_line("[il2cpp] anchor partial: %u of %zu (%s)\n",
                              static_cast<unsigned>(found), count, why);
  return found;
}



// Printable C# identifier (backing-field brackets included), same rule the
// discovery pass uses before it trusts a field-table entry.
static bool field_name_printable(const char* s) {
  if (!s || !*s) return false;
  const char first = s[0];
  if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') ||
        first == '_' || first == '<'))
    return false;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p)
    if (*p < 0x20 || *p > 0x7E) return false;
  return true;
}

// The discovery pass on this build already proved the FieldInfo layout with a
// parent-match walk on all seven chain classes: Il2CppClass::fields at +0x80,
// FieldInfo entries 0x20 apart (name +0x00, type +0x08, parent +0x10, offset
// +0x18). This wraps that measurement into na_il2cpp_fieldinfo so the chain
// retune can use it instead of the wider export/array probe, which never
// tried +0x80 and reported "field layout not found" 58 times in one session
// on a build whose tables were readable all along. Not a guess: the same
// acceptance rule the discovery pass applied (printable, distinct names plus a
// parent pointer equal to the class on at least five of the first eight
// entries) must hold here too, or the function reports failure.
static bool probe_discovery_layout(na_il2cpp_read_fn read, void* ctx, NA_U64 klass,
                                   na_il2cpp_fieldinfo* fi, size_t* parent_out) {
  NA_U8 raw[8];
  if (!read || !fi || !klass) return false;
  if (!read(ctx, klass + 0x80, raw, sizeof(raw))) return false;
  const NA_U64 table = na_il2cpp_u64(raw);
  if (!na_il2cpp_heap_ptr(table)) return false;
  char seen[8][NA_IL2CPP_MAX_NAME] = {};
  NA_U32 printable = 0, parents = 0;
  for (NA_U32 i = 0; i < 8; ++i) {
    char text[NA_IL2CPP_MAX_NAME] = {0};
    if (na_il2cpp_read_name_field(read, ctx, table + static_cast<NA_U64>(i) * 0x20, 0x00,
                                  text, sizeof(text)) &&
        field_name_printable(text)) {
      na_il2cpp_str_set(seen[i], sizeof(seen[i]), text);
      ++printable;
    }
    NA_U8 praw[8];
    if (read(ctx, table + static_cast<NA_U64>(i) * 0x20 + 0x10, praw, sizeof(praw)) &&
        na_il2cpp_u64(praw) == klass)
      ++parents;
  }
  NA_U32 unique = 0;
  for (NA_U32 i = 0; i < 8; ++i) {
    if (!seen[i][0]) continue;
    NA_U32 dup = 0;
    for (NA_U32 j = 0; j < i; ++j)
      if (seen[j][0] && na_il2cpp_streq(seen[j], seen[i])) dup = 1;
    if (!dup) ++unique;
  }
  if (printable < 6 || unique < 6 || parents < 5) return false;
  fi->class_fields_off = 0x80;
  fi->stride = 0x20;
  fi->name_off = 0x00;
  fi->offset_off = 0x18;
  fi->name_evidence = NA_IL2CPP_EV_PROBE;
  fi->offset_evidence = NA_IL2CPP_EV_PROBE;
  fi->stride_evidence = NA_IL2CPP_EV_PROBE;
  if (parent_out) *parent_out = parents;
  return true;
}

// Measures the FieldInfo layout on demand. anchor_classes() does this too, but
// the chain can need it on a launch where the class RVAs in the profile were
// still valid - in that case the anchor path never ran and the chain retune
// would otherwise have no field layout to work with.
static bool ensure_field_layout(nzl::IMemory& mem, uint64_t ga, const uint64_t klass[7]) {
  if (g_il2cpp_ready) return true;
  if (!ga) return false;
  struct ReadCtx { const nzl::IMemory* mem; };
  ReadCtx read_ctx{&mem};
  const na_il2cpp_read_fn read = [](void* ctx, NA_U64 va, void* out, NA_U32 size) -> int {
    if (!ctx || !out) return 0;
    return static_cast<ReadCtx*>(ctx)->mem->read(va, out, size) ? 1 : 0;
  };
  char why[192] = {0};
  na_il2cpp_pe pe{};
  na_il2cpp_fieldinfo fi{};
  NA_U32 got = 0;
  if (na_il2cpp_pe_parse(read, &read_ctx, ga, &pe, why, sizeof(why))) {
    got = na_il2cpp_measure_fieldinfo(read, &read_ctx, ga, &pe, &fi);
    g_measured_build_stamp = pe.time_date_stamp;
  } else {
    log_line("[field] no PE header: %s\n", why);
  }
  if (got < 2u) {
    // The two FieldInfo getters are the only reason this needs exports. A game
    // update can change the stub encoding and leave the class arrays perfectly
    // readable, and then "0/2 getters" used to mean "no chain this session". The
    // layout is therefore probed out of the class objects instead: an array of
    // FieldInfo with six printable, distinct names is its own proof.
    log_line("[field] getters %u/2 - probing the layout out of the class arrays\n",
             static_cast<unsigned>(got));
  }
  bool ok = false;
  if (got < 2u) {
    // The getters could not settle the layout, but the discovery pass already
    // validated it on this build (parent match on all seven classes). Try
    // exactly that measurement first; the wide probe below stays as the
    // fallback for builds where the discovery tables cannot be re-read.
    for (size_t i = 0; i < 7 && !ok && ga; ++i) {
      if (!klass[i]) continue;
      na_il2cpp_fieldinfo probe = fi;
      size_t parents = 0;
      if (probe_discovery_layout(read, &read_ctx, klass[i], &probe, &parents)) {
        fi = probe;
        ok = true;
        log_line("[field] layout from the discovery-validated table on class slot %zu "
                 "(klass->fields=+0x80, stride=0x20, parent match %zu)\n",
                 i, parents);
      }
    }
  }
  for (size_t i = 0; i < 7 && !ok && ga; ++i) {
    if (!klass[i]) continue;
    na_il2cpp_fieldinfo probe = fi;   // keeps whatever the exports managed to prove
    if (na_il2cpp_probe_field_array(read, &read_ctx, klass[i], &probe, why, sizeof(why))) {
      fi = probe;
      ok = true;
      log_line("[field] layout probed on class slot %zu\n", i);
    }
  }
  if (!ok) {
    log_line("[field] field layout not found (%u/2 getters): %s\n", static_cast<unsigned>(got),
             why);
    return false;
  }
  g_il2cpp_pe = pe;
  g_il2cpp_fields = fi;
  g_il2cpp_name_off = fi.name_off;
  g_il2cpp_ready = true;
  log_line("[field] layout measured: getters %u/2 name=+0x%X offset=+0x%X "
           "klass->fields=+0x%X sizeof(FieldInfo)=0x%X\n",
           static_cast<unsigned>(got), static_cast<unsigned>(fi.name_off),
           static_cast<unsigned>(fi.offset_off), static_cast<unsigned>(fi.class_fields_off),
           static_cast<unsigned>(fi.stride));
  return true;
}

// Rebuild the chain offsets from the live object graph after a patch.
//
// Every hop is confirmed by the class pointer of its target, so a wrong field
// cannot be picked: Game's field that points at a GameModel object is Game.GameModel
// whatever that field's offset became. Only hops that resolve are written; the
// profile value stays for the rest. Returns the number of stages resolved.
static size_t retune_chain(nzl::IMemory& mem, uint64_t ga, uint64_t game_obj,
                           const uint64_t klass[7], nzl::Offsets& off) {
  if (!game_obj) return 0;
  if (!ensure_field_layout(mem, ga, klass)) return 0;
  struct ReadCtx { const nzl::IMemory* mem; };
  ReadCtx read_ctx{&mem};
  const na_il2cpp_read_fn read = [](void* ctx, NA_U64 va, void* out, NA_U32 size) -> int {
    if (!ctx || !out) return 0;
    return static_cast<ReadCtx*>(ctx)->mem->read(va, out, size) ? 1 : 0;
  };
  na_chain_klasses k{};
  k.game = klass[0];
  k.game_model = klass[1];
  k.battle_model = klass[2];
  k.battle_entities = klass[3];
  k.world_entities = klass[4];
  k.camera_model = klass[5];
  k.character = klass[6];
  na_chain_dict dict{};
  dict.entries_off = off.dict_entries;
  dict.count_off = off.dict_count;
  dict.array_length_off = off.array_length;
  dict.array_data_off = off.array_data;
  dict.entry_stride = off.dict_stride;
  dict.entry_value_off = off.dict_value;

  na_il2cpp_field fields[NA_IL2CPP_MAX_FIELDS] = {};
  na_chain_result r{};
  char why[192] = {0};
  const NA_U32 resolved = na_chain_resolve(read, &read_ctx, game_obj, &k, g_il2cpp_name_off,
                                           &dict, &g_il2cpp_fields, fields,
                                           NA_IL2CPP_MAX_FIELDS, &r, why, sizeof(why));
  static const char* const kStageNames[NA_CHAIN_STAGES] = {
      "Game.GameModel", "GameModel._battleModel", "BattleModel.BattleEntitiesModel",
      "BattleEntitiesModel._worldEntitiesModel", "WorldEntitiesModel._characters",
      "BattleModel.BattleCameraModel", "BattleEntitiesModel._models"};
  const uint32_t targets[NA_CHAIN_STAGES] = {1u << NA_CHAIN_GAME_GAME_MODEL,
                                             1u << NA_CHAIN_GAME_MODEL_BATTLE,
                                             1u << NA_CHAIN_BATTLE_ENTITIES,
                                             1u << NA_CHAIN_BATTLE_WORLD,
                                             1u << NA_CHAIN_WORLD_CHARACTERS,
                                             1u << NA_CHAIN_BATTLE_CAMERA,
                                             1u << NA_CHAIN_BATTLE_MODELS};
  uint32_t* const slots[NA_CHAIN_STAGES] = {&off.game_model, &off.game_battle,
                                            &off.battle_entities, &off.battle_world,
                                            &off.wem_battle_chars, &off.battle_camera,
                                            &off.battle_entities_models};
  for (size_t i = 0; i < NA_CHAIN_STAGES; ++i) {
    if (!(resolved & targets[i])) continue;
    const uint32_t was = *slots[i];
    *slots[i] = static_cast<uint32_t>(r.offset[i]);
    log_line("[chain] %-30s = +0x%X via field \"%s\" (profile %s0x%X)\n", kStageNames[i],
             static_cast<unsigned>(r.offset[i]), r.field[i],
             was == static_cast<uint32_t>(r.offset[i]) ? "" : "says ", was);
  }
  if (resolved != 0xFFu) log_line("[chain] retune partial: %s\n", why);
  g_chain_resolved_mask |= resolved;
  return static_cast<size_t>(resolved);
}

// The game patches itself and every RVA in the profile moves at once: on
// 2026-12-01 the file grew by 222 KB and the very first check said
// "Profile class check failed: Game". The class objects themselves are still in
// memory with their names written on them, so instead of stopping, search the
// loaded GameAssembly image for the data slots that hold a pointer to a class
// with the expected name. Whatever is found is used for this session and printed
// in a form that can be pasted back into game_profile.h.
//
// This runs once per session and only when the exact RVAs are wrong, so its cost
// (one pass over the image plus one name read per distinct pointer into it) is
// paid after a game update, not in a normal match.
static size_t relocate_classes(nzl::IMemory& mem, uint64_t ga, uint32_t image_size,
                               uint32_t& class_name_offset,
                               const nzl::game_profile::GameProfile& profile,
                               uint64_t klass[7], int* scan_complete) {
  const size_t count = std::min<size_t>(profile.type_info.size(), 7);
  if (scan_complete) *scan_complete = 0;
  if (!count || !image_size) return 0;
  bool found[7] = {false, false, false, false, false, false, false};
  const uint64_t limit = std::min<uint64_t>(image_size, 0x18000000ull);
  // The slots hold pointers to Il2CppClass objects, which live on the heap - NOT
  // inside the image. The first attempt of this scan looked only for pointers
  // into the image and reported "0 class pointers reachable", which was true and
  // useless: a class object is a 0x224xxxxxxxx address.
  auto plausible_class_pointer = [&](uint64_t value) {
    return value > 0x10000ull && value < 0x7FFFFFFFFFFFull && (value & 7) == 0;
  };
  std::unordered_set<uint64_t> seen;         // candidate class pointers
  std::unordered_map<uint64_t, uint64_t> slot_of;  // class pointer -> slot rva
  size_t pages_read = 0, pages_failed = 0;
  // 4 KiB at a time: this driver silently refuses a one-megabyte read, and a
  // refused chunk used to look exactly like "the table is not there".
  constexpr size_t kPage = 4096;
  std::vector<uint8_t> page(kPage);
  const ULONGLONG deadline = GetTickCount64() + 45000;
  size_t hits = 0;

  // Which byte offset inside the class object holds its name is part of the
  // build too, and this function exists precisely because the build moved - so it
  // is NOT taken from the profile here. Each candidate is asked which offset
  // holds a printable name (na_il2cpp_class_name_any), the offset is discovered
  // per object, and the histogram of answers is logged: "0 of 7 classes found by
  // name" after a full scan meant "the offset was wrong and nothing said so".
  NA_U32 name_offsets[NA_IL2CPP_NAME_OFF_CANDIDATES];
  na_il2cpp_name_off_candidates(name_offsets);
  name_offsets[0] = class_name_offset;   // profile value first, it is usually right
  uint32_t hist[NA_IL2CPP_NAME_OFF_CANDIDATES] = {};
  size_t samples = 0;
  NA_U32 hit_offset = 0;                 // the offset that actually found a class

  struct RelocCtx { const nzl::IMemory* mem; };
  RelocCtx reloc_ctx{&mem};
  const na_il2cpp_read_fn reloc_read = [](void* ctx, NA_U64 va, void* out, NA_U32 size) -> int {
    if (!ctx || !out) return 0;
    return static_cast<RelocCtx*>(ctx)->mem->read(va, out, size) ? 1 : 0;
  };

  auto evaluate = [&](size_t limit_candidates) -> size_t {
    size_t got = 0;
    bool matched[7] = {false, false, false, false, false, false, false};
    size_t walked = 0;
    for (const auto& entry : slot_of) {
      if (got >= count || walked++ >= limit_candidates || GetTickCount64() > deadline) break;
      char name[NA_IL2CPP_MAX_NAME] = {};
      NA_U32 found_off = 0;
      na_il2cpp_class_name_any(reloc_read, &reloc_ctx, entry.first, name_offsets,
                               NA_IL2CPP_NAME_OFF_CANDIDATES, nullptr, name, sizeof(name),
                               &found_off);
      if (!found_off) continue;                 // this qword leads to no name at all
      for (NA_U32 k = 0; k < NA_IL2CPP_NAME_OFF_CANDIDATES; ++k)
        if (name_offsets[k] == found_off) { ++hist[k]; break; }
      if (samples < 6) {
        log_line("[classes] candidate klass=0x%llX slot rva=0x%llX name at +0x%X = \"%s\"\n",
                 static_cast<unsigned long long>(entry.first),
                 static_cast<unsigned long long>(entry.second),
                 static_cast<unsigned>(found_off), name);
        ++samples;
      }
      for (size_t i = 0; i < count; ++i) {
        if (matched[i] || name != std::string_view(profile.type_info[i].class_name)) continue;
        matched[i] = true;
        hit_offset = found_off;
        found[i] = true;
        klass[i] = entry.first;
        g_type_slot_rva[i] = entry.second;
        g_type_slot_rva_valid[i] = true;
        ++got;
        log_line("[classes] %s now in slot rva 0x%llX (profile says 0x%llX) klass=0x%llX, "
                 "name at +0x%X\n",
                 profile.type_info[i].class_name.data(),
                 static_cast<unsigned long long>(entry.second),
                 static_cast<unsigned long long>(profile.type_info[i].rva.value),
                 static_cast<unsigned long long>(entry.first),
                 static_cast<unsigned>(found_off));
        break;
      }
    }
    if (got && hit_offset) class_name_offset = hit_offset;
    return got;
  };
  auto check_candidates = [&](size_t limit_candidates) { hits = evaluate(limit_candidates); };
  auto scan_range = [&](uint64_t begin, uint64_t end, bool require_runs) {
    begin &= ~7ull;
    for (uint64_t at = begin; at + 8 <= end && hits < count; at += kPage) {
      if (GetTickCount64() > deadline) return;
      const size_t want = static_cast<size_t>(std::min<uint64_t>(kPage, end - at));
      if (!mem.read(ga + at, page.data(), want)) { ++pages_failed; continue; }
      ++pages_read;
      // A type-info table is a RUN of eight-byte slots each holding a class
      // pointer. Considering only pointers that sit in a run of at least eight
      // cuts the candidate set from "every pointer in a 148 MB image" to the few
      // thousand array slots, which is the difference between a two-second scan
      // and a two-minute one. The second pass drops that filter, because a table
      // stored one pointer per page would otherwise never be seen at all.
      const size_t words = want / 8;
      size_t run_start = 0;
      auto flush_run = [&](size_t run_end) {
        if (require_runs && run_end - run_start < 8) return;
        for (size_t w = run_start; w < run_end; ++w) {
          uint64_t value = 0;
          std::memcpy(&value, page.data() + w * 8, sizeof(value));
          if (!plausible_class_pointer(value)) continue;
          if (slot_of.size() < 200000 && seen.insert(value).second)
            slot_of.emplace(value, at + w * 8);
        }
      };
      for (size_t w = 0; w < words; ++w) {
        uint64_t value = 0;
        std::memcpy(&value, page.data() + w * 8, sizeof(value));
        if (plausible_class_pointer(value)) continue;
        flush_run(w);
        run_start = w + 1;
      }
      flush_run(words);
      // Every so often, spend the name reads on what has been collected so far:
      // the table is found long before the whole image has been walked.
      if (seen.size() > 4096 && (at & 0xFFFFF) == 0) check_candidates(SIZE_MAX);
    }
    check_candidates(SIZE_MAX);
  };

  // Phase 1: around the stale slots. The type-info table is one contiguous
  // array, so a patch usually moves it by kilobytes, not megabytes.
  std::vector<std::pair<uint64_t, uint64_t>> ranges;
  const uint64_t window = 0x200000;  // 2 MB either side
  for (size_t i = 0; i < count; ++i) {
    const uint64_t rva = profile.type_info[i].rva.value;
    if (!rva) continue;
    const uint64_t begin = rva > window ? rva - window : 0;
    ranges.emplace_back(begin, std::min<uint64_t>(rva + window, limit));
  }
  for (const auto& range : ranges) {
    if (hits >= count) break;
    scan_range(range.first, range.second, true);
  }
  const size_t phase1 = hits;
  // Phase 2: the whole image, runs first, then every plausible pointer. The name
  // offset is discovered per candidate, so this no longer depends on the profile
  // being right about Il2CppClass::name - that assumption is what made a full
  // scan report "0 of 7 classes found".
  //
  // The deadline is the reason this is not simply "Phase 2 ran, so we looked
  // everywhere": on the owner's 2026-12-02 run the scan stopped after 7 937 of
  // 35 660 pages (113 581 candidates of possibly a million) and the log read
  // like a completed search that found nothing. Saying which of the two happened
  // is the difference between "the classes moved" and "we ran out of time".
  if (hits < count) scan_range(0, limit, true);
  if (hits < count) scan_range(0, limit, false);
  if (scan_complete) *scan_complete = (hits >= count || GetTickCount64() <= deadline);
  log_line("[classes] relocation: %zu candidate class pointers, %zu pages "
           "(%zu unreadable), %zu of %zu found by name (phase 1: %zu, name offset +0x%X, "
           "%s)\n",
           seen.size(), pages_read, pages_failed, hits, count, phase1,
           static_cast<unsigned>(class_name_offset),
           (hits >= count || GetTickCount64() <= deadline)
               ? "whole image walked"
               : "STOPPED ON THE 45 s DEADLINE - not the whole image, try again");
  log_line("[classes] name offsets that produced a readable name: %s\n", [&] {
    static char line[256];
    size_t used = 0;
    line[0] = '\0';
    for (NA_U32 k = 0; k < NA_IL2CPP_NAME_OFF_CANDIDATES && used + 24 < sizeof(line); ++k) {
      if (!hist[k]) continue;
      const int written = std::snprintf(line + used, sizeof(line) - used, "%s+0x%X:%u",
                                        used ? " " : "", static_cast<unsigned>(name_offsets[k]),
                                        static_cast<unsigned>(hist[k]));
      if (written <= 0) break;
      used += static_cast<size_t>(written);
    }
    return used ? line : "none (no candidate leads to a class name at all)";
  }());
  // Paste-ready, so the next build is exact instead of searching every session.
  if (hits)
    log_line("[classes] paste: %s\n", [&] {
      static char line[512];
      size_t used = 0;
      for (size_t i = 0; i < count && used < sizeof(line) - 48; ++i) {
        const int written = std::snprintf(
            line + used, sizeof(line) - used, "%s%s=0x%llX", used ? " " : "",
            profile.type_info[i].class_name.data(),
            static_cast<unsigned long long>(klass[i]));
        if (written <= 0) break;
        used += static_cast<size_t>(written);
      }
      return line;
    }());
  return hits;
}
// The six objects of the chain and their profile class pointers. The 2026-12-01
// 10:12 log showed why all six at once is the wrong test:
//
//   [chain] check 1/3 failed (resolve=1 classes=0 roster=1 count=30)
//
// resolve succeeded, the roster dictionary held thirty players, and the class
// test still said no - every 1.5 s, for the whole session. One of the six class
// pointers in the profile does not match what the game has at that slot, and
// because the same test also guards find_live_game(), the scan threw away its
// two good candidates on attempt 1 and burned thirty-nine regions before
// "connecting" anyway. That loop is the blinking in the motel.
//
// Only the three objects the overlay actually reads through are required now:
// the game object itself, BattleEntitiesModel and WorldEntitiesModel. The three
// that are structural hints (GameModel, BattleModel, CameraModel) are advisory
// and are reported instead of enforced - a mismatch there does not make the
// roster wrong.
static bool chain_classes_match(const nzl::IMemory& mem,
                                const nzl::ChainResult& chain,
                                const uint64_t klass[7]) {
  if (!chain.ok) return false;
  const uint64_t essentials[] = {chain.game, chain.battle_entities, chain.world_entities};
  const size_t indices[] = {0, 3, 4};
  for (size_t i = 0; i < std::size(essentials); ++i) {
    auto object_class = mem.ptr(essentials[i]);
    if (!object_class || *object_class != klass[indices[i]]) return false;
  }
  return true;
}
// Which of the six disagree, printed once every five seconds. This is the line
// that turns "classes=0" into a fact about one offset instead of a mystery.
static void log_chain_class_report(const nzl::IMemory& mem, const nzl::ChainResult& chain,
                                   const uint64_t klass[7]) {
  static const char* const kNames[] = {"game", "game_model", "battle_model",
                                       "battle_entities", "world_entities", "camera_model"};
  const uint64_t objects[] = {chain.game, chain.game_model, chain.battle_model,
                              chain.battle_entities, chain.world_entities,
                              chain.camera_model};
  static ULONGLONG last = 0;
  const ULONGLONG now = GetTickCount64();
  if (last && now - last < 5000) return;
  last = now;
  for (size_t i = 0; i < std::size(objects); ++i) {
    auto object_class = mem.ptr(objects[i]);
    const uint64_t got = object_class ? *object_class : 0;
    if (got == klass[i]) continue;
    log_line("[chain] class mismatch %s expected=0x%llX got=0x%llX obj=0x%llX%s\n",
             kNames[i], static_cast<unsigned long long>(klass[i]),
             static_cast<unsigned long long>(got),
             static_cast<unsigned long long>(objects[i]),
             i == 1 || i == 2 || i == 5 ? " (advisory, not enforced)" : "");
  }
}
// Is the driver still serving reads, and how fast? "Waiting for validated battle
// object" reads like a wrong offset, but on 2026-11-28 the probe measured 10 ms
// per single read with 1 in 200 failing, and in that same session the overlay
// never validated anything while a healthy session attaches in well under a
// second. Eight reads of the module header answer in one line which of the two
// it is, and the answer decides whether the profile or the driver needs work.
static void log_transport_selftest(nzl::DriverMemory& mem, uint64_t ga, uint32_t attempt) {
  if (!ga) return;
  const ULONGLONG begin = GetTickCount64();
  uint32_t ok = 0;
  for (int i = 0; i < 8; ++i) {
    uint64_t value = 0;
    if (mem.read(ga + static_cast<uint64_t>(i) * 8, &value, sizeof(value))) ++ok;
  }
  const ULONGLONG ms = GetTickCount64() - begin;
  const char* verdict = (ok < 8)     ? "driver is not serving every read"
                        : (ms > 40)  ? "reads are slow (10 ms/read class)"
                                     : "reads healthy";
  log_line("[transport] attempt %u: %u/8 reads ok in %llu ms - %s\n", attempt, ok,
           static_cast<unsigned long long>(ms), verdict);
}
static uint64_t find_live_game(nzl::DriverMemory& mem, DWORD pid, uint64_t ga,
                               const uint64_t klass[7], nzl::Offsets& off, Ctx* ui) {
  uint64_t start = 0x10000, candidates[256];
  uint32_t attempt = 0;
  // One successful retune per scan is enough: the offsets are per build, not per
  // candidate.
  bool chain_retuned = false;
  while (start && !g_stop.load()) {
    uint64_t next = 0;
    const uint32_t found = NaScan(pid, klass[0], start, candidates, 256, &next);
    for (uint32_t i = 0; i < found && !g_stop.load(); ++i) {
      auto candidate = nzl::resolve_chain_from_game(mem, candidates[i], off);
      const char* first_stage = candidate.stage.c_str();
      // After a patch the classes resolve but the profile's field offsets do
      // not, so every candidate fails here and the scan runs forever - which the
      // owner saw as "it does not read the game, ESP does not work". Before
      // giving up on a candidate that already *is* a Game object, rebuild the
      // chain from its real fields (class-confirmed, see na_il2cpp_chain.h).
      if ((!candidate.ok ||
           !nzl::read_dict(mem, candidate.dict, off).has_value()) &&
          !chain_retuned) {
        if (retune_chain(mem, ga, candidates[i], klass, off)) {
          chain_retuned = true;
          candidate = nzl::resolve_chain_from_game(mem, candidates[i], off);
          log_line("[scan] retune applied; candidate 0x%llX chain now ok=%d stage=%s\n",
                   static_cast<unsigned long long>(candidates[i]), candidate.ok ? 1 : 0,
                   candidate.stage.c_str());
        } else {
          log_line("[scan] retune failed for candidate 0x%llX (chain stage=%s)\n",
                   static_cast<unsigned long long>(candidates[i]), first_stage);
        }
      }
      if (!candidate.ok) {
        log_line("[scan] candidate 0x%llX rejected: chain stage=%s\n",
                 static_cast<unsigned long long>(candidates[i]), candidate.stage.c_str());
        continue;
      }
      // The dictionary decides, not the class pointers. The scan already found
      // this object by the game class, so a resolved chain whose roster dictionary
      // lists players is the match - the six-pointer class test rejected the two
      // live candidates on attempt 1 in the 10:12 log and the scan spent the next
      // thirty-nine regions finding nothing, which the owner saw as the ESP
      // flickering on and off while "Waiting for validated battle object".
      const auto roster = nzl::read_dict(mem, candidate.dict, off);
      if (!roster) {
        log_line("[scan] candidate 0x%llX rejected: dictionary at 0x%llX unreadable\n",
                 static_cast<unsigned long long>(candidates[i]),
                 static_cast<unsigned long long>(candidate.dict));
        continue;
      }
      if (roster->count <= 0) {
        log_line("[scan] candidate 0x%llX rejected: roster count=%d (not in an active match?)\n",
                 static_cast<unsigned long long>(candidates[i]), roster->count);
        continue;
      }
      if (!chain_classes_match(mem, candidate, klass))
        log_line("[scan] candidate 0x%llX has %d players but disagrees on a class - "
                 "using it anyway\n",
                 static_cast<unsigned long long>(candidates[i]), roster->count);
      return candidates[i];
    }
    // The status text no longer carries the scan address: it changed on every
    // pass, so the old line logged the same sentence 2400 times in one session
    // and buried everything else. The address now goes to its own line, every
    // eighth attempt, next to the transport self-test.
    ++attempt;
    if (attempt == 1 || attempt % 8 == 0) {
      log_line("[scan] attempt %u at 0x%llX (found %u candidates)\n", attempt,
               static_cast<unsigned long long>(next), found);
      log_transport_selftest(mem, ga, attempt);
    }
    set_runtime(ui, pid, false, "Waiting for validated battle object", false);
    if (!next) break;
    if (next <= start) {
      set_runtime(ui, pid, false, "Profile-gated heap scan stopped: cursor did not advance", false);
      break;
    }
    start = next;
  }
  return 0;
}
// Quaternion (x,y,z,w) for a camera basis, matching basis_from_quaternion() in
// esp_pipeline.cpp: the rotation matrix columns are right / up / forward, i.e.
// the images of +X / +Y / +Z. Verified against the identity and a 90-degree yaw
// in the host tests before it is ever written into the game's camera.
static void freecam_quat_from_basis(const nzl::Vec3f& right, const nzl::Vec3f& up,
                                    const nzl::Vec3f& fwd, float out[4]) {
  const float m00 = right.x, m01 = up.x, m02 = fwd.x;
  const float m10 = right.y, m11 = up.y, m12 = fwd.y;
  const float m20 = right.z, m21 = up.z, m22 = fwd.z;
  const float trace = m00 + m11 + m22;
  float x, y, z, w;
  if (trace > 0.0f) {
    const float s = 0.5f / std::sqrt(trace + 1.0f);
    w = 0.25f / s; x = (m21 - m12) * s; y = (m02 - m20) * s; z = (m10 - m01) * s;
  } else if (m00 > m11 && m00 > m22) {
    const float s = 2.0f * std::sqrt(1.0f + m00 - m11 - m22);
    w = (m21 - m12) / s; x = 0.25f * s; y = (m01 + m10) / s; z = (m02 + m20) / s;
  } else if (m11 > m22) {
    const float s = 2.0f * std::sqrt(1.0f + m11 - m00 - m22);
    w = (m02 - m20) / s; x = (m01 + m10) / s; y = 0.25f * s; z = (m12 + m21) / s;
  } else {
    const float s = 2.0f * std::sqrt(1.0f + m22 - m00 - m11);
    w = (m10 - m01) / s; x = (m02 + m20) / s; y = (m12 + m21) / s; z = 0.25f * s;
  }
  out[0] = x; out[1] = y; out[2] = z; out[3] = w;
}
static void esp_worker(Ctx* ui) {
  struct WorkerDoneGuard { ~WorkerDoneGuard() { g_worker_done.store(true); } } worker_done_guard;
  constexpr const auto& profile = nzl::game_profile::kOwnerProfile26866884;
  DWORD active_pid = 0;
  std::unique_ptr<nzl::DriverMemory> mem;
  bool mem_ready = false;
  bool profile_identity_checked = false;
  bool profile_identity_ok = false;
  // Set when the class table had to be relocated by name after a game update.
  // Reset with the rest of the identity state, so a second game version in the
  // same session gets its own attempt.
  bool classes_relocated = false;
  // Rung 0 of the class check (name offset measured from the slot) is asked once;
  // when the ladder has to be retried that is the expensive rungs, not this one.
  bool classes_name_probed = false;
  ULONGLONG last_class_attempt = 0;
  // How many times the anchor/scan ladder has already been re-run on this
  // process. A full image scan costs up to 45 s, so the retry budget is small
  // and explicit instead of an open-ended loop.
  constexpr unsigned kMaxClassLadderRetries = 2;
  unsigned class_ladder_retries = 0;
  // Set once the full image scan has run against this game image. The scan costs
  // tens of seconds and cannot produce a different answer for the same image, so
  // the ladder retries (which exist to survive a lost read) must not re-run it.
  bool classes_scan_proven = false;
  // Discovery runs once per process. It costs tens of seconds in the worst case
  // (the driver scans the whole address space), so a retry would only repeat it.
  bool classes_discovered = false;
  // Set when discovery actually found the essential classes; from then on the
  // profile TypeInfo slots are known-stale for this build and read_classes()
  // would only overwrite the discovered pointers with zeros (or the slot
  // garbage), losing the session's one good answer. The profile path is
  // bypassed entirely and the discovered klass[] is used as-is.
  bool classes_from_discovery = false;
  // What discovery measured (classes, fields, live offsets). Kept for this session
  // only; nothing is written into the compiled-in profile.
  nzl::discover::Report g_discovered;
  // Chain offsets re-derived from the live object graph once per session (see
  // retune_chain); a new match can move them again, so it resets with game_obj.
  bool chain_tuned = false;
  uint64_t ga = 0, klass[7] = {}, game_obj = 0;
  // SizeOfImage of the loaded GameAssembly, read once per process. It lived
  // inside the per-iteration block, so on the ladder retries it was 0 again: the
  // owner's 2026-12-02 19:36 log shows the first anchor printing
  // "profile image 0x9085000" and the two retries printing "profile image 0x0",
  // with "PE size unreadable" in the status line even though the PE had just
  // been parsed successfully. It is a property of the mapped image, not of the
  // attempt, so it belongs to the session state.
  uint32_t ga_image_size = 0;
  const char* failed_class = nullptr;
  nzl::Offsets off(profile);
  nzl::ChainResult chain;
  PlayerCache player_cache;
  // The clan group lives in the cache and is read from several blocks below
  // (ESP entity colouring, aim filtering, the friend-mark hotkey).
  const std::unordered_set<int32_t>& teammates = player_cache.teammates;
  // Velocity per target: the ESP reads positions 60 times a second, so a
  // two-sample difference is enough to lead a sprinting player. Tracked by id in
  // a fixed table because the roster is small and this runs every frame.
  // Round 27: the tracker also carries a smoothed velocity and the time it was
  // last measured, so the aim lead survives a single missed/slow frame instead
  // of dropping to zero (the owner's "aim is late when the man is moving").
  struct TrackEnt {
    int id = 0;
    nzl::Vec3f pos{};
    ULONGLONG t = 0;
    nzl::Vec3f vel{};
    ULONGLONG vel_t = 0;
  };
  TrackEnt tracks[96]{};
  auto track_of = [&](int id) -> TrackEnt& {
    for (auto& t : tracks) if (t.id == id && t.id != 0) return t;
    TrackEnt* slot = &tracks[0];
    for (auto& t : tracks) {
      if (t.id == 0) { slot = &t; break; }
      if (t.t < slot->t) slot = &t;
    }
    *slot = TrackEnt{};
    slot->id = id;
    return *slot;
  };
  // Projection terms come from the game's own matrix, refreshed once a second
  // so a resolution or FOV change is picked up without a restart.
  std::optional<nzl::ProjectionTerms> projection;
  uint64_t proj_object = 0;
  ULONGLONG last_projection_check = 0;
  char projection_detail[96] = "PROJ guess (not measured yet)";
  // Humanized aim needs to remember which target it acquired and when, plus the
  // current drift, across frames.
  struct AimState {
    int target = 0;
    int point = -1;  // body point currently held on the target
    ULONGLONG acquired = 0, jitter_at = 0, last_move = 0;
    float jitter_x = 0, jitter_y = 0;
    // Sub-pixel carry: the mouse takes whole pixels, so whatever is left of a
    // 0.4 px step has to survive to the next frame. Dropping it was the
    // staircase the owner felt as a jerking crosshair.
    float carry_x = 0, carry_y = 0;
    // The aim point is smoothed itself, not only its distance to the centre:
    // the bone projection wobbles by a pixel or two every frame even on a
    // standing player, and dividing that wobble by the smoothing factor still
    // leaves a ripple.
    float aim_x = 0, aim_y = 0;
    bool have_aim = false;
    // When the target was last seen at all. A single frame without a target used
    // to wipe the whole lock, and the reticle snapped when the same player came
    // back - the 30 px jerk in the run-16 log.
    ULONGLONG last_seen = 0;
  } aim_state{};
  // F9 freecam. The camera model is a managed object the view reads; while this
  // is on we write its pose every tick and project the ESP from the same pose, so
  // the boxes stay glued to the world while the camera flies. Whether the game's
  // own camera controller lets the write stand is NOT verified on the live build
  // (see the [freecam] log line); if it snaps back, the controller re-derives the
  // pose from the player each frame and the next step is its source transform.
  struct FreecamState {
    bool enabled = false;
    bool key_down = false;      // F9 edge detector
    uint64_t camera = 0;        // camera object the pose was seeded from
    nzl::Vec3f pos{};
    float yaw = 0, pitch = 0;   // radians; yaw about +Y, pitch about the right axis
    ULONGLONG last_ms = 0;
    ULONGLONG write_ok = 0, write_fail = 0;
    bool gated = false;         // camera object not resolved: nothing to write
  } freecam{};
  while (!g_stop.load()) {
    DWORD pid = find_pid(L"ROB RUN.exe");
    if (!pid) {
      if (mem) { mem->close(); mem.reset(); }
      active_pid = 0; mem_ready = false; profile_identity_checked = false;
      profile_identity_ok = false; classes_relocated = false; ga = 0; game_obj = 0; chain = {}; player_cache = {};
      ga_image_size = 0;
      class_ladder_retries = 0;
      classes_scan_proven = false;
      classes_discovered = false;
      classes_from_discovery = false;
      projection.reset(); last_projection_check = 0;
      std::fill(std::begin(klass), std::end(klass), 0);
      set_runtime(ui, 0, false, "Waiting for ROB RUN process", true);
      Sleep(500); continue;
    }
    if (pid != active_pid) {
      if (mem) { mem->close(); mem.reset(); }
      active_pid = pid; mem_ready = false; profile_identity_checked = false;
      profile_identity_ok = false; classes_relocated = false; ga = 0; game_obj = 0; chain = {}; player_cache = {};
      ga_image_size = 0;
      class_ladder_retries = 0;
      classes_scan_proven = false;
      classes_discovered = false;
      classes_from_discovery = false;
      projection.reset(); last_projection_check = 0;
      freecam = FreecamState{};
      std::fill(std::begin(klass), std::end(klass), 0);
      mem = std::make_unique<nzl::DriverMemory>(pid);
      set_runtime(ui, pid, false, "ROB RUN found - connecting to driver", true);
    }
    if (!mem_ready) {
      if (!mem || !mem->init()) {
        // A manual-mapped driver dies with the Windows session, and the game
        // must start AFTER it. Saying so here beats a silent "waiting" loop.
        set_runtime(ui, pid, false,
                    "Driver not mapped in this Windows session - close the game, "
                    "run .\\NZL.bat load, then start the game", true);
        Sleep(1200); continue;
      }
      mem_ready = true;
      set_runtime(ui, pid, false, "Driver connected - waiting for GameAssembly", true);
    }
    if (!ga) {
      ga = find_gameassembly(pid);
      if (!ga) {
        set_runtime(ui, pid, false, "Waiting for GameAssembly to finish loading", true);
        Sleep(1000); continue;
      }
    }
    if (!off.profile_configured) {
      set_runtime(ui, pid, false, "Build profile is incomplete; offsets blocked", true);
      Sleep(2000); continue;
    }
    if (!profile_identity_checked) {
      profile_identity_checked = true;
      set_runtime(ui, pid, false, "Checking GameAssembly fingerprint...", false);
      const auto file_check = nzl::windows_profile::verify_gameassembly_file(pid, profile);
      // A changed GameAssembly is the game patching itself, not a broken profile:
      // on 2026-12-01 Steam shipped a build whose file grew by 222 KB and every
      // session ended at "Build profile blocked: FILE_SIZE_MISMATCH" with no way
      // forward. The fingerprint is a bookkeeping check; the real safety net is
      // the TypeInfo class table validated a few lines below, plus the PE bounds.
      // So a mismatch is now announced and survived, and a build whose classes do
      // not resolve still stops - at the class check, naming the class.
      std::string fingerprint_note;
      if (!file_check.matched()) {
        fingerprint_note = "fingerprint differs (game updated): ";
        fingerprint_note += nzl::windows_profile::status_name(file_check.status);
        fingerprint_note += " size=" + std::to_string(file_check.actual_size) + "/" +
                            std::to_string(profile.fingerprint.gameassembly_file_size);
        if (!file_check.actual_sha256.empty())
          fingerprint_note += " sha256=" + file_check.actual_sha256;
        log_line("[profile] %s - tolerated, the TypeInfo class check decides\n",
                 fingerprint_note.c_str());
        set_runtime(ui, pid, false, fingerprint_note + " - checking classes", true);
      }
      const auto remote_read = [&](uint64_t address, void* output, size_t size) {
        return mem->read(address, output, size);
      };
      uint32_t image_size = 0;
      if (!nzl::windows_profile::read_loaded_pe_size_of_image(ga, remote_read, image_size)) {
        // Tolerate like probe: PE header may be unreadable under EAC protection
        // or after a patch. The class check below (name-based discovery) is the
        // real gate; blocking here left the overlay stuck at SizeOfImage=0x0
        // even though ga was found (2026-12-03 live run).
        log_line("[profile] WARN: PE header unreadable at ga=0x%llX (SizeOfImage=0x%X) - continuing to class discovery\n",
                 (unsigned long long)ga, image_size);
        set_runtime(ui, pid, false, "PE header unreadable - checking classes anyway", true);
        image_size = 0;
      } else {
        log_line("[profile] ga=0x%llX SizeOfImage=0x%X\n",
                 (unsigned long long)ga, image_size);
      }
      // RVAs that no longer fit the new image are the same story as a changed
      // file: the build moved, the class relocation below finds the slots again.
      if (!nzl::game_profile::type_info_rvas_fit_image(profile, image_size)) {
        log_line("[profile] profile RVAs do not fit SizeOfImage=0x%X - relocating by name\n",
                 image_size);
      }
      ga_image_size = image_size;
      profile_identity_ok = true;
      // The build key of the file on disk: what a saved measurement is tied to.
      // The PE TimeDateStamp is parsed here as well, because it is the second
      // half of that key: na_cache_matches_build accepts a cache on (size,
      // TimeDateStamp) when no SHA is available, and until now the overlay never
      // filled this in, so a session without a SHA could only ever reject.
      if (!g_measured_build_stamp) {
        struct StampCtx { const nzl::DriverMemory* mem; } stamp_ctx{mem.get()};
        const na_il2cpp_read_fn stamp_read = [](void* ctx, NA_U64 va, void* out,
                                                NA_U32 size) -> int {
          if (!ctx || !out) return 0;
          return static_cast<StampCtx*>(ctx)->mem->read(va, out, size) ? 1 : 0;
        };
        na_il2cpp_pe loaded_pe{};
        char pe_why[128] = {0};
        if (na_il2cpp_pe_parse(stamp_read, &stamp_ctx, ga, &loaded_pe, pe_why,
                               sizeof(pe_why)))
          g_measured_build_stamp = loaded_pe.time_date_stamp;
        else
          log_line("[profile] PE TimeDateStamp unreadable: %s (cache key falls back to "
                   "size+sha)\n", pe_why);
      }
      g_measured_build_size = file_check.actual_size;
      g_measured_build_sha = file_check.actual_sha256;
      if (g_measured_build_sha.empty())
        log_line("[profile] no sha256 for this file (hash failed) - the cache key is "
                 "size+TimeDateStamp only\n");
      if (!g_cache_loaded) {
        g_cache_loaded = true;
        cache_load(off);
      }
      std::string status = "Profile ";
      status += profile.fingerprint.steam_build_id;
      status += fingerprint_note.empty() ? " fingerprint OK; validating TypeInfo classes"
                                         : " game updated; validating TypeInfo classes anyway";
      set_runtime(ui, pid, false, status, true);
    }
    if (!profile_identity_ok) { Sleep(2000); continue; }
    size_t failed_index = 0;
    const bool classes_read_ok =
        classes_from_discovery
            ? true
            : read_classes(*mem, ga, off, profile, klass, failed_class, &failed_index);
    if (!classes_read_ok) {
      // Rung 0, before any scan: the slot may still point at the right class
      // while only Il2CppClass::name moved with the patch. This is the cheap half
      // of "Profile class check failed: Game", and it recovers without touching
      // the image. One attempt per session, because the answer cannot change
      // while the module stays loaded.
      bool name_recovered = false;
      std::string seen_text;
      if (!classes_name_probed && failed_index < profile.type_info.size()) {
        classes_name_probed = true;
        const auto& slot = profile.type_info[failed_index];
        const uint64_t slot_rva =
            g_type_slot_rva_valid[failed_index] ? g_type_slot_rva[failed_index] : slot.rva.value;
        char seen[NA_IL2CPP_MAX_NAME] = {0};
        const uint32_t measured_off = class_name_off_from_slot(
            *mem, ga, slot_rva, slot.class_name.data(), off.il2cpp_class_name, seen,
            sizeof(seen));
        if (seen[0]) {
          seen_text = "name at slot = \"";
          seen_text += seen;
          seen_text += "\"";
        } else {
          seen_text = "slot not readable";
        }
        const auto slot_ptr = mem->ptr(ga + slot_rva);
        log_line("[classes] %s: slot rva 0x%llX (klass=0x%llX) %s via +0x%X, expected \"%s\"\n",
                 slot.class_name.data(), static_cast<unsigned long long>(slot_rva),
                 static_cast<unsigned long long>(slot_ptr ? *slot_ptr : 0),
                 seen[0] ? seen_text.c_str() : "no name",
                 static_cast<unsigned>(off.il2cpp_class_name), slot.class_name.data());
        if (measured_off) {
          log_line("[classes] Il2CppClass::name is +0x%X in this build (profile says +0x%X) - the "
                   "TypeInfo slot is unchanged, classes are readable\n",
                   static_cast<unsigned>(measured_off),
                   static_cast<unsigned>(off.il2cpp_class_name));
          off.il2cpp_class_name = measured_off;
          g_il2cpp_name_off = measured_off;   // the chain and the field dump use the same field
          name_recovered =
              read_classes(*mem, ga, off, profile, klass, failed_class, &failed_index);
        }
      }
      if (name_recovered) {
        set_runtime(ui, pid, false, "Il2CppClass::name measured - classes OK", true);
      } else if (!classes_relocated) {
        // The slot itself moved: anchor through IL2CPP, then fall back to the
        // bounded image scan.
        //
        // This used to require `ga_image_size`, which is only set when the direct
        // PE read on the main path succeeded. anchor_classes() parses the PE
        // itself and relocate_classes() only needs a size for its bound, so a
        // failed read there (a race with the module still mapping, one refused
        // page) disabled the entire recovery ladder and printed "anchor not run -
        // no image size" for the whole session - on a build whose classes had
        // moved. The ladder now runs and lets the anchor report its own PE error.
        classes_relocated = true;
        last_class_attempt = GetTickCount64();
        set_runtime(ui, pid, false, "Profile classes moved - anchoring via IL2CPP", false);
        // Start from nothing: a pointer left over from the stale profile slot is
        // worse than no pointer, because the rest of the chain would happily read
        // whatever object it happens to point at.
        std::fill(std::begin(klass), std::end(klass), 0);
        // Exact route first: five exported getters give every structure offset,
        // the image is found by name, and the classes come out of image->types.
        // Rung 0.5, before the anchor: find the classes the way Round 28 does on
        // Unity 6 - by name, through the metadata registrations and the driver's
        // own value scan. This runs first because the anchor cannot work on a
        // build whose Il2CppType entries are metadata handles, and every run so
        // far spent its time proving that again.
        if (!classes_discovered) {
          classes_discovered = true;
          const size_t found = discover_classes(*mem, pid, ga, ga_image_size, profile,
                                                klass, off.il2cpp_class_name,
                                                g_discovered);
          if (found) {
            set_runtime(ui, pid, false, "Classes discovered by name - continuing", true);
            log_line("[discover] %zu of %zu classes; continuing with the found slots\n",
                     found, profile.type_info.size());
            // Re-anchor the secondary chains (role/weapon/armor/nickname/vehicle,
            // car/loot descriptions) from the same live field table, so the game
            // update that moved them does not leave the features on stale offsets.
            apply_discovered_secondary(off, g_discovered);
            classes_from_discovery = true;
            chain_tuned = false;
            continue;
          }
          log_line("[discover] discovery found no class; falling back to the profile "
                   "anchor and the bounded image scan\n");
        }
        // The anchor is the only cheap route. Two conditions decide whether the
        // expensive one is worth starting:
        //  - the image was located (without it, every name offset used by the
        //    scan is a guess and a 145 MB walk buys nothing), and
        //  - the scan is not already known to have failed on this very image.
        // The owner's 2026-12-02 session burnt three full ladders - 40 s each -
        // against the same image and printed the identical failure three times.
        int image_confirmed = 0;
        int scan_complete = 0;
        size_t hits = anchor_classes(*mem, ga, ga_image_size, profile,
                                     off.il2cpp_class_name, klass, &image_confirmed);
        if (!(klass[0] && klass[3] && klass[4])) {
          if (!image_confirmed) {
            log_line("[il2cpp] anchor incomplete (%zu of %zu) and the Assembly-CSharp "
                     "image was not located - skipping the image scan: it needs a "
                     "confirmed image name offset, and without one it only reads "
                     "garbage\n", hits, profile.type_info.size());
          } else if (classes_scan_proven) {
            log_line("[il2cpp] anchor incomplete (%zu of %zu); the image scan already "
                     "walked this image and found no class - not repeating it\n",
                     hits, profile.type_info.size());
            // Keep whatever single classes the anchor did find; the ladder retry
            // below still gets a chance, but a second identical scan does not.
            hits = 0;
          } else {
            log_line("[il2cpp] anchor incomplete (%zu of %zu) - walking the image for "
                     "the class slots (once per session)\n",
                     hits, profile.type_info.size());
            hits = relocate_classes(*mem, ga, ga_image_size,
                                    off.il2cpp_class_name, profile, klass, &scan_complete);
            classes_scan_proven = true;
          }
        }
        // Only the three classes the overlay actually reads through are
        // required; the rest are hints (see chain_classes_match).
        if (hits && klass[0] && klass[3] && klass[4]) {
          set_runtime(ui, pid, false, "Classes relocated by name - continuing", true);
          log_line("[classes] relocated %zu of %zu; continuing with the found slots\n",
                   hits, profile.type_info.size());
        } else {
          // "Profile class check failed: Game" alone told the owner nothing, and
          // this branch used to print exactly that forever: the one-shot
          // relocation flag was already set, so no attempt was made again and no
          // reason was given. Now the line carries what was read and the ladder
          // gets a bounded number of retries, in case the first attempt lost a
          // read to a hiccup.
          std::string status = "Profile class check failed: ";
          status += failed_class ? failed_class : "unknown";
          status += " (";
          status += std::to_string(hits);
          status += " relocated by name; ";
          status += seen_text.empty() ? "slot not probed" : seen_text;
          status += ")";
          set_runtime(ui, pid, false, status, true);
          Sleep(2000);
          continue;
        }
      } else {
        // The ladder already ran and did not produce the three essential
        // classes. Say what was read, and retry a bounded number of times: the
        // anchor can lose a read to a page the driver refuses while the module
        // is still settling, and one lost read used to mean "not this session".
        const ULONGLONG waited = GetTickCount64() - last_class_attempt;
        if (class_ladder_retries < kMaxClassLadderRetries && waited > 15000) {
          ++class_ladder_retries;
          classes_relocated = false;   // run the ladder again
          last_class_attempt = GetTickCount64();
          log_line("[classes] ladder did not find the classes; retry %u of %u\n",
                   static_cast<unsigned>(class_ladder_retries),
                   static_cast<unsigned>(kMaxClassLadderRetries));
          continue;
        }
        std::string status = "Profile class check failed: ";
        status += failed_class ? failed_class : "unknown";
        status += " (";
        status += seen_text.empty() ? "slot not probed" : seen_text;
        status += ga_image_size ? "; anchor tried" : "; PE size unreadable";
        if (class_ladder_retries >= kMaxClassLadderRetries)
          status += ", retries exhausted";
        status += ")";
        set_runtime(ui, pid, false, status, true);
        Sleep(1500);
        continue;
      }
    }
    // Save as soon as the classes are readable: the chain may still fail, and the
    // class slot RVAs / name offset measured in this session are exactly what the
    // next start needs. A second write after the chain resolution adds chain.
    if (!g_cache_saved_classes) {
      g_cache_saved_classes = true;
      cache_save(off);
    }
    if (!game_obj) {
      chain_tuned = false;
      set_runtime(ui, pid, false, "Profile classes OK - waiting for an active match", true);
      game_obj = find_live_game(*mem, pid, ga, klass, off, ui);
      if (!game_obj) {
        if (find_pid(L"ROB RUN.exe") != active_pid) continue;
        set_runtime(ui, pid, false, "Waiting for a class-validated match chain", true);
        Sleep(2500); continue;
      }
    }
    chain = nzl::resolve_chain_from_game(*mem, game_obj, off);
    // After a patch the class pointers can be right while the chain offsets are
    // not: read_dict/the class matches then fail on a correct Game object. One
    // retune per session walks the real object graph and rewrites the offsets
    // whose target class proves them.
    if ((!chain.ok || !chain_classes_match(*mem, chain, klass) ||
         !nzl::read_dict(*mem, chain.dict, off)) && !chain_tuned) {
      chain_tuned = true;
      const size_t staged = retune_chain(*mem, ga, game_obj, klass, off);
      if (staged) {
        chain = nzl::resolve_chain_from_game(*mem, game_obj, off);
        log_line("[chain] retried with %zu measured stage(s): stage=%s\n", staged,
                 chain.stage.c_str());
      }
    }
    if (!chain.ok || !chain_classes_match(*mem, chain, klass) ||
        !nzl::read_dict(*mem, chain.dict, off)) {
      game_obj = 0; player_cache = {};
      set_runtime(ui, pid, false, "Build-profile chain/dictionary check failed; reconnecting", true);
      Sleep(1000); continue;
    }
    if (!g_cache_saved_chain) {
      g_cache_saved_chain = true;
      if (g_chain_resolved_mask) cache_save(off);
    }
    Ctx work; work.pid = pid; work.mem = mem.get(); work.off = off;
    work.chain = chain; work.player_class = klass[6];
    set_runtime(ui, pid, true, "ESP connected - syncing validated players", false);
    ULONGLONG last_chain_check = 0, last_pid_check = 0;
    // Consecutive failed chain validations; three in a row is a real match
    // change, one or two are read hiccups.
    uint32_t chain_fail_streak = 0;
    ULONGLONG last_car_refresh = 0, last_loot_refresh = 0, last_npc_refresh = 0;
    ULONGLONG last_diag = 0;
    ULONGLONG last_struct_refresh = 0;
    bool friend_key_down = false, clear_key_down = false;
    uint32_t seen_mark_seq = 0, seen_clear_seq = 0;
    ULONGLONG last_menu_status_invalidate = 0;
    ULONGLONG perf_window_start = GetTickCount64();
    ULONGLONG last_work_ms = 0;
    uint32_t perf_frames = 0;
    uint32_t camera_read_fail_streak = 0, camera_position_fail_streak = 0;
    uint32_t camera_basis_fail_streak = 0;
    uint64_t camera_read_failures = 0, camera_position_failures = 0;
    uint64_t camera_basis_failures = 0;
    double measured_fps = 0.0;
    bool leave_match = false;
    while (!g_stop.load() && !leave_match) {
      ULONGLONG frame_start = GetTickCount64();
      ULONGLONG now = frame_start;
      // Where this frame is spending its time. The owner's "ESP stands right but
      // still lags and then comes back" is a single long refresh in the middle of
      // a mouse turn: the boxes freeze mid-swing and snap back when it finishes.
      // An average over 40 passes cannot show that, so every frame is timed and
      // the worst one is reported together with the phase it was in.
      const char* phase = "setup";
      ULONGLONG phase_mark = frame_start;
      auto enter_phase = [&](const char* next) {
        phase = next;
        phase_mark = GetTickCount64();
      };
      if (now - last_pid_check > 1000) {
        last_pid_check = now;
        if (find_pid(L"ROB RUN.exe") != active_pid) { leave_match = true; break; }
      }
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        copy_config(work, *ui);
      }
      if (now - last_chain_check > 1500) {
        last_chain_check = now;
        enter_phase("chain");
        nzl::ChainResult fresh = nzl::resolve_chain_from_game(*mem, game_obj, off);
        const auto fresh_roster = fresh.ok ? nzl::read_dict(*mem, fresh.dict, off)
                                          : std::optional<nzl::DictHeader>{};
        const bool classes_ok = fresh.ok && chain_classes_match(*mem, fresh, klass);
        const bool roster_ok = fresh_roster && fresh_roster->count > 0;
        // A resolved chain with a readable roster *is* the match we are in, whether
        // or not the class pointers agree. The class test decides whether a new
        // object found by the scan can be trusted; once thirty players are coming
        // out of the dictionary, throwing them away is worse than any mismatch -
        // and doing exactly that is what reconnected the overlay every five seconds
        // in the motel. Only an unreadable roster counts towards a match change now.
        if (fresh.ok && roster_ok && !classes_ok) log_chain_class_report(*mem, fresh, klass);
        if (!fresh.ok || !roster_ok) {
          // One bad read used to be reported as "Match changed": the overlay
          // dropped the whole cache, resized the ESP to nothing and rescanned the
          // process for forty steps. In the motel that happened every few seconds
          // and looked exactly like "the ESP appears and disappears". A match only
          // counts as changed after three failed checks in a row - four and a half
          // seconds - and the old chain, which still validates, is used until then.
          if (chain_fail_streak < 3) {
            ++chain_fail_streak;
            log_line("[chain] check %u/3 failed (resolve=%d roster=%d count=%d) - "
                     "keeping the current match\n",
                     chain_fail_streak, fresh.ok ? 1 : 0,
                     fresh_roster ? 1 : 0, fresh_roster ? fresh_roster->count : -1);
          } else {
            log_line("[chain] three failed checks in a row - treating this as a match change\n");
            game_obj = 0; chain = {}; player_cache = {}; leave_match = true;
            set_runtime(ui, pid, false, "Match changed - waiting to reconnect", true);
            break;
          }
        } else {
          chain_fail_streak = 0;
          if (fresh.dict != chain.dict || fresh.world_entities != chain.world_entities) {
            player_cache = {};
            work.cars.clear(); work.loot.clear(); work.structures.clear();
            last_car_refresh = last_loot_refresh = last_struct_refresh = 0;
            for (auto& path : work.struct_paths) path = {};
            for (auto& attempts : work.struct_attempts) attempts = 0;
          }
          chain = fresh; work.chain = fresh;
        }
      }
      // Camera state is fetched in one driver round-trip. Keep the legacy
      // forward/right/up fields in the same batch as a fallback if the
      // quaternion is unavailable or the user selects that basis.
      enter_phase("camera");
      NaItem camera_items[] = {
        {chain.camera_model + off.cam_pos, 0, 12},
        {chain.camera_model + off.cam_look_at_orientation, 12, 16},
        {chain.camera_model + off.cam_fwd, 28, 12},
        {chain.camera_model + off.cam_right, 40, 12},
        {chain.camera_model + off.cam_up, 52, 12},
        {chain.camera_model + off.cam_fov, 64, 4},
        // The neighbouring dword, read only so the log can show both candidates:
        // +0x58 reads ~1.0 (90 degrees) and +0x60 reads ~2.0 (52 degrees) and we
        // want to see them side by side in the next report.
        {chain.camera_model + off.cam_fov + 8, 68, 4},
      };
      uint8_t camera_buf[72]{};
      if (!NaBatchRead(pid, camera_items, (uint32_t)std::size(camera_items), camera_buf, sizeof(camera_buf))) {
        ++camera_read_failures;
        ++camera_read_fail_streak;
        if (camera_read_fail_streak == 5)
          set_paused(ui, "Camera batch read unavailable - ESP paused");
        Sleep(100);
        continue;
      }
      camera_read_fail_streak = 0;
      float cpos_raw[3]{}, quaternion[4]{}, forward_raw[3]{}, right_raw[3]{}, up_raw[3]{};
      std::memcpy(cpos_raw, camera_buf, 12);
      std::memcpy(quaternion, camera_buf + 12, 16);
      std::memcpy(forward_raw, camera_buf + 28, 12);
      std::memcpy(right_raw, camera_buf + 40, 12);
      std::memcpy(up_raw, camera_buf + 52, 12);
      // The lens lives next to the basis as cot(vFov/2). +0x58 is the vertical
      // field this game renders (0.971 / 0.997 over three matches = 90..92
      // degrees); +0x60 next to it reads 1.95..2.04, and using that as the lens
      // pushed every point 2x away from the screen centre, so the boxes only
      // lined up while the crosshair was on top of somebody.
      float cam_fov_cot = 0.0f;
      std::memcpy(&cam_fov_cot, camera_buf + 64, 4);
      float cam_fov_neighbour = 0.0f;
      std::memcpy(&cam_fov_neighbour, camera_buf + 68, 4);
      float camera_fov_deg = 0.0f;
      // A field of view outside 60..110 degrees is not a lens this game can be
      // running: the value is either a different field or a zoom factor, and using
      // it throws every box away from the crosshair. Reject and keep the setting.
      bool camera_fov_valid = nzl::camera_fov_deg_from_cot(cam_fov_cot, camera_fov_deg);
      if (camera_fov_valid && (camera_fov_deg < 60.0f || camera_fov_deg > 110.0f))
        camera_fov_valid = false;
      nzl::Vec3f cpos{cpos_raw[0], cpos_raw[1], cpos_raw[2]}, cfwd{}, cright{}, cup{};
      if (!std::isfinite(cpos.x) || !std::isfinite(cpos.y) || !std::isfinite(cpos.z)) {
        ++camera_position_failures;
        ++camera_position_fail_streak;
        if (camera_position_fail_streak == 5)
          set_paused(ui, "Camera position invalid - ESP paused");
        Sleep(100);
        continue;
      }
      camera_position_fail_streak = 0;
      const auto basis = nzl::select_camera_basis(
          quaternion,
          {forward_raw[0], forward_raw[1], forward_raw[2]},
          {right_raw[0], right_raw[1], right_raw[2]},
          {up_raw[0], up_raw[1], up_raw[2]}, work.basis_quat);
      if (basis.source == nzl::CameraBasisSource::Invalid) {
        ++camera_basis_failures;
        ++camera_basis_fail_streak;
        if (camera_basis_fail_streak == 5)
          set_paused(ui, "Camera basis invalid - ESP paused");
        Sleep(100);
        continue;
      }
      cfwd = basis.fwd; cright = basis.right; cup = basis.up;
      // One-frame-ahead prediction, if the owner asked for it. The previous basis
      // is kept per thread and the velocity is clamped, so a respawn or a cut to
      // a killcam cannot fling the prediction across the map.
      {
        static nzl::Vec3f prev_fwd{}, prev_pos{};
        static bool have_prev_basis = false;
        if (have_prev_basis && work.cam_lead_frames > 0 && !work.cam_predict) {
          const float k = static_cast<float>(std::clamp(work.cam_lead_frames, 0, 3));
          nzl::Vec3f predicted{cfwd.x + (cfwd.x - prev_fwd.x) * k,
                               cfwd.y + (cfwd.y - prev_fwd.y) * k,
                               cfwd.z + (cfwd.z - prev_fwd.z) * k};
          const float length = std::sqrt(predicted.x * predicted.x + predicted.y * predicted.y +
                                         predicted.z * predicted.z);
          if (std::isfinite(length) && length > 0.5f && length < 1.5f) {
            nzl::Vec3f lead_fwd{}, lead_right{}, lead_up{};
            if (nzl::basis_from_forward(predicted, lead_fwd, lead_right, lead_up)) {
              cfwd = lead_fwd; cright = lead_right; cup = lead_up;
            }
          }
          const float moved = std::sqrt((cpos.x - prev_pos.x) * (cpos.x - prev_pos.x) +
                                        (cpos.y - prev_pos.y) * (cpos.y - prev_pos.y) +
                                        (cpos.z - prev_pos.z) * (cpos.z - prev_pos.z));
          if (std::isfinite(moved) && moved > 0.0f && moved < 5.0f) {
            cpos.x += (cpos.x - prev_pos.x) * k;
            cpos.y += (cpos.y - prev_pos.y) * k;
            cpos.z += (cpos.z - prev_pos.z) * k;
          }
        }
        prev_fwd = cfwd;
        prev_pos = cpos;
        have_prev_basis = true;
      }
      camera_basis_fail_streak = 0;
      work.cam_fwd = cfwd; work.cam_right = cright; work.radar_cam = cpos;
      const ULONGLONG projection_now = GetTickCount64();
      if (!last_projection_check || projection_now - last_projection_check >= 1000) {
        projection = nzl::find_projection_matrix(*mem, chain.camera_model);
        proj_object = chain.camera_model;
        // Not on the camera model itself: the matrix usually hangs off the
        // transform or the Camera component that the model points at. Walk the
        // first eight pointers instead of giving up - this scan has never once
        // found the matrix, and without it the field at +0x58 is only a guess
        // about which axis it describes, which is exactly the "ESP flies up away
        // from the crosshair" story.
        if (!projection && nzl::plausible_ptr(chain.camera_model)) {
          uint64_t words[8]{};
          if (mem->read(chain.camera_model, words, sizeof(words))) {
            for (uint64_t word : words) {
              if (!nzl::plausible_ptr(word) || word == chain.camera_model) continue;
              const auto terms = nzl::find_projection_matrix(*mem, word);
              if (terms) { projection = terms; proj_object = word; break; }
            }
          }
        }
        // The scan accepts the *shape* of a Unity perspective matrix anywhere in
        // the camera object, and that object also carries the shadow and UI
        // cameras' matrices. Binding the wrong one rescales the whole picture at
        // random, so the found matrix has to agree with the lens the camera
        // itself reports at +0x58 (both are cot(vFov/2)); a matrix that does not
        // is dropped and the cot is used instead.
        float cot_deg = 0.0f;
        if (projection && nzl::camera_fov_deg_from_cot(cam_fov_cot, cot_deg)) {
          const float cot_here = 1.0f / std::tan(cot_deg * 0.5f * 0.01745329252f);
          const float ratio = projection->proj_y / (cot_here > 0.01f ? cot_here : 1.0f);
          if (!(ratio > 0.65f && ratio < 1.55f)) {
            std::snprintf(projection_detail, sizeof(projection_detail),
                          "PROJ rejected @0x%X m11=%.3f vs cot=%.3f (%.2fx)",
                          projection->offset, projection->proj_y, cot_here, ratio);
            projection.reset();
          }
        }
        last_projection_check = projection_now;
        if (projection)
          std::snprintf(projection_detail, sizeof(projection_detail),
                        "PROJ exact m00=%.4f m11=%.4f obj=0x%llX+0x%X fovY=%.1f",
                        projection->proj_x, projection->proj_y,
                        static_cast<unsigned long long>(proj_object), projection->offset,
                        projection->fov_y_deg);
        else if (projection_detail[0] == 0 || std::strncmp(projection_detail, "PROJ rejected", 13) != 0)
          std::snprintf(projection_detail, sizeof(projection_detail),
                        "PROJ guess fov=%.0f (no matrix found)", work.fov);
      }
      enter_phase("players");
      auto players = snapshot_players(work, cpos, player_cache, now);
      // ---- A second, late camera sample --------------------------------------
      // The pose read at the top of the frame is then used to find the players and
      // to read the loot, the cars and the buildings - tens of milliseconds of
      // driver round-trips. Projecting the boxes from that pose while the camera
      // turns puts every box where the camera pointed a moment ago, so at a few
      // hundred degrees a second the whole screen slides the wrong way and snaps
      // back the instant the turn stops. That is the "esp улетает при повороте
      // камерой" report. The same 72 bytes are read once more immediately before
      // the projection, and everything below is drawn from this sample.
      enter_phase("camera_late");
      nzl::Vec3f cam_pos = cpos, cam_view_fwd = cfwd, cam_view_right = cright, cam_view_up = cup;
      bool cam_fov_ok = camera_fov_valid;
      float cam_fov = camera_fov_deg;
      bool cam_late_ok = false;
      {
        uint8_t late_buf[72]{};
        if (NaBatchRead(pid, camera_items, (uint32_t)std::size(camera_items), late_buf,
                        sizeof(late_buf))) {
          float lp[3]{}, lq[4]{}, lf[3]{}, lr[3]{}, lu[3]{}, lcot = 0.0f;
          std::memcpy(lp, late_buf, 12);
          std::memcpy(lq, late_buf + 12, 16);
          std::memcpy(lf, late_buf + 28, 12);
          std::memcpy(lr, late_buf + 40, 12);
          std::memcpy(lu, late_buf + 52, 12);
          std::memcpy(&lcot, late_buf + 64, 4);
          const auto late_basis = nzl::select_camera_basis(
              lq, {lf[0], lf[1], lf[2]}, {lr[0], lr[1], lr[2]}, {lu[0], lu[1], lu[2]},
              work.basis_quat);
          // A sample that lands somewhere else is a respawn, a spectator cut or a
          // read of a stale object: keeping the pose from the top of the frame is
          // strictly better than following a jump.
          const float jump = std::sqrt((lp[0] - cpos.x) * (lp[0] - cpos.x) +
                                       (lp[1] - cpos.y) * (lp[1] - cpos.y) +
                                       (lp[2] - cpos.z) * (lp[2] - cpos.z));
          if (late_basis.source != nzl::CameraBasisSource::Invalid &&
              std::isfinite(lp[0]) && std::isfinite(lp[1]) && std::isfinite(lp[2]) &&
              std::isfinite(jump) && jump < 60.0f) {
            cam_pos = {lp[0], lp[1], lp[2]};
            cam_view_fwd = late_basis.fwd;
            cam_view_right = late_basis.right;
            cam_view_up = late_basis.up;
            float late_deg = 0.0f;
            if (nzl::camera_fov_deg_from_cot(lcot, late_deg) && late_deg >= 60.0f &&
                late_deg <= 110.0f) {
              cam_fov_ok = true;
              cam_fov = late_deg;
            }
            cam_late_ok = true;
          }
        }
      }
      // Angular speed from the difference between the previous frame's late
      // sample and this one. cross(a, b) is axis times sin(angle), so for the few
      // degrees between two frames it carries axis and angle at once.
      static nzl::Vec3f cam_omega{};
      static nzl::Vec3f cam_prev_fwd{};
      static ULONGLONG cam_prev_ms = 0;
      static float cam_omega_dps = 0.0f;
      float cam_lead_ms = 0.0f;
      {
        const ULONGLONG cam_now = GetTickCount64();
        if (cam_prev_ms && cam_now > cam_prev_ms && cam_now - cam_prev_ms <= 250) {
          const float dt = static_cast<float>(cam_now - cam_prev_ms) / 1000.0f;
          const nzl::Vec3f axis{
              cam_prev_fwd.y * cam_view_fwd.z - cam_prev_fwd.z * cam_view_fwd.y,
              cam_prev_fwd.z * cam_view_fwd.x - cam_prev_fwd.x * cam_view_fwd.z,
              cam_prev_fwd.x * cam_view_fwd.y - cam_prev_fwd.y * cam_view_fwd.x};
          const nzl::Vec3f rate{axis.x / dt, axis.y / dt, axis.z / dt};
          const float magnitude =
              std::sqrt(rate.x * rate.x + rate.y * rate.y + rate.z * rate.z);
          // 20 rad/s is 1146 deg/s: past that this is not a mouse, it is a cut.
          if (std::isfinite(magnitude) && magnitude < 20.0f) {
            cam_omega = {cam_omega.x * 0.5f + rate.x * 0.5f,
                         cam_omega.y * 0.5f + rate.y * 0.5f,
                         cam_omega.z * 0.5f + rate.z * 0.5f};
            cam_omega_dps = std::sqrt(cam_omega.x * cam_omega.x + cam_omega.y * cam_omega.y +
                                      cam_omega.z * cam_omega.z) * 57.2957795f;
          }
        }
        cam_prev_fwd = cam_view_fwd;
        cam_prev_ms = cam_now;
        if (work.cam_predict) {
          // Measured publish-to-paint time plus a couple of milliseconds for the
          // composition itself, plus whatever trim the owner dialled in.
          const float lag = static_cast<float>(
              std::min<uint32_t>(g_paint_lag_ms.load(std::memory_order_relaxed), 40u));
          cam_lead_ms = std::clamp(lag + 2.0f + work.cam_lead_bias_ms, 0.0f, 30.0f);
        }
      }
      // Turn the forward axis forward in time by the lead, then rebuild the basis
      // from it: this game's camera has no roll, so dropping roll costs nothing
      // and keeps right/up exactly perpendicular to the new forward.
      if (cam_lead_ms > 0.01f && cam_omega_dps > 0.5f) {
        const float t = cam_lead_ms / 1000.0f;
        const nzl::Vec3f turned{
            cam_omega.y * cam_view_fwd.z - cam_omega.z * cam_view_fwd.y,
            cam_omega.z * cam_view_fwd.x - cam_omega.x * cam_view_fwd.z,
            cam_omega.x * cam_view_fwd.y - cam_omega.y * cam_view_fwd.x};
        const nzl::Vec3f predicted{cam_view_fwd.x + turned.x * t,
                                   cam_view_fwd.y + turned.y * t,
                                   cam_view_fwd.z + turned.z * t};
        const float length = std::sqrt(predicted.x * predicted.x +
                                       predicted.y * predicted.y +
                                       predicted.z * predicted.z);
        if (std::isfinite(length) && length > 0.5f && length < 1.5f) {
          // basis_from_forward, not a hand-rolled cross product: the first
          // version multiplied right x fwd, which is straight DOWN, so while the
          // camera turned every box drew head-under-feet and the aim walked away
          // from the target. There is a test for this now.
          nzl::Vec3f lead_fwd{}, lead_right{}, lead_up{};
          if (nzl::basis_from_forward(predicted, lead_fwd, lead_right, lead_up)) {
            cam_view_fwd = lead_fwd; cam_view_right = lead_right; cam_view_up = lead_up;
          }
        }
      }
      work.cam_fwd = cam_view_fwd; work.cam_right = cam_view_right; work.radar_cam = cam_pos;
      {
        static ULONGLONG cam_log_last = 0;
        const ULONGLONG cam_log_now = GetTickCount64();
        if (work.diag_log && (!cam_log_last || cam_log_now - cam_log_last >= 2000)) {
          cam_log_last = cam_log_now;
          log_line("[cam] %s fov=%.1f%s sample=%s omega=%.0f deg/s lead=%.1f ms "
                   "(paint %.1f + bias %.1f) people=%zu\n",
                   work.basis_quat ? "quaternion" : "axes", static_cast<double>(cam_fov),
                   cam_fov_ok ? "" : " (setting)", cam_late_ok ? "late" : "early",
                   static_cast<double>(cam_omega_dps), static_cast<double>(cam_lead_ms),
                   static_cast<double>(g_paint_lag_ms.load(std::memory_order_relaxed)),
                   static_cast<double>(work.cam_lead_bias_ms), players.size());
        }
      }
      // ---- F9 freecam -------------------------------------------------------
      // A camera-only override: while it is on, the worker flies a free pose and
      // writes it into BattleCameraModel every tick, and the ESP projects from the
      // same pose so the boxes stay glued to the world. The game's own player input
      // is NOT suppressed (external tool), so WASD also walks the player - fly from
      // a standstill or use the arrow keys to look without moving. Whether the write
      // stands against the game's camera controller is unverified on the live build;
      // the [freecam] line reports the write success rate so a snap-back is visible.
      {
        const bool f9_down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        const bool camera_writable = nzl::plausible_ptr(chain.camera_model) &&
            off.cam_pos && off.cam_fwd && off.cam_right && off.cam_up;
        freecam.gated = !camera_writable;
        if (f9_down && !freecam.key_down) {
          if (!freecam.enabled && camera_writable) {
            freecam.enabled = true;
            freecam.camera = chain.camera_model;
            freecam.pos = cam_pos;
            freecam.yaw = std::atan2(cam_view_fwd.x, cam_view_fwd.z);
            freecam.pitch = std::asin(std::clamp(cam_view_fwd.y, -1.0f, 1.0f));
            freecam.last_ms = GetTickCount64();
            log_line("[freecam] ON pos=(%.2f,%.2f,%.2f) yaw=%.1f pitch=%.1f - WASD move, "
                     "arrows look, R/F up/down, Shift fast, Ctrl slow, F9 off\n",
                     static_cast<double>(freecam.pos.x), static_cast<double>(freecam.pos.y),
                     static_cast<double>(freecam.pos.z),
                     static_cast<double>(freecam.yaw * 57.29578f),
                     static_cast<double>(freecam.pitch * 57.29578f));
          } else if (freecam.enabled) {
            freecam.enabled = false;
            log_line("[freecam] OFF (writes ok=%llu fail=%llu) - game camera resumes\n",
                     static_cast<unsigned long long>(freecam.write_ok),
                     static_cast<unsigned long long>(freecam.write_fail));
          } else {
            log_line("[freecam] refused: camera object not resolved (chain.camera_model=0x%llX)\n",
                     static_cast<unsigned long long>(chain.camera_model));
          }
        }
        freecam.key_down = f9_down;
        // A new match hands out a new camera object; the old pose is meaningless.
        if (freecam.enabled && freecam.camera != chain.camera_model) {
          freecam.enabled = false;
          log_line("[freecam] dropped: camera object changed with the match\n");
        }
        if (freecam.enabled) {
          const ULONGLONG fc_now = GetTickCount64();
          float dt = freecam.last_ms ? static_cast<float>(fc_now - freecam.last_ms) / 1000.0f
                                     : 0.016f;
          dt = std::clamp(dt, 0.001f, 0.1f);
          freecam.last_ms = fc_now;
          HWND fc_fg = GetForegroundWindow(); DWORD fc_pid = 0;
          if (fc_fg) GetWindowThreadProcessId(fc_fg, &fc_pid);
          const bool control = fc_pid == pid && !work.menu;
          if (control) {
            float speed = 8.0f;
            if (GetAsyncKeyState(VK_SHIFT) & 0x8000) speed *= 4.0f;
            if (GetAsyncKeyState(VK_CONTROL) & 0x8000) speed *= 0.25f;
            const float cp = std::cos(freecam.pitch), sp = std::sin(freecam.pitch);
            const float cy = std::cos(freecam.yaw), sy = std::sin(freecam.yaw);
            const nzl::Vec3f f{sy * cp, sp, cy * cp};
            nzl::Vec3f ff{}, rr{}, uu{};
            if (nzl::basis_from_forward(f, ff, rr, uu)) {
              float mx = 0, my = 0, mz = 0;
              if (GetAsyncKeyState('W') & 0x8000) mz += 1;
              if (GetAsyncKeyState('S') & 0x8000) mz -= 1;
              if (GetAsyncKeyState('D') & 0x8000) mx += 1;
              if (GetAsyncKeyState('A') & 0x8000) mx -= 1;
              if (GetAsyncKeyState('R') & 0x8000) my += 1;
              if (GetAsyncKeyState('F') & 0x8000) my -= 1;
              freecam.pos.x += (rr.x * mx + uu.x * my + ff.x * mz) * speed * dt;
              freecam.pos.y += (rr.y * mx + uu.y * my + ff.y * mz) * speed * dt;
              freecam.pos.z += (rr.z * mx + uu.z * my + ff.z * mz) * speed * dt;
              const float look = 1.8f * dt;
              if (GetAsyncKeyState(VK_LEFT) & 0x8000) freecam.yaw -= look;
              if (GetAsyncKeyState(VK_RIGHT) & 0x8000) freecam.yaw += look;
              if (GetAsyncKeyState(VK_UP) & 0x8000) freecam.pitch += look;
              if (GetAsyncKeyState(VK_DOWN) & 0x8000) freecam.pitch -= look;
              freecam.pitch = std::clamp(freecam.pitch, -1.55f, 1.55f);
              freecam.pos.x = std::clamp(freecam.pos.x, -1.0e5f, 1.0e5f);
              freecam.pos.y = std::clamp(freecam.pos.y, -1.0e4f, 1.0e4f);
              freecam.pos.z = std::clamp(freecam.pos.z, -1.0e5f, 1.0e5f);
            }
          }
          const float cp = std::cos(freecam.pitch), sp = std::sin(freecam.pitch);
          const float cy = std::cos(freecam.yaw), sy = std::sin(freecam.yaw);
          const nzl::Vec3f f{sy * cp, sp, cy * cp};
          nzl::Vec3f ff{}, rr{}, uu{};
          if (nzl::basis_from_forward(f, ff, rr, uu)) {
            // Project the ESP from the flown pose, not the game's read-back.
            cam_pos = freecam.pos;
            cam_view_fwd = ff; cam_view_right = rr; cam_view_up = uu;
            work.cam_fwd = ff; work.cam_right = rr; work.radar_cam = freecam.pos;
            float quat[4];
            freecam_quat_from_basis(rr, uu, ff, quat);
            const uint64_t cam = chain.camera_model;
            bool ok = true;
            ok = NaWrite(pid, cam + off.cam_pos, 12, &freecam.pos) && ok;
            ok = NaWrite(pid, cam + off.cam_fwd, 12, &ff) && ok;
            ok = NaWrite(pid, cam + off.cam_right, 12, &rr) && ok;
            ok = NaWrite(pid, cam + off.cam_up, 12, &uu) && ok;
            if (off.cam_look_at_orientation)
              ok = NaWrite(pid, cam + off.cam_look_at_orientation, 16, quat) && ok;
            if (off.cam_orientation)
              ok = NaWrite(pid, cam + off.cam_orientation, 16, quat) && ok;
            if (ok) ++freecam.write_ok; else ++freecam.write_fail;
            static ULONGLONG fc_log_last = 0;
            if (work.diag_log && (!fc_log_last || fc_now - fc_log_last >= 2000)) {
              fc_log_last = fc_now;
              log_line("[freecam] pos=(%.2f,%.2f,%.2f) yaw=%.1f pitch=%.1f writes ok=%llu "
                       "fail=%llu%s\n",
                       static_cast<double>(freecam.pos.x), static_cast<double>(freecam.pos.y),
                       static_cast<double>(freecam.pos.z),
                       static_cast<double>(freecam.yaw * 57.29578f),
                       static_cast<double>(freecam.pitch * 57.29578f),
                       static_cast<unsigned long long>(freecam.write_ok),
                       static_cast<unsigned long long>(freecam.write_fail),
                       freecam.write_fail > freecam.write_ok ? " (writes failing)" : "");
            }
          }
        }
      }
      nzl::CameraView view;
      // The ray origin. eye_offset_m moves it along the view direction when the
      // camera object is not the point the picture is drawn from.
      nzl::Vec3f eye = cam_pos;
      if (work.eye_offset_m != 0.0f) {
        eye.x += cam_view_fwd.x * work.eye_offset_m;
        eye.y += cam_view_fwd.y * work.eye_offset_m;
        eye.z += cam_view_fwd.z * work.eye_offset_m;
      }
      view.pos = eye; view.fwd = cam_view_fwd; view.right = cam_view_right; view.up = cam_view_up;
      view.width = std::max(work.width, 1); view.height = std::max(work.height, 1);
      const bool fov_from_camera = work.auto_fov && cam_fov_ok;
      const float fov_source = fov_from_camera ? cam_fov : work.fov;
      const float fov_aspect = static_cast<float>(std::max(work.width, 1)) /
                               static_cast<float>(std::max(work.height, 1));
      // The single number at cam+0x58 (0.94..0.99 cot = 90..98 degrees) does not
      // say which axis it describes, and the three readings are visibly
      // different: they stretch the frame vertically by up to the aspect ratio
      // squared. Near the crosshair all three agree, which is why this survived
      // so long; the further a target is from the centre, the further the box
      // slides off the man - the 2026-11-29 report "боковым зрением не видит
      // нормально esp". F8 cycles the readings live, the log names the one in
      // force, and the mode is written to the ini so it survives a restart.
      //   0 = 0x58 is the VERTICAL field (original reading)
      //   1 = 0x58 is the HORIZONTAL field, vertical follows the aspect
      //   2 = both fields are 0x58 (square viewport, no aspect correction)
      const float tan_half = std::tan(fov_source * 0.5f * 0.01745329252f);
      const float safe_aspect = fov_aspect > 0.1f ? fov_aspect : 1.0f;
      switch (work.fov_mode) {
        case 1:
          view.proj_x = tan_half;
          view.proj_y = tan_half / safe_aspect;
          view.fov_deg = nzl::vertical_fov_from_horizontal(fov_source, safe_aspect);
          break;
        case 2:
          view.proj_x = tan_half;
          view.proj_y = tan_half;
          view.fov_deg = fov_source;
          break;
        default:
          view.proj_x = tan_half * safe_aspect;
          view.proj_y = tan_half;
          view.fov_deg = fov_source;
          break;
      }
      if (projection) { view.proj_x = projection->proj_x; view.proj_y = projection->proj_y; }
      // A larger scale must push points away from the centre, and nx is divided
      // by proj_x, so the multiplier goes into the denominator.
      if (work.proj_scale_x > 0.01f) view.proj_x /= work.proj_scale_x;
      if (work.proj_scale_y > 0.01f) view.proj_y /= work.proj_scale_y;
      work.render.clear();
      size_t culled_dead = 0, culled_self = 0, culled_distance = 0,
             culled_view = 0, culled_edge = 0;
      const AimTargetChoice& aim_choice =
          kAimTargets[std::clamp(work.aim_bone, 0, kAimTargetCount - 1)];
      for (auto& p : players) {
        (void)culled_dead;  // corpses are kept: they are drawn as loot bags
        // The third-person camera rides ~1.5 m behind and 2 m above the local
        // character, so the owner's own body sits ~3 m from the camera and used
        // to be drawn as a screen-filling box with a giant distance label.
        // 3 m: at 4 m somebody running past the local player crossed the
        // line every other frame and the box blinked.
        if (p.dist < 3.0f) { ++culled_self; continue; }
        if (p.dist > work.max_dist) { ++culled_distance; continue; }
        float fx, fy, fd, hx, hy, hd;
        const float feet_m = p.pos.y + std::clamp(work.foot_offset_m, -1.2f, 0.6f);
        // This body's cache entry, found before anything is projected: the box
        // and the aim point are measured from its rig, not from constants.
        const PlayerCacheEntry* body = nullptr;
        for (const auto& entry : player_cache.entries) {
          if (entry.character != p.addr) continue;
          body = &entry;
          break;
        }
        // Some views store their joints relative to the character instead of in
        // world space: when the anchor joint sits far from the body, the whole
        // cloud is shifted so the anchor lands on that player's head.
        nzl::Vec3f rig_offset{0, 0, 0};
        bool rig_is_local = false;
        if (body && !body->rig_world.empty() &&
            body->rig_world.size() <= static_cast<size_t>(kSkelMaxJoints)) {
          const size_t anchor =
              (body->rig_head >= 0 &&
               static_cast<size_t>(body->rig_head) < body->rig_world.size())
                  ? static_cast<size_t>(body->rig_head)
                  : 0;
          const nzl::Vec3f& anchor_world = body->rig_world[anchor];
          const float adx = anchor_world.x - p.pos.x;
          const float ady = anchor_world.y - p.pos.y;
          const float adz = anchor_world.z - p.pos.z;
          rig_is_local = std::sqrt(adx * adx + ady * ady + adz * adz) > 20.0f;
          if (rig_is_local) {
            const float head_target = feet_m + std::clamp(work.head_height_m, 1.2f, 3.4f);
            rig_offset = {p.pos.x - anchor_world.x, head_target - anchor_world.y,
                          p.pos.z - anchor_world.z};
          }
        }
        auto rig_point = [&](int16_t index, nzl::Vec3f& out) -> bool {
          if (!body || index < 0) return false;
          if (static_cast<size_t>(index) >= body->rig_world.size()) return false;
          const nzl::Vec3f& w = body->rig_world[static_cast<size_t>(index)];
          out = {w.x + rig_offset.x, w.y + rig_offset.y, w.z + rig_offset.z};
          return true;
        };
        // The height of this body: its own head joint when the rig resolved, the
        // rig's vertical span next, the menu constant last. The span is what made
        // the top of the box sit a head above a real player - 2.48 long units for
        // a body that is 2.0 - which is the "esp поднятие" the owner sees.
        float head_m = std::clamp(work.head_height_m, 1.2f, 3.4f);
        if (body) {
          const float span = body->rig_y_max - body->rig_y_min;
          if (body->rig_world.size() >= 20 && span > 1.2f && span < 3.4f) head_m = span;
        }
        {
          nzl::Vec3f head_world{};
          if (body && rig_point(body->rig_part[kPartHead], head_world)) {
            // +10 cm: the head joint is the neck pivot, the skull is above it.
            const float measured = head_world.y + 0.10f - feet_m;
            if (measured > 0.8f && measured < 3.0f) head_m = measured;
          }
        }
        // Behind the camera the projection returns false. Dropping the entity
        // there is what emptied the radar for anyone at the player's back and made
        // the ESP look "not loaded" right after a fast turn: it is kept in the
        // snapshot with on_screen = false and simply not drawn.
        const bool feet_ok = nzl::world_to_screen_loose(view, {p.pos.x, feet_m, p.pos.z}, fx, fy, fd);
        const bool head_ok = nzl::world_to_screen_loose(view, {p.pos.x, feet_m + head_m, p.pos.z}, hx, hy, hd);
        const bool projected = feet_ok && head_ok;
        if (!projected) ++culled_view;
        if (projected) {
          // A box is feet-to-head: for somebody close, one end is outside the
          // frame. Only drop the entity when both ends are far outside it.
          const float outside_margin = 1.6f;
          auto far_outside = [&](float sx, float sy) {
            return sx < -outside_margin * view.width || sx > (1.0f + outside_margin) * view.width ||
                   sy < -outside_margin * view.height || sy > (1.0f + outside_margin) * view.height;
          };
          if (far_outside(hx, hy) && far_outside(fx, fy)) { ++culled_edge; continue; }
          if (work.visible_only && (hx < 0 || hx > view.width || hy < 0 || hy > view.height)) {
            ++culled_edge; continue;
          }
        }
        RenderEnt e; e.hx = hx; e.hy = hy; e.fx = fx; e.fy = fy;
        e.on_screen = projected;
        e.hh = head_m;
        e.pos = p.pos; e.id = p.id; e.dist = p.dist; e.dead = p.dead; e.addr = p.addr;
        // Speed from the previous frame; a teleport (respawn, car entry) is
        // dropped rather than turned into a 200 m/s lead.
        {
          TrackEnt& tr = track_of(p.id);
          if (tr.t && now > tr.t) {
            const float dt = static_cast<float>(now - tr.t) / 1000.0f;
            if (dt > 0.004f && dt < 0.4f) {
              nzl::Vec3f v{(p.pos.x - tr.pos.x) / dt, (p.pos.y - tr.pos.y) / dt,
                           (p.pos.z - tr.pos.z) / dt};
              const float speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
              // 40 m/s, not 14: a car is faster than a sprint, and dropping its
              // velocity is what made the aim trail a moving car.
              if (speed > 0.05f && speed < 40.0f) {
                // Light smoothing: the first sample seeds the velocity at once
                // (fast startup), later samples blend so a single noisy frame
                // does not whip the lead around. A genuinely stopped or
                // teleported body clears it so the aim does not overshoot.
                if (tr.vel_t && now - tr.vel_t < 400) {
                  constexpr float a = 0.5f;
                  tr.vel = {tr.vel.x * (1.0f - a) + v.x * a,
                            tr.vel.y * (1.0f - a) + v.y * a,
                            tr.vel.z * (1.0f - a) + v.z * a};
                } else {
                  tr.vel = v;
                }
                tr.vel_t = now;
              } else {
                tr.vel = {};
                tr.vel_t = now;
              }
            }
          }
          tr.pos = p.pos;
          tr.t = now;
          // Carry the measured velocity forward for a short grace window so one
          // missed frame keeps the lead instead of snapping the reticle back.
          if (tr.vel_t && now - tr.vel_t < 200) e.vel = tr.vel;
        }
        for (const auto& cached : player_cache.entries) {
          if (cached.character != p.addr) continue;
          e.nickname = cached.nickname;
          e.nick_source = cached.nick_source;
          e.weapon = cached.weapon;
          e.skeleton_valid = cached.skeleton_valid;
          if (!cached.rig_world.empty() && cached.rig_world.size() <=
                                                static_cast<size_t>(kSkelMaxJoints)) {
            e.skel_count = static_cast<uint8_t>(cached.rig_world.size());
            // The joints of the view hierarchy are stored relative to the
            // character, not in world coordinates: the head bone of a body 60 m
            // away still sits near the origin of its own rig. Drawing them as
            // world points is why the skeleton looked "bugged" - the bones were
            // right, the place was wrong. When the anchor sits far from the body
            // the rig is local, and it is moved so that the head bone lands where
            // the head of that player is.
            const size_t anchor =
                (cached.rig_head >= 0 && static_cast<size_t>(cached.rig_head) <
                                             cached.rig_world.size())
                    ? static_cast<size_t>(cached.rig_head)
                    : 0;
            const nzl::Vec3f anchor_world = cached.rig_world[anchor];
            const float adx = anchor_world.x - p.pos.x;
            const float ady = anchor_world.y - p.pos.y;
            const float adz = anchor_world.z - p.pos.z;
            const float anchor_dist = std::sqrt(adx * adx + ady * ady + adz * adz);
            const bool rig_is_local = anchor_dist > 20.0f;
            nzl::Vec3f rig_offset{0, 0, 0};
            if (rig_is_local) {
              const float head_target =
                  p.pos.y + std::clamp(work.foot_offset_m, -1.2f, 0.6f) + head_m;
              rig_offset = {p.pos.x - anchor_world.x, head_target - anchor_world.y,
                            p.pos.z - anchor_world.z};
            }
            {
              static ULONGLONG last_rig_log = 0;
              if (!last_rig_log || now - last_rig_log >= 10000) {
                last_rig_log = now;
                int recognised = 0;
                for (int part = 0; part < kAimPartCount; ++part)
                  if (cached.rig_part[part] >= 0) ++recognised;
                log_line("[rig] #%d anchor=%zu/%zu dist=%.1f span=%.2f space=%s head=%d "
                         "parts=%d/%d\n",
                         p.id, anchor, cached.rig_world.size(),
                         static_cast<double>(anchor_dist),
                         static_cast<double>(cached.rig_y_max - cached.rig_y_min),
                         rig_is_local ? "local(offset applied)" : "world",
                         static_cast<int>(cached.rig_head), recognised, kAimPartCount);
              }
            }
            for (size_t j = 0; j < cached.rig_world.size(); ++j) {
              const nzl::Vec3f world{cached.rig_world[j].x + rig_offset.x,
                                     cached.rig_world[j].y + rig_offset.y,
                                     cached.rig_world[j].z + rig_offset.z};
              float sx = 0, sy = 0, depth = 0;
              if (!nzl::world_to_screen_loose(view, world, sx, sy, depth)) {
                e.skel_parent[j] = -1;
                continue;
              }
              e.skel_x[j] = sx;
              e.skel_y[j] = sy;
              // A joint closer than 6 cm to its parent is a finger or a prop:
              // drawn, 226 of those turn the skeleton into a hairball, so the
              // line (and the dot) is skipped while the joint still serves as a
              // parent for its own children.
              const int16_t parent_index = cached.rig_parent[j];
              bool short_link = false;
              if (parent_index >= 0 &&
                  static_cast<size_t>(parent_index) < cached.rig_world.size()) {
                const nzl::Vec3f& pw = cached.rig_world[static_cast<size_t>(parent_index)];
                const float dx = cached.rig_world[j].x - pw.x;
                const float dy = cached.rig_world[j].y - pw.y;
                const float dz = cached.rig_world[j].z - pw.z;
                short_link = dx * dx + dy * dy + dz * dz < 0.06f * 0.06f;
              }
              e.skel_parent[j] =
                  short_link ? -2
                             : static_cast<int16_t>(std::min<int>(parent_index,
                                                                  kSkelMaxJoints - 1));
            }
            // Every named part of this body, projected with the same camera as
            // the box. The aim menu picks from these, and the box measures
            // itself against the head and the feet.
            e.part_count = 0;
            for (int part = 0; part < kAimPartCount; ++part) {
              nzl::Vec3f world{};
              if (!body || !rig_point(body->rig_part[part], world)) continue;
              // Round 27: the owner's live report says the old +0.06 m lift put the
              // reticle on the skull tip / hair ("aim jumps up"). The head joint in
              // this rig already sits near the top of the skull, not at the neck
              // pivot the old comment assumed. The lift is now a live menu setting
              // (AIM -> Head lift, default +0.02 m) so the owner calibrates the hit
              // point in a match without a rebuild instead of trusting a guess.
              if (part == kPartHead)
                world.y += std::clamp(work.aim_head_lift_m, -0.10f, 0.20f);
              e.part_world[part] = world;
              float sx = 0, sy = 0, depth = 0;
              if (!nzl::world_to_screen_loose(view, world, sx, sy, depth)) continue;
              e.part_x[part] = sx;
              e.part_y[part] = sy;
              e.part_ok[part] = true;
              ++e.part_count;
            }
            // The three joints the rest of the overlay already knew about.
            for (int b = 0; b < 3; ++b) {
              const int part = b == 0 ? kPartHead : (b == 1 ? kPartChest : kPartPelvis);
              e.bone_ok[b] = e.part_ok[part];
              if (!e.bone_ok[b]) continue;
              e.bone_x[b] = e.part_x[part];
              e.bone_y[b] = e.part_y[part];
              e.bone_world[b] = e.part_world[part];
            }
            if (e.part_ok[kPartHead] && e.part_ok[kPartChest] && e.part_ok[kPartPelvis])
              e.bone_count = 3;
          }
          // The rig is re-read on a timer, and for a frame or two a body has no
          // joints at all. The aim point used to jump to the box fallback and
          // back on every such tick - that is the stutter the owner feels while
          // holding a target. The last good joints are kept for 600 ms and moved
          // with the body, so the reticle stays on the same bone.
          {
            struct PartLatch {
              nzl::Vec3f world[kAimPartCount]{};
              bool ok[kAimPartCount] = {};
              nzl::Vec3f body{};
              ULONGLONG at = 0;
            };
            static std::unordered_map<int, PartLatch> part_latches;
            if (part_latches.size() > 128) part_latches.clear();
            PartLatch& latch = part_latches[e.id];
            const ULONGLONG part_now = GetTickCount64();
            // A rig frame is only worth keeping when the joints are on this body:
            // a half-read hierarchy lands them all at the origin, and a latched
            // frame like that would keep projecting them for another 600 ms -
            // trading one visible bug for a worse one.
            // Round 5 lent the missing limbs of a thin frame from the latch, shifted
            // with the body. In the motel that made the figure worse, not better:
            // the body turns while the borrowed arm keeps its old angle, so the
            // skeleton came out bent and the aim - which follows the joints - chased
            // the bend. A thin frame is drawn thin again; only a frame with no
            // joints at all is restored from the latch, whole, below.
            bool believable = false;
            if (e.part_count >= 8) {
              believable = true;
              for (int part = 0; part < kAimPartCount && believable; ++part) {
                if (!e.part_ok[part]) continue;
                const float dx = e.part_world[part].x - e.pos.x;
                const float dy = e.part_world[part].y - e.pos.y;
                const float dz = e.part_world[part].z - e.pos.z;
                if (dx * dx + dz * dz > 9.0f || std::fabs(dy) > 3.0f) believable = false;
              }
            }
            if (believable) {
              for (int part = 0; part < kAimPartCount; ++part) {
                latch.ok[part] = e.part_ok[part];
                if (e.part_ok[part]) latch.world[part] = e.part_world[part];
              }
              latch.body = e.pos;
              latch.at = part_now;
            } else if (latch.at && part_now - latch.at <= 600) {
              const nzl::Vec3f shift{e.pos.x - latch.body.x, e.pos.y - latch.body.y,
                                     e.pos.z - latch.body.z};
              e.part_count = 0;
              for (int part = 0; part < kAimPartCount; ++part) {
                if (!latch.ok[part]) continue;
                const nzl::Vec3f world{latch.world[part].x + shift.x,
                                       latch.world[part].y + shift.y,
                                       latch.world[part].z + shift.z};
                float sx = 0, sy = 0, depth = 0;
                if (!nzl::world_to_screen_loose(view, world, sx, sy, depth)) continue;
                e.part_world[part] = world;
                e.part_x[part] = sx;
                e.part_y[part] = sy;
                e.part_ok[part] = true;
                ++e.part_count;
              }
            }
          }
          // The three joints the rest of the overlay knows about follow the
          // latched parts as well, so a frame restored from the latch still has
          // a head, a chest and a pelvis to aim at.
          if (e.part_count >= 6) {
            for (int b = 0; b < 3; ++b) {
              const int part = b == 0 ? kPartHead : (b == 1 ? kPartChest : kPartPelvis);
              e.bone_ok[b] = e.part_ok[part];
              if (!e.bone_ok[b]) continue;
              e.bone_x[b] = e.part_x[part];
              e.bone_y[b] = e.part_y[part];
              e.bone_world[b] = e.part_world[part];
            }
            if (e.part_ok[kPartHead] && e.part_ok[kPartChest] && e.part_ok[kPartPelvis])
              e.bone_count = 3;
          }
          // Is this body's rig trustworthy enough to drive the box and the aim?
          // Two tests, both geometry, neither depends on the box (so the box can
          // depend on this): the spine is ordered head-above-chest-above-pelvis on
          // screen, and every resolved part sits on this body, not at the origin
          // of a half-read hierarchy. This replaces the old `box_measured` gate,
          // which was always false and so forced the aim onto box fractions even
          // when real bones were available - the "scattered points" the owner saw.
          const bool rig_ordered =
              e.part_ok[kPartHead] && e.part_ok[kPartChest] && e.part_ok[kPartPelvis] &&
              e.part_y[kPartHead] < e.part_y[kPartChest] &&
              e.part_y[kPartChest] < e.part_y[kPartPelvis];
          // Four resolved parts are enough: the spine (head/neck/chest/pelvis) is
          // what the default Head aim and the box top need, and it is walked from
          // the game's own head index, not guessed from joint order. Limbs are a
          // bonus, not a requirement.
          bool rig_near_body = e.part_count >= 4;
          for (int part = 0; part < kAimPartCount && rig_near_body; ++part) {
            if (!e.part_ok[part]) continue;
            const float dx = e.part_world[part].x - e.pos.x;
            const float dy = e.part_world[part].y - e.pos.y;
            const float dz = e.part_world[part].z - e.pos.z;
            if (dx * dx + dz * dz > 9.0f || std::fabs(dy) > 3.5f) rig_near_body = false;
          }
          const bool rig_trustworthy = rig_ordered && rig_near_body;
          // The box, measured instead of assumed: top is the head joint, bottom
          // is the lower of the two feet. This is what keeps a frame off the air
          // above a crouching, seated or prone body.
          {
            float top_y = e.hy, bottom_y = e.fy;
            bool measured = false;
            if (e.part_ok[kPartHead]) {
              top_y = std::min(top_y, e.part_y[kPartHead]);
              measured = true;
            }
            float foot_y = -1.0e9f;
            for (int side = kPartFootL; side <= kPartFootR; ++side) {
              if (!e.part_ok[side]) continue;
              foot_y = std::max(foot_y, e.part_y[side]);
              measured = true;
            }
            if (foot_y > -1.0e8f) bottom_y = std::max(bottom_y, foot_y);
            // "ESP flies up into the sky" is a measured box built from one wrong
            // joint: the top came from whatever the part map called the head, and a
            // stray joint above the character took the whole frame with it. The
            // measured span is now checked against the height a 1.8 m body must have
            // at this distance (focal * 1.8 / dist). A span more than 2.2x or less
            // than 0.35x that, or a top above the top of the screen, is rejected and
            // the constant column is drawn instead - never right about a crouch, but
            // never in the sky either.
            const float focal_px =
                view.proj_y > 1.0e-4f ? (static_cast<float>(view.height) * 0.5f) / view.proj_y : 0.0f;
            const float expected_h =
                focal_px > 1.0f ? focal_px * 1.8f / std::max(e.dist, 0.5f) : 0.0f;
            const float span = bottom_y - top_y;
            const bool span_ok =
                expected_h <= 1.0f || (span <= expected_h * 2.2f && span >= expected_h * 0.35f);
            const bool top_ok = top_y > -0.35f * static_cast<float>(view.height);
            const bool plausible = measured && span > 2.0f && span_ok && top_ok;
            if (measured && !plausible) ++g_box_rejects;
            // A measured box is used only when the rig passed the trust test above
            // AND the span is a human height at this distance. That is what lets the
            // frame sit on a crouching or seated body instead of a standing column.
            // Round 9 saw the frame jump between the two geometries because the
            // verdict flipped every pass; a per-body latch now holds the decision
            // for 400 ms, so a single thin frame cannot swap the box back and forth.
            struct BoxLatch { bool measured = false; ULONGLONG at = 0; };
            static std::unordered_map<int, BoxLatch> box_latches;
            if (box_latches.size() > 128) box_latches.clear();
            BoxLatch& bl = box_latches[e.id];
            const ULONGLONG box_now = GetTickCount64();
            const bool want_measured = rig_trustworthy && plausible;
            if (want_measured) {
              bl.measured = true; bl.at = box_now;
            } else if (bl.measured && box_now - bl.at <= 400) {
              // Hold the measured decision briefly, but only while this frame still
              // has a plausible measured span to draw - stale screen coords are not
              // reused, so a bad frame falls back to the column for that frame.
              if (!plausible) bl.measured = false;
            } else {
              bl.measured = false;
            }
            if (bl.measured && plausible) {
              e.top_y = top_y;
              e.bottom_y = bottom_y;
              e.box_measured = true;
            } else {
              e.top_y = std::min(e.hy, e.fy);
              e.bottom_y = std::max(e.hy, e.fy);
              e.box_measured = false;
            }
          }
          // Three box fractions, filled only for a body whose hierarchy never
          // resolved. The side component of all three is zero, so this needs no
          // camera axis - it is a plain point above the feet.
          // Two things the owner asked for by name: "aim is late when the man is
          // moving or in a car" and "aim sometimes jumps up".
          //   - the box points are projected at the position the body will have in
          //     aim_lead_ms, using the tracked velocity;
          //   - the aim height is capped at 1.90 m even though the frame is 2.02 m
          //     tall, because 2.02 is the top of the skull: aiming there put the
          //     reticle on the hair and read as the crosshair jumping upwards.
          const float lead_s = std::clamp(work.aim_lead_ms, 0.0f, 250.0f) / 1000.0f;
          // Posture, for the no-rig fallback only. A seated or crouching body whose
          // hierarchy never resolved still gets a standing-height column otherwise,
          // so the aim pulled above it. When the head joint DID resolve, e.hh already
          // carries the real (shorter) height and no factor is applied - doubling it
          // would aim at the knees. Uncalibrated fractions; the real-bone path above
          // is the accurate one and needs no guess.
          float posture = 1.0f;
          if (!e.part_ok[kPartHead]) {
            if (e.in_vehicle) posture = 0.62f;
            else if (e.crouching) posture = 0.66f;
          }
          const float aim_h = std::min(std::clamp(e.hh, 1.0f, 3.4f), 1.90f) * posture;
          e.point_count = 0;
          for (const AimBodyPoint& body_point : kAimBodyPoints) {
            const nzl::Vec3f fallback{e.pos.x + e.vel.x * lead_s,
                                      feet_m + aim_h * body_point.up,
                                      e.pos.z + e.vel.z * lead_s};
            float sx = 0, sy = 0, depth = 0;
            if (!nzl::world_to_screen_loose(view, fallback, sx, sy, depth)) continue;
            e.point_x[e.point_count] = sx;
            e.point_y[e.point_count] = sy;
            ++e.point_count;
          }
          // Which joint the aim holds: the chosen entry of the menu, or the
          // nearer of its two sides. Locked target first, so a held trigger does
          // not slide from the chest to an elbow.
          {
            const float cross_x = view.width * 0.5f, cross_y = view.height * 0.5f;
            // "The terrible skeleton breaks the aim" is literal: the reticle chases
            // the picked joint, so one garbage rig frame throws the joint across the
            // body and the crosshair follows it. The aim refuses a rig it cannot
            // trust and goes for the box instead. The trust verdict is computed once
            // above (ordered spine + parts on the body) and shared with the box, so
            // the two can never disagree. It no longer requires box_measured: that
            // was always false and forced every aim onto box fractions, which is the
            // "много точек по скелету" the owner reported. Real bones follow a crouch
            // and a seated pose; a fraction of a standing box does not.
            const bool rig_solid = rig_trustworthy;
            e.rig_solid = rig_solid;
            // Horizontal bounds for the part gate. e.lx / e.rx are only filled by
            // the shoulder pass AFTER the render loop, so reading them here tested
            // every joint against x in [-8,8] and rejected the whole rig. Compute
            // the bounds from the projected shoulders now, head-centred fallback.
            float aim_box_l, aim_box_r;
            if (e.part_ok[kPartShoulderL] && e.part_ok[kPartShoulderR]) {
              aim_box_l = std::min(e.part_x[kPartShoulderL], e.part_x[kPartShoulderR]);
              aim_box_r = std::max(e.part_x[kPartShoulderL], e.part_x[kPartShoulderR]);
            } else {
              const float half = std::max(e.bottom_y - e.top_y, 8.0f) * 0.25f;
              aim_box_l = e.hx - half; aim_box_r = e.hx + half;
            }
            const float box_w = std::max(aim_box_r - aim_box_l, 1.0f);
            // A joint outside the box the same rig produced is garbage even when the
            // rig looks solid, so every part has to land inside it to be aimable.
            const auto inside_box = [&](float x, float y) {
              const float mx = box_w * 0.3f + 8.0f;
              const float my = std::max(e.bottom_y - e.top_y, 1.0f) * 0.2f + 8.0f;
              return x >= aim_box_l - mx && x <= aim_box_r + mx && y >= e.top_y - my &&
                     y <= e.bottom_y + my;
            };
            int picked = -1;
            float best_d2 = 1.0e18f;
            if (rig_solid && aim_state.target == e.id && aim_state.point >= 0 &&
                aim_state.point < kAimPartCount && e.part_ok[aim_state.point] &&
                inside_box(e.part_x[aim_state.point], e.part_y[aim_state.point])) {
              picked = aim_state.point;
            } else if (aim_state.target == e.id && aim_state.point >= kBoxPoint &&
                       aim_state.point < kBoxPoint + static_cast<int>(e.point_count)) {
              // A held lock on a body without a rig keeps its box point too.
              picked = aim_state.point;
            } else if (rig_solid) {
              for (int k = 0; k < aim_choice.count; ++k) {
                const int part = aim_choice.parts[k];
                if (part < 0 || part >= kAimPartCount || !e.part_ok[part]) continue;
                if (!inside_box(e.part_x[part], e.part_y[part])) continue;
                const float dx = e.part_x[part] - cross_x, dy = e.part_y[part] - cross_y;
                const float d2 = dx * dx + dy * dy;
                if (d2 >= best_d2) continue;
                best_d2 = d2;
                picked = part;
              }
              // Two hands a few pixels apart would otherwise trade places on
              // alternate frames, which reads as the reticle shivering. The part
              // taken last frame keeps its place until the other side is clearly
              // closer.
              static std::unordered_map<int, int> last_part_of;
              if (last_part_of.size() > 128) last_part_of.clear();
              const auto remembered = last_part_of.find(e.id);
              if (remembered != last_part_of.end() && remembered->second >= 0) {
                const int previous = remembered->second;
                bool in_group = false;
                for (int k = 0; k < aim_choice.count; ++k)
                  if (aim_choice.parts[k] == previous) in_group = true;
                if (in_group && previous < kAimPartCount && e.part_ok[previous]) {
                  const float dx = e.part_x[previous] - cross_x;
                  const float dy = e.part_y[previous] - cross_y;
                  const float previous_d2 = dx * dx + dy * dy;
                  // 1.5x plus ten pixels: at ninety metres the head, the chest
                  // and the pelvis are twenty to thirty pixels apart, and a one
                  // pixel flicker in the projection was enough to pass the old
                  // 1.35x + 4 px margin and move the reticle a whole body segment.
                  if (previous_d2 <= best_d2 * 2.25f + 100.0f) {
                    picked = previous;
                    best_d2 = previous_d2;
                  }
                }
              }
              last_part_of[e.id] = picked;
            }
            if (picked < 0 && e.point_count > 0) {
              // No rig: fall back to the box fractions, but honour the point the
              // menu selected. The old code grabbed whichever of head/chest/pelvis
              // was nearest the crosshair regardless of the setting - that is the
              // "расбросанно много точек" hop between three heights. One chosen
              // height now; only "Nearest" still picks between head and chest.
              int prefer = -1;
              const int primary = aim_choice.parts[0];
              if (primary == kPartHead || primary == kPartNeck) prefer = 0;
              else if (primary == kPartPelvis || primary == kPartKneeL ||
                       primary == kPartFootL) prefer = 2;
              else if (primary >= 0) prefer = 1;  // chest and the arm points
              const bool nearest_choice = aim_choice.count == 2 &&
                  aim_choice.parts[0] == kPartHead && aim_choice.parts[1] == kPartChest;
              if (nearest_choice) prefer = -1;
              if (prefer >= 0 && prefer < static_cast<int>(e.point_count)) {
                picked = kBoxPoint + prefer;
              } else {
                for (uint8_t i = 0; i < e.point_count; ++i) {
                  const float dx = e.point_x[i] - cross_x, dy = e.point_y[i] - cross_y;
                  const float d2 = dx * dx + dy * dy;
                  if (d2 >= best_d2) continue;
                  best_d2 = d2;
                  picked = kBoxPoint + static_cast<int>(i);
                }
              }
            }
            e.point_pick = static_cast<int8_t>(picked);
            if (picked >= 0 && picked < kAimPartCount) {
              e.ax = e.part_x[picked];
              e.ay = e.part_y[picked];
            } else if (picked >= kBoxPoint) {
              e.ax = e.point_x[picked - kBoxPoint];
              e.ay = e.point_y[picked - kBoxPoint];
            } else {
              e.ax = e.hx;
              e.ay = e.hy + 4.0f;
            }
          }
          e.role_desc = cached.role_desc;
          e.role_raw = cached.role_raw;
          e.crouching = cached.crouching;
          e.friend_of_mine = is_friend(work, cached.nickname, e.id) ||
                             teammates.count(e.id) != 0;
          if (e.role < 0 && cached.role >= 0) e.role = cached.role;
          break;
        }
        // -1 / -2 mean "this read failed", not "no such player". Copying them
        // over what the cache had already established is what made a box change
        // colour from frame to frame: the role was known, one unlucky read
        // replaced it with -2, and the box went purple and back.
        if (p.hp >= 0) e.hp = p.hp;
        if (p.maxhp > 0) e.maxhp = p.maxhp;
        if (p.role >= 0) e.role = p.role;
        e.armor = p.armor;
        e.in_vehicle = p.in_vehicle;
        work.render.push_back(e);
      }
      if (work.show_cars) {
        // Cars move, but do not need a full dictionary walk at render rate.
        if (!last_car_refresh || now - last_car_refresh >= 250) {
          enter_phase("cars");
          work.cars = snapshot_cars(work, cpos);
          last_car_refresh = now;
        }
        for (auto& car : work.cars) {
          float dx = car.pos.x - cpos.x, dy = car.pos.y - cpos.y, dz = car.pos.z - cpos.z;
          car.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
          float depth = 0;
          const bool car_ok = nzl::world_to_screen_loose(view, car.pos, car.sx, car.sy, depth);
          car.behind = !car_ok;
          // Round 27: world_to_screen_loose intentionally keeps off-screen points
          // (player boxes need feet/head outside the frame), but a car marker has
          // a single anchor: an item 90 deg to the side projects to x=4083 and was
          // drawn far outside the window. Cull anything whose anchor is not on the
          // screen, with a small margin so edge markers and their label survive.
          const bool car_on_screen =
              car_ok && car.sx >= -24.0f && car.sx <= view.width + 24.0f &&
              car.sy >= -24.0f && car.sy <= view.height + 24.0f;
          car.on = car.dist <= work.loot_range_m && car_on_screen;
        }
      } else { work.cars.clear(); last_car_refresh = 0; }
      if (work.show_loot) {
        // Loot is mostly static; refresh the collection once per second and
        // reproject its cached positions every player frame.
        // Loot and structures do not move, and their positions are cached by
        // address for five seconds, so these lanes only re-walk the dictionaries.
        if (!last_loot_refresh || now - last_loot_refresh >= 2000) {
          enter_phase("loot");
          bool partial = false;
          const ULONGLONG pass_start = GetTickCount64();
          work.snapshot_deadline = pass_start + 8;
          auto fresh = snapshot_loot(work, cpos, &partial);
          work.snapshot_deadline = 0;
          if (partial) merge_snapshot(work.loot, fresh); else work.loot.swap(fresh);
          note_snapshot_pass("loot", partial, GetTickCount64() - pass_start);
          // Does the name reader work at all? The owner asked where the item
          // names went, and the answer is either "the objects carry no id string
          // where we look" or "the id is there and the scan misses it".
          {
            static ULONGLONG last_loot_diag = 0;
            static uint32_t named = 0, total = 0, per_kind[4] = {0, 0, 0, 0};
            static uint32_t per_rarity[7] = {0, 0, 0, 0, 0, 0, 0};
            static char sample[3][24] = {{0}, {0}, {0}};
            uint32_t seen_now = 0;
            for (const auto& loot : work.loot) {
              ++total;
              ++per_kind[loot.kind < 4 ? loot.kind : 0];
              ++seen_now;
              ++per_rarity[loot.rarity <= 6 ? loot.rarity : 0];
              if (!loot.name[0]) continue;
              ++named;
              if (!sample[0][0]) std::snprintf(sample[0], sizeof(sample[0]), "%s", loot.name);
              else if (!sample[1][0]) std::snprintf(sample[1], sizeof(sample[1]), "%s", loot.name);
              else if (!sample[2][0]) std::snprintf(sample[2], sizeof(sample[2]), "%s", loot.name);
            }
            (void)seen_now;
            if (!last_loot_diag || now - last_loot_diag >= 10000) {
              last_loot_diag = now;
              log_line("[loot] %u objects, %u named (%.0f%%), kinds 0/1/2/3 = %u/%u/%u/%u, "
                       "rarity 0..6 = %u/%u/%u/%u/%u/%u/%u, names: \"%s\" \"%s\" \"%s\"\n",
                       total, named, total ? 100.0 * named / total : 0.0, per_kind[0],
                       per_kind[1], per_kind[2], per_kind[3], per_rarity[0], per_rarity[1],
                       per_rarity[2], per_rarity[3], per_rarity[4], per_rarity[5],
                       per_rarity[6], sample[0], sample[1], sample[2]);
              named = total = 0;
              per_kind[0] = per_kind[1] = per_kind[2] = per_kind[3] = 0;
              for (uint32_t& count : per_rarity) count = 0;
              sample[0][0] = sample[1][0] = sample[2][0] = 0;
            }
          }
          // A pass cut short by the budget resumes shortly instead of waiting for
          // the next full interval: the work moves forward in 8 ms slices, and the
          // picture never stops.
          last_loot_refresh = partial ? now - 2000 + 150 : now;
          // Once per session: the real contents of a few loot objects.
          {
            static bool dumped = false;
            if (!dumped && !work.loot.empty()) {
              dumped = true;
              // Three with a name and three without: the named ones already print
              // "ARMOR", so the interesting layout is the one that yields nothing.
              size_t named = 0, unnamed = 0;
              for (const auto& loot : work.loot) {
                if (!loot.addr) continue;
                if (loot.name[0]) {
                  if (named >= 1) continue;
                  ++named;
                } else {
                  if (unnamed >= 2) continue;
                  ++unnamed;
                }
                dump_loot_object(work, loot.addr);
              }
            }
          }
        }
        for (auto& loot : work.loot) {
          float dx = loot.pos.x - cpos.x, dy = loot.pos.y - cpos.y, dz = loot.pos.z - cpos.z;
          loot.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
          float depth = 0;
          const bool loot_ok = nzl::world_to_screen_loose(view, loot.pos, loot.sx, loot.sy, depth);
          loot.behind = !loot_ok;
          // Same on-screen cull as cars: a ground item off to the side projects
          // far outside the frame and must not be drawn (or counted against the
          // 64-marker cap) just because it is within range.
          const bool loot_on_screen =
              loot_ok && loot.sx >= -24.0f && loot.sx <= view.width + 24.0f &&
              loot.sy >= -24.0f && loot.sy <= view.height + 24.0f;
          loot.on = loot.dist <= work.loot_range_m && loot_on_screen;
        }
      } else { work.loot.clear(); last_loot_refresh = 0; }
      if (work.show_npcs) {
        // NPCs stand still; a two-second walk keeps the driver quiet.
        if (!last_npc_refresh || now - last_npc_refresh >= 2000) {
          enter_phase("npcs");
          bool partial = false;
          const ULONGLONG pass_start = GetTickCount64();
          work.snapshot_deadline = pass_start + 8;
          auto fresh = snapshot_npcs(work, cpos, &partial);
          work.snapshot_deadline = 0;
          if (partial) merge_snapshot(work.npcs, fresh); else work.npcs.swap(fresh);
          note_snapshot_pass("npcs", partial, GetTickCount64() - pass_start);
          last_npc_refresh = partial ? now - 2000 + 150 : now;
        }
        for (auto& npc : work.npcs) {
          const float dx = npc.pos.x - cpos.x, dy = npc.pos.y - cpos.y, dz = npc.pos.z - cpos.z;
          npc.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
          float depth = 0;
          const bool ok = nzl::world_to_screen_loose(view, npc.pos, npc.hx, npc.hy, depth);
          npc.on_screen = ok;
          if (!ok) continue;
          nzl::Vec3f top{npc.pos.x, npc.pos.y + 1.8f, npc.pos.z};
          float fx = 0, fy = 0, fdepth = 0;
          npc.box_valid = nzl::world_to_screen_loose(view, top, fx, fy, fdepth);
          npc.fx = fx;
          npc.fy = fy;
        }
      } else { work.npcs.clear(); last_npc_refresh = 0; }
      if (work.show_buildings || work.show_security || work.show_loot) {
        // Houses do not move; two seconds is plenty and keeps the driver idle.
        if (!last_struct_refresh || now - last_struct_refresh >= 3000) {
          enter_phase("structs");
          bool partial = false;
          const ULONGLONG pass_start = GetTickCount64();
          work.snapshot_deadline = pass_start + 8;
          auto fresh = snapshot_structures(work, cpos, &partial);
          work.snapshot_deadline = 0;
          if (partial) merge_snapshot(work.structures, fresh);
          else work.structures.swap(fresh);
          note_snapshot_pass("structs", partial, GetTickCount64() - pass_start);
          last_struct_refresh = partial ? now - 3000 + 150 : now;
        }
        for (auto& structure : work.structures) {
          const float dx = structure.pos.x - cpos.x;
          const float dy = structure.pos.y - cpos.y;
          const float dz = structure.pos.z - cpos.z;
          structure.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
          float depth = 0;
          const bool ok = nzl::world_to_screen_loose(view, structure.pos, structure.sx,
                                                     structure.sy, depth);
          structure.behind = !ok;
          structure.on = structure.dist <= work.loot_range_m;
        }
      } else {
        work.structures.clear();
        last_struct_refresh = 0;
      }
      // Self, two ways. The camera pointer is identity and wins when it resolves;
      // the closest-body rule is the fallback for the frames where the camera
      // model has not been read yet. Either way the flag means "this is me" and
      // the box, the aim and the radar marker all respect it.
      {
        static uint64_t self_addr = 0;
        static int32_t self_id = -1;
        static uint32_t self_field = 0;
        static ULONGLONG self_checked = 0;
        bool known = false;
        for (const auto& e : work.render)
          if ((self_addr && e.addr == self_addr) || (self_id >= 0 && e.id == self_id)) {
            known = true;
            break;
          }
        if (!known && (!self_checked || now - self_checked >= 2000)) {
          self_checked = now;
          // Documented path first: it is identity, so it still resolves when the
          // owner is sitting in a car, which the camera heuristic never managed.
          const SelfPlayer me = read_self_player(work);
          if (me.ok) {
            self_id = me.id;
            if (me.character) self_addr = me.character;
            log_line("[self] PlayerEntityModel id=%d character=0x%llX public=%lld\n", me.id,
                     static_cast<unsigned long long>(me.character),
                     static_cast<long long>(me.public_id));
          }
          if (!me.ok) {
            uint32_t field = 0;
            const uint64_t found = self_from_camera(work, players, field);
            if (found) {
              self_addr = found;
              self_field = field;
              log_line("[self] fallback camera+0x%X holds own character 0x%llX\n", self_field,
                       static_cast<unsigned long long>(found));
            }
          }
        }
        bool marked = false;
        if (self_addr || self_id >= 0) {
          for (auto& e : work.render) {
            if (e.addr != self_addr && !(self_id >= 0 && e.id == self_id)) continue;
            e.self_player = true;
            marked = true;
            break;
          }
        }
        // Self is identity, never proximity. The old rule marked the closest
        // body within six metres as "me" whenever the identity path had not
        // resolved, and the 2026-11-29 log shows it plainly: the player standing
        // next to the owner ("tour de grillbar", 3.2 m) was tagged self=1 and his
        // box vanished exactly when the owner walked up to him. If identity is
        // unknown nobody is self: a stray box on our own body is cosmetic, a
        // missing box on somebody else is not.
        if (!marked && !known) {
          static ULONGLONG self_warn = 0;
          if (!self_warn || now - self_warn >= 10000) {
            self_warn = now;
            log_line("[self] identity not resolved this pass; no entity marked as self\n");
          }
        }
        // The lobby list the panel and the radar draw from: every replicated
        // body plus every name the slot dictionary knows, sorted by distance.
        work.lobby = build_lobby(work, player_cache, players, self_id, self_addr);
        work.lobby_slots = static_cast<int>(player_cache.lobby_slots.size());
        {
          static ULONGLONG last_lobby_log = 0;
          if (!last_lobby_log || now - last_lobby_log >= 15000) {
            last_lobby_log = now;
            size_t positioned = 0, named = 0, roles = 0, weapons = 0, armors = 0;
            for (const auto& row : work.lobby) {
              if (row.positioned) ++positioned;
              if (!row.nickname.empty()) ++named;
              if (row.role >= 0) ++roles;
              if (!row.weapon.empty()) ++weapons;
              if (row.armor) ++armors;
            }
            // Which profile features are live. A silent "the scan never ran"
            // is what hid the weapon and role-name passes for a whole round.
            log_line("[gates] nickname=%d class_name=0x%X primitive_value=0x%X "
                     "item_in_hands=0x%X weapon_model=0x%X skeleton=%d cars=%d\n",
                     work.off.nickname_offsets_configured ? 1 : 0,
                     work.off.il2cpp_class_name, work.off.primitive_value,
                     static_cast<unsigned>(kItemInHandsOffset),
                     static_cast<unsigned>(kWeaponModelOffset),
                     work.off.skeleton_offsets_configured ? 1 : 0,
                     work.off.cars_profile_supported ? 1 : 0);
            log_line("[lobby] slots=%d rows=%zu positioned=%zu named=%zu role=%zu "
                     "weapon=%zu armor=%zu\n",
                     work.lobby_slots, work.lobby.size(), positioned, named, roles,
                     weapons, armors);
            // Money lives behind BattleEntitiesModel+0xC0 (DirtyCashModel, named
            // in two separate graphs of probe run 32). That class is not in the
            // dump we have, so this prints the pointer and the first words of the
            // object as low/high int pairs: the next report then says whether it
            // holds a plain int, a dictionary, or per-entity entries, the same way
            // the camera quaternion was pinned down.
            if (nzl::plausible_ptr(work.chain.battle_entities)) {
              const auto cash_model = work.mem->ptr(work.chain.battle_entities + 0xC0);
              if (cash_model && nzl::plausible_ptr(*cash_model)) {
                uint64_t words[8]{};
                if (work.mem->read(*cash_model + 0x10, words, sizeof(words))) {
                  std::string dump;
                  for (uint64_t word : words) {
                    int32_t low = 0, high = 0;
                    std::memcpy(&low, &word, sizeof(low));
                    std::memcpy(&high, reinterpret_cast<const char*>(&word) + 4, sizeof(high));
                    char piece[28];
                    std::snprintf(piece, sizeof(piece), " %d/%d", low, high);
                    if (dump.size() + std::strlen(piece) > 140) break;
                    dump += piece;
                  }
                  log_line("[cash] model=0x%llX dwords:%s\n",
                           static_cast<unsigned long long>(*cash_model), dump.c_str());
                }
              }
            }
            // Who is who, straight from the two dictionaries. This is the answer
            // to "names are not the right ones": either the slot id does not
            // match the body id, or the body never found its slot and is showing
            // a name from a model scan.
            char own_clan[16]{};
            for (size_t i = 0; i < player_cache.own_clan.size() && i < 15; ++i) {
              const wchar_t ch = player_cache.own_clan[i];
              own_clan[i] = ch < 128 ? static_cast<char>(ch) : '?';
            }
            log_line("[names] own id=%d clan=\"%s\" mates=%zu\n", self_id, own_clan,
                     player_cache.teammates.size());
            int row_index = 0;
            for (const auto& row : player_cache.lobby_slots) {
              if (row_index >= 24) break;
              char nick[40]{}, clan[16]{};
              for (size_t i = 0; i < row.nickname.size() && i < 39; ++i)
                nick[i] = row.nickname[i] < 128 ? static_cast<char>(row.nickname[i]) : '?';
              for (size_t i = 0; i < row.clan.size() && i < 15; ++i)
                clan[i] = row.clan[i] < 128 ? static_cast<char>(row.clan[i]) : '?';
              log_line("[names] slot id=%d nick=\"%s\" clan=\"%s\" mate=%d\n", row.id,
                       nick, clan,
                       player_cache.teammates.count(row.id) != 0 ? 1 : 0);
              ++row_index;
            }
            // Health, weapon and role: what the ESP reads for each body, so a
            // missing HP or a blank weapon shows its cause instead of its effect.
            for (const auto& e : player_cache.entries) {
              char weapon[28]{};
              for (size_t i = 0; i < e.weapon.size() && i < 27; ++i)
                weapon[i] = e.weapon[i] < 128 ? static_cast<char>(e.weapon[i]) : '?';
              // Both item routes side by side: the replicated wrapper the ESP
              // reads (item) and the model chain the game itself uses (equip /
              // gdesc). "item=0x0 equip=0x.. gdesc=0x0" means the hands are empty;
              // "item=0x0" with a valid gdesc means the replicated offset is wrong.
              const ItemChain gear = item_chain_of(work, e.character);
              log_line("[core] id=%d char=0x%llX role=%d(\"%s\") slot=0x%llX item=0x%llX "
                       "shot=0x%llX \"%s\" equip=0x%llX gwrap=0x%llX gdesc=0x%llX "
                       "hp=%d/%d dead=%d armor=%d veh=%d\n",
                       e.id, static_cast<unsigned long long>(e.character), e.role,
                       e.role_name, static_cast<unsigned long long>(e.role_desc),
                       static_cast<unsigned long long>(e.item_desc),
                       static_cast<unsigned long long>(e.shot_desc), weapon,
                       static_cast<unsigned long long>(gear.equip),
                       static_cast<unsigned long long>(gear.wrapper),
                       static_cast<unsigned long long>(gear.description),
                       e.hp, e.maxhp,
                       e.dead ? 1 : 0, e.armor ? 1 : 0, e.in_vehicle ? 1 : 0);
            }
          }
        }
      }
      // F6: cycle the field-of-view reading (vertical / horizontal / square).
      // One key, one look: whichever mode puts the boxes on the bodies is the
      // right one, and it is saved to the ini so the next launch keeps it.
      // (F8 was taken: it clears the friend list.)
      static bool fov_key_down = false;
      const bool f6_down = (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
      if (f6_down && !fov_key_down) {
        // `work` is a per-frame copy of the context (copy_config() rebuilds it at
        // the top of every frame), so changing it here changed nothing: the mode
        // fell back before the next frame drew anything, and the 2026-11-29 log
        // shows sixteen presses all reporting "mode=2" for that reason. The
        // context is the thing that persists.
        const int next_mode = (work.fov_mode + 1) % 3;
        {
          std::lock_guard<std::mutex> lock(g_state_mutex);
          ui->fov_mode = next_mode;
        }
        work.fov_mode = next_mode;
        save_settings(work);
        const float aspect = view.width / static_cast<float>(std::max(view.height, 1));
        const float source_fov = fov_source;
        log_line("[fov] mode=%d (%s) saved; source %.2f deg at aspect %.3f -> mode 0 "
                 "vertical %.2f, mode 1 horizontal->vertical %.2f, mode 2 square %.2f\n",
                 work.fov_mode,
                 work.fov_mode == 1 ? "horizontal"
                                    : (work.fov_mode == 2 ? "square" : "vertical"),
                 static_cast<double>(source_fov), static_cast<double>(aspect),
                 static_cast<double>(source_fov),
                 static_cast<double>(nzl::vertical_fov_from_horizontal(source_fov, aspect)),
                 static_cast<double>(source_fov));
      }
      fov_key_down = f6_down;
      // F10: freeze the current frame into the log and write a BMP of the screen,
      // so the numbers and the picture always describe the same moment.
      static bool shot_key_down = false;
      const bool f10_down = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
      const bool want_shot = f10_down && !shot_key_down;
      shot_key_down = f10_down;
      // Single geometry pass: who sits in a car, where the box is, where the aim
      // point is. All three use the same feet point, so they can never disagree -
      // which is what "бокс поднят" was.
      const float feet_offset = std::clamp(work.foot_offset_m, -1.2f, 0.6f);
      const float right_len = std::sqrt(cright.x * cright.x + cright.z * cright.z);
      // The box width is laid out along the camera's horizontal right vector, and
      // the 2026-11-29 log says that vector is not horizontal in this build:
      // every single player came out with width=0.0, which is exactly what
      // happens when right has (almost) no x/z component and the shoulder
      // segment collapses to a point. When the field is unusable the axis is
      // rebuilt from the view direction, which is exact for a camera without
      // roll - this game has none, so the two agree whenever the field is sane.
      float axis_x = 0.0f, axis_z = 0.0f;
      if (right_len > 0.2f) {
        axis_x = cright.x / right_len;
        axis_z = cright.z / right_len;
      } else {
        const float fwd_len = std::sqrt(cfwd.x * cfwd.x + cfwd.z * cfwd.z);
        if (fwd_len > 0.05f) {
          axis_x = cfwd.z / fwd_len;
          axis_z = -cfwd.x / fwd_len;
        }
      }
      const bool have_axis = (axis_x * axis_x + axis_z * axis_z) > 0.5f;
      (void)have_axis;
      // Box width, measured. box_valid had no writer left for players once the
      // old shoulder-line pass went away, so every [geom] line printed width=0.0
      // and the drawn frame always took the constant fraction of its height. The
      // two projected shoulder joints are the same measurement from parts that
      // do resolve; the paint code still centres the frame on the head and
      // clamps it to human proportions.
      for (auto& e : work.render) {
        e.box_valid = false;
        if (!e.on_screen || e.self_player) continue;
        if (!(e.part_ok[kPartShoulderL] && e.part_ok[kPartShoulderR])) continue;
        const float sx_l = e.part_x[kPartShoulderL], sx_r = e.part_x[kPartShoulderR];
        if (std::fabs(sx_r - sx_l) < 1.5f) continue;
        e.lx = std::min(sx_l, sx_r);
        e.rx = std::max(sx_l, sx_r);
        e.box_valid = true;
      }
      const float lead_s = std::clamp(work.aim_lead_ms, 0.0f, 300.0f) / 1000.0f;
      // The aim point itself was chosen in the render pass, from the body's own
      // joints. The only thing left here is the lead: it is applied to that
      // joint's world position and projected again, so a running target is
      // predicted in world space instead of on the screen.
      for (auto& e : work.render) {
        if (!e.on_screen) continue;
        if (lead_s <= 0.0f) continue;
        if (e.point_pick < 0 || e.point_pick >= kAimPartCount) continue;
        const nzl::Vec3f& joint = e.part_world[e.point_pick];
        const nzl::Vec3f aim_world{joint.x + e.vel.x * lead_s, joint.y + e.vel.y * lead_s,
                                   joint.z + e.vel.z * lead_s};
        float sx = 0, sy = 0, depth = 0;
        if (!nzl::world_to_screen_loose(view, aim_world, sx, sy, depth)) continue;
        e.ax = sx;
        e.ay = sy;
      }
      // ---- stability latch -------------------------------------------------
      // player_cache is rebuilt on a timer, and for a frame or two an entry comes
      // back with no role, no rig and no flags. The ESP drew that as a purple box
      // with no skeleton and then the right colours again: the blinking the owner
      // reported, on every dictionary tick. The last good look of each player is
      // kept here by entity id and reused for up to 1.5 s, so a single failed read
      // can no longer change what is on screen.
      {
        struct PlayerLatch {
          int role = -2;
          bool armor = false, dead = false, in_vehicle = false, crouching = false;
          uint16_t skel_count = 0;
          float skel_x[kSkelMaxJoints]{}, skel_y[kSkelMaxJoints]{};
          int16_t skel_parent[kSkelMaxJoints]{};
          int hp = -1, maxhp = 0;
          ULONGLONG at = 0;
        };
        static std::unordered_map<int, PlayerLatch> latches;
        const ULONGLONG latch_now = GetTickCount64();
        if (latches.size() > 128) latches.clear();
        for (auto& e : work.render) {
          if (e.id <= 0) continue;
          PlayerLatch& latch = latches[e.id];
          // Store what came back, field by field. The old version treated a
          // frame as "fresh" when ANY field arrived - and the skeleton almost
          // always arrives - so it stored nothing useful and re-applied nothing,
          // which is why the latch did not stop the blinking it was written for.
          if (e.role >= 0) latch.role = e.role;
          if (e.hp >= 0) { latch.hp = e.hp; latch.maxhp = e.maxhp; }
          if (e.armor) latch.armor = true;
          if (e.dead) latch.dead = true;
          if (e.in_vehicle) latch.in_vehicle = true;
          if (e.crouching) latch.crouching = true;
          if (e.skel_count > 1 && e.skel_count <= static_cast<uint16_t>(kSkelMaxJoints)) {
            latch.skel_count = e.skel_count;
            for (uint16_t j = 0; j < e.skel_count; ++j) {
              latch.skel_x[j] = e.skel_x[j];
              latch.skel_y[j] = e.skel_y[j];
              latch.skel_parent[j] = e.skel_parent[j];
            }
          }
          // Anything that arrived at all refreshes the latch. This has to run
          // before the guard below, or a player seen for the first time would
          // never get an entry and the latch would stay empty for ever.
          if (e.role >= 0 || e.hp >= 0 || e.skel_count > 1) latch.at = latch_now;
          if (!latch.at || latch_now - latch.at > 1500) continue;
          // A frame where the body itself was not read at all: put back
          // everything, including the flags that cannot be "legitimately" false.
          const bool body_missing = e.role < 0 && e.hp < 0 && e.skel_count <= 1;
          if (e.role < 0) e.role = latch.role;
          if (body_missing) {
            e.armor = latch.armor;
            e.dead = latch.dead;
            e.in_vehicle = latch.in_vehicle;
            e.crouching = latch.crouching;
          }
          if (e.hp < 0 && latch.hp >= 0) { e.hp = latch.hp; e.maxhp = latch.maxhp; }
          if (e.skel_count <= 1 && latch.skel_count > 0) {
            e.skel_count = latch.skel_count;
            for (uint16_t j = 0; j < latch.skel_count; ++j) {
              e.skel_x[j] = latch.skel_x[j];
              e.skel_y[j] = latch.skel_y[j];
              e.skel_parent[j] = latch.skel_parent[j];
            }
          }
        }
      }
      // Geometry log, AFTER the box geometry: it used to be printed before the
      // pass that fills lx/rx, so "width=0.0" was logged for every player even
      // once the shoulder line worked. Every two seconds, the nearest few
      // entities with both ends
      // of the box in screen space. A screenshot taken next to this line pins the
      // field of view and the vertical anchor exactly: the projected box can be
      // compared against the character in the picture, which no amount of
      // guessing inside the overlay can replace.
      if (want_shot || (work.diag_log && (!last_diag || now - last_diag >= 4000))) {
        last_diag = now;
        size_t role_hist[kRoleCount + 1] = {};
        for (const auto& e : work.render) {
          const int index = (e.role >= 0 && e.role < kRoleCount) ? e.role : kRoleCount;
          ++role_hist[index];
        }
        // Every player in the 2026-12-01 report came out as role 6 ("HUBBER") and
        // the [core] lines showed the same description pointer for all of them
        // (printed as slot=). If the pointer really is shared the role read is
        // meaningless, so count how many different description objects the cache
        // holds and say so in the log instead of colouring everybody the same.
        {
          std::vector<uint64_t> descriptions;
          descriptions.reserve(player_cache.entries.size());
          for (const auto& entry : player_cache.entries)
            if (entry.role_desc) descriptions.push_back(entry.role_desc);
          std::sort(descriptions.begin(), descriptions.end());
          const size_t distinct =
              static_cast<size_t>(std::unique(descriptions.begin(), descriptions.end()) -
                                  descriptions.begin());
          if (!descriptions.empty())
            log_line("[roles] %zu descriptions for %zu players%s\n", distinct,
                     descriptions.size(),
                     distinct <= 1 && descriptions.size() > 3
                         ? " - one shared description, role colour is not real"
                         : "");
        }
        log_line("[roles] settler=%zu citizen=%zu robber=%zu cop=%zu clan=%zu prisoner=%zu "
                 "hubber=%zu unknown=%zu (compare with the game's own role list)\n",
                 role_hist[0], role_hist[1], role_hist[2], role_hist[3], role_hist[4],
                 role_hist[5], role_hist[6], role_hist[7]);
        // A skewed basis shows up as boxes that are fine dead ahead and drift
        // off to the sides, because the x/y split of a world offset is wrong.
        log_line("[basis] |fwd|=%.3f |right|=%.3f |up|=%.3f up.y=%.2f fwd.right=%.3f "
                 "fwd.up=%.3f right.up=%.3f\n",
                 // The basis the boxes were actually drawn with, not the raw
                 // camera read: these are the vectors the projection used.
                 static_cast<double>(std::sqrt(view.fwd.x * view.fwd.x + view.fwd.y * view.fwd.y +
                                               view.fwd.z * view.fwd.z)),
                 static_cast<double>(std::sqrt(view.right.x * view.right.x +
                                               view.right.y * view.right.y +
                                               view.right.z * view.right.z)),
                 static_cast<double>(std::sqrt(view.up.x * view.up.x + view.up.y * view.up.y +
                                               view.up.z * view.up.z)),
                 static_cast<double>(view.up.y),
                 static_cast<double>(view.fwd.x * view.right.x + view.fwd.y * view.right.y +
                                     view.fwd.z * view.right.z),
                 static_cast<double>(view.fwd.x * view.up.x + view.fwd.y * view.up.y +
                                     view.fwd.z * view.up.z),
                 static_cast<double>(view.right.x * view.up.x + view.right.y * view.up.y +
                                     view.right.z * view.up.z));
        {
          const uint32_t rejects = g_box_rejects.exchange(0, std::memory_order_relaxed);
          if (rejects) {
            log_line("[box] %u measured boxes were not a human height at that distance "
                     "and fell back to the constant column\n", rejects);
          }
        }
        log_line("[lens] cam+0x58=%.5f -> %.2f deg, mode=%d (%s), used=%d -> "
                 "vfov=%.2f hfov=%.2f aspect=%.3f | cam+0x60=%.5f\n",
                 static_cast<double>(cam_fov_cot), static_cast<double>(camera_fov_deg),
                 work.fov_mode,
                 work.fov_mode == 1 ? "horizontal"
                                    : (work.fov_mode == 2 ? "square" : "vertical"),
                 fov_from_camera ? 1 : 0, static_cast<double>(view.fov_deg),
                 static_cast<double>(2.0f * std::atan(view.proj_x) / 0.01745329252f),
                 static_cast<double>(fov_aspect), static_cast<double>(cam_fov_neighbour));
        log_line("[projmatrix] %s\n", projection_detail);
        // A projection self-test, because four rounds of "the ESP flies off when I
        // am not looking straight at them" cannot be settled from a screenshot.
        // Three points are built from the view basis itself, so their correct pixel
        // positions are known exactly: the centre of the screen, three quarters
        // across it, and a quarter down. When the printed numbers match the expected
        // ones the projection formula is right and the fault is in what feeds it -
        // the camera sample or the body position. When they do not, the formula is
        // the bug and this line says by how much.
        {
          const nzl::Vec3f ahead{view.pos.x + view.fwd.x * 10.0f,
                                 view.pos.y + view.fwd.y * 10.0f,
                                 view.pos.z + view.fwd.z * 10.0f};
          const nzl::Vec3f offside{ahead.x + view.right.x * 5.0f * view.proj_x,
                                   ahead.y + view.right.y * 5.0f * view.proj_x,
                                   ahead.z + view.right.z * 5.0f * view.proj_x};
          const nzl::Vec3f overhead{ahead.x + view.up.x * 5.0f * view.proj_y,
                                    ahead.y + view.up.y * 5.0f * view.proj_y,
                                    ahead.z + view.up.z * 5.0f * view.proj_y};
          float ax = 0, ay = 0, ad = 0, bx = 0, by = 0, bd = 0, gx = 0, gy = 0, gd = 0;
          const bool ok_a = nzl::world_to_screen_loose(view, ahead, ax, ay, ad);
          const bool ok_b = nzl::world_to_screen_loose(view, offside, bx, by, bd);
          const bool ok_g = nzl::world_to_screen_loose(view, overhead, gx, gy, gd);
          log_line("[proj] centre=(%.1f,%.1f)/expected(%.1f,%.1f) right=(%.1f,%.1f)/"
                   "expected(%.1f,%.1f) up=(%.1f,%.1f)/expected(%.1f,%.1f) ok=%d%d%d\n",
                   static_cast<double>(ax), static_cast<double>(ay),
                   static_cast<double>(view.width) * 0.5,
                   static_cast<double>(view.height) * 0.5,
                   static_cast<double>(bx), static_cast<double>(by),
                   static_cast<double>(view.width) * 0.75,
                   static_cast<double>(view.height) * 0.5,
                   static_cast<double>(gx), static_cast<double>(gy),
                   static_cast<double>(view.width) * 0.5,
                   static_cast<double>(view.height) * 0.25,
                   ok_a ? 1 : 0, ok_b ? 1 : 0, ok_g ? 1 : 0);
        }
        // proj and px/m are here so the box size can be checked from a log alone:
        // a 2 m player at 10 m should be about (px_per_m * 2) pixels tall.
        const double focal_px =
            view.proj_y > 1e-6f ? static_cast<double>(view.height) * 0.5 / view.proj_y : 0.0;
        log_line("[geom] screen=%dx%d fov=%.1f (%s) pos=(%.2f,%.2f,%.2f) fwd=(%.2f,%.2f,%.2f) "
                 "pitch=%.1f eye_off=%.2f head_h=%.2f foot_off=%.2f entities=%zu "
                 "proj=(%.3f,%.3f) scale=(%.2f,%.2f) focal=%.0fpx px_per_m@10m=%.1f\n",
                    view.width, view.height, view.fov_deg,
                    fov_from_camera ? "camera" : "assumed", cpos.x, cpos.y, cpos.z,
                    cfwd.x, cfwd.y, cfwd.z,
                    static_cast<double>(std::asin(std::clamp(cfwd.y, -1.0f, 1.0f)) * 57.2957795f),
                    static_cast<double>(work.eye_offset_m),
                    work.head_height_m, work.foot_offset_m,
                    work.render.size(),
                    static_cast<double>(view.proj_x), static_cast<double>(view.proj_y),
                    static_cast<double>(work.proj_scale_x),
                    static_cast<double>(work.proj_scale_y),
                    focal_px, focal_px / 10.0);
        for (const auto& e : work.render) {
          if (!e.on_screen) continue;
          // The nickname and the weapon go in as well: "не показывает ник" and
          // "оружие в руках не видел" are otherwise impossible to tell apart from
          // "the model has no string at that offset".
          const char* pick_name =
              (e.point_pick >= 0 && e.point_pick < kAimPartCount) ? kAimPartNames[e.point_pick]
              : (e.point_pick >= kBoxPoint ? "box point" : "none");
          // The box as it is drawn: measured from the head and foot joints when
          // the rig resolved, from the constant otherwise. Printing both is what
          // makes "the frame floats above him" checkable from a log alone.
          log_line("[geom] #%d dist=%.2f world=(%.2f,%.2f,%.2f) feet=(%.1f,%.1f) "
                   "head=(%.1f,%.1f) box=(%.1f..%.1f)%s width=%.1f self=%d veh=%d role=%d "
                   "hp=%d/%d armor=%d skel=%d parts=%d pick=%s nick=\"%ls\" src=%d "
                   "weapon=\"%ls\"\n",
                      e.id, e.dist, e.pos.x, e.pos.y, e.pos.z, e.fx, e.fy, e.hx, e.hy,
                      static_cast<double>(e.box_measured ? e.top_y : e.hy),
                      static_cast<double>(e.box_measured ? e.bottom_y : e.fy),
                      e.box_measured ? "(measured)" : "(constant)",
                      e.box_valid ? e.rx - e.lx : 0.0f, e.self_player ? 1 : 0,
                      e.in_vehicle ? 1 : 0, e.role, e.hp, e.maxhp, e.armor ? 1 : 0,
                      // Real bones actually projected for this player, not "the
                      // feature is switched on": 0 means the rig never resolved.
                      static_cast<int>(e.skel_count),
                      static_cast<int>(e.part_count), pick_name,
                      e.nickname.c_str(), static_cast<int>(e.nick_source),
                      e.weapon.c_str());
          log_line("        rdesc=0x%llX raw=%d\n",
                   static_cast<unsigned long long>(e.role_desc), e.role_raw);
        }
        if (want_shot) save_screen_bmp();
      }
      // Friend list: F7 marks the player nearest the crosshair, F8 clears. The
      // menu rows raise the same two requests, so both paths are one code path.
      const bool f7_down = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
      const bool f8_down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
      const bool menu_mark = work.friend_mark_seq != seen_mark_seq;
      const bool menu_clear = work.friend_clear_seq != seen_clear_seq;
      seen_mark_seq = work.friend_mark_seq;
      seen_clear_seq = work.friend_clear_seq;
      const bool want_mark = menu_mark || (f7_down && !friend_key_down);
      const bool want_clear = menu_clear || (f8_down && !clear_key_down);
      friend_key_down = f7_down;
      clear_key_down = f8_down;
      if (want_clear && !work.friends.empty()) {
        work.friends.clear();
        save_settings(work);
      }
      if (want_mark) {
        const float mark_cx = work.width * 0.5f, mark_cy = work.height * 0.5f;
        const RenderEnt* nearest = nullptr;
        float nearest_d2 = 1.0e18f;
        for (const auto& e : work.render) {
          if (!e.on_screen || e.dist < 3.0f) continue;
          const float dx = e.hx - mark_cx, dy = e.hy - mark_cy;
          const float d2 = dx * dx + dy * dy;
          if (d2 >= nearest_d2) continue;
          nearest_d2 = d2;
          nearest = &e;
        }
        // Shift+F7 is the undo: a wrong mark is otherwise only removable by
        // editing the ini, since the overlay cannot click through the game.
        const bool unmark = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool changed = nearest && (unmark ? remove_friend(work, nearest->nickname, nearest->id)
                                                : add_friend(work, nearest->nickname, nearest->id));
        if (changed) {
          save_settings(work);
          // Apply at once so the box is green (or normal again) on this frame.
          for (auto& e : work.render)
            e.friend_of_mine = is_friend(work, e.nickname, e.id) || teammates.count(e.id) != 0;
        }
      }
      int aim_key = kAimKeys[std::clamp(work.aim_key, 0, 3)];
      HWND foreground = GetForegroundWindow(); DWORD foreground_pid = 0;
      if (foreground) GetWindowThreadProcessId(foreground, &foreground_pid);
      // The game's map key. Only watched: nothing here ever presses M, so the
      // game map opens exactly when the owner opens it, and the big map comes up
      // with it and goes away with it.
      // The M-key watcher is gone with the map: the overlay must not hold a key
      // that belongs to the game, and nothing draws the map any more.
      work.big_map_open = false;
      // Freecam owns the camera while it is on; the aim must not also drag the
      // mouse, or the flown pose and the assist fight over the same view.
      const bool aim_held = work.aim && !work.menu && !freecam.enabled &&
                            foreground_pid == pid &&
                            (GetAsyncKeyState(aim_key) & 0x8000) != 0;
      if (!aim_held) {
        aim_state = {};
        static ULONGLONG aim_idle_log = 0;
        const ULONGLONG aim_idle_now = GetTickCount64();
        if (work.aim && (!aim_idle_log || aim_idle_now - aim_idle_log >= 5000)) {
          aim_idle_log = aim_idle_now;
          // "The aim does not work" looks exactly like "the aim key is not down" in
          // the log, so print the three gates that can block it. menu=1 means the
          // menu is open, fg=0 means Windows does not report the game as the
          // foreground window (borderless fullscreen can do that), key=0 means the
          // key the owner picked is not being pressed.
          // bone= is the fourth gate and the one nobody could see: the 10:12 log
          // had every box on pick=pelvis, so if the menu's aim bone is anything but
          // the pelvis the aim was chasing a point below the man and the reticle
          // looked broken for a reason that has nothing to do with the rig.
          log_line("[aim] idle: menu=%d fg=%d key=%d(VK 0x%02X) fov=%.0f px smooth=%.1f bone=%s\n",
                   work.menu ? 1 : 0, foreground_pid == pid ? 1 : 0,
                   (GetAsyncKeyState(aim_key) & 0x8000) != 0 ? 1 : 0, aim_key,
                   static_cast<double>(work.aim_fov), static_cast<double>(work.aim_smooth),
                   kAimTargets[std::clamp(work.aim_bone, 0, kAimTargetCount - 1)].name);
        }
      } else {
        const float cx = view.width * 0.5f, cy = view.height * 0.5f;
        // Candidate = whoever is closest to the crosshair, but the current lock
        // keeps a 25% advantage so the reticle does not hop between two people
        // standing together ("что ближе к прицелу то и выцеливает").
        float best = work.aim_fov;
        const RenderEnt* target = nullptr;
        float current = work.aim_fov;
        const RenderEnt* held = nullptr;
        for (const auto& e : work.render) {
          if (e.dead) continue;                      // corpses are not aim targets
          if (!e.on_screen) continue;                // nothing behind the camera
          if (e.dist < 3.0f) continue;               // the owner's own body
          if (e.self_player) continue;                 // the owner is not a target
          if (e.friend_of_mine) continue;              // teammates are never targets
          if (work.aim_skip_vehicle && e.in_vehicle) continue;
          if (work.aim_visible_only &&
              (e.hx < 0 || e.hx > view.width || e.hy < 0 || e.hy > view.height)) continue;
          const float dx = e.ax - cx, dy = e.ay - cy;
          const float d = std::sqrt(dx * dx + dy * dy);
          if (d < best) { best = d; target = &e; }
          if (e.id == aim_state.target) { current = d; held = &e; }
        }
        // Never drop a target the crosshair already owns: 80% advantage on
        // distance-to-crosshair plus a 500 ms grace after acquiring, so two people
        // crossing each other cannot steal the lock.
        const ULONGLONG aim_now = GetTickCount64();
        const bool grace = held && aim_state.acquired && aim_now - aim_state.acquired < 500;
        if (held && (grace || current <= std::max(best * 1.8f, 8.0f))) target = held;
        // A challenger has to win two frames in a row before the lock moves. One
        // frame is enough for a passer-by to flicker across the crosshair, which is
        // exactly how the aim "easily slipped".
        static int pending_target = 0;
        static int pending_frames = 0;
        if (!aim_state.target) {
          pending_target = 0;
          pending_frames = 0;
        } else if (target && target->id != aim_state.target) {
          if (target->id == pending_target) {
            ++pending_frames;
          } else {
            pending_target = target->id;
            pending_frames = 1;
          }
          if (pending_frames < 2) target = held;
        } else {
          pending_target = 0;
          pending_frames = 0;
        }
        // A car is a target as well. The driver sits behind glass with no bones
        // exposed, so the only place worth aiming at is the vehicle itself.
        const CarEnt* car_target = nullptr;
        if (!target && work.aim_vehicles && !work.cars.empty()) {
          float best_car = work.aim_fov;
          for (const auto& car : work.cars) {
            if (!car.on || car.behind) continue;
            const float dx = car.sx - cx, dy = car.sy - cy;
            const float d = std::sqrt(dx * dx + dy * dy);
            if (d >= best_car) continue;
            best_car = d;
            car_target = &car;
          }
        }
        if (!target && !car_target) {
          // Lost for one frame is not lost: the body may be outside the screen
          // rectangle for a tick, or its rig may be re-read. The lock, the chosen
          // body part and the filter survive 250 ms, so a target that reappears is
          // still the same engagement instead of a fresh snap.
          if (!aim_state.last_seen || aim_now - aim_state.last_seen > 250) aim_state = {};
        } else {
          // One id space for both kinds: a player uses his entity id, a car uses
          // a negative index, so the lock hysteresis works the same for both.
          const int target_id =
              target ? target->id
                     : -(1000 + static_cast<int>(car_target - work.cars.data()));
          const float target_ax = target ? target->ax : car_target->sx;
          const float target_ay = target ? target->ay : car_target->sy;
          if (aim_state.target != target_id) {
            aim_state = {};
            aim_state.target = target_id;
            aim_state.acquired = aim_now;
          }
          aim_state.last_seen = aim_now;
          if (target && target->point_pick >= 0) aim_state.point = target->point_pick;
          // Reaction delay: a human does not move the crosshair on the first
          // frame a head appears.
          const bool locked =
              static_cast<float>(aim_now - aim_state.acquired) >= std::clamp(work.aim_react_ms, 0.0f, 1000.0f);
          if (locked) {
            float jitter_x = 0.0f, jitter_y = 0.0f;
            if (work.aim_random) {
              if (!aim_state.jitter_at || aim_now - aim_state.jitter_at >= 90) {
                aim_state.jitter_at = aim_now;
                aim_state.jitter_x = aim_random_span(std::max(work.aim_jitter_px, 0.0f));
                aim_state.jitter_y = aim_random_span(std::max(work.aim_jitter_px, 0.0f) * 0.7f);
              }
              jitter_x = aim_state.jitter_x;
              jitter_y = aim_state.jitter_y;
            }
            // The point being chased: the selected bone when the rig resolved,
            // the projected body point otherwise. Both are filtered, and the
            // filter is reset when the target changes so a switch snaps instead
            // of sliding through the old target.
            const float want_x = target_ax + jitter_x;
            const float want_y = target_ay + jitter_y;
            // Measured before the filter stores its own timestamp: the old code
            // read it after, so every tick looked one millisecond long and the
            // speed cap below was always at its floor.
            const float tick_ms =
                std::clamp(static_cast<float>(aim_now - aim_state.last_move), 1.0f, 50.0f);
            if (!aim_state.have_aim) {
              aim_state.aim_x = want_x;
              aim_state.aim_y = want_y;
              aim_state.have_aim = true;
              aim_state.last_move = aim_now;
            } else {
              // Time-based filter: at 60 Hz this is a 0.45 weight on the new
              // sample; a dropped frame does not make the aim jump twice as far.
              aim_state.last_move = aim_now;
              const float k = std::clamp(tick_ms / 22.0f, 0.15f, 0.85f);
              aim_state.aim_x += (want_x - aim_state.aim_x) * k;
              aim_state.aim_y += (want_y - aim_state.aim_y) * k;
            }
            // Two, not one: with a smoothing of 1 the crosshair takes the whole
            // error in one tick and then overshoots back by a pixel or two on the
            // next, which is a shiver rather than a track. The menu still allows
            // 1, but the filter keeps a floor under it.
            const float smooth = std::max(work.aim_smooth, 2.0f);
            const float err_x = aim_state.aim_x - cx;
            const float err_y = aim_state.aim_y - cy;
            // Dead zone: inside two pixels the crosshair is already on the bone.
            // Without it every tiny residual produced a one-pixel twitch.
            const float dead_zone = 2.0f;
            // Pixels per tick are capped relative to the tick length: 28 px per
            // 8 ms is 3500 px/s, fast enough to catch a crossing target and slow
            // enough that a re-read of the skeleton cannot throw the reticle
            // across the screen.
            const float max_step = std::clamp(28.0f * tick_ms / 8.0f, 12.0f, 140.0f);
            float step_x = 0.0f, step_y = 0.0f;
            if (std::fabs(err_x) > dead_zone) step_x = std::clamp(err_x / smooth, -max_step, max_step);
            if (std::fabs(err_y) > dead_zone) step_y = std::clamp(err_y / smooth, -max_step, max_step);
            aim_state.carry_x += step_x;
            aim_state.carry_y += step_y;
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_MOVE;
            in.mi.dx = static_cast<LONG>(aim_state.carry_x);
            in.mi.dy = static_cast<LONG>(aim_state.carry_y);
            aim_state.carry_x -= static_cast<float>(in.mi.dx);
            aim_state.carry_y -= static_cast<float>(in.mi.dy);
            if (in.mi.dx || in.mi.dy) SendInput(1, &in, sizeof(INPUT));
            // "the aim does not aim, it walks off the target" is otherwise
            // impossible to tell apart from "the target point is wrong": this
            // line carries the pixel the aim is chasing, the pixel it is at, and
            // the move it actually sent.
            {
              static ULONGLONG aim_log_last = 0;
              if (work.diag_log && (!aim_log_last || aim_now - aim_log_last >= 1500)) {
                aim_log_last = aim_now;
                log_line("[aim] target=%d%s want=(%.0f,%.0f) chase=(%.0f,%.0f) "
                         "cross=(%.0f,%.0f) err=(%.1f,%.1f) step=(%ld,%ld) smooth=%.1f "
                         "cap=%.0f parts=%d rig=%d pick=%s\n",
                         target_id, target ? "" : " (car)", static_cast<double>(want_x),
                         static_cast<double>(want_y), static_cast<double>(aim_state.aim_x),
                         static_cast<double>(aim_state.aim_y), static_cast<double>(cx),
                         static_cast<double>(cy), static_cast<double>(err_x),
                         static_cast<double>(err_y), static_cast<long>(in.mi.dx),
                         static_cast<long>(in.mi.dy), static_cast<double>(smooth),
                         static_cast<double>(max_step),
                         target ? static_cast<int>(target->part_count) : 0,
                         target && target->rig_solid ? 1 : 0,
                         (target && target->point_pick >= 0 &&
                          target->point_pick < kAimPartCount)
                             ? kAimPartNames[target->point_pick]
                             : "none");
              }
            }
          }
        }
      }
      ULONGLONG sample_time = GetTickCount64();
      last_work_ms = sample_time - frame_start;
      ++perf_frames;
      ULONGLONG sample_elapsed = sample_time - perf_window_start;
      if (sample_elapsed >= 1000) {
        measured_fps = sample_elapsed ? (double)perf_frames * 1000.0 / (double)sample_elapsed : 0.0;
        perf_frames = 0;
        perf_window_start = sample_time;
      }
      double paint_fps = (double)g_overlay_paint_millifps.load(std::memory_order_relaxed) / 1000.0;
      char dictionary_status[64]{};
      if (player_cache.dictionary_header_valid)
        std::snprintf(dictionary_status, sizeof(dictionary_status),
                      "DICT %u/%u active %zu",
                      player_cache.dictionary_count, player_cache.dictionary_capacity,
                      player_cache.dictionary_active_values);
      else
        std::snprintf(dictionary_status, sizeof(dictionary_status), "DICT INVALID");
      char skeleton_status[128]{};
      if (!work.show_skeleton) {
        std::snprintf(skeleton_status, sizeof(skeleton_status), "off");
      } else {
        const auto stage = nzl::skeleton_read_stage_name(
            player_cache.skeleton_last_stage);
        std::snprintf(skeleton_status, sizeof(skeleton_status),
                      "raw %zu/%zu m%zu c%zu n%d h%d %.*s",
                      player_cache.skeleton_valid,
                      player_cache.skeleton_attempted,
                      player_cache.skeleton_model_matches,
                      player_cache.skeleton_description_matches,
                      player_cache.skeleton_bone_count,
                      player_cache.skeleton_head1_index,
                      static_cast<int>(stage.size()), stage.data());
      }
      char basis_status[64]{};
      const char* basis_source = basis.source == nzl::CameraBasisSource::Quaternion ? "Q" : "AXIS";
      if (basis.axes_valid && basis.quaternion_valid)
        std::snprintf(basis_status, sizeof(basis_status), "BASIS %s%s QA %.2f",
                      basis_source, basis.disagreement ? "!" : "",
                      basis.quaternion_axis_alignment);
      else
        std::snprintf(basis_status, sizeof(basis_status), "BASIS %s QA n/a", basis_source);
      char status[1280];
      if (measured_fps > 0.0)
        std::snprintf(status, sizeof(status),
                      "DATA %.1f/s | PAINT %.1f/s | WORK %llums\n%s | ROSTER %zu POS %zu DRAW %zu | SKEL %s\nCULLED dead/self/far/proj/edge %zu/%zu/%zu/%zu/%zu | RD-FAIL %zu | CAM-FAIL %llu/%llu/%llu | FOV %.1f%s VIEW %dx%d %s",
                      measured_fps, paint_fps, (unsigned long long)last_work_ms,
                      dictionary_status, player_cache.entries.size(), players.size(),
                      work.render.size(), skeleton_status, culled_dead, culled_self,
                      culled_distance, culled_view, culled_edge,
                      player_cache.dictionary_read_failures,
                      (unsigned long long)camera_read_failures,
                      (unsigned long long)camera_position_failures,
                      (unsigned long long)camera_basis_failures,
                      view.fov_deg, fov_from_camera ? " cam" : " manual",
                      view.width, view.height, basis_status);
      else
        std::snprintf(status, sizeof(status),
                      "DATA measuring | PAINT %.1f/s | WORK %llums\n%s | ROSTER %zu POS %zu DRAW %zu | SKEL %s\nCULLED dead/self/far/proj/edge %zu/%zu/%zu/%zu/%zu | RD-FAIL %zu | CAM-FAIL %llu/%llu/%llu | FOV %.1f%s VIEW %dx%d %s",
                      paint_fps, (unsigned long long)last_work_ms, dictionary_status,
                      player_cache.entries.size(), players.size(), work.render.size(),
                      skeleton_status, culled_dead, culled_self, culled_distance, culled_view,
                      culled_edge, player_cache.dictionary_read_failures,
                      (unsigned long long)camera_read_failures,
                      (unsigned long long)camera_position_failures,
                      (unsigned long long)camera_basis_failures,
                      view.fov_deg, fov_from_camera ? " cam" : " manual",
                      view.width, view.height, basis_status);
      {
        // Named-stage diagnostics: "нет имён" must come back as the gate that
        // stopped it, and REPOINT/TFAIL show whether transform pointers are
        // being repointed at runtime (the stale-pointer lag).
        const size_t used = std::strlen(status);
        size_t named_count = 0;
        for (const auto& e : player_cache.entries)
          if (!e.nickname.empty()) ++named_count;
        // Role histogram: every box came out purple, so the role value either is
        // not 0..4 or the chain reads garbage. This line says which.
        if (used + 320 < sizeof(status)) {
          int unknown = 0, roles[5] = {0, 0, 0, 0, 0};
          for (const auto& e : work.render) {
            if (e.role >= 0 && e.role < kRoleCount) ++roles[e.role];
            else ++unknown;
          }
          const size_t at = std::strlen(status);
          if (at + 320 < sizeof(status))
            std::snprintf(status + at, sizeof(status) - at,
                          "\nROLES unknown %d settler %d robber %d cop %d citizen %d prisoner %d | raw %d | FEET %.2f m | CARS %zu LOOT %zu (items %u nodes %u box %u hide %u)\nBUILD %zu (house %u panel %u alarm %u detect %u) NPC %zu BAGS %u FRIENDS %zu (F7 mark / F8 clear)%s",
                          unknown, roles[0], roles[1], roles[2], roles[3], roles[4],
                          player_cache.entries.empty() ? -1 : player_cache.entries.front().role_raw,
                          work.foot_offset_m, work.cars.size(), work.loot.size(),
                          work.loot_dict_objects[0], work.loot_dict_objects[1],
                          work.loot_dict_objects[2], work.loot_dict_objects[3],
                          work.structures.size(),
                          work.struct_dict_objects[0] + work.struct_dict_objects[1] +
                              work.struct_dict_objects[2],
                          work.struct_dict_objects[3], work.struct_dict_objects[4],
                          work.struct_dict_objects[5], work.npcs.size(),
                          work.struct_dict_objects[6] + work.struct_dict_objects[7],
                          work.friends.size(),
                          work.friend_tag.empty() ? "" : " + tag"); 
        }
        const size_t used2 = std::strlen(status);
        if (used2 + 96 < sizeof(status))
          std::snprintf(status + used2, sizeof(status) - used2,
                        "\nNAME %s slot+0x%X dict+0x%X NAMED %zu DUP %zu CLSMISS %zu | REPOINT %zu TFAIL %zu\n%s",
                        name_stage_text(player_cache.name_stage),
                        player_cache.name_slots_offset,
                        player_cache.name_dict_offset, named_count,
                        player_cache.duplicate_names, player_cache.name_class_misses,
                        player_cache.transform_repoints,
                        player_cache.transform_refresh_failures,
                        projection_detail);
      }
      // Repainting a full-screen layered window every frame makes Windows
      // recomposite the whole surface, which is its own source of stutter.
      // Track the union of this frame's boxes and the previous frame's, and
      // repaint only that, with a full repaint every 30 frames as a safety net.
      RECT frame_bounds{};
      bool has_frame_bounds = false;
      auto include_rect = [&](long left, long top, long right, long bottom) {
        if (left > right) std::swap(left, right);
        if (top > bottom) std::swap(top, bottom);
        if (!has_frame_bounds) {
          frame_bounds = RECT{(LONG)left, (LONG)top, (LONG)right, (LONG)bottom};
          has_frame_bounds = true;
          return;
        }
        frame_bounds.left = std::min(frame_bounds.left, (LONG)left);
        frame_bounds.top = std::min(frame_bounds.top, (LONG)top);
        frame_bounds.right = std::max(frame_bounds.right, (LONG)right);
        frame_bounds.bottom = std::max(frame_bounds.bottom, (LONG)bottom);
      };
      for (const auto& target : work.render) {
        const float height = std::fabs(target.fy - target.hy);
        if (height < 2.0f) continue;
        const float width = height * 0.62f;
        include_rect((long)(target.hx - width), (long)target.hy - 22,
                     (long)(target.hx + width), (long)target.fy + 4);
        const size_t text_len = target.nickname.empty() ? 9 : target.nickname.size() + 9;
        include_rect((long)target.hx, (long)target.hy - 40,
                     (long)target.hx + (long)(text_len * 9), (long)target.hy - 10);
      }
      include_rect(0, 0, work.width, 96); // status block, always redrawn
      if (work.show_lobby)
        include_rect(0, 90, 288, 96 + 30 + 24 * 15);  // lobby panel
      if (work.show_radar)
        include_rect(work.width - 220, 0, work.width, 220);

      if (work.tracers) include_rect(0, 0, work.width, work.height);
      HWND menu_wnd = nullptr;
      bool menu_open = false;
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        ui->render = work.render; ui->loot = work.loot; ui->cars = work.cars;
        ui->structures = work.structures;
        ui->lobby = work.lobby;
        ui->lobby_slots = work.lobby_slots;
        ui->big_map_open = work.big_map_open;
        // The friend list and the click counters are the worker's copy; the menu
        // only reads them.
        ui->aim_active = aim_held;
        ui->freecam_active = freecam.enabled;
        ui->freecam_gated = freecam.gated;
        ui->friends = work.friends;
        ui->friend_mark_seq = work.friend_mark_seq;
        ui->friend_clear_seq = work.friend_clear_seq;
        ui->cam_fwd = work.cam_fwd; ui->cam_right = work.cam_right; ui->radar_cam = work.radar_cam;
        g_esp_publish_ms.store(GetTickCount64(), std::memory_order_relaxed);
        ui->attached_pid = pid; ui->esp_ready = true; ui->status = status;
        // Partial repaints are gone. A box that moved out of the dirty rect left
        // its old pixels on screen, and the next full repaint 30 frames later
        // wiped them: that is the ghosting/pulsing the owner called flicker. The
        // overlay is one full frame per worker tick now, and the whole screen is
        // erased and redrawn in the same blit.
        frame_bounds = RECT{};
        ui->dirty = RECT{};
        ui->dirty_valid = false;
        menu_wnd = ui->menu_wnd;
        menu_open = ui->menu;
      }
      if (ui->overlay_wnd) {
        ui->dirty_frames = 0;
        InvalidateRect(ui->overlay_wnd, nullptr, FALSE);
      }
      if (menu_wnd && menu_open && sample_time - last_menu_status_invalidate >= 250) {
        last_menu_status_invalidate = sample_time;
        InvalidateRect(menu_wnd, nullptr, FALSE);
      }
      // Pace towards 60Hz when processing is fast; if remote reads take longer,
      // immediately continue and let the displayed measurement reveal the rate.
      ULONGLONG cycle_ms = GetTickCount64() - frame_start;
      {
        static ULONGLONG frame_sum = 0, frame_worst = 0, frame_slow = 0;
        static uint32_t frame_count = 0;
        static const char* frame_worst_phase = "setup";
        static ULONGLONG frame_log_last = 0;
        frame_sum += cycle_ms;
        ++frame_count;
        if (cycle_ms > frame_worst) {
          frame_worst = cycle_ms;
          frame_worst_phase = phase;
        }
        if (cycle_ms > 40) ++frame_slow;
        if (!frame_log_last || now - frame_log_last >= 5000) {
          frame_log_last = now;
          log_line("[frame] %u frames, avg %.1f ms, worst %llu ms in phase=%s, "
                   "slow(>40ms)=%llu, players=%zu\n",
                   frame_count, frame_count ? static_cast<double>(frame_sum) / frame_count : 0.0,
                   static_cast<unsigned long long>(frame_worst), frame_worst_phase,
                   static_cast<unsigned long long>(frame_slow), player_cache.entries.size());
          frame_sum = 0; frame_worst = 0; frame_slow = 0; frame_count = 0;
          frame_worst_phase = "setup";
        }
      }
      // 8 ms rather than 16: the same work at twice the rate, which is what
      // takes the visible delay out of the boxes and the aim. The loop measures
      // itself and skips the sleep when a cycle is already slower than that.
      if (cycle_ms < 8) Sleep(static_cast<DWORD>(8 - cycle_ms));
    }
  }
  if (mem) mem->close();
}
// A DPI-unaware process has its windows virtualised: the overlay would be laid
// out in logical pixels and stretched by the compositor, so every projected box
// lands a fraction of the screen away from the character, worse the further it is
// from the crosshair - byte for byte the "box next to him" symptom. Per-monitor
// v2 is asked for first, then the system-wide call for older Windows.
static void enable_dpi_awareness() {
  if (const HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
    using SetContextFn = BOOL(WINAPI*)(void*);
    const auto set_context =
        reinterpret_cast<SetContextFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (set_context) {
      constexpr intptr_t kPerMonitorV2 = -4;
      if (set_context(reinterpret_cast<void*>(kPerMonitorV2))) return;
    }
  }
  SetProcessDPIAware();
}
int main() {
  enable_dpi_awareness();
  // The worker paces itself with Sleep(16 - cycle). Windows' default timer
  // granularity is 15.6 ms, so that call rounded up to a full tick and the whole
  // loop ran at ~32 Hz instead of 60: boxes and the aim moved in visible steps,
  // which reads exactly as "лаги". One millisecond granularity makes the sleep
  // mean what it says.
  timeBeginPeriod(1);
  open_overlay_log();
  SetUnhandledExceptionFilter(overlay_crash_filter);
  std::set_terminate(overlay_terminate_handler);
  // Unbuffered stdout: a crash must not swallow the console lines that say how
  // far the overlay got (PowerShell captures native output through a pipe, so a
  // buffered line is lost exactly when it matters).
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  log_line("[start] INSERT=menu, END=exit\n");
  Ctx ctx;
  log_line("[start] loading settings\n");
  load_settings(ctx);
  g_ctx = &ctx;
  log_line("[start] settings loaded: fov=%.1f auto_fov=%d fov_mode=%s max_dist=%.0f "
           "boxes=%d labels=%d skeleton=%d loot=%d cars=%d npcs=%d\n",
           static_cast<double>(ctx.fov), ctx.auto_fov ? 1 : 0,
           ctx.fov_mode == 1 ? "horizontal" : "vertical", static_cast<double>(ctx.max_dist),
           ctx.show_boxes ? 1 : 0, ctx.show_text ? 1 : 0, ctx.show_skeleton ? 1 : 0,
           ctx.show_loot ? 1 : 0, ctx.show_cars ? 1 : 0, ctx.show_npcs ? 1 : 0);
  HINSTANCE instance = GetModuleHandleW(nullptr);
  WNDCLASSW overlayClass{}; overlayClass.lpfnWndProc = overlay_wnd_proc; overlayClass.hInstance = instance; overlayClass.lpszClassName = L"NZLStudioEspOverlay";
  overlayClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); RegisterClassW(&overlayClass);
  WNDCLASSW menuClass{}; menuClass.lpfnWndProc = menu_wnd_proc; menuClass.hInstance = instance; menuClass.lpszClassName = L"NZLStudioInteractiveMenu";
  menuClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); RegisterClassW(&menuClass);
  ctx.overlay_wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
    overlayClass.lpszClassName, L"NZL ESP", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
  ctx.menu_wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
    menuClass.lpszClassName, L"NZL Studio", WS_POPUP, ctx.menu_x, ctx.menu_y, kMenuWidth, kMenuHeight, nullptr, nullptr, instance, nullptr);
  if (!ctx.overlay_wnd || !ctx.menu_wnd) {
    log_line("[fatal] UI window creation failed (overlay=%p menu=%p), exiting\n",
             static_cast<void*>(ctx.overlay_wnd), static_cast<void*>(ctx.menu_wnd));
    return 10;
  }
  log_line("[start] overlay and menu windows created\n");
  SetLayeredWindowAttributes(ctx.overlay_wnd, RGB(0, 0, 0), 0, LWA_COLORKEY);
  ShowWindow(ctx.overlay_wnd, SW_HIDE);
  // Show the menu at startup. An overlay that runs with no visible window is
  // indistinguishable from an overlay that failed to start: the owner ran it,
  // saw nothing, and asked whether it was supposed to open a menu at all
  // (2026-11-28). The overlay window itself still stays hidden until the game
  // window exists.
  ShowWindow(ctx.menu_wnd, SW_SHOW);
  set_menu_visible(true);
  log_line("[start] menu window is open; INSERT toggles it, END exits\n"
           "[start] ESP draws only when ROB RUN.exe runs in Windowed or Borderless "
           "mode; until then this menu just waits\n");
  std::thread worker(esp_worker, &ctx);
  log_line("[start] worker thread running\n");
  ULONGLONG last_window_check = 0;
  DWORD window_pid = 0;
  HWND positioned_game = nullptr;
  int overlay_x = 0, overlay_y = 0, overlay_width = 0, overlay_height = 0;
  bool overlay_visible = false;
  int tracked_menu_key = -1;
  bool menu_key_was_down = false, end_key_was_down = false;
  bool done = false;
  MSG msg{};
  while (!done && !g_stop.load()) {
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) {
        std::printf("[NZL] WM_QUIT received; shutting down.\n");
        done = true;
        break;
      }
      TranslateMessage(&msg); DispatchMessageW(&msg);
    }
    int menu_key = VK_INSERT;
    bool menu_open = false;
    { std::lock_guard<std::mutex> lock(g_state_mutex); menu_key = kMenuKeys[std::clamp(ctx.menu_key, 0, 3)]; menu_open = ctx.menu; }
    const bool menu_key_down = (GetAsyncKeyState(menu_key) & 0x8000) != 0;
    if (menu_key != tracked_menu_key) {
      tracked_menu_key = menu_key;
      menu_key_was_down = menu_key_down;
    } else {
      if (menu_key_down && !menu_key_was_down) set_menu_visible(!menu_open);
      menu_key_was_down = menu_key_down;
    }
    const bool end_key_down = (GetAsyncKeyState(VK_END) & 0x8000) != 0;
    if (end_key_down && !end_key_was_down) {
      std::printf("[NZL] END key pressed; shutting down.\n");
      done = true;
      break;
    }
    end_key_was_down = end_key_down;
    ULONGLONG now = GetTickCount64();
    if (now - last_window_check >= 500) {
      last_window_check = now;
      DWORD p = find_pid(L"ROB RUN.exe");
      HWND w = p ? find_game_window(p) : nullptr;
      if (p != window_pid || w != g_game_wnd) { window_pid = p; g_game_wnd = w; }
    }
    if (g_game_wnd && IsWindow(g_game_wnd) && IsWindowVisible(g_game_wnd) &&
        !IsIconic(g_game_wnd)) {
      RECT cr{};
      POINT pt{0, 0};
      if (GetClientRect(g_game_wnd, &cr)) ClientToScreen(g_game_wnd, &pt);
      const int width = std::max<int>(static_cast<int>(cr.right - cr.left), 1);
      const int height = std::max<int>(static_cast<int>(cr.bottom - cr.top), 1);
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        ctx.width = width;
        ctx.height = height;
      }
      if (!overlay_visible || positioned_game != g_game_wnd ||
          overlay_x != pt.x || overlay_y != pt.y ||
          overlay_width != width || overlay_height != height) {
        // Keep the existing topmost z-order. Raising this click-through window
        // on every poll used to put it back above the interactive menu.
        SetWindowPos(ctx.overlay_wnd, nullptr, pt.x, pt.y, width, height,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        positioned_game = g_game_wnd;
        overlay_x = pt.x;
        overlay_y = pt.y;
        overlay_width = width;
        overlay_height = height;
      }
      if (!overlay_visible) {
        ShowWindow(ctx.overlay_wnd, SW_SHOWNOACTIVATE);
        overlay_visible = true;
      }
    } else if (overlay_visible) {
      ShowWindow(ctx.overlay_wnd, SW_HIDE);
      overlay_visible = false;
      positioned_game = nullptr;
    }
    Sleep(8);
  }
  g_stop.store(true);
  ClipCursor(nullptr);
  // The worker can be inside a driver call (region scan / NaScan) for seconds.
  // Wait briefly, then abandon it: ExitProcess terminates the thread, the
  // kernel side does not depend on the client, and END must not feel dead.
  const ULONGLONG wait_start = GetTickCount64();
  while (!g_worker_done.load() && GetTickCount64() - wait_start < 750)
    Sleep(10);
  bool worker_abandoned = false;
  if (worker.joinable()) {
    if (g_worker_done.load()) worker.join();
    else {
      log_line("[exit] worker still inside a driver call - detaching so END does not hang\n");
      worker.detach();
      worker_abandoned = true;
    }
  }
  if (ctx.menu_wnd && IsWindow(ctx.menu_wnd)) DestroyWindow(ctx.menu_wnd);
  if (ctx.overlay_wnd && IsWindow(ctx.overlay_wnd)) DestroyWindow(ctx.overlay_wnd);
  timeEndPeriod(1);
  if (worker_abandoned) {
    // Do not fclose under the detached worker: it may still write a line.
    // The OS reclaims the handle at process exit anyway.
    mirror_log(true);
    return 0;
  }
  log_line("[exit] overlay closed normally; settings saved\n");
  if (g_overlay_log) {
    std::fflush(g_overlay_log);
    std::fclose(g_overlay_log);
    g_overlay_log = nullptr;
  }
  mirror_log(true);   // the last state is the one worth syncing
  return 0;
}
