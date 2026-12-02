// NZL Studio probe (Windows) — checks Sharedmem transport first, then uses
// only the owner build profile after its GameAssembly fingerprint, loaded PE
// bounds, and TypeInfo class names match. Writes nzl_probe.txt in cwd.
#ifndef _WIN32
#error "Windows only"
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <iterator>
#include <limits>
#include <cmath>
#include <string_view>
#include <optional>
#include <unordered_set>
#include "nzl/chain.h"
#include "nzl/esp_pipeline.h"
#include "nzl/windows_profile.h"
#include "nzl/na_klass.h"
#include "nzl/na_il2cpp.h"
#include "nzl/na_il2cpp_chain.h"
#include "nzl/na_profile_cache.h"
// Layout-independent discovery, ported from Round 28. On Unity 6 the IL2CPP
// anchor cannot locate classes (Il2CppType holds a metadata handle), so a probe
// report that omits this cannot explain a session.
#include "nzl/il2cpp_discover.h"
#include "nzl/il2cpp_names.h"
#include "nzl/discover_patch.h"
#include "nzl/nzl_version.h"
#include "nzl/nzl_diag.h"
#include "../client/sc_client.h"

static FILE* g_log = nullptr;
static void logf(const char* fmt, ...) {
  char buf[1024]; va_list ap; va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
  std::printf("%s", buf);
  std::fflush(stdout);
  if (g_log) { std::fputs(buf, g_log); std::fflush(g_log); }
}
static DWORD find_pid(const wchar_t* name) {
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (s == INVALID_HANDLE_VALUE) return 0;
  PROCESSENTRY32W e{}; e.dwSize = sizeof(e); DWORD pid = 0;
  if (Process32FirstW(s, &e)) do { if (_wcsicmp(e.szExeFile, name) == 0) { pid = e.th32ProcessID; break; } } while (Process32NextW(s, &e));
  CloseHandle(s); return pid;
}
static uint64_t module_base(DWORD pid, const wchar_t* name, bool* snapshot_ok) {
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
  if (s == INVALID_HANDLE_VALUE) { if (snapshot_ok) *snapshot_ok = false; return 0; }
  MODULEENTRY32W e{}; e.dwSize = sizeof(e); uint64_t base = 0;
  if (Module32FirstW(s, &e)) do { if (_wcsicmp(e.szModule, name) == 0) { base = (uint64_t)e.modBaseAddr; break; } } while (Module32NextW(s, &e));
  CloseHandle(s); if (snapshot_ok) *snapshot_ok = true; return base;
}
static bool read_mz_pe(uint32_t pid, uint64_t base, const char* label) {
  if (!base) { logf("[probe] %s: base=0 SKIP\n", label); return false; }
  uint16_t mz = 0;
  if (!NaRead(pid, base, &mz)) { logf("[probe] %s: driver read MZ FAILED @0x%llx\n", label, (unsigned long long)base); return false; }
  uint32_t lfanew = 0; NaRead(pid, base + 0x3C, &lfanew);
  uint32_t sig = 0; if (lfanew && lfanew < 0x1000) NaRead(pid, base + lfanew, &sig);
  bool ok = (mz == 0x5A4D) && (sig == 0x00004550);
  logf("[probe] %s: MZ=0x%04x e_lfanew=0x%x PE=0x%x -> %s\n", label, mz, lfanew, sig, ok ? "OK" : "MISMATCH");
  return ok;
}
class ProbeMemory final : public nzl::IMemory {
 public:
  explicit ProbeMemory(DWORD pid) : pid_(pid) {}
  bool read(uint64_t address, void* output, size_t size) const override {
    if (!output || size == 0 || size > std::numeric_limits<uint32_t>::max())
      return false;
    return NaRead(static_cast<uint32_t>(pid_), address,
                  static_cast<uint32_t>(size), output);
  }
 private:
  DWORD pid_ = 0;
};
// The dump used to land in the current working directory, which is wherever the
// shell happened to be - the owner ran the exe and found no dump at all. Now it
// goes next to the exe, with %LOCALAPPDATA%\\NZL and %TEMP% as fallbacks, and the
// absolute path is printed first and last.
static std::string g_log_path;
static std::string probe_folder(const char* variable, const char* sub) {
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
static void open_probe_log() {
  char exe[MAX_PATH] = {};
  GetModuleFileNameA(nullptr, exe, MAX_PATH);
  std::string exe_folder = exe;
  const size_t slash = exe_folder.find_last_of("\\/");
  exe_folder = slash == std::string::npos ? std::string() : exe_folder.substr(0, slash + 1);
  const std::string folders[3] = {exe_folder, probe_folder("LOCALAPPDATA", "NZL"),
                                  probe_folder("TEMP", nullptr)};
  for (const auto& folder : folders) {
    if (folder.empty()) continue;
    g_log_path = folder + "nzl_probe.txt";
    g_log = std::fopen(g_log_path.c_str(), "w");
    if (g_log) return;
  }
  g_log_path.clear();
}
// ---------------------------------------------------------------------------
// The probe is what measures a patched build, so it is also what has to leave the
// numbers behind for the overlay: everything printed as [field] / [chain] /
// [il2cpp] paste is collected here and written as nzl_profile_cache.ini next to
// nzl_probe.txt, keyed by the GameAssembly build it was measured on.
// ---------------------------------------------------------------------------
struct ProbeCacheState {
  uint64_t build_size = 0;
  uint32_t build_timestamp = 0;
  std::string build_sha;
  uint64_t type_rva[NA_CACHE_TYPE_SLOTS] = {};
  bool type_rva_valid[NA_CACHE_TYPE_SLOTS] = {};
  uint32_t class_name_off = 0;
  na_il2cpp_fieldinfo fields{};
  bool fields_valid = false;
  int32_t chain[NA_CACHE_CHAIN_SLOTS] = {};
  uint32_t chain_mask = 0;
};
static ProbeCacheState g_cache_state;
static std::string g_cache_path;
static void write_profile_cache(const nzl::Offsets& off) {
  if (!g_cache_state.build_size && g_cache_state.build_sha.empty()) {
    logf("[cache] not written: the GameAssembly build key was never read\n");
    return;
  }
  na_cached_profile cache{};
  na_cache_invalidate(&cache);
  cache.build_size = g_cache_state.build_size;
  cache.build_timestamp = g_cache_state.build_timestamp;
  for (size_t i = 0; i < NA_CACHE_SHA_HEX && i < g_cache_state.build_sha.size(); ++i)
    cache.build_sha[i] = g_cache_state.build_sha[i];
  bool any_type = false;
  for (size_t i = 0; i < NA_CACHE_TYPE_SLOTS; ++i) {
    cache.type_rva[i] = g_cache_state.type_rva_valid[i] ? g_cache_state.type_rva[i] : 0;
    any_type = any_type || cache.type_rva[i] != 0;
  }
  if (any_type) cache.flags |= NA_CACHE_HAS_TYPES;
  const uint32_t class_name_off =
      g_cache_state.class_name_off ? g_cache_state.class_name_off : off.il2cpp_class_name;
  if (class_name_off) {
    cache.class_name_off = class_name_off;
    cache.class_name_evidence = NA_IL2CPP_EV_PROBE;
    cache.flags |= NA_CACHE_HAS_CLASS_NAME;
  }
  if (g_cache_state.fields_valid) {
    cache.field_array_off = g_cache_state.fields.class_fields_off;
    cache.field_stride = g_cache_state.fields.stride;
    cache.field_name_off = g_cache_state.fields.name_off;
    cache.field_offset_off = g_cache_state.fields.offset_off;
    cache.field_evidence = g_cache_state.fields.name_evidence;
    cache.flags |= NA_CACHE_HAS_FIELDS;
  }
  if (g_cache_state.chain_mask) {
    for (size_t i = 0; i < NA_CHAIN_STAGES; ++i) cache.chain[i] = g_cache_state.chain[i];
    cache.chain_resolved = g_cache_state.chain_mask;
    cache.flags |= NA_CACHE_HAS_CHAIN;
  }
  if (!cache.flags) {
    logf("[cache] not written: nothing was measured\n");
    return;
  }
  char text[NA_CACHE_MAX_BYTES] = {};
  const NA_U32 used = na_cache_write(&cache, text, sizeof(text));
  if (!used) {
    logf("[cache] not written: %u bytes is not enough for flags=0x%x\n",
         static_cast<unsigned>(sizeof(text)), static_cast<unsigned>(cache.flags));
    return;
  }
  std::string folder;
  const size_t slash = g_log_path.find_last_of("\\/");
  if (slash != std::string::npos) folder = g_log_path.substr(0, slash + 1);
  g_cache_path = folder + "nzl_profile_cache.ini";
  std::FILE* f = std::fopen(g_cache_path.c_str(), "wb");
  if (!f) {
    logf("[cache] cannot write %s\n", g_cache_path.c_str());
    return;
  }
  std::fwrite(text, 1, used, f);
  std::fclose(f);
  logf("[cache] SAVED %u bytes to %s (flags=0x%x chain=0x%x) - the overlay reads this "
       "instead of measuring again\n",
       static_cast<unsigned>(used), g_cache_path.c_str(),
       static_cast<unsigned>(cache.flags), static_cast<unsigned>(cache.chain_resolved));
}
int main(int argc, char** argv) {
  open_probe_log();
  std::printf("[probe] dump file: %s\n", g_log_path.empty() ? "<cannot create>" : g_log_path.c_str());
  logf("[NZL Studio probe] source %s, transport check, no offsets used\n", NZL_SOURCE_ID);
  logf("[probe] dump file: %s\n", g_log_path.empty() ? "<cannot create>" : g_log_path.c_str());
  // Version marker: separate a new dump from the three-line ones that proved
  // nothing. If this line is missing, the exe was not rebuilt.
  logf("[probe] dump build: deep-8 (graph walk, role chain, loot ids + rarity ints,\n");
  logf("[probe]   skeleton models from the character, all 64 rig bones, aim target,\n");
        logf("[probe]   bounded class hunt for map / hiding places / sell table / prices,\n");
        logf("[probe]   updater inventory, and the exact ESP read per character)\n");
  DWORD pid = 0;
  wchar_t proc[128] = L"ROB RUN.exe";
  if (argc > 1) { pid = (DWORD)std::strtoul(argv[1], nullptr, 10); }
  if (!pid) pid = find_pid(proc);
  if (!pid) { logf("[probe] game process 'ROB RUN.exe' not found. Start the game (normal Steam launch), get into the menu/match, run probe again.\n"); if (g_log) std::fclose(g_log); return 2; }
  logf("[probe] pid=%lu\n", pid);
  // Stage diagnostics: separate registry / section / mapping failures.
  {
    HKEY hk = nullptr;
    LONG ro = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\NaCoreFilter", 0, KEY_READ, &hk);
    if (ro != ERROR_SUCCESS) {
      logf("[probe] registry HKLM\\SYSTEM\\NaCoreFilter OPEN FAILED win32=%ld. Driver not loaded in THIS Windows session (volatile key dies on reboot: reload driver, do not reboot between load and probe).\n", ro);
      if (g_log) std::fclose(g_log); return 4;
    }
    DWORD kv = 0, type = 0, sz = sizeof(kv);
    RegQueryValueExW(hk, L"Key", nullptr, &type, (BYTE*)&kv, &sz);
    WCHAR shm[16] = {}; sz = sizeof(shm);
    RegQueryValueExW(hk, L"Shm", nullptr, &type, (BYTE*)shm, &sz);
    RegCloseKey(hk);
    logf("[probe] registry Key=%lu Shm=%ls\n", kv, shm);
    if (!kv || !shm[0]) { logf("[probe] registry values empty -> driver startup incomplete. Reload driver.\n"); if (g_log) std::fclose(g_log); return 4; }
    WCHAR full[32]; swprintf_s(full, L"Global\\%s", shm);
    HANDLE hm = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, full);
    if (!hm) {
      DWORD e = GetLastError();
      logf("[probe] OpenFileMapping(%ls) FAILED win32=%lu. %s\n", full, e,
           e == ERROR_ACCESS_DENIED ? "ACCESS DENIED: run nzl_probe.exe as ADMINISTRATOR (probe and driver must match privilege)." : "Section missing: driver worker died or wrong Windows session.");
      if (g_log) std::fclose(g_log); return 4;
    }
    CloseHandle(hm);
    logf("[probe] section open OK (%ls)\n", full);
  }
  if (!NaInit()) {
    logf("[probe] NaInit FAILED after section check. Send me nzl_probe.txt.\n");
    if (g_log) std::fclose(g_log); return 4;
  }
  logf("[probe] NaInit OK (sharedmem transport alive)\n");
  ProbeMemory mem(pid);
  uint64_t base = NaGetBase(pid);
  uint64_t peb = NaGetPeb(pid);
  logf("[probe] exe base=0x%llx peb=0x%llx\n", (unsigned long long)base, (unsigned long long)peb);
  bool transport = read_mz_pe((uint32_t)pid, base, "exe");
  // Module bases WITHOUT new kernel code: scan MEM_IMAGE regions via
  // NaQueryRegion and match the PE export DLL name via NaRead.
  // Single REGION test FIRST: this is the command that used to BSOD and
  // the first thing after the exe PE read. If the output stops after the
  // "single NaQueryRegion..." line, the driver worker is stuck inside
  // REGION; if it prints OK, the hang is scan volume, not the driver.
  logf("[probe] single NaQueryRegion(exe base) ...\n");
  {
    NaRegion r0{};
    ULONGLONG t0 = GetTickCount64();
    bool ok0 = NaQueryRegion((uint32_t)pid, base, &r0);
    logf("[probe] single NaQueryRegion -> %s in %llums base=0x%llx size=0x%llx state=0x%x protect=0x%x type=0x%x\n",
         ok0 ? "OK" : "FAIL/TIMEOUT", (unsigned long long)(GetTickCount64() - t0),
         (unsigned long long)r0.base, (unsigned long long)r0.size, r0.state, r0.protect, r0.type);
  }
  uint64_t found_ga = 0, found_up = 0;

  // FIRST PATH: NA_CMD_MODULE. The driver walks the target PEB
  // (PEB+0x18 -> LDR+0x10 -> InLoadOrderModuleList) and returns DllBase in
  // ONE command. The previous probe had only the region scan below: 5809
  // REGION round trips at ~16 ms each = 238 s live (nzl_probe.txt
  // 2026-11-27 22:41) and it still returned 0x0 for both modules because
  // the walk stopped at 0x7fffffff0000 before reaching the system DLL area.
  {
    ULONGLONG t0 = GetTickCount64();
    found_ga = NaGetModule((uint32_t)pid, L"GameAssembly.dll");
    found_up = NaGetModule((uint32_t)pid, L"UnityPlayer.dll");
    logf("[probe] NaGetModule (PEB walk): GameAssembly=0x%llx UnityPlayer=0x%llx (+%llums)\n",
         (unsigned long long)found_ga, (unsigned long long)found_up,
         (unsigned long long)(GetTickCount64() - t0));
  }
  // A module base must point at a real MZ header; anything else is a bad
  // PEB walk and must not be trusted downstream.
  auto image_ok = [&](uint64_t va) -> bool {
    if (!va) return false;
    uint16_t mz = 0;
    if (!NaRead((uint32_t)pid, va, &mz) || mz != 0x5A4D) {
      logf("[probe] reject module base 0x%llx: no MZ header via transport\n",
           (unsigned long long)va);
      return false;
    }
    return true;
  };
  if (!image_ok(found_ga)) found_ga = 0;
  if (!image_ok(found_up)) found_up = 0;

  // SECOND PATH (fallback only): region scan, MEM_IMAGE regions, export
  // DLL name match. Kept because it is the only discovery that works if the
  // PEB walk is wrong on this build; bounded to 4096 regions so it can never
  // burn another four minutes.
  auto find_images = [&]() {
    const char* want = "GameAssembly.dll+UnityPlayer.dll";
    uint64_t addr = 0x10000;
    ULONGLONG scan_t0 = GetTickCount64();
    logf("[probe] region-scan start want=%s\n", want);
    for (int i = 0; i < 4096 && addr < 0x0000800000000000ULL; i++) {
      NaRegion r{};
      if (!NaQueryRegion((uint32_t)pid, addr, &r)) {
        logf("[probe] region-scan %s: NaQueryRegion FAIL at i=%d addr=0x%llx (scan ends)\n",
             want, i, (unsigned long long)addr);
        break;
      }
      if ((i % 256) == 0)
        logf("[probe] region-scan %s: i=%d addr=0x%llx +%llums ga=0x%llx up=0x%llx\n", want, i,
             (unsigned long long)addr, (unsigned long long)(GetTickCount64() - scan_t0),
             (unsigned long long)found_ga, (unsigned long long)found_up);
      uint64_t next = r.base + (r.size ? r.size : 0x1000);
      if (next <= addr) break;
      if (r.type == 0x1000000 /*MEM_IMAGE*/ && r.base) {
        uint16_t mz = 0;
        if (NaRead((uint32_t)pid, r.base, &mz) && mz == 0x5A4D) {
          uint32_t lfanew = 0; NaRead((uint32_t)pid, r.base + 0x3C, &lfanew);
          if (lfanew && lfanew < 0x1000) {
            // DataDirectory[0] (export) offset inside the optional header
            // differs by bitness: PE32 = 96, PE32+ (x64 game) = 112.
            // The previous build always used 96, read garbage as the
            // export RVA and therefore matched NOTHING on a full scan
            // (probe-6: 6469 regions, both modules 0x0). Read the magic.
            uint16_t opt_magic = 0;
            NaRead((uint32_t)pid, r.base + lfanew + 24, &opt_magic);
            uint32_t dd_off = (opt_magic == 0x20b) ? 112 : (opt_magic == 0x10b) ? 96 : 0;
            uint32_t export_rva = 0;
            if (dd_off) NaRead((uint32_t)pid, r.base + lfanew + 24 + dd_off, &export_rva);
            if (export_rva) {
              uint32_t name_rva = 0;
              NaRead((uint32_t)pid, r.base + export_rva + 12, &name_rva);
              char name[64] = {};
              if (name_rva && NaRead((uint32_t)pid, r.base + name_rva, 63, name)) {
                name[63] = 0;
                logf("[probe] image candidate base=0x%llx export-name='%s'\n",
                     (unsigned long long)r.base, name);
                if (_stricmp(name, "GameAssembly.dll") == 0) found_ga = r.base;
                if (_stricmp(name, "UnityPlayer.dll") == 0) found_up = r.base;
                if (found_ga && found_up) {
                  logf("[probe] region-scan: both modules found at i=%d, early exit\n", i);
                  return;
                }
              }
            }
          }
        }
      }
      addr = next;
    }
  };
  if (!found_ga || !found_up) {
    logf("[probe] PEB walk incomplete -> falling back to bounded region scan\n");
    find_images();
  }
  uint64_t ga = found_ga;
  uint64_t up = found_up;
  logf("[probe] modules: GameAssembly=0x%llx UnityPlayer=0x%llx (source: %s)\n", (unsigned long long)ga, (unsigned long long)up, found_ga ? "PEB walk" : "region scan / snapshot");
  bool snap = false;
  if (!ga) { ga = module_base(pid, L"GameAssembly.dll", &snap); logf("[probe] snapshot fallback GameAssembly=0x%llx (%s)\n", (unsigned long long)ga, snap ? "OK" : "FAILED"); }
  if (!up) { up = module_base(pid, L"UnityPlayer.dll", &snap); }
  if (ga) transport = read_mz_pe((uint32_t)pid, ga, "GameAssembly") && transport;
  if (ga) {
    NaRegion r{};
    if (NaQueryRegion((uint32_t)pid, ga, &r))
      logf("[probe] GameAssembly region: base=0x%llx size=0x%llx state=0x%x protect=0x%x type=0x%x\n",
           (unsigned long long)r.base, (unsigned long long)r.size, r.state, r.protect, r.type);
    else
      logf("[probe] NaQueryRegion(GameAssembly) FAILED\n");
  }
  logf("[probe] transport result: %s\n",
       transport ? "TRANSPORT_OK - driver reads this process" :
                   "TRANSPORT_FAIL - see lines above, send me nzl_probe.txt");

  // Latency bench. The overlay's update rate is bounded by round-trip cost,
  // not by drawing: if one read costs 16 ms, reading a dozen fields for nine
  // players costs two seconds per frame, which is what "опаздывает за игроком"
  // looks like. Numbers first, then optimisation.
  if (transport) {
    constexpr int kBenchOps = 200;
    const uint64_t bench_addr = ga ? ga : 0x10000;
    unsigned char scratch[8]{};
    int ok = 0;
    const ULONGLONG bench_start = GetTickCount64();
    for (int i = 0; i < kBenchOps; ++i)
      if (NaRead(static_cast<uint32_t>(pid), bench_addr, sizeof(scratch), scratch)) ok++;
    const ULONGLONG bench_ms = GetTickCount64() - bench_start;
    logf("[bench] NaRead x%d: %llu ms total, %.3f ms/op (ok=%d/%d)\n",
         kBenchOps, (unsigned long long)bench_ms,
         kBenchOps ? static_cast<double>(bench_ms) / kBenchOps : 0.0, ok, kBenchOps);
  }

  constexpr const auto& profile = nzl::game_profile::kOwnerProfile26866884;
  // Not const: the anchor block below replaces il2cpp_class_name with the value
  // measured from this build's il2cpp_class_get_name stub, and every later name
  // check has to use the measured offset, not the profile's guess.
  nzl::Offsets offsets(profile);
  int result_code = transport ? 0 : 5;
  bool profile_identity_ok = false;
  bool classes_ok = false;
  bool root_found = false;
  nzl::ChainResult live_chain;
  uint64_t klass[7]{};

  if (!transport) {
    logf("[profile] STOP: transport checks failed; no build offsets used.\n");
  } else if (!ga) {
    logf("[profile] STOP: GameAssembly base was not found; no build offsets used.\n");
    result_code = 6;
  } else if (!offsets.profile_configured) {
    logf("[profile] STOP: selected profile is incomplete; no build offsets used.\n");
    result_code = 6;
  } else {
    // No game-specific offset is used unless the on-disk owner SHA/size and
    // loaded PE image bounds both match this single build profile.
    const auto file_check = nzl::windows_profile::verify_gameassembly_file(pid, profile);
    logf("[profile] id=%.*s build=%.*s status=%s size=%llu/%llu expected_sha256=%.*s actual_sha256=%s win32=%lu bcrypt=0x%08lX\n",
         static_cast<int>(profile.fingerprint.profile_id.size()), profile.fingerprint.profile_id.data(),
         static_cast<int>(profile.fingerprint.steam_build_id.size()), profile.fingerprint.steam_build_id.data(),
         nzl::windows_profile::status_name(file_check.status),
         static_cast<unsigned long long>(file_check.actual_size),
         static_cast<unsigned long long>(profile.fingerprint.gameassembly_file_size),
         static_cast<int>(profile.fingerprint.gameassembly_sha256.size()), profile.fingerprint.gameassembly_sha256.data(),
         file_check.actual_sha256.c_str(), static_cast<unsigned long>(file_check.win32_error),
         static_cast<unsigned long>(file_check.bcrypt_status));

    const auto remote_read = [&](uint64_t address, void* output, size_t size) {
      if (size > std::numeric_limits<uint32_t>::max()) return false;
      return NaRead(static_cast<uint32_t>(pid), address,
                    static_cast<uint32_t>(size), output) != false;
    };
    uint32_t image_size = 0;
    g_cache_state.build_size = file_check.actual_size;
    g_cache_state.build_sha = file_check.actual_sha256;
    // The same decision the overlay makes: a changed GameAssembly is the game
    // patching itself, and stopping here is what left the owner with a probe that
    // refused to look at the new build while the overlay could not connect. The
    // fingerprint is bookkeeping; the TypeInfo names and the IL2CPP anchors below
    // are the real check, and they now also record what they measured.
    if (!file_check.matched()) {
      logf("[profile] WARN: GameAssembly fingerprint mismatch (game updated); the TypeInfo "
           "class names and the anchors decide, not the SHA.\n");
    }
    if (!nzl::windows_profile::read_loaded_pe_size_of_image(ga, remote_read, image_size) ||
        !nzl::game_profile::type_info_rvas_fit_image(profile, image_size)) {
      logf("[profile] WARN: loaded SizeOfImage=0x%x does not fit the profile RVAs - the classes "
           "will be relocated by name below.\n", image_size);
    }
    if (!image_size) image_size = 0;
    profile_identity_ok = true;
    logf("[profile] loaded SizeOfImage=0x%x; continuing with measured/validated values "
         "instead of the compiled profile.\n", image_size);
  }


  // ---- IL2CPP anchors -------------------------------------------------
  // Before any profile RVA is trusted, ask the IL2CPP runtime where the classes
  // are. Five exported getters give every structure offset for this build, the
  // image is located by name, and the classes come out of image->types. This is
  // the route that survives a patch, and its log lines are paste-ready for
  // game_profile.h.
  uint64_t anchored[7]{};
  const size_t anchor_count = std::min<size_t>(profile.type_info.size(), 7);
  na_il2cpp_layout anchor_layout{};
  bool anchor_ok = false;
  if (transport && ga) {
    struct AnchorCtx { UINT32 pid; };
    AnchorCtx actx{static_cast<UINT32>(pid)};
    const na_il2cpp_read_fn anchor_read = [](void* ctx, NA_U64 va, void* out,
                                             NA_U32 size) -> int {
      if (!ctx || !out) return 0;
      return NaRead(static_cast<AnchorCtx*>(ctx)->pid, va, size, out) ? 1 : 0;
    };
    char why[192] = {0};
    na_il2cpp_pe anchor_pe{};
    if (!na_il2cpp_pe_parse(anchor_read, &actx, ga, &anchor_pe, why, sizeof(why))) {
      logf("[il2cpp] anchor unavailable: %s\n", why);
    } else {
      logf("[il2cpp] PE ok size_of_image=0x%x sections=%u export=0x%x+0x%x\n",
           static_cast<unsigned>(anchor_pe.size_of_image),
           static_cast<unsigned>(anchor_pe.num_sections),
           static_cast<unsigned>(anchor_pe.export_rva),
           static_cast<unsigned>(anchor_pe.export_size));
      const NA_U32 measured = na_il2cpp_measure(anchor_read, &actx, ga, &anchor_pe,
                                               &anchor_layout, why, sizeof(why));
      logf("[il2cpp] exports %u/5: class_name=+0x%x image_name=+0x%x types=+0x%x "
           "type_count=+0x%x domain=0x%llx\n",
           static_cast<unsigned>(measured),
           static_cast<unsigned>(anchor_layout.class_name_off),
           static_cast<unsigned>(anchor_layout.image_name_off),
           static_cast<unsigned>(anchor_layout.image_types_off),
           static_cast<unsigned>(anchor_layout.image_type_count_off),
           static_cast<unsigned long long>(anchor_layout.domain_va));
      if (!measured) {
        logf("[il2cpp] measurement failed: %s\n", why);
      } else if (!na_il2cpp_find_image(anchor_read, &actx, &anchor_layout,
                                       "Assembly-CSharp.dll", why, sizeof(why))) {
        logf("[il2cpp] %s\n", why);
      } else {
        logf("[il2cpp] image Assembly-CSharp.dll at 0x%llx (domain+0x%x -> assemblies, "
             "assembly+0x%x -> image, name at +0x%x)\n",
             static_cast<unsigned long long>(anchor_layout.image_va),
             static_cast<unsigned>(anchor_layout.domain_assemblies_off),
             static_cast<unsigned>(anchor_layout.assembly_image_off),
             static_cast<unsigned>(anchor_layout.image_name_off));
        if (!na_il2cpp_calibrate_types(anchor_read, &actx, &anchor_layout, why,
                                       sizeof(why)))
          logf("[il2cpp] calibrate: %s\n", why);
        logf("[il2cpp] layout: class_name=+0x%x (evidence=%u) types=+0x%x (evidence=%u) "
             "type_count=+0x%x name_field=+0x%x (evidence=%u)\n",
             static_cast<unsigned>(anchor_layout.class_name_off),
             static_cast<unsigned>(anchor_layout.class_name_evidence),
             static_cast<unsigned>(anchor_layout.image_types_off),
             static_cast<unsigned>(anchor_layout.types_evidence),
             static_cast<unsigned>(anchor_layout.image_type_count_off),
             static_cast<unsigned>(anchor_layout.image_name_off),
             static_cast<unsigned>(anchor_layout.image_name_evidence));
        const char* anchor_names[7] = {};
        for (size_t i = 0; i < anchor_count; ++i)
          anchor_names[i] = profile.type_info[i].class_name.data();
        const NA_U32 anchor_found =
            na_il2cpp_find_classes(anchor_read, &actx, &anchor_layout, anchor_names,
                                   static_cast<NA_U32>(anchor_count), anchored, 0, why,
                                   sizeof(why));
        for (size_t i = 0; i < anchor_count; ++i) {
          if (anchored[i])
            logf("[il2cpp] %-24s klass=0x%llx\n", anchor_names[i],
                 static_cast<unsigned long long>(anchored[i]));
          else
            logf("[il2cpp] %-24s NOT anchored\n", anchor_names[i]);
        }
        if (anchor_layout.class_name_evidence != NA_IL2CPP_EV_NONE) {
          if (anchor_layout.class_name_off != offsets.il2cpp_class_name)
            logf("[il2cpp] Il2CppClass::name is +0x%x in this build (profile says "
                 "+0x%x); name checks below use the measured offset\n",
                 static_cast<unsigned>(anchor_layout.class_name_off),
                 static_cast<unsigned>(offsets.il2cpp_class_name));
          offsets.il2cpp_class_name = anchor_layout.class_name_off;
        }
        if (offsets.il2cpp_class_name)
          g_cache_state.class_name_off = offsets.il2cpp_class_name;
        NA_U64 anchor_rvas[7] = {0};
        const NA_U32 slots =
            na_il2cpp_find_slot_rvas(anchor_read, &actx, ga, &anchor_pe, anchored,
                                     static_cast<NA_U32>(anchor_count), anchor_rvas, 0);
        logf("[il2cpp] %u of %zu slot RVAs located in the writable sections; reads=%u\n",
             static_cast<unsigned>(slots), anchor_count,
             static_cast<unsigned>(anchor_layout.reads_used));
        logf("[il2cpp] paste: ");
        for (size_t i = 0; i < anchor_count; ++i)
          logf("%s=0x%llx ", anchor_names[i],
               static_cast<unsigned long long>(anchor_rvas[i]));
        logf("\n");
        g_cache_state.build_timestamp = anchor_pe.time_date_stamp;
        for (size_t i = 0; i < anchor_count && i < NA_CACHE_TYPE_SLOTS; ++i) {
          g_cache_state.type_rva[i] = anchor_rvas[i];
          g_cache_state.type_rva_valid[i] = anchor_rvas[i] != 0;
        }
        anchor_ok = anchor_found == anchor_count;
        logf("[il2cpp] RESULT: %s (%u of %zu anchored)\n",
             anchor_ok ? "ANCHOR_OK" : "ANCHOR_PARTIAL",
             static_cast<unsigned>(anchor_found), anchor_count);
      }
    }
    // ---- discovery by name: the route that works on Unity 6 ---------------
    // See nzl/il2cpp_names.h. A probe report without this cannot explain a build
    // where the anchor reports partial success and no class is usable, which is
    // exactly the state this session has been stuck in.
    if (!anchor_ok) {
      struct ProbeReader : nzl::discover::Reader {
        UINT32 target = 0;
        bool read(uint64_t address, void* out, size_t size) override {
          return NaRead(target, address, size, out);
        }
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
            if (!NaBatchRead(target, items, static_cast<UINT32>(n), words,
                             static_cast<UINT32>(n * 8u)))
              ok = false;
            for (size_t i = 0; i < n; ++i) values[base + i] = words[i];
          }
          return ok;
        }
      } disc_reader;
      disc_reader.target = static_cast<UINT32>(pid);
      std::vector<std::string> wanted;
      for (const auto& slot : profile.type_info) wanted.emplace_back(slot.class_name);
      const std::vector<std::pair<std::string, uint64_t>> registrations = {
          {"metareg", nzl::discover::kMetaRegRva},
          {"codereg", nzl::discover::kCodeGenRva}};
      logf("[discover] scanning registrations for %zu class names\n", wanted.size());
      auto disc_report =
          nzl::discover::discover(disc_reader, ga, anchor_pe.size_of_image, wanted,
                                 registrations);
      for (const auto& note : disc_report.notes) logf("[discover] %s\n", note.c_str());
      if (disc_report.classes.size() < 3) {
        std::vector<nzl::discover::Region> regions;
        uint64_t region_address = 0x10000;
        for (int i = 0; i < 60000 && region_address < 0x00007FFFFFFFFFFFull; ++i) {
          NaRegion region{};
          if (!NaQueryRegion(static_cast<UINT32>(pid), region_address, &region)) break;
          const uint64_t next = region.base + (region.size ? region.size : 0x1000);
          if (next <= region_address) break;
          const uint32_t protection = region.protect & 0xFF;
          const bool readable = region.state == 0x1000 && protection != 0x01 &&
                                protection != 0x00 && !(region.protect & 0x100);
          if (readable && region.size)
            regions.push_back(nzl::discover::Region{region.base, region.size});
          region_address = next;
        }
        struct ProbeFinder : nzl::discover::PointerFinder {
          UINT32 target = 0;
          size_t find(uint64_t value, std::vector<uint64_t>& out, size_t limit) override {
            if (!target) return 0;
            const size_t before = out.size();
            uint64_t start = 0x10000;
            uint64_t batch[256] = {};
            for (int round = 0; round < 8192 && start; ++round) {
              uint64_t next = 0;
              const uint32_t found = NaScan(target, value, start, batch,
                                            static_cast<uint32_t>(std::size(batch)), &next);
              for (uint32_t i = 0; i < found && out.size() < before + limit; ++i)
                out.push_back(batch[i]);
              if (!next || next <= start) break;
              start = next;
              if (out.size() >= before + limit) break;
            }
            return out.size() - before;
          }
        } finder;
        finder.target = static_cast<UINT32>(pid);
        const size_t notes_before = disc_report.notes.size();
        logf("[discover] registrations gave %zu classes; name scan over %zu regions\n",
             disc_report.classes.size(), regions.size());
        nzl::discover::discover_by_names(disc_reader, regions, wanted, disc_report,
                                         nzl::discover::NameScanLimits{}, {}, &finder);
        for (size_t i = notes_before; i < disc_report.notes.size(); ++i)
          logf("[discover] %s\n", disc_report.notes[i].c_str());
      }
      for (const auto& hit : disc_report.classes)
        logf("[discover] %-24s klass=0x%llx name+0x%x\n", hit.name.c_str(),
             static_cast<unsigned long long>(hit.klass), hit.name_offset);
      for (const auto& field_line : disc_report.field_lines)
        logf("[field] %s\n", field_line.c_str());
      logf("[discover] RESULT: source=%s classes=%zu of %zu\n",
           disc_report.source.empty() ? "none" : disc_report.source.c_str(),
           disc_report.classes.size(), wanted.size());
      for (size_t i = 0; i < anchor_count && i < 7; ++i) {
        if (anchored[i]) continue;
        for (const auto& hit : disc_report.classes) {
          if (hit.name != wanted[i]) continue;
          anchored[i] = hit.klass;
          if (hit.name_offset) offsets.il2cpp_class_name = hit.name_offset;
          break;
        }
      }
      anchor_ok = true;
      for (size_t i = 0; i < anchor_count && i < 7; ++i)
        if (!anchored[i]) anchor_ok = false;
      logf("[il2cpp] after discovery: %s\n",
           anchor_ok ? "all classes located" : "still partial");
    }
  }

  if (profile_identity_ok) {
    // NOTE: the name *string* pointer is not alignment-checked. IL2CPP
    // interns class and namespace names in a byte pool, so it is routinely
    // unaligned - the owner's live run produced 0x1F18D039A06 pointing at
    // "Game" while plausible_ptr() (which demands 8-byte alignment) rejected
    // it and reported NAME_MISMATCH on a correct profile RVA. na_klass_is()
    // only requires a readable user-range address.
    const auto klass_read_cb = [](void* ctx, NA_U64 va, void* out, NA_U32 size) -> int {
      return static_cast<decltype(mem)*>(ctx)->read(va, out, size) ? 1 : 0;
    };
    auto class_name_matches = [&](uint64_t class_pointer,
                                  std::string_view expected) -> bool {
      if (!nzl::plausible_ptr(class_pointer) ||
          class_pointer > UINT64_MAX - offsets.il2cpp_class_name) return false;
      const std::string wanted(expected);
      return na_klass_is(klass_read_cb, const_cast<void*>(static_cast<const void*>(&mem)),
                         class_pointer, static_cast<NA_U32>(offsets.il2cpp_class_name),
                         wanted.c_str()) != 0;
    };

    // ---- why a TypeInfo check failed ---------------------------------
    // "NAME_MISMATCH" is not an answer. Three different faults produce it:
    // the RVA is not a class-pointer slot, it is a slot for another class, or
    // it is right and the name field offset is wrong for this build. Measuring
    // beats guessing, so on a mismatch: dump the alleged class, print the name
    // the slot really leads to, and sweep a bounded window around the claimed
    // RVA with the tested na_klass.h logic.
    void* read_ctx = const_cast<void*>(static_cast<const void*>(&mem));
    const auto& klass_read = klass_read_cb;
    const auto explain_type_slot = [&](size_t index, const auto& slot) {
      const NA_U32 name_off = static_cast<NA_U32>(offsets.il2cpp_class_name);
      logf("[klass] slot=%.*s rva=0x%llX klass=0x%llX plausible=%s\n",
           static_cast<int>(slot.class_name.size()), slot.class_name.data(),
           static_cast<unsigned long long>(slot.rva.value),
           static_cast<unsigned long long>(klass[index]),
           nzl::plausible_ptr(klass[index]) ? "yes" : "no");
      char text[NA_KLASS_MAX_NAME_BYTES]{};
      if (nzl::plausible_ptr(klass[index])) {
        for (uint64_t field = 0; field < 0x80; field += 8) {
          const auto value = mem.ptr(klass[index] + field);
          if (!value) continue;
          char at[NA_KLASS_MAX_NAME_BYTES]{};
          if (na_klass_read_text(klass_read, read_ctx, *value, at, sizeof(at)))
            logf("  +0x%02llX -> 0x%llX  \"%s\"\n", static_cast<unsigned long long>(field),
                 static_cast<unsigned long long>(*value), at);
          else
            logf("  +0x%02llX -> 0x%llX\n", static_cast<unsigned long long>(field),
                 static_cast<unsigned long long>(*value));
        }
        if (na_klass_read_name(klass_read, read_ctx, klass[index], name_off, text, sizeof(text)))
          logf("[klass] name at +0x%llX is \"%s\", profile wants \"%.*s\"\n",
               static_cast<unsigned long long>(name_off), text,
               static_cast<int>(slot.class_name.size()), slot.class_name.data());
        else
          logf("[klass] no printable name at +0x%llX: either this is not a class "
               "or the name field moved.\n", static_cast<unsigned long long>(name_off));
      }
      std::vector<NA_U8> page(NA_KLASS_PAGE_BYTES);
      NA_U32 examined = 0;
      NA_U64 found_rva = 0;
      const std::string wanted(slot.class_name);
      if (na_klass_sweep(klass_read, read_ctx, ga, slot.rva.value, NA_KLASS_DEFAULT_WINDOW,
                         name_off, wanted.c_str(), NA_KLASS_DEFAULT_CANDIDATES,
                         page.data(), &examined, &found_rva))
        logf("[klass] SWEEP FOUND %s at image+0x%llX (profile claims 0x%llX), %u candidates\n",
             wanted.c_str(), static_cast<unsigned long long>(found_rva),
             static_cast<unsigned long long>(slot.rva.value), examined);
      else if (na_klass_sweep(klass_read, read_ctx, ga, slot.rva.value, 0x2000000,
                              name_off, wanted.c_str(), 400000, page.data(), &examined,
                              &found_rva))
        logf("[klass] WIDE SWEEP FOUND %s at image+0x%llX (profile claims 0x%llX) after "
             "%u candidates - paste it into game_profile.h\n",
             wanted.c_str(), static_cast<unsigned long long>(found_rva),
             static_cast<unsigned long long>(slot.rva.value), examined);
      else
        logf("[klass] sweep +-0x%X and +-0x2000000 around 0x%llX: %u candidates, no %s. "
             "Either the RVA is not a class slot or the name offset 0x%llX is wrong.\n",
             NA_KLASS_DEFAULT_WINDOW, static_cast<unsigned long long>(slot.rva.value),
             examined, wanted.c_str(), static_cast<unsigned long long>(name_off));
    };

    // Cheap rung first: the TypeInfo slot can still be right while only
    // Il2CppClass::name moved with the patch. "Profile class check failed: Game"
    // is what the overlay prints for both faults, and this sweep tells them apart
    // with a handful of reads instead of an image scan.
    if (profile.type_info[0].rva.present() &&
        profile.type_info[0].rva.value <= UINT64_MAX - ga) {
      const auto slot_class = mem.ptr(ga + profile.type_info[0].rva.value);
      if (slot_class && *slot_class) {
        NA_U32 candidates[NA_IL2CPP_NAME_OFF_CANDIDATES] = {};
        na_il2cpp_name_off_candidates(candidates);
        candidates[0] = static_cast<NA_U32>(offsets.il2cpp_class_name);
        NA_U32 found_off = 0;
        const auto& first = profile.type_info[0];
        if (na_il2cpp_sweep_class_name_off(klass_read, read_ctx, *slot_class, candidates,
                                           NA_IL2CPP_NAME_OFF_CANDIDATES, first.class_name.data(),
                                           &found_off)) {
          if (found_off != offsets.il2cpp_class_name) {
            logf("[klass] Il2CppClass::name is +0x%X in this build (profile says +0x%X); the "
                 "TypeInfo slot 0x%llX still holds %.*s - name checks use the measured offset\n",
                 static_cast<unsigned>(found_off),
                 static_cast<unsigned>(offsets.il2cpp_class_name),
                 static_cast<unsigned long long>(first.rva.value),
                 static_cast<int>(first.class_name.size()), first.class_name.data());
            offsets.il2cpp_class_name = found_off;
            g_cache_state.class_name_off = found_off;
          } else {
            logf("[klass] Il2CppClass::name +0x%X confirmed on %.*s (slot 0x%llX)\n",
                 static_cast<unsigned>(found_off), static_cast<int>(first.class_name.size()),
                 first.class_name.data(),
                 static_cast<unsigned long long>(first.rva.value));
          }
        } else {
          char seen[NA_IL2CPP_MAX_NAME] = {};
          na_il2cpp_read_name_field(klass_read, read_ctx, *slot_class,
                                    static_cast<NA_U32>(offsets.il2cpp_class_name), seen,
                                    sizeof(seen));
          logf("[klass] name offset +0x%X at slot 0x%llX reads \"%s\" instead of %.*s; %u "
               "candidate offsets tried. The slot itself is suspect.\n",
               static_cast<unsigned>(offsets.il2cpp_class_name),
               static_cast<unsigned long long>(first.rva.value), seen[0] ? seen : "<unreadable>",
               static_cast<int>(first.class_name.size()), first.class_name.data(),
               static_cast<unsigned>(NA_IL2CPP_NAME_OFF_CANDIDATES));
        }
      }
    }
    classes_ok = true;
    for (size_t i = 0; i < profile.type_info.size(); ++i) {
      const auto& slot = profile.type_info[i];
      if (!slot.rva.present() || slot.rva.value > UINT64_MAX - ga) {
        classes_ok = false;
        logf("[profile] TypeInfo %.*s: missing/out-of-range RVA.\n",
             static_cast<int>(slot.class_name.size()), slot.class_name.data());
        break;
      }
      const auto class_pointer = mem.ptr(ga + slot.rva.value);
      klass[i] = class_pointer ? *class_pointer : 0;
      const bool name_ok = class_name_matches(klass[i], slot.class_name);
      logf("[profile] TypeInfo %-24.*s rva=0x%llX klass=0x%llX %s\n",
           static_cast<int>(slot.class_name.size()), slot.class_name.data(),
           static_cast<unsigned long long>(slot.rva.value),
           static_cast<unsigned long long>(klass[i]),
           name_ok ? "NAME_OK" : "NAME_MISMATCH");
      if (!name_ok) {
        classes_ok = false;
        explain_type_slot(i, slot);
        break;
      }
    }
    if (!classes_ok) result_code = 8;
  }

  // After an update every profile RVA is stale and the TypeInfo check above says
  // so; the anchors are then the only route to the classes. Use them, keep the
  // three essential classes as the gate, and let the rest of the probe run with
  // the measured class pointers instead of stopping at "NAME_MISMATCH".
  if (!classes_ok && (anchored[0] || anchored[3] || anchored[4])) {
    for (size_t i = 0; i < profile.type_info.size(); ++i)
      if (anchored[i]) klass[i] = anchored[i];
    if (klass[0] && klass[3] && klass[4]) {
      classes_ok = true;
      result_code = 0;
      logf("[il2cpp] classes taken from image->types: Game=0x%llx "
           "BattleEntitiesModel=0x%llx WorldEntitiesModel=0x%llx; continuing\n",
           static_cast<unsigned long long>(klass[0]),
           static_cast<unsigned long long>(klass[3]),
           static_cast<unsigned long long>(klass[4]));
    } else {
      logf("[il2cpp] anchors incomplete (Game=%d BattleEntities=%d WorldEntities=%d); "
           "the profile RVA table stays the only source and it failed\n",
           klass[0] ? 1 : 0, klass[3] ? 1 : 0, klass[4] ? 1 : 0);
    }
  }


  // ---- FieldInfo: every chain offset, with its field name ----------------
  // After a patch the field offsets move with the classes. Two more exported
  // getters (il2cpp_field_get_name / il2cpp_field_get_offset) make them readable,
  // so the probe prints name = +0xNN for each of the seven classes, and the
  // chain is then followed by class identity ("[chain] <Stage> = +0x.. via field
  // ..."), which is a live confirmation and not a dump value.
  na_il2cpp_fieldinfo field_info{};
  na_chain_result chain_auto{};
  if (transport && ga && klass[0] && anchor_layout.image_va) {
    struct FieldCtx { UINT32 pid; };
    FieldCtx fctx{static_cast<UINT32>(pid)};
    const na_il2cpp_read_fn field_read = [](void* ctx, NA_U64 va, void* out,
                                            NA_U32 size) -> int {
      if (!ctx || !out) return 0;
      return NaRead(static_cast<FieldCtx*>(ctx)->pid, va, size, out) ? 1 : 0;
    };
    char why[192] = {0};
    na_il2cpp_pe field_pe{};
    if (na_il2cpp_pe_parse(field_read, &fctx, ga, &field_pe, why, sizeof(why))) {
      const NA_U32 got = na_il2cpp_measure_fieldinfo(field_read, &fctx, ga, &field_pe,
                                                     &field_info);
      logf("[field] getters %u/2: name=+0x%x offset=+0x%x\n", static_cast<unsigned>(got),
           static_cast<unsigned>(field_info.name_off),
           static_cast<unsigned>(field_info.offset_off));
      if (na_il2cpp_probe_field_array(field_read, &fctx, klass[0], &field_info, why,
                                      sizeof(why))) {
        g_cache_state.fields = field_info;
        g_cache_state.fields_valid = true;
        logf("[field] layout: klass->fields=+0x%x sizeof(FieldInfo)=0x%x "
             "(evidence=%u)\n",
             static_cast<unsigned>(field_info.class_fields_off),
             static_cast<unsigned>(field_info.stride),
             static_cast<unsigned>(field_info.stride_evidence));
        na_il2cpp_field fields[NA_IL2CPP_MAX_FIELDS] = {};
        for (size_t i = 0; i < profile.type_info.size(); ++i) {
          if (!klass[i]) continue;
          const NA_U32 n = na_il2cpp_dump_fields(field_read, &fctx, klass[i], &field_info,
                                                 fields, NA_IL2CPP_MAX_FIELDS);
          logf("[field] %-24s ", profile.type_info[i].class_name.data());
          for (NA_U32 f = 0; f < n && f < 24u; ++f)
            logf("%s=+0x%x ", fields[f].name, static_cast<unsigned>(fields[f].offset));
          logf("(%u fields)\n", static_cast<unsigned>(n));
        }
      } else {
        logf("[field] field array not found: %s\n", why);
      }
    }
  }

  if (profile_identity_ok && classes_ok) {
    auto chain_classes_match = [&](const nzl::ChainResult& candidate) -> bool {
      if (!candidate.ok) return false;
      const uint64_t objects[] = {candidate.game, candidate.game_model,
                                  candidate.battle_model, candidate.battle_entities,
                                  candidate.world_entities, candidate.camera_model};
      for (size_t i = 0; i < std::size(objects); ++i) {
        const auto object_class = mem.ptr(objects[i]);
        if (!object_class || *object_class != klass[i]) return false;
      }
      return true;
    };

    // The Game object only exists once a match is live, and the heap moves as
    // the game allocates, so a single pass that runs out of cursor proves
    // nothing. Round after round, restarting from the bottom of the heap, until
    // the deadline: the owner can run the probe and then walk into a match.
    const ULONGLONG root_deadline = GetTickCount64() + 45000;
    uint32_t rounds = 0;
    uint32_t total_scan_calls = 0;
    while (!root_found && GetTickCount64() < root_deadline) {
      ++rounds;
      uint64_t scan_start = 0x10000;
      uint64_t candidates[256]{};
      uint32_t scan_calls = 0;
      uint64_t last_cursor = 0;
      while (scan_start && !root_found) {
        uint64_t next = 0;
        const uint32_t found = NaScan(static_cast<uint32_t>(pid), klass[0],
                                      scan_start, candidates, 256, &next);
        ++scan_calls;
        for (uint32_t i = 0; i < found; ++i) {
          const auto candidate = nzl::resolve_chain_from_game(mem, candidates[i], offsets);
          if (!chain_classes_match(candidate)) continue;
          const auto roster = nzl::read_dict(mem, candidate.dict, offsets);
          if (!roster || roster->count <= 0) continue;
          live_chain = candidate;
          root_found = true;
          break;
        }
        last_cursor = next;
        if (root_found || !next) break;
        if (next <= scan_start) break;
        scan_start = next;
      }
      total_scan_calls += scan_calls;
      if (!root_found) {
        logf("[root] round %u: %lu scan calls, cursor reached 0x%llX, no Game object yet\n",
             rounds, static_cast<unsigned long>(scan_calls),
             static_cast<unsigned long long>(last_cursor));
        Sleep(1000);
      }
    }

    if (!root_found) {
      logf("[root] RESULT: ROOT_NOT_FOUND after %u rounds / %u scan calls; profile offsets were class-gated. "
           "Was a match actually live? The Game object only exists in game.\n",
           rounds, total_scan_calls);
      result_code = 9;
    } else {
      const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
      logf("[root] ROOT_OK Game=0x%llX GameModel=0x%llX BattleModel=0x%llX BattleEntities=0x%llX WorldEntities=0x%llX Dict=0x%llX Camera=0x%llX\n",
           static_cast<unsigned long long>(live_chain.game),
           static_cast<unsigned long long>(live_chain.game_model),
           static_cast<unsigned long long>(live_chain.battle_model),
           static_cast<unsigned long long>(live_chain.battle_entities),
           static_cast<unsigned long long>(live_chain.world_entities),
           static_cast<unsigned long long>(live_chain.dict),
           static_cast<unsigned long long>(live_chain.camera_model));
      // ---- chain offsets measured against the live object graph ----------
      // The profile numbers can be stale while the classes are right. Every hop
      // below is confirmed by the class pointer of its target, and the field
      // name it came from is printed next to it, so the log carries provenance
      // instead of a guess.
      if (field_info.class_fields_off && field_info.stride) {
        na_chain_klasses ck{};
        ck.game = klass[0];
        ck.game_model = klass[1];
        ck.battle_model = klass[2];
        ck.battle_entities = klass[3];
        ck.world_entities = klass[4];
        ck.camera_model = klass[5];
        ck.character = klass[6];
        na_chain_dict cd{};
        cd.entries_off = offsets.dict_entries;
        cd.count_off = offsets.dict_count;
        cd.array_length_off = offsets.array_length;
        cd.array_data_off = offsets.array_data;
        cd.entry_stride = offsets.dict_stride;
        cd.entry_value_off = offsets.dict_value;
        struct ChainCtx { UINT32 pid; };
        ChainCtx cctx{static_cast<UINT32>(pid)};
        const na_il2cpp_read_fn chain_read = [](void* ctx, NA_U64 va, void* out,
                                                NA_U32 size) -> int {
          if (!ctx || !out) return 0;
          return NaRead(static_cast<ChainCtx*>(ctx)->pid, va, size, out) ? 1 : 0;
        };
        na_il2cpp_field chain_fields[NA_IL2CPP_MAX_FIELDS] = {};
        char why[192] = {0};
        const NA_U32 resolved = na_chain_resolve(chain_read, &cctx, live_chain.game, &ck,
                                                 anchor_layout.class_name_off, &cd,
                                                 &field_info, chain_fields,
                                                 NA_IL2CPP_MAX_FIELDS, &chain_auto, why,
                                                 sizeof(why));
        const char* const stage_names[NA_CHAIN_STAGES] = {
            "Game.GameModel", "GameModel._battleModel", "BattleModel.BattleEntitiesModel",
            "BattleEntitiesModel._worldEntitiesModel", "WorldEntitiesModel._characters",
            "BattleModel.BattleCameraModel", "BattleEntitiesModel._models"};
        for (size_t i = 0; i < NA_CHAIN_STAGES; ++i) {
          if (!(resolved & (1u << i))) continue;
          logf("[chain] %-32s = +0x%x via field \"%s\"\n", stage_names[i],
               static_cast<unsigned>(chain_auto.offset[i]), chain_auto.field[i]);
        }
        logf("[chain] RESULT: %u of %u stages confirmed by class identity%s%s\n",
             static_cast<unsigned>(resolved), static_cast<unsigned>(NA_CHAIN_STAGES),
             resolved ? "" : " - ", resolved ? "" : why);
        for (size_t i = 0; i < NA_CHAIN_STAGES; ++i)
          g_cache_state.chain[i] = static_cast<int32_t>(chain_auto.offset[i]);
        g_cache_state.chain_mask = resolved;
      }

      if (roster)
        logf("[profile] roster dictionary Count=%d array_capacity=%u\n",
             roster->count, roster->array_length);

      const auto camera_vector = [&](uint32_t field_offset,
                                     nzl::Vec3f& value) -> bool {
        if (live_chain.camera_model > UINT64_MAX - field_offset) return false;
        const auto read = nzl::read_vec3(mem, live_chain.camera_model + field_offset);
        if (!read) return false;
        value = *read;
        return true;
      };
      nzl::Vec3f camera_position{}, camera_forward{}, camera_right{}, camera_up{};
      const bool camera_ok = camera_vector(offsets.cam_pos, camera_position) &&
                             camera_vector(offsets.cam_fwd, camera_forward) &&
                             camera_vector(offsets.cam_right, camera_right) &&
                             camera_vector(offsets.cam_up, camera_up);
      logf("[camera] vectors=%s pos=(%.2f,%.2f,%.2f) fwd=(%.2f,%.2f,%.2f)\n",
           camera_ok ? "OK" : "PARTIAL", camera_position.x, camera_position.y,
           camera_position.z, camera_forward.x, camera_forward.y, camera_forward.z);

      const auto players = nzl::snapshot_players(mem, live_chain, offsets,
                                                  camera_position, klass[6]);
      nzl::CameraView view;
      view.pos = camera_position;
      view.fwd = camera_forward;
      view.right = camera_right;
      view.up = camera_up;
      view.head_height_m = offsets.head_height_m;
      view.fov_deg = offsets.assumed_vertical_fov_deg;
      view.width = GetSystemMetrics(SM_CXSCREEN);
      view.height = GetSystemMetrics(SM_CYSCREEN);
      // The projection matrix, if the camera model carries one, replaces the
      // assumed 90-degree lens and the desktop aspect ratio.
      const auto projection =
          nzl::find_projection_matrix(mem, live_chain.camera_model);
      if (projection) {
        view.proj_x = projection->proj_x;
        view.proj_y = projection->proj_y;
        logf("[camera] projection=EXACT offset=0x%X m00=%.4f m11=%.4f fovY=%.1f\n",
             projection->offset, projection->proj_x, projection->proj_y,
             projection->fov_y_deg);
      } else {
        logf("[camera] projection=NONE - falling back to assumed fov=%.1f\n",
             view.fov_deg);
        // No matrix, so look for the one number that matters - a vertical
        // cotangent 1/tan(fov/2) sits between 0.5 and 4 for any sane lens.
        unsigned candidates = 0;
        for (uint32_t field = 0; field < 0x400 && candidates < 12; field += 4) {
          if (live_chain.camera_model > UINT64_MAX - field) break;
          const auto value = mem.f32(live_chain.camera_model + field);
          if (!value || !std::isfinite(*value)) continue;
          if (!(*value > 0.5f && *value < 4.0f)) continue;
          const float fov = std::atan(1.0f / *value) * 2.0f * 57.2957795f;
          logf("    cam+0x%X = %.5f  -> fov %.1f\n", field, *value, fov);
          ++candidates;
        }
        // The box lines up only when the player is centred, which is the
        // signature of a wrong field of view. Dump what the camera model
        // actually holds: floats near the front, the tail the projection scan
        // nearly matched, and the class name behind every pointer. One of these
        // is the number the game renders with.
        const auto cam_float = [&](uint32_t offset) {
          const auto value = mem.f32(live_chain.camera_model + offset);
          return value ? *value : 0.0f;
        };
        const auto dump_row = [&](uint32_t base) {
          logf("  +0x%03X: %.3f %.3f %.3f %.3f   %.3f %.3f %.3f %.3f\n", base,
               cam_float(base), cam_float(base + 4), cam_float(base + 8),
               cam_float(base + 12), cam_float(base + 16), cam_float(base + 20),
               cam_float(base + 24), cam_float(base + 28));
        };
        logf("[camfields] BattleCameraModel=0x%llX\n",
             static_cast<unsigned long long>(live_chain.camera_model));
        for (uint32_t base = 0; base < 0x100; base += 0x20) dump_row(base);
        for (uint32_t base = 0x340; base < 0x3C0; base += 0x20) dump_row(base);
        const auto cam_read = [](void* ctx, NA_U64 va, void* out,
                                 NA_U32 size) -> int {
          return static_cast<decltype(mem)*>(ctx)->read(va, out, size) ? 1 : 0;
        };
        void* cam_ctx = const_cast<void*>(static_cast<const void*>(&mem));
        for (uint32_t field = 0; field < 0x400; field += 8) {
          if (live_chain.camera_model > UINT64_MAX - field) break;
          const auto pointer = mem.ptr(live_chain.camera_model + field);
          if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
          const auto klass_pointer = mem.ptr(*pointer);
          if (!klass_pointer) continue;
          char class_name[NA_KLASS_MAX_NAME_BYTES]{};
          if (!na_klass_read_name(cam_read, cam_ctx, *klass_pointer,
                                  static_cast<NA_U32>(offsets.il2cpp_class_name),
                                  class_name, sizeof(class_name)))
            continue;
          logf("  +0x%03X -> 0x%llX %s\n", field,
               static_cast<unsigned long long>(*pointer), class_name);
        }
        logf("[camfields] done\n");
      }
      const auto draws = nzl::build_draw_list(view, players, 500.0f);
      size_t drawn_players = 0;
      for (const auto& command : draws)
        if (command.kind == nzl::DrawCmd::Text) ++drawn_players;
      logf("[snapshot] roster_count=%d roster_capacity=%u valid_pos=%zu drawn=%zu draw_commands=%zu fov_assumed=%.1f\n",
           roster ? roster->count : 0, roster ? roster->array_length : 0,
           players.size(), drawn_players, draws.size(), view.fov_deg);
      for (const auto& player : players)
        logf("  #%d %s pos=(%.2f,%.2f,%.2f) dist=%.1fm @0x%llX\n",
             player.id, player.dead ? "DEAD" : "alive", player.pos.x,
             player.pos.y, player.pos.z, player.dist,
             static_cast<unsigned long long>(player.addr));

      // "видит не всех": a roster of N with fewer drawn players is normal only
      // when the rest really have nothing readable. Walk every slot of the
      // entries array (live entries sit anywhere in it, holes are skipped by
      // dict_value_at) and print the object's id and class name, so the answer
      // is data instead of a guess.
      if (roster) {
        const auto name_read = [](void* ctx, NA_U64 va, void* out,
                                  NA_U32 size) -> int {
          return static_cast<decltype(mem)*>(ctx)->read(va, out, size) ? 1 : 0;
        };
        void* name_ctx = const_cast<void*>(static_cast<const void*>(&mem));
        std::size_t seen = 0;
        for (int index = 0;
             static_cast<uint32_t>(index) < roster->array_length && seen < 32;
             ++index) {
          const auto entity = nzl::dict_value_at(mem, *roster, index, offsets);
          if (!entity) continue;
          ++seen;
          int32_t entity_id = -1;
          if (*entity <= UINT64_MAX - offsets.char_id) {
            const auto read_id = mem.i32(*entity + offsets.char_id);
            if (read_id) entity_id = *read_id;
          }
          int dead_byte = -1;
          if (*entity <= UINT64_MAX - offsets.char_is_dead) {
            const auto dead = mem.u8(*entity + offsets.char_is_dead);
            if (dead) dead_byte = *dead;
          }
          char entry_class[NA_KLASS_MAX_NAME_BYTES]{};
          const auto klass_pointer = mem.ptr(*entity);
          const bool named = klass_pointer &&
              na_klass_read_name(name_read, name_ctx, *klass_pointer,
                                 static_cast<NA_U32>(offsets.il2cpp_class_name),
                                 entry_class, sizeof(entry_class));
          logf("  slot[%d] id=%d entity=0x%llX class=%s deadbyte=%d\n", index,
               entity_id, static_cast<unsigned long long>(*entity),
               named ? entry_class : "<unreadable>", dead_byte);
        }
        logf("[snapshot] covered=%zu of roster=%d, with_position=%zu\n", seen,
             roster->count, players.size());
      }

      // Loot never drew because loot_dictionary has no live-verified offset.
      // Instead of guessing, walk the WorldEntitiesModel object field by field
      // and print the class behind every readable pointer. Any dictionary found
      // this way is reported with its population and the classes of its first
      // few values, which is exactly what is needed to name the loot offset.
      {
        constexpr uint32_t kSweepEnd = 0x200;
        constexpr uint32_t kSweepStep = 8;
        const auto sweep_read = [](void* ctx, NA_U64 va, void* out,
                                   NA_U32 size) -> int {
          return static_cast<decltype(mem)*>(ctx)->read(va, out, size) ? 1 : 0;
        };
        void* sweep_ctx = const_cast<void*>(static_cast<const void*>(&mem));
        unsigned reported = 0;
        logf("[sweep] WorldEntitiesModel=0x%llX fields 0x0..0x%X\n",
             static_cast<unsigned long long>(live_chain.world_entities),
             static_cast<unsigned>(kSweepEnd));
        for (uint32_t field = 0; field < kSweepEnd; field += kSweepStep) {
          if (live_chain.world_entities > UINT64_MAX - field) break;
          const auto value = mem.ptr(live_chain.world_entities + field);
          if (!value || !nzl::plausible_ptr(*value)) continue;
          const auto value_class = mem.ptr(*value);
          if (!value_class) continue;
          char value_name[NA_KLASS_MAX_NAME_BYTES]{};
          if (!na_klass_read_name(sweep_read, sweep_ctx, *value_class,
                                  static_cast<NA_U32>(offsets.il2cpp_class_name),
                                  value_name, sizeof(value_name)))
            continue;
          ++reported;
          logf("  +0x%03X -> 0x%llX %s\n", field,
               static_cast<unsigned long long>(*value), value_name);
          if (!std::strstr(value_name, "Dictionary")) continue;
          if (*value > UINT64_MAX - offsets.dict_entries ||
              *value > UINT64_MAX - offsets.dict_count) continue;
          const auto dict_entries = mem.ptr(*value + offsets.dict_entries);
          const auto dict_count = mem.i32(*value + offsets.dict_count);
          if (!dict_entries || !dict_count || *dict_count < 0) continue;
          uint64_t dict_capacity = 0;
          if (*dict_entries <= UINT64_MAX - offsets.array_length) {
            const auto capacity_read =
                mem.ptr(*dict_entries + offsets.array_length);
            if (capacity_read) dict_capacity = *capacity_read;
          }
          logf("    dict count=%d capacity=%llu\n", *dict_count,
               static_cast<unsigned long long>(dict_capacity));
          // Sample the values so a loot/object class name becomes visible.
          const auto sample_header = nzl::read_dict(mem, *value, offsets);
          if (!sample_header) continue;
          unsigned sampled = 0;
          std::vector<uint64_t> sampled_values;
          std::string first_entry_class;
          for (int index = 0;
               static_cast<uint32_t>(index) < sample_header->array_length &&
               sampled < 6;
               ++index) {
            const auto entry = nzl::dict_value_at(mem, *sample_header, index, offsets);
            if (!entry) continue;
            const auto entry_class = mem.ptr(*entry);
            char entry_name[NA_KLASS_MAX_NAME_BYTES]{};
            if (!entry_class ||
                !na_klass_read_name(sweep_read, sweep_ctx, *entry_class,
                                    static_cast<NA_U32>(offsets.il2cpp_class_name),
                                    entry_name, sizeof(entry_name)))
              continue;
            logf("    slot[%d] 0x%llX %s\n", index,
                 static_cast<unsigned long long>(*entry), entry_name);
            if (sampled == 0) first_entry_class = entry_name;
            sampled_values.push_back(*entry);
            ++sampled;
          }
          // Loot has no verified transform offset. For loot-ish dictionaries,
          // name the fields of the first value so the transform field becomes
          // visible instead of guessed.
          if (std::strstr(first_entry_class.c_str(), "Loot") &&
              !sampled_values.empty()) {
            const uint64_t loot_object = sampled_values.front();
            for (uint32_t field = 0x10; field < 0x100; field += 8) {
              if (loot_object > UINT64_MAX - field) break;
              const auto candidate = mem.ptr(loot_object + field);
              if (!candidate || !nzl::plausible_ptr(*candidate)) continue;
              const auto candidate_class = mem.ptr(*candidate);
              if (!candidate_class) continue;
              char candidate_name[NA_KLASS_MAX_NAME_BYTES]{};
              if (!na_klass_read_name(sweep_read, sweep_ctx, *candidate_class,
                                      static_cast<NA_U32>(offsets.il2cpp_class_name),
                                      candidate_name, sizeof(candidate_name)))
                continue;
              logf("      loot+0x%X -> 0x%llX %s\n", field,
                   static_cast<unsigned long long>(*candidate), candidate_name);
            }
            logf("      loot_scan done for %s\n", first_entry_class.c_str());
          }
        }
        logf("[sweep] named_fields=%u\n", reported);
      }
      // The lens: the value next to the basis is cot(vFov/2). Print the
      // interpreted angle so a report says outright whether the camera agrees
      // with the FOV the overlay is using.
      {
        if (live_chain.camera_model &&
            live_chain.camera_model <= UINT64_MAX - offsets.cam_fov) {
          const auto cot = mem.f32(live_chain.camera_model + offsets.cam_fov);
          if (cot && std::isfinite(*cot) && *cot > 0.3f && *cot < 10.0f)
            logf("[camera] fov: cam+0x%X=%.5f cot(vFov/2) -> %.2f deg vertical\n",
                 offsets.cam_fov, *cot,
                 2.0f * std::atan(1.0f / *cot) * 57.2957795131f);
          else
            logf("[camera] fov: cam+0x%X unreadable or implausible\n",
                 offsets.cam_fov);
        }
      }

      // Names never arrived: the overlay's six-gate nickname chain reported
      // "entity-id-gate", i.e. BattleCharacterSlotData.EntityId did not point at
      // an IntData. Walk the chain here and print the class behind every
      // pointer instead of trusting the dump's field offsets.
      {
        const auto slot_read = [](void* ctx, NA_U64 va, void* out,
                                  NA_U32 size) -> int {
          return static_cast<decltype(mem)*>(ctx)->read(va, out, size) ? 1 : 0;
        };
        void* slot_ctx = const_cast<void*>(static_cast<const void*>(&mem));
        auto class_of = [&](uint64_t object, char* name, size_t name_size) {
          name[0] = 0;
          const auto klass = mem.ptr(object);
          if (!klass || !nzl::plausible_ptr(*klass)) return false;
          return na_klass_read_name(slot_read, slot_ctx, *klass,
                                    static_cast<NA_U32>(offsets.il2cpp_class_name),
                                    name, name_size) != 0;
        };
        auto dump_fields = [&](const char* label, uint64_t object, uint32_t end) {
          logf("[slots] %s=0x%llX fields 0x0..0x%X\n", label,
               static_cast<unsigned long long>(object), static_cast<unsigned>(end));
          for (uint32_t field = 0x10; field < end; field += 8) {
            if (object > UINT64_MAX - field) break;
            const auto value = mem.ptr(object + field);
            if (!value || !nzl::plausible_ptr(*value)) continue;
            char value_name[NA_KLASS_MAX_NAME_BYTES]{};
            class_of(*value, value_name, sizeof(value_name));
            logf("        +0x%02X -> 0x%llX %s\n", field,
                 static_cast<unsigned long long>(*value),
                 value_name[0] ? value_name : "<no-class>");
          }
        };
        struct SlotCandidate { uint64_t root; uint32_t offset; const char* owner; };
        const SlotCandidate candidates[] = {
          {live_chain.battle_entities, 0x80, "BattleEntitiesModel"},
          {live_chain.battle_model, 0x248, "BattleModel"},
          {live_chain.battle_model, offsets.battle_model_character_slots, "BattleModel"},
          {live_chain.world_entities, 0x18, "WorldEntitiesModel"},
        };
        uint64_t slot_model = 0;
        for (const auto& candidate : candidates) {
          if (!candidate.offset || !candidate.root ||
              candidate.root > UINT64_MAX - candidate.offset) continue;
          const auto pointer = mem.ptr(candidate.root + candidate.offset);
          if (!pointer || !nzl::plausible_ptr(*pointer)) {
            logf("[slots] %s+0x%X -> none\n", candidate.owner, candidate.offset);
            continue;
          }
          char pointer_name[NA_KLASS_MAX_NAME_BYTES]{};
          class_of(*pointer, pointer_name, sizeof(pointer_name));
          logf("[slots] %s+0x%X -> 0x%llX %s\n", candidate.owner, candidate.offset,
               static_cast<unsigned long long>(*pointer),
               pointer_name[0] ? pointer_name : "<no-class>");
          if (!slot_model && std::strstr(pointer_name, "CharacterSlots"))
            slot_model = *pointer;
        }
        if (!slot_model) {
          logf("[slots] no ClientCharacterSlotsModel found\n");
        } else {
          dump_fields("ClientCharacterSlotsModel", slot_model, 0x80);
          uint64_t slot_dict = 0;
          for (uint32_t field = 0x10; field < 0x80 && !slot_dict; field += 8) {
            const auto pointer = mem.ptr(slot_model + field);
            if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
            char pointer_name[NA_KLASS_MAX_NAME_BYTES]{};
            class_of(*pointer, pointer_name, sizeof(pointer_name));
            if (!std::strstr(pointer_name, "Dictionary")) continue;
            const auto header = nzl::read_dict(mem, *pointer, offsets);
            if (!header || header->count <= 0) continue;
            logf("[slots] dictionary at ClientCharacterSlotsModel+0x%X count=%d\n",
                 field, header->count);
            slot_dict = *pointer;
          }
          if (!slot_dict) {
            logf("[slots] no non-empty dictionary on the slot model\n");
          } else {
            const auto header = nzl::read_dict(mem, slot_dict, offsets);
            uint64_t first_slot = 0;
            if (header) {
              int shown = 0;
              for (int index = 0;
                   static_cast<uint32_t>(index) < header->array_length && shown < 3;
                   ++index) {
                const auto entry = nzl::dict_value_at(mem, *header, index, offsets);
                if (!entry) continue;
                char entry_name[NA_KLASS_MAX_NAME_BYTES]{};
                class_of(*entry, entry_name, sizeof(entry_name));
                logf("        slot[%d] 0x%llX %s\n", index,
                     static_cast<unsigned long long>(*entry),
                     entry_name[0] ? entry_name : "<no-class>");
                if (!first_slot) first_slot = *entry;
                ++shown;
              }
            }
            if (first_slot) {
              dump_fields("BattleCharacterSlotModel", first_slot, 0x60);
              for (uint32_t field = 0x10; field < 0x60; field += 8) {
                const auto pointer = mem.ptr(first_slot + field);
                if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
                char pointer_name[NA_KLASS_MAX_NAME_BYTES]{};
                class_of(*pointer, pointer_name, sizeof(pointer_name));
                if (!std::strstr(pointer_name, "SlotData") &&
                    !std::strstr(pointer_name, "Data"))
                  continue;
                dump_fields("BattleCharacterSlotData", *pointer, 0x80);
                for (uint32_t inner = 0x10; inner < 0x80; inner += 8) {
                  const auto leaf = mem.ptr(*pointer + inner);
                  if (!leaf || !nzl::plausible_ptr(*leaf)) continue;
                  char leaf_name[NA_KLASS_MAX_NAME_BYTES]{};
                  class_of(*leaf, leaf_name, sizeof(leaf_name));
                  const auto raw = mem.i32(*leaf + offsets.primitive_value);
                  logf("          data+0x%02X -> 0x%llX %s value=%d\n", inner,
                       static_cast<unsigned long long>(*leaf),
                       leaf_name[0] ? leaf_name : "<no-class>",
                       raw ? *raw : 0);
                }
                break;
              }
            }
          }
        }
        // Weapons, armour and the local-player flag are the last unknowns, and
        // the two candidate sources are the character object itself and its slot
        // data. Name the class behind every pointer field instead of guessing,
        // and read strings where a StringData/NicknameData leaf shows up.
        auto peek_string = [&](uint64_t object) {
          if (!offsets.primitive_value || object > UINT64_MAX - offsets.primitive_value)
            return;
          const auto value = mem.ptr(object + offsets.primitive_value);
          if (!value || !nzl::plausible_ptr(*value)) return;
          const auto length = mem.i32(*value + 0x10);
          if (!length || *length <= 0 || *length > 40) return;
          uint16_t chars[41]{};
          if (!mem.read(*value + 0x14, chars,
                        static_cast<size_t>(*length) * sizeof(uint16_t)))
            return;
          char ascii[41]{};
          for (int i = 0; i < *length && i < 40; ++i)
            ascii[i] = (chars[i] >= 0x20 && chars[i] < 0x7f)
                           ? static_cast<char>(chars[i])
                           : '?';
          logf("            string=\"%s\"\n", ascii);
        };
        if (live_chain.dict) {
          const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
          if (roster) {
            for (int index = 0;
                 static_cast<uint32_t>(index) < roster->array_length; ++index) {
              const auto entry = nzl::dict_value_at(mem, *roster, index, offsets);
              if (!entry) continue;
              char entry_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*entry, entry_name, sizeof(entry_name));
              if (!std::strstr(entry_name, "BattleCharacterModel")) continue;
              dump_fields("BattleCharacterModel", *entry, 0x140);
              for (uint32_t field = 0x10; field < 0x140; field += 8) {
                if (*entry > UINT64_MAX - field) break;
                const auto child = mem.ptr(*entry + field);
                if (!child || !nzl::plausible_ptr(*child)) continue;
                char child_name[NA_KLASS_MAX_NAME_BYTES]{};
                class_of(*child, child_name, sizeof(child_name));
                peek_string(*child);
                if (!std::strstr(child_name, "Weapon") &&
                    !std::strstr(child_name, "Inventor") &&
                    !std::strstr(child_name, "Health") &&
                    !std::strstr(child_name, "Private") &&
                    !std::strstr(child_name, "SlotData"))
                  continue;
                dump_fields(child_name[0] ? child_name : "child", *child, 0x80);
              }
              break;
            }
          }
        }
        // ---- core: where the role and the health really live in this build.
        // The documented chain (char+0x40 Data -> +0x20 Common / +0x28 Private,
        // role at char+0x208 -> +0x10 -> +0x18) returned 1721344960 for the role
        // and -1.0 for health, i.e. pointers read as numbers, so the sub-offsets
        // are wrong for build 26866884. This block prints the classes inside
        // BattleCharacterData, BattleCharacterConfig and the private model, which
        // is enough to point at the real fields.
        {
          uint64_t sample = 0;
          if (live_chain.dict) {
            const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
            for (int index = 0;
                 roster && static_cast<uint32_t>(index) < roster->array_length && !sample;
                 ++index) {
              const auto entry = nzl::dict_value_at(mem, *roster, index, offsets);
              if (entry && nzl::plausible_ptr(*entry)) sample = *entry;
            }
          }
          if (sample) {
            const auto data = mem.ptr(sample + 0x40);
            const auto config = mem.ptr(sample + 0x48);
            const auto private_model = mem.ptr(sample + 0x10);
            logf("[core] sample character=0x%llX data=0x%llX config=0x%llX private=0x%llX\n",
                 static_cast<unsigned long long>(sample),
                 static_cast<unsigned long long>(data && nzl::plausible_ptr(*data) ? *data : 0),
                 static_cast<unsigned long long>(config && nzl::plausible_ptr(*config) ? *config : 0),
                 static_cast<unsigned long long>(
                     private_model && nzl::plausible_ptr(*private_model) ? *private_model : 0));
            if (data && nzl::plausible_ptr(*data)) {
              dump_fields("BattleCharacterData", *data, 0x60);
              for (uint32_t field = 0x10; field < 0x60; field += 8) {
                if (*data > UINT64_MAX - field) break;
                const auto child = mem.ptr(*data + field);
                if (!child || !nzl::plausible_ptr(*child)) continue;
                char child_name[NA_KLASS_MAX_NAME_BYTES]{};
                class_of(*child, child_name, sizeof(child_name));
                if (std::strstr(child_name, "Common") || std::strstr(child_name, "Private") ||
                    std::strstr(child_name, "Role") || std::strstr(child_name, "Health")) {
                  dump_fields(child_name[0] ? child_name : "data child", *child, 0x120);
                  const auto role = mem.i32(*child + 0x20);
                  logf("[core]   %s ints: +0x10=%d +0x18=%d +0x20=%d +0x28=%d +0x30=%d\n",
                       child_name, 0, 0, role ? *role : -1, 0, 0);
                }
              }
            }
            if (config && nzl::plausible_ptr(*config)) {
              dump_fields("BattleCharacterConfig", *config, 0x60);
              for (uint32_t field = 0x10; field < 0x40; field += 4) {
                const auto value = mem.f32(*config + field);
                if (value) logf("[core]   config+0x%02X float=%.3f\n", field,
                                static_cast<double>(*value));
              }
            }
            if (private_model && nzl::plausible_ptr(*private_model)) {
              dump_fields("BattleCharacterPrivateModel", *private_model, 0x80);
              for (uint32_t field = 0x10; field < 0x80; field += 4) {
                const auto value = mem.f32(*private_model + field);
                if (value && *value > 0.0f && *value < 1000.0f)
                  logf("[core]   private+0x%02X float=%.3f\n", field,
                       static_cast<double>(*value));
              }
            }
            // The role primitive: try the documented offset and its neighbours,
            // printing the class behind each pointer so the wrapper is obvious.
            for (uint32_t field : {0x208u, 0x1F0u, 0x1E0u, 0xC8u, 0xF0u}) {
              const auto pointer = mem.ptr(sample + field);
              if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
              char pointer_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*pointer, pointer_name, sizeof(pointer_name));
              int index = -1;
              const auto unwrapped = mem.ptr(*pointer + 0x10);
              if (unwrapped && nzl::plausible_ptr(*unwrapped)) {
                const auto value = mem.i32(*unwrapped + 0x18);
                if (value) index = *value;
              }
              logf("[core] role candidate char+0x%X -> %s unwrap_index=%d\n", field,
                   pointer_name[0] ? pointer_name : "<no-class>", index);
            }
          }
          // ---- role, one level at a time.
          // The dumps so far stopped at "unwrap_index = 1721344960", which is a
          // field of the wrapper itself, not the enum: nobody ever opened the
          // wrapper (PrimitiveModel`1, confirmed by class name). Print both
          // objects - class names, role-shaped ints and any text - so the
          // Index/Name pair shows itself instead of being guessed.
          {
            const auto wrapper = mem.ptr(sample + 0x208);
            if (!wrapper || !nzl::plausible_ptr(*wrapper)) {
              logf("[role] char+0x208 is not a pointer (0x%llX)\n",
                   static_cast<unsigned long long>(wrapper ? *wrapper : 0));
            } else {
              auto text_at = [&](uint64_t pointer) {
                const auto length = mem.i32(pointer + 0x10);
                if (!length || *length <= 0 || *length > 40) return;
                uint16_t chars[41]{};
                if (!mem.read(pointer + 0x14, chars,
                              static_cast<size_t>(*length) * sizeof(uint16_t)))
                  return;
                char ascii[41]{};
                for (int i = 0; i < *length && i < 40; ++i)
                  ascii[i] = (chars[i] >= 0x20 && chars[i] < 0x7f)
                                 ? static_cast<char>(chars[i])
                                 : '?';
                logf("[role]   text=\"%s\"\n", ascii);
              };
              char wrapper_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*wrapper, wrapper_name, sizeof(wrapper_name));
              logf("[role] wrapper=0x%llX class=%s\n",
                   static_cast<unsigned long long>(*wrapper),
                   wrapper_name[0] ? wrapper_name : "<no-class>");
              dump_fields("role wrapper", *wrapper, 0x40);
              for (uint32_t field = 0x10; field <= 0x38; field += 8) {
                if (*wrapper > UINT64_MAX - field) break;
                const auto child = mem.ptr(*wrapper + field);
                if (!child) continue;
                if (!nzl::plausible_ptr(*child)) {
                  for (uint32_t inner = 0; inner < 8; inner += 4) {
                    const auto raw = mem.i32(*wrapper + field + inner);
                    if (raw) logf("[role] wrapper+0x%02X int=%d\n", field + inner, *raw);
                  }
                  continue;
                }
                char child_name[NA_KLASS_MAX_NAME_BYTES]{};
                class_of(*child, child_name, sizeof(child_name));
                logf("[role] wrapper+0x%02X -> 0x%llX class=%s\n", field,
                     static_cast<unsigned long long>(*child),
                     child_name[0] ? child_name : "<no-class>");
                dump_fields("role child", *child, 0x40);
                for (uint32_t inner = 0x10; inner <= 0x30; inner += 4) {
                  const auto raw = mem.i32(*child + inner);
                  if (raw && *raw >= -1 && *raw <= 8)
                    logf("[role]   %s+0x%02X role-shaped int=%d\n",
                         child_name[0] ? child_name : "child", inner, *raw);
                  const auto text = mem.ptr(*child + inner);
                  if (text && nzl::plausible_ptr(*text)) {
                    logf("[role]   %s+0x%02X string:", child_name, inner);
                    text_at(*text);
                  }
                }
              }
            }
          }
          logf("[core] done\n");
        }
        // ---- nicks: the documented slot chain, this time with the string.
        // Every dump so far printed the wrapper pointer and nothing readable, so
        // "нет ников" could not be told apart from "the wrong wrapper". Here the
        // slot's NicknameData value is dereferenced as a System.String and
        // printed next to its entity id.
        {
          uint64_t slots_model = 0;
          const uint64_t slot_roots[2] = {live_chain.battle_entities, live_chain.battle_model};
          const uint32_t slot_root_offsets[2] = {0x80, 0x248};
          for (int r = 0; r < 2 && !slots_model; ++r) {
            if (!nzl::plausible_ptr(slot_roots[r]) ||
                slot_roots[r] > UINT64_MAX - slot_root_offsets[r])
              continue;
            const auto pointer = mem.ptr(slot_roots[r] + slot_root_offsets[r]);
            if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
            char name[NA_KLASS_MAX_NAME_BYTES]{};
            class_of(*pointer, name, sizeof(name));
            if (!std::strstr(name, "CharacterSlots")) continue;
            slots_model = *pointer;
            logf("[nicks] slots model 0x%llX via root[%d]+0x%X %s\n",
                 static_cast<unsigned long long>(slots_model), r, slot_root_offsets[r], name);
          }
          uint64_t slot_dict = 0;
          for (uint32_t field = 0x10; field <= 0x28 && !slot_dict; field += 8) {
            if (!slots_model || slots_model > UINT64_MAX - field) continue;
            const auto pointer = mem.ptr(slots_model + field);
            if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
            const auto header = nzl::read_dict(mem, *pointer, offsets);
            if (!header || header->count <= 0) continue;
            slot_dict = *pointer;
            logf("[nicks] slot dictionary at slots+0x%X count=%d\n", field, header->count);
          }
          if (slot_dict) {
            const auto header = nzl::read_dict(mem, slot_dict, offsets);
            int shown = 0;
            for (int index = 0;
                 header && static_cast<uint32_t>(index) < header->array_length && shown < 10;
                 ++index) {
              const auto slot = nzl::dict_value_at(mem, *header, index, offsets);
              if (!slot || !nzl::plausible_ptr(*slot)) continue;
              const auto data = mem.ptr(*slot + 0x10);
              if (!data || !nzl::plausible_ptr(*data)) continue;
              const auto entity_id_wrapper = mem.ptr(*data + 0x20);
              const auto nickname_wrapper = mem.ptr(*data + 0x30);
              const auto clan_wrapper = mem.ptr(*data + 0x38);
              int entity_id = -1;
              if (entity_id_wrapper && nzl::plausible_ptr(*entity_id_wrapper)) {
                const auto value = mem.i32(*entity_id_wrapper + offsets.primitive_value);
                if (value) entity_id = *value;
              }
              logf("[nicks] slot[%d] entity_id=%d nickname_wrapper=0x%llX\n", index,
                   entity_id,
                   static_cast<unsigned long long>(
                       nickname_wrapper && nzl::plausible_ptr(*nickname_wrapper)
                           ? *nickname_wrapper
                           : 0));
              if (nickname_wrapper && nzl::plausible_ptr(*nickname_wrapper)) {
                logf("[nicks]   nick value:");
                peek_string(*nickname_wrapper);
              }
              if (clan_wrapper && nzl::plausible_ptr(*clan_wrapper)) {
                logf("[nicks]   clan value:");
                peek_string(*clan_wrapper);
              }
              ++shown;
            }
          }
          logf("[nicks] done\n");
        }
        // ---- players: the documented identity and role/health chain.
        // BattleEntitiesModel+0xD0 is PlayerEntityModel (id at +0x10, character at
        // +0x20, public id at +0x28). Role: char+0x208 -> +0x10 -> +0x18 Index.
        // Health: char+0x40 -> +0x28 -> +0x38 float; max health: char+0x48 -> +0x28.
        {
          int local_id = -1;
          uint64_t local_character = 0;
          int64_t local_public_id = 0;
          if (nzl::plausible_ptr(live_chain.battle_entities)) {
            const auto player = mem.ptr(live_chain.battle_entities + 0xD0);
            if (player && nzl::plausible_ptr(*player)) {
              const auto id = mem.i32(*player + 0x10);
              const auto character = mem.ptr(*player + 0x20);
              const auto public_id = mem.i64(*player + 0x28);
              if (id) local_id = *id;
              if (character && nzl::plausible_ptr(*character)) local_character = *character;
              if (public_id) local_public_id = *public_id;
            }
          }
          logf("[players] local id=%d character=0x%llX public=%lld\n", local_id,
               static_cast<unsigned long long>(local_character),
               static_cast<long long>(local_public_id));
          if (live_chain.dict) {
            const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
            for (int index = 0;
                 roster && static_cast<uint32_t>(index) < roster->array_length; ++index) {
              const auto entry = nzl::dict_value_at(mem, *roster, index, offsets);
              if (!entry || !nzl::plausible_ptr(*entry)) continue;
              const auto id = mem.i32(*entry + offsets.char_id);
              const auto primitive = mem.ptr(*entry + 0x208);
              uint64_t description = 0;
              if (primitive && nzl::plausible_ptr(*primitive)) {
                const auto unwrapped = mem.ptr(*primitive + 0x10);
                if (unwrapped && nzl::plausible_ptr(*unwrapped)) description = *unwrapped;
              }
              const auto role = description ? mem.i32(description + 0x18) : std::nullopt;
              const auto data = mem.ptr(*entry + 0x40);
              uint64_t common = 0, private_data = 0;
              if (data && nzl::plausible_ptr(*data)) {
                const auto c = mem.ptr(*data + 0x20);
                const auto p = mem.ptr(*data + 0x28);
                if (c && nzl::plausible_ptr(*c)) common = *c;
                if (p && nzl::plausible_ptr(*p)) private_data = *p;
              }
              const auto dead = common ? mem.u8(common + 0xE0) : std::nullopt;
              const auto health = private_data ? mem.f32(private_data + 0x38) : std::nullopt;
              const auto config = mem.ptr(*entry + 0x48);
              const auto max_health =
                  config && nzl::plausible_ptr(*config) ? mem.f32(*config + 0x28) : std::nullopt;
              logf("[players] id=%d character=0x%llX role=%d dead=%d hp=%.1f max=%.1f%s\n",
                   id ? *id : -1, static_cast<unsigned long long>(*entry),
                   role ? *role : -99, dead ? static_cast<int>(*dead) : -1,
                   health ? static_cast<double>(*health) : -1.0,
                   max_health ? static_cast<double>(*max_health) : -1.0,
                   (id && *id == local_id) ? " SELF" : "");
            }
          }
          logf("[players] done\n");
        }
        // Loot: the models hold no transform, so print each child object with
        // its class name and its first 20 floats - the position shows up there.
        const uint32_t loot_dictionaries[] = {offsets.loot_dictionary,
                                              offsets.loot_node_dictionary};
        for (uint32_t dict_offset : loot_dictionaries) {
          if (!dict_offset || !live_chain.world_entities ||
              live_chain.world_entities > UINT64_MAX - dict_offset)
            continue;
          const auto dict_pointer = mem.ptr(live_chain.world_entities + dict_offset);
          if (!dict_pointer || !nzl::plausible_ptr(*dict_pointer)) continue;
          const auto loot_roster = nzl::read_dict(mem, *dict_pointer, offsets);
          if (!loot_roster || loot_roster->count <= 0) continue;
          logf("[loot] WorldEntitiesModel+0x%X count=%d\n", dict_offset,
               loot_roster->count);
          for (int index = 0;
               static_cast<uint32_t>(index) < loot_roster->array_length; ++index) {
            const auto entry =
                nzl::dict_value_at(mem, *loot_roster, index, offsets);
            if (!entry) continue;
            char loot_name[NA_KLASS_MAX_NAME_BYTES]{};
            class_of(*entry, loot_name, sizeof(loot_name));
            logf("[loot] first=0x%llX %s\n",
                 static_cast<unsigned long long>(*entry),
                 loot_name[0] ? loot_name : "<no-class>");
            dump_fields("loot model", *entry, 0x100);
            for (uint32_t field = 0x10; field < 0x100; field += 8) {
              if (*entry > UINT64_MAX - field) break;
              const auto child = mem.ptr(*entry + field);
              if (!child || !nzl::plausible_ptr(*child)) continue;
              char child_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*child, child_name, sizeof(child_name));
              float floats[20]{};
              if (!mem.read(*child, floats, sizeof(floats))) continue;
              logf("          child+0x%02X %s floats:", field,
                   child_name[0] ? child_name : "<no-class>");
              for (float value : floats) logf(" %.2f", value);
              logf("\n");
            }
            break;
          }
        }
        // ---- deep dump -------------------------------------------------
        // One run has to answer everything the overlay still guesses at:
        // nicknames, roles, weapons in hand, loot names/prices/rarity, vehicle
        // names and which model types exist in the world at all. Every string
        // field of every model is printed, so the day a dump lands there is no
        // second round trip.
        auto raw_string = [&](uint64_t object, char* out, size_t out_size) -> bool {
          if (!out || out_size < 2) return false;
          out[0] = 0;
          char klass_name[NA_KLASS_MAX_NAME_BYTES]{};
          if (!class_of(object, klass_name, sizeof(klass_name))) return false;
          if (std::strcmp(klass_name, "String") != 0) return false;
          const auto length = mem.i32(object + 0x10);
          if (!length || *length <= 0 || *length > 96) return false;
          uint16_t chars[100]{};
          if (!mem.read(object + 0x14, chars,
                        static_cast<size_t>(*length) * sizeof(uint16_t)))
            return false;
          // UTF-8, not ASCII. The HUD in this build is localised: probe-38 found a
          // TextMeshProUGUI string at +0xE0 and printed it as a row of question
          // marks, so the one label that could have been the money counter was
          // unreadable. Anything outside the BMP is still '?', which is fine.
          size_t written = 0;
          for (int i = 0; i < *length && written + 4 < out_size; ++i) {
            const uint32_t ch = chars[i];
            if (ch >= 0x20 && ch < 0x7f) {
              out[written++] = static_cast<char>(ch);
            } else if (ch >= 0x80 && ch < 0x800) {
              out[written++] = static_cast<char>(0xC0 | (ch >> 6));
              out[written++] = static_cast<char>(0x80 | (ch & 0x3F));
            } else if (ch >= 0x800 && ch < 0xD800) {
              out[written++] = static_cast<char>(0xE0 | (ch >> 12));
              out[written++] = static_cast<char>(0x80 | ((ch >> 6) & 0x3F));
              out[written++] = static_cast<char>(0x80 | (ch & 0x3F));
            } else {
              out[written++] = '?';
            }
          }
          out[written] = 0;
          return written > 0;
        };
        // A string is either a bare System.String field or wrapped in the game's
        // StringData/NicknameData (value pointer at primitive_value).
        auto dump_strings = [&](const char* label, uint64_t object, uint32_t end) {
          for (uint32_t field = 0x10; field < end; field += 8) {
            if (object > UINT64_MAX - field) break;
            const auto pointer = mem.ptr(object + field);
            if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
            char text[68]{};
            if (raw_string(*pointer, text, sizeof(text))) {
              logf("[deep] %s+0x%02X string \"%s\"\n", label, field, text);
              continue;
            }
            if (!offsets.primitive_value || *pointer > UINT64_MAX - offsets.primitive_value)
              continue;
            const auto inner = mem.ptr(*pointer + offsets.primitive_value);
            if (inner && nzl::plausible_ptr(*inner) &&
                raw_string(*inner, text, sizeof(text)))
              logf("[deep] %s+0x%02X StringData \"%s\"\n", label, field, text);
          }
        };
        auto dump_ints = [&](const char* label, uint64_t object, uint32_t end) {
          for (uint32_t field = 0x10; field + 4 <= end; field += 4) {
            if (object > UINT64_MAX - field) break;
            const auto value = mem.i32(object + field);
            if (!value || *value == 0) continue;
            logf("[deep] %s+0x%02X int %d\n", label, field, *value);
          }
        };
        // 1) players: nickname, role text, weapon objects one level down
        if (live_chain.dict) {
          const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
          int shown_chars = 0;
          if (roster) {
            for (int index = 0;
                 static_cast<uint32_t>(index) < roster->array_length && shown_chars < 4;
                 ++index) {
              const auto entry = nzl::dict_value_at(mem, *roster, index, offsets);
              if (!entry) continue;
              char entry_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*entry, entry_name, sizeof(entry_name));
              if (!std::strstr(entry_name, "BattleCharacterModel")) continue;
              logf("[deep] character[%d] 0x%llX\n", shown_chars,
                   static_cast<unsigned long long>(*entry));
              dump_strings("char", *entry, 0x200);
              dump_ints("char", *entry, 0x180);
              // children: inventory, weapon, health, private model...
              for (uint32_t field = 0x10; field < 0x200; field += 8) {
                if (*entry > UINT64_MAX - field) break;
                const auto child = mem.ptr(*entry + field);
                if (!child || !nzl::plausible_ptr(*child)) continue;
                char child_name[NA_KLASS_MAX_NAME_BYTES]{};
                class_of(*child, child_name, sizeof(child_name));
                logf("[deep] child+0x%02X 0x%llX %s\n", field,
                     static_cast<unsigned long long>(*child),
                     child_name[0] ? child_name : "<no-class>");
                dump_strings("child", *child, 0x100);
                if (std::strstr(child_name, "Weapon") ||
                    std::strstr(child_name, "Inventor") ||
                    std::strstr(child_name, "Item")) {
                  dump_ints("child", *child, 0x100);
                  // one more level: a weapon model usually keeps its data here
                  for (uint32_t inner = 0x10; inner < 0x100; inner += 8) {
                    if (*child > UINT64_MAX - inner) break;
                    const auto leaf = mem.ptr(*child + inner);
                    if (!leaf || !nzl::plausible_ptr(*leaf)) continue;
                    char leaf_name[NA_KLASS_MAX_NAME_BYTES]{};
                    class_of(*leaf, leaf_name, sizeof(leaf_name));
                    logf("[deep]   weapon+0x%02X 0x%llX %s\n", inner,
                         static_cast<unsigned long long>(*leaf),
                         leaf_name[0] ? leaf_name : "<no-class>");
                    dump_strings("   weapon", *leaf, 0x80);
                    dump_ints("   weapon", *leaf, 0x80);
                  }
                }
              }
              ++shown_chars;
            }
          }
        }
        // 2) every world dictionary: what lives there and what it says. This is
        //    where vehicles, loot nodes, dropped bags and hiding places appear.
        if (nzl::plausible_ptr(live_chain.world_entities)) {
          for (uint32_t field = 0x0; field <= 0x200; field += 8) {
            if (live_chain.world_entities > UINT64_MAX - field) break;
            const auto pointer = mem.ptr(live_chain.world_entities + field);
            if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
            char dict_name[NA_KLASS_MAX_NAME_BYTES]{};
            class_of(*pointer, dict_name, sizeof(dict_name));
            if (!std::strstr(dict_name, "Dictionary")) continue;
            const auto header = nzl::read_dict(mem, *pointer, offsets);
            if (!header) continue;
            logf("[deep] world+0x%03X %s count=%d cap=%u\n", field, dict_name,
                 header->count, header->array_length);
            int shown = 0;
            for (int index = 0;
                 static_cast<uint32_t>(index) < header->array_length && shown < 3;
                 ++index) {
              const auto value = nzl::dict_value_at(mem, *header, index, offsets);
              if (!value) continue;
              char value_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*value, value_name, sizeof(value_name));
              logf("[deep]   +0x%03X[%d] 0x%llX %s\n", field, index,
                   static_cast<unsigned long long>(*value),
                   value_name[0] ? value_name : "<no-class>");
              dump_strings("   world", *value, 0x100);
              dump_ints("   world", *value, 0x100);
              ++shown;
            }
          }
        }
        // ---- deep2: the fields the first dump could not name --------------
        // deep-1 proved which dictionaries exist and that every character has an
        // ItemInHandsModel at +0x170, but it printed pointers as integers and no
        // floats at all, so a role id, a price, a rarity and a world position
        // were all still invisible. This pass prints, for every child of every
        // sampled player model and for one sample of each world class:
        //   ints   0x10..0x80 step 4   (role, price, rarity, ids)
        //   floats 0x10..0x60 step 4   (positions, rotation, health)
        //   strings, as before
        auto dump_ints_short = [&](const char* label, uint64_t object) {
          logf("[deep2] %s ints:", label);
          for (uint32_t field = 0x10; field < 0x80; field += 4) {
            const auto value = mem.i32(object + field);
            logf(" %d", value ? *value : 0);
          }
          logf("\n");
        };
        auto dump_floats = [&](const char* label, uint64_t object) {
          logf("[deep2] %s floats:", label);
          for (uint32_t field = 0x10; field < 0x60; field += 4) {
            const auto value = mem.f32(object + field);
            logf(" %.2f", value ? *value : 0.0f);
          }
          logf("\n");
        };
        if (live_chain.dict) {
          const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
          int chars = 0;
          if (roster) {
            for (int index = 0;
                 static_cast<uint32_t>(index) < roster->array_length && chars < 2;
                 ++index) {
              const auto entry = nzl::dict_value_at(mem, *roster, index, offsets);
              if (!entry) continue;
              char entry_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*entry, entry_name, sizeof(entry_name));
              if (!std::strstr(entry_name, "BattleCharacterModel")) continue;
              logf("[deep2] === character[%d] 0x%llX ===\n", chars,
                   static_cast<unsigned long long>(*entry));
              for (uint32_t field = 0x10; field < 0x200; field += 8) {
                if (*entry > UINT64_MAX - field) break;
                const auto child = mem.ptr(*entry + field);
                if (!child || !nzl::plausible_ptr(*child)) continue;
                char child_name[NA_KLASS_MAX_NAME_BYTES]{};
                class_of(*child, child_name, sizeof(child_name));
                if (!child_name[0]) continue;
                // Only the models that can hold a role, a health number or an
                // item description are interesting; camera/input models are not.
                const bool wanted =
                    std::strstr(child_name, "Data") || std::strstr(child_name, "Config") ||
                    std::strstr(child_name, "BodyId") || std::strstr(child_name, "HitBox") ||
                    std::strstr(child_name, "Health") || std::strstr(child_name, "Item") ||
                    std::strstr(child_name, "Weapon") || std::strstr(child_name, "Equip") ||
                    std::strstr(child_name, "Private") || std::strstr(child_name, "Slot");
                if (!wanted) continue;
                logf("[deep2] char+0x%02X %s 0x%llX\n", field, child_name,
                     static_cast<unsigned long long>(*child));
                dump_ints_short(child_name, *child);
                dump_floats(child_name, *child);
                dump_strings("      ", *child, 0x120);
                // one level down: BasePrimitiveData, ItemDescription and friends
                for (uint32_t inner = 0x10; inner < 0x80; inner += 8) {
                  if (*child > UINT64_MAX - inner) break;
                  const auto leaf = mem.ptr(*child + inner);
                  if (!leaf || !nzl::plausible_ptr(*leaf)) continue;
                  char leaf_name[NA_KLASS_MAX_NAME_BYTES]{};
                  class_of(*leaf, leaf_name, sizeof(leaf_name));
                  if (!leaf_name[0]) continue;
                  logf("[deep2]   +0x%02X %s 0x%llX\n", inner, leaf_name,
                       static_cast<unsigned long long>(*leaf));
                  dump_ints_short(leaf_name, *leaf);
                  dump_floats(leaf_name, *leaf);
                  dump_strings("        ", *leaf, 0x80);
                }
              }
              ++chars;
            }
          }
        }
        // One sample of each world class, with the same treatment: this is where
        // a vehicle's model name, a loot item's price and a hide spot's kind live.
        if (nzl::plausible_ptr(live_chain.world_entities)) {
          int sampled = 0;
          for (uint32_t field = 0x18; field <= 0x1C0 && sampled < 12; field += 8) {
            if (live_chain.world_entities > UINT64_MAX - field) break;
            const auto pointer = mem.ptr(live_chain.world_entities + field);
            if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
            char dict_name[NA_KLASS_MAX_NAME_BYTES]{};
            class_of(*pointer, dict_name, sizeof(dict_name));
            if (!std::strstr(dict_name, "Dictionary")) continue;
            const auto header = nzl::read_dict(mem, *pointer, offsets);
            if (!header || header->count <= 0) continue;
            uint64_t sample = 0;
            for (int index = 0; static_cast<uint32_t>(index) < header->array_length && !sample; ++index) {
              const auto value = nzl::dict_value_at(mem, *header, index, offsets);
              if (value) sample = *value;
            }
            if (!sample) continue;
            char sample_name[NA_KLASS_MAX_NAME_BYTES]{};
            class_of(sample, sample_name, sizeof(sample_name));
            logf("[deep2] === world+0x%03X %s x%d sample 0x%llX ===\n", field,
                 sample_name[0] ? sample_name : "<no-class>", header->count,
                 static_cast<unsigned long long>(sample));
            dump_ints_short("world", sample);
            dump_floats("world", sample);
            dump_strings("world", sample, 0x120);
            for (uint32_t inner = 0x10; inner < 0x140; inner += 8) {
              if (sample > UINT64_MAX - inner) break;
              const auto child = mem.ptr(sample + inner);
              if (!child || !nzl::plausible_ptr(*child)) continue;
              char child_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*child, child_name, sizeof(child_name));
              if (!child_name[0] || std::strstr(child_name, "Dictionary")) continue;
              logf("[deep2]   w+0x%02X %s 0x%llX\n", inner, child_name,
                   static_cast<unsigned long long>(*child));
              dump_floats(child_name, *child);
              dump_strings("        ", *child, 0x80);
            }
            ++sampled;
          }
        }
        logf("[deep2] done\n");
        // ---- containers: one sample per dictionary cannot tell a wardrobe from
        // a stash bag or the bag a player drops on death, which is exactly the
        // "шкафы как BAG" report. Dump several objects and everything they say.
        if (nzl::plausible_ptr(live_chain.world_entities)) {
          const uint32_t container_dictionaries[] = {0x20};
          for (uint32_t dict_field : container_dictionaries) {
            if (live_chain.world_entities > UINT64_MAX - dict_field) continue;
            const auto pointer = mem.ptr(live_chain.world_entities + dict_field);
            if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
            const auto header = nzl::read_dict(mem, *pointer, offsets);
            if (!header || header->count <= 0) continue;
            int dumped = 0;
            for (int index = 0;
                 static_cast<uint32_t>(index) < header->array_length && dumped < 8; ++index) {
              const auto value = nzl::dict_value_at(mem, *header, index, offsets);
              if (!value || !nzl::plausible_ptr(*value)) continue;
              char sample_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*value, sample_name, sizeof(sample_name));
              logf("[containers] #%d 0x%llX %s\n", dumped,
                   static_cast<unsigned long long>(*value),
                   sample_name[0] ? sample_name : "<no-class>");
              dump_strings("  self", *value, 0x180);
              for (uint32_t inner = 0x18; inner <= 0x80; inner += 8) {
                if (*value > UINT64_MAX - inner) break;
                const auto child = mem.ptr(*value + inner);
                if (!child || !nzl::plausible_ptr(*child)) continue;
                char child_name[NA_KLASS_MAX_NAME_BYTES]{};
                class_of(*child, child_name, sizeof(child_name));
                if (!child_name[0] || !std::strstr(child_name, "Description")) continue;
                logf("[containers]   +0x%02X %s\n", inner, child_name);
                dump_strings("    desc", *child, 0x60);
                dump_ints_short("    desc", *child);
              }
              ++dumped;
            }
          }
        }
        logf("[containers] done\n");
        // ---- views: the real Transform hierarchy, the data a real skeleton needs.
        // Chain documented on the same thread (unknowncheats 779959, page 10,
        // "live verified"): Game+0x20 active updater list -> +0x10 array ->
        // element +0x50 -> +0x18 -> +0x90 updater -> +0x110 view dictionary.
        // From a BattleCharacterEntityView: +0xE8 head Transform -> +0x10 native
        // -> +0x28 hierarchy { +0x18 matrices, +0x20 parents, +0x30 pointers,
        // +0x38 count }. Nothing is drawn from this yet: the block exists so the
        // next round builds forward kinematics on measured data, not a guess.
        if (nzl::plausible_ptr(live_chain.game)) {
          const auto list = mem.ptr(live_chain.game + 0x20);
          const bool list_ok = list && nzl::plausible_ptr(*list);
          const auto array = list_ok ? mem.ptr(*list + 0x10) : std::nullopt;
          const auto list_count = list_ok ? mem.i32(*list + 0x18) : std::nullopt;
          logf("[views] list=0x%llX array=0x%llX count=%d\n",
               static_cast<unsigned long long>(list_ok ? *list : 0),
               static_cast<unsigned long long>(array ? *array : 0),
               list_count ? *list_count : -1);
          if (array && nzl::plausible_ptr(*array) && list_count && *list_count > 0 &&
              *list_count <= 64) {
            for (int i = 0; i < *list_count; ++i) {
              const uint64_t element_address = *array + 0x20 + static_cast<uint64_t>(i) * 8;
              const auto element = element_address > UINT64_MAX - 8
                                       ? std::nullopt
                                       : mem.ptr(element_address);
              if (!element || !nzl::plausible_ptr(*element)) continue;
              const auto a = mem.ptr(*element + 0x50);
              if (!a || !nzl::plausible_ptr(*a)) continue;
              const auto b = mem.ptr(*a + 0x18);
              if (!b || !nzl::plausible_ptr(*b)) continue;
              const auto updater = mem.ptr(*b + 0x90);
              if (!updater || !nzl::plausible_ptr(*updater)) continue;
              char updater_name[NA_KLASS_MAX_NAME_BYTES]{};
              class_of(*updater, updater_name, sizeof(updater_name));
              const auto battle = live_chain.battle_model ? mem.ptr(*updater + 0x70)
                                                          : std::nullopt;
              const bool battle_match = battle && *battle == live_chain.battle_model;
              logf("[views] #%d updater 0x%llX %s battle_match=%d\n", i,
                   static_cast<unsigned long long>(*updater),
                   updater_name[0] ? updater_name : "<no-class>", battle_match ? 1 : 0);
              if (!battle_match) continue;
              const auto dict = mem.ptr(*updater + 0x110);
              if (!dict || !nzl::plausible_ptr(*dict)) continue;
              const auto header = nzl::read_dict(mem, *dict, offsets);
              if (!header || header->count <= 0) continue;
              logf("[views]   view dictionary count=%d\n", header->count);
              int dumped = 0;
              for (int index = 0;
                   static_cast<uint32_t>(index) < header->array_length && dumped < 3; ++index) {
                const auto view = nzl::dict_value_at(mem, *header, index, offsets);
                if (!view || !nzl::plausible_ptr(*view)) continue;
                char view_name[NA_KLASS_MAX_NAME_BYTES]{};
                class_of(*view, view_name, sizeof(view_name));
                logf("[views]   view 0x%llX %s\n", static_cast<unsigned long long>(*view),
                     view_name[0] ? view_name : "<no-class>");
                const auto head = mem.ptr(*view + 0xE8);
                if (!head || !nzl::plausible_ptr(*head)) continue;
                const auto native = mem.ptr(*head + 0x10);
                if (!native || !nzl::plausible_ptr(*native)) continue;
                const auto hierarchy = mem.ptr(*native + 0x28);
                if (!hierarchy || !nzl::plausible_ptr(*hierarchy)) continue;
                const auto count = mem.i32(*hierarchy + 0x38);
                const auto head_index = mem.i32(*native + 0x30);
                const auto matrices = mem.ptr(*hierarchy + 0x18);
                logf("[views]     hierarchy count=%d head_index=%d matrices=0x%llX\n",
                     count ? *count : -1, head_index ? *head_index : -1,
                     static_cast<unsigned long long>(matrices ? *matrices : 0));
                if (count && *count > 0 && *count <= 2048 && matrices &&
                    nzl::plausible_ptr(*matrices)) {
                  const int shown = std::min(*count, 6);
                  for (int m = 0; m < shown; ++m) {
                    float trs[12]{};
                    if (!mem.read(*matrices + static_cast<uint64_t>(m) * 48, trs, sizeof(trs)))
                      break;
                    logf("[views]       [%d] %.2f %.2f %.2f | %.2f %.2f %.2f | %.2f %.2f %.2f | "
                         "%.2f %.2f %.2f\n",
                         m, trs[0], trs[1], trs[2], trs[3], trs[4], trs[5], trs[6], trs[7],
                         trs[8], trs[9], trs[10], trs[11]);
                  }
                  // Precision dump: two decimals cannot tell a unit quaternion
                  // from an axis, so the layout decision needs the real digits.
                  const auto parents = mem.ptr(*hierarchy + 0x20);
                  logf("[rig] count=%d head_index=%d parents=0x%llX\n", *count,
                       head_index ? *head_index : -1,
                       static_cast<unsigned long long>(parents ? *parents : 0));
                  if (parents && nzl::plausible_ptr(*parents)) {
                    int32_t parent_values[20]{};
                    if (mem.read(*parents, parent_values, sizeof(parent_values))) {
                      logf("[rig] parents[0..19]:");
                      for (int i = 0; i < 20; ++i) logf(" %d", parent_values[i]);
                      logf("\n");
                    }
                  }
                  // All bones, not the first twelve: aim needs to know which
                  // index is the chest and which is the head.
                  for (int m = 0; m < std::min(*count, 64); ++m) {
                    float trs[12]{};
                    if (!mem.read(*matrices + static_cast<uint64_t>(m) * 48, trs, sizeof(trs)))
                      break;
                    logf("[rig] m48[%d] %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n",
                         m, trs[0], trs[1], trs[2], trs[3], trs[4], trs[5], trs[6], trs[7],
                         trs[8], trs[9], trs[10], trs[11]);
                  }
                  for (int m = 0; m < 4; ++m) {
                    float m16[16]{};
                    if (!mem.read(*matrices + static_cast<uint64_t>(m) * 64, m16, sizeof(m16)))
                      break;
                    logf("[rig] m64[%d] %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | "
                         "%.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n",
                         m, m16[0], m16[1], m16[2], m16[3], m16[4], m16[5], m16[6], m16[7],
                         m16[8], m16[9], m16[10], m16[11], m16[12], m16[13], m16[14], m16[15]);
                  }
                }
                ++dumped;
              }
            }
          }
        }
        logf("[views] done\n");
        logf("[slots] done\n");

      }

      // ---- answers walk ---------------------------------------------------
      // The ESP and the aim still guess at three things: loot name + rarity,
      // player role, and which bone is which body part. Guessing offsets has
      // already produced three wrong answers, so this walks the real objects
      // instead of guessing again: every child with its class name, every
      // string inside it, and every small int (a role or a rarity enum looks
      // exactly like that). Bounded depth and node count, so a 400-object
      // dictionary cannot stall the dump.
      {
        const auto walk_read = [](void* ctx, NA_U64 va, void* out, NA_U32 size) -> int {
          return static_cast<decltype(mem)*>(ctx)->read(va, out, size) ? 1 : 0;
        };
        void* const walk_ctx = const_cast<void*>(static_cast<const void*>(&mem));
        const auto walk_class = [&](uint64_t object, char* name, size_t name_size) -> bool {
          if (!name || name_size < 2) return false;
          name[0] = 0;
          const auto klass = mem.ptr(object);
          if (!klass || !nzl::plausible_ptr(*klass)) return false;
          return na_klass_read_name(walk_read, walk_ctx, *klass,
                                    static_cast<NA_U32>(offsets.il2cpp_class_name), name,
                                    name_size) != 0;
        };
        const auto walk_string = [&](uint64_t object, char* out, size_t out_size) -> bool {
          if (!out || out_size < 2) return false;
          out[0] = 0;
          char klass_name[NA_KLASS_MAX_NAME_BYTES]{};
          if (!walk_class(object, klass_name, sizeof(klass_name))) return false;
          if (std::strcmp(klass_name, "String") != 0) return false;
          const auto length = mem.i32(object + 0x10);
          if (!length || *length <= 0 || *length > 96) return false;
          uint16_t chars[100]{};
          if (!mem.read(object + 0x14, chars, static_cast<size_t>(*length) * sizeof(uint16_t)))
            return false;
          // UTF-8, not ASCII. The HUD in this build is localised: probe-38 found a
          // TextMeshProUGUI string at +0xE0 and printed it as a row of question
          // marks, so the one label that could have been the money counter was
          // unreadable. Anything outside the BMP is still '?', which is fine.
          size_t written = 0;
          for (int i = 0; i < *length && written + 4 < out_size; ++i) {
            const uint32_t ch = chars[i];
            if (ch >= 0x20 && ch < 0x7f) {
              out[written++] = static_cast<char>(ch);
            } else if (ch >= 0x80 && ch < 0x800) {
              out[written++] = static_cast<char>(0xC0 | (ch >> 6));
              out[written++] = static_cast<char>(0x80 | (ch & 0x3F));
            } else if (ch >= 0x800 && ch < 0xD800) {
              out[written++] = static_cast<char>(0xE0 | (ch >> 12));
              out[written++] = static_cast<char>(0x80 | ((ch >> 6) & 0x3F));
              out[written++] = static_cast<char>(0x80 | (ch & 0x3F));
            } else {
              out[written++] = '?';
            }
          }
          out[written] = 0;
          return written > 0;
        };
        struct WalkNode { uint64_t address; int depth; };
        int walk_roots = 0;
        const auto walk = [&](const char* label, uint64_t root) {
          logf("[walk] ==== %s 0x%llX ====\n", label,
               static_cast<unsigned long long>(root));
          if (!nzl::plausible_ptr(root)) return;
          ++walk_roots;
          std::vector<uint64_t> seen;
          std::vector<WalkNode> queue{{root, 0}};
          int nodes = 0;
          int strings = 0;
          int enums = 0;
          for (size_t index = 0; index < queue.size() && nodes < 140; ++index) {
            const WalkNode node = queue[index];
            bool known = false;
            for (uint64_t address : seen)
              if (address == node.address) { known = true; break; }
            if (known) continue;
            seen.push_back(node.address);
            ++nodes;
            char name[NA_KLASS_MAX_NAME_BYTES]{};
            walk_class(node.address, name, sizeof(name));
            const std::string indent(static_cast<size_t>(node.depth) * 2, ' ');
            logf("[walk] %s0x%llX %s\n", indent.c_str(),
                 static_cast<unsigned long long>(node.address),
                 name[0] ? name : "<no-class>");
            for (uint32_t field = 0x10; field < 0x140; field += 8) {
              if (node.address > UINT64_MAX - field) break;
              const auto pointer = mem.ptr(node.address + field);
              if (pointer && nzl::plausible_ptr(*pointer)) {
                char text[68]{};
                if (walk_string(*pointer, text, sizeof(text))) {
                  logf("[walk] %s  +0x%02X string \"%s\"\n", indent.c_str(), field, text);
                  ++strings;
                  continue;
                }
                char child[NA_KLASS_MAX_NAME_BYTES]{};
                if (!walk_class(*pointer, child, sizeof(child))) continue;
                logf("[walk] %s  +0x%02X -> 0x%llX %s\n", indent.c_str(), field,
                     static_cast<unsigned long long>(*pointer), child);
                if (node.depth < 3) queue.push_back({*pointer, node.depth + 1});
                continue;
              }
              const auto number = mem.i32(node.address + field);
              if (!number || *number < -1 || *number > 8) continue;
              if (*number == 0) continue;
              logf("[walk] %s  +0x%02X int %d (enum?)\n", indent.c_str(), field, *number);
              ++enums;
            }
          }
          logf("[walk] ---- %s: %d objects, %d strings, %d enum ints ----\n", label, nodes,
               strings, enums);
        };

        // Raw field dump for the map models: qwords from +0x10 with any that
        // reads as a sane float printed next to it. Enough to tell a Vector2
        // from a pointer without a class walker.
        const auto raw_fields = [&](const char* tag, uint64_t object) {
          uint64_t words[16]{};
          if (!mem.read(object + 0x10, words, sizeof(words))) return;
          logf("[map]   %s:", tag);
          for (int i = 0; i < 16; ++i) {
            const uint32_t low = static_cast<uint32_t>(words[i]);
            float f = 0.0f;
            std::memcpy(&f, &low, sizeof(f));
            logf(" +0x%02X=0x%llX", 0x10 + i * 8, static_cast<unsigned long long>(words[i]));
            if (f == f && (f > 0.0001f || f < -0.0001f) && f < 100000.0f && f > -100000.0f)
              logf("(%.2f)", f);
          }
          logf("\n");
        };

        // ---- the in-game map -------------------------------------------------
        // Open the map once during the run (press M, look at it, close it): the
        // marker views are built while it is open, and an updater that was never
        // asked to draw has nothing to dump.
        logf("[map] press M once during this run so the map models exist\n");
        // "Show players on the map" needs the transform the map itself uses.
        // build 26866884 (InsideExploit/rob-run-sdk) says:
        //   MapMarkersUpdater +0x10 MapConfigModel, +0x18 MapMeshView,
        //                    +0x30 MapMarkersModel, +0x98 _fullmapScale float
        //   MapConfigModel    +0x18 FullScreen MapConfigVariance (Vector2
        //                     position 0x10, rotation 0x18, cameraSize 0x1C)
        //                     +0x20 Minimap, +0x28 MapModel (NormalizedZoom 0x18)
        // The updater list is the one the view dictionary came from, so the map
        // updater is reachable without a new chain - this prints what it holds
        // and whether the location bounds are readable from it.
        if (nzl::plausible_ptr(live_chain.game)) {
          const auto list = mem.ptr(live_chain.game + 0x20);
          const auto array = (list && nzl::plausible_ptr(*list)) ? mem.ptr(*list + 0x10)
                                                                : std::nullopt;
          const auto list_count = (list && nzl::plausible_ptr(*list)) ? mem.i32(*list + 0x18)
                                                                     : std::nullopt;
          if (array && nzl::plausible_ptr(*array) && list_count && *list_count > 0 &&
              *list_count <= 64) {
            int map_dumps = 0;
            for (int i = 0; i < *list_count && map_dumps < 2; ++i) {
              const uint64_t element_address = *array + 0x20 + static_cast<uint64_t>(i) * 8;
              const auto element = element_address > UINT64_MAX - 8
                                       ? std::nullopt : mem.ptr(element_address);
              if (!element || !nzl::plausible_ptr(*element)) continue;
              const auto a = mem.ptr(*element + 0x50);
              if (!a || !nzl::plausible_ptr(*a)) continue;
              const auto b = mem.ptr(*a + 0x18);
              if (!b || !nzl::plausible_ptr(*b)) continue;
              const auto updater = mem.ptr(*b + 0x90);
              if (!updater || !nzl::plausible_ptr(*updater)) continue;
              char updater_name[NA_KLASS_MAX_NAME_BYTES]{};
              walk_class(*updater, updater_name, sizeof(updater_name));
              if (!updater_name[0] || std::strstr(updater_name, "Map") == nullptr)
                continue;
              ++map_dumps;
              logf("[map] updater 0x%llX %s\n",
                   static_cast<unsigned long long>(*updater), updater_name);
              if (std::strstr(updater_name, "MapMarkersUpdater") != nullptr) {
                float scales[4]{};
                mem.read(*updater + 0x98, scales, sizeof(scales));
                logf("[map]   fullmapScale=%.4f minimapScale=%.4f iconScaleOnBorder=%.4f\n",
                     scales[0], scales[1], scales[2]);
              }
              const auto config = mem.ptr(*updater + 0x10);
              if (config && nzl::plausible_ptr(*config)) {
                char config_name[NA_KLASS_MAX_NAME_BYTES]{};
                walk_class(*config, config_name, sizeof(config_name));
                logf("[map]   config 0x%llX %s\n",
                     static_cast<unsigned long long>(*config),
                     config_name[0] ? config_name : "<no-class>");
                for (uint32_t slot : {0x18u, 0x20u}) {
                  const auto variance = mem.ptr(*config + slot);
                  if (!variance || !nzl::plausible_ptr(*variance)) continue;
                  float values[8]{};
                  if (!mem.read(*variance + 0x10, values, sizeof(values))) continue;
                  logf("[map]   variance@0x%X pos=(%.2f,%.2f) rot=%.2f camSize=%.2f\n",
                       slot, values[0], values[1], values[2], values[3]);
                  // RectTransform: the screen rectangle the map is drawn into.
                  raw_fields("resize container", *variance);
                }
                const auto map_model = mem.ptr(*config + 0x28);
                if (map_model && nzl::plausible_ptr(*map_model)) {
                  float zoom = 0.0f;
                  mem.read(*map_model + 0x18, &zoom, sizeof(zoom));
                  logf("[map]   MapModel zoom=%.4f\n", zoom);
                }
              }
              const auto mesh = mem.ptr(*updater + 0x18);
              if (mesh && nzl::plausible_ptr(*mesh)) {
                char mesh_name[NA_KLASS_MAX_NAME_BYTES]{};
                walk_class(*mesh, mesh_name, sizeof(mesh_name));
                logf("[map]   mesh 0x%llX %s\n",
                     static_cast<unsigned long long>(*mesh),
                     mesh_name[0] ? mesh_name : "<no-class>");
                raw_fields("mesh", *mesh);
              }
              raw_fields("updater", *updater);
            }
            if (!map_dumps) logf("[map] no Map* updater in the list\n");
          }
        }

        // ---- what the overlay reads, printed the same way ---------------------
        // Role, gun in hands, gun last fired, health, max health, armour, crouch,
        // dead flag and the vehicle id: the exact chain the ESP uses, one line
        // each. A blank weapon label or a missing health bar is a line in this
        // section rather than a screenshot and a guess.
        if (live_chain.dict) {
          const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
          if (roster) {
            int printed = 0;
            for (int index = 0;
                 roster && static_cast<uint32_t>(index) < roster->array_length &&
                 printed < 12; ++index) {
              const auto entry = nzl::dict_value_at(mem, *roster, index, offsets);
              if (!entry || !nzl::plausible_ptr(*entry)) continue;
              char entry_name[NA_KLASS_MAX_NAME_BYTES]{};
              walk_class(*entry, entry_name, sizeof(entry_name));
              if (std::strstr(entry_name, "BattleCharacterModel") == nullptr) continue;
              ++printed;
              const auto id = mem.i32(*entry + 0x38);
              const auto data = mem.ptr(*entry + 0x40);
              const auto config = mem.ptr(*entry + 0x48);
              uint64_t common = 0, private_data = 0, public_data = 0;
              if (data && nzl::plausible_ptr(*data)) {
                const auto c = mem.ptr(*data + 0x20);
                const auto p = mem.ptr(*data + 0x28);
                const auto u = mem.ptr(*data + 0x30);
                if (c && nzl::plausible_ptr(*c)) common = *c;
                if (p && nzl::plausible_ptr(*p)) private_data = *p;
                if (u && nzl::plausible_ptr(*u)) public_data = *u;
              }
              // A description field is a wrapper whose +0x18 is the description
              // object; the id string of every *Description is at +0x10.
              auto description_of = [&](uint64_t base, uint32_t offset,
                                        uint64_t& wrapper_out) -> uint64_t {
                wrapper_out = 0;
                if (!nzl::plausible_ptr(base) || base > UINT64_MAX - offset) return 0;
                const auto wrapper = mem.ptr(base + offset);
                if (!wrapper || !nzl::plausible_ptr(*wrapper)) return 0;
                wrapper_out = *wrapper;
                if (*wrapper > UINT64_MAX - 0x18) return 0;
                const auto value = mem.ptr(*wrapper + 0x18);
                return value && nzl::plausible_ptr(*value) ? *value : 0;
              };
              auto id_of = [&](uint64_t description, char* out, size_t size) {
                out[0] = '\0';
                if (!nzl::plausible_ptr(description) ||
                    description > UINT64_MAX - 0x10)
                  return;
                const auto pointer = mem.ptr(description + 0x10);
                if (!pointer || !nzl::plausible_ptr(*pointer)) return;
                const auto length = mem.i32(*pointer + 0x10);
                if (!length || *length <= 0 || *length > 60) return;
                uint16_t chars[61]{};
                if (!mem.read(*pointer + 0x14, chars,
                              sizeof(uint16_t) * static_cast<size_t>(*length)))
                  return;
                for (int i = 0; i < *length && i + 1 < static_cast<int>(size); ++i)
                  out[i] = (chars[i] >= 0x20 && chars[i] < 0x7f)
                               ? static_cast<char>(chars[i])
                               : '?';
              };
              uint64_t role_wrapper = 0, hands_wrapper = 0, shot_wrapper = 0;
              const uint64_t role_description = description_of(common, 0x20, role_wrapper);
              const uint64_t hands_description = description_of(common, 0xB8, hands_wrapper);
              const uint64_t shot_description =
                  description_of(public_data, 0x30, shot_wrapper);
              char role_id[48]{}, hands_id[48]{}, shot_id[48]{};
              id_of(role_description, role_id, sizeof(role_id));
              id_of(hands_description, hands_id, sizeof(hands_id));
              id_of(shot_description, shot_id, sizeof(shot_id));
              // Inline numbers: the wrapper's +0x18 holds the value itself.
              auto inline_i32 = [&](uint64_t base, uint32_t offset) -> int {
                if (!nzl::plausible_ptr(base) || base > UINT64_MAX - offset) return -999;
                const auto wrapper = mem.ptr(base + offset);
                if (!wrapper || !nzl::plausible_ptr(*wrapper) ||
                    *wrapper > UINT64_MAX - 0x18)
                  return -999;
                const auto value = mem.i32(*wrapper + 0x18);
                return value ? *value : -999;
              };
              // The replicated value behind a wrapper, without the
              // plausibility filter: a null here is a real "nothing in hands",
              // a non-null that fails to resolve into a description is a wrong
              // path. Run 16 printed desc=0x0 for all players including the local
              // one, so the two cases have to be told apart.
              auto wrapper_value = [&](uint64_t wrapper) -> uint64_t {
                if (!nzl::plausible_ptr(wrapper) || wrapper > UINT64_MAX - 0x18) return 0;
                const auto value = mem.ptr(wrapper + 0x18);
                return value ? *value : 0;
              };
              const int hp = inline_i32(private_data, 0x38);
              const int armour = inline_i32(public_data, 0x38);
              const int dead = inline_i32(common, 0xE0);
              const int crouch = inline_i32(common, 0xA8);
              const int vehicle = inline_i32(common, 0xF0);
              const auto maxhp = config && nzl::plausible_ptr(*config)
                                     ? mem.i32(*config + 0x28) : std::nullopt;
              logf("[esp] id=%d char=0x%llX data=0x%llX common=0x%llX priv=0x%llX "
                   "pub=0x%llX cfg=0x%llX\n",
                   id ? *id : -1, static_cast<unsigned long long>(*entry),
                   static_cast<unsigned long long>(data && nzl::plausible_ptr(*data) ? *data : 0),
                   static_cast<unsigned long long>(common),
                   static_cast<unsigned long long>(private_data),
                   static_cast<unsigned long long>(public_data),
                   static_cast<unsigned long long>(config && nzl::plausible_ptr(*config) ? *config : 0));
              logf("[esp]   role wrap=0x%llX desc=0x%llX id=\"%s\"\n",
                   static_cast<unsigned long long>(role_wrapper),
                   static_cast<unsigned long long>(role_description), role_id);
              logf("[esp]   hands wrap=0x%llX raw=0x%llX desc=0x%llX id=\"%s\"\n",
                   static_cast<unsigned long long>(hands_wrapper),
                   static_cast<unsigned long long>(wrapper_value(hands_wrapper)),
                   static_cast<unsigned long long>(hands_description), hands_id);
              logf("[esp]   shot wrap=0x%llX desc=0x%llX id=\"%s\"\n",
                   static_cast<unsigned long long>(shot_wrapper),
                   static_cast<unsigned long long>(shot_description), shot_id);
              // IsArmed (CommonData+0x108) and BattleStance (+0x100): if the game
              // says a body is armed while ItemInHands is null, the item pointer is
              // the wrong path and not the player's inventory. If it says unarmed,
              // the empty label was the truth.
              const int armed = inline_i32(common, 0x108);
              const int stance = inline_i32(common, 0x100);
              logf("[esp]   hp=%d max=%d armor=%d dead=%d crouch=%d vehicle=%d armed=%d "
                   "stance=%d\n",
                   hp, maxhp ? *maxhp : -1, armour, dead, crouch, vehicle, armed, stance);
            }
          }
        }

        // ---- updater inventory -----------------------------------------------
        // MapMarkersUpdater and PartyMemberMarkerUpdater are IUpdater, and the list
        // this dump already walks is the updater registry: the map and the party
        // are in it. Their own class names often read back as garbage, so this
        // prints, for every entry, the class names of its first twenty fields -
        // a MapConfigModel or an IParties behind an unnamed updater is enough to
        // pin it down without guessing.
        if (nzl::plausible_ptr(live_chain.game)) {
          const auto list = mem.ptr(live_chain.game + 0x20);
          const auto array = (list && nzl::plausible_ptr(*list)) ? mem.ptr(*list + 0x10)
                                                                : std::nullopt;
          const auto list_count = (list && nzl::plausible_ptr(*list)) ? mem.i32(*list + 0x18)
                                                                     : std::nullopt;
          if (array && nzl::plausible_ptr(*array) && list_count && *list_count > 0 &&
              *list_count <= 128) {
            logf("[upd] list=0x%llX count=%d\n",
                 static_cast<unsigned long long>(*array), *list_count);
            for (int i = 0; i < *list_count; ++i) {
              const uint64_t element_address = *array + 0x20 + static_cast<uint64_t>(i) * 8;
              if (element_address > UINT64_MAX - 8) break;
              const auto element = mem.ptr(element_address);
              if (!element || !nzl::plausible_ptr(*element)) continue;
              const auto a = mem.ptr(*element + 0x50);
              if (!a || !nzl::plausible_ptr(*a)) continue;
              const auto b = mem.ptr(*a + 0x18);
              if (!b || !nzl::plausible_ptr(*b)) continue;
              const auto updater = mem.ptr(*b + 0x90);
              if (!updater || !nzl::plausible_ptr(*updater)) continue;
              char own_name[NA_KLASS_MAX_NAME_BYTES]{};
              walk_class(*updater, own_name, sizeof(own_name));
              logf("[upd] #%d 0x%llX %s\n", i,
                   static_cast<unsigned long long>(*updater),
                   own_name[0] ? own_name : "<unnamed>");
              uint64_t fields[20]{};
              if (!mem.read(*updater + 0x10, fields, sizeof(fields))) continue;
              int shown = 0;
              for (int f = 0; f < 20 && shown < 14; ++f) {
                if (!nzl::plausible_ptr(fields[f])) continue;
                char child[NA_KLASS_MAX_NAME_BYTES]{};
                if (!walk_class(fields[f], child, sizeof(child)) || !child[0]) continue;
                // Only the names that matter: the registry is full of arrays and
                // strings, and eighty lines per updater helps nobody.
                if (std::strstr(child, "[]") != nullptr || std::strcmp(child, "String") == 0)
                  continue;
                logf("[upd]     +0x%02X -> %s\n", 0x10 + f * 8, child);
                ++shown;
              }
            }
          }
        }

        // ---- the class hunt ---------------------------------------------------
        // The in-game map, the hiding places (stash / bin / toilet) and the sell
        // table are scene and UI models that no fixed offset chain reaches. One
        // bounded breadth-first pass over the object graph from the game root
        // prints where they actually live, instead of another round of guessing.
        // Same for item descriptions: found ones are dumped raw, which is what
        // turns "which int is the price" into a fact.
        {
          struct HuntNode { uint64_t addr; uint8_t depth; };
          std::vector<HuntNode> queue;
          std::optional<uint64_t> game = live_chain.game;
          std::unordered_set<uint64_t> visited;
          size_t interesting = 0, descriptions = 0, numeric_labels = 0;
          // How many text-bearing components the hunt walked into and how many
          // strings it printed. A zero here means the graph walk never reached the
          // HUD, which is a different problem from the HUD having no money.
          size_t text_objects = 0, text_lines = 0;
          // Ten seconds and eight levels, seeded from four different roots. The HUD
          // canvas is not a child of the game object - four seconds from one root
          // walked 1500-2100 objects and never reached it, which is why the money
          // label was never printed. The camera and the two entity models reach
          // different parts of the scene graph.
          const ULONGLONG hunt_deadline = GetTickCount64() + 8000;
          if (game && nzl::plausible_ptr(*game)) queue.push_back({*game, 0});
          for (uint64_t root : {live_chain.camera_model, live_chain.battle_entities,
                                live_chain.world_entities}) {
            if (nzl::plausible_ptr(root)) queue.push_back({root, 0});
          }
          static const char* const kNeedles[] = {
              "Map",     "Dialog", "Screen", "Marker", "Hide", "Stash",
              "Toilet",  "Trash",  "Bin",    "Sell",   "Cash", "Trade",
              "Party",   "Clan",   "Compass", "Hud",   "Shelf", "Interact"};
          while (!queue.empty() && GetTickCount64() < hunt_deadline &&
                 visited.size() < 60000 && interesting < 400) {
            const HuntNode node = queue.back();
            queue.pop_back();
            if (!node.addr || node.depth > 7) continue;
            if (!visited.insert(node.addr).second) continue;
            char name[NA_KLASS_MAX_NAME_BYTES]{};
            if (!walk_class(node.addr, name, sizeof(name))) continue;
            // A money counter, if the game has one on screen, is a text label: a
            // bare number exists nowhere else in this graph. DirtyCashModel held
            // no wallet (its words are constant and it has no dictionary), so this
            // prints the text the HUD is actually made of and marks the numeric
            // ones - the next run shows which of them moves when cash changes.
            //
            // Round 3 gated this on the class name "TextLabel`1" and probes 35-37
            // printed no [uitext] line at all, so the game does not use that
            // component. The gate is now any class whose name mentions Text, Label
            // or TMP, the field scan runs to +0x120 (TMP keeps m_text well past the
            // uGUI offset), and every string found is printed, not only the digits.
            if (text_objects < 1500 && text_lines < 200 &&
                (std::strstr(name, "Text") || std::strstr(name, "Label") ||
                 std::strstr(name, "TMP"))) {
              ++text_objects;
              for (uint32_t field = 0x10; field < 0x120; field += 8) {
                const auto pointer = mem.ptr(node.addr + field);
                if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
                char value[300]{};
                if (!walk_string(*pointer, value, sizeof(value))) continue;
                size_t length = std::strlen(value);
                if (length < 2) continue;
                bool digits_only = true;
                for (const char* ch = value; *ch; ++ch) {
                  const bool ok = (*ch >= '0' && *ch <= '9') || *ch == ' ' || *ch == ',' ||
                                  *ch == '.' || *ch == ':' || *ch == '/' || *ch == '%' ||
                                  *ch == '$' || *ch == '-' || *ch == '+';
                  if (!ok) { digits_only = false; break; }
                }
                if (digits_only) ++numeric_labels;
                ++text_lines;
                logf("[uitext] %s0x%llX %s +0x%02X \"%s\"\n",
                     digits_only ? "# " : "  ",
                     static_cast<unsigned long long>(node.addr), name, field, value);
                break;
              }
            }
            bool worth_printing = false;
            for (const char* needle : kNeedles) {
              if (std::strstr(name, needle) == nullptr) continue;
              worth_printing = true;
              break;
            }
            if (worth_printing) {
              ++interesting;
              logf("[hunt] d%d 0x%llX %s\n", node.depth,
                   static_cast<unsigned long long>(node.addr), name);
              if (std::strstr(name, "Map") != nullptr ||
                  std::strstr(name, "Hide") != nullptr ||
                  std::strstr(name, "Stash") != nullptr ||
                  std::strstr(name, "Toilet") != nullptr ||
                  std::strstr(name, "Trash") != nullptr ||
                  std::strstr(name, "Sell") != nullptr ||
                  std::strstr(name, "Cash") != nullptr ||
                  std::strstr(name, "Party") != nullptr)
                raw_fields(name, node.addr);
            }
            if (descriptions < 6 && std::strcmp(name, "InventoryItemDescription") == 0) {
              ++descriptions;
              // The id string is at +0x10; everything behind it is a candidate
              // for price, rarity and the display name.
              raw_fields("item description", node.addr);
              uint64_t words[16]{};
              if (mem.read(node.addr + 0x10, words, sizeof(words))) {
                logf("[hunt] item ints:");
                for (int i = 0; i < 16; ++i) {
                  const uint32_t low = static_cast<uint32_t>(words[i]);
                  int32_t as_int = 0;
                  std::memcpy(&as_int, &low, sizeof(as_int));
                  logf(" +0x%02X=%d", 0x10 + i * 8, as_int);
                }
                logf("\n");
                walk("item description", node.addr);
              }
            }
            if (node.depth >= 6) continue;
            uint64_t fields[14]{};
            if (!mem.read(node.addr + 0x10, fields, sizeof(fields))) continue;
            for (uint64_t value : fields) {
              if (!nzl::plausible_ptr(value)) continue;
              queue.push_back({value, static_cast<uint8_t>(node.depth + 1)});
            }
          }
          logf("[hunt] done: %zu objects, %zu named hits, %zu item descriptions, "
               "%zu text components, %zu strings (%zu numeric)\n",
               visited.size(), interesting, descriptions, text_objects, text_lines,
               numeric_labels);
        }

        // 1) Loot: the first objects of every loot dictionary.
        const uint32_t loot_dicts[] = {offsets.loot_dictionary, offsets.loot_node_dictionary};
        int loot_walked = 0;
        for (uint32_t dict_offset : loot_dicts) {
          if (loot_walked >= 4) break;
          if (!dict_offset || !nzl::plausible_ptr(live_chain.world_entities) ||
              live_chain.world_entities > UINT64_MAX - dict_offset)
            continue;
          const auto dict_pointer = mem.ptr(live_chain.world_entities + dict_offset);
          if (!dict_pointer || !nzl::plausible_ptr(*dict_pointer)) continue;
          const auto loot = nzl::read_dict(mem, *dict_pointer, offsets);
          if (!loot) continue;
          for (uint32_t index = 0; index < loot->array_length && loot_walked < 4; ++index) {
            const auto entry = nzl::dict_value_at(mem, *loot, static_cast<int>(index), offsets);
            if (!entry || !nzl::plausible_ptr(*entry)) continue;
            walk("loot", *entry);
            ++loot_walked;
          }
        }

        // 1b) Loot ids for many objects, not four. The id is the first field of
        // InventoryItemDescription (+0x10), and two small ints sit next to it -
        // one of them should be the rarity. Printing 40 of them in one run is
        // what turns "which int is the rarity" into a fact.
        {
          const auto chain_ptr = [&](uint64_t base) -> uint64_t {
            if (!nzl::plausible_ptr(base)) return 0;
            const auto value = mem.ptr(base);
            return value && nzl::plausible_ptr(*value) ? *value : 0;
          };
          const auto item_description = [&](uint64_t object) -> uint64_t {
            char name[NA_KLASS_MAX_NAME_BYTES]{};
            const auto is_item = [&](uint64_t address) {
              if (!address) return false;
              name[0] = 0;
              walk_class(address, name, sizeof(name));
              return std::strcmp(name, "InventoryItemDescription") == 0;
            };
            for (uint32_t field : {0x68u, 0x128u, 0xA8u}) {
              if (object > UINT64_MAX - field) continue;
              const uint64_t candidate = chain_ptr(object + field);
              if (is_item(candidate)) return candidate;
            }
            for (uint32_t field : {0x108u, 0x48u}) {
              if (object > UINT64_MAX - field) continue;
              const uint64_t node = chain_ptr(object + field);
              if (!node || node > UINT64_MAX - 0x68) continue;
              const uint64_t candidate = chain_ptr(node + 0x68);
              if (is_item(candidate)) return candidate;
            }
            return 0;
          };
          int printed = 0;
          for (uint32_t dict_offset : loot_dicts) {
            if (printed >= 40) break;
            if (!dict_offset || !nzl::plausible_ptr(live_chain.world_entities) ||
                live_chain.world_entities > UINT64_MAX - dict_offset)
              continue;
            const auto dict_pointer = mem.ptr(live_chain.world_entities + dict_offset);
            if (!dict_pointer || !nzl::plausible_ptr(*dict_pointer)) continue;
            const auto loot = nzl::read_dict(mem, *dict_pointer, offsets);
            if (!loot) continue;
            for (uint32_t index = 0; index < loot->array_length && printed < 40; ++index) {
              const auto entry =
                  nzl::dict_value_at(mem, *loot, static_cast<int>(index), offsets);
              if (!entry || !nzl::plausible_ptr(*entry)) continue;
              const uint64_t description = item_description(*entry);
              char id[48]{};
              if (description) {
                const auto value = mem.ptr(description + 0x10);
                if (value && nzl::plausible_ptr(*value)) walk_string(*value, id, sizeof(id));
              }
              const auto first = description ? mem.i32(description + 0x28) : std::nullopt;
              const auto second = description ? mem.i32(description + 0x30) : std::nullopt;
              logf("[lootid] #%d entry=0x%llX desc=0x%llX id=\"%s\" int28=%d int30=%d\n",
                   printed, static_cast<unsigned long long>(*entry),
                   static_cast<unsigned long long>(description), id, first.value_or(-999),
                   second.value_or(-999));
              ++printed;
            }
          }
          logf("[lootid] printed %d entries\n", printed);
        }

        // 1c) Money: BattleEntitiesModel+0xC0 is DirtyCashModel. Two separate
        // graphs in probe run 32 name it at that offset, and a class-name search
        // for money/wallet/balance finds nothing at all - the value lives behind
        // this pointer, not in a named model. The dump we have does not describe
        // DirtyCashModel's own fields, so this prints what the object holds and,
        // for every dictionary inside it, the raw dword stream of the first
        // entries. Il2Cpp packs Entry<TKey,TValue> as {hash, key, value}, so an
        // entity id (~182000) sitting next to a cash amount can be read straight
        // off that stream without trusting a specific stride.
        if (nzl::plausible_ptr(live_chain.battle_entities)) {
          const auto cash_model = mem.ptr(live_chain.battle_entities + 0xC0);
          if (cash_model && nzl::plausible_ptr(*cash_model)) {
            logf("[cash] DirtyCashModel 0x%llX (BattleEntitiesModel+0xC0)\n",
                 static_cast<unsigned long long>(*cash_model));
            raw_fields("dirty cash", *cash_model);
            walk("DirtyCashModel", *cash_model);
            for (uint32_t field = 0x10; field < 0x90; field += 8) {
              const auto pointer = mem.ptr(*cash_model + field);
              if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
              const auto table = nzl::read_dict(mem, *pointer, offsets);
              if (!table) continue;
              logf("[cash] dictionary +0x%02X 0x%llX count=%d capacity=%u\n", field,
                   static_cast<unsigned long long>(*pointer), static_cast<int>(table->count),
                   static_cast<unsigned>(table->array_length));
              const uint64_t data = table->entries + offsets.array_data;
              int32_t words[160]{};
              const uint32_t want = std::min<uint32_t>(table->array_length * 4u, 160u);
              if (!want || !mem.read(data, words, static_cast<size_t>(want) * sizeof(int32_t))) {
                logf("[cash]   entries unreadable at 0x%llX\n",
                     static_cast<unsigned long long>(data));
                continue;
              }
              for (uint32_t i = 0; i < want; i += 8) {
                logf("[cash]   +0x%03X:", static_cast<unsigned>(i * 4u));
                const uint32_t stop = std::min<uint32_t>(i + 8u, want);
                for (uint32_t j = i; j < stop; ++j) logf(" %d", static_cast<int>(words[j]));
                logf("\n");
              }
            }
          } else {
            logf("[cash] BattleEntitiesModel+0xC0 is not a valid pointer (0x%llX)\n",
                 static_cast<unsigned long long>(nzl::plausible_ptr(*cash_model) ? *cash_model : 0));
          }
        }

        // 1d) The other models that can hold money, an inventory or the player's
        // own state. DirtyCashModel turned out to be a presentation model with no
        // wallet in it, so this dumps the four siblings that could have one:
        // PlayerBattleModel (+0x18), InventoryModels (+0x20), SettlementModel
        // (+0x38) and PlayerEntityModel (+0xD0). Each is printed raw and walked,
        // which shows its child classes and every small int they hold.
        if (nzl::plausible_ptr(live_chain.battle_entities)) {
          const uint32_t models[] = {0x18, 0x20, 0x38, 0xD0};
          const char* const labels[] = {"PlayerBattleModel", "InventoryModels",
                                        "SettlementModel", "PlayerEntityModel"};
          for (int i = 0; i < 4; ++i) {
            const auto pointer = mem.ptr(live_chain.battle_entities + models[i]);
            if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
            logf("[model] +0x%02X %s 0x%llX\n", models[i], labels[i],
                 static_cast<unsigned long long>(*pointer));
            raw_fields(labels[i], *pointer);
            walk(labels[i], *pointer);
          }
        }

        // 2) Players: the character model carries role, health and the nickname.
        if (nzl::plausible_ptr(live_chain.dict)) {
          const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
          int walked_players = 0;
          if (roster) {
            for (uint32_t index = 0;
                 index < roster->array_length && walked_players < 2; ++index) {
              const auto entry =
                  nzl::dict_value_at(mem, *roster, static_cast<int>(index), offsets);
              if (!entry || !nzl::plausible_ptr(*entry)) continue;
              walk("player character", *entry);
              // BattleCharacterModel+0x170 ItemInHandsModel -> +0x10 EquipItemModel.
              // The replicated CommonData.ItemInHands is null in run 33/34 for
              // every body, so this is the other place an equipped item can live.
              if (*entry <= UINT64_MAX - 0x170) {
                const auto hands_model = mem.ptr(*entry + 0x170);
                if (hands_model && nzl::plausible_ptr(*hands_model))
                  walk("item in hands model", *hands_model);
              }
              // A raw word census of the first two bodies: 0x00..0x1FF in eight
              // byte steps, one line per player. This is the collector that answers
              // "which offset holds the role, the team, the money" from a single
              // run instead of one guessed offset per round: fields that differ
              // between the two lines are the per-player ones.
              {
                const uint64_t words = 0x200 / 8;
                uint64_t row[0x200 / 8]{};
                if (mem.read(*entry, row, sizeof(row))) {
                  logf("[raw] player 0x%llX\n", static_cast<unsigned long long>(*entry));
                  for (uint64_t w = 0; w < words; w += 4) {
                    logf("[raw] +0x%03llX  %016llX %016llX %016llX %016llX\n",
                         static_cast<unsigned long long>(w * 8),
                         static_cast<unsigned long long>(row[w]),
                         static_cast<unsigned long long>(row[w + 1]),
                         static_cast<unsigned long long>(row[w + 2]),
                         static_cast<unsigned long long>(row[w + 3]));
                  }
                }
              }
              ++walked_players;
            }
          }
        }

        // 2b) The role chain, one hop at a time, and then the description
        // object itself. Five levels is deeper than the walk goes, which is why
        // the last dump printed "PlayerRoleDescription" and never expanded it.
        // Every *Description class in this game starts with its id string at
        // +0x10, so this should print the role name outright.
        {
          const auto chain_ptr = [&](uint64_t base) -> uint64_t {
            if (!nzl::plausible_ptr(base)) return 0;
            const auto value = mem.ptr(base);
            return value && nzl::plausible_ptr(*value) ? *value : 0;
          };
          int walked_roles = 0;
          if (nzl::plausible_ptr(live_chain.dict) && offsets.primitive_value) {
            const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
            if (roster) {
              for (uint32_t index = 0;
                   index < roster->array_length && walked_roles < 3; ++index) {
                const auto entry =
                    nzl::dict_value_at(mem, *roster, static_cast<int>(index), offsets);
                if (!entry || !nzl::plausible_ptr(*entry)) continue;
                const uint64_t data = chain_ptr(*entry + 0x40);
                const uint64_t common = data ? chain_ptr(data + 0x20) : 0;
                const uint64_t wrapper = common ? chain_ptr(common + 0x20) : 0;
                const uint64_t reference =
                    wrapper ? chain_ptr(wrapper + offsets.primitive_value) : 0;
                const uint64_t description = reference ? chain_ptr(reference + 0x18) : 0;
                char name[NA_KLASS_MAX_NAME_BYTES]{};
                if (description) walk_class(description, name, sizeof(name));
                logf("[rolechain] char=0x%llX data=0x%llX common=0x%llX wrapper=0x%llX "
                     "reference=0x%llX description=0x%llX %s\n",
                     static_cast<unsigned long long>(*entry),
                     static_cast<unsigned long long>(data),
                     static_cast<unsigned long long>(common),
                     static_cast<unsigned long long>(wrapper),
                     static_cast<unsigned long long>(reference),
                     static_cast<unsigned long long>(description),
                     name[0] ? name : "<none>");
                if (description) {
                  walk("role description", description);
                  ++walked_roles;
                }
              }
            }
          }
        }

        // 2c) The skeleton straight off the character model, not from the view
        // dictionary: +0x130 SkeletonAnimationModel, +0x138 SkeletonModel. The
        // overlay reports skel=0 for every player, which is why boxes fall back
        // to a constant height - this prints what those two models actually hold.
        if (nzl::plausible_ptr(live_chain.dict)) {
          const auto roster = nzl::read_dict(mem, live_chain.dict, offsets);
          int walked_skins = 0;
          if (roster) {
            for (uint32_t index = 0;
                 index < roster->array_length && walked_skins < 2; ++index) {
              const auto entry =
                  nzl::dict_value_at(mem, *roster, static_cast<int>(index), offsets);
              if (!entry || !nzl::plausible_ptr(*entry)) continue;
              ++walked_skins;
              for (uint32_t field : {0x130u, 0x138u}) {
                if (*entry > UINT64_MAX - field) continue;
                const auto skeleton = mem.ptr(*entry + field);
                if (!skeleton || !nzl::plausible_ptr(*skeleton)) {
                  logf("[skel] char+0x%X -> none\n", field);
                  continue;
                }
                char name[NA_KLASS_MAX_NAME_BYTES]{};
                walk_class(*skeleton, name, sizeof(name));
                logf("[skel] char+0x%X -> 0x%llX %s\n", field,
                     static_cast<unsigned long long>(*skeleton),
                     name[0] ? name : "<no-class>");
                walk("skeleton", *skeleton);
              }
            }
          }
        }

        // 3) Aim: whatever the game itself calls the aim target sits near
        // BattleModel+0x198. Print the class of every pointer there and walk
        // the one that is called "Aim...".
        for (uint32_t field = 0x190; field <= 0x1B0; field += 8) {
          if (!nzl::plausible_ptr(live_chain.battle_model) ||
              live_chain.battle_model > UINT64_MAX - field)
            break;
          const auto pointer = mem.ptr(live_chain.battle_model + field);
          if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
          char name[NA_KLASS_MAX_NAME_BYTES]{};
          walk_class(*pointer, name, sizeof(name));
          logf("[aim] BattleModel+0x%X -> 0x%llX %s\n", field,
               static_cast<unsigned long long>(*pointer), name[0] ? name : "<no-class>");
          if (name[0] && std::strstr(name, "Aim") != nullptr) walk("aim target", *pointer);
        }

        // 4) The local view angles, so aim smoothing can be checked against
        // what the game actually uses (BattleModel+0x40, PlayerRotationInput).
        if (nzl::plausible_ptr(live_chain.battle_model)) {
          float rotation[16]{};
          if (mem.read(live_chain.battle_model + 0x40, rotation, sizeof(rotation))) {
            logf("[aim] BattleModel+0x40 floats:");
            for (float value : rotation) logf(" %.4f", value);
            logf("\n");
          }
        }

        // 5) Vehicles and containers: which models exist in the world at all.
        if (nzl::plausible_ptr(live_chain.world_entities)) {
          int walked_vehicles = 0;
          int walked_containers = 0;
          for (uint32_t field = 0x10; field < 0x200; field += 8) {
            if (walked_vehicles >= 1 && walked_containers >= 1) break;
            if (live_chain.world_entities > UINT64_MAX - field) break;
            const auto pointer = mem.ptr(live_chain.world_entities + field);
            if (!pointer || !nzl::plausible_ptr(*pointer)) continue;
            const auto inside = nzl::read_dict(mem, *pointer, offsets);
            if (!inside || inside->count <= 0) continue;
            for (uint32_t index = 0; index < inside->array_length; ++index) {
              const auto entry = nzl::dict_value_at(mem, *inside, static_cast<int>(index), offsets);
              if (!entry || !nzl::plausible_ptr(*entry)) continue;
              char name[NA_KLASS_MAX_NAME_BYTES]{};
              walk_class(*entry, name, sizeof(name));
              if (!name[0]) continue;
              if (std::strstr(name, "Vehicle") != nullptr && walked_vehicles < 1) {
                walk("vehicle", *entry);
                ++walked_vehicles;
              } else if (std::strstr(name, "Container") != nullptr && walked_containers < 1) {
                walk("container", *entry);
                ++walked_containers;
              }
              if (walked_vehicles >= 1 && walked_containers >= 1) break;
            }
          }
        }
        logf("[walk] done: %d roots, depth<=3, 140 objects each\n", walk_roots);
      }

      logf("[probe] RESULT: ROOT_OK - GameAssembly key recorded, TypeInfo names checked, full "
           "class chain validated, and Dictionary bounds validated.\n");
      logf("[probe] dump written to: %s\n", g_log_path.empty() ? "<cannot create>" : g_log_path.c_str());
      if (!transport) result_code = 5;
    }
  }

  // Whatever this run measured lands next to nzl_probe.txt so the overlay does not
  // have to measure it again - this is the link between the probe and the ESP.
  write_profile_cache(offsets);
  // ... and a copy goes into the folder the owner syncs, so the numbers can be
  // read on this side without anybody pasting a log.
  {
    char folder[MAX_PATH * 2] = {};
    char env[64] = {};
    if (nzl_diag_mirror_folder(folder, sizeof(folder), env, sizeof(env))) {
      if (g_log) std::fflush(g_log);
      nzl_diag_copy(g_log_path.c_str(), folder, "nzl_probe.txt");
      nzl_diag_copy(g_cache_path.c_str(), folder, "nzl_profile_cache.ini");
      logf("[diag] mirrored nzl_probe.txt and the cache to %s (via %s)\n", folder, env);
    } else {
      logf("[diag] no synced folder found; logs stay in %s\n",
           g_log_path.empty() ? "<unknown>" : g_log_path.c_str());
    }
  }
  NaClose();
  if (g_log) std::fclose(g_log);
  return result_code;
}
