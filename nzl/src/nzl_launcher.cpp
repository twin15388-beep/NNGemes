// NZL one-file launcher.
//
// The previous single-file delivery was a .bat with the binaries embedded as
// base64 and a PowerShell one-liner to unpack them. It is fragile in exactly the
// way a batch file is fragile: cyrillic code pages, antivirus heuristics on a
// multi-megabyte .bat, cmd line length, and an extraction step that fails with a
// message nobody can act on.
//
// This is the same idea done natively. NZL-Package.ps1 appends an archive to this
// executable, so the shipped file is ONE .exe: it unpacks itself, refuses to run
// when memory integrity (HVCI) is on, warns when memory dumps are switched off,
// maps the driver if it is not already there, waits for the game and starts the
// overlay.
// Nothing is installed system-wide: the payload lands in %LOCALAPPDATA%\NZL-Studio
// and can be deleted at any time.
//
// The archive layout is deliberately trivial, because it has to be written by a
// PowerShell script and read by this file:
//
//   [entry] * N            entry = u32 name_len, name (UTF-8), u64 data_len, data
//   u64 payload_size       appended after the entries
//   char magic[8] "NZLPAK1\0"
//
// Trailer = the last 16 bytes of the file.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {

constexpr char kMagic[8] = {'N', 'Z', 'L', 'P', 'A', 'K', '1', '\0'};
constexpr const wchar_t* kAppFolder = L"NZL-Studio";
constexpr const wchar_t* kGameProcess = L"ROB RUN.exe";
constexpr const wchar_t* kSteamUrl = L"steam://rungameid/4262460";

void say(const char* text) {
  std::fputs(text, stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

void sayf(const char* format, ...) {
  va_list args;
  va_start(args, format);
  std::vfprintf(stdout, format, args);
  va_end(args);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

std::wstring self_path() {
  wchar_t buffer[MAX_PATH * 2]{};
  const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
  if (length == 0) return L"";
  return std::wstring(buffer, length);
}

std::wstring app_folder() {
  wchar_t base[MAX_PATH * 2]{};
  const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", base,
                                               static_cast<DWORD>(std::size(base)));
  if (length == 0) return L"";
  std::wstring path(base, length);
  path += L"\\";
  path += kAppFolder;
  return path;
}

bool is_admin() {
  BOOL admin = FALSE;
  PSID group = nullptr;
  SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
  if (!AllocateAndInitializeSid(&authority, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &group))
    return false;
  CheckTokenMembership(nullptr, group, &admin);
  FreeSid(group);
  return admin != FALSE;
}

bool elevate_self() {
  const std::wstring path = self_path();
  if (path.empty()) return false;
  HINSTANCE result = ShellExecuteW(nullptr, L"runas", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  return reinterpret_cast<INT_PTR>(result) > 32;
}

bool read_file(const std::wstring& path, std::vector<uint8_t>& out) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
      size.QuadPart > (1ll << 31)) {
    CloseHandle(file);
    return false;
  }
  out.resize(static_cast<size_t>(size.QuadPart));
  DWORD read = 0;
  const bool ok = ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &read, nullptr) &&
                  read == out.size();
  CloseHandle(file);
  return ok;
}

bool write_file(const std::wstring& path, const uint8_t* data, size_t size) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const bool ok = size == 0 || (WriteFile(file, data, static_cast<DWORD>(size), &written, nullptr) &&
                                written == size);
  CloseHandle(file);
  return ok;
}

bool create_directory(const std::wstring& path) {
  if (CreateDirectoryW(path.c_str(), nullptr)) return true;
  return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool process_running(const wchar_t* name) {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return false;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  bool found = false;
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (_wcsicmp(entry.szExeFile, name) == 0) {
        found = true;
        break;
      }
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return found;
}

bool driver_loaded() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\NaCoreFilter", 0, KEY_READ, &key) !=
      ERROR_SUCCESS)
    return false;
  wchar_t value[64]{};
  DWORD size = sizeof(value);
  DWORD type = 0;
  const LONG result = RegQueryValueExW(key, L"Key", nullptr, &type,
                                       reinterpret_cast<LPBYTE>(value), &size);
  RegCloseKey(key);
  return result == ERROR_SUCCESS && type == REG_SZ && value[0] != L'\0';
}

DWORD read_dword(HKEY root, const wchar_t* path, const wchar_t* name, DWORD fallback) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(root, path, 0, KEY_READ, &key) != ERROR_SUCCESS) return fallback;
  DWORD value = fallback;
  DWORD size = sizeof(value);
  DWORD type = 0;
  if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(&value), &size) !=
          ERROR_SUCCESS ||
      type != REG_DWORD)
    value = fallback;
  RegCloseKey(key);
  return value;
}

bool run_and_wait(const std::wstring& command, const std::wstring& working_dir) {
  std::wstring line = command;
  STARTUPINFOW info{};
  info.cb = sizeof(info);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr,
                      working_dir.empty() ? nullptr : working_dir.c_str(), &info, &process))
    return false;
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return code == 0;
}

std::string narrow(const wchar_t* text) {
  std::string out;
  for (; *text; ++text) out.push_back(*text < 128 ? static_cast<char>(*text) : '?');
  return out;
}

struct Entry {
  std::string name;
  const uint8_t* data;
  uint64_t size;
};

bool parse_archive(const std::vector<uint8_t>& file, size_t offset, size_t size,
                   std::vector<Entry>& entries) {
  size_t cursor = offset;
  const size_t end = offset + size;
  while (cursor + 4 <= end) {
    uint32_t name_length = 0;
    std::memcpy(&name_length, file.data() + cursor, 4);
    cursor += 4;
    if (name_length == 0 || name_length > 128 || cursor + name_length + 8 > end) return false;
    Entry entry{};
    entry.name.assign(reinterpret_cast<const char*>(file.data() + cursor), name_length);
    cursor += name_length;
    std::memcpy(&entry.size, file.data() + cursor, 8);
    cursor += 8;
    if (entry.size > end - cursor) return false;
    entry.data = file.data() + cursor;
    cursor += static_cast<size_t>(entry.size);
    entries.push_back(entry);
  }
  return !entries.empty() && cursor == end;
}

int wait_for_game(int seconds) {
  for (int second = 0; second < seconds; ++second) {
    if (process_running(kGameProcess)) return 0;
    if (second % 5 == 0) {
      say("[NZL] waiting for ROB RUN.exe ... (press Ctrl+C to cancel)");
    }
    Sleep(1000);
  }
  return 1;
}

}  // namespace

int main() {
  SetConsoleOutputCP(65001);
  std::setvbuf(stdout, nullptr, _IONBF, 0);

  say("");
  say("  NZL - single file build");
  say("  ---------------------------------------------------------------");

  if (!is_admin()) {
    say("[NZL] Asking for administrator rights (the driver needs them)...");
    if (elevate_self()) return 0;
    say("[NZL] FAIL: rights were refused. Right-click - Run as administrator.");
    say("Press Enter to close.");
    (void)getchar();
    return 2;
  }

  // 1. Unpack the payload that is appended to this executable.
  const std::wstring self = self_path();
  std::vector<uint8_t> image;
  if (!read_file(self, image)) {
    say("[NZL] FAIL: cannot read own executable.");
    return 3;
  }
  if (image.size() < 16 || std::memcmp(image.data() + image.size() - 8, kMagic, 8) != 0) {
    say("[NZL] This executable has no payload. Build it with:  .\\NZL.bat one");
    say("Press Enter to close.");
    (void)getchar();
    return 3;
  }
  uint64_t payload_size = 0;
  std::memcpy(&payload_size, image.data() + image.size() - 16, 8);
  if (payload_size == 0 || payload_size > image.size() - 16) {
    say("[NZL] FAIL: payload size is corrupt.");
    return 3;
  }
  const size_t payload_offset = image.size() - 16 - static_cast<size_t>(payload_size);
  std::vector<Entry> entries;
  if (!parse_archive(image, payload_offset, static_cast<size_t>(payload_size), entries)) {
    say("[NZL] FAIL: payload is corrupt.");
    return 3;
  }
  sayf("[NZL] Payload: %u files, %.1f MB", static_cast<unsigned>(entries.size()),
       static_cast<double>(payload_size) / (1024.0 * 1024.0));

  const std::wstring folder = app_folder();
  if (folder.empty() || !create_directory(folder)) {
    say("[NZL] FAIL: cannot create %LOCALAPPDATA%\\NZL-Studio");
    say("Press Enter to close.");
    (void)getchar();
    return 4;
  }
  for (const auto& entry : entries) {
    const std::wstring target = folder + L"\\" + std::wstring(entry.name.begin(), entry.name.end());
    if (entry.name == "nzl_settings.default.ini") {
      // Only the first run installs settings: a later package must not overwrite
      // the settings the user tuned in the menu.
      const std::wstring settings = folder + L"\\nzl_settings.ini";
      if (GetFileAttributesW(settings.c_str()) == INVALID_FILE_ATTRIBUTES)
        write_file(settings, entry.data, static_cast<size_t>(entry.size));
      continue;
    }
    if (!write_file(target, entry.data, static_cast<size_t>(entry.size))) {
      sayf("[NZL] FAIL: cannot write %s", entry.name.c_str());
      say("[NZL] Antivirus is the usual reason. Add %LOCALAPPDATA%\\NZL-Studio to its");
      say("exclusions and run this file again.");
      say("Press Enter to close.");
      (void)getchar();
      return 4;
    }
  }
  sayf("[NZL] Files ready in %s", narrow(folder.c_str()).c_str());

  // 2. Driver. A manually mapped driver cannot be unloaded; reuse the copy that
  // is already mapped instead of mapping a second one.
  const std::wstring kdmapper = folder + L"\\kdmapper.exe";
  const std::wstring driver = folder + L"\\driver.sys";
  if (driver_loaded()) {
    say("[NZL] Driver already loaded in this Windows session - reusing it.");
    say("[NZL] No reboot is needed to restart the overlay.");
  } else {
    if (process_running(kGameProcess)) {
      say("[NZL] FAIL: the game is already running.");
      say("[NZL] The driver has to be loaded BEFORE the game starts.");
      say("[NZL] Close ROB RUN, run this file again, and start the game when asked.");
      say("Press Enter to close.");
      (void)getchar();
      return 5;
    }
    const DWORD hvci = read_dword(HKEY_LOCAL_MACHINE,
                                  L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\"
                                  L"HypervisorEnforcedCodeIntegrity",
                                  L"Enabled", 0);
    if (hvci == 1) {
      say("[NZL] FAIL: Windows 'Memory integrity' (HVCI) is ON.");
      say("[NZL] No driver can be mapped while it is on. Turn it off in");
      say("[NZL] Windows Security - Device security - Core isolation, reboot.");
      say("Press Enter to close.");
      (void)getchar();
      return 6;
    }
    // CrashDumpEnabled: 1 complete, 2 kernel, 7 automatic. All three end up in
    // MEMORY.DMP with kernel memory, and 7 is the Windows default, so none of
    // them may block the launch. Only 0 (dumps off) deserves a warning - and even
    // then the overlay still runs, because on a recipient PC a hard stop here
    // looks exactly like "the file does not work".
    const DWORD dump = read_dword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\"
                                                    L"CrashControl",
                                  L"CrashDumpEnabled", 0);
    if (dump == 0) {
      say("[NZL] Warning: Windows memory dumps are switched off on this PC.");
      say("[NZL] If the driver ever blue-screens this machine there will be nothing");
      say("[NZL] to look at afterwards. System - Advanced - Startup and Recovery -");
      say("[NZL] 'Kernel memory dump' turns them on. Continuing anyway.");
    } else if (dump == 3) {
      say("[NZL] Warning: only small memory dumps are enabled (CrashDumpEnabled=3).");
      say("[NZL] A crash stack may come out empty. Continuing anyway.");
    }
    say("[NZL] Loading the driver...");
    const std::wstring command = L"\"" + kdmapper + L"\" \"" + driver + L"\"";
    if (!run_and_wait(command, folder)) {
      say("[NZL] FAIL: kdmapper reported an error (see the lines above).");
      say("Press Enter to close.");
      (void)getchar();
      return 8;
    }
    for (int attempt = 0; attempt < 20 && !driver_loaded(); ++attempt) Sleep(250);
    if (!driver_loaded()) {
      say("[NZL] FAIL: the driver did not publish HKLM\\SYSTEM\\NaCoreFilter.");
      say("[NZL] Send a photo of this window.");
      say("Press Enter to close.");
      (void)getchar();
      return 8;
    }
    say("[NZL] Driver loaded OK.");
  }

  // 3. The game, then the overlay.
  if (process_running(kGameProcess)) {
    say("[NZL] The game is already running; starting the overlay.");
  } else {
    say("");
    say("[NZL] Start the game:");
    say("[NZL]   1 - open it through Steam now (recommended)");
    say("[NZL]   2 - I will start it myself, just wait");
    say("[NZL] choice: ");
    int choice = 0;
    for (;;) {
      const int ch = getchar();
      if (ch == '1' || ch == '2') {
        choice = ch - '0';
        break;
      }
      if (ch == EOF || ch == '\n') continue;
    }
    if (choice == 1) {
      say("[NZL] Opening ROB RUN through Steam...");
      ShellExecuteW(nullptr, L"open", kSteamUrl, nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (wait_for_game(600) != 0) {
      say("[NZL] The game did not start within 10 minutes.");
      say("Press Enter to close.");
      (void)getchar();
      return 9;
    }
    say("[NZL] Game process found, giving it 12 seconds to load.");
    Sleep(12000);
  }

  const std::wstring overlay = folder + L"\\nzl_overlay.exe";
  say("[NZL] Starting the overlay (INSERT = menu, END = exit)...");
  {
    std::wstring line = L"\"" + overlay + L"\"";
    STARTUPINFOW info{};
    info.cb = sizeof(info);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        folder.c_str(), &info, &process)) {
      sayf("[NZL] FAIL: cannot start nzl_overlay.exe (error %lu)", GetLastError());
      say("Press Enter to close.");
      (void)getchar();
      return 10;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    sayf("[NZL] Overlay finished with exit code %lu.", code);
  }
  say("");
  say("[NZL] Log for a report: %LOCALAPPDATA%\\NZL-Studio\\nzl_overlay.txt");
  say("[NZL] Press Enter to close this window.");
  (void)getchar();
  return 0;
}
