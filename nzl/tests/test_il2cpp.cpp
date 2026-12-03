/* NZL Studio — host tests for the IL2CPP anchor resolver (na_il2cpp.h).
 *
 * What is exercised here is the whole path the overlay takes after an update
 * moved every RVA in the profile:
 *
 *   PE header  -> export directory -> one-line getter stubs -> field offsets
 *   domain     -> assemblies[]     -> assembly->image    -> image name match
 *   image      -> types[]          -> klass->name        -> wanted class
 *   klass      -> .data slot scan  -> paste-ready RVA in the profile
 *
 * The synthetic target mimics a real GameAssembly layout: a PE32+ image with
 * three sections and a real export directory, five decoded getters, thunks on
 * one variant, a heap with a decoy assembly (mscorlib) in front of the one that
 * matters, decoy class names ("GameModel" next to "Game"), an invalid pointer
 * inside the types array, a read budget that has to be respected, and two
 * builds whose field offsets differ so nothing can be hardcoded.
 *
 * What this does NOT prove: that a live ROB RUN build exports these names or
 * that the driver returns the pages. That needs the live probe; the header
 * prints exactly which step failed when it does not.
 */
#include "nzl/na_il2cpp.h"
#include "nzl/na_il2cpp_chain.h"
#include "nzl/na_profile_cache.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

using NA_I64_T = na_il2cpp_i64;

int failures = 0;
int checks = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    ++checks;                                                                  \
    if (!(cond)) {                                                             \
      std::printf("FAIL %s  (%s:%d)\n", #cond, __FILE__, __LINE__);            \
      ++failures;                                                              \
    }                                                                          \
  } while (false)

#define CHECK_EQ(a, b)                                                         \
  do {                                                                         \
    ++checks;                                                                  \
    const unsigned long long va_ = (unsigned long long)(a);                    \
    const unsigned long long vb_ = (unsigned long long)(b);                    \
    if (va_ != vb_) {                                                          \
      std::printf("FAIL %s == %s  (0x%llX != 0x%llX)  (%s:%d)\n", #a, #b, va_,  \
                  vb_, __FILE__, __LINE__);                                    \
      ++failures;                                                              \
    }                                                                          \
  } while (false)

/* ---- sparse synthetic address space ----------------------------------- */

struct Space {
  std::map<NA_U64, std::vector<NA_U8>> regions;

  NA_U8* add(NA_U64 base, NA_U64 size) {
    auto& v = regions[base];
    v.assign(size, 0);
    return v.data();
  }
  NA_U8* at(NA_U64 va, NA_U64 need) {
    auto it = regions.upper_bound(va);
    if (it == regions.begin()) return nullptr;
    --it;
    const NA_U64 base = it->first;
    if (va < base || va - base > it->second.size()) return nullptr;
    if (need > it->second.size() - (va - base)) return nullptr;
    return it->second.data() + (va - base);
  }
};

struct Reader {
  Space* space = nullptr;
  NA_U64 reads = 0;
  NA_U64 failures = 0;
};

int read_cb(void* ctx, NA_U64 va, void* out, NA_U32 size) {
  Reader* r = static_cast<Reader*>(ctx);
  if (!r || !out || !size) return 0;
  r->reads++;
  NA_U8* src = r->space->at(va, size);
  if (!src) {
    r->failures++;
    return 0;
  }
  std::memcpy(out, src, size);
  return 1;
}

void w16(NA_U8* p, NA_U32 off, NA_U32 v) {
  p[off + 0] = (NA_U8)(v & 0xFF);
  p[off + 1] = (NA_U8)((v >> 8) & 0xFF);
}
void w32(NA_U8* p, NA_U32 off, NA_U32 v) {
  for (int i = 0; i < 4; ++i) p[off + i] = (NA_U8)((v >> (8 * i)) & 0xFF);
}
void w64(NA_U8* p, NA_U32 off, NA_U64 v) {
  for (int i = 0; i < 8; ++i) p[off + i] = (NA_U8)((v >> (8 * i)) & 0xFF);
}
void wstr(NA_U8* p, NA_U32 off, const char* s) {
  while (*s) p[off++] = (NA_U8)*s++;
  p[off] = 0;
}

/* ---- geometry of the synthetic image ---------------------------------- */

constexpr NA_U64 kImageBase = 0x7FF000000000ull;
constexpr NA_U32 kRdataRva = 0x1000;
constexpr NA_U32 kTextRva = 0x2000;
constexpr NA_U32 kDataRva = 0x10000;
constexpr NA_U32 kImageSize = 0x20000;

constexpr NA_U64 kHeapBase = 0x200000000ull;
constexpr NA_U64 kHeapSize = 0x40000;
constexpr NA_U32 kDomainOff = 0x0000;
constexpr NA_U32 kAssembliesOff = 0x1000;
constexpr NA_U32 kAsmMscorlib = 0x2000;
constexpr NA_U32 kAsmCsharp = 0x2400;
constexpr NA_U32 kImageMscorlib = 0x6000;
constexpr NA_U32 kImageCsharp = 0x6100;
constexpr NA_U32 kTypesOff = 0x8000;
constexpr NA_U32 kKlassOff = 0x10000;
constexpr NA_U32 kKlassStride = 0x100;
constexpr NA_U32 kNamesOff = 0x30000;
constexpr NA_U32 kDomainGlobalRva = kDataRva + 0x100;
/* Ill2CppClass::fields arrived as a probe target, not as a profile value, so the
 * tests build a class layout the probe has to discover: fields array at
 * klass+0x28, sizeof(FieldInfo) 0x20, name at +0x00, offset int32 at +0x18. */
constexpr NA_U32 kKlassFieldsOff = 0x28;
constexpr NA_U32 kFieldStride = 0x20;
constexpr NA_U32 kFieldNameOff = 0x00;
constexpr NA_U32 kFieldOffsetOff = 0x18;
constexpr NA_U32 kFieldArraysOff = 0x24000;
constexpr NA_U32 kObjectsOff = 0x21000;
constexpr NA_U32 kSlotsRva = kDataRva + 0x200;
/* Five IL2CPP type getters plus the two FieldInfo getters. */
constexpr NA_U32 kExportCount = 7;

struct Layout {
  NA_U32 class_name_off = 0x10;
  NA_U32 image_name_off = 0x10;
  NA_U32 image_types_off = 0x18;
  NA_U32 image_count_off = 0x20;
  NA_U32 assembly_image_off = 0x18;
  NA_U32 domain_assemblies_off = 0x10;
  /* When set, il2cpp_image_get_name decodes to this field instead of the real
   * one: Il2CppImage keeps `name` and `nameNoExt` eight bytes apart and either
   * stub can be optimised into a plain load of the "wrong" one. */
  NA_U32 image_name_decode_off = 0;
  /* When set, the image declares this type count instead of the real one. */
  NA_U32 declared_count = 0;
  bool break_count_export = false;
  bool break_field_name_export = false;
  bool thunk_exports = false;
  bool strip_exports = false;
  bool break_class_name_export = false;
  bool break_types_export = false;
  /* A stub that decodes to +0 (indistinguishable from "field at offset 0"), the
   * shape the live build showed for il2cpp_image_get_name on 2026-12-02. */
  bool image_name_decode_zero = false;
};

const char* kAllNames[] = {"Object",          "Game",           "GameModel",
                           "BattleModel",     "BattleEntitiesModel",
                           "WorldEntitiesModel", "BattleCameraModel",
                           "BattleCharacterModel", "MonoBehaviour",
                           "PlayerModel",     "ObjectModel",    "HudModel"};
constexpr NA_U32 kAllNameCount = 12;

const char* kWanted[] = {"Game",           "GameModel",        "BattleModel",
                         "BattleEntitiesModel", "WorldEntitiesModel",
                         "BattleCameraModel", "BattleCharacterModel"};
constexpr NA_U32 kWantedCount = 7;

struct World {
  Space space;
  Reader reader;
  Layout layout;
  std::map<std::string, NA_U64> klass;   /* class name -> Il2CppClass*      */
  std::map<std::string, NA_U64> slot;    /* class name -> expected slot RVA */
  NA_U64 domain_va = 0;
  NA_U64 image_va = 0;
  NA_U32 stub_rva[kExportCount] = {0};
};

void build_world(World& w) {
  NA_U8* image = w.space.add(kImageBase, kImageSize);
  w.space.add(kHeapBase, kHeapSize);
  NA_U8* heap = w.space.at(kHeapBase, kHeapSize);
  const Layout& L = w.layout;

  /* ---- heap: names, classes, types, images, assemblies, domain ------ */
  NA_U32 name_cursor = kNamesOff;
  std::map<std::string, NA_U64> name_va;
  for (NA_U32 i = 0; i < kAllNameCount; ++i) {
    name_va[kAllNames[i]] = kHeapBase + name_cursor;
    wstr(heap, name_cursor, kAllNames[i]);
    name_cursor += (NA_U32)std::strlen(kAllNames[i]) + 1u;
    name_cursor = (name_cursor + 3u) & ~3u;
  }
  wstr(heap, name_cursor, "mscorlib.dll");
  const NA_U64 mscorlib_name = kHeapBase + name_cursor;
  name_cursor += 13;
  wstr(heap, name_cursor, "Assembly-CSharp.dll");
  const NA_U64 csharp_name = kHeapBase + name_cursor;
  name_cursor += 20;
  wstr(heap, name_cursor, "Assembly-CSharp");
  const NA_U64 csharp_name_noext = kHeapBase + name_cursor;
  name_cursor += 17;
  wstr(heap, name_cursor, "mscorlib");
  const NA_U64 mscorlib_name_noext = kHeapBase + name_cursor;
  name_cursor += 9;

  for (NA_U32 i = 0; i < kAllNameCount; ++i) {
    const NA_U64 klass_va = kHeapBase + kKlassOff + i * kKlassStride;
    w.klass[kAllNames[i]] = klass_va;
    /* First qword of an Il2CppClass is its own image pointer; a wrong name
     * offset must not accidentally land on a heap pointer that reads as a
     * printable string, so +0x00 stays a pointer to the image object. */
    w64(heap, (NA_U32)(klass_va - kHeapBase) + 0, kHeapBase + kImageCsharp);
    w64(heap, (NA_U32)(klass_va - kHeapBase) + L.class_name_off, name_va[kAllNames[i]]);
  }

  /* types array: index 1 is an invalid pointer on purpose, the tail is zero */
  const NA_U32 type_index[kAllNameCount] = {0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  for (NA_U32 i = 0; i < 16; ++i) w64(heap, kTypesOff + i * 8u, 0);
  for (NA_U32 i = 0; i < kAllNameCount; ++i)
    w64(heap, kTypesOff + type_index[i] * 8u, w.klass[kAllNames[i]]);
  w64(heap, kTypesOff + 1 * 8u, 0x1234ull);   /* not a heap pointer */
  w64(heap, kTypesOff + 14 * 8u, 0);
  w64(heap, kTypesOff + 15 * 8u, 0);

  /* images */
  const NA_U32 decode_name_off =
      L.image_name_decode_off ? L.image_name_decode_off : L.image_name_off;
  w64(heap, kImageMscorlib + L.image_name_off, mscorlib_name);
  w32(heap, kImageMscorlib + L.image_count_off, 1);
  w64(heap, kImageCsharp + L.image_name_off, csharp_name);
  w64(heap, kImageCsharp + L.image_types_off, kHeapBase + kTypesOff);
  w32(heap, kImageCsharp + L.image_count_off, L.declared_count ? L.declared_count : 16);
  w64(heap, kImageCsharp + 0, 0);
  if (decode_name_off != L.image_name_off) {
    /* the field the stub really loads: a plausible string that is NOT the
     * image name the caller asks for */
    w64(heap, kImageCsharp + decode_name_off, csharp_name_noext);
    w64(heap, kImageMscorlib + decode_name_off, mscorlib_name_noext);
  }

  /* assemblies, mscorlib first so the walk has to reject it by name */
  w64(heap, kAsmMscorlib + L.assembly_image_off, kHeapBase + kImageMscorlib);
  w64(heap, kAsmCsharp + L.assembly_image_off, kHeapBase + kImageCsharp);

  /* assemblies[] array */
  w64(heap, kAssembliesOff + 0 * 8u, kHeapBase + kAsmMscorlib);
  w64(heap, kAssembliesOff + 1 * 8u, kHeapBase + kAsmCsharp);
  w64(heap, kAssembliesOff + 2 * 8u, 0);

  /* domain: a decoy self pointer first, the real array at its offset */
  w.domain_va = kHeapBase + kDomainOff;
  w64(heap, kDomainOff + 0 * 8u, kHeapBase + kDomainOff);
  w64(heap, kDomainOff + L.domain_assemblies_off, kHeapBase + kAssembliesOff);
  w.image_va = kHeapBase + kImageCsharp;

  /* .data: one slot per wanted class, plus a decoy slot for "Object" */
  w64(image, kSlotsRva - 0x80, w.klass["Object"]);
  for (NA_U32 i = 0; i < kWantedCount; ++i) {
    const NA_U32 rva = kSlotsRva + i * 8u;
    w.slot[kWanted[i]] = rva;
    w64(image, rva, w.klass[kWanted[i]]);
  }
  /* domain global: holds the Il2CppDomain* the runtime stored */
  w64(image, kDomainGlobalRva, w.domain_va);

  /* ---- PE headers -------------------------------------------------- */
  image[0] = 'M';
  image[1] = 'Z';
  const NA_U32 nt_off = 0x80;
  w32(image, 0x3C, nt_off);
  image[nt_off + 0] = 'P';
  image[nt_off + 1] = 'E';
  image[nt_off + 2] = 0;
  image[nt_off + 3] = 0;
  w16(image, nt_off + 4 + 0, 0x8664);   /* machine: x64 */
  w16(image, nt_off + 4 + 2, 3);        /* 3 sections   */
  w16(image, nt_off + 4 + 16, 0xF0);    /* SizeOfOptionalHeader */
  const NA_U32 opt = nt_off + 4 + 20;
  w16(image, opt + 0, 0x20B);           /* PE32+ */
  w32(image, opt + 56, kImageSize);     /* SizeOfImage */
  if (!L.strip_exports) {
    w32(image, opt + 112 + 0, kRdataRva);   /* export directory RVA  */
    w32(image, opt + 112 + 4, 0x200);       /* export directory size */
  }
  NA_U32 sec = opt + 0xF0;
  wstr(image, sec + 0, ".rdata");
  w32(image, sec + 8, 0x1000);
  w32(image, sec + 12, kRdataRva);
  w32(image, sec + 36, 0x40000040);
  sec += 40;
  wstr(image, sec + 0, ".text");
  w32(image, sec + 8, 0x2000);
  w32(image, sec + 12, kTextRva);
  w32(image, sec + 36, 0x60000020);
  sec += 40;
  wstr(image, sec + 0, ".data");
  w32(image, sec + 8, 0x10000);
  w32(image, sec + 12, kDataRva);
  w32(image, sec + 36, 0xC0000040);      /* read/write, not executable */
  if (L.strip_exports) return;

  /* ---- export directory -------------------------------------------- */
  const NA_U32 dir = kRdataRva + 0x00;
  const NA_U32 funcs = kRdataRva + 0x40;
  const NA_U32 names = kRdataRva + 0x80;
  const NA_U32 ords = kRdataRva + 0xC0;
  const NA_U32 dll_name = kRdataRva + 0x1C0;
  const NA_U32 strtab = kRdataRva + 0x200;
  wstr(image, dll_name, "GameAssembly.dll");
  w32(image, dir + 12, dll_name);
  w32(image, dir + 16, 1);               /* OrdinalBase */
  w32(image, dir + 20, kExportCount);    /* NumberOfFunctions */
  w32(image, dir + 24, kExportCount);    /* NumberOfNames */
  w32(image, dir + 28, funcs);
  w32(image, dir + 32, names);
  w32(image, dir + 36, ords);

  /* ---- getter stubs ------------------------------------------------- */
  const char* export_names[kExportCount] = {
      "il2cpp_class_get_name", "il2cpp_image_get_name", "il2cpp_image_get_class",
      "il2cpp_image_get_class_count", "il2cpp_domain_get", "il2cpp_field_get_name",
      "il2cpp_field_get_offset"};
  NA_U32 cursor = kTextRva + 0x1000;
  NA_U32 str_cursor = strtab;
  for (NA_U32 i = 0; i < kExportCount; ++i) {
    w32(image, names + i * 4u, str_cursor);
    wstr(image, str_cursor, export_names[i]);
    str_cursor += (NA_U32)std::strlen(export_names[i]) + 1u;
    str_cursor = (str_cursor + 1u) & ~1u;
    w16(image, ords + i * 2u, i);
    w.stub_rva[i] = cursor;
    cursor += 0x40;
  }
  /* The synthetic image is laid out so that byte offset == RVA. */
  auto emit = [&](NA_U32 rva, const NA_U8* bytes, NA_U32 n) {
    for (NA_U32 k = 0; k < n; ++k) image[rva + k] = bytes[k];
  };
  auto mov_field = [](NA_U32 off, NA_U8* out) -> NA_U32 {
    if (off <= 0x7F) {
      out[0] = 0x48;
      out[1] = 0x8B;
      out[2] = 0x41;
      out[3] = (NA_U8)off;
      out[4] = 0xC3;
      return 5;
    }
    out[0] = 0x48;
    out[1] = 0x8B;
    out[2] = 0x81;
    out[3] = (NA_U8)(off & 0xFF);
    out[4] = (NA_U8)((off >> 8) & 0xFF);
    out[5] = (NA_U8)((off >> 16) & 0xFF);
    out[6] = (NA_U8)((off >> 24) & 0xFF);
    out[7] = 0xC3;
    return 8;
  };
  NA_U8 code[16] = {0};
  /* il2cpp_class_get_name */
  if (L.break_class_name_export) {
    code[0] = 0x31;
    code[1] = 0xC0;
    code[2] = 0xC3;
    emit(w.stub_rva[0], code, 3);
  } else {
    emit(w.stub_rva[0], code, mov_field(L.class_name_off, code));
  }
  /* il2cpp_image_get_name. `decode_off == 0` means "this prologue is not
   * decodable": emit `mov rax,[rcx]` (still a field, but at +0) so the decoder
   * reports a 0 displacement exactly as it does on the live build. A `mov` with
   * disp8 0 would be the same bytes, so the zero displacement is what the
   * production code has to reject, not something the fixture can hide. */
  emit(w.stub_rva[1], code,
       mov_field(L.image_name_decode_zero ? 0u
                 : (L.image_name_decode_off ? L.image_name_decode_off : L.image_name_off),
                 code));
  /* il2cpp_image_get_class: mov rax,[rcx+N]; mov rax,[rax+rdx*8]; ret */
  {
    const NA_U8 second[6] = {0x48, 0x8B, 0x44, 0xD0, 0x08, 0xC3};
    NA_U32 n = 0;
    if (L.image_types_off <= 0x7F) {
      code[0] = 0x48;
      code[1] = 0x8B;
      code[2] = 0x41;
      code[3] = (NA_U8)L.image_types_off;
      n = 4;
    } else {
      code[0] = 0x48;
      code[1] = 0x8B;
      code[2] = 0x81;
      w32(code, 3, L.image_types_off);
      n = 7;
    }
    for (NA_U32 k = 0; k < 6; ++k) code[n + k] = second[k];
    if (L.break_types_export) {
      code[0] = 0x31;
      code[1] = 0xC0;
      code[2] = 0xC3;
      emit(w.stub_rva[2], code, 3);
    } else {
      emit(w.stub_rva[2], code, n + 6);
    }
  }
  /* il2cpp_image_get_class_count: mov eax,[rcx+N]; ret */
  {
    if (L.break_count_export) {
      code[0] = 0x31;
      code[1] = 0xC0;
      code[2] = 0xC3;
      emit(w.stub_rva[3], code, 3);
    } else {
      code[0] = 0x8B;
      code[1] = 0x41;
      code[2] = (NA_U8)L.image_count_off;
      code[3] = 0xC3;
      emit(w.stub_rva[3], code, 4);
    }
  }
  /* il2cpp_domain_get: mov rax,[rip+disp32]; ret */
  {
    const NA_U32 rva = w.stub_rva[4];
    const NA_U64 insn_va = kImageBase + rva + 7u;                  /* after the mov */
    const NA_U64 global_va = kImageBase + kDomainGlobalRva;
    const NA_U32 disp = (NA_U32)(NA_I32)(NA_I64_T)(global_va - insn_va);
    code[0] = 0x48;
    code[1] = 0x8B;
    code[2] = 0x05;
    w32(code, 3, disp);
    code[7] = 0xC3;
    emit(rva, code, 8);
  }

  /* il2cpp_field_get_name: mov rax,[rcx+N]; ret */
  {
    if (L.break_field_name_export) {
      code[0] = 0x31;
      code[1] = 0xC0;
      code[2] = 0xC3;
      emit(w.stub_rva[5], code, 3);
    } else {
      emit(w.stub_rva[5], code, mov_field(kFieldNameOff, code));
    }
  }
  /* il2cpp_field_get_offset: mov eax,[rcx+N]; ret */
  {
    code[0] = 0x8B;
    code[1] = 0x41;
    code[2] = (NA_U8)kFieldOffsetOff;
    code[3] = 0xC3;
    emit(w.stub_rva[6], code, 4);
  }

  /* The functions array points at the stubs, or at E9 thunks to them. */
  if (L.thunk_exports) {
    NA_U32 thunk_rva = kTextRva + 0x1D00;
    for (NA_U32 i = 0; i < kExportCount; ++i) {
      const NA_U64 from = kImageBase + thunk_rva;
      const NA_U64 to = kImageBase + w.stub_rva[i];
      const NA_U32 rel = (NA_U32)(NA_I32)(NA_I64_T)((NA_I64_T)(to - (from + 5u)));
      code[0] = 0xE9;
      w32(code, 1, rel);
      image[thunk_rva + 0] = 0xE9;
      w32(image, thunk_rva + 1, rel);
      w32(image, funcs + i * 4u, thunk_rva);
      thunk_rva += 0x10;
    }
  } else {
    for (NA_U32 i = 0; i < kExportCount; ++i) w32(image, funcs + i * 4u, w.stub_rva[i]);
  }
}


/* ---- fields and the object graph -------------------------------------- */

struct FieldSpec {
  const char* name;
  NA_I32 offset;
};

/* Field names per class. Each class needs six distinct printable names for the
 * probe to accept its field array, which is exactly the validation being
 * tested; the interesting field is not necessarily the first one. */
const FieldSpec kGameFields[] = {{"Instance", 0x10}, {"GameModel", 0x28},
                                 {"_player", 0x30}, {"_world", 0x38},
                                 {"MatchState", 0x40}, {"_timer", 0x48}};
const FieldSpec kGameModelFields[] = {{"_battleModel", 0xD8}, {"_lobby", 0x20},
                                      {"_ui", 0x30},  {"_audio", 0x40},
                                      {"_settings", 0x50}, {"_match", 0x60}};
const FieldSpec kBattleModelFields[] = {{"_camera", 0x10}, {"_entities", 0x40},
                                        {"_state", 0x50},  {"_round", 0x58},
                                        {"_timer", 0x60},  {"_score", 0x68}};
const FieldSpec kBattleEntitiesFields[] = {{"_worldEntitiesModel", 0x18},
                                           {"_models", 0x50}, {"_count", 0x60},
                                           {"_nextId", 0x64}, {"_grid", 0x70},
                                           {"_events", 0x78}};
const FieldSpec kWorldEntitiesFields[] = {{"_battleCharacters", 0x18}, {"_props", 0x30},
                                          {"_cars", 0x38}, {"_loot", 0x40},
                                          {"_npcs", 0x48}, {"_doors", 0x50}};
const FieldSpec kCameraFields[] = {{"_transform", 0x10}, {"_fov", 0x20},
                                   {"_matrix", 0x30}, {"_near", 0x40},
                                   {"_far", 0x48}, {"_mode", 0x4C}};
const FieldSpec kCharacterFields[] = {{"_id", 0x10}, {"_transform", 0x18},
                                      {"_health", 0x20}, {"_armor", 0x28},
                                      {"_team", 0x30}, {"_dead", 0x38}};

constexpr NA_U32 kFieldSpecCount = 6;

struct Graph {
  NA_U64 game_klass = 0, game_model_klass = 0, battle_model_klass = 0;
  NA_U64 battle_entities_klass = 0, world_entities_klass = 0;
  NA_U64 camera_klass = 0, character_klass = 0, dict_klass = 0;
  NA_U64 game = 0, game_model = 0, battle_model = 0, battle_entities = 0;
  NA_U64 world_entities = 0, camera = 0, roster = 0, entries = 0, entry = 0;
  NA_U64 character = 0;
};

/* Interns a name string in the heap's text pool and remembers where it went. */
NA_U32 g_next_text = 0x34000;

NA_U32 intern_text(NA_U8* heap, std::map<std::string, NA_U32>& cursor,
                   const std::string& name) {
  auto it = cursor.find(name);
  if (it != cursor.end()) return it->second;
  const NA_U32 off = g_next_text;
  g_next_text += static_cast<NA_U32>(name.size()) + 1u;
  wstr(heap, off, name.c_str());
  cursor[name] = off;
  return off;
}

/* Writes `spec` as a FieldInfo array at heap+kFieldArraysOff+slot*0x400 and
 * points klass->fields at it. Eight entries, so the probe's "six distinct
 * printable names" rule has something to work with. */
void build_fields(NA_U8* heap, NA_U64 klass, NA_U32 slot, const FieldSpec* spec,
                  NA_U32 spec_count, std::map<std::string, NA_U32>& cursor) {
  const NA_U32 base = kFieldArraysOff + slot * 0x400;
  for (NA_U32 i = 0; i < 8; ++i) {
    const NA_U32 field_off = base + i * kFieldStride;
    char filler[32];
    std::string name;
    if (i < spec_count) {
      name = spec[i].name;
    } else {
      std::snprintf(filler, sizeof(filler), "filler%d", static_cast<int>(i));
      name = filler;
    }
    const NA_U32 text_off = intern_text(heap, cursor, name);
    w64(heap, field_off + kFieldNameOff, kHeapBase + text_off);
    w32(heap, field_off + kFieldOffsetOff,
        (NA_U32)(i < spec_count ? spec[i].offset : 0x100 + (NA_I32)i));
  }
  w64(heap, (NA_U32)(klass - kHeapBase) + kKlassFieldsOff, kHeapBase + base);
}

void build_object_graph(World& w, Graph& g, std::map<std::string, NA_U32>& cursor) {
  NA_U8* heap = w.space.at(kHeapBase, kHeapSize);
  g_next_text = 0x34000;
  cursor.clear();
  auto obj = [&](NA_U32 slot) { return kHeapBase + kObjectsOff + slot * 0x200; };

  g.game_klass = w.klass["Game"];
  g.game_model_klass = w.klass["GameModel"];
  g.battle_model_klass = w.klass["BattleModel"];
  g.battle_entities_klass = w.klass["BattleEntitiesModel"];
  g.world_entities_klass = w.klass["WorldEntitiesModel"];
  g.camera_klass = w.klass["BattleCameraModel"];
  g.character_klass = w.klass["BattleCharacterModel"];

  build_fields(heap, g.game_klass, 0, kGameFields, kFieldSpecCount, cursor);
  build_fields(heap, g.game_model_klass, 1, kGameModelFields, kFieldSpecCount, cursor);
  build_fields(heap, g.battle_model_klass, 2, kBattleModelFields, kFieldSpecCount, cursor);
  build_fields(heap, g.battle_entities_klass, 3, kBattleEntitiesFields, kFieldSpecCount,
               cursor);
  build_fields(heap, g.world_entities_klass, 4, kWorldEntitiesFields, kFieldSpecCount,
               cursor);
  build_fields(heap, g.camera_klass, 5, kCameraFields, kFieldSpecCount, cursor);
  build_fields(heap, g.character_klass, 6, kCharacterFields, kFieldSpecCount, cursor);

  /* Dictionary`2 class: only the name matters, the hop confirms it by the class
   * of a value inside the dictionary. */
  g.dict_klass = kHeapBase + kKlassOff + 0x20 * kKlassStride;
  const NA_U32 dict_name_off = intern_text(heap, cursor, "Dictionary`2");
  w64(heap, (NA_U32)(g.dict_klass - kHeapBase) + 0x10, kHeapBase + dict_name_off);

  g.game = obj(0);
  g.game_model = obj(1);
  g.battle_model = obj(2);
  g.battle_entities = obj(3);
  g.world_entities = obj(4);
  g.camera = obj(5);
  g.roster = obj(6);
  g.entries = obj(7);
  g.entry = obj(8);
  g.character = obj(9);

  w64(heap, (NA_U32)(g.game - kHeapBase), g.game_klass);
  w64(heap, (NA_U32)(g.game - kHeapBase) + 0x28, g.game_model);
  w64(heap, (NA_U32)(g.game - kHeapBase) + 0x30, 0);       /* value-type hole */
  w64(heap, (NA_U32)(g.game - kHeapBase) + 0x38, 0x1234ull);

  w64(heap, (NA_U32)(g.game_model - kHeapBase), g.game_model_klass);
  w64(heap, (NA_U32)(g.game_model - kHeapBase) + 0xD8, g.battle_model);

  w64(heap, (NA_U32)(g.battle_model - kHeapBase), g.battle_model_klass);
  w64(heap, (NA_U32)(g.battle_model - kHeapBase) + 0x10, g.camera);
  w64(heap, (NA_U32)(g.battle_model - kHeapBase) + 0x40, g.battle_entities);

  w64(heap, (NA_U32)(g.battle_entities - kHeapBase), g.battle_entities_klass);
  w64(heap, (NA_U32)(g.battle_entities - kHeapBase) + 0x18, g.world_entities);
  w64(heap, (NA_U32)(g.battle_entities - kHeapBase) + 0x50, g.roster);

  w64(heap, (NA_U32)(g.world_entities - kHeapBase), g.world_entities_klass);
  w64(heap, (NA_U32)(g.world_entities - kHeapBase) + 0x18, g.roster);

  w64(heap, (NA_U32)(g.camera - kHeapBase), g.camera_klass);

  /* Dictionary: _entries at +0x18, _count at +0x20. The array carries length at
   * +0x18 and data at +0x20; Entry stride 0x18 with the value at +0x10. */
  w64(heap, (NA_U32)(g.roster - kHeapBase), g.dict_klass);
  w64(heap, (NA_U32)(g.roster - kHeapBase) + 0x18, g.entries);
  w32(heap, (NA_U32)(g.roster - kHeapBase) + 0x20, 1);
  w64(heap, (NA_U32)(g.entries - kHeapBase), w.klass["Object"]);
  w32(heap, (NA_U32)(g.entries - kHeapBase) + 0x18, 1);
  w64(heap, (NA_U32)(g.entries - kHeapBase) + 0x20, g.entry);
  w64(heap, (NA_U32)(g.entry - kHeapBase) + 0x10, g.character);
  w64(heap, (NA_U32)(g.character - kHeapBase), g.character_klass);
}

/* Parses the PE and measures the layout; returns the measurement count. */
NA_U32 prepare(World& w, na_il2cpp_pe& pe, na_il2cpp_layout& L, char* why, NA_U32 why_len) {
  w.reader.space = &w.space;
  if (!na_il2cpp_pe_parse(read_cb, &w.reader, kImageBase, &pe, why, why_len)) return 0;
  return na_il2cpp_measure(read_cb, &w.reader, kImageBase, &pe, &L, why, why_len);
}

/* ---- tests ------------------------------------------------------------ */

void test_layout_a() {
  std::printf("-- layout A: stock offsets, exports in place\n");
  World w;
  build_world(w);
  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  const NA_U32 got = prepare(w, pe, L, why, sizeof(why));
  if (got != 5u) std::printf("   [why] %s\n", why);
  CHECK_EQ(pe.size_of_image, kImageSize);
  CHECK_EQ(pe.num_sections, 3u);
  CHECK_EQ(got, 5u);
  CHECK_EQ(L.class_name_off, 0x10u);
  CHECK_EQ(L.image_name_off, 0x10u);
  CHECK_EQ(L.image_types_off, 0x18u);
  CHECK_EQ(L.image_type_count_off, 0x20u);
  CHECK_EQ(L.domain_va, w.domain_va);
  CHECK(L.class_name_evidence == NA_IL2CPP_EV_EXPORT_DECODE);

  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why, sizeof(why)));
  CHECK_EQ(L.image_va, w.image_va);
  CHECK_EQ(L.assembly_image_off, w.layout.assembly_image_off);
  CHECK_EQ(L.domain_assemblies_off, w.layout.domain_assemblies_off);

  CHECK(na_il2cpp_calibrate_types(read_cb, &w.reader, &L, why, sizeof(why)));
  CHECK_EQ(L.class_name_off, w.layout.class_name_off);
  CHECK_EQ(L.image_types_off, w.layout.image_types_off);

  NA_U64 klasses[kWantedCount] = {0};
  const NA_U32 found = na_il2cpp_find_classes(read_cb, &w.reader, &L, kWanted, kWantedCount,
                                              klasses, 0, why, sizeof(why));
  CHECK_EQ(found, kWantedCount);
  for (NA_U32 i = 0; i < kWantedCount; ++i) {
    CHECK_EQ(klasses[i], w.klass[kWanted[i]]);
    if (klasses[i] != w.klass[kWanted[i]])
      std::printf("   %s -> 0x%llX, expected 0x%llX\n", kWanted[i],
                  (unsigned long long)klasses[i],
                  (unsigned long long)w.klass[kWanted[i]]);
  }
  /* "GameModel" must never satisfy "Game": exact, case-sensitive match. */
  CHECK(klasses[0] != w.klass["GameModel"]);

  NA_U64 slots[kWantedCount] = {0};
  CHECK_EQ(na_il2cpp_find_slot_rvas(read_cb, &w.reader, kImageBase, &pe, klasses,
                                    kWantedCount, slots, 0),
           kWantedCount);
  for (NA_U32 i = 0; i < kWantedCount; ++i) CHECK_EQ(slots[i], w.slot[kWanted[i]]);
  std::printf("   reads=%llu failed=%llu\n", (unsigned long long)w.reader.reads,
              (unsigned long long)w.reader.failures);
}

void test_layout_b_shifted() {
  std::printf("-- layout B: every field moved, exports behind E9 thunks\n");
  World w;
  w.layout.class_name_off = 0x18;
  w.layout.image_name_off = 0x08;
  w.layout.image_types_off = 0x20;
  w.layout.image_count_off = 0x2C;
  w.layout.assembly_image_off = 0x10;
  w.layout.domain_assemblies_off = 0x20;
  w.layout.thunk_exports = true;
  build_world(w);

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  CHECK_EQ(prepare(w, pe, L, why, sizeof(why)), 5u);
  CHECK_EQ(L.class_name_off, 0x18u);
  CHECK_EQ(L.image_name_off, 0x08u);
  CHECK_EQ(L.image_types_off, 0x20u);
  CHECK_EQ(L.image_type_count_off, 0x2Cu);
  CHECK_EQ(L.domain_va, w.domain_va);

  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why, sizeof(why)));
  CHECK_EQ(L.image_va, w.image_va);
  CHECK_EQ(L.assembly_image_off, 0x10u);
  CHECK_EQ(L.domain_assemblies_off, 0x20u);

  NA_U64 klasses[kWantedCount] = {0};
  CHECK_EQ(na_il2cpp_find_classes(read_cb, &w.reader, &L, kWanted, kWantedCount, klasses, 0,
                                  why, sizeof(why)),
           kWantedCount);
  for (NA_U32 i = 0; i < kWantedCount; ++i) CHECK_EQ(klasses[i], w.klass[kWanted[i]]);
}

void test_layout_c_export_broken() {
  std::printf("-- layout C: class-name and types getters are not decodable, probe decides\n");
  World w;
  w.layout.class_name_off = 0x18;
  w.layout.image_types_off = 0x28;
  w.layout.image_count_off = 0x38;
  w.layout.break_class_name_export = true;
  w.layout.break_types_export = true;
  build_world(w);

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  const NA_U32 got = prepare(w, pe, L, why, sizeof(why));
  CHECK(got >= 3u);                              /* name/types unusable       */
  CHECK(L.class_name_evidence == NA_IL2CPP_EV_NONE);
  CHECK(L.types_evidence == NA_IL2CPP_EV_NONE);

  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why, sizeof(why)));
  CHECK(na_il2cpp_calibrate_types(read_cb, &w.reader, &L, why, sizeof(why)));
  CHECK_EQ(L.class_name_off, 0x18u);
  CHECK_EQ(L.image_types_off, 0x28u);
  CHECK(L.class_name_evidence == NA_IL2CPP_EV_PROBE);
  CHECK(L.types_evidence == NA_IL2CPP_EV_PROBE);

  NA_U64 klasses[kWantedCount] = {0};
  CHECK_EQ(na_il2cpp_find_classes(read_cb, &w.reader, &L, kWanted, kWantedCount, klasses, 0,
                                  why, sizeof(why)),
           kWantedCount);
  for (NA_U32 i = 0; i < kWantedCount; ++i) CHECK_EQ(klasses[i], w.klass[kWanted[i]]);
}

void test_layout_d_no_exports() {
  std::printf("-- layout D: export directory stripped\n");
  World w;
  w.layout.strip_exports = true;
  build_world(w);

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  w.reader.space = &w.space;
  CHECK(na_il2cpp_pe_parse(read_cb, &w.reader, kImageBase, &pe, why, sizeof(why)));
  CHECK_EQ(pe.size_of_image, kImageSize);
  CHECK_EQ(pe.export_rva, 0u);
  CHECK_EQ(na_il2cpp_measure(read_cb, &w.reader, kImageBase, &pe, &L, why, sizeof(why)), 0u);
  CHECK(std::strstr(why, "export") != nullptr);
  CHECK(!na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why,
                              sizeof(why)));
  CHECK(std::strstr(why, "domain") != nullptr);
  CHECK_EQ(L.image_va, 0ull);
}


/* The digest exists because "domain walked" is a sentence, not evidence: it is
 * equally true of an unreadable domain and of a domain that points somewhere
 * this walk never visits. These checks pin the evidence, not a layout guess. */
void test_domain_digest() {
  std::printf("-- domain digest: bytes and pointers, not adjectives\n");
  World w;
  build_world(w);
  w.reader.space = &w.space;

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  CHECK_EQ(prepare(w, pe, L, why, sizeof(why)), 5u);

  na_il2cpp_digest dg{};
  na_il2cpp_digest_windows(read_cb, &w.reader, w.domain_va, &dg);
  CHECK_EQ(dg.domain_va, w.domain_va);
  CHECK_EQ(dg.readable, 0x60u);              /* the whole small window landed */
  /* The domain object starts with a self pointer (the fixture's decoy), which
   * is exactly the kind of entry that used to be mistaken for assemblies[]. */
  CHECK(na_il2cpp_heap_ptr(((NA_U64)dg.qwords[0]) | (w.domain_va & ~0xFFFFFFFFull)));
  CHECK_EQ(dg.targets[0], w.domain_va);
  CHECK_EQ(dg.target_read[0], 1u);

  /* An unreadable domain is reported as unreadable, not as an empty one. */
  na_il2cpp_digest dg2{};
  na_il2cpp_digest_windows(read_cb, &w.reader, 0x7FF0DEAD0000ull, &dg2);
  CHECK_EQ(dg2.readable, 0u);
  CHECK_EQ(dg2.targets[0], 0ull);

  /* A domain pointer with no readers at all must not be dereferenced. */
  na_il2cpp_digest dg3{};
  na_il2cpp_digest_windows(nullptr, nullptr, w.domain_va, &dg3);
  CHECK_EQ(dg3.readable, 0u);
}

/* Round 25g, from the owner's 2026-12-02 19:36 log:
 *
 *   [il2cpp] exports 3/5 (2 decoded to a field): class_name=+0x10 image_name=+0x0
 *            types=+0x0 type_count=+0x0 domain=0x1DFC9BE2FC0
 *   [il2cpp] image: domain walked, nothing named Assembly-CSharp.dll
 *
 * A getter whose prologue the decoder cannot read lands on "field at +0" and was
 * counted as a measurement. For Il2CppImage that is doubly wrong: +0 is
 * imageDefinition. Two things are pinned here - the decode of +0 is not evidence,
 * and image->types is still findable (six reads) when that getter is dead. */
void test_layout_g_zero_decode() {
  std::printf("-- layout G: image getters decode to +0; image and types are probed\n");
  World w;
  w.layout.image_name_decode_zero = true;   /* the decoder's "I cannot read this" */
  w.layout.image_name_off = 0x10;
  w.layout.break_types_export = true;
  build_world(w);
  w.reader.space = &w.space;

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  CHECK(na_il2cpp_pe_parse(read_cb, &w.reader, kImageBase, &pe, why, sizeof(why)));
  const NA_U32 got = na_il2cpp_measure(read_cb, &w.reader, kImageBase, &pe, &L, why,
                                       sizeof(why));
  CHECK(got >= 1u);                       /* the domain still counts */
  CHECK_EQ(L.image_name_off, 0u);         /* not accepted as +0 */
  CHECK(L.image_name_evidence == NA_IL2CPP_EV_NONE);
  CHECK_EQ(L.image_name_decode_zero, 1u);
  CHECK_EQ(L.image_types_off, 0u);
  CHECK(L.types_decode_zero == 1u || L.image_types_off == 0u);

  /* The image is still found: the probe pass does not need the decode. */
  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why,
                             sizeof(why)));
  CHECK_EQ(L.image_va, w.image_va);
  CHECK_EQ(L.image_name_off, 0x10u);
  CHECK(L.image_name_evidence == NA_IL2CPP_EV_PROBE);

  /* image->types found at a known offset, because the getter gave nothing. */
  NA_U64 klasses[kWantedCount] = {0};
  const NA_U32 found = na_il2cpp_find_classes(read_cb, &w.reader, &L, kWanted, kWantedCount,
                                              klasses, 0, why, sizeof(why));
  CHECK_EQ(found, kWantedCount);
  for (NA_U32 i = 0; i < kWantedCount; ++i) CHECK_EQ(klasses[i], w.klass[kWanted[i]]);
  CHECK(L.types_evidence == NA_IL2CPP_EV_PROBE);
}

/* The name offset is the third casualty of the same decoder: when
 * il2cpp_class_get_name decodes to +0 the classes are still findable by trying
 * the known layouts, because the walk requires an exact name match. */
void test_find_classes_without_name_offset() {
  std::printf("-- classes: a dead class-name getter does not end the walk\n");
  World w;
  w.layout.break_class_name_export = true;
  build_world(w);
  w.reader.space = &w.space;

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  CHECK(na_il2cpp_pe_parse(read_cb, &w.reader, kImageBase, &pe, why, sizeof(why)));
  CHECK(na_il2cpp_measure(read_cb, &w.reader, kImageBase, &pe, &L, why, sizeof(why)));
  CHECK_EQ(L.class_name_off, 0u);

  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why,
                             sizeof(why)));
  /* The world's class_name_off is 0x10 by default; the probe must reach it. */
  NA_U64 klasses[kWantedCount] = {0};
  const NA_U32 found = na_il2cpp_find_classes(read_cb, &w.reader, &L, kWanted, kWantedCount,
                                              klasses, 0, why, sizeof(why));
  CHECK_EQ(found, kWantedCount);
  for (NA_U32 i = 0; i < kWantedCount; ++i) CHECK_EQ(klasses[i], w.klass[kWanted[i]]);
}

/* The chain needs the FieldInfo layout, and until now that layout came only from
 * two exported getters. An update that changes the stub encoding leaves the class
 * arrays readable, and then "getters 0/2" must not end the session: the layout is
 * proved by the objects themselves - six printable, distinct field names, plus
 * small non-negative offsets. This is that path, on an image whose export
 * directory is gone. */
void test_field_layout_without_exports() {
  std::printf("-- FieldInfo without exports: the layout is probed out of the class\n");
  World w;
  w.layout.strip_exports = true;
  build_world(w);
  w.reader.space = &w.space;
  std::map<std::string, NA_U32> cursor;
  Graph g;
  build_object_graph(w, g, cursor);   // class objects + their FieldInfo arrays

  na_il2cpp_pe pe{};
  char why[256] = {0};
  CHECK(na_il2cpp_pe_parse(read_cb, &w.reader, kImageBase, &pe, why, sizeof(why)));
  CHECK_EQ(pe.export_rva, 0u);

  na_il2cpp_fieldinfo fi{};
  CHECK_EQ(na_il2cpp_measure_fieldinfo(read_cb, &w.reader, kImageBase, &pe, &fi), 0u);
  CHECK(fi.name_evidence == NA_IL2CPP_EV_NONE);

  /* No decoded evidence: the probe has to find array, stride, name and offset. */
  CHECK(na_il2cpp_probe_field_array(read_cb, &w.reader, w.klass["Game"], &fi, why,
                                    sizeof(why)));
  CHECK_EQ(fi.class_fields_off, kKlassFieldsOff);
  CHECK_EQ(fi.stride, kFieldStride);
  CHECK_EQ(fi.name_off, kFieldNameOff);
  CHECK_EQ(fi.offset_off, kFieldOffsetOff);
  CHECK(fi.class_fields_off != 0);

  /* And the layout is usable: the fields of the class come out with real names
   * (this is exactly what the chain resolver consumes). */
  na_il2cpp_field fields[NA_IL2CPP_MAX_FIELDS] = {};
  const NA_U32 dumped = na_il2cpp_dump_fields(read_cb, &w.reader, w.klass["Game"], &fi,
                                              fields, NA_IL2CPP_MAX_FIELDS);
  CHECK(dumped >= 6u);
  bool saw_game_model = false;
  for (NA_U32 i = 0; i < dumped; ++i)
    if (std::strcmp(fields[i].name, "GameModel") == 0 && fields[i].offset == 0x28)
      saw_game_model = true;
  CHECK(saw_game_model);
}

void test_budget_and_limits() {
  std::printf("-- budget, garbage and bounds\n");
  World w;
  build_world(w);
  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  CHECK_EQ(prepare(w, pe, L, why, sizeof(why)), 5u);
  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why, sizeof(why)));
  CHECK(na_il2cpp_calibrate_types(read_cb, &w.reader, &L, why, sizeof(why)));

  NA_U64 klasses[kWantedCount] = {0};
  why[0] = '\0';
  const NA_U32 partial = na_il2cpp_find_classes(read_cb, &w.reader, &L, kWanted, kWantedCount,
                                                klasses, 6u, why, sizeof(why));
  CHECK(partial < kWantedCount);
  CHECK(std::strstr(why, "not found") != nullptr);

  /* An image whose types pointer is not a heap pointer must be rejected, not
   * walked. */
  NA_U8* heap = w.space.at(kHeapBase, kHeapSize);
  w64(heap, kImageCsharp + L.image_types_off, 0x1234ull);
  why[0] = '\0';
  CHECK_EQ(na_il2cpp_find_classes(read_cb, &w.reader, &L, kWanted, kWantedCount, klasses, 0,
                                  why, sizeof(why)),
           0u);
  CHECK(std::strstr(why, "heap pointer") != nullptr);

  /* Decoder refusals: no [rcx+disp] mov, a ret first, a rip-relative mov. */
  {
    const NA_U8 nope[4] = {0x31, 0xC0, 0xC3, 0x90};
    NA_U32 off = 0xDEAD;
    CHECK_EQ(na_il2cpp_decode_field(nope, 4, &off), 0);
    CHECK_EQ(off, 0u);
    const NA_U8 rip[8] = {0x48, 0x8B, 0x05, 0x10, 0, 0, 0, 0xC3};
    CHECK_EQ(na_il2cpp_decode_field(rip, 8, &off), 0);
    const NA_U8 wide[8] = {0x48, 0x8B, 0x81, 0x40, 0x01, 0x00, 0x00, 0xC3};
    CHECK_EQ(na_il2cpp_decode_field(wide, 8, &off), 1);
    CHECK_EQ(off, 0x140u);
    const NA_U8 rex[5] = {0x4C, 0x8B, 0x41, 0x30, 0xC3};
    CHECK_EQ(na_il2cpp_decode_field(rex, 5, &off), 1);
    CHECK_EQ(off, 0x30u);
    const NA_U8 self[4] = {0x48, 0x8B, 0x01, 0xC3};
    CHECK_EQ(na_il2cpp_decode_field(self, 4, &off), 1);
    CHECK_EQ(off, 0u);
  }
  /* PE refusals */
  {
    Space s;
    NA_U8* junk = s.add(0x10000000ull, 0x2000);
    junk[0] = 'Z';
    junk[1] = 'M';
    Reader r;
    r.space = &s;
    na_il2cpp_pe pe2{};
    char why2[128] = {0};
    CHECK_EQ(na_il2cpp_pe_parse(read_cb, &r, 0x10000000ull, &pe2, why2, sizeof(why2)), 0);
    CHECK(std::strstr(why2, "MZ") != nullptr);
    /* unmapped base: the read fails and the reason says so */
    why2[0] = '\0';
    CHECK_EQ(na_il2cpp_pe_parse(read_cb, &r, 0x90000000ull, &pe2, why2, sizeof(why2)), 0);
    CHECK(std::strstr(why2, "DOS header") != nullptr);
  }
  /* Export lookup for a name that does not exist returns 0, not garbage. */
  {
    NA_U64 va = 0xDEAD;
    CHECK_EQ(na_il2cpp_export_va(read_cb, &w.reader, kImageBase, &pe, "il2cpp_nope", &va), 0);
    CHECK_EQ(va, 0ull);
  }
}

void test_layout_e_wrong_name_export() {
  std::printf("-- layout E: image_get_name decodes to nameNoExt, count export dead\n");
  World w;
  w.layout.image_name_off = 0x10;        /* real name            */
  w.layout.image_name_decode_off = 0x08; /* what the stub loads  */
  w.layout.image_types_off = 0x18;
  w.layout.image_count_off = 0x28;
  w.layout.break_count_export = true;
  build_world(w);

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  CHECK_EQ(prepare(w, pe, L, why, sizeof(why)), 4u);   /* count export is dead */
  CHECK_EQ(L.image_name_off, 0x08u);     /* decoded value, wrong on purpose */
  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why,
                             sizeof(why)));
  CHECK_EQ(L.image_va, w.image_va);
  CHECK_EQ(L.image_name_off, 0x10u);
  CHECK(L.image_name_evidence == NA_IL2CPP_EV_PROBE);

  NA_U64 klasses[kWantedCount] = {0};
  CHECK_EQ(na_il2cpp_find_classes(read_cb, &w.reader, &L, kWanted, kWantedCount, klasses, 0,
                                  why, sizeof(why)),
           kWantedCount);
  for (NA_U32 i = 0; i < kWantedCount; ++i) CHECK_EQ(klasses[i], w.klass[kWanted[i]]);
  CHECK(L.image_type_count_off != 0u);    /* probed, not decoded */
}

void test_layout_f_short_count() {
  std::printf("-- layout F: image declares four types, seven classes wanted\n");
  World w;
  w.layout.declared_count = 4;
  build_world(w);

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  CHECK_EQ(prepare(w, pe, L, why, sizeof(why)), 5u);
  CHECK_EQ(L.image_type_count_off, 0x20u);
  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why,
                             sizeof(why)));
  CHECK(na_il2cpp_calibrate_types(read_cb, &w.reader, &L, why, sizeof(why)));

  NA_U64 klasses[kWantedCount] = {0};
  /* The bounded walk stops after four entries and finds only two names; the
   * ceiling retry has to finish the job. */
  CHECK_EQ(na_il2cpp_find_classes(read_cb, &w.reader, &L, kWanted, kWantedCount, klasses, 0,
                                  why, sizeof(why)),
           kWantedCount);
  for (NA_U32 i = 0; i < kWantedCount; ++i) CHECK_EQ(klasses[i], w.klass[kWanted[i]]);
}

void test_fieldinfo_measure() {
  std::printf("-- FieldInfo: name/offset getters measured, class field array probed\n");
  World w;
  std::map<std::string, NA_U32> cursor;
  Graph g;
  build_world(w);
  build_object_graph(w, g, cursor);

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  CHECK_EQ(prepare(w, pe, L, why, sizeof(why)), 5u);
  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why,
                             sizeof(why)));
  CHECK(na_il2cpp_calibrate_types(read_cb, &w.reader, &L, why, sizeof(why)));

  na_il2cpp_fieldinfo fi{};
  CHECK_EQ(na_il2cpp_measure_fieldinfo(read_cb, &w.reader, kImageBase, &pe, &fi), 2u);
  CHECK_EQ(fi.name_off, kFieldNameOff);
  CHECK_EQ(fi.offset_off, kFieldOffsetOff);
  CHECK(fi.name_evidence == NA_IL2CPP_EV_EXPORT_DECODE);
  CHECK(fi.offset_evidence == NA_IL2CPP_EV_EXPORT_DECODE);
  CHECK_EQ(fi.class_fields_off, 0u);       /* not probed yet */

  CHECK(na_il2cpp_probe_field_array(read_cb, &w.reader, g.game_klass, &fi, why,
                                    sizeof(why)));
  CHECK_EQ(fi.class_fields_off, kKlassFieldsOff);
  CHECK_EQ(fi.stride, kFieldStride);
  CHECK(fi.stride_evidence == NA_IL2CPP_EV_PROBE);

  na_il2cpp_field fields[NA_IL2CPP_MAX_FIELDS] = {};
  const NA_U32 dumped = na_il2cpp_dump_fields(read_cb, &w.reader, g.game_klass, &fi,
                                              fields, NA_IL2CPP_MAX_FIELDS);
  CHECK_EQ(dumped, 8u);
  CHECK(std::strcmp(fields[1].name, "GameModel") == 0);
  CHECK_EQ(fields[1].offset, 0x28);

  /* A class with no field array (the dictionary stand-in) must be rejected, not
   * walked into whatever follows it. */
  na_il2cpp_fieldinfo bad = fi;
  bad.class_fields_off = 0;
  bad.stride = 0;
  bad.name_evidence = NA_IL2CPP_EV_NONE;
  CHECK(!na_il2cpp_probe_field_array(read_cb, &w.reader, g.dict_klass + 0x3000, &bad,
                                     why, sizeof(why)));
}



/* The scan side: a class object found by scanning has no trusted name offset, so
 * the offset has to come out of the object itself. "0 of 7 classes found by name"
 * after a full image scan is what a wrong offset looks like from outside. */
void test_class_name_any() {
  std::printf("-- class name scan: the offset comes out of the object, not the profile\n");
  World w;
  w.layout.class_name_off = 0x18;
  build_world(w);
  w.reader.space = &w.space;

  NA_U32 candidates[NA_IL2CPP_NAME_OFF_CANDIDATES] = {};
  na_il2cpp_name_off_candidates(candidates);
  char name[NA_IL2CPP_MAX_NAME] = {};
  NA_U32 off = 0;

  CHECK(na_il2cpp_class_name_any(read_cb, &w.reader, w.klass["Game"], candidates,
                                 NA_IL2CPP_NAME_OFF_CANDIDATES, "Game", name, sizeof(name), &off));
  CHECK_EQ(off, 0x18u);
  CHECK(std::strcmp(name, "Game") == 0);

  /* Wrong expectation: no match, but the name that *was* read comes back with the
   * offset it came from, so the log can say which offset lied. */
  name[0] = '\0';
  off = 0;
  CHECK(!na_il2cpp_class_name_any(read_cb, &w.reader, w.klass["Game"], candidates,
                                  NA_IL2CPP_NAME_OFF_CANDIDATES, "BattleModel", name,
                                  sizeof(name), &off));
  CHECK_EQ(off, 0x18u);
  CHECK(std::strcmp(name, "Game") == 0);

  /* Every class of the synthetic image is found by the same rule. */
  for (const char* wanted : kWanted) {
    name[0] = '\0';
    off = 0;
    CHECK(na_il2cpp_class_name_any(read_cb, &w.reader, w.klass[wanted], candidates,
                                   NA_IL2CPP_NAME_OFF_CANDIDATES, wanted, name, sizeof(name),
                                   &off));
    CHECK_EQ(off, 0x18u);
  }

  /* A pointer that is not a class object must not produce a name. */
  name[0] = '\0';
  off = 0;
  CHECK(!na_il2cpp_class_name_any(read_cb, &w.reader, 0, candidates,
                                  NA_IL2CPP_NAME_OFF_CANDIDATES, "Game", name, sizeof(name), &off));
  CHECK(!na_il2cpp_class_name_any(read_cb, &w.reader, kHeapBase + 0x3F000, candidates,
                                  NA_IL2CPP_NAME_OFF_CANDIDATES, "Game", name, sizeof(name), &off));
  CHECK_EQ(name[0], '\0');
}

/* Round 25f, from the owner's 2026-12-02 log:
 *
 *   [classes] candidate klass=0x7FFF48636898 slot rva=0x81994A0 name at +0x10 = "MO3"
 *
 * and the histogram that followed it (+0x10:11146, +0x20:11466, +0x40:8927). A
 * three-character printable string is not a class name; treating one as a name
 * both invents evidence and makes every candidate look like a hit on some
 * offset. These two checks pin the rule that replaced it. */
void test_identifier_filter() {
  std::printf("-- identifiers: three printable bytes are not a class name\n");
  char buf[NA_IL2CPP_MAX_NAME];
  std::memset(buf, 0, sizeof(buf));

  /* What the live scan reported as names. The character filter rejects the two
   * with punctuation; "MO3" is three characters and only the length rule used by
   * the scan (four, when there is no expected name) throws it out. */
  CHECK_EQ(na_il2cpp_ident_len("MO3", 32, 4), 0u);
  CHECK_EQ(na_il2cpp_ident_len("MO3", 32, 3), 3u);
  CHECK_EQ(na_il2cpp_ident_len("J}U", 32, 3), 0u);
  CHECK_EQ(na_il2cpp_ident_len("b]3", 32, 3), 0u);

  /* Real names, including the ones Il2Cpp actually generates. */
  CHECK_EQ(na_il2cpp_ident_len("Game", 32, 3), 4u);
  CHECK_EQ(na_il2cpp_ident_len("BattleEntitiesModel", 64, 3), 19u);
  CHECK_EQ(na_il2cpp_ident_len("<>c__DisplayClass0_0", 64, 3), 20u);
  CHECK_EQ(na_il2cpp_ident_len("List`1", 32, 3), 6u);
  CHECK_EQ(na_il2cpp_ident_len("PlayerController", 64, 3), 16u);

  /* A run of ASCII that is not an identifier at all. */
  CHECK_EQ(na_il2cpp_ident_len("   ", 32, 3), 0u);
}

/* The scan asks "which offset holds this object's name" with no expected string,
 * so it must not answer with the first printable qword it trips over. */
void test_class_name_any_prefers_longest() {
  std::printf("-- class name scan: longest candidate wins, not the first one\n");
  World w;
  w.layout.class_name_off = 0x18;
  build_world(w);
  w.reader.space = &w.space;

  /* Put a short printable string at +0x10, ahead of the real name at +0x18, and
   * point `Game`'s slot at it: the old code returned "+0x10 = mo3" and stopped. */
  const NA_U32 mo3 = 0x3F800;
  NA_U8* heap = w.space.at(kHeapBase, kHeapSize);
  wstr(heap, mo3, "mo3");
  w64(heap, (NA_U32)(w.klass["Game"] - kHeapBase) + 0x10, kHeapBase + mo3);

  NA_U32 candidates[NA_IL2CPP_NAME_OFF_CANDIDATES] = {};
  na_il2cpp_name_off_candidates(candidates);
  char name[NA_IL2CPP_MAX_NAME] = {};
  NA_U32 off = 0;
  CHECK(!na_il2cpp_class_name_any(read_cb, &w.reader, w.klass["Game"], candidates,
                                  NA_IL2CPP_NAME_OFF_CANDIDATES, nullptr, name, sizeof(name),
                                  &off));
  CHECK_EQ(off, 0x18u);
  CHECK(std::strcmp(name, "Game") == 0);

  /* With an expectation, the short decoy must not answer for it either. */
  name[0] = '\0';
  off = 0;
  CHECK(na_il2cpp_class_name_any(read_cb, &w.reader, w.klass["Game"], candidates,
                                 NA_IL2CPP_NAME_OFF_CANDIDATES, "Game", name, sizeof(name),
                                 &off));
  CHECK_EQ(off, 0x18u);
}

/* "Profile class check failed: Game" was the owner's entire report after the
 * 2026-12-01 patch. Two faults print it and they need opposite fixes, so the
 * sweep tells them apart with reads only: the slot can be right while
 * Il2CppClass::name moved. This pins both halves. */
void test_class_name_sweep() {
  std::printf("-- class name sweep: the slot can be right while Il2CppClass::name moved\n");
  World w;
  w.layout.class_name_off = 0x18;          /* name moved from 0x10, slot unchanged */
  build_world(w);
  w.reader.space = &w.space;               /* prepare() does this; a sweep alone does not */

  NA_U32 candidates[NA_IL2CPP_NAME_OFF_CANDIDATES] = {};
  na_il2cpp_name_off_candidates(candidates);
  CHECK_EQ(candidates[0], 0x10u);          /* profile value first */
  CHECK_EQ(candidates[1], 0x18u);

  NA_U32 found = 0;
  CHECK(na_il2cpp_sweep_class_name_off(read_cb, &w.reader, w.klass["Game"], candidates,
                                       NA_IL2CPP_NAME_OFF_CANDIDATES, "Game", &found));
  CHECK_EQ(found, 0x18u);
  /* The name is not "GameModel": exact, case-sensitive. */
  found = 0;
  CHECK(!na_il2cpp_sweep_class_name_off(read_cb, &w.reader, w.klass["GameModel"], candidates,
                                        NA_IL2CPP_NAME_OFF_CANDIDATES, "Game", &found));
  CHECK_EQ(found, 0u);
  CHECK(!na_il2cpp_sweep_class_name_off(read_cb, &w.reader, 0, candidates,
                                        NA_IL2CPP_NAME_OFF_CANDIDATES, "Game", &found));
  CHECK(!na_il2cpp_sweep_class_name_off(read_cb, &w.reader, w.klass["Game"], candidates,
                                        NA_IL2CPP_NAME_OFF_CANDIDATES, "", &found));
  /* A candidate list of zeros and of absurd offsets must not read anything. */
  const NA_U32 junk[3] = {0, 0x10000u, 0xFFFFFFFFu};
  CHECK(!na_il2cpp_sweep_class_name_off(read_cb, &w.reader, w.klass["Game"], junk, 3, "Game",
                                        &found));
  /* Stock layout: the first candidate is the answer. */
  World stock;
  build_world(stock);
  stock.reader.space = &stock.space;
  CHECK(na_il2cpp_sweep_class_name_off(read_cb, &stock.reader, stock.klass["Game"], candidates,
                                       NA_IL2CPP_NAME_OFF_CANDIDATES, "Game", &found));
  CHECK_EQ(found, 0x10u);
  CHECK(na_il2cpp_text_equal("Game", "Game"));
  CHECK(!na_il2cpp_text_equal("Game", "GameModel"));
  CHECK(!na_il2cpp_text_equal("game", "Game"));
}

void test_chain_resolve() {
  std::printf("-- chain: every hop confirmed by the class of its target\n");
  World w;
  std::map<std::string, NA_U32> cursor;
  Graph g;
  build_world(w);
  build_object_graph(w, g, cursor);

  na_il2cpp_pe pe{};
  na_il2cpp_layout L{};
  char why[256] = {0};
  CHECK_EQ(prepare(w, pe, L, why, sizeof(why)), 5u);
  CHECK(na_il2cpp_find_image(read_cb, &w.reader, &L, "Assembly-CSharp.dll", why,
                             sizeof(why)));
  CHECK(na_il2cpp_calibrate_types(read_cb, &w.reader, &L, why, sizeof(why)));

  na_il2cpp_fieldinfo fi{};
  CHECK_EQ(na_il2cpp_measure_fieldinfo(read_cb, &w.reader, kImageBase, &pe, &fi), 2u);
  /* One probe of the class layout is enough for every class in the process: the
   * array offset and sizeof(FieldInfo) are properties of the build, not of the
   * class. */
  CHECK(na_il2cpp_probe_field_array(read_cb, &w.reader, g.game_klass, &fi, why,
                                    sizeof(why)));

  na_chain_klasses k{};
  k.game = g.game_klass;
  k.game_model = g.game_model_klass;
  k.battle_model = g.battle_model_klass;
  k.battle_entities = g.battle_entities_klass;
  k.world_entities = g.world_entities_klass;
  k.camera_model = g.camera_klass;
  k.character = g.character_klass;

  na_chain_dict dict{};
  dict.entries_off = 0x18;
  dict.count_off = 0x20;
  dict.array_length_off = 0x18;
  dict.array_data_off = 0x20;
  dict.entry_stride = 0x18;
  dict.entry_value_off = 0x10;

  na_il2cpp_field fields[NA_IL2CPP_MAX_FIELDS] = {};
  na_chain_result r{};
  const NA_U32 resolved = na_chain_resolve(read_cb, &w.reader, g.game, &k, L.class_name_off,
                                           &dict, &fi, fields, NA_IL2CPP_MAX_FIELDS, &r,
                                           why, sizeof(why));
  CHECK_EQ(resolved, 0x7Fu);
  CHECK_EQ(r.offset[NA_CHAIN_GAME_GAME_MODEL], 0x28);
  CHECK(std::strcmp(r.field[NA_CHAIN_GAME_GAME_MODEL], "GameModel") == 0);
  CHECK_EQ(r.offset[NA_CHAIN_GAME_MODEL_BATTLE], 0xD8);
  CHECK(std::strcmp(r.field[NA_CHAIN_GAME_MODEL_BATTLE], "_battleModel") == 0);
  CHECK_EQ(r.offset[NA_CHAIN_BATTLE_ENTITIES], 0x40);
  CHECK_EQ(r.offset[NA_CHAIN_BATTLE_CAMERA], 0x10);
  CHECK_EQ(r.offset[NA_CHAIN_BATTLE_WORLD], 0x18);
  CHECK_EQ(r.offset[NA_CHAIN_WORLD_CHARACTERS], 0x18);
  CHECK_EQ(r.offset[NA_CHAIN_BATTLE_MODELS], 0x50);

  /* A chain that does not reach BattleModel must stop with the stage named and
   * must not report the later hops. */
  World broken;
  std::map<std::string, NA_U32> cursor2;
  Graph g2;
  build_world(broken);
  build_object_graph(broken, g2, cursor2);
  broken.reader.space = &broken.space;
  w64(broken.space.at(kHeapBase, kHeapSize), (NA_U32)(g2.game_model - kHeapBase) + 0xD8,
      0x1234ull);
  na_chain_result r2{};
  why[0] = '\0';
  const NA_U32 part = na_chain_resolve(read_cb, &broken.reader, g2.game, &k, L.class_name_off,
                                       &dict, &fi, fields, NA_IL2CPP_MAX_FIELDS, &r2,
                                       why, sizeof(why));
  CHECK_EQ(part, 1u);                            /* only Game->GameModel */
  CHECK(std::strstr(why, "BattleModel") != nullptr);
}

void test_profile_cache() {
  std::printf("-- profile cache: measured values survive a session, never cross builds\n");
  na_cached_profile c{};
  na_cache_clear(&c);
  c.build_size = 148546048ull;
  c.build_timestamp = 0x6543ABCDu;
  std::snprintf(c.build_sha, sizeof(c.build_sha),
                "2dc3326915eb1e62e86dee32d9fd64f8020623f6220de747272cd7ade767b5cf");
  c.flags = NA_CACHE_HAS_TYPES | NA_CACHE_HAS_CLASS_NAME | NA_CACHE_HAS_FIELDS |
            NA_CACHE_HAS_CHAIN;
  for (NA_U32 i = 0; i < NA_CACHE_TYPE_SLOTS; ++i) c.type_rva[i] = 0x81B7710ull + i * 0x10000ull;
  c.class_name_off = 0x10;
  c.class_name_evidence = NA_IL2CPP_EV_PROBE;
  c.field_array_off = 0x28;
  c.field_stride = 0x20;
  c.field_name_off = 0x00;
  c.field_offset_off = 0x18;
  c.field_evidence = NA_IL2CPP_EV_PROBE;
  const NA_I32 chain_values[NA_CACHE_CHAIN_SLOTS] = {0x28, 0xD8, 0x40, 0x18, 0x18, 0x10, 0x50};
  for (NA_U32 i = 0; i < NA_CACHE_CHAIN_SLOTS; ++i) c.chain[i] = chain_values[i];
  c.chain_resolved = 0x7Fu;

  char text[NA_CACHE_MAX_BYTES] = {};
  const NA_U32 written = na_cache_write(&c, text, sizeof(text));
  CHECK(written > 64);
  CHECK(std::strstr(text, "nzl_profile_cache=1") != nullptr);
  CHECK(std::strstr(text, "type0=0x81B7710") != nullptr);

  na_cached_profile back{};
  CHECK(na_cache_read(text, written, &back));
  CHECK_EQ(back.build_size, c.build_size);
  CHECK_EQ(back.build_timestamp, c.build_timestamp);
  CHECK(std::strcmp(back.build_sha, c.build_sha) == 0);
  CHECK_EQ(back.flags, c.flags);
  for (NA_U32 i = 0; i < NA_CACHE_TYPE_SLOTS; ++i) CHECK_EQ(back.type_rva[i], c.type_rva[i]);
  CHECK_EQ(back.class_name_off, 0x10u);
  CHECK_EQ(back.field_array_off, 0x28u);
  CHECK_EQ(back.field_stride, 0x20u);
  for (NA_U32 i = 0; i < NA_CACHE_CHAIN_SLOTS; ++i)
    CHECK_EQ(static_cast<NA_I32>(back.chain[i]), chain_values[i]);
  CHECK_EQ(back.chain_resolved, 0x7Fu);

  /* Wrong build: same values must not be reused. */
  CHECK(na_cache_matches_build(&back, c.build_size, c.build_sha, c.build_timestamp));
  /* The SHA is not available after an update (the file check stops at the size
   * mismatch), so size + TimeDateStamp has to be enough on its own. */
  CHECK(na_cache_matches_build(&back, c.build_size, "", c.build_timestamp));
  CHECK(!na_cache_matches_build(&back, c.build_size, "", c.build_timestamp + 1u));
  /* A SHA match is enough on its own; a size match is not. */
  CHECK(na_cache_matches_build(&back, 0, c.build_sha, c.build_timestamp));
  CHECK(!na_cache_matches_build(&back, c.build_size, "", 0));
  char other_sha[NA_CACHE_SHA_HEX + 1];
  std::snprintf(other_sha, sizeof(other_sha), "%s", c.build_sha);
  other_sha[0] = 'f';
  CHECK(!na_cache_matches_build(&back, c.build_size, other_sha, c.build_timestamp));
  CHECK(!na_cache_matches_build(&back, c.build_size + 222208ull, c.build_sha,
                                c.build_timestamp));

  /* Every refusal names its reason: "the cache did not apply" is never silent. */
  CHECK(std::strcmp(na_cache_mismatch_reason(&back, c.build_size, c.build_sha,
                                             c.build_timestamp), "matched by sha256") == 0);
  CHECK(std::strcmp(na_cache_mismatch_reason(&back, c.build_size, "", c.build_timestamp),
                    "matched by size and timestamp") == 0);
  CHECK(std::strcmp(na_cache_mismatch_reason(&back, c.build_size, "", 0),
                    "size matches but no sha256/TimeDateStamp to confirm it") == 0);
  CHECK(std::strcmp(na_cache_mismatch_reason(&back, c.build_size + 222208ull, c.build_sha,
                                             c.build_timestamp),
                    "GameAssembly size differs") == 0);
  CHECK(std::strcmp(na_cache_mismatch_reason(&back, c.build_size, "", c.build_timestamp + 1u),
                    "PE TimeDateStamp differs") == 0);
  CHECK(std::strcmp(na_cache_mismatch_reason(&back, c.build_size, other_sha, c.build_timestamp),
                    "GameAssembly sha256 differs") == 0);
  CHECK(std::strcmp(na_cache_mismatch_reason(nullptr, 0, nullptr, 0), "no cache") == 0);

  /* Uppercase SHA from a different tool still matches. */
  char upper[NA_CACHE_SHA_HEX + 1];
  for (NA_U32 i = 0; i < NA_CACHE_SHA_HEX; ++i) {
    const char ch = c.build_sha[i];
    upper[i] = (ch >= 'a' && ch <= 'f') ? static_cast<char>(ch - 'a' + 'A') : ch;
  }
  upper[NA_CACHE_SHA_HEX] = '\0';
  CHECK(na_cache_matches_build(&back, c.build_size, upper, c.build_timestamp));

  /* Rejections: wrong version, broken digits, no version line, absurd chain. */
  {
    na_cached_profile bad{};
    char copy[NA_CACHE_MAX_BYTES];
    std::snprintf(copy, sizeof(copy), "%s", text);
    char* v = std::strstr(copy, "nzl_profile_cache=1");
    v[18] = '2';
    CHECK(!na_cache_read(copy, static_cast<NA_U32>(std::strlen(copy)), &bad));
    CHECK_EQ(bad.flags, 0u);
  }
  {
    na_cached_profile bad{};
    char copy[NA_CACHE_MAX_BYTES];
    std::snprintf(copy, sizeof(copy), "%s", text);
    char* v = std::strstr(copy, "chain0=0x");
    if (v) v[9] = 'Z';
    CHECK(!na_cache_read(copy, static_cast<NA_U32>(std::strlen(copy)), &bad));
  }
  {
    na_cached_profile bad{};
    char copy[NA_CACHE_MAX_BYTES];
    std::snprintf(copy, sizeof(copy), "build_size=0x100\nchain0=0x10\n");
    CHECK(!na_cache_read(copy, static_cast<NA_U32>(std::strlen(copy)), &bad));
  }
  {
    na_cached_profile bad{};
    char copy[NA_CACHE_MAX_BYTES];
    std::snprintf(copy, sizeof(copy), "nzl_profile_cache=1\nbuild_size=0x100\nchain0=0x9000\n");
    CHECK(!na_cache_read(copy, static_cast<NA_U32>(std::strlen(copy)), &bad));
  }
  /* Empty and oversized input are refused outright. */
  {
    na_cached_profile bad{};
    CHECK(!na_cache_read("", 0, &bad));
    std::vector<char> huge(NA_CACHE_MAX_BYTES + 8, 'x');
    CHECK(!na_cache_read(huge.data(), static_cast<NA_U32>(huge.size()), &bad));
  }
  /* A buffer that cannot hold the file reports failure instead of truncating. */
  {
    char small[96];
    CHECK_EQ(na_cache_write(&c, small, sizeof(small)), 0u);
  }
}

}  // namespace

int main() {
  test_layout_a();
  test_layout_b_shifted();
  test_layout_c_export_broken();
  test_layout_d_no_exports();
  test_layout_e_wrong_name_export();
  test_layout_f_short_count();
  test_fieldinfo_measure();
  test_chain_resolve();
  test_class_name_any();
  test_domain_digest();
  test_layout_g_zero_decode();
  test_find_classes_without_name_offset();
  test_identifier_filter();
  test_class_name_any_prefers_longest();
  test_class_name_sweep();
  test_profile_cache();
  test_field_layout_without_exports();
  test_budget_and_limits();
  std::printf("%d checks, %d failures\n", checks, failures);
  if (failures) {
    std::printf("IL2CPP ANCHOR TESTS FAILED\n");
    return 1;
  }
  std::printf("ALL IL2CPP ANCHOR TESTS PASSED\n");
  return 0;
}
