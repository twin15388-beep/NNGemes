#include "nzl_internal/present_hook.h"
#include "nzl_internal/config.h"
#include "nzl_internal/memory_local.h"
#include "nzl/chain.h"
#include "nzl/game_profile.h"
#include <cstdio>
#include <mutex>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
namespace nzl_internal {
namespace {
Config g_cfg;
std::mutex g_log_mu;
void write_log(const char* msg) {
  std::lock_guard<std::mutex> lk(g_log_mu);
  FILE* f = nullptr;
  if (fopen_s(&f, "nzl_internal.log", "a") == 0 && f) {
    std::fprintf(f, "%s\n", msg);
    std::fclose(f);
  }
}
} // namespace
void log_line(const char* msg) { write_log(msg); }
PresentHook& present_hook() {
  static PresentHook h;
  return h;
}
bool PresentHook::install(IDXGISwapChain* swapchain) {
  if (!swapchain || installed_) return false;
  void** vmt = *reinterpret_cast<void***>(swapchain);
  if (!vmt) return false;
  constexpr int kPresentIndex = 8;
  PresentFn orig = reinterpret_cast<PresentFn>(vmt[kPresentIndex]);
  if (!orig) return false;
  DWORD old = 0;
  if (!VirtualProtect(&vmt[kPresentIndex], sizeof(void*), PAGE_READWRITE, &old)) return false;
  vmt[kPresentIndex] = reinterpret_cast<void*>(hooked_present);
  DWORD tmp = 0;
  VirtualProtect(&vmt[kPresentIndex], sizeof(void*), old, &tmp);
  orig_ = orig;
  vmt_ = vmt;
  installed_ = true;
  write_log("[nzl_internal] Present hook installed");
  return true;
}
void PresentHook::uninstall() {
  if (!installed_ || !vmt_) return;
  constexpr int kPresentIndex = 8;
  DWORD old = 0;
  if (VirtualProtect(&vmt_[kPresentIndex], sizeof(void*), PAGE_READWRITE, &old)) {
    vmt_[kPresentIndex] = reinterpret_cast<void*>(orig_);
    DWORD tmp = 0;
    VirtualProtect(&vmt_[kPresentIndex], sizeof(void*), old, &tmp);
  }
  installed_ = false;
  write_log("[nzl_internal] Present hook uninstalled");
}
HRESULT WINAPI PresentHook::hooked_present(IDXGISwapChain* sc, UINT sync, UINT flags) {
  // M1: log once per second that hook is alive; ESP draw comes in M3.
  // INSERT toggles menu flag (ImGui render in M2+; stub here).
  if (GetAsyncKeyState(VK_INSERT) & 1) {
    g_cfg.menu_open = !g_cfg.menu_open;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "[nzl_internal] menu_open=%d", g_cfg.menu_open ? 1 : 0);
    write_log(buf);
  }
  return present_hook().orig_ ? present_hook().orig_(sc, sync, flags) : E_FAIL;
}
} // namespace nzl_internal
