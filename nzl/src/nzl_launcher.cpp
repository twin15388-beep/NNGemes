// NZL one-file launcher.
//
// The previous single-file delivery was a .bat with the binaries embedded as
// base64 and a PowerShell one-liner to unpack them. It is fragile in exactly the
// way a batch file is fragile: cyrillic code pages, antivirus heuristics on a
// multi-megabyte .bat, cmd line length, and an extraction step that fails with a
// message nobody can act on.
//
// This is the same idea done natively. NZL-Package.ps1 appends an archive to this
// executable, so the shipped file is ONE .exe. It sets the machine up itself:
// adds its own folder to the antivirus exclusions before the driver lands on
// disk, switches kernel dumps on, offers to switch memory integrity (HVCI) off
// and restart, maps the driver if it is not already there, opens the game and
// starts the overlay. The recipient answers at most two questions.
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

#ifndef NZL_BUILD_TAG
#define NZL_BUILD_TAG "dev"
#endif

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

// Everything printed also goes to %LOCALAPPDATA%\NZL-Studio\setup.txt: the window
// can disappear (closed by accident, antivirus, a crash) and then the file is the
// only way to see which step failed.
FILE* g_log = nullptr;

void say(const char* text) {
  std::fputs(text, stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
  if (g_log) {
    std::fprintf(g_log, "%s\n", text);
    std::fflush(g_log);
  }
}

void sayf(const char* format, ...) {
  char buffer[4096];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  say(buffer);
}

// The console runs at code page 65001, so wide paths have to be converted or a
// cyrillic user name turns the "which file am I" line into question marks.
std::string utf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                         static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  if (length <= 0) return std::string();
  std::string out(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), length,
                      nullptr, nullptr);
  return out;
}

void open_log(const std::wstring& folder) {
  const std::wstring path = folder + L"\\setup.txt";
  g_log = _wfopen(path.c_str(), L"wb");
}

// Every failure ends here so the window never closes before it can be read.
int fail_wait(int code) {
  say("[NZL] Press Enter to close this window.");
  (void)getchar();
  if (g_log) std::fclose(g_log);
  return code;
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

// --- Making the machine ready without sending the user into Windows settings ---

const wchar_t* kDeviceGuard =
    L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard";
const wchar_t* kHvci =
    L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity";
const wchar_t* kCrashControl = L"SYSTEM\\CurrentControlSet\\Control\\CrashControl";

bool write_dword(HKEY root, const wchar_t* path, const wchar_t* name, DWORD value) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(root, path, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
      ERROR_SUCCESS)
    return false;
  const LONG result = RegSetValueExW(key, name, 0, REG_DWORD,
                                     reinterpret_cast<const BYTE*>(&value), sizeof(value));
  RegCloseKey(key);
  return result == ERROR_SUCCESS;
}

// Reads one line and returns the first digit from `allowed`, or `fallback` when
// the line is empty. The old code read a single character and left the newline
// behind, so the next question answered itself.
int read_choice(const char* allowed, int fallback) {
  int chosen = -1;
  for (;;) {
    const int ch = getchar();
    if (ch == EOF || ch == '\n' || ch == '\r') break;
    if (chosen < 0 && std::strchr(allowed, ch) != nullptr) chosen = ch - '0';
  }
  return chosen >= 0 ? chosen : fallback;
}

bool run_hidden(const std::wstring& command, DWORD* exit_code) {
  std::wstring line = command;
  STARTUPINFOW info{};
  info.cb = sizeof(info);
  info.dwFlags = STARTF_USESHOWWINDOW;
  info.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      nullptr, &info, &process))
    return false;
  WaitForSingleObject(process.hProcess, 60000);
  DWORD code = 1;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  if (exit_code) *exit_code = code;
  return true;
}

void add_av_exclusion(const std::wstring& folder, const std::wstring& self) {
  const std::wstring command =
      L"powershell -NoProfile -ExecutionPolicy Bypass -Command \"try { "
      L"Add-MpPreference -ExclusionPath '" + folder + L"','" + self + L"' -ErrorAction Stop; "
      L"Add-MpPreference -ExclusionProcess 'nzl_overlay.exe','kdmapper.exe' -ErrorAction Stop; "
      L"exit 0 } catch { exit 1 }\"";
  say("[NZL] Asking the antivirus to leave this folder alone...");
  DWORD code = 1;
  if (!run_hidden(command, &code)) {
    say("[NZL]   PowerShell did not start - skipping (not fatal).");
    return;
  }
  if (code == 0)
    say("[NZL]   exclusion added.");
  else
    say("[NZL]   exclusion not added (Defender absent or managed by policy) - continuing.");
}

// A mapped driver can blue-screen a PC. Without a dump there is nothing to look
// at afterwards, so switch one on. 1/2/7 all write MEMORY.DMP; only 0 is broken.
void ensure_crash_dumps() {
  const DWORD dump = read_dword(HKEY_LOCAL_MACHINE, kCrashControl, L"CrashDumpEnabled", 0);
  if (dump == 1 || dump == 2 || dump == 7) {
    sayf("[NZL] Memory dumps: on (CrashDumpEnabled=%lu).", dump);
    return;
  }
  if (write_dword(HKEY_LOCAL_MACHINE, kCrashControl, L"CrashDumpEnabled", 2))
    say("[NZL] Memory dumps were off; switched kernel dumps on.");
  else
    say("[NZL] Memory dumps are off and could not be switched on - continuing.");
}

bool reboot_after(int seconds) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
    return false;
  TOKEN_PRIVILEGES privileges{};
  privileges.PrivilegeCount = 1;
  privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  bool ok = LookupPrivilegeValueW(nullptr, L"SeShutdownPrivilege",
                              &privileges.Privileges[0].Luid) &&
            AdjustTokenPrivileges(token, FALSE, &privileges, sizeof(privileges), nullptr, nullptr);
  CloseHandle(token);
  if (!ok) return false;
  // 0x00040000 = SHTDN_REASON_MAJOR_SOFTWARE
  return InitiateSystemShutdownExW(
             nullptr, const_cast<LPWSTR>(L"NZL: applying the memory integrity change"),
             static_cast<DWORD>(seconds), TRUE, TRUE, 0x00040000) != FALSE;
}

// Returns false when the launch must stop; the reason ends up in *code.
bool handle_hvci(int* code) {
  const DWORD hvci = read_dword(HKEY_LOCAL_MACHINE, kHvci, L"Enabled", 0);
  if (hvci != 1) {
    say("[NZL] Memory integrity (HVCI): off - good.");
    return true;
  }
  say("");
  say("[NZL] Memory integrity (HVCI) is ON. While it is on, Windows refuses every");
  say("[NZL] driver that Microsoft did not sign, so the ESP cannot work at all.");
  say("[NZL] This file can switch it off for you - it is a Windows security setting:");
  say("[NZL]    1 - switch it off and restart the PC now (recommended)");
  say("[NZL]    2 - switch it off, I will restart the PC myself");
  say("[NZL]    3 - leave it on and exit");
  say("[NZL] choice [1]: ");
  const int choice = read_choice("123", 1);
  if (choice == 3) {
    say("[NZL] Nothing changed. The overlay cannot work while HVCI is on.");
    *code = 6;
    return false;
  }
  bool ok = write_dword(HKEY_LOCAL_MACHINE, kHvci, L"Enabled", 0);
  write_dword(HKEY_LOCAL_MACHINE, kHvci, L"Locked", 0);
  if (read_dword(HKEY_LOCAL_MACHINE, kDeviceGuard, L"EnableVirtualizationBasedSecurity", 0) == 1)
    ok = write_dword(HKEY_LOCAL_MACHINE, kDeviceGuard, L"EnableVirtualizationBasedSecurity", 0) && ok;
  if (!ok) {
    say("[NZL] FAIL: the setting is protected (group policy / tamper protection).");
    say("[NZL] Turn it off by hand: Windows Security - Device security - Core isolation -");
    say("[NZL] Memory integrity - Off, then restart Windows.");
    *code = 6;
    return false;
  }
  say("[NZL] Memory integrity: switched off. It applies after a restart.");
  if (choice == 1 && reboot_after(20)) {
    say("[NZL] Restarting in 20 seconds. Run this file again when Windows is back.");
    *code = 6;
    return false;
  }
  say("[NZL] Restart Windows now, then run this file again - the rest is automatic.");
  *code = 6;
  return false;
}

}  // namespace

int main() {
  SetConsoleOutputCP(65001);
  std::setvbuf(stdout, nullptr, _IONBF, 0);

  say("");
  say("  NZL - single file build");
  sayf("  build %s", NZL_BUILD_TAG);
  say("  ---------------------------------------------------------------");

  if (!is_admin()) {
    say("[NZL] Asking for administrator rights (the driver needs them)...");
    if (elevate_self()) return 0;
    say("[NZL] FAIL: rights were refused. Right-click the file - Run as administrator.");
    return fail_wait(2);
  }

  const std::wstring folder = app_folder();
  if (folder.empty() || !create_directory(folder)) {
    say("[NZL] FAIL: cannot create %LOCALAPPDATA%\\NZL-Studio");
    return fail_wait(4);
  }
  open_log(folder);
  say("[NZL] Folder: %LOCALAPPDATA%\\NZL-Studio");

  const std::wstring self = self_path();
  // Say which file is running. The project has been started from a second,
  // stale copy before, and then a fix "was not there" - this line ends that.
  sayf("[NZL] This file: %s", utf8(self).c_str());
  // The antivirus has to be told BEFORE driver.sys lands on disk, otherwise it
  // is quarantined while unpacking and the run dies two steps later.
  add_av_exclusion(folder, self);

  // 1. The payload appended to this executable.
  std::vector<uint8_t> image;
  if (!read_file(self, image)) {
    say("[NZL] FAIL: cannot read own executable.");
    return fail_wait(3);
  }
  if (image.size() < 16 || std::memcmp(image.data() + image.size() - 8, kMagic, 8) != 0) {
    say("[NZL] FAIL: this exe carries no payload - it is the bare launcher.");
    say("[NZL] Build the one-file package:  .\\NZL.bat one");
    return fail_wait(3);
  }
  uint64_t payload_size = 0;
  std::memcpy(&payload_size, image.data() + image.size() - 16, 8);
  if (payload_size == 0 || payload_size > image.size() - 16) {
    say("[NZL] FAIL: the payload size inside this exe is corrupt.");
    say("[NZL] It was copied while still being written, or the file is truncated.");
    return fail_wait(3);
  }
  const size_t payload_offset = image.size() - 16 - static_cast<size_t>(payload_size);
  std::vector<Entry> entries;
  if (!parse_archive(image, payload_offset, static_cast<size_t>(payload_size), entries)) {
    say("[NZL] FAIL: the payload inside this exe is corrupt (truncated copy?).");
    return fail_wait(3);
  }
  sayf("[NZL] Payload: %u files, %.1f MB", static_cast<unsigned>(entries.size()),
       static_cast<double>(payload_size) / (1024.0 * 1024.0));

  // 2. Unpack, then confirm every file on disk. Antivirus likes to delete
  // driver.sys the moment it appears; "written" is not the same as "there".
  for (const auto& entry : entries) {
    const std::wstring target = folder + L"\\" + std::wstring(entry.name.begin(), entry.name.end());
    if (entry.name == "nzl_settings.default.ini") {
      // Only the first run installs settings: a later package must not overwrite
      // what the user tuned in the menu.
      const std::wstring settings = folder + L"\\nzl_settings.ini";
      if (GetFileAttributesW(settings.c_str()) == INVALID_FILE_ATTRIBUTES)
        write_file(settings, entry.data, static_cast<size_t>(entry.size));
      continue;
    }
    bool ok = write_file(target, entry.data, static_cast<size_t>(entry.size));
    if (ok) {
      HANDLE check = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (check == INVALID_HANDLE_VALUE) {
        ok = false;
      } else {
        LARGE_INTEGER have{};
        ok = GetFileSizeEx(check, &have) && have.QuadPart == static_cast<LONGLONG>(entry.size);
        CloseHandle(check);
      }
    }
    if (!ok) {
      sayf("[NZL] FAIL: cannot put %s on disk", entry.name.c_str());
      say("[NZL] Antivirus is the usual reason: it deletes driver.sys on sight.");
      say("[NZL] Add %LOCALAPPDATA%\\NZL-Studio to its exclusions and run this again.");
      return fail_wait(4);
    }
  }
  say("[NZL] Files OK in %LOCALAPPDATA%\\NZL-Studio");

  // 3. Set the machine up instead of describing Windows settings to the user.
  ensure_crash_dumps();

  // 4. Driver. A manually mapped driver cannot be unloaded; reuse the copy that
  // is already mapped instead of mapping a second one.
  const std::wstring kdmapper = folder + L"\\kdmapper.exe";
  const std::wstring driver = folder + L"\\driver.sys";
  if (driver_loaded()) {
    say("[NZL] Driver already loaded in this Windows session - reusing it.");
    say("[NZL] No restart is needed to start the overlay again.");
  } else {
    int code = 0;
    if (!handle_hvci(&code)) return fail_wait(code);
    if (process_running(kGameProcess)) {
      say("[NZL] FAIL: the game is already running.");
      say("[NZL] The driver has to be loaded BEFORE the game starts.");
      say("[NZL] Close ROB RUN, run this file again, and start the game when asked.");
      return fail_wait(5);
    }
    say("[NZL] Loading the driver (kdmapper)...");
    const std::wstring command = L"\"" + kdmapper + L"\" \"" + driver + L"\"";
    if (!run_and_wait(command, folder)) {
      say("[NZL] FAIL: kdmapper reported an error (its own output is above).");
      say("[NZL] Do not run this twice: restart Windows first, then try again.");
      return fail_wait(8);
    }
    say("[NZL] Waiting for the driver to answer...");
    for (int attempt = 0; attempt < 120 && !driver_loaded(); ++attempt) {
      if (attempt > 0 && attempt % 20 == 0) say("[NZL]   still waiting ...");
      Sleep(250);
    }
    if (!driver_loaded()) {
      say("[NZL] FAIL: the driver did not publish HKLM\\SYSTEM\\NaCoreFilter.");
      say("[NZL] Restart Windows before trying again, and send me this window.");
      return fail_wait(8);
    }
    say("[NZL] Driver loaded OK.");
  }

  // 5. The game, then the overlay.
  if (process_running(kGameProcess)) {
    say("[NZL] The game is already running; starting the overlay.");
  } else {
    say("");
    say("[NZL] Start the game:");
    say("[NZL]   1 / Enter - open ROB RUN through Steam now (recommended)");
    say("[NZL]   2         - I will start it myself, just wait");
    say("[NZL] choice [1]: ");
    if (read_choice("12", 1) == 1) {
      say("[NZL] Opening ROB RUN through Steam...");
      ShellExecuteW(nullptr, L"open", kSteamUrl, nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (wait_for_game(600) != 0) {
      say("[NZL] The game did not start within 10 minutes.");
      return fail_wait(9);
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
      const DWORD error = GetLastError();
      sayf("[NZL] FAIL: cannot start nzl_overlay.exe (error %lu).", error);
      say("[NZL] Antivirus most likely removed it - add the folder to its exclusions.");
      return fail_wait(10);
    }
    Sleep(3000);
    DWORD early = 0;
    if (GetExitCodeProcess(process.hProcess, &early) && early != STILL_ACTIVE && early != 0) {
      sayf("[NZL] FAIL: nzl_overlay.exe exited at once (code 0x%08lX).", early);
      if (early == 0xC0000135u)
        say("[NZL] 0xC0000135 means a DLL it needs is missing from the package.");
      say("[NZL] Send me this window and %LOCALAPPDATA%\\NZL-Studio\\nzl_overlay.txt");
      CloseHandle(process.hThread);
      CloseHandle(process.hProcess);
      return fail_wait(10);
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    sayf("[NZL] Overlay finished (exit code %lu).", code);
  }
  say("");
  say("[NZL] The game has to run Windowed or Borderless: the overlay is a normal window.");
  say("[NZL] Overlay log: %LOCALAPPDATA%\\NZL-Studio\\nzl_overlay.txt");
  say("[NZL] Setup log:   %LOCALAPPDATA%\\NZL-Studio\\setup.txt");
  say("[NZL] Press Enter to close this window.");
  (void)getchar();
  if (g_log) std::fclose(g_log);
  return 0;
}
