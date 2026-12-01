/* NZL Studio — rebuild the object chain from class identity, not from a dump.
 *
 * WHY THIS FILE EXISTS
 *
 * The profile stores the chain as numbers: Game+0x28 -> GameModel,
 * GameModel+0xD8 -> BattleModel, WorldEntitiesModel+0x... -> the roster
 * dictionary, and so on. Those numbers come from an Il2CppDumper run against
 * one build, and a patch moves them the same way it moves the class RVAs. Round
 * 17 made the *class pointers* self-locating through the exported IL2CPP API;
 * this header does the same for the chain.
 *
 * The trick is that the target of every hop has a known class pointer (the
 * seven classes the anchors just found), so a hop does not need a field name to
 * be recognised: walk the fields of the current object, follow each one, and
 * keep the field whose target's klass pointer is exactly the class the next
 * stage is supposed to be. A dictionary is recognised by its class *name*
 * ("...Dictionary`2"), and confirmed by the class of the value inside its first
 * entry.
 *
 *   Game          --field--> object whose klass == GameModel
 *   GameModel     --field--> object whose klass == BattleModel
 *   BattleModel   --field--> object whose klass == BattleEntitiesModel
 *   BattleEntitiesModel --field--> object whose klass == WorldEntitiesModel
 *   WorldEntitiesModel  --field--> Dictionary whose first value is a BattleCharacterModel
 *   BattleModel   --field--> object whose klass == BattleCameraModel
 *   BattleEntitiesModel --field--> Dictionary whose first value is a BattleCharacterModel
 *
 * Every accepted hop is reported together with the *field name* it came from,
 * so the log line is provenance, not a guess:
 *
 *   [chain] Game.GameModel        = +0x28 via field "GameModel"
 *
 * Nothing here is used unless the caller asked for it, and a hop that cannot be
 * confirmed is simply absent from the result — the caller keeps the profile
 * value for that stage.
 *
 * Header-only, C11, no allocation, same read-callback contract as na_il2cpp.h.
 */
#ifndef NZL_NA_IL2CPP_CHAIN_H
#define NZL_NA_IL2CPP_CHAIN_H

#include "na_il2cpp.h"

/* Stage indices, in the order the chain is followed. */
#define NA_CHAIN_GAME_GAME_MODEL        0u
#define NA_CHAIN_GAME_MODEL_BATTLE      1u
#define NA_CHAIN_BATTLE_ENTITIES        2u
#define NA_CHAIN_BATTLE_WORLD           3u
#define NA_CHAIN_WORLD_CHARACTERS       4u
#define NA_CHAIN_BATTLE_CAMERA          5u
#define NA_CHAIN_BATTLE_MODELS          6u
#define NA_CHAIN_STAGES                 7u

typedef struct na_chain_klasses {
    NA_U64 game;
    NA_U64 game_model;
    NA_U64 battle_model;
    NA_U64 battle_entities;
    NA_U64 world_entities;
    NA_U64 camera_model;
    NA_U64 character;
} na_chain_klasses;

/* Managed Dictionary / Entry[] layout. These live in the profile already
 * (dictionary.object_*), because the BCL layout is the one part of the chain an
 * update rarely touches; a zero here disables the dictionary hops. */
typedef struct na_chain_dict {
    NA_U32 entries_off;       /* Dictionary._entries            */
    NA_U32 count_off;         /* Dictionary._count              */
    NA_U32 array_length_off;  /* Il2CppArray.max_length         */
    NA_U32 array_data_off;    /* Il2CppArray.data               */
    NA_U32 entry_stride;      /* sizeof(Entry<K,V>)             */
    NA_U32 entry_value_off;   /* Entry.value                    */
} na_chain_dict;

typedef struct na_chain_result {
    NA_I32 offset[NA_CHAIN_STAGES];
    char field[NA_CHAIN_STAGES][NA_IL2CPP_MAX_NAME];
    NA_U32 resolved;             /* bit per stage              */
    NA_U32 fields_scanned;       /* field reads spent          */
    NA_U64 object[NA_CHAIN_STAGES];  /* object the hop was found on */
} na_chain_result;

static inline NA_U64 na_chain_klass_of(na_il2cpp_read_fn read, void* ctx, NA_U64 object)
{
    NA_U8 raw[8];
    if (!read || !na_il2cpp_heap_ptr(object)) return 0;
    if (!read(ctx, object, raw, sizeof(raw))) return 0;
    return na_il2cpp_u64(raw);
}

static inline int na_chain_contains(const char* haystack, const char* needle)
{
    NA_U32 i, j;
    if (!haystack || !needle || !needle[0]) return 0;
    for (i = 0; haystack[i]; ++i) {
        for (j = 0; needle[j]; ++j)
            if (haystack[i + j] != needle[j]) break;
        if (!needle[j]) return 1;
    }
    return 0;
}

/* Runs one hop that is confirmed by the class of its target. */
static inline int na_chain_hop_klass(na_il2cpp_read_fn read, void* ctx, NA_U64 object,
                                     NA_U64 want_klass, const na_il2cpp_fieldinfo* fi,
                                     na_il2cpp_field* fields, NA_U32 field_cap,
                                     NA_I32* out_off, char* out_name, NA_U32 name_cap)
{
    const NA_U64 klass = na_chain_klass_of(read, ctx, object);
    NA_U32 count, i;
    if (!klass || !want_klass) return 0;
    count = na_il2cpp_dump_fields(read, ctx, klass, fi, fields, field_cap);
    for (i = 0; i < count; ++i) {
        NA_U8 raw[8];
        NA_U64 value;
        if (fields[i].offset < 0 || fields[i].offset > 0x4000) continue;
        if (!read(ctx, object + (NA_U32)fields[i].offset, raw, sizeof(raw))) continue;
        value = na_il2cpp_u64(raw);
        if (!na_il2cpp_heap_ptr(value)) continue;
        if (na_chain_klass_of(read, ctx, value) != want_klass) continue;
        if (out_off) *out_off = fields[i].offset;
        if (out_name) na_il2cpp_str_set(out_name, name_cap, fields[i].name);
        return 1;
    }
    return 0;
}

/* Runs one hop whose target must be a managed Dictionary whose first value is
 * an instance of `element_klass`. The element class check is what separates
 * "a dictionary" from "the roster dictionary". */
static inline int na_chain_hop_dict(na_il2cpp_read_fn read, void* ctx, NA_U64 object,
                                    NA_U32 class_name_off, NA_U64 element_klass,
                                    const na_chain_dict* dict,
                                    const na_il2cpp_fieldinfo* fi,
                                    na_il2cpp_field* fields, NA_U32 field_cap,
                                    NA_I32* out_off, char* out_name, NA_U32 name_cap)
{
    const NA_U64 klass = na_chain_klass_of(read, ctx, object);
    NA_U32 count, i;
    if (!klass || !dict || !element_klass) return 0;
    if (!dict->entries_off && !dict->count_off) return 0;
    if (!dict->entry_stride || !class_name_off) return 0;
    count = na_il2cpp_dump_fields(read, ctx, klass, fi, fields, field_cap);
    for (i = 0; i < count; ++i) {
        NA_U8 raw[8];
        NA_U64 dict_va, entries_va, entry_va, value_va, value_klass;
        NA_U8 word[4];
        NA_U32 dict_count, array_len;
        char type_name[NA_IL2CPP_MAX_NAME];

        if (fields[i].offset < 0 || fields[i].offset > 0x4000) continue;
        if (!read(ctx, object + (NA_U32)fields[i].offset, raw, sizeof(raw))) continue;
        dict_va = na_il2cpp_u64(raw);
        if (!na_il2cpp_heap_ptr(dict_va)) continue;
        value_klass = na_chain_klass_of(read, ctx, dict_va);
        if (!value_klass) continue;
        if (!na_il2cpp_read_name_field(read, ctx, value_klass, class_name_off, type_name,
                                       sizeof(type_name)))
            continue;
        if (!na_chain_contains(type_name, "Dictionary")) continue;
        if (!read(ctx, dict_va + dict->count_off, word, sizeof(word))) continue;
        dict_count = na_il2cpp_u32(word);
        if (!dict_count || dict_count > 0x10000u) continue;
        if (!read(ctx, dict_va + dict->entries_off, raw, sizeof(raw))) continue;
        entries_va = na_il2cpp_u64(raw);
        if (!na_il2cpp_heap_ptr(entries_va)) continue;
        if (!read(ctx, entries_va + dict->array_length_off, word, sizeof(word))) continue;
        array_len = na_il2cpp_u32(word);
        if (array_len < dict_count) continue;
        if (!read(ctx, entries_va + dict->array_data_off, raw, sizeof(raw))) continue;
        entry_va = na_il2cpp_u64(raw);
        if (!na_il2cpp_heap_ptr(entry_va)) continue;
        /* Entry layout inside the array: key/next/hash/value; the value offset
         * comes from the profile because it is BCL, not game data. */
        if (!read(ctx, entry_va + dict->entry_value_off, raw, sizeof(raw))) continue;
        value_va = na_il2cpp_u64(raw);
        if (!na_il2cpp_heap_ptr(value_va)) continue;
        if (na_chain_klass_of(read, ctx, value_va) != element_klass) continue;
        if (out_off) *out_off = fields[i].offset;
        if (out_name) na_il2cpp_str_set(out_name, name_cap, fields[i].name);
        return 1;
    }
    return 0;
}

/* Follows the whole chain from a live Game object. Every stage is confirmed by
 * class identity; a stage that cannot be confirmed stays unresolved and the
 * caller keeps whatever the profile says for it. Returns the resolved bitmask. */
static inline NA_U32 na_chain_resolve(na_il2cpp_read_fn read, void* ctx, NA_U64 game_object,
                                      const na_chain_klasses* k, NA_U32 class_name_off,
                                      const na_chain_dict* dict,
                                      const na_il2cpp_fieldinfo* fi,
                                      na_il2cpp_field* fields, NA_U32 field_cap,
                                      na_chain_result* out, char* why, NA_U32 why_len)
{
    NA_U8 raw[8];
    NA_U64 game_model = 0, battle_model = 0, battle_entities = 0, world_entities = 0;

    if (why && why_len) why[0] = '\0';
    if (out) {
        NA_U32 i;
        out->resolved = 0;
        out->fields_scanned = 0;
        for (i = 0; i < NA_CHAIN_STAGES; ++i) {
            out->offset[i] = 0;
            out->field[i][0] = '\0';
            out->object[i] = 0;
        }
    }
    if (!read || !k || !fi || !fields || !out) return 0;
    if (!na_il2cpp_heap_ptr(game_object) || !k->game_model) {
        na_il2cpp_str_set(why, why_len, "chain: no Game object or no GameModel class");
        return 0;
    }

    /* Game -> GameModel */
    if (na_chain_hop_klass(read, ctx, game_object, k->game_model, fi, fields, field_cap,
                           &out->offset[NA_CHAIN_GAME_GAME_MODEL],
                           out->field[NA_CHAIN_GAME_GAME_MODEL], NA_IL2CPP_MAX_NAME)) {
        out->object[NA_CHAIN_GAME_GAME_MODEL] = game_object;
        out->resolved |= 1u << NA_CHAIN_GAME_GAME_MODEL;
        if (read(ctx, game_object + (NA_U32)out->offset[NA_CHAIN_GAME_GAME_MODEL], raw,
                 sizeof(raw)))
            game_model = na_il2cpp_u64(raw);
    }
    if (!game_model) {
        na_il2cpp_str_set(why, why_len, "chain: Game has no field of class GameModel");
        return out->resolved;
    }

    /* GameModel -> BattleModel */
    if (k->battle_model &&
        na_chain_hop_klass(read, ctx, game_model, k->battle_model, fi, fields, field_cap,
                           &out->offset[NA_CHAIN_GAME_MODEL_BATTLE],
                           out->field[NA_CHAIN_GAME_MODEL_BATTLE], NA_IL2CPP_MAX_NAME)) {
        out->object[NA_CHAIN_GAME_MODEL_BATTLE] = game_model;
        out->resolved |= 1u << NA_CHAIN_GAME_MODEL_BATTLE;
        if (read(ctx, game_model + (NA_U32)out->offset[NA_CHAIN_GAME_MODEL_BATTLE], raw,
                 sizeof(raw)))
            battle_model = na_il2cpp_u64(raw);
    }
    if (!battle_model) {
        na_il2cpp_str_set(why, why_len,
                          "chain: GameModel has no field of class BattleModel");
        return out->resolved;
    }

    /* BattleModel -> BattleEntitiesModel and -> BattleCameraModel */
    if (k->battle_entities &&
        na_chain_hop_klass(read, ctx, battle_model, k->battle_entities, fi, fields,
                           field_cap, &out->offset[NA_CHAIN_BATTLE_ENTITIES],
                           out->field[NA_CHAIN_BATTLE_ENTITIES], NA_IL2CPP_MAX_NAME)) {
        out->object[NA_CHAIN_BATTLE_ENTITIES] = battle_model;
        out->resolved |= 1u << NA_CHAIN_BATTLE_ENTITIES;
        if (read(ctx, battle_model + (NA_U32)out->offset[NA_CHAIN_BATTLE_ENTITIES], raw,
                 sizeof(raw)))
            battle_entities = na_il2cpp_u64(raw);
    }
    if (k->camera_model &&
        na_chain_hop_klass(read, ctx, battle_model, k->camera_model, fi, fields, field_cap,
                           &out->offset[NA_CHAIN_BATTLE_CAMERA],
                           out->field[NA_CHAIN_BATTLE_CAMERA], NA_IL2CPP_MAX_NAME)) {
        out->object[NA_CHAIN_BATTLE_CAMERA] = battle_model;
        out->resolved |= 1u << NA_CHAIN_BATTLE_CAMERA;
    }
    if (!battle_entities) {
        na_il2cpp_str_set(why, why_len,
                          "chain: BattleModel has no field of class BattleEntitiesModel");
        return out->resolved;
    }

    /* BattleEntitiesModel -> WorldEntitiesModel */
    if (k->world_entities &&
        na_chain_hop_klass(read, ctx, battle_entities, k->world_entities, fi, fields,
                           field_cap, &out->offset[NA_CHAIN_BATTLE_WORLD],
                           out->field[NA_CHAIN_BATTLE_WORLD], NA_IL2CPP_MAX_NAME)) {
        out->object[NA_CHAIN_BATTLE_WORLD] = battle_entities;
        out->resolved |= 1u << NA_CHAIN_BATTLE_WORLD;
        if (read(ctx, battle_entities + (NA_U32)out->offset[NA_CHAIN_BATTLE_WORLD], raw,
                 sizeof(raw)))
            world_entities = na_il2cpp_u64(raw);
    }

    /* WorldEntitiesModel -> roster dictionary, BattleEntitiesModel -> all-entities
     * dictionary. Both are confirmed by the class of a value inside them, which
     * is the character class the anchors resolved. */
    if (k->character && dict) {
        if (world_entities &&
            na_chain_hop_dict(read, ctx, world_entities, class_name_off, k->character, dict,
                              fi, fields, field_cap,
                              &out->offset[NA_CHAIN_WORLD_CHARACTERS],
                              out->field[NA_CHAIN_WORLD_CHARACTERS], NA_IL2CPP_MAX_NAME)) {
            out->object[NA_CHAIN_WORLD_CHARACTERS] = world_entities;
            out->resolved |= 1u << NA_CHAIN_WORLD_CHARACTERS;
        }
        if (na_chain_hop_dict(read, ctx, battle_entities, class_name_off, k->character, dict,
                              fi, fields, field_cap,
                              &out->offset[NA_CHAIN_BATTLE_MODELS],
                              out->field[NA_CHAIN_BATTLE_MODELS], NA_IL2CPP_MAX_NAME)) {
            out->object[NA_CHAIN_BATTLE_MODELS] = battle_entities;
            out->resolved |= 1u << NA_CHAIN_BATTLE_MODELS;
        }
    }
    if (why && why_len && out->resolved != 0xFFu)
        na_il2cpp_str_cat(why, why_len, "chain: partial - unresolved stages keep the "
                                        "profile offsets");
    return out->resolved;
}

#endif /* NZL_NA_IL2CPP_CHAIN_H */
