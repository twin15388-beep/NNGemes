#include "nzl/chain.h"

#include <cstdio>

int main() {
  using namespace nzl::game_profile;
  constexpr const GameProfile& profile = kOwnerProfile26866884;
  static_assert(fingerprint_configured(profile));
  static_assert(core_offsets_configured(profile));
  static_assert(type_info_names_configured(profile));
  static_assert(type_info_rvas_fit_image(profile, 0x09000000));
  static_assert(!type_info_rvas_fit_image(profile, 0x00100000));
  static_assert(is_sha256_hex(profile.fingerprint.gameassembly_sha256));

  int failures = 0;
  auto check = [&](bool condition, const char* label) {
    std::printf("%s: %s\n", condition ? "ok" : "FAIL", label);
    if (!condition) ++failures;
  };

  const nzl::Offsets offsets(profile);
  check(offsets.profile_configured, "owner profile is structurally configured");
  check(offsets.game_model == 0xD8, "owner profile selects only Game.GameModel +0xD8");
  check(offsets.dict_entries == 0x18 && offsets.dict_count == 0x20,
        "Dictionary fields are copied from the profile");
  check(offsets.array_length == 0x18 && offsets.array_data == 0x20,
        "IL2CPP array bounds/data are copied from the profile");
  check(offsets.dict_key == 0x08 && offsets.dict_value == 0x10,
        "Dictionary key/value layout is copied from the build profile");
  // Round 27 (owner live probe 2026-12-04, build 148396544): the full-server
  // roster is the +0x10 dictionary (count 25); the SDK's +0x18 is a different,
  // empty dictionary in this build. SlotData no longer carries a nickname -
  // +0x30 is ClanTagData and +0x38 a 32-hex EOS id - so character_slot_nickname
  // is intentionally unset and the displayed name comes from the replicated
  // character model (char_nickname / public_nickname) instead.
  check(offsets.nickname_offsets_configured &&
            offsets.battle_model_character_slots == 0x248 &&
            offsets.client_slots_by_entity_id == 0x10 &&
            offsets.character_slot_data == 0x10 &&
            offsets.character_slot_entity_id == 0x20 &&
            offsets.character_slot_nickname == 0,
        "nickname slot chain: roster from +0x10, SlotData has no nickname in build 148396544");
  check(offsets.char_nickname == 0x1C0 && offsets.public_nickname == 0x50 &&
            offsets.char_data == 0x40 && offsets.data_public == 0x30,
        "replicated nickname chain: BattleCharacterModel.Nickname +0x1C0, PublicData.Nickname +0x50");
  check(offsets.ctm_x == 0x10 && offsets.ctm_y == 0x14 && offsets.ctm_z == 0x18,
        "CharacterTransformModel coordinates are build-profile values");
  check(skeleton_offsets_configured(profile) &&
            offsets.skeleton_offsets_configured &&
            offsets.skeleton_character_model == 0x138 &&
            offsets.skeleton_model_description == 0x10 &&
            offsets.skeleton_model_bones_data == 0x18 &&
            offsets.skeleton_config_head1_index == 0x48,
        "raw SkeletonModel/SkeletonConfig layout is configured from cross-checked SDK fields");
  GameProfile missing_skeleton_field = profile;
  missing_skeleton_field.skeleton.config_bones_hierarchy_data = {};
  check(!skeleton_offsets_configured(missing_skeleton_field) &&
            !nzl::Offsets(missing_skeleton_field).skeleton_offsets_configured,
        "raw skeleton reader fails closed when a required descriptor field is absent");
  check(!offsets.hp_live_verified && !offsets.armor_live_verified &&
            !offsets.role_live_verified && !offsets.loot_live_verified &&
            offsets.cars_profile_supported && offsets.cars_dictionary == 0x60 &&
            offsets.car_transform == 0xC0 && offsets.car_position == 0x38,
        "unverified nested features stay disabled; car position uses the owner probe +0x38 triple");
  // Round 27: the 2026-12-04 probe [deep2] of world+0x60 CarModel x18 reads the
  // VehicleTransformModel position triple at +0x38/+0x3C/+0x40 = (196.06, 10.93,
  // 249.04), a street-level place in the players' scene. The 2026-11-29 build used
  // +0x28; the update moved the field, so +0x28 now reads 0.0 and yielded no cars.
  // The pinned value moved with the evidence, not with a guess.
  check(offsets.car_description == 0x78 && offsets.loot_description == 0x20,
        "car/loot description slots: CarModel+0x78, RandomLootObjectModel+0x20 (owner probe)");
  // Round 27: Role moved to +0x210; the SDK's +0x208 is IsBackgroundReload (a bool)
  // in build 148396544, which is why every role read returned -2. InVehicleModel is
  // +0x1D0; +0x1C8 is WeaponClickTickIndex. Both are re-anchored from the live field
  // table at attach, with these measured values as the fallback.
  check(offsets.role_primitive == 0x210 && offsets.char_in_vehicle == 0x1D0 &&
            offsets.char_role_model == 0x210 && offsets.char_weapon == 0x150 &&
            offsets.char_velocity == 0xB8,
        "role +0x210 / in-vehicle +0x1D0 / weapon +0x150 / velocity +0xB8 (owner [field] table)");
  check(offsets.data_common == 0x20 && offsets.data_private == 0x28 &&
            offsets.common_role == 0x20 && offsets.common_dead == 0xE0 &&
            offsets.common_vehicle == 0xF0 && offsets.public_armor == 0x38 &&
            offsets.public_shot_weapon == 0x30,
        "character data children: Common/Private/Public walks match the owner [esp] recipe");
  check(offsets.building_dictionary == 0x190 && offsets.security_panel_dictionary == 0xB8 &&
            offsets.security_alarm_dictionary == 0x30 &&
            offsets.metal_detector_dictionary == 0x90,
        "houses and their protection modules use the WorldEntitiesModel offsets of the owner deep-2 dump");
  check(offsets.plot_container_dictionary == 0x140 && offsets.plot_dictionary == 0x150,
        "a plot map uses PlotContainerModel / PlotModel for houses instead of BuildingModel");
  check(offsets.plot_container_dictionary != offsets.building_dictionary &&
            offsets.plot_dictionary != offsets.plot_container_dictionary &&
            offsets.plot_dictionary != offsets.building_dictionary,
        "the three house dictionaries are distinct");
  // Town NPCs: VigilantNpcModel is what the owner called the white civilians, and
  // it has to stay out of the loot / house families so nobody draws an NPC as a box.
  check(offsets.vigilant_npc_dictionary == 0x120,
        "town NPCs come from WorldEntitiesModel+0x120 VigilantNpcModel (owner deep-2 dump)");
  // Death bags and car loot crates: ContainerModel / VehicleLootModel, and they
  // must not alias any house, module or loot dictionary.
  check(offsets.container_dictionary == 0x20 && offsets.vehicle_loot_dictionary == 0x40,
        "bags and car crates come from WorldEntitiesModel+0x20/+0x40 (owner deep-2 dump)");
  check(offsets.container_dictionary != offsets.building_dictionary &&
            offsets.container_dictionary != offsets.plot_container_dictionary &&
            offsets.container_dictionary != offsets.plot_dictionary &&
            offsets.container_dictionary != offsets.security_panel_dictionary &&
            offsets.container_dictionary != offsets.security_alarm_dictionary &&
            offsets.container_dictionary != offsets.metal_detector_dictionary &&
            offsets.container_dictionary != offsets.vigilant_npc_dictionary &&
            offsets.container_dictionary != offsets.loot_dictionary &&
            offsets.container_dictionary != offsets.loot_node_dictionary &&
            offsets.container_dictionary != offsets.static_loot_dictionary &&
            offsets.container_dictionary != offsets.hide_object_dictionary &&
            offsets.vehicle_loot_dictionary != offsets.container_dictionary &&
            offsets.vehicle_loot_dictionary != offsets.building_dictionary &&
            offsets.vehicle_loot_dictionary != offsets.plot_container_dictionary &&
            offsets.vehicle_loot_dictionary != offsets.plot_dictionary &&
            offsets.vehicle_loot_dictionary != offsets.security_alarm_dictionary &&
            offsets.vehicle_loot_dictionary != offsets.vigilant_npc_dictionary &&
            offsets.vehicle_loot_dictionary != offsets.loot_node_dictionary &&
            offsets.vehicle_loot_dictionary != offsets.static_loot_dictionary,
        "the bag and car-crate dictionaries are distinct from every other world dictionary");
  check(offsets.vigilant_npc_dictionary != offsets.loot_dictionary &&
            offsets.vigilant_npc_dictionary != offsets.loot_node_dictionary &&
            offsets.vigilant_npc_dictionary != offsets.static_loot_dictionary &&
            offsets.vigilant_npc_dictionary != offsets.hide_object_dictionary &&
            offsets.vigilant_npc_dictionary != offsets.building_dictionary &&
            offsets.vigilant_npc_dictionary != offsets.plot_dictionary,
        "the NPC dictionary is separate from loot and houses");
  // A house must not be read as loot: the six world dictionaries share one
  // enumeration, so every new offset has to stay distinct from the older ones.
  check(offsets.building_dictionary != offsets.loot_dictionary &&
            offsets.building_dictionary != offsets.loot_node_dictionary &&
            offsets.building_dictionary != offsets.static_loot_dictionary &&
            offsets.building_dictionary != offsets.hide_object_dictionary &&
            offsets.building_dictionary != offsets.cars_dictionary &&
            offsets.security_panel_dictionary != offsets.security_alarm_dictionary &&
            offsets.security_panel_dictionary != offsets.metal_detector_dictionary &&
            offsets.security_alarm_dictionary != offsets.metal_detector_dictionary &&
            offsets.security_panel_dictionary != offsets.cars_dictionary,
        "structure dictionaries do not collide with loot or vehicle dictionaries");
  GameProfile missing_nickname_value = profile;
  missing_nickname_value.optional_features.primitive_value = {};
  check(!nzl::Offsets(missing_nickname_value).nickname_offsets_configured,
        "nickname chain fails closed if its primitive string value offset is absent");

  GameProfile unknown{};
  const nzl::Offsets unset(unknown);
  check(!fingerprint_configured(unknown) && !core_offsets_configured(unknown),
        "unknown profile fails closed");
  check(!unset.profile_configured && unset.game_model == 0,
        "unknown offsets are not silently given owner-build defaults");
  check(nzl::profile_offset32(offset(0, Evidence::CrossChecked, "test")) == 0,
        "explicit zero remains representable");
  check(nzl::profile_offset32(offset(UINT64_MAX, Evidence::CrossChecked, "test")) == 0,
        "offsets wider than uint32_t are rejected");
  const auto heuristic = offset(0xD0, Evidence::Heuristic, "unverified guess");
  check(!offset_usable32(heuristic) && nzl::profile_offset32(heuristic) == 0,
        "heuristic offsets are audit-only and cannot enter runtime offsets");
  GameProfile heuristic_profile = profile;
  heuristic_profile.chain.game_game_model = heuristic;
  check(!core_offsets_configured(heuristic_profile) &&
            !nzl::Offsets(heuristic_profile).profile_configured,
        "a heuristic in a core chain offset fails closed");
  check(!offset_usable32(offset(0x10, Evidence::CrossChecked, "")),
        "an offset without provenance is rejected");

  if (failures) {
    std::printf("%d profile checks failed\n", failures);
    return 1;
  }
  std::printf("ALL PROFILE TESTS PASSED\n");
  return 0;
}
