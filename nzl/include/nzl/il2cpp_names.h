#pragma once
// Finding the Il2Cpp classes by name, without knowing any il2cpp structure at all.
//
// The owner's log settled two things:
//   * the metadata registration is where Cpp2IL said it is (the header words are
//     readable and the counts match a real Il2CppMetadataRegistration);
//   * the `types` array is there too (127263 entries at metareg+0x38), but every
//     entry failed the "type -> class" reading.
//
// That is expected on Unity 6: `Il2CppType.data` is an Il2CppMetadataTypeHandle
// (a pointer into the metadata blob), not an Il2CppClass*. The classes are built
// on the heap and nothing in the image points at them directly.
//
// What no il2cpp version can avoid: an Il2CppClass stores a pointer to its own
// name string, and those strings live in global-metadata's string table, which is
// in the process's memory. So:
//
//   1. find the seven name strings in readable memory (a string starts after a
//      NUL and ends with one - that is exactly the metadata string table layout);
//   2. find eight-byte words equal to those addresses: each hit is a name field
//      inside a class object, so a hit at `h` means a class object at `h - k`;
//   3. the class objects sit in one heap array, so for the right `k` their bases
//      differ by a multiple of one stride and they all carry the same
//      `Il2CppImage*` in their first word. That is the check - no guessing.
//
// Once the objects are known, the field tables are read with the same tolerant
// scanner the rest of the module uses, and the offsets come from the game.

#include <algorithm>
#include <chrono>
#include <functional>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "nzl/il2cpp_discover.h"

namespace nzl::discover {

struct Region {
  uint64_t base = 0;
  uint64_t size = 0;
};

struct NameScanLimits {
  uint64_t max_bytes = 10ull << 30;  // stop after 10 GiB of reading
  size_t block = 64 * 1024;          // the size the driver reliably returns
  // The metadata string table holds *every* name in the game (fields, methods,
  // parameters), so a short class name like "Game" occurs many times. On the
  // owner's build the per-name cap of 24 hid four of the seven classes; the extra
  // work is only an eight-byte membership test per word.
  size_t max_string_hits = 64;       // per name
  size_t max_pointer_hits = 4096;    // in total
  // Every probe is a pass of the driver's scanner over the whole process, and on the
  // owner's build that pass is the slowest thing in the session: 17 s went by inside
  // the first probes and the overlay looked hung. The budget stops the search and
  // uses whatever it has; the class table needs only one named class.
  uint64_t probe_budget_ms = 90000;
  size_t max_probe_names = 7;
};

namespace name_detail {

// Reads one block, halving it on failure: a region can be committed while a page
// inside it is unreadable, and losing the whole 64 KiB block would lose the names
// that sit in the readable part. Returns the size actually read (0 = greedy fail).
inline size_t read_block(Reader& reader, uint64_t address, size_t want, uint8_t* out) {
  for (size_t size = want; size >= 16; size /= 2) {
    if (reader.read(address, out, size)) return size;
  }
  return 0;
}

inline bool identifier_char(char ch) {
  const unsigned char c = static_cast<unsigned char>(ch);
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
         c == '_' || c == '`' || c == '.' || c == '<' || c == '>';
}

// Looks for `text` as a whole string: the byte before it must not continue an
// identifier and the byte after it must be NUL. Without this "Game" would match
// inside "GameObject" and every random buffer would produce hits.
inline bool find_strings(const char* block, size_t size, uint64_t address,
                         const std::string& text, std::vector<uint64_t>& out,
                         size_t limit) {
  if (text.empty() || size <= text.size()) return false;
  bool found = false;
  const char first = text[0];
  const size_t last = size - text.size() - 1;
  for (size_t i = 0; i <= last; ++i) {
    if (block[i] != first) continue;
    if (i > 0 && identifier_char(block[i - 1])) continue;
    if (std::memcmp(block + i, text.data(), text.size()) != 0) continue;
    if (block[i + text.size()] != '\0') continue;
    out.push_back(address + i);
    found = true;
    if (out.size() >= limit) break;
  }
  return found;
}

inline int percentage(size_t part, size_t whole) {
  return whole ? static_cast<int>((part * 100) / whole) : 0;
}

}  // namespace name_detail

// Fills `report` with whatever it can prove. Returns the number of classes found.
using Progress = std::function<void(uint64_t bytes_read, size_t regions_done, const char* pass)>;

// A search for an eight-byte value anywhere in the process, done by the driver's
// kernel-side scanner instead of by copying memory into this program. That is what
// makes the class search complete: the previous version walked readable memory
// itself, stopped at its byte budget (6 GiB of a much larger heap on the owner's
// build) and therefore never saw the pointers to four of the seven class names.
struct PointerFinder {
  virtual ~PointerFinder() = default;
  // Appends up to `limit` addresses whose qword equals `value`. Returns the count.
  virtual size_t find(uint64_t value, std::vector<uint64_t>& out, size_t limit) = 0;
};

namespace name_detail {

// An Il2CppClass starts with its Il2CppImage*, and an Il2CppImage starts with the
// module name ("Assembly-CSharp.dll"). That pair is what tells a class object
// apart from any other struct that happens to point at the same name string, and
// it works for classes of every assembly, not only the ones that share one image.
inline std::string module_of_class(Reader& reader, uint64_t base, uint64_t* image_out) {
  uint64_t image = 0;
  if (!reader.read(base, &image, sizeof(image))) return {};
  if (!detail::plausible(image)) return {};
  uint64_t name_pointer = 0;
  if (!reader.read(image, &name_pointer, sizeof(name_pointer))) return {};
  if (!detail::plausible(name_pointer)) return {};
  const std::string text = detail::read_text(reader, name_pointer, 96);
  if (text.size() < 5) return {};
  if (text.find(".dll") == std::string::npos) return {};
  for (const char ch : text) {
    const unsigned char uch = static_cast<unsigned char>(ch);
    if (uch < 0x20 || uch > 0x7E) return {};
  }
  if (image_out) *image_out = image;
  return text;
}

// A class pointer is not only reachable by its name: il2cpp keeps every class of
// the process in one contiguous `Il2CppClass*` table (MetadataCache's type-info
// table, one entry per metadata type, calloc'ed once at startup). The name scan
// finds three classes reliably and then runs out - the other four are still in that
// table, behind a name pointer the pointer search never saw. So: take a class that
// was validated by name, ask the driver where that pointer is stored, check that
// the neighbourhood looks like a class table (entries whose name field points into
// the metadata blob), and read the whole table. Every wanted name is then one table
// lookup, with no second pass over the heap.
struct ClassTable {
  uint64_t base = 0;
  uint64_t entries = 0;
  size_t index = 0;
};

// Every table slot holds a class pointer, and the class's name field is one more
// dereference away: the two-level read is batched, so a 40 000-entry table costs
// ~650 round trips instead of one per entry.
inline void read_name_pointers(Reader& reader, uint64_t slots, size_t count,
                               uint32_t name_offset, std::vector<uint64_t>& classes,
                               std::vector<uint64_t>& names) {
  classes.assign(count, 0);
  names.assign(count, 0);
  if (!count) return;
  std::vector<uint64_t> addresses(count);
  for (size_t i = 0; i < count; ++i) addresses[i] = slots + i * 8;
  reader.read_words(addresses.data(), classes.data(), count);
  for (size_t i = 0; i < count; ++i)
    addresses[i] = classes[i] ? classes[i] + name_offset : 0;
  // A zero address would read the page at 0; the transport refuses it and the value
  // stays zero, but skipping the whole array is cheaper than 64 failed transfers.
  std::vector<uint64_t> safe(count, 0);
  size_t live = 0;
  for (size_t i = 0; i < count; ++i)
    if (addresses[i]) safe[live++] = addresses[i];
  std::vector<uint64_t> read_back(live, 0);
  if (live) reader.read_words(safe.data(), read_back.data(), live);
  for (size_t i = 0, k = 0; i < count; ++i)
    if (addresses[i]) names[i] = read_back[k++];
}

// How many of `count` table slots lead to a class whose name pointer is in the blob.
inline size_t blob_words(Reader& reader, uint64_t slots, size_t count,
                         uint32_t name_offset, uint64_t lo, uint64_t hi) {
  std::vector<uint64_t> classes, names;
  read_name_pointers(reader, slots, count, name_offset, classes, names);
  size_t inside = 0;
  for (const uint64_t name : names)
    if (name >= lo && name < hi) ++inside;
  return inside;
}

// The metadata blob is read once for the strings; keeping it turns naming a table
// entry into a pointer into that buffer instead of a transfer per entry. A 34 MB
// blob and 50 000 entries is the difference between a second and a minute.
inline std::string blob_text(const std::vector<uint8_t>& blob, uint64_t blob_base,
                             uint64_t pointer, size_t max_length = 96) {
  if (blob.empty() || pointer < blob_base) return {};
  const uint64_t offset = pointer - blob_base;
  if (offset >= blob.size()) return {};
  std::string text;
  for (size_t i = 0; i < max_length && offset + i < blob.size(); ++i) {
    const char ch = static_cast<char>(blob[static_cast<size_t>(offset + i)]);
    if (!ch) break;
    const unsigned char uch = static_cast<unsigned char>(ch);
    if (uch < 0x20 || uch > 0x7E) return {};
    text.push_back(ch);
  }
  return text;
}

// Finds the class table that holds `known_class`. `lo`/`hi` bound the metadata blob,
// so "the entry's name points into the metadata" is the test that separates a class
// table from any other array of pointers.
inline bool find_class_table(Reader& reader, PointerFinder* finder, uint64_t known_class,
                             uint32_t name_offset, uint64_t lo, uint64_t hi,
                             uint64_t max_entries, ClassTable* out) {
  if (!finder || !known_class || hi <= lo) return false;
  std::vector<uint64_t> holders;
  // A class pointer that has instances is stored thousands of times (every object's
  // first word), so the table slot is not necessarily among the first hits. The
  // neighbours separate the two in one batched read: an object reference sits inside
  // an object, next to arbitrary fields, while a table slot has class pointers on
  // both sides.
  finder->find(known_class, holders, 4096);
  std::vector<uint64_t> neighbours;
  std::vector<uint64_t> neighbour_addresses;
  neighbour_addresses.reserve(holders.size() * 2);
  for (const uint64_t holder : holders) {
    if (!holder || (holder & 7)) continue;
    neighbour_addresses.push_back(holder - 8);
    neighbour_addresses.push_back(holder + 8);
  }
  neighbours.assign(neighbour_addresses.size(), 0);
  if (!neighbour_addresses.empty())
    reader.read_words(neighbour_addresses.data(), neighbours.data(),
                      neighbour_addresses.size());
  std::vector<uint64_t> candidates;
  for (size_t i = 0; i < holders.size(); ++i) {
    const uint64_t holder = holders[i];
    if (!holder || (holder & 7)) continue;
    if (!detail::plausible(neighbours[i * 2]) && !detail::plausible(neighbours[i * 2 + 1]))
      continue;
    candidates.push_back(holder);
    if (candidates.size() >= 512) break;
  }
  if (candidates.empty()) candidates = holders;
  ClassTable best;
  for (const uint64_t holder : candidates) {
    if (!holder || (holder & 7)) continue;
    // 33 entries around the known class: a class table has a name pointer into the
    // blob for nearly every one, a vtable or a random struct has almost none.
    const size_t window = 16;
    if (holder < window * 8) continue;
    const size_t inside = blob_words(reader, holder - window * 8, window * 2 + 1, name_offset, lo, hi);
    if (inside < 12) continue;
    // The table is contiguous: grow in chunks while the density holds.
    const uint64_t chunk = 256;
    uint64_t start = holder - window * 8;
    uint64_t end = holder + window * 8 + 8;
    while (start >= chunk * 8 &&
           blob_words(reader, start - chunk * 8, chunk, name_offset, lo, hi) >= chunk / 4) {
      start -= chunk * 8;
      if ((end - start) / 8 > max_entries) break;
    }
    // Sparse runs of dead slots (stripped / generic types with no class pointer)
    // used to stop the growth here, and the classes at the very end of the table
    // (Game.dll) were simply cut off. Walk over up to two dead chunks at a time,
    // but only if a live chunk follows; anything wider means the table really
    // ended.
    {
      size_t dead = 0;
      uint64_t at = end;
      while (dead <= 2 && (at - start) / 8 + chunk <= max_entries) {
        if (blob_words(reader, at, chunk, name_offset, lo, hi) >= chunk / 4) {
          for (size_t i = 0; i <= dead; ++i) { end += chunk * 8; at += chunk * 8; }
          dead = 0;
          continue;
        }
        ++dead;
        at += chunk * 8;
        if (dead > 2) break;
      }
      // If nothing live ever followed the dead chunks, roll back to the last
      // confirmed-alive end (end is only advanced inside the success branch).
    }
    const uint64_t entries = (end - start) / 8;
    if (entries <= 32) continue;
    if (entries > best.entries) best = ClassTable{start, entries, static_cast<size_t>((holder - start) / 8)};
  }
  if (!best.entries) return false;
  if (out) *out = best;
  return true;
}

// Reads the table and keeps the entries whose own name string is one of the wanted
// ones. The pointer is read in batches; the string behind it is only read when the
// pointer is inside the metadata blob, and the comparison is on the text, because a
// name such as "Game" occurs many times in the metadata and the class of this build
// points at whichever copy il2cpp used - matching on the addresses the first pass
// happened to collect is exactly what left four classes missing.
inline size_t harvest_class_table(Reader& reader, const ClassTable& table,
                                  uint32_t name_offset,
                                  const std::vector<std::string>& wanted,
                                  const std::vector<uint64_t>& strings,
                                  const std::vector<size_t>& owners, uint64_t lo,
                                  uint64_t hi, const std::vector<uint8_t>& blob,
                                  uint64_t blob_base, Report& report, size_t limit,
                                  uint64_t* looked_at) {
  if (!table.entries || strings.size() != owners.size()) return 0;
  const size_t before = report.classes.size();
  const size_t chunk = 2048;
  std::vector<uint64_t> classes, names_of;
  size_t seen = 0;
  for (uint64_t first = 0; first < table.entries && report.classes.size() < limit;
       first += chunk) {
    const size_t count = static_cast<size_t>(std::min<uint64_t>(chunk, table.entries - first));
    read_name_pointers(reader, table.base + first * 8, count, name_offset, classes, names_of);
    for (size_t i = 0; i < count; ++i) {
      const uint64_t pointer = names_of[i];
      if (!pointer || pointer < lo || pointer >= hi) continue;
      ++seen;
      size_t index = wanted.size();
      const auto fast = std::lower_bound(strings.begin(), strings.end(), pointer);
      if (fast != strings.end() && *fast == pointer)
        index = owners[static_cast<size_t>(fast - strings.begin())];
      else {
        const std::string text = blob.empty()
                                     ? detail::read_text(reader, pointer, 96)
                                     : blob_text(blob, blob_base, pointer);
        for (size_t w = 0; w < wanted.size(); ++w)
          if (wanted[w] == text) index = w;
      }
      if (index >= wanted.size()) continue;
      bool already = false;
      for (const auto& existing : report.classes)
        if (existing.name == wanted[index]) already = true;
      if (already) continue;
      const uint64_t entry = table.base + (first + i) * 8;
      report.classes.push_back(ClassHit{wanted[index], classes[i], entry, name_offset});
    }
  }
  if (looked_at) *looked_at = seen;
  const size_t added = report.classes.size() - before;
  if (added) {
    char note[224];
    std::snprintf(note, sizeof(note),
                  "name scan: class table at 0x%llX, %llu entries, %zu of %zu classes "
                  "named",
                  static_cast<unsigned long long>(table.base),
                  static_cast<unsigned long long>(table.entries), added,
                  wanted.size());
    report.notes.push_back(note);
  }
  return added;
}

}  // namespace name_detail

// One image means one heap: every object whose first word is that image is a class
// of that assembly, so listing them is a value search and a name read each - the
// whole class table of the game in a fraction of a second.
inline size_t expand_by_image(Reader& reader, const std::vector<Region>& regions,
                              uint64_t image_word, uint32_t name_offset,
                              const std::vector<std::string>& wanted, Report& report,
                              const Progress& progress = {},
                              PointerFinder* finder = nullptr) {
  const size_t before = report.classes.size();

  auto consider = [&](uint64_t base) {
    if (!detail::plausible(base)) return;
    uint64_t name_pointer = 0;
    if (!reader.read(base + name_offset, &name_pointer, sizeof(name_pointer))) return;
    if (!detail::plausible(name_pointer)) return;
    const std::string name = detail::read_text(reader, name_pointer, 48);
    if (!detail::identifier(name)) return;
    bool wanted_name = false;
    for (const auto& want_name : wanted)
      if (name == want_name) wanted_name = true;
    if (!wanted_name) return;
    for (const auto& hit : report.classes)
      if (hit.name == name) return;
    report.classes.push_back(ClassHit{name, base, base, name_offset});
    read_fields(reader, base, name, 96, report);
  };

  size_t candidates = 0;
  if (finder) {
    std::vector<uint64_t> hits;
    finder->find(image_word, hits, 8192);
    candidates = hits.size();
    for (const uint64_t base : hits) consider(base);
  } else {
    std::vector<uint8_t> buffer(64 * 1024 + 64, 0);
    uint64_t read_total = 0;
    size_t done = 0;
    for (const auto& region : regions) {
      ++done;
      if (progress && (done % 64) == 0) progress(read_total, done, "expand");
      for (uint64_t offset = 0; offset < region.size;) {
        const size_t want =
            static_cast<size_t>(std::min<uint64_t>(64 * 1024, region.size - offset));
        const size_t got =
            name_detail::read_block(reader, region.base + offset, want, buffer.data());
        if (!got) {
          offset += 0x1000;
          continue;
        }
        read_total += got;
        for (size_t p = 0; p + 8 <= got; p += 8) {
          uint64_t value = 0;
          std::memcpy(&value, buffer.data() + p, 8);
          if (value != image_word) continue;
          ++candidates;
          consider(region.base + offset + p);
        }
        offset += got;
      }
    }
  }
  if (report.classes.size() > before) {
    char note[192];
    std::snprintf(note, sizeof(note),
                  "expand: %zu more classes from image 0x%llX (%zu candidates)",
                  report.classes.size() - before, static_cast<unsigned long long>(image_word),
                  candidates);
    report.notes.push_back(note);
  }
  return report.classes.size() - before;
}

inline size_t discover_by_names(Reader& reader, const std::vector<Region>& regions,
                                const std::vector<std::string>& wanted, Report& report,
                                const NameScanLimits& limits = NameScanLimits{},
                                const Progress& progress = {},
                                PointerFinder* finder = nullptr) {
  const size_t previous = report.classes.size();
  if (wanted.empty()) return 0;
  std::vector<uint8_t> buffer(limits.block + 64, 0);

  // ---- 1. the name strings ------------------------------------------------
  // The names live in global-metadata's string table, which is one mapped blob
  // that starts with the 0xFAB11BAF header. Looking for the header first turns a
  // multi-gigabyte search into a 34 MB one; if it is not found the big regions are
  // searched as before.
  // The metadata blob is the only place these names exist as strings, so the
  // regions are tried in the order most likely to hold it - the one with the
  // metadata header first, then the sizes a 34 MB blob usually has - and the
  // search stops as soon as every name has a string.
  std::vector<Region> search;
  std::vector<Region> sized;
  for (const auto& region : regions) {
    if (region.size < (1ull << 20)) continue;
    const bool likely = region.size >= (16ull << 20) && region.size <= (128ull << 20);
    if (likely) sized.push_back(region);
    search.push_back(region);
  }
  if (search.empty()) search = regions;
  std::vector<Region> ordered;
  for (const auto& region : sized) ordered.push_back(region);
  for (const auto& region : search) {
    bool already = false;
    for (const auto& existing : ordered)
      if (existing.base == region.base) already = true;
    if (!already) ordered.push_back(region);
  }
  search.swap(ordered);

  std::vector<uint64_t> string_hits(wanted.size() * limits.max_string_hits, 0);
  std::vector<size_t> string_count(wanted.size(), 0);
  uint64_t metadata_base = 0;
  uint64_t metadata_end = 0;
  uint64_t metadata_string_base = 0;  // the string table inside the blob
  uint64_t metadata_string_end = 0;
  for (const auto& region : search) {
    uint32_t magic = 0;
    if (!reader.read(region.base, &magic, sizeof(magic))) continue;
    if (magic != 0xFAB11BAFu) continue;
    metadata_base = region.base;
    metadata_end = region.base + region.size;
    // The blob starts with Il2CppGlobalMetadataHeader: sanity, version, then the
    // string-literal and string tables as (offset, size) pairs.
    //
    // Unity 6 (metadata v39) moved the layout: header[6]/header[7] are the string
    // offset and the string COUNT, not a (offset, byte size) pair. Reading
    // header[7] bytes from header[6] produced a 31 989-byte window that held 0 of
    // the wanted names on the 2026-12-03 live run ("0 names with a string"), and
    // the whole fallback class search died on it. The class-name strings are a
    // few kilobytes inside a 34 MB blob; scanning the whole blob costs a second
    // and cannot be wrong.
    uint32_t header[8] = {};
    uint32_t metadata_version = 0;
    if (reader.read(region.base, header, sizeof(header)) && header[0] == 0xFAB11BAFu)
      metadata_version = header[1];
    metadata_string_base = metadata_base;
    metadata_string_end = metadata_end;
    char note[192];
    std::snprintf(note, sizeof(note),
                  "name scan: metadata v%u, scanning whole blob (%llu bytes)",
                  metadata_version,
                  static_cast<unsigned long long>(metadata_end - metadata_base));
    report.notes.push_back(note);
    report.notes.push_back("name scan: global-metadata found in memory");
    break;
  }

  const auto scan_t0 = std::chrono::steady_clock::now();
  std::vector<uint8_t> blob;
  if (metadata_string_base && metadata_string_end > metadata_string_base &&
      metadata_string_end - metadata_string_base <= (192ull << 20))
    blob.assign(static_cast<size_t>(metadata_string_end - metadata_string_base), 0);

  // One pass over each block for all names at once: searching the 34 MB blob once per
  // name was 11 passes of 65 536 byte comparisons, which is where the seconds in
  // "[name-scan] pointers: 32 MiB read ... 17265ms" went.
  std::vector<uint8_t> first_bytes(256, 0);
  std::vector<std::vector<size_t>> by_first(256);
  for (size_t i = 0; i < wanted.size(); ++i)
    if (!wanted[i].empty()) {
      by_first[static_cast<unsigned char>(wanted[i][0])].push_back(i);
      first_bytes[static_cast<unsigned char>(wanted[i][0])] = 1;
    }
  const auto found_at = [&](const char* block, size_t got, size_t p, uint64_t base,
                            size_t index) {
    const std::string& text = wanted[index];
    if (p + text.size() >= got) return false;
    if (std::memcmp(block + p, text.data(), text.size()) != 0) return false;
    if (block[p + text.size()] != '\0') return false;
    if (p && name_detail::identifier_char(block[p - 1])) return false;
    if (string_count[index] >= limits.max_string_hits) return false;
    string_hits[index * limits.max_string_hits + string_count[index]++] = base + p;
    return true;
  };

  // Hard wall-clock budget for the name pass (the "budget 45 s" in the overlay's
  // log line was a lie before: this loop never checked the clock). Without it an
  // unreadable or huge region kept the driver busy for far longer than the caller
  // promised, and END had to be used.
  const auto names_deadline =
      scan_t0 + std::chrono::milliseconds(limits.probe_budget_ms);
  bool names_budget_hit = false;
  uint64_t scanned = 0;
  size_t regions_used = 0;
  for (const auto& region : search) {
    if (names_budget_hit) break;
    if (!region.size || scanned >= limits.max_bytes) continue;
    if (metadata_base && region.base != metadata_base) continue;
    if (std::chrono::steady_clock::now() >= names_deadline) {
      names_budget_hit = true;
      break;
    }
    ++regions_used;
    uint64_t first = 0, last = region.size;
    if (metadata_string_base && region.base == metadata_base) {
      first = metadata_string_base - region.base;
      last = metadata_string_end - region.base;
    }
    size_t consecutive_failures = 0;
    for (uint64_t offset = first; offset < last && scanned < limits.max_bytes;) {
      if (std::chrono::steady_clock::now() >= names_deadline) {
        names_budget_hit = true;
        break;
      }
      const size_t want =
          static_cast<size_t>(std::min<uint64_t>(limits.block, last - offset));
      const size_t got =
          name_detail::read_block(reader, region.base + offset, want, buffer.data());
      if (!got) {
        // A region the driver cannot read at all must not be ground through
        // 4 KiB at a time (12 failing driver calls per step). Give up on the
        // region after a few bad steps instead.
        if (++consecutive_failures >= 3) break;
        offset += 0x1000;
        continue;
      }
      consecutive_failures = 0;
      scanned += got;
      if (!blob.empty()) {
        const uint64_t at = region.base + offset;
        if (at >= metadata_string_base && at + got <= metadata_string_end)
          std::memcpy(blob.data() + (at - metadata_string_base), buffer.data(), got);
      }
      const char* block = reinterpret_cast<const char*>(buffer.data());
      for (size_t p = 0; p < got; ++p) {
        if (!first_bytes[static_cast<unsigned char>(block[p])]) continue;
        for (const size_t index : by_first[static_cast<unsigned char>(block[p])])
          found_at(block, got, p, region.base + offset, index);
      }
      offset += got;
      if (progress && (scanned & ((64u << 20) - 1)) < got)
        progress(scanned, regions_used, "names");
    }
    size_t with_strings = 0;
    for (size_t i = 0; i < wanted.size(); ++i)
      if (string_count[i]) ++with_strings;
    if (with_strings == wanted.size()) break;
    if (metadata_base) break;
  }
  if (names_budget_hit)
    report.notes.push_back("name scan: 45 s budget exhausted, using partial results");

  size_t names_with_strings = 0;
  size_t total_strings = 0;
  for (size_t i = 0; i < wanted.size(); ++i) {
    if (!string_count[i]) continue;
    ++names_with_strings;
    total_strings += string_count[i];
  }
  {
    char note[256];
    std::snprintf(note, sizeof(note),
                  "name scan: read %llu KiB of %zu regions%s, %zu names with a string, "
                  "%zu candidate strings",
                  static_cast<unsigned long long>(scanned >> 10), regions_used,
                  metadata_base ? " (metadata blob only)" : "", names_with_strings,
                  total_strings);
    report.notes.push_back(note);
    char timing[192];
    std::snprintf(timing, sizeof(timing), "name scan: string pass took %lld ms",
                  static_cast<long long>(
                      std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - scan_t0).count()));
    report.notes.push_back(timing);
  }
  if (!total_strings) return 0;

  // ---- 2. every place those strings are pointed at ------------------------
  struct Hit {
    uint64_t address = 0;
    size_t name_index = 0;
  };
  std::vector<Hit> hits;

  // Which objects are classes: the name offset is one value for every class, so the
  // offset that validates the most classes wins. Validation is the image pair
  // (Il2CppClass -> Il2CppImage -> "*.dll" module name), not a shared image value,
  // because the seven classes do not all live in one assembly on this build.
  struct Choice {
    uint32_t name_offset = 0;
    size_t classes = 0;
    std::vector<uint64_t> images;
  };
  Choice best;
  const auto validate = [&]() {
    for (uint32_t name_offset = 0x08; name_offset <= 0x38; name_offset += 8) {
      size_t accepted = 0;
      std::vector<uint64_t> images;
      for (const auto& hit : hits) {
        if (hit.address < name_offset) continue;
        uint64_t image = 0;
        if (name_detail::module_of_class(reader, hit.address - name_offset, &image).empty())
          continue;
        ++accepted;
        if (std::find(images.begin(), images.end(), image) == images.end())
          images.push_back(image);
      }
      if (accepted > best.classes) best = Choice{name_offset, accepted, images};
    }
    return best.classes;
  };

  if (finder) {
    // One probe names one class, and one named class is enough: the class table below
    // turns it into all seven. The names are tried rarest first - a name with one
    // string in the metadata lands on its class in a single pass, while "Game" occurs
    // dozens of times and its probe returns mostly decoys - and each probe is checked
    // before the next one, because a probe that finds pointers to a decoy string
    // still tells nothing about the classes.
    std::vector<size_t> order(wanted.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
      if (string_count[a] != string_count[b]) return string_count[a] < string_count[b];
      return wanted[a] < wanted[b];
    });
    const auto probe_t0 = std::chrono::steady_clock::now();
    size_t probed_names = 0;
    size_t probes = 0;
    for (const size_t i : order) {
      if (!string_count[i]) continue;
      if (probed_names >= limits.max_probe_names) break;
      const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - probe_t0).count();
      if (static_cast<uint64_t>(elapsed_ms) > limits.probe_budget_ms) {
        report.notes.push_back("name scan: probe budget spent after " +
                               std::to_string(probes) + " probes");
        break;
      }
      ++probed_names;
      const size_t before_hits = hits.size();
      std::vector<uint64_t> found;
      const size_t count = std::min<size_t>(string_count[i], 2);
      for (size_t j = 0; j < count; ++j) {
        finder->find(string_hits[i * limits.max_string_hits + j], found, 64);
        ++probes;
      }
      for (const uint64_t address : found) hits.push_back(Hit{address, i});
      if (progress) progress(scanned, regions_used, "pointers");
      validate();
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - probe_t0).count();
      report.notes.push_back("name scan: probe " + wanted[i] + " -> " +
                             std::to_string(found.size()) + " pointers, " +
                             std::to_string(best.classes) + " classes, " +
                             std::to_string(static_cast<long long>(elapsed)) + " ms");
      // One validated class is enough to locate the class table (section 3b);
      // probing the rest up front was wasted driver time. The names the table
      // cannot name get their own targeted probe below.
      if (best.classes) break;
      (void)before_hits;
    }
    report.notes.push_back("name scan: pointer search done by the driver's scanner");
  } else {
    std::vector<uint64_t> all;
    for (size_t i = 0; i < wanted.size(); ++i)
      for (size_t j = 0; j < string_count[i]; ++j)
        all.push_back(string_hits[i * limits.max_string_hits + j]);
    std::sort(all.begin(), all.end());
    scanned = 0;
    for (const auto& region : regions) {
      if (!region.size || scanned >= limits.max_bytes) continue;
      for (uint64_t offset = 0; offset < region.size && scanned < limits.max_bytes;) {
        const size_t want =
            static_cast<size_t>(std::min<uint64_t>(limits.block, region.size - offset));
        const size_t got =
            name_detail::read_block(reader, region.base + offset, want, buffer.data());
        if (!got) {
          offset += 0x1000;
          continue;
        }
        scanned += got;
        for (size_t p = 0; p + 8 <= got; p += 8) {
          uint64_t value = 0;
          std::memcpy(&value, buffer.data() + p, 8);
          if (value < all.front() || value > all.back()) continue;
          if (!std::binary_search(all.begin(), all.end(), value)) continue;
          const uint64_t at = region.base + offset + p;
          for (size_t i = 0; i < wanted.size(); ++i)
            for (size_t j = 0; j < string_count[i]; ++j)
              if (string_hits[i * limits.max_string_hits + j] == value)
                hits.push_back(Hit{at, i});
          if (hits.size() >= limits.max_pointer_hits) break;
        }
        if (hits.size() >= limits.max_pointer_hits) break;
        offset += got;
      }
      if (hits.size() >= limits.max_pointer_hits) break;
    }
  }
  if (hits.size() > limits.max_pointer_hits) hits.resize(limits.max_pointer_hits);
  {
    char note[192];
    std::snprintf(note, sizeof(note), "name scan: %zu pointers to those strings", hits.size());
    report.notes.push_back(note);
  }
  if (hits.empty()) return 0;

  // ---- 3. which objects are classes (already validated above) -------------
  if (!best.classes) validate();
  {
    char note[224];
    std::snprintf(note, sizeof(note),
                  "name scan: name offset +0x%X validates %zu classes in %zu image(s)",
                  best.name_offset, best.classes, best.images.size());
    report.notes.push_back(note);
  }
  if (!best.classes) return 0;

  for (const auto& hit : hits) {
    if (hit.address < best.name_offset) continue;
    const uint64_t base = hit.address - best.name_offset;
    if (name_detail::module_of_class(reader, base, nullptr).empty()) continue;
    const std::string& name = wanted[hit.name_index];
    bool already = false;
    for (const auto& existing : report.classes)
      if (existing.name == name) already = true;
    if (already) continue;
    report.classes.push_back(ClassHit{name, base, base, best.name_offset});
    char note[192];
    std::snprintf(note, sizeof(note), "name scan: %s at 0x%llX (name +0x%X)",
                  name.c_str(), static_cast<unsigned long long>(base), best.name_offset);
    report.notes.push_back(note);
  }

  // ---- 3b. the class table that holds the classes just validated -----------
  // Three classes by name and nothing else is what the last two runs produced: the
  // pointer search sees only the objects that spell their own name, and the rest of
  // the classes sit behind name pointers it never found. Every class of the process
  // is in one contiguous table though, so one known class is enough to read them
  // all by name. This is why the run does not depend on the string pass covering
  // every object any more.
  if (finder && report.classes.size() > previous) {
    if (progress) progress(scanned, regions_used, "table");
    std::vector<uint64_t> strings;
    std::vector<size_t> owners;
    for (size_t i = 0; i < wanted.size(); ++i)
      for (size_t j = 0; j < string_count[i]; ++j) {
        strings.push_back(string_hits[i * limits.max_string_hits + j]);
        owners.push_back(i);
      }
    std::vector<size_t> order(strings.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(),
              [&](size_t a, size_t b) { return strings[a] < strings[b]; });
    std::vector<uint64_t> sorted_strings;
    std::vector<size_t> sorted_owners;
    for (const size_t i : order) {
      sorted_strings.push_back(strings[i]);
      sorted_owners.push_back(owners[i]);
    }
    uint64_t lo = metadata_string_base;
    uint64_t hi = metadata_string_end;
    if (!lo || hi <= lo) {
      lo = *std::min_element(sorted_strings.begin(), sorted_strings.end());
      hi = *std::max_element(sorted_strings.begin(), sorted_strings.end()) + 8192;
    }
    // One known class is enough to locate the single contiguous class table and
    // harvest every wanted name from it; the loop over the other found classes
    // used to re-read the same 12833 entries once per class (six 6-second passes
    // in the live log) and found nothing new.
    for (size_t c = previous; c < report.classes.size() && report.classes.size() < wanted.size();
         ++c) {
      name_detail::ClassTable table;
      if (!name_detail::find_class_table(reader, finder, report.classes[c].klass,
                                         best.name_offset, lo, hi, 1u << 20, &table))
        continue;
      uint64_t looked_at = 0;
      const auto table_t0 = std::chrono::steady_clock::now();
      name_detail::harvest_class_table(reader, table, best.name_offset, wanted,
                                       sorted_strings, sorted_owners, lo, hi, blob,
                                       metadata_string_base, report, wanted.size(),
                                       &looked_at);
      {
        char timing[192];
        std::snprintf(timing, sizeof(timing), "name scan: table read took %lld ms",
                      static_cast<long long>(
                          std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - table_t0).count()));
        report.notes.push_back(timing);
      }
      if (looked_at) {
        char note[192];
        std::snprintf(note, sizeof(note),
                      "name scan: table entry names read: %llu pointers inside the "
                      "metadata",
                      static_cast<unsigned long long>(looked_at));
        report.notes.push_back(note);
      }
      break;  // one table, one harvest
    }
  }

  // ---- 3c. targeted probes for the names the table could not name ----
  // The class table names what is in it; on this build "Game" and "GameModel"
  // are the two it never returned. Probing all seven names up front kept the
  // session busy for 30-60 s for nothing; probing only the missing ones is two
  // driver sweeps.
  if (finder && report.classes.size() < wanted.size()) {
    std::vector<size_t> missing;
    for (size_t i = 0; i < wanted.size(); ++i) {
      if (!string_count[i]) continue;
      bool have = false;
      for (const auto& cls : report.classes)
        if (cls.name == wanted[i]) { have = true; break; }
      if (!have) missing.push_back(i);
    }
    if (!missing.empty()) {
      const auto targeted_t0 = std::chrono::steady_clock::now();
      for (const size_t i : missing) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - targeted_t0).count();
        if (static_cast<uint64_t>(elapsed_ms) > limits.probe_budget_ms) break;
        std::vector<uint64_t> found;
        const size_t count = std::min<size_t>(string_count[i], 2);
        for (size_t j = 0; j < count; ++j)
          finder->find(string_hits[i * limits.max_string_hits + j], found, 64);
        for (const uint64_t address : found) {
          hits.push_back(Hit{address, i});
          char cand[256];
          if (address >= best.name_offset &&
              name_detail::module_of_class(reader, address - best.name_offset,
                                           nullptr).empty())
            std::snprintf(cand, sizeof(cand),
                          "name scan: candidate %s @0x%llX rejected: module_of_class",
                          wanted[i].c_str(), static_cast<unsigned long long>(address));
          else
            std::snprintf(cand, sizeof(cand),
                          "name scan: candidate %s @0x%llX passed module_of_class (+0x%X)",
                          wanted[i].c_str(), static_cast<unsigned long long>(address),
                          best.name_offset);
          report.notes.push_back(cand);
        }
        if (progress) progress(scanned, regions_used, "pointers");
        validate();
        report.notes.push_back("name scan: targeted probe " + wanted[i] + " -> " +
                               std::to_string(found.size()) + " pointers");
      }
      for (const auto& hit : hits) {
        if (hit.address < best.name_offset) continue;
        const uint64_t base = hit.address - best.name_offset;
        if (name_detail::module_of_class(reader, base, nullptr).empty()) continue;
        const std::string& name = wanted[hit.name_index];
        bool already = false;
        for (const auto& existing : report.classes)
          if (existing.name == name) already = true;
        if (already) continue;
        report.classes.push_back(ClassHit{name, base, base, best.name_offset});
        char note[192];
        std::snprintf(note, sizeof(note), "name scan: %s at 0x%llX (name +0x%X, targeted probe)",
                      name.c_str(), static_cast<unsigned long long>(base), best.name_offset);
        report.notes.push_back(note);
      }
    }
  }

  // ---- 4. the rest of each image's classes -------------------------------
  // Whatever the pointer search missed is found by listing every object of the
  // same assembly: a value search for the image pointer plus a name read each.
  for (const uint64_t image : best.images) {
    if (report.classes.size() >= wanted.size()) break;
    expand_by_image(reader, regions, image, best.name_offset, wanted, report, progress,
                    finder);
  }

  for (size_t i = previous; i < report.classes.size(); ++i) {
    const bool described = std::any_of(
        report.fields.begin(), report.fields.end(),
        [&](const FieldHit& hit) { return hit.owner == report.classes[i].name; });
    if (!described)
      read_fields(reader, report.classes[i].klass, report.classes[i].name, 96, report);
  }
  if (report.classes.size() > previous && report.source.empty()) report.source = "name-scan";
  return report.classes.size() - previous;
}

}  // namespace nzl::discover
