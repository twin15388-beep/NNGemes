/* NZL Studio — the build key of GameAssembly.dll, decided portably.
 *
 * WHY THIS FILE EXISTS
 *
 * After the 2026-12-01 update the owner's whole complaint was "error because of
 * the update", and the tool's own numbers could not answer it. The reason was
 * here, in the file check:
 *
 *   GetFileSizeEx -> size != profile size -> return FILE_SIZE_MISMATCH
 *                                          (the SHA-256 is never computed)
 *
 * The nzl_profile_cache.ini is keyed by (size, SHA-256, PE TimeDateStamp) and
 * is only applied when the key matches the live file. So a build that failed
 * the size check produced an EMPTY actual_sha256, the cache written after it
 * carried an empty SHA, and the next start compared its cache against... an
 * empty SHA again. One patch therefore cost two runs before the measured
 * profile could ever bite, and every "it did not apply" log line pointed at the
 * cache instead of at the check that never hashed anything.
 *
 * The rule this file encodes: the fingerprint is bookkeeping, the SHA is the
 * build identity, and the SHA must be MEASURED even when the size already
 * differs. A mismatch is a status, not a reason to stop measuring.
 *
 * Header-only, C11, no allocation, no libc — same contract as na_il2cpp.h and
 * na_profile_cache.h, so the host tests drive it and the Windows binaries
 * include the same code.
 */
#ifndef NZL_NA_BUILD_KEY_H
#define NZL_NA_BUILD_KEY_H

#include <stdint.h>

/* Verdict of the on-disk fingerprint check. Values are stable: they appear in
 * logs as text through na_build_key_name() and nowhere else. */
#define NA_BUILD_KEY_MATCH        0  /* size and SHA-256 both agree           */
#define NA_BUILD_KEY_SIZE         1  /* size differs (the file was replaced)  */
#define NA_BUILD_KEY_HASH         2  /* size agrees, SHA-256 differs          */
#define NA_BUILD_KEY_NO_KEY       3  /* profile carries no usable fingerprint */
#define NA_BUILD_KEY_HASH_FAILED  4  /* the file could not be hashed          */

/* Always true, and that is the point of this function existing: a caller that
 * asks "should I bother hashing a file whose size already differs?" must get
 * 1. It is spelled out as a function so the answer cannot be quietly inverted
 * back into an early return, and the host test asserts it. */
static inline int na_build_key_needs_hash(void)
{
    return 1;
}

static inline const char* na_build_key_name(int verdict)
{
    switch (verdict) {
    case NA_BUILD_KEY_MATCH: return "MATCH";
    case NA_BUILD_KEY_SIZE: return "FILE_SIZE_MISMATCH";
    case NA_BUILD_KEY_HASH: return "SHA256_MISMATCH";
    case NA_BUILD_KEY_HASH_FAILED: return "SHA256_FAILED";
    default: return "INVALID_PROFILE";
    }
}

/* Compares a 64-character lowercase/uppercase hex digest, case-insensitively.
 * `len` is how many characters are compared; a digest shorter than that is a
 * mismatch, never a prefix match. */
static inline int na_build_key_hex_equal(const char* a, const char* b, uint32_t len)
{
    uint32_t i;
    if (!a || !b) return 0;
    for (i = 0; i < len; ++i) {
        char x = a[i];
        char y = b[i];
        if (!x || !y) return 0;
        if (x >= 'A' && x <= 'F') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'F') y = (char)(y - 'A' + 'a');
        if (x != y) return 0;
    }
    return 1;
}

/* The whole decision, given what the profile claims and what was measured.
 *
 * `actual_sha` is the digest that was measured from the file, and it is
 * expected to be populated even when `actual_size` differs from `profile_size`
 * — see na_build_key_needs_hash(). `hash_ok` says whether hashing succeeded at
 * all; when it is 0 the size verdict still stands, because the size is a fact
 * that does not depend on the hash. */
static inline int na_build_key_verdict(uint64_t profile_size, uint64_t actual_size,
                                       const char* profile_sha, const char* actual_sha,
                                       int hash_ok)
{
    int size_agrees;
    /* An unusable profile (no size and no digest) cannot be compared to
     * anything: that is a broken profile, not a changed game. */
    if (!profile_size && (!profile_sha || !profile_sha[0])) return NA_BUILD_KEY_NO_KEY;

    size_agrees = profile_size && actual_size && profile_size == actual_size;
    if (profile_size && actual_size && !size_agrees) return NA_BUILD_KEY_SIZE;

    if (!hash_ok) {
        /* Size agrees but the digest could not be read: the file may be open
         * for writing by an update in progress. Say so instead of claiming a
         * match on half a key. */
        return profile_sha && profile_sha[0] ? NA_BUILD_KEY_HASH_FAILED : NA_BUILD_KEY_MATCH;
    }
    if (profile_sha && profile_sha[0]) {
        if (!actual_sha || !actual_sha[0]) return NA_BUILD_KEY_HASH_FAILED;
        if (!na_build_key_hex_equal(profile_sha, actual_sha, 64u)) return NA_BUILD_KEY_HASH;
    }
    /* No digest recorded in the profile: the size is then the whole key. */
    return NA_BUILD_KEY_MATCH;
}

/* True when the measured file is the build the profile was written for. */
static inline int na_build_key_is_match(int verdict)
{
    return verdict == NA_BUILD_KEY_MATCH;
}

#endif /* NZL_NA_BUILD_KEY_H */
