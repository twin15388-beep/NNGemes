/* NZL Studio - get the diagnostics out of the machine without asking anybody to
 * paste them.
 *
 * WHY: every round since the 2026-12-01 patch ended with "not verified in-game",
 * because the only way to see the live values was for the owner to paste lines,
 * and pasted lines cannot be trusted to come from the build they claim - his last
 * paste contained `[classes]` strings that exist in no commit of this repository.
 *
 * There is a better channel: his machine syncs a Dropbox folder, and the agent on
 * this side can read that folder. So the binaries drop their logs there
 * themselves: %USERPROFILE%\Dropbox\NZL\, with OneDrive / Yandex Disk / Google
 * Drive as fallbacks, and %TEMP%\NZL as the last resort (visible in the console,
 * no sync). Nothing leaves the machine that the owner does not already sync.
 *
 * Windows-only, no allocation, no exceptions - same contract as the na_*.h
 * headers, but this one is allowed to call Win32 because both users of it are
 * Windows binaries.
 */
#ifndef NZL_NZL_DIAG_H
#define NZL_NZL_DIAG_H

#ifndef _WIN32
#error "nzl_diag.h is Windows only"
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#include <cstring>

/* Builds "<mirror>\NZL\" and returns 1 when it exists and is writable.
 * `env_var` receives the environment variable that matched, for the log line -
 * "Dropbox" and "TEMP" mean very different things to the owner. */
static inline int nzl_diag_mirror_folder(char* out, size_t cap, char* env_var,
                                         size_t env_cap) {
  static const char* const kBases[] = {"USERPROFILE", "USERPROFILE", "USERPROFILE",
                                       "USERPROFILE", "USERPROFILE", "TEMP"};
  static const char* const kSubs[] = {"Dropbox", "Dropbox (Personal)", "OneDrive",
                                      "YandexDisk", "Google Drive", ""};
  if (!out || cap < 8) return 0;
  out[0] = '\0';
  if (env_var && env_cap) env_var[0] = '\0';
  for (size_t i = 0; i < sizeof(kSubs) / sizeof(kSubs[0]); ++i) {
    char base[MAX_PATH] = {};
    const DWORD length = GetEnvironmentVariableA(kBases[i], base, MAX_PATH);
    if (!length || length >= MAX_PATH) continue;
    char path[MAX_PATH * 2] = {};
    if (kSubs[i][0])
      std::snprintf(path, sizeof(path), "%s\\%s", base, kSubs[i]);
    else
      std::snprintf(path, sizeof(path), "%s", base);
    // Only mirror into a folder that already exists: creating a Dropbox folder on
    // a machine without Dropbox would be a lie about where the data goes.
    if (!kSubs[i][0]) {
      const DWORD attr = GetFileAttributesA(path);
      if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) continue;
    } else {
      const DWORD attr = GetFileAttributesA(path);
      if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) continue;
      std::snprintf(path + std::strlen(path), sizeof(path) - std::strlen(path), "\\NZL");
      CreateDirectoryA(path, nullptr);
    }
    const DWORD final_attr = GetFileAttributesA(path);
    if (final_attr == INVALID_FILE_ATTRIBUTES || !(final_attr & FILE_ATTRIBUTE_DIRECTORY))
      continue;
    std::snprintf(out, cap, "%s\\", path);
    if (env_var && env_cap) std::snprintf(env_var, env_cap, "%s", kSubs[i][0] ? kSubs[i] : kBases[i]);
    return 1;
  }
  return 0;
}

/* Copies one file into the mirror. Returns 1 on success. Silently does nothing
 * when the source does not exist - a missing log is not an error worth a line. */
static inline int nzl_diag_copy(const char* source, const char* folder, const char* name) {
  if (!source || !folder || !name) return 0;
  if (GetFileAttributesA(source) == INVALID_FILE_ATTRIBUTES) return 0;
  char target[MAX_PATH * 2] = {};
  std::snprintf(target, sizeof(target), "%s%s", folder, name);
  if (!CopyFileA(source, target, FALSE)) return 0;
  return 1;
}

#endif /* NZL_NZL_DIAG_H */
