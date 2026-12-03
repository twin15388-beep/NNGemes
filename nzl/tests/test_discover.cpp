// The Unity 6 class discovery, against a synthetic image.
//
// The real thing cannot be tested here (no game, no driver), but the shape it
// walks is fully known: a registration struct holding a count and a pointer to an
// array, array entries pointing at class objects, and class objects carrying a
// name in their first fields plus a field table. This test builds exactly that
// and checks that the discovery finds the classes by name and reads their field
// offsets - which is the whole point of the module: offsets measured from the
// running game instead of a profile snapshot.
#include "nzl/il2cpp_discover.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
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
  void put_text(uint64_t address, const std::string& text) {
    // Pad to a read size the text reader can use: a real name sits in a mapped
    // string heap, so a few bytes past the NUL are always readable.
    std::string padded = text;
    while (padded.size() < 64) padded.push_back('\0');
    put(address, padded.c_str(), padded.size());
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

int failures = 0;
void check(bool condition, const char* what) {
  if (condition) return;
  std::printf("FAIL: %s\n", what);
  ++failures;
}

constexpr uint64_t kImageBase = 0x10000000;
constexpr uint32_t kImageSize = 0x100000;
constexpr uint64_t kMetaReg = 0x1000;       // rva inside the image
constexpr uint64_t kArray = 0x2000;         // rva of the slot array
constexpr uint64_t kHeapSlots = 0x20000000;  // where the slots themselves live
constexpr uint64_t kClasses = 0x30000000;    // where the class objects live
constexpr uint64_t kNames = 0x40000000;      // where the name strings live
constexpr uint64_t kFields = 0x50000000;     // where the field tables live

}  // namespace

int main() {
  FakeMemory memory;
  const std::vector<std::string> names = {"Game", "GameModel", "BattleEntitiesModel"};
  // A real type-info table has thousands of entries; the scan only considers
  // arrays that big (a count of three would be any junk pair in a header).
  const uint64_t slots = 128;
  std::vector<std::string> all_names = names;
  for (uint64_t i = names.size(); i < slots; ++i)
    all_names.push_back("Filler" + std::to_string(i));

  // Registration: count at +0x00, array pointer at +0x08.
  memory.put_u64(kImageBase + kMetaReg, slots);
  memory.put_u64(kImageBase + kMetaReg + 8, kImageBase + kArray);

  for (uint64_t i = 0; i < slots; ++i) {
    // The array holds a pointer to the slot, and the slot holds the class.
    memory.put_u64(kImageBase + kArray + i * 8, kHeapSlots + i * 0x1000);
    memory.put_u64(kHeapSlots + i * 0x1000, kClasses + i * 0x100);
    // Il2CppClass: image, gc_desc, name, namespaze.
    memory.put_u64(kClasses + i * 0x100, kImageBase);
    memory.put_u64(kClasses + i * 0x100 + 8, 0);
    memory.put_u64(kClasses + i * 0x100 + 0x10, kNames + i * 0x40);
    memory.put_u64(kClasses + i * 0x100 + 0x18, 0);
    memory.put_text(kNames + i * 0x40, all_names[i]);
  }

  // A field table on the first class: at +0x80, entries of 0x20 bytes.
  const uint64_t table = kFields;
  memory.put_u64(kClasses + 0x80, table);
  const char* field_names[] = {"gameModel", "battleModel"};
  const int32_t field_offsets[] = {0x20, 0x38};
  for (int i = 0; i < 2; ++i) {
    const uint64_t entry = table + static_cast<uint64_t>(i) * 0x20;
    memory.put_u64(entry, kNames + 0x400 + static_cast<uint64_t>(i) * 0x40);
    memory.put_text(kNames + 0x400 + static_cast<uint64_t>(i) * 0x40, field_names[i]);
    memory.put_u64(entry + 0x08, 0);
    memory.put_u64(entry + 0x10, kClasses);
    memory.put_i32(entry + 0x18, field_offsets[i]);
  }
  // The entry after the last field must not look like a field.
  const uint64_t beyond = table + 2 * 0x20;
  memory.put_u64(beyond, kNames + 0x800);

  const std::vector<std::pair<std::string, uint64_t>> registrations = {{"metareg", kMetaReg}};
  const auto report =
      nzl::discover::discover(memory, kImageBase, kImageSize, names, registrations);

  check(report.classes.size() == names.size(), "all three classes found");
  for (const auto& want : names) {
    bool found = false;
    for (const auto& hit : report.classes)
      if (hit.name == want) found = true;
    check(found, want.c_str());
  }
  for (const auto& hit : report.classes) {
    if (hit.name != "Game") continue;
    check(hit.klass == kClasses, "Game points at the first class object");
    // The slot is the address of the array entry, not of the object it points at:
    // the overlay re-reads it every frame, so a class that is still loading is
    // picked up as soon as the game writes the pointer.
    check(hit.slot == kImageBase + kArray, "Game slot is the first array entry");
    check(hit.name_offset == 0x10, "name is reported at +0x10");
  }
  check(report.fields.size() == 2, "two fields read from the table");
  check(!report.fields.empty() && report.fields[0].name == "gameModel" &&
            report.fields[0].offset == 0x20,
        "first field name and offset");
  check(report.fields.size() > 1 && report.fields[1].name == "battleModel" &&
            report.fields[1].offset == 0x38,
        "second field name and offset");
  check(report.field_lines.size() == report.fields.size(), "one printed line per field");

  // ---- the Unity 6 shape: a type table -------------------------------------
  // On the owner's build the metadata registration points at an array of
  // Il2CppType*, not at class pointers: the class objects live in the heap and are
  // only reachable through the type. This is the case that produced
  // "Profile class check failed: Game" and it must be found by name.
  {
    FakeMemory unity6;
    const uint64_t kTypes = 0xC0000000;    // where the Il2CppType structs live
    const uint64_t kHeap = 0x700000000000ull / 4096;  // heap-ish class objects
    (void)kHeap;
    const uint64_t kClassBase = 0x0000021000000000ull;
    const uint64_t kStrings = 0x0000022000000000ull;
    const uint64_t kTypeArray = kImageBase + kArray;
    const uint64_t type_count = 200;  // realistic tables are far bigger

    unity6.put_u64(kImageBase + kMetaReg, type_count);           // typesCount
    unity6.put_u64(kImageBase + kMetaReg + 8, kTypeArray);       // types

    std::vector<std::string> table_names = {"System.Object", "System.String",
                                            "Game", "GameModel", "BattleEntitiesModel"};
    for (uint64_t i = 0; i < type_count; ++i) {
      const uint64_t type_address = kTypes + i * 16;
      unity6.put_u64(kTypeArray + i * 8, type_address);
      // Every entry is a CLASS type, except a couple of primitives.
      const uint64_t class_address = kClassBase + i * 0x100;
      const uint32_t kind = (i % 17 == 0) ? 0x07u /* I4 */ : 0x12u /* CLASS */;
      unity6.put_u64(type_address, kind == 0x12u ? class_address : 0);
      unity6.put_u64(type_address + 8, static_cast<uint64_t>(kind) << 16);
      if (kind != 0x12u) continue;
      // Il2CppClass: image, gc_desc, name, namespaze, byval_arg, ...
      const std::string name = i < table_names.size() ? table_names[i]
                             : ("Type" + std::to_string(i));
      unity6.put_u64(class_address, kImageBase);
      unity6.put_u64(class_address + 8, 0);
      unity6.put_u64(class_address + 0x10, kStrings + i * 0x40);
      unity6.put_u64(class_address + 0x18, 0);
      unity6.put_text(kStrings + i * 0x40, name);
    }

    const auto report6 = nzl::discover::discover(
        unity6, kImageBase, kImageSize,
        std::vector<std::string>{"Game", "GameModel", "BattleEntitiesModel"},
        {{"metareg", kMetaReg}});
    check(report6.source == "type-table", "the Unity 6 type table is used");
    check(report6.classes.size() == 3, "all three classes found through the type table");
    bool game_ok = false;
    for (const auto& hit : report6.classes) {
      if (hit.name != "Game") continue;
      game_ok = hit.klass == kClassBase + 2 * 0x100 && hit.name_offset == 0x10;
    }
    check(game_ok, "Game resolves to its heap class with the name at +0x10");
  }

  // An array whose entries are not classes must be rejected, so a header full of
  // plausible-looking pointers cannot masquerade as the type table.
  FakeMemory noise;
  noise.put_u64(kImageBase + kMetaReg, 128);
  noise.put_u64(kImageBase + kMetaReg + 8, kImageBase + kArray);
  for (uint64_t i = 0; i < 128; ++i) noise.put_u64(kImageBase + kArray + i * 8, 0);
  const auto empty =
      nzl::discover::discover(noise, kImageBase, kImageSize, names, registrations);
  check(empty.classes.empty(), "an array of nulls yields no classes");

  if (failures) {
    std::printf("%d DISCOVER TEST(S) FAILED\n", failures);
    return 1;
  }
  std::printf("ALL DISCOVER TESTS PASSED\n");
  return 0;
}
