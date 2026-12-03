#include "nzl_internal/memory_local.h"
#include "nzl/memory.h"
#include <cstring>
#include <windows.h>
namespace nzl_internal {
bool LocalMemory::read(uint64_t addr, void* out, size_t size) const {
  if (!out || size == 0) return false;
  if (!nzl::plausible_ptr(addr)) return false;
  if (addr > UINT64_MAX - size) return false;
  // Reject reads outside committed pages without faulting the game.
  MEMORY_BASIC_INFORMATION mbi{};
  if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0) return false;
  if (mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  const uint64_t region_end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
  if (addr + size > region_end) return false;
#if defined(_MSC_VER)
  __try {
    std::memcpy(out, reinterpret_cast<const void*>(addr), size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
#else
  std::memcpy(out, reinterpret_cast<const void*>(addr), size);
  return true;
#endif
}
} // namespace nzl_internal
