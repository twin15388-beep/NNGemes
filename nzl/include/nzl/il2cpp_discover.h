#pragma once
// Finding the Il2Cpp classes of the running game without a build profile.
//
// The profile in game_profile.h is a snapshot of ONE build: seven class slots by
// RVA plus field offsets. The game moved to Unity 6.3 (metadata version 39) in
// December 2026; those RVAs now hold machine code, no released Il2CppDumper reads
// version 39, and the class pointer table is not where it used to be.
//
// What is still true: the runtime keeps Il2CppMetadataRegistration and
// Il2CppCodeGenModule inside GameAssembly, and Cpp2IL reports both:
//
//     Got Binary codereg: 0x186921EA0, metareg: 0x18788EFC0
//     (PE preferred base 0x180000000, so RVA = address - 0x180000000)
//
// Both are arrays of counts and pointers. This module does not guess which offset
// holds the class pointers: it reads both headers, samples every count/pointer
// pair, keeps the arrays whose entries lead to objects carrying a printable name,
// and then searches those arrays for the wanted names. Field tables are read from
// the found classes afterwards, so the field offsets come from the game instead of
// from a dump that cannot be produced.
//
// Everything here is plain C++17 over an abstract reader, so the probe and the
// overlay share one implementation.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nzl::discover {

// Cpp2IL printed these for the installed build on 2026-12-02:
//   Got Binary codereg: 0x186921EA0, metareg: 0x18788EFC0
// The PE preferred base is 0x180000000, so the RVAs are the low 32 bits of the
// difference. They move with every rebuild; they are constants here because they
// are also printed in the dump log, and refreshable without touching the code.
inline constexpr uint64_t kMetaRegRva = 0x788EFC0ull;
inline constexpr uint64_t kCodeGenRva = 0x6921EA0ull;

struct Reader {
  virtual ~Reader() = default;
  virtual bool read(uint64_t address, void* out, size_t size) = 0;
  // Reads many 8-byte words with as few round trips as the transport allows (the
  // driver takes 64 addresses per call). A type table has hundreds of thousands of
  // entries; one call per entry would take minutes, and the owner would see a
  // frozen probe. The default keeps simple readers working.
  virtual bool read_words(const uint64_t* addresses, uint64_t* values, size_t count) {
    bool ok = true;
    for (size_t i = 0; i < count; ++i)
      if (!read(addresses[i], &values[i], 8)) ok = false;
    return ok;
  }
};

struct ClassHit {
  std::string name;
  uint64_t klass = 0;
  uint64_t slot = 0;
  uint32_t name_offset = 0;
};

struct FieldHit {
  std::string owner;
  std::string name;
  // The declared type's class name when the type is a class/generic instance
  // ("GameModel", "Dictionary`2"), empty for primitives and pointers. Field names
  // drift between builds; the declared type is what makes the chain rebuildable.
  std::string type_name;
  uint32_t offset = 0;
};

struct Report {
  std::vector<std::string> notes;
  // How the classes were found, for the log: "type-table" (the Unity 6 way - the
  // Il2CppType array from the metadata registration), "slot-table" (the older
  // array of class pointers) or empty when nothing worked.
  std::string source;
  std::vector<ClassHit> classes;
  std::vector<FieldHit> fields;
  // Ready-to-print "Class.field = 0xNN" lines: the overlay's member lint resolves
  // `something.fields` to a struct declared in that file, so printing is done here.
  std::vector<std::string> field_lines;
  // The registration structs that were readable, and the arrays that validated.
  size_t arrays_tested = 0;
  size_t arrays_used = 0;
  bool ok() const { return !classes.empty(); }
};

namespace detail {

inline bool plausible(uint64_t value) {
  return value > 0x10000ull && value < 0x7FFFFFFFFFFFull;
}

inline bool identifier(const std::string& value) {
  if (value.empty() || value.size() > 96) return false;  // long backing-field names exist
  const char first = value[0];
  // C# compiler-generated backing fields are named "<Property>k__BackingField" -
  // the leading '<' stopped the field-table walk at the first backing field
  // (BattleEntitiesModel ended at 13 fields this way, 2026-12-03). '<' and '>'
  // are printable and unique to that pattern, so accept them.
  if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_' ||
        first == '<'))
    return false;
  for (const char ch : value) {
    const unsigned char uch = static_cast<unsigned char>(ch);
    if (uch < 0x20 || uch > 0x7E) return false;
  }
  return true;
}

inline std::string read_text(Reader& reader, uint64_t address, size_t limit) {
  if (!plausible(address)) return {};
  char buffer[96] = {};
  const size_t want = limit < sizeof(buffer) - 1 ? limit : sizeof(buffer) - 1;

  // A block read of `want` bytes is the common case. It fails when the string sits
  // near an unmapped page, so shorter reads are tried; every accepted read must
  // contain the terminator, otherwise "BattleEntitiesModel" would silently become
  // "BattleEntitiesMode" and the class would never be matched by name.
  auto has_terminator = [](const char* text, size_t size) {
    return std::memchr(text, 0, size) != nullptr;
  };
  static const size_t fallbacks[] = {48, 40, 32, 24, 16, 8, 4};
  size_t got = want;
  if (reader.read(address, buffer, want) && has_terminator(buffer, want)) {
    buffer[got] = '\0';
    return std::string(buffer);
  }
  for (const size_t smaller : fallbacks) {
    if (smaller >= want) continue;
    char probe[96] = {};
    if (!reader.read(address, probe, smaller)) continue;
    if (!has_terminator(probe, smaller)) continue;
    std::memcpy(buffer, probe, smaller);
    buffer[smaller] = '\0';
    return std::string(buffer);
  }

  // Last resort: assemble the string one word at a time. A name that ends two
  // bytes before an unmapped page is still a name, and "could not read it" is not
  // an acceptable answer (the owner has heard it too often).
  size_t used = 0;
  bool any = false;
  for (size_t word = 0; word < want; word += 8) {
    const size_t room = want - word < 8 ? want - word : 8;
    size_t bytes = 0;
    uint64_t chunk = 0;
    for (size_t step : {size_t{8}, size_t{4}, size_t{2}, size_t{1}}) {
      if (step > room) continue;
      if (!reader.read(address + word, &chunk, step)) continue;
      bytes = step;
      break;
    }
    if (!bytes) break;
    std::memcpy(buffer + used, &chunk, bytes);
    any = true;
    const bool done = has_terminator(buffer + used, bytes);
    used += bytes;
    if (done) break;
  }
  if (!any) return {};
  buffer[used] = '\0';
  return std::string(buffer);
}

// An Il2CppClass begins with image, gc_desc, name, namespaze, byval_arg, ...
// The name is a string pointer in the first fields; the profile's idea of which
// offset that is cannot be trusted any more, so the object is accepted when some
// field points at a printable identifier.
inline bool class_name(Reader& reader, uint64_t candidate, std::string& name,
                       uint32_t& name_offset) {
  if (!plausible(candidate)) return false;
  uint64_t words[8] = {};
  if (!reader.read(candidate, words, sizeof(words))) {
    // A block read fails as soon as one byte is missing; the words that matter
    // can still be there (an object near the end of a page).
    bool any = false;
    for (size_t word = 0; word < 8; ++word) {
      if (!reader.read(candidate + word * 8, &words[word], 8)) break;
      any = true;
    }
    if (!any) return false;
  }
  for (uint32_t field = 0x08; field <= 0x28; field += 8) {
    const uint64_t pointer = words[field / 8];
    if (!plausible(pointer)) continue;
    const std::string value = read_text(reader, pointer, 64);
    if (!identifier(value)) continue;
    name = value;
    name_offset = field;
    return true;
  }
  return false;
}

// Il2CppType is { union { void* data; ... }; unsigned int attrs:16; type:8; ... }.
// For IL2CPP_TYPE_CLASS/VALUETYPE `data` is the Il2CppClass; for a generic
// instance it is an Il2CppGenericClass whose first field is the Il2CppType of the
// definition. Anything else (primitives, pointers) has no class name.
inline std::string type_class_name(Reader& reader, uint64_t type_pointer) {
  if (!plausible(type_pointer)) return {};
  uint64_t data = 0;
  if (!reader.read(type_pointer, &data, sizeof(data))) return {};
  uint32_t bits = 0;
  if (!reader.read(type_pointer + 0x08, &bits, sizeof(bits))) return {};
  const uint32_t kind = (bits >> 16) & 0xFF;
  if (kind == 0x15 /* GENERICINST */) {
    uint64_t definition = 0;  // Il2CppGenericClass.type
    if (!reader.read(data, &definition, sizeof(definition))) return {};
    if (!reader.read(definition, &data, sizeof(data))) return {};
    if (!reader.read(definition + 0x08, &bits, sizeof(bits))) return {};
    if (((bits >> 16) & 0xFF) != 0x12 && ((bits >> 16) & 0xFF) != 0x11) return {};
  } else if (kind != 0x12 /* CLASS */ && kind != 0x11 /* VALUETYPE */) {
    return {};
  }
  std::string name;
  uint32_t name_offset = 0;
  if (!class_name(reader, data, name, name_offset)) return {};
  return name;
}

// ---- the type table: how Unity 6 actually exposes the classes ----------------
//
// Il2CppMetadataRegistration.types is an array of Il2CppType* that lives in the
// image. Each Il2CppType starts with a union whose first member is the Il2CppClass*
// for CLASS/VALUETYPE types, and the type kind sits in bits 16..23 of the second
// word. The class objects themselves are in the heap, so an "array of class
// pointers" does not exist any more - this array is what the runtime uses, and it
// is why the old slot scan found code instead of classes.
//
// The scan is done in batches of 64 words (one driver round trip each) and filters
// by the first eight bytes of the name before reading any string in full, so a
// table with 200 000 entries costs a few hundred round trips instead of 200 000.
struct TypeScanLimits {
  uint64_t max_entries = 4000000;   // sanity bound on the count in the header
  size_t max_classes = 400000;      // class pointers collected per array
  size_t max_name_probes = 400000;  // candidate name words tested
};

inline uint64_t name_prefix(const std::string& name) {
  uint64_t prefix = 0;
  for (size_t i = 0; i < 8 && i < name.size(); ++i)
    prefix |= static_cast<uint64_t>(static_cast<unsigned char>(name[i])) << (8 * i);
  return prefix;
}

// True when the 8 bytes read from a string can only belong to `name`: every byte
// of the shortest of the two matches, and the NUL is where it must be.
inline bool prefix_matches(uint64_t observed, const std::string& name) {
  const size_t bytes = name.size() < 8 ? name.size() : 8;
  for (size_t i = 0; i < bytes; ++i) {
    const unsigned char want = static_cast<unsigned char>(name[i]);
    const unsigned char got = static_cast<unsigned char>((observed >> (8 * i)) & 0xFF);
    if (want != got) return false;
  }
  if (name.size() < 8) {
    const unsigned char tail = static_cast<unsigned char>((observed >> (8 * name.size())) & 0xFF);
    if (tail != 0) return false;
  }
  return true;
}

inline void scan_type_table(Reader& reader, uint64_t array, uint64_t count,
                            const std::vector<std::string>& wanted, Report& report,
                            const TypeScanLimits& limits) {
  const size_t kChunk = 64;
  const size_t total =
      static_cast<size_t>(count > limits.max_entries ? limits.max_entries : count);
  std::vector<uint64_t> addresses(kChunk), words(kChunk), kinds(kChunk);

  // Pass 1: the Il2CppType* of every entry.
  std::vector<uint64_t> types;
  types.reserve(total < 200000 ? total : 200000);
  for (size_t base = 0; base < total; base += kChunk) {
    const size_t n = total - base < kChunk ? total - base : kChunk;
    for (size_t i = 0; i < n; ++i) addresses[i] = array + (base + i) * 8;
    if (!reader.read_words(addresses.data(), words.data(), n)) continue;
    for (size_t i = 0; i < n; ++i)
      if (detail::plausible(words[i])) types.push_back(words[i]);
    if (types.size() >= limits.max_classes) break;
  }
  if (types.empty()) return;

  // Pass 2: data word (the Il2CppClass* for CLASS/VALUETYPE) and the kind word.
  std::vector<uint64_t> classes;
  classes.reserve(types.size());
  for (size_t base = 0; base < types.size(); base += kChunk) {
    const size_t n = types.size() - base < kChunk ? types.size() - base : kChunk;
    for (size_t i = 0; i < n; ++i) addresses[i] = types[base + i];
    if (!reader.read_words(addresses.data(), words.data(), n)) continue;
    for (size_t i = 0; i < n; ++i) addresses[i] = types[base + i] + 8;
    if (!reader.read_words(addresses.data(), kinds.data(), n)) continue;
    for (size_t i = 0; i < n; ++i) {
      const uint32_t kind = static_cast<uint32_t>((kinds[i] >> 16) & 0xFF);
      if (kind != 0x12 /* CLASS */ && kind != 0x11 /* VALUETYPE */) continue;
      if (!detail::plausible(words[i])) continue;
      classes.push_back(words[i]);
      if (classes.size() >= limits.max_classes) break;
    }
  }
  if (classes.empty()) {
    report.notes.push_back("type table: array read, but no entry points at a class");
    return;
  }

  // Pass 3: the name pointer of every class. 0x10 is the Unity/IL2CPP layout;
  // the neighbours are tried only when 0x10 does not look like a string pointer.
  struct Candidate {
    uint64_t klass = 0;
    uint64_t name_pointer = 0;
    uint32_t name_offset = 0;
  };
  static const uint32_t kNameOffsets[] = {0x10, 0x18, 0x08, 0x20, 0x28};
  std::vector<Candidate> candidates;
  for (const uint32_t offset : kNameOffsets) {
    size_t plausible_count = 0;
    for (size_t base = 0; base < classes.size(); base += kChunk) {
      const size_t n = classes.size() - base < kChunk ? classes.size() - base : kChunk;
      for (size_t i = 0; i < n; ++i) addresses[i] = classes[base + i] + offset;
      if (!reader.read_words(addresses.data(), words.data(), n)) continue;
      for (size_t i = 0; i < n; ++i) {
        if (!detail::plausible(words[i])) continue;
        ++plausible_count;
        candidates.push_back(Candidate{classes[base + i], words[i], offset});
      }
    }
    if (plausible_count * 2 < classes.size()) {
      // Nothing convincing at this offset: drop what it produced and try the next.
      candidates.clear();
      continue;
    }
    break;
  }
  if (candidates.empty()) {
    report.notes.push_back("type table: classes found, but none carries a name pointer");
    return;
  }
  if (candidates.size() > limits.max_name_probes) candidates.resize(limits.max_name_probes);

  // Pass 4: eight bytes of every candidate name, filtered against the wanted
  // names before any string is read in full.
  std::vector<uint64_t> prefixes(candidates.size(), 0);
  for (size_t base = 0; base < candidates.size(); base += kChunk) {
    const size_t n = candidates.size() - base < kChunk ? candidates.size() - base : kChunk;
    for (size_t i = 0; i < n; ++i) addresses[i] = candidates[base + i].name_pointer;
    if (!reader.read_words(addresses.data(), words.data(), n)) continue;
    for (size_t i = 0; i < n; ++i) prefixes[base + i] = words[i];
  }

  size_t verified = 0;
  for (size_t i = 0; i < candidates.size() && report.classes.size() < wanted.size(); ++i) {
    const uint64_t observed = prefixes[i];
    if (!observed) continue;
    for (const auto& name : wanted) {
      if (!prefix_matches(observed, name)) continue;
      bool already = false;
      for (const auto& hit : report.classes)
        if (hit.name == name) already = true;
      if (already) break;
      const std::string text = detail::read_text(reader, candidates[i].name_pointer, 48);
      ++verified;
      if (text != name) break;  // same first eight bytes, different class
      report.classes.push_back(
          ClassHit{name, candidates[i].klass, candidates[i].klass, candidates[i].name_offset});
      break;
    }
  }
  char note[192];
  std::snprintf(note, sizeof(note),
                "type table: %zu types, %zu classes, %zu name probes, %zu found",
                types.size(), classes.size(), candidates.size(), report.classes.size());
  report.notes.push_back(note);
}

}  // namespace detail

// Reads the field table of one class: FieldInfo is
// { const char* name; const Il2CppType* type; Il2CppClass* parent; int32_t offset;
//   uint32_t token; } - 0x20 bytes on 64-bit, and the offset is at +0x18.
inline void read_fields(Reader& reader, uint64_t klass, const std::string& owner,
                        int limit, Report& report) {
  // One candidate table: decode entries until one stops looking like a field,
  // and count how many of them point back at this class as their parent.
  auto walk = [&](uint64_t table, std::vector<FieldHit>& fields, std::vector<std::string>& lines,
                  size_t& parent_hits) {
    fields.clear();
    lines.clear();
    parent_hits = 0;
    for (int index = 0; index < limit; ++index) {
      const uint64_t entry = table + static_cast<uint64_t>(index) * 0x20;
      uint64_t name_pointer = 0;
      if (!reader.read(entry, &name_pointer, sizeof(name_pointer))) break;
      const std::string name = detail::read_text(reader, name_pointer, 96);
      if (!detail::identifier(name)) break;
      uint64_t parent = 0;
      if (reader.read(entry + 0x10, &parent, sizeof(parent)) && parent == klass)
        ++parent_hits;
      int32_t offset = 0;
      if (!reader.read(entry + 0x18, &offset, sizeof(offset))) break;
      if (offset < 0 || offset > 0x4000) {
        // A static field keeps offset -1 in the same table. Treating that as the
        // end of the table cut BattleModel off after four fields on the owner's
        // build (2026-12-02), so statics are skipped instead.
        continue;
      }
      uint64_t type_pointer = 0;
      if (!reader.read(entry + 0x08, &type_pointer, sizeof(type_pointer)))
        type_pointer = 0;
      const std::string type_name = detail::type_class_name(reader, type_pointer);
      fields.push_back(FieldHit{owner, name, type_name, static_cast<uint32_t>(offset)});
      char line[256];
      if (type_name.empty())
        std::snprintf(line, sizeof(line), "%s.%s = 0x%X", owner.c_str(), name.c_str(),
                      static_cast<uint32_t>(offset));
      else
        std::snprintf(line, sizeof(line), "%s.%s = 0x%X : %s", owner.c_str(), name.c_str(),
                      static_cast<uint32_t>(offset), type_name.c_str());
      lines.emplace_back(line);
    }
  };
  auto finish = [&](uint64_t field, const std::vector<FieldHit>& fields,
                    const std::vector<std::string>& lines, size_t parent_hits,
                    const char* phase) {
    for (const auto& hit : fields) report.fields.push_back(hit);
    for (const auto& line : lines) report.field_lines.emplace_back(line);
    char note[192];
    std::snprintf(note, sizeof(note),
                  "field table of %s at +0x%llX, %zu fields (%s, parent match %zu)",
                  owner.c_str(), static_cast<unsigned long long>(field), fields.size(),
                  phase, parent_hits);
    report.notes.push_back(note);
  };
  // Phase A: the entry's parent pointer (FieldInfo+0x10) equals the class itself
  // on every known runtime layout. A candidate that passes that check on its
  // first entry is accepted immediately - before, the first plausible-looking
  // table won, and one bogus single-field table hid the real one for five of
  // the six classes the owner's build needed.
  for (uint64_t field = 0x40; field < 0x1C0; field += 8) {
    uint64_t table = 0;
    if (!reader.read(klass + field, &table, sizeof(table)) || !detail::plausible(table))
      continue;
    uint64_t first = 0;
    if (!reader.read(table, &first, sizeof(first))) continue;
    if (!detail::identifier(detail::read_text(reader, first, 64))) continue;
    uint64_t parent0 = 0;
    if (!reader.read(table + 0x10, &parent0, sizeof(parent0)) || parent0 != klass)
      continue;  // plausible-looking, but not this class's table
    size_t parent_hits = 0;
    std::vector<FieldHit> fields;
    std::vector<std::string> lines;
    walk(table, fields, lines, parent_hits);
    if (fields.empty()) continue;
    finish(field, fields, lines, parent_hits, "validated");
    return;
  }
  // Phase B: no table passed the parent check. Walk every plausible candidate
  // and keep the strongest (most parent matches, then most fields) - the first
  // plausible table is not necessarily the real one, and taking it hid the real
  // Game table behind a one-field false positive on the owner's build.
  uint64_t best_field = 0;
  size_t best_parent = 0, best_count = 0;
  std::vector<FieldHit> best_fields;
  std::vector<std::string> best_lines;
  for (uint64_t field = 0x40; field < 0x1C0; field += 8) {
    uint64_t table = 0;
    if (!reader.read(klass + field, &table, sizeof(table)) || !detail::plausible(table))
      continue;
    uint64_t first = 0;
    if (!reader.read(table, &first, sizeof(first))) continue;
    if (!detail::identifier(detail::read_text(reader, first, 64))) continue;
    size_t parent_hits = 0;
    std::vector<FieldHit> fields;
    std::vector<std::string> lines;
    walk(table, fields, lines, parent_hits);
    if (fields.empty()) continue;
    if (parent_hits > best_parent ||
        (parent_hits == best_parent && fields.size() > best_count)) {
      best_field = field;
      best_parent = parent_hits;
      best_count = fields.size();
      best_fields = std::move(fields);
      best_lines = std::move(lines);
    }
  }
  if (best_count) {
    finish(best_field, best_fields, best_lines, best_parent, "unvalidated");
  }
}

// `registrations` is a list of (label, rva) for the code/metadata registration
// structs. `wanted` are the class names to find, in output order.
// 2026-12-04: the default went 96 -> 224. BattleModel on the 27096853 build has
// 199 fields; the camera the chain hunts for lives at 0x358, past the 96 cap,
// and the [patch] stage reported "no field for chain.battle_model_camera"
// although the table was readable end to end. The walk still stops at the
// first unreadable entry, so a smaller class is unaffected.
inline Report discover(Reader& reader, uint64_t image_base, uint32_t image_size,
                       const std::vector<std::string>& wanted,
                       const std::vector<std::pair<std::string, uint64_t>>& registrations,
                       int field_limit = 224) {
  Report report;
  if (!image_size || wanted.empty()) return report;
  const uint64_t image_end = image_base + image_size;

  std::vector<uint64_t> type_arrays_scanned;
  for (const auto& registration : registrations) {
    uint64_t header[16] = {};
    const uint64_t header_address = image_base + registration.second;
    if (!reader.read(header_address, header, sizeof(header))) {
      // The block read can fail while single words still succeed (a page the
      // reader refuses, or the header sitting near the end of the image).
      bool words_ok = true;
      for (size_t word = 0; word < 2; ++word) {
        if (reader.read(header_address + word * 8, &header[word], 8)) continue;
        words_ok = false;
        break;
      }
      header[2] = header[3] = header[4] = header[5] = header[6] = header[7] = 0;
      if (!words_ok) {
        report.notes.push_back(registration.first + " header unreadable");
        continue;
      }
    }
    {
      std::string line = registration.first + " header:";
      char word[24];
      for (size_t i = 0; i < 16; ++i) {
        std::snprintf(word, sizeof(word), " %llX", static_cast<unsigned long long>(header[i]));
        line += word;
      }
      report.notes.push_back(line);
    }
    for (size_t i = 0; i < 16; ++i) {
      const uint64_t pointer = header[i];
      if (pointer < image_base || pointer >= image_end) continue;
      // The count can sit before the pointer (metadata registration) or after it
      // (code-gen module), so both readings are tried.
      uint64_t counts[2] = {0, 0};
      if (i >= 1) counts[0] = header[i - 1] & 0xFFFFFFFFull;
      if (i + 1 < 16) counts[1] = header[i + 1] & 0xFFFFFFFFull;
      for (const uint64_t count : counts) {
        if (count < 64 || count > 4000000ull) continue;
        ++report.arrays_tested;
        const uint64_t stride = count > 24 ? count / 24 : 1;
        size_t sampled = 0, class_like = 0, type_like = 0;
        std::string sample_name;
        for (uint64_t j = 0; j < count && sampled < 24; j += stride) {
          uint64_t entry = 0;
          if (!reader.read(pointer + j * 8, &entry, sizeof(entry)) || !entry) continue;
          ++sampled;
          std::string name;
          uint32_t name_offset = 0;
          if (detail::class_name(reader, entry, name, name_offset)) {
            ++class_like;
            if (sample_name.empty()) sample_name = name;
            continue;
          }
          // Unity 6: the entries are Il2CppType*, and the class hangs off the
          // first word of the type. This is the array the runtime itself uses, so
          // it is tested before the older "slot holds a class" reading.
          const std::string type_name = detail::type_class_name(reader, entry);
          if (!type_name.empty()) {
            ++type_like;
            if (sample_name.empty()) sample_name = type_name;
            continue;
          }
          uint64_t indirect = 0;
          if (reader.read(entry, &indirect, sizeof(indirect)) &&
              detail::class_name(reader, indirect, name, name_offset)) {
            ++class_like;
            if (sample_name.empty()) sample_name = name;
          }
        }
        char note[224];
        std::snprintf(note, sizeof(note),
                      "  %s+0x%02zX array count=%llu sampled=%zu slots=%zu types=%zu "
                      "first=\"%s\"",
                      registration.first.c_str(), i * 8,
                      static_cast<unsigned long long>(count), sampled, class_like, type_like,
                      sample_name.c_str());
        report.notes.push_back(note);
        // The type table first: it is what the runtime uses, it holds every class
        // (not only the ones with a slot), and its entries survive a layout change.
        bool already_scanned = false;
        for (const uint64_t done : type_arrays_scanned)
          if (done == pointer) already_scanned = true;
        // A fifth of the entries resolving to a class type is enough evidence for
        // the type table (a table of class pointers scores zero here), and the deep
        // scan is bounded, so the bar is deliberately low: missing the table costs
        // another round trip, a false positive costs a second of reading.
        if (sampled && type_like * 5 >= sampled && !already_scanned &&
            type_arrays_scanned.size() < 3) {
          type_arrays_scanned.push_back(pointer);
          const size_t before = report.classes.size();
          detail::scan_type_table(reader, pointer, count, wanted, report,
                                  detail::TypeScanLimits{});
          if (report.classes.size() > before) report.source = "type-table";
        }
        if (!sampled || class_like * 2 < sampled) continue;
        if (report.classes.size() >= wanted.size()) break;
        ++report.arrays_used;
        for (uint64_t j = 0; j < count; ++j) {
          uint64_t entry = 0;
          if (!reader.read(pointer + j * 8, &entry, sizeof(entry)) || !entry) continue;
          uint64_t klass_pointer = entry;
          std::string name;
          uint32_t name_offset = 0;
          if (!detail::class_name(reader, klass_pointer, name, name_offset)) {
            uint64_t indirect = 0;
            if (!reader.read(entry, &indirect, sizeof(indirect)) ||
                !detail::class_name(reader, indirect, name, name_offset))
              continue;
            klass_pointer = indirect;
          }
          bool already = false;
          for (const auto& hit : report.classes)
            if (hit.name == name) already = true;
          if (already) continue;
          bool wanted_name = false;
          for (const auto& name_wanted : wanted)
            if (name == name_wanted) wanted_name = true;
          if (!wanted_name) continue;
          report.classes.push_back(ClassHit{name, klass_pointer, pointer + j * 8, name_offset});
          if (report.classes.size() >= wanted.size()) break;
        }
        if (report.classes.size() >= wanted.size()) break;
      }
      if (report.classes.size() >= wanted.size()) break;
    }
    if (report.classes.size() >= wanted.size()) break;
  }

  for (const auto& hit : report.classes) read_fields(reader, hit.klass, hit.name, field_limit, report);
  return report;
}

}  // namespace nzl::discover
