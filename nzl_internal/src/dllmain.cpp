#include "nzl_internal/memory_local.h"
#include "nzl_internal/present_hook.h"
#include "nzl/chain.h"
#include "nzl/game_profile.h"
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
namespace {
DWORD WINAPI init_thread(LPVOID) {
  nzl_internal::log_line("[nzl_internal] init start");
  // Wait for GameAssembly to be mapped (game may still be loading).
  HMODULE ga = nullptr;
  for (int i = 0; i < 120 && !ga; ++i) {
    ga = GetModuleHandleA("GameAssembly.dll");
    if (!ga) Sleep(500);
  }
  if (!ga) {
    nzl_internal::log_line("[nzl_internal] GameAssembly not found, abort");
    return 1;
  }
  nzl_internal::log_line("[nzl_internal] GameAssembly found");
  // Find a swapchain via a temporary D3D11 device on the game window.
  // If this fails, Present hook stays off and DLL stays loaded (safe).
  HWND hwnd = FindWindowA(nullptr, nullptr);
  // Enumerate windows of this process to find the game window.
  DWORD pid = GetCurrentProcessId();
  struct Ctx { DWORD pid; HWND hwnd; };
  Ctx ctx{pid, nullptr};
  EnumWindows([](HWND h, LPARAM p) -> BOOL {
    auto* c = reinterpret_cast<Ctx*>(p);
    DWORD w = 0;
    GetWindowThreadProcessId(h, &w);
    if (w == c->pid && IsWindowVisible(h)) { c->hwnd = h; return FALSE; }
    return TRUE;
  }, reinterpret_cast<LPARAM>(&ctx));
  (void)hwnd;
  if (!ctx.hwnd) {
    nzl_internal::log_line("[nzl_internal] game window not found, hook skipped");
    return 0;
  }
  DXGI_SWAP_CHAIN_DESC sd{};
  sd.BufferCount = 1;
  sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.OutputWindow = ctx.hwnd;
  sd.SampleDesc.Count = 1;
  sd.Windowed = TRUE;
  sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  IDXGISwapChain* sc = nullptr;
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* dc = nullptr;
  HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
      nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &dc);
  if (FAILED(hr) || !sc) {
    nzl_internal::log_line("[nzl_internal] D3D11CreateDeviceAndSwapChain failed, hook skipped");
    if (dc) dc->Release();
    if (dev) dev->Release();
    if (sc) sc->Release();
    return 0;
  }
  // Chain resolve via LocalMemory (M3 will use this result for ESP).
  nzl_internal::LocalMemory mem;
  nzl::ChainResult chain;
  // NOTE: resolve_chain needs profile offsets + TypeInfo RVAs from game_profile.h.
  // M1 only proves LocalMemory + hook path; full resolve gated by fingerprint.
  (void)mem; (void)chain;
  bool ok = nzl_internal::present_hook().install(sc);
  nzl_internal::log_line(ok ? "[nzl_internal] hook ok" : "[nzl_internal] hook failed");
  if (dc) dc->Release();
  if (dev) dev->Release();
  if (sc) sc->Release();
  return 0;
}
} // namespace
BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(h);
    nzl_internal::log_line("[nzl_internal] DllMain attach");
    HANDLE t = CreateThread(nullptr, 0, init_thread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
  } else if (reason == DLL_PROCESS_DETACH) {
    // Uninstall hook on detach. Do NOT FreeLibrary from inside the game
    // while hooks may be reachable; keep DLL loaded if in doubt.
    nzl_internal::present_hook().uninstall();
    nzl_internal::log_line("[nzl_internal] DllMain detach");
  }
  return TRUE;
}
