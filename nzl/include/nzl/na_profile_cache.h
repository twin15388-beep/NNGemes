/* NZL Studio — the measured profile, carried between sessions.
 *
 * WHY THIS FILE EXISTS
 *
 * Rounds 17 and 18 made every build-dependent number measurable at runtime: the
 * class slots (image->types), the field layout (FieldInfo) and the chain offsets
 * (confirmed by class identity). All of that was logged and nothing more, which
 * means every launch after a patch paid for the same measurement again — and,
 * worse, the numbers lived only in a log the owner had to paste back.
 *
 * This is the storage half of that loop: a small, versioned, text-format cache
 * keyed by the build (GameAssembly size + SHA-256, both already computed by
 * nzl::windows_profile::verify_gameassembly_file). A cache whose build key does
 * not match the file on disk is discarded as a whole — never partially applied,
 * because mixing numbers from two builds is exactly the failure mode that
 * produces plausible-looking garbage offsets.
 *
 * What is stored, per build:
 *   - the seven Il2CppClass slot RVAs found by na_il2cpp_find_slot_rvas();
 *   - Il2CppClass::name and the FieldInfo layout (array offset, stride,
 *     name/offset field offsets), so field dumps need no probing next time;
 *   - the seven chain offsets confirmed by na_il2cpp_chain.h.
 *
 * Every entry is optional: a value that was not measured is absent, and absence
 * stays distinguishable from a real zero through the `valid` bitmask. The reader
 * rejects malformed input rather than half-parsing it.
 *
 * Header-only, C11, no allocation, no libc I/O — the same contract as the other
 * na_*.h headers, so the host tests can drive it and both Windows binaries can
 * share it.
 */
#ifndef NZL_NA_PROFILE_CACHE_H
#define NZL_NA_PROFILE_CACHE_H

#include "na_validate.h"

#define NA_CACHE_FORMAT_VERSION 1u
#define NA_CACHE_MAX_BYTES      2048u
#define NA_CACHE_SHA_HEX        64u
#define NA_CACHE_TYPE_SLOTS     7u
#define NA_CACHE_CHAIN_SLOTS    7u

/* Which optional groups were measured and are therefore meaningful. */
#define NA_CACHE_HAS_TYPES       0x01u
#define NA_CACHE_HAS_CLASS_NAME  0x02u
#define NA_CACHE_HAS_FIELDS      0x04u   /* field layout below is usable       */
#define NA_CACHE_HAS_CHAIN       0x08u   /* at least one chain offset resolved */

typedef struct na_cached_profile {
    NA_U64 build_size;
    NA_U32 build_timestamp;   /* PE TimeDateStamp of GameAssembly.dll */
    char build_sha[NA_CACHE_SHA_HEX + 1];
    NA_U32 flags;

    NA_U64 type_rva[NA_CACHE_TYPE_SLOTS];
    NA_U32 class_name_off;
    NA_U32 class_name_evidence;

    NA_U32 field_array_off;
    NA_U32 field_stride;
    NA_U32 field_name_off;
    NA_U32 field_offset_off;
    NA_U8 field_evidence;

    NA_I32 chain[NA_CACHE_CHAIN_SLOTS];
    NA_U32 chain_resolved;   /* bit per chain stage */
} na_cached_profile;

/* ---- tiny text helpers (no libc) -------------------------------------- */

static inline NA_U32 na_cache_strlen(const char* s)
{
    NA_U32 n = 0;
    if (!s) return 0;
    while (s[n]) ++n;
    return n;
}

static inline void na_cache_append(char* buf, NA_U32 cap, NA_U32* used, const char* text)
{
    NA_U32 i = 0;
    if (!buf || !used || !text) return;
    while (text[i] && *used + 1 < cap) {
        buf[*used] = text[i];
        ++*used;
        ++i;
    }
    buf[*used] = '\0';
}

static inline void na_cache_append_hex(char* buf, NA_U32 cap, NA_U32* used, const char* key,
                                       NA_U64 value)
{
    static const char kDigits[] = "0123456789ABCDEF";
    char digits[16];
    NA_U32 n = 0;
    na_cache_append(buf, cap, used, key);
    na_cache_append(buf, cap, used, "=0x");
    if (!value) {
        na_cache_append(buf, cap, used, "0");
    } else {
        while (value && n < sizeof(digits)) {
            digits[n++] = kDigits[value & 0xFu];
            value >>= 4;
        }
        while (n) {
            char one[2];
            one[0] = digits[--n];
            one[1] = '\0';
            na_cache_append(buf, cap, used, one);
        }
    }
    na_cache_append(buf, cap, used, "\n");
}

static inline void na_cache_append_dec(char* buf, NA_U32 cap, NA_U32* used, const char* key,
                                       NA_U32 value)
{
    char rev[12];
    NA_U32 n = 0;
    na_cache_append(buf, cap, used, key);
    na_cache_append(buf, cap, used, "=");
    if (!value) {
        na_cache_append(buf, cap, used, "0");
    } else {
        while (value && n < sizeof(rev)) {
            rev[n++] = (char)('0' + (value % 10u));
            value /= 10u;
        }
        while (n) {
            char one[2];
            one[0] = rev[--n];
            one[1] = '\0';
            na_cache_append(buf, cap, used, one);
        }
    }
    na_cache_append(buf, cap, used, "\n");
}

/* Parses "0x..." or decimal; returns 1 and the value, 0 on any malformed digit. */
static inline int na_cache_parse_u64(const char* s, NA_U32 len, NA_U64* out)
{
    NA_U32 i = 0;
    NA_U64 value = 0;
    int base = 10;
    if (out) *out = 0;
    if (!s || !out || !len) return 0;
    if (len > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        i = 2;
    }
    if (i >= len) return 0;
    for (; i < len; ++i) {
        NA_U32 digit;
        const char c = s[i];
        if (c >= '0' && c <= '9')
            digit = (NA_U32)(c - '0');
        else if (base == 16 && c >= 'a' && c <= 'f')
            digit = (NA_U32)(c - 'a' + 10);
        else if (base == 16 && c >= 'A' && c <= 'F')
            digit = (NA_U32)(c - 'A' + 10);
        else
            return 0;
        if (value > (0xFFFFFFFFFFFFFFFFull - digit) / (NA_U64)base) return 0;
        value = value * (NA_U64)base + digit;
    }
    *out = value;
    return 1;
}

/* Compares (key,key_len) with a NUL-terminated literal. */
static inline int na_cache_key_is(const char* key, NA_U32 key_len, const char* literal)
{
    NA_U32 i = 0;
    if (!key || !literal) return 0;
    while (literal[i]) {
        if (i >= key_len || key[i] != literal[i]) return 0;
        ++i;
    }
    return i == key_len;
}

/* Kills the whole cache: a build key mismatch must never leave numbers behind. */
static inline void na_cache_invalidate(na_cached_profile* c)
{
    NA_U32 i;
    if (!c) return;
    c->build_size = 0;
    c->build_timestamp = 0;
    for (i = 0; i < NA_CACHE_SHA_HEX + 1; ++i) c->build_sha[i] = '\0';
    c->flags = 0;
    for (i = 0; i < NA_CACHE_TYPE_SLOTS; ++i) c->type_rva[i] = 0;
    c->class_name_off = 0;
    c->class_name_evidence = 0;
    c->field_array_off = 0;
    c->field_stride = 0;
    c->field_name_off = 0;
    c->field_offset_off = 0;
    c->field_evidence = 0;
    for (i = 0; i < NA_CACHE_CHAIN_SLOTS; ++i) c->chain[i] = 0;
    c->chain_resolved = 0;
}

static inline void na_cache_clear(na_cached_profile* c)
{
    na_cache_invalidate(c);
}

/* Serialises into `buf` (NUL-terminated). Returns the number of bytes written,
 * 0 when the buffer is too small. */
static inline NA_U32 na_cache_write(const na_cached_profile* c, char* buf, NA_U32 cap)
{
    NA_U32 used = 0, i;
    if (!c || !buf || cap < 64) return 0;
    buf[0] = '\0';
    na_cache_append_dec(buf, cap, &used, "nzl_profile_cache", NA_CACHE_FORMAT_VERSION);
    na_cache_append_hex(buf, cap, &used, "build_size", c->build_size);
    na_cache_append_hex(buf, cap, &used, "build_timestamp", c->build_timestamp);
    na_cache_append(buf, cap, &used, "build_sha256=");
    na_cache_append(buf, cap, &used, c->build_sha);
    na_cache_append(buf, cap, &used, "\n");
    na_cache_append_hex(buf, cap, &used, "flags", c->flags);
    if (c->flags & NA_CACHE_HAS_TYPES) {
        for (i = 0; i < NA_CACHE_TYPE_SLOTS; ++i) {
            char key[16];
            NA_U32 k = 0;
            key[k++] = 't';
            key[k++] = 'y';
            key[k++] = 'p';
            key[k++] = 'e';
            key[k++] = (char)('0' + i);
            key[k] = '\0';
            na_cache_append_hex(buf, cap, &used, key, c->type_rva[i]);
        }
    }
    if (c->flags & NA_CACHE_HAS_CLASS_NAME) {
        na_cache_append_hex(buf, cap, &used, "class_name_off", c->class_name_off);
        na_cache_append_hex(buf, cap, &used, "class_name_evidence", c->class_name_evidence);
    }
    if (c->flags & NA_CACHE_HAS_FIELDS) {
        na_cache_append_hex(buf, cap, &used, "field_array_off", c->field_array_off);
        na_cache_append_hex(buf, cap, &used, "field_stride", c->field_stride);
        na_cache_append_hex(buf, cap, &used, "field_name_off", c->field_name_off);
        na_cache_append_hex(buf, cap, &used, "field_offset_off", c->field_offset_off);
        na_cache_append_hex(buf, cap, &used, "field_evidence", c->field_evidence);
    }
    if (c->flags & NA_CACHE_HAS_CHAIN) {
        for (i = 0; i < NA_CACHE_CHAIN_SLOTS; ++i) {
            char key[16];
            NA_U32 k = 0;
            key[k++] = 'c';
            key[k++] = 'h';
            key[k++] = 'a';
            key[k++] = 'i';
            key[k++] = 'n';
            key[k++] = (char)('0' + i);
            key[k] = '\0';
            na_cache_append_hex(buf, cap, &used, key, (NA_U64)(NA_U32)c->chain[i]);
        }
        na_cache_append_hex(buf, cap, &used, "chain_resolved", c->chain_resolved);
    }
    if (used + 1 >= cap) {
        buf[0] = '\0';
        return 0;
    }
    return used;
}

/* Parses a cache. Returns 1 only for a complete, well-formed, correctly
 * versioned file; anything else leaves *out cleared. */
static inline int na_cache_read(const char* text, NA_U32 len, na_cached_profile* out)
{
    NA_U32 pos = 0;
    int saw_version = 0;
    if (!text || !out || !len || len > NA_CACHE_MAX_BYTES) return 0;
    na_cache_clear(out);
    while (pos < len) {
        NA_U32 line_end = pos, eq = 0;
        NA_U32 key_len, value_len;
        NA_U64 value = 0;
        while (line_end < len && text[line_end] != '\n' && text[line_end] != '\r') ++line_end;
        {
            NA_U32 e = pos;
            while (e < line_end && text[e] != '=') ++e;
            eq = e;
        }
        if (eq > pos && eq < line_end) {
            const char* key = text + pos;
            const char* val = text + eq + 1;
            key_len = eq - pos;
            value_len = line_end - eq - 1;
            if (na_cache_key_is(key, key_len, "nzl_profile_cache")) {
                if (!na_cache_parse_u64(val, value_len, &value) ||
                    value != NA_CACHE_FORMAT_VERSION) {
                    na_cache_clear(out);
                    return 0;
                }
                saw_version = 1;
            } else if (na_cache_key_is(key, key_len, "build_size")) {
                if (!na_cache_parse_u64(val, value_len, &out->build_size)) goto bad;
            } else if (na_cache_key_is(key, key_len, "build_timestamp")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->build_timestamp = (NA_U32)value;
            } else if (na_cache_key_is(key, key_len, "build_sha256")) {
                NA_U32 i;
                if (value_len >= NA_CACHE_SHA_HEX + 1) goto bad;
                for (i = 0; i < value_len; ++i) {
                    const char c = val[i];
                    const int hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                                    (c >= 'A' && c <= 'F');
                    if (!hex) goto bad;
                    out->build_sha[i] = c;
                }
                out->build_sha[value_len] = '\0';
            } else if (na_cache_key_is(key, key_len, "flags")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->flags = (NA_U32)value;
            } else if (key_len == 5 && key[0] == 't' && key[1] == 'y' && key[2] == 'p' &&
                       key[3] == 'e' && key[4] >= '0' &&
                       key[4] < (char)('0' + NA_CACHE_TYPE_SLOTS)) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->type_rva[(NA_U32)(key[4] - '0')] = value;
            } else if (key_len == 6 && key[0] == 'c' && key[1] == 'h' && key[2] == 'a' &&
                       key[3] == 'i' && key[4] == 'n' && key[5] >= '0' &&
                       key[5] < (char)('0' + NA_CACHE_CHAIN_SLOTS)) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                if (value > 0x4000u) goto bad;   /* not a field offset */
                out->chain[(NA_U32)(key[5] - '0')] = (NA_I32)value;
            } else if (na_cache_key_is(key, key_len, "class_name_off")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->class_name_off = (NA_U32)value;
            } else if (na_cache_key_is(key, key_len, "class_name_evidence")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->class_name_evidence = (NA_U32)value;
            } else if (na_cache_key_is(key, key_len, "field_array_off")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->field_array_off = (NA_U32)value;
            } else if (na_cache_key_is(key, key_len, "field_stride")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->field_stride = (NA_U32)value;
            } else if (na_cache_key_is(key, key_len, "field_name_off")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->field_name_off = (NA_U32)value;
            } else if (na_cache_key_is(key, key_len, "field_offset_off")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->field_offset_off = (NA_U32)value;
            } else if (na_cache_key_is(key, key_len, "field_evidence")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->field_evidence = (NA_U8)value;
            } else if (na_cache_key_is(key, key_len, "chain_resolved")) {
                if (!na_cache_parse_u64(val, value_len, &value)) goto bad;
                out->chain_resolved = (NA_U32)value;
            }
        }
        pos = line_end;
        while (pos < len && (text[pos] == '\n' || text[pos] == '\r')) ++pos;
    }
    if (!saw_version) {
        na_cache_clear(out);
        return 0;
    }
    /* A cache with a build key but no body is not usable; a body without a key
     * cannot be validated and is dropped as well. */
    if (!out->build_size && !out->build_sha[0]) {
        na_cache_clear(out);
        return 0;
    }
    return 1;
bad:
    na_cache_clear(out);
    return 0;
}

/* True when the cache was produced for exactly this GameAssembly.
 *
 * The SHA-256 is the strongest key but it is not always available: the profile
 * check returns FILE_SIZE_MISMATCH before it hashes anything, which is precisely
 * the moment a cache matters. So the key is (size, PE TimeDateStamp) and the SHA
 * is used when both sides have one. Any field that both sides know must match;
 * a mismatch on any of them rejects the whole cache. */
static inline int na_cache_matches_build(const na_cached_profile* c, NA_U64 file_size,
                                         const char* sha_hex, NA_U32 time_date_stamp)
{
    NA_U32 i;
    int sha_ok = 0, size_ok = 0, stamp_ok = 0;
    if (!c) return 0;
    /* Every field both sides know must agree; any disagreement is fatal. */
    if (c->build_size && file_size) {
        if (c->build_size != file_size) return 0;
        size_ok = 1;
    }
    if (c->build_timestamp && time_date_stamp) {
        if (c->build_timestamp != time_date_stamp) return 0;
        stamp_ok = 1;
    }
    if (c->build_sha[0] && sha_hex && sha_hex[0]) {
        for (i = 0; i < NA_CACHE_SHA_HEX; ++i) {
            char a = c->build_sha[i];
            char b = sha_hex[i];
            if (a >= 'A' && a <= 'F') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'F') b = (char)(b - 'A' + 'a');
            if (a != b) return 0;
        }
        sha_ok = 1;
    }
    /* Accept on the strongest available key only: the SHA alone is enough, size
     * and TimeDateStamp together are enough, size alone is not - a repack that
     * keeps the size would otherwise reuse another build's offsets. */
    return sha_ok || (size_ok && stamp_ok);
}

/* Why a cache was refused, for the log line. Same rules as the check above; the
 * point is that "the cache did not apply" never appears without a reason. */
static inline const char* na_cache_mismatch_reason(const na_cached_profile* c,
                                                   NA_U64 file_size, const char* sha_hex,
                                                   NA_U32 time_date_stamp)
{
    NA_U32 i;
    int sha_ok = 0, size_ok = 0, stamp_ok = 0;
    if (!c) return "no cache";
    if (c->build_size && file_size) {
        if (c->build_size != file_size) return "GameAssembly size differs";
        size_ok = 1;
    }
    if (c->build_timestamp && time_date_stamp) {
        if (c->build_timestamp != time_date_stamp) return "PE TimeDateStamp differs";
        stamp_ok = 1;
    }
    if (c->build_sha[0] && sha_hex && sha_hex[0]) {
        for (i = 0; i < NA_CACHE_SHA_HEX; ++i) {
            char a = c->build_sha[i];
            char b = sha_hex[i];
            if (a >= 'A' && a <= 'F') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'F') b = (char)(b - 'A' + 'a');
            if (a != b) return "GameAssembly sha256 differs";
        }
        sha_ok = 1;
    }
    if (sha_ok) return "matched by sha256";
    if (size_ok && stamp_ok) return "matched by size and timestamp";
    if (size_ok) return "size matches but no sha256/TimeDateStamp to confirm it";
    return "no build key in common";
}

#endif /* NZL_NA_PROFILE_CACHE_H */
