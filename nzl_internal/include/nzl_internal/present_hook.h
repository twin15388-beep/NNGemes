#pragma once
#include <windows.h>
#include <dxgi.h>
#include <d3d11.h>
namespace nzl_internal {
// Present hook (IDXGISwapChain::Present, index 8) via VMT.
// Original bytes/VMT saved before patching; hook published only after every
// step succeeded; rollback on failure. Uninstall restores original.
// Do NOT FreeLibrary a module whose hooks may still be reachable.
class PresentHook {
 public:
  using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
  bool install(IDXGISwapChain* swapchain);
  void uninstall();
  bool installed() const { return installed_; }
 private:
  static HRESULT WINAPI hooked_present(IDXGISwapChain* sc, UINT sync, UINT flags);
  PresentFn orig_ = nullptr;
  void** vmt_ = nullptr;
  bool installed_ = false;
};
PresentHook& present_hook();
void log_line(const char* msg);
} // namespace nzl_internal
