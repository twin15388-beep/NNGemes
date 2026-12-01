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
constexpr NA_U32 kSlotsRva = kDataRva + 0x200;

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
  bool thunk_exports = false;
  bool strip_exports = false;
  bool break_class_name_export = false;
  bool break_types_export = false;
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
  NA_U32 stub_rva[5] = {0, 0, 0, 0, 0};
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
  w32(image, dir + 20, 5);               /* NumberOfFunctions */
  w32(image, dir + 24, 5);               /* NumberOfNames */
  w32(image, dir + 28, funcs);
  w32(image, dir + 32, names);
  w32(image, dir + 36, ords);

  /* ---- getter stubs ------------------------------------------------- */
  const char* export_names[5] = {"il2cpp_class_get_name", "il2cpp_image_get_name",
                                 "il2cpp_image_get_class", "il2cpp_image_get_class_count",
                                 "il2cpp_domain_get"};
  NA_U32 cursor = kTextRva + 0x1000;
  NA_U32 str_cursor = strtab;
  for (NA_U32 i = 0; i < 5; ++i) {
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
  /* il2cpp_image_get_name */
  emit(w.stub_rva[1], code,
       mov_field(L.image_name_decode_off ? L.image_name_decode_off : L.image_name_off,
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

  /* The functions array points at the stubs, or at E9 thunks to them. */
  if (L.thunk_exports) {
    NA_U32 thunk_rva = kTextRva + 0x1E00;
    for (NA_U32 i = 0; i < 5; ++i) {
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
    for (NA_U32 i = 0; i < 5; ++i) w32(image, funcs + i * 4u, w.stub_rva[i]);
  }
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

}  // namespace

int main() {
  test_layout_a();
  test_layout_b_shifted();
  test_layout_c_export_broken();
  test_layout_d_no_exports();
  test_layout_e_wrong_name_export();
  test_layout_f_short_count();
  test_budget_and_limits();
  std::printf("%d checks, %d failures\n", checks, failures);
  if (failures) {
    std::printf("IL2CPP ANCHOR TESTS FAILED\n");
    return 1;
  }
  std::printf("ALL IL2CPP ANCHOR TESTS PASSED\n");
  return 0;
}
