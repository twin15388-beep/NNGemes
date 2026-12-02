// The layout-independent class search, against a synthetic process memory.
//
// The owner's log showed the registration tables where Cpp2IL said they are, but
// every type entry failed the "type -> class" reading - Unity 6 keeps the class
// objects off the type table. The fallback finds a class by the only link no
// build can remove: the object points at its own name string. This test builds a
// memory where that is the ONLY link (a string table, a class array whose
// objects point into it, and decoy pointers) and checks the search survives it.
#include "nzl/il2cpp_names.h"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace {

struct FakeMemory : nzl::discover::Reader {
  std::map<uint64_t, uint8_t> bytes;
  void put(uint64_t address, const void* data, size_t size) {
    const auto* raw = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) bytes[address + i] = raw[i];
  }
  void put_u64(uint64_t address, uint64_t value) { put(address, &value, sizeof(value)); }
  void put_i32(uint64_t address, int32_t value) { put(address, &value, sizeof(value)); }
  // Committed memory is readable everywhere, so a region is filled before the
  // interesting bytes go in - a reader that fails on the first gap would be
  // modelling something else.
  void fill(uint64_t address, size_t size) {
    for (size_t i = 0; i < size; ++i) bytes[address + i] = 0;
  }
  void put_text(uint64_t address, const std::string& text) {
    put(address, text.c_str(), text.size() + 1);
  }
  bool read(uint64_t address, void* out, size_t size) override {
    auto* target = static_cast<uint8_t*>(out);
    for (size_t i = 0; i < size; ++i) {
      const auto found = bytes.find(address + i);
      if (found == bytes.end()) return false;
      target[i] = found->second;
    }
    return true;
  }
};

// The driver's value scan, reduced to the fake memory: every 8-aligned address whose
// qword equals the value. That is what NaScan does in the kernel, and the class
// table search depends on it, so the test drives the same interface.
struct FakeFinder : nzl::discover::PointerFinder {
  FakeMemory* memory = nullptr;
  size_t find(uint64_t value, std::vector<uint64_t>& out, size_t limit) override {
    if (!memory) return 0;
    const size_t before = out.size();
    for (const auto& entry : memory->bytes) {
      if (entry.first & 7) continue;
      uint64_t word = 0;
      if (!memory->read(entry.first, &word, sizeof(word))) continue;
      if (word != value) continue;
      out.push_back(entry.first);
      if (out.size() >= before + limit) break;
    }
    return out.size() - before;
  }
};

int failures = 0;
void check(bool condition, const char* what) {
  if (condition) return;
  std::printf("FAIL: %s\n", what);
  ++failures;
}

constexpr uint64_t kStrings = 0x0000020000000000ull;  // the metadata string table
constexpr uint64_t kClasses = 0x000001B500000000ull;  // the class array
constexpr uint64_t kImage = 0x0000000000C00000ull;    // an Il2CppImage (module) object
constexpr uint64_t kImage2 = 0x0000000000C10000ull;   // a second assembly's image
constexpr uint64_t kDecoys = 0x0000030000000000ull;   // other pointers to the same strings
constexpr uint64_t kStride = 0x100;

}  // namespace

int main() {
  FakeMemory memory;
  const std::vector<std::string> names = {"Game",           "GameModel",
                                          "BattleModel",     "BattleEntitiesModel",
                                          "WorldEntitiesModel", "BattleCameraModel",
                                          "BattleCharacterModel"};

  memory.fill(kStrings, 0x2000);
  memory.fill(kClasses, 0x800);
  memory.fill(kDecoys, 0x2000);

  // The string table: names back to back, exactly like global-metadata's.
  std::vector<uint64_t> addresses;
  uint64_t cursor = kStrings;
  for (const auto& name : names) {
    memory.put_text(cursor, name);
    addresses.push_back(cursor);
    cursor += name.size() + 1;
  }
  // A longer string that contains "Game" but must not be mistaken for it.
  memory.put_text(cursor, "GameObjectPool");

  // Two module objects: an Il2CppClass points at its Il2CppImage, and the image
  // starts with the module name. That pair is what identifies a class object.
  memory.fill(kImage, 0x1000);
  memory.fill(kImage2, 0x1000);
  memory.put_u64(kImage, kStrings + 0x3000);
  memory.put_text(kStrings + 0x3000, "Assembly-CSharp.dll");
  memory.put_u64(kImage2, kStrings + 0x3040);
  memory.put_text(kStrings + 0x3040, "UnityEngine.CoreModule.dll");

  // The class array: image at +0x00, name at +0x10, a field table at +0x80.
  for (size_t i = 0; i < names.size(); ++i) {
    const uint64_t klass = kClasses + i * kStride;
    // Two of the classes come from another assembly, exactly like the live build.
    memory.put_u64(klass, (i == 0 || i == 4) ? kImage2 : kImage);
    memory.put_u64(klass + 0x08, 0);
    memory.put_u64(klass + 0x10, addresses[i]);
    memory.put_u64(klass + 0x18, 0);
    const uint64_t table = kStrings + 0x1000 + i * 0x100;
    memory.put_u64(klass + 0x80, table);
    memory.put_u64(table, kStrings + 0x2000 + i * 0x40);
    memory.put_text(kStrings + 0x2000 + i * 0x40, "field" + std::to_string(i));
    memory.put_i32(table + 0x18, 0x20 + static_cast<int32_t>(i) * 4);
  }

  // Decoys: the same string addresses stored at a different offset inside other
  // objects. The search must prefer the offset that the class array agrees on.
  for (size_t i = 0; i < names.size(); ++i) {
    for (size_t j = 0; j < 3; ++j)
      memory.put_u64(kDecoys + i * 0x400 + j * 0x100 + 0x30, addresses[i]);
  }

  const std::vector<nzl::discover::Region> regions = {{kStrings, 0x2000},
                                                      {kClasses, 0x800},
                                                      {kDecoys, 0x2000}};
  nzl::discover::Report report;
  const size_t found =
      nzl::discover::discover_by_names(memory, regions, names, report);

  check(found == names.size(), "all seven classes found through their name strings");
  for (const auto& want : names) {
    bool hit = false;
    for (const auto& klass : report.classes)
      if (klass.name == want) hit = true;
    check(hit, want.c_str());
  }
  for (const auto& klass : report.classes) {
    if (klass.name != "BattleEntitiesModel") continue;
    check(klass.name_offset == 0x10, "name field reported at +0x10");
    check(klass.klass == kClasses + 3 * kStride, "BattleEntitiesModel class object address");
  }
  check(report.source == "name-scan", "source is name-scan");
  check(!report.fields.empty(), "field tables were read for the found classes");

  // ---- the capped-string case ---------------------------------------------
  // The owner's run found 3 of 7 classes: the string list is capped per name, and
  // "Game" occurs many times in the metadata, so the right string (the one the
  // class object points at) can fall outside the cap. The class must still be
  // found, by walking the heap block that already produced a class.
  {
    FakeMemory capped;
    capped.fill(kStrings, 0x2000);
    capped.fill(kClasses, 0x1000);
    capped.fill(kImage, 0x1000);
    capped.put_u64(kImage, kStrings + 0x1F80);
    capped.put_text(kStrings + 0x1F80, "Assembly-CSharp.dll");
    std::vector<uint64_t> real_addresses;
    uint64_t text = kStrings + 0x1000;  // decoys first, so they fill the cap
    for (int i = 0; i < 12; ++i) {
      capped.put_text(text, "Game");
      text += 5;
    }
    for (size_t i = 0; i < names.size(); ++i) {
      capped.put_text(text, names[i]);
      real_addresses.push_back(text);
      text += names[i].size() + 1;
      const uint64_t klass = kClasses + i * kStride;
      capped.put_u64(klass, kImage);
      capped.put_u64(klass + 0x08, 0);
      capped.put_u64(klass + 0x10, real_addresses.back());
      capped.put_u64(klass + 0x18, 0);
    }
    nzl::discover::NameScanLimits limits;
    limits.max_string_hits = 6;  // the cap that hid four classes on the live build
    nzl::discover::Report capped_report;
    const auto capped_regions =
        std::vector<nzl::discover::Region>{{kStrings, 0x2000}, {kClasses, 0x1000}};
    nzl::discover::discover_by_names(capped, capped_regions, names, capped_report, limits);
    check(capped_report.classes.size() == names.size(),
          "every class found even when the string list is capped");
    bool game_found = false;
    for (const auto& klass : capped_report.classes)
      if (klass.name == "Game") game_found = true;
    check(game_found, "Game found through the shared image word");
  }

  // ---- the class table case -----------------------------------------------
  // The live run: every name has a string, but the class objects point at copies
  // of "Game" that fall outside the per-name string cap, so the pointer search
  // validates only one or two classes. The rest are in il2cpp's class table, which
  // holds one Il2CppClass* per type. One validated class is enough: the driver finds
  // where its pointer is stored, the table is read, and the names come from the
  // table entries themselves.
  {
    constexpr uint64_t kBlob = 0x0000022000000000ull;
    constexpr uint64_t kTable = 0x000001B600000000ull;
    constexpr uint64_t kTableClasses = 0x000001B900000000ull;
    constexpr uint64_t kBlobSize = 0x4000;
    constexpr size_t kSlotCount = 40;
    FakeMemory table_memory;
    FakeFinder table_finder;
    table_finder.memory = &table_memory;
    table_memory.fill(kBlob, kBlobSize);
    table_memory.fill(kTable, kSlotCount * 8);
    table_memory.fill(kTableClasses, kSlotCount * 0x100);
    const uint32_t magic = 0xFAB11BAFu;
    table_memory.put(kBlob, &magic, sizeof(magic));
    table_memory.fill(kImage, 0x1000);
    table_memory.put_u64(kImage, kBlob + 0x3F00);
    table_memory.put_text(kBlob + 0x3F00, "Assembly-CSharp.dll");

    // Six copies of every name, exactly like the real metadata: the class points at
    // the last one, the string cap keeps only the first two.
    std::vector<uint64_t> table_addresses(names.size());
    uint64_t text = kBlob + 0x40;
    for (size_t n = 0; n < names.size(); ++n) {
      for (int copy = 0; copy < 6; ++copy) {
        table_memory.put_text(text, names[n]);
        if (copy == 5) table_addresses[n] = text;
        text += names[n].size() + 1;
      }
    }
    std::vector<uint64_t> filler_addresses;
    for (size_t i = 0; i < kSlotCount; ++i) {
      const std::string filler = "Filler" + std::to_string(i) + "Model";
      table_memory.put_text(text, filler);
      filler_addresses.push_back(text);
      text += filler.size() + 1;
    }
    // The class objects: the wanted ones plus fillers that keep the table dense.
    // Every wanted class gets its own assembly, exactly like the live build, where
    // the seven classes span several images - so listing "every object of the same
    // image" cannot be what finds them and the table has to do the work.
    constexpr uint64_t kImageBase = 0x0000000000D00000ull;
    std::vector<uint64_t> classes;
    for (size_t i = 0; i < kSlotCount; ++i) {
      const uint64_t klass = kTableClasses + i * 0x100;
      classes.push_back(klass);
      uint64_t image = kImage;
      if (i < names.size()) {
        image = kImageBase + i * 0x1000;
        table_memory.fill(image, 0x1000);
        table_memory.put_u64(image, kBlob + 0x3E00 + i * 0x20);
        table_memory.put_text(kBlob + 0x3E00 + i * 0x20,
                              "Assembly" + std::to_string(i) + ".dll");
      }
      table_memory.put_u64(klass, image);
      table_memory.put_u64(klass + 0x10, i < names.size() ? table_addresses[i]
                                                          : filler_addresses[i]);
    }
    // The table itself: contiguous Il2CppClass* slots.
    for (size_t i = 0; i < kSlotCount; ++i)
      table_memory.put_u64(kTable + i * 8, classes[i]);
    // One name is reachable inside the cap, so the scan has a class to start from.
    // "BattleEntitiesModel" is name 3 in the list; give it the first copy instead.
    const std::string first_copy = "BattleEntitiesModel";
    table_memory.put_text(kBlob + 0x04, first_copy);
    table_memory.put_u64(classes[3] + 0x10, kBlob + 0x04);

    nzl::discover::NameScanLimits limits;
    limits.max_string_hits = 2;
    const std::vector<nzl::discover::Region> table_regions = {
        {kBlob, kBlobSize}, {kTable, kSlotCount * 8}, {kTableClasses, kSlotCount * 0x100}};
    nzl::discover::Report table_report;
    nzl::discover::discover_by_names(table_memory, table_regions, names, table_report,
                                     limits, nullptr, &table_finder);
    check(table_report.classes.size() == names.size(),
          "every class found through the class table when the string cap hides them");
    for (const auto& want : names) {
      bool hit = false;
      for (const auto& klass : table_report.classes)
        if (klass.name == want) hit = true;
      check(hit, want.c_str());
    }
    bool game_ok = false;
    for (const auto& klass : table_report.classes)
      if (klass.name == "Game") game_ok = klass.klass == classes[0];
    check(game_ok, "Game class object address comes from the table entry");
  }

  if (failures) {
    std::printf("%d NAME SCAN TEST(S) FAILED\n", failures);
    return 1;
  }
  std::printf("ALL NAME SCAN TESTS PASSED\n");
  return 0;
}
