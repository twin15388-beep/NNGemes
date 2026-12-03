#pragma once

// Rebuilding the object graph from the live game.
//
// The overlay used to depend on one build's field offsets. Field *names* and
// offsets both drift between builds, so a rebuilt game broke the chain and the
// overlay stopped. The declared field *type* survives far better: `Game` still
// has exactly one field whose type is `GameModel`, `BattleModel` still has one
// whose type is `BattleCameraModel`, and `BattleEntriesModel._models` is still a
// `Dictionary`2`. This file turns a discovery report into patched chain offsets,
// preferring the declared type and using the field name only as a tie-break.
//
// Nothing here guesses silently: every replaced offset is written to the log as
// `[patch] chain.<slot> = 0xNN (Class.field : Type)`, and an offset that already
// matches the profile leaves the evidence alone. When a slot cannot be matched
// the note says which class/type was looked for, so one log answers the question
// "why did it not attach" instead of needing another round trip.

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "nzl/game_profile.h"
#include "nzl/il2cpp_discover.h"

namespace nzl::discover {

struct PatchResult {
  std::size_t applied = 0;
  std::vector<std::string> notes;
};

namespace patch_detail {

inline void set(nzl::game_profile::OffsetValue& slot, std::uint64_t value,
                const FieldHit& hit, const char* slot_name, const char* kind,
                PatchResult& result) {
  char line[320];
  const char* type_text = hit.type_name.empty() ? "-" : hit.type_name.c_str();
  if (slot.present() && slot.value == value) {
    std::snprintf(line, sizeof(line), "%s.%s = 0x%X (%s.%s : %s) - already this build",
                  kind, slot_name, static_cast<unsigned>(value), hit.owner.c_str(),
                  hit.name.c_str(), type_text);
    result.notes.emplace_back(line);
    return;
  }
  slot = nzl::game_profile::offset(value, nzl::game_profile::Evidence::LiveVerified,
                                   "discovered in the running game");
  std::snprintf(line, sizeof(line), "%s.%s = 0x%X (%s.%s : %s)%s", kind, slot_name,
                static_cast<unsigned>(value), hit.owner.c_str(), hit.name.c_str(), type_text,
                "");
  result.notes.emplace_back(line);
  ++result.applied;
}

// One target: a chain slot, the class that declares the field and the type that
// field must have. `type_name` may be a suffix such as "*TransformModel".
struct Rule {
  const char* owner;      // declaring class name
  const char* type_name;  // required declared type, or nullptr
  const char* field_name; // required field name (case-insensitive), or nullptr
  int target;             // index into kTargets
};

enum Target {
  kGameGameModel,
  kGameModelBattle,
  kBattleModelEntities,
  kBattleModelCamera,
  kBattleEntitiesWorld,
  kBattleEntitiesModels,
  kWorldEntitiesCharacters,
  kCharacterTransform,
  kCharacterId,
  kCharacterDead,
  kClassName,
  kSkeletonModel,
  kTargetCount,
};

inline const char* target_name(int target) {
  static const char* names[kTargetCount] = {
      "chain.game_game_model",          "chain.game_model_battle",
      "chain.battle_model_entities",    "chain.battle_model_camera",
      "chain.battle_entities_world",    "chain.battle_entities_models",
      "chain.world_entities_characters", "character.transform",
      "character.id",                   "character.is_dead",
      "character.il2cpp_class_name",    "skeleton.character_model"};
  return target >= 0 && target < kTargetCount ? names[target] : "?";
}

// Field names are compared without the leading underscore and case-insensitively:
// IL2CPP keeps the C# name, and the SDK sources spell it either way.
inline bool name_is(const std::string& field, const char* wanted) {
  std::string lhs = field;
  // C# auto-property backing fields arrive as "<PropertyName>k__BackingField".
  // Unwrap them to the property name - every interesting rule wants THAT name,
  // and the wrapper is 15 printable characters of noise that also broke the
  // exact/suffix comparison entirely.
  if (lhs.size() >= 2 && lhs[0] == '<') {
    const size_t close = lhs.find('>');
    if (close != std::string::npos && close > 1) lhs = lhs.substr(1, close - 1);
  }
  if (!lhs.empty() && lhs[0] == '_') lhs.erase(0, 1);
  for (char& ch : lhs) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  const std::string pattern = wanted;
  // A leading '*' means "ends with": the build prefixes field names with the
  // owner class ("BattleEntitiesModel _battleEntitiesModel"), so the exact
  // field name is the type name with the class prefix - exact equality matched
  // nothing on the 2026-12-03 build even though the fields were all there.
  if (!pattern.empty() && pattern[0] == '*') {
    const std::string suffix = pattern.substr(1);
    return lhs.size() >= suffix.size() &&
           lhs.compare(lhs.size() - suffix.size(), suffix.size(), suffix) == 0;
  }
  return lhs == pattern;
}

inline bool type_is(const std::string& type, const char* wanted) {
  if (wanted == nullptr || type.empty()) return false;
  const std::string pattern = wanted;
  if (!pattern.empty() && pattern[0] == '*') {
    return type.size() >= pattern.size() - 1 &&
           type.compare(type.size() - (pattern.size() - 1), pattern.size() - 1,
                        pattern.substr(1)) == 0;
  }
  return type == pattern;
}

}  // namespace patch_detail

// Applies the rules to `profile`. Returns how many offsets changed; `notes` is
// ready to print, one line per decision.
inline PatchResult apply_patch(nzl::game_profile::GameProfile& profile, const Report& report) {
  using namespace patch_detail;
  PatchResult result;

  struct Row {
    const char* owner;
    const char* type_name;
    const char* field_name;
    int target;
  };
  // Order matters only in that a rule that matches by type wins over one that
  // matches by name, because the type is what the game's own code guarantees.
  static const Row rows[] = {
      {"Game", "GameModel", nullptr, kGameGameModel},
      {"GameModel", "BattleModel", nullptr, kGameModelBattle},
      {"BattleModel", "BattleEntitiesModel", nullptr, kBattleModelEntities},
      {"BattleModel", "BattleCameraModel", nullptr, kBattleModelCamera},
      // The live field dump shows the world-entities field on BattleEntitiesModel
      // (private readonly WorldEntitiesModel _worldEntitiesModel, 0x60), not on
      // BattleModel - searching BattleModel left this slot unresolvable forever.
      {"BattleEntitiesModel", "WorldEntitiesModel", nullptr, kBattleEntitiesWorld},
      {"BattleModel", "WorldEntitiesModel", nullptr, kBattleEntitiesWorld},
      {"BattleEntitiesModel", "Dictionary`2", nullptr, kBattleEntitiesModels},
      {"WorldEntitiesModel", "Dictionary`2", nullptr, kWorldEntitiesCharacters},
      {"WorldEntitiesModel", "List`1", nullptr, kWorldEntitiesCharacters},
      {"BattleCharacterModel", "*TransformModel", nullptr, kCharacterTransform},
      {"BattleCharacterModel", "SkeletonModel", nullptr, kSkeletonModel},
      // Unity 6 resolves field types through metadata handles, so a field's
      // declared type cannot always be read at runtime. The names below are the
      // SDK's own field names (recorded in game_profile.h's comments); they are
      // only used for slots no type rule claimed.
      {"Game", nullptr, "*gamemodel", kGameGameModel},
      {"Game", nullptr, "game", kGameGameModel},
      {"GameModel", nullptr, "*battlemodel", kGameModelBattle},
      {"BattleModel", nullptr, "*battleentitiesmodel", kBattleModelEntities},
      {"BattleModel", nullptr, "*cameramodel", kBattleModelCamera},
      {"BattleModel", nullptr, "world", kBattleEntitiesWorld},
      {"BattleEntitiesModel", nullptr, "worldentitiesmodel", kBattleEntitiesWorld},
      {"BattleEntitiesModel", nullptr, "models", kBattleEntitiesModels},
      {"WorldEntitiesModel", nullptr, "battlecharacters", kWorldEntitiesCharacters},
      {"WorldEntitiesModel", nullptr, "characters", kWorldEntitiesCharacters},
      {"WorldEntitiesModel", nullptr, "*battlecharacters", kWorldEntitiesCharacters},
      {"BattleCharacterModel", nullptr, "transform", kCharacterTransform},
      {"BattleCharacterModel", nullptr, "*transformmodel", kCharacterTransform},
      {"BattleCharacterModel", nullptr, "skeletonmodel", kSkeletonModel},
      {"BattleCharacterModel", nullptr, "id", kCharacterId},
      {"BattleCharacterModel", nullptr, "*entityid", kCharacterId},
      {"BattleCharacterModel", nullptr, "characterid", kCharacterId},
      {"BattleCharacterModel", nullptr, "isdead", kCharacterDead},
      {"BattleCharacterModel", nullptr, "dead", kCharacterDead},
  };

  for (int target = 0; target < kTargetCount; ++target) {
    if (target == kClassName) continue;  // measured from the class object, not a field
    const FieldHit* found = nullptr;
    const char* wanted_owner = "";
    const char* wanted_type = nullptr;
    // Type rules first, then the name rules, so a name rule can only fill a slot
    // no type rule claimed.
    for (int pass = 0; pass < 2 && !found; ++pass) {
      for (const auto& row : rows) {
        if (row.target != target) continue;
        if (pass == 0 && row.type_name == nullptr) continue;
        if (pass == 1 && row.field_name == nullptr) continue;
        for (const auto& hit : report.fields) {
          if (hit.owner != row.owner) continue;
          if (row.type_name && !type_is(hit.type_name, row.type_name)) continue;
          if (row.field_name && !name_is(hit.name, row.field_name)) continue;
          found = &hit;
          wanted_owner = row.owner;
          wanted_type = row.type_name;
          break;
        }
        if (found) break;
      }
    }
    if (!found) {
      if (wanted_owner[0] == '\0') {
        for (const auto& row : rows)
          if (row.target == target) {
            wanted_owner = row.owner;
            wanted_type = row.type_name;
            break;
          }
      }
      char line[256];
      std::snprintf(line, sizeof(line),
                    "no field for %s: looked for %s%s%s in the discovered fields",
                    target_name(target), wanted_owner,
                    wanted_type ? " typed " : "", wanted_type ? wanted_type : "");
      result.notes.emplace_back(line);
      continue;
    }
    const std::uint64_t value = found->offset;
    switch (target) {
      case kGameGameModel:
        set(profile.chain.game_game_model, value, *found, "game_game_model", "chain", result);
        break;
      case kGameModelBattle:
        set(profile.chain.game_model_battle, value, *found, "game_model_battle", "chain", result);
        break;
      case kBattleModelEntities:
        set(profile.chain.battle_model_entities, value, *found, "battle_model_entities", "chain",
            result);
        break;
      case kBattleModelCamera:
        set(profile.chain.battle_model_camera, value, *found, "battle_model_camera", "chain",
            result);
        break;
      case kBattleEntitiesWorld:
        set(profile.chain.battle_entities_world, value, *found, "battle_entities_world", "chain",
            result);
        break;
      case kBattleEntitiesModels:
        set(profile.chain.battle_entities_models, value, *found, "battle_entities_models", "chain",
            result);
        break;
      case kWorldEntitiesCharacters:
        set(profile.chain.world_entities_characters, value, *found, "world_entities_characters",
            "chain", result);
        break;
      case kCharacterTransform:
        set(profile.character.transform, value, *found, "transform", "character", result);
        break;
      case kCharacterId:
        set(profile.character.id, value, *found, "id", "character", result);
        break;
      case kCharacterDead:
        set(profile.character.is_dead, value, *found, "is_dead", "character", result);
        break;
      case kSkeletonModel:
        set(profile.skeleton.character_model, value, *found, "character_model", "skeleton",
            result);
        break;
      default:
        break;
    }
  }
  // IL2CPP keeps the class name in the same first fields as before, but Unity 6
  // may have moved it: the discovery measures where the name actually sits.
  for (const auto& hit : report.classes) {
    if (!hit.name_offset) continue;
    if (profile.character.il2cpp_class_name.present() &&
        profile.character.il2cpp_class_name.value == hit.name_offset) {
      char line[192];
      std::snprintf(line, sizeof(line),
                    "character.il2cpp_class_name = 0x%X (%s name) - already this build",
                    hit.name_offset, hit.name.c_str());
      result.notes.emplace_back(line);
    } else {
      profile.character.il2cpp_class_name = nzl::game_profile::offset(
          hit.name_offset, nzl::game_profile::Evidence::LiveVerified,
          "discovered in the running game");
      char line[192];
      std::snprintf(line, sizeof(line), "character.il2cpp_class_name = 0x%X (%s name)",
                    hit.name_offset, hit.name.c_str());
      result.notes.emplace_back(line);
      ++result.applied;
    }
    break;
  }
  return result;
}

}  // namespace nzl::discover
