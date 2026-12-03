/* NZL Studio — host tests for the GameAssembly build key (na_build_key.h).
 *
 * What this pins down is the exact bug the owner hit after the 2026-12-01
 * update: the fingerprint check returned FILE_SIZE_MISMATCH before hashing
 * anything, so the measured profile cache was written with an EMPTY sha256 and
 * could not be applied on the next run either. Every case below is a value the
 * live Windows code path now produces, driven against the same header.
 *
 *   size differs        -> FILE_SIZE_MISMATCH *and* a digest still measured
 *   size same, sha diff -> SHA256_MISMATCH
 *   size same, no sha   -> MATCH (the size is then the whole key)
 *   hash failed         -> SHA256_FAILED, never a silent MATCH
 *   no fingerprint      -> INVALID_PROFILE
 */
#include "nzl/na_build_key.h"

#include <cstdio>
#include <cstring>

namespace {

int failures = 0;
int checks = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    ++checks;                                                                  \
    if (!(cond)) {                                                             \
      std::printf("FAIL %s  (%s:%d)\n", #cond, __FILE__, __LINE__);            \
      ++failures;                                                              \
    }                                                                          \
  } while (false)

#define CHECK_EQ(a, b)                                                         \
  do {                                                                         \
    ++checks;                                                                  \
    const long long va_ = (long long)(a);                                      \
    const long long vb_ = (long long)(b);                                      \
    if (va_ != vb_) {                                                          \
      std::printf("FAIL %s == %s  (%lld != %lld)  (%s:%d)\n", #a, #b, va_, vb_, \
                  __FILE__, __LINE__);                                         \
      ++failures;                                                              \
    }                                                                          \
  } while (false)

constexpr const char* kOldSha =
    "2dc3326915eb1e62e86dee32d9fd64f8020623f6220de747272cd7ade767b5cf";
constexpr const char* kNewSha =
    "9b0a1f4c7d2e83a5c6104fb7e29d8c3a5f14b6e0d97c2a83b41e6f0d5c8a92b7";
constexpr const char* kUpperNewSha =
    "9B0A1F4C7D2E83A5C6104FB7E29D8C3A5F14B6E0D97C2A83B41E6F0D5C8A92B7";
constexpr uint64_t kOldSize = 148323840ull;
constexpr uint64_t kNewSize = 148546048ull;   // +222208, the 2026-12-01 patch

void test_hash_is_always_required() {
  /* The early return that caused the bug is gone; if this ever fails, the
   * measured profile can silently lose its build key again. */
  CHECK_EQ(na_build_key_needs_hash(), 1);
}

void test_match() {
  CHECK_EQ(na_build_key_verdict(kOldSize, kOldSize, kOldSha, kOldSha, 1),
           NA_BUILD_KEY_MATCH);
  CHECK(na_build_key_is_match(
      na_build_key_verdict(kOldSize, kOldSize, kOldSha, kOldSha, 1)));
  /* Case of the digest is not part of the identity. */
  CHECK_EQ(na_build_key_verdict(kOldSize, kOldSize, kOldSha, kUpperNewSha, 1),
           NA_BUILD_KEY_HASH);
  // Fixed size, not `strlen(kOldSha) + 1`: that is a VLA, gcc accepts it as an
  // extension and MSVC stops with C2131 (expression is not a constant). The
  // owner's build is the only real compile gate for this file, so it must not
  // rely on a language extension the compiler accepts.
  char upper[64 + 1] = {0};
  for (size_t i = 0; i < 64; ++i) {
    const char c = kOldSha[i];
    upper[i] = (c >= 'a' && c <= 'f') ? static_cast<char>(c - 'a' + 'A') : c;
  }
  upper[64] = '\0';
  CHECK_EQ(na_build_key_verdict(kOldSize, kOldSize, kOldSha, upper, 1),
           NA_BUILD_KEY_MATCH);
}

void test_update_is_named_and_still_keyed() {
  /* The exact update: file grew by 222208 bytes. The verdict is the size, but
   * the measured digest is present and is what the cache must record. */
  CHECK_EQ(na_build_key_verdict(kOldSize, kNewSize, kOldSha, kNewSha, 1),
           NA_BUILD_KEY_SIZE);
  CHECK(std::strcmp(na_build_key_name(NA_BUILD_KEY_SIZE), "FILE_SIZE_MISMATCH") == 0);
  /* Same size, replaced bytes: only the digest can tell. */
  CHECK_EQ(na_build_key_verdict(kNewSize, kNewSize, kOldSha, kNewSha, 1),
           NA_BUILD_KEY_HASH);
  CHECK(std::strcmp(na_build_key_name(NA_BUILD_KEY_HASH), "SHA256_MISMATCH") == 0);
}

void test_hash_failure_never_claims_a_match() {
  /* A profile with a digest plus a failed hash is not a match, whatever the
   * size says. */
  CHECK_EQ(na_build_key_verdict(kOldSize, kOldSize, kOldSha, "", 0),
           NA_BUILD_KEY_HASH_FAILED);
  CHECK_EQ(na_build_key_verdict(kOldSize, kOldSize, kOldSha, nullptr, 0),
           NA_BUILD_KEY_HASH_FAILED);
  CHECK(std::strcmp(na_build_key_name(NA_BUILD_KEY_HASH_FAILED),
                    "SHA256_FAILED") == 0);
  /* A size mismatch outranks a hash failure: the file is different either way
   * and the size sentence is the actionable one. */
  CHECK_EQ(na_build_key_verdict(kOldSize, kNewSize, kOldSha, "", 0),
           NA_BUILD_KEY_SIZE);
  /* A profile with only a size and no digest: a failed hash means the size was
   * the entire key and it agreed, which is a match - and the only one. */
  CHECK_EQ(na_build_key_verdict(kOldSize, kOldSize, "", "", 0), NA_BUILD_KEY_MATCH);
}

void test_size_only_profile() {
  CHECK_EQ(na_build_key_verdict(kOldSize, kOldSize, "", "", 1), NA_BUILD_KEY_MATCH);
  CHECK_EQ(na_build_key_verdict(kOldSize, kNewSize, "", "", 1), NA_BUILD_KEY_SIZE);
  /* Empty digest on the measured side with a digest in the profile: the file
   * could not be read, not a match. */
  CHECK_EQ(na_build_key_verdict(kOldSize, kOldSize, kOldSha, "", 1),
           NA_BUILD_KEY_HASH_FAILED);
}

void test_unusable_profile() {
  CHECK_EQ(na_build_key_verdict(0, kNewSize, "", kNewSha, 1), NA_BUILD_KEY_NO_KEY);
  CHECK_EQ(na_build_key_verdict(0, 0, "", "", 0), NA_BUILD_KEY_NO_KEY);
  CHECK(std::strcmp(na_build_key_name(NA_BUILD_KEY_NO_KEY), "INVALID_PROFILE") == 0);
  /* No size recorded but a digest is enough to compare digests. */
  CHECK_EQ(na_build_key_verdict(0, kNewSize, kNewSha, kNewSha, 1), NA_BUILD_KEY_MATCH);
  CHECK_EQ(na_build_key_verdict(0, kNewSize, kOldSha, kNewSha, 1), NA_BUILD_KEY_HASH);
}

void test_hex_compare() {
  CHECK_EQ(na_build_key_hex_equal(kOldSha, kOldSha, 64), 1);
  CHECK_EQ(na_build_key_hex_equal(kOldSha, kNewSha, 64), 0);
  /* A truncated digest must not match as a prefix. */
  CHECK_EQ(na_build_key_hex_equal("2dc3", kOldSha, 64), 0);
  CHECK_EQ(na_build_key_hex_equal(kOldSha, nullptr, 64), 0);
  CHECK_EQ(na_build_key_hex_equal(nullptr, kOldSha, 64), 0);
  CHECK_EQ(na_build_key_hex_equal("2DC3", "2dc3", 4), 1);
}

}  // namespace

int main() {
  test_hash_is_always_required();
  test_match();
  test_update_is_named_and_still_keyed();
  test_hash_failure_never_claims_a_match();
  test_size_only_profile();
  test_unusable_profile();
  test_hex_compare();
  std::printf("%d checks, %d failures\n", checks, failures);
  if (failures) {
    std::printf("BUILD KEY TESTS FAILED\n");
    return 1;
  }
  std::printf("ALL BUILD KEY TESTS PASSED\n");
  return 0;
}
