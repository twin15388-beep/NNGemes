#pragma once
#include "nzl/memory.h"
#include <cstdint>
namespace nzl_internal {
// In-process memory backend for internal DLL: direct memcpy with SEH guard.
// No driver RPM per frame; reads are local and cheap. All callers must still
// validate pointers (plausible_ptr, module range, fingerprint) before use.
struct LocalMemory final : nzl::IMemory {
  bool read(uint64_t addr, void* out, size_t size) const override;
};
} // namespace nzl_internal
