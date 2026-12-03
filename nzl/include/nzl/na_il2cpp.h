/* NZL Studio — IL2CPP class anchors measured from the binary itself.
 *
 * WHY THIS FILE EXISTS
 *
 * Rounds 15 and 16 both tried to recover the Il2CppClass pointers by brute
 * force: walk the loaded GameAssembly image, collect every qword that looks
 * like a heap pointer, read klass+name_off for each, and hope a name matches.
 * On a 148 MB image that is 36 000 page reads through the driver, it depends
 * on guessing the name field offset, and it produced both
 *
 *   [classes] relocation: 0 class pointers reachable from the image
 *
 * and a 600-candidate budget that ran out before the correct slot.
 *
 * The class objects do not have to be searched for at all. GameAssembly.dll
 * exports the IL2CPP runtime API, and several of those exports are one-line
 * getters over exactly the structures needed here:
 *
 *   il2cpp_class_get_name(klass)          -> klass->name          (field offset)
 *   il2cpp_image_get_name(image)          -> image->name          (field offset)
 *   il2cpp_image_get_class(image, index)  -> image->types[index]  (array offset)
 *   il2cpp_image_get_class_count(image)   -> image->typeCount     (count offset)
 *   il2cpp_domain_get()                   -> s_domain global      (rip-relative)
 *
 * Decoding those stubs yields the Il2CppClass::name offset *of this build*
 * instead of 0x10/0x08/0x18 from a forum post, and from the domain the walk is
 * exact and needs no scan:
 *
 *   domain -> assemblies[] -> assembly->image
 *          -> image->name == "Assembly-CSharp.dll"
 *          -> image->types[] -> klass->name == wanted
 *
 * Every measurement is decoded from machine code or verified against the
 * game's own strings, every loop has a hard bound, and when a step cannot be
 * measured the function says which one in `why` and leaves the caller's value
 * untouched. Unmeasured stays distinguishable from measured-zero.
 *
 * The last piece is the inverse: the profile stores slot RVAs (the address of
 * the `Il2CppClass* Foo_TypeInfo` global, which is what Il2CppDumper's
 * script.json prints). Those globals live in the writable sections the PE
 * header already gave us, so one bounded pass turns found klasses back into
 * paste-ready RVAs for game_profile.h.
 *
 * Header-only, C11, no allocation, no libc I/O — same contract as
 * na_pebwalk.h / na_klass.h: the host tests drive it against synthetic memory,
 * the Windows overlay drives it against a live process, nothing else changes.
 */
#ifndef NZL_NA_IL2CPP_H
#define NZL_NA_IL2CPP_H

#include "na_validate.h"

#define NA_IL2CPP_PAGE                 4096u
#define NA_IL2CPP_MAX_SECTIONS         16u
#define NA_IL2CPP_MAX_CLASSES          8u
#define NA_IL2CPP_MAX_NAME             96u
#define NA_IL2CPP_MAX_EXPORT_NAME      160u
#define NA_IL2CPP_MAX_EXPORTS          65536u
#define NA_IL2CPP_CODE_BYTES           64u
#define NA_IL2CPP_MAX_TYPES            131072u
#define NA_IL2CPP_THUNK_HOPS           4u
#define NA_IL2CPP_OFFSET_LIMIT         0x4000u
#define NA_IL2CPP_SCN_MEM_WRITE        0x80000000u
#define NA_IL2CPP_SCN_MEM_EXECUTE      0x20000000u

/* Evidence level attached to every measured value, so the log can say how a
 * number was obtained and a caller can refuse an unmeasured one. */
#define NA_IL2CPP_EV_NONE              0u
#define NA_IL2CPP_EV_EXPORT_DECODE     1u  /* decoded from the exported stub */
#define NA_IL2CPP_EV_PROBE             2u  /* verified against target memory */

typedef int (*na_il2cpp_read_fn)(void* ctx, NA_U64 va, void* out, NA_U32 size);

typedef long long na_il2cpp_i64;

typedef struct na_il2cpp_section {
    NA_U32 va;
    NA_U32 vsize;
    NA_U32 characteristics;
} na_il2cpp_section;

typedef struct na_il2cpp_pe {
    NA_U32 size_of_image;
    /* COFF TimeDateStamp: cheap build identity that is readable even when the
     * file on disk can no longer be hashed (an update in progress). */
    NA_U32 time_date_stamp;
    NA_U32 export_rva;
    NA_U32 export_size;
    NA_U32 num_sections;
    NA_U32 image_base_hint;   /* 0: sections are RVAs of the supplied base */
    na_il2cpp_section sections[NA_IL2CPP_MAX_SECTIONS];
} na_il2cpp_pe;

typedef struct na_il2cpp_layout {
    NA_U32 class_name_off;         /* Il2CppClass::name                  */
    NA_U32 image_name_off;         /* Il2CppImage::name                  */
    NA_U32 image_types_off;        /* Il2CppImage::types (Il2CppClass**) */
    NA_U32 image_type_count_off;   /* Il2CppImage::typeCount             */
    NA_U32 assembly_image_off;     /* Il2CppAssembly::image              */
    NA_U32 domain_assemblies_off;  /* Il2CppDomain::assemblies           */
    NA_U32 domain_assembly_count_off;
    NA_U64 domain_global_va;       /* global holding Il2CppDomain*       */
    NA_U64 domain_va;
    NA_U64 image_va;
    /* Why the last image lookup stopped: 1 = no domain, 2 = domain unreadable,
     * 3 = walked everything and no image carried the wanted name. Kept as a
     * number so a retry can be skipped instead of repeating a 45 s scan that
     * already walked every page. */
    NA_U8  image_fail;
    /* Set when the getter resolved but decoded to +0: the stub's prologue is
     * not `mov reg,[rcx+disp]` in this build, so the offset is unknown - not
     * zero - and has to be probed. Il2CppImage starts with an imageDefinition
     * pointer, so +0x0 is never the name. */
    NA_U8  image_name_decode_zero;
    NA_U8  types_decode_zero;
    NA_U8  class_name_evidence;
    NA_U8  image_name_evidence;
    NA_U8  types_evidence;
    NA_U8  image_found;
    NA_U32 exports_found;          /* how many of the five exports resolved */
    /* Of those, how many actually decoded to a field offset. `exports 3/5`
     * counted the domain read as a measurement; a build whose getters do not
     * start with `mov` tallied 3/5 while every field offset stayed 0, which
     * then looked like `name at +0x0` - i.e. like a moved field rather than
     * like a stub this decoder cannot read. */
    NA_U32 exports_decode_ok;
    NA_U32 reads_used;
} na_il2cpp_layout;

/* ---- tiny string helpers (no libc; usable from any TU) ---------------- */

static inline void na_il2cpp_str_set(char* dst, NA_U32 cap, const char* src)
{
    NA_U32 i = 0;
    if (!dst || !cap) return;
    if (src) {
        while (src[i] && i + 1 < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static inline void na_il2cpp_str_cat(char* dst, NA_U32 cap, const char* src)
{
    NA_U32 i = 0;
    if (!dst || !cap || !src) return;
    while (i < cap && dst[i]) i++;
    if (i + 1 >= cap) return;
    na_il2cpp_str_set(dst + i, cap - i, src);
}

static inline int na_il2cpp_streq(const char* a, const char* b)
{
    NA_U32 i = 0;
    if (!a || !b) return 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == '\0' && b[i] == '\0';
}

/* ---- little-endian loads ---------------------------------------------- */

static inline NA_U32 na_il2cpp_u16(const NA_U8* p)
{
    return (NA_U32)p[0] | ((NA_U32)p[1] << 8);
}

static inline NA_U32 na_il2cpp_u32(const NA_U8* p)
{
    return (NA_U32)p[0] | ((NA_U32)p[1] << 8) | ((NA_U32)p[2] << 16) |
           ((NA_U32)p[3] << 24);
}

static inline NA_U64 na_il2cpp_u64(const NA_U8* p)
{
    return (NA_U64)na_il2cpp_u32(p) | ((NA_U64)na_il2cpp_u32(p + 4) << 32);
}

/* base + signed 32-bit displacement, two's complement safe. */
static inline NA_U64 na_il2cpp_add_rel(NA_U64 at, NA_I32 rel)
{
    return at + (NA_U64)(na_il2cpp_i64)rel;
}

/* A pointer worth spending a read on: canonical user address, 8-byte
 * aligned, above the first 64 KB where no managed object ever lives. */
static inline int na_il2cpp_heap_ptr(NA_U64 v)
{
    return v > 0x10000ull && v < NA_USER_LIMIT && (v & 7u) == 0;
}

/* Printable ASCII text up to NUL, at least NA_KLASS-style two characters.
 * A byte outside 0x20..0x7E means "not a class name". */
/* Длина printable-строки, либо 0.
 *
 * Раньше здесь принимались только 0x20..0x7E, и живой скан 2026-12-02 честно
 * вернул по этому правилу "MO3", "J}U", "b]3": дело было не в том, что имена
 * нечитаемы, а в том, что обычные TypeInfo-slot'ы (delegate, generic instance,
 * array) указывают на классы, чей name - синтетический ("<>c", "$B", ""), а
 * рядом лежит что угодно. Отбелить это нельзя - можно только расширить
 * множество байтов, которые вообще считаются текстом, и требовать больше двух
 * символов. Имена настоящих классов Il2CppASCII: буквы, цифры, ` _ . < > $ - +.
 * Управляющие байты по-прежнему означают "это не строка". */
static inline NA_U32 na_il2cpp_text_len(const char* text, NA_U32 size)
{
    NA_U32 n = 0;
    if (!text) return 0;
    while (n < size && text[n]) {
        const unsigned char c = (unsigned char)text[n];
        if (c < 0x20 || c > 0x7E) return 0;
        n++;
    }
    return n >= 2u ? n : 0;
}

/* То же, но для отбора имён в скане: допускает символы, которые реально
 * встречаются в именах Il2Cpp-классов и полей, и требует не меньше трёх
 * символов, чтобы "MO3" и "J}U" классами не считались. */
static inline NA_U32 na_il2cpp_ident_len(const char* text, NA_U32 size, NA_U32 min_len)
{
    NA_U32 n = 0;
    NA_U8 has_alnum = 0;
    if (!text) return 0;
    while (n < size && text[n]) {
        const unsigned char c = (unsigned char)text[n];
        const int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                       (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '<' ||
                       c == '>' || c == '$' || c == '`' || c == '-' || c == '+' || c == ' ';
        if (!ok) return 0;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            has_alnum = 1;
        n++;
    }
    if (n < (min_len ? min_len : 1u) || !has_alnum) return 0;
    return n;
}


/* ---- PE header -------------------------------------------------------- */

/* Parses DOS/NT(PE32+)/optional/data directories/section table.
 * Returns 1 on success; on failure returns 0, zeroes *pe and writes a short
 * reason into `why`. */
static inline int na_il2cpp_pe_parse(na_il2cpp_read_fn read, void* ctx, NA_U64 base,
                                     na_il2cpp_pe* pe, char* why, NA_U32 why_len)
{
    NA_U8 dos[0x40];
    NA_U8 nt[0x18 + 0x240];
    NA_U8 sec[NA_IL2CPP_MAX_SECTIONS * 40u];
    NA_U32 e_lfanew, opt_size, num_sections, opt_off, dd_off, i, n;

    if (why && why_len) why[0] = '\0';
    if (pe) {
        pe->size_of_image = 0;
        pe->time_date_stamp = 0;
        pe->export_rva = 0;
        pe->export_size = 0;
        pe->num_sections = 0;
        pe->image_base_hint = 0;
        for (i = 0; i < NA_IL2CPP_MAX_SECTIONS; ++i) {
            pe->sections[i].va = 0;
            pe->sections[i].vsize = 0;
            pe->sections[i].characteristics = 0;
        }
    }
    if (!read || !pe) {
        na_il2cpp_str_set(why, why_len, "PE: no reader");
        return 0;
    }
    if (!na_user_range(base, 0x1000)) {
        na_il2cpp_str_set(why, why_len, "PE: base outside user range");
        return 0;
    }
    if (!read(ctx, base, dos, sizeof(dos))) {
        na_il2cpp_str_set(why, why_len, "PE: DOS header unreadable");
        return 0;
    }
    if (dos[0] != 'M' || dos[1] != 'Z') {
        na_il2cpp_str_set(why, why_len, "PE: no MZ signature");
        return 0;
    }
    e_lfanew = na_il2cpp_u32(dos + 0x3C);
    if (e_lfanew < 0x40u || e_lfanew > 0x10000u) {
        na_il2cpp_str_set(why, why_len, "PE: e_lfanew out of range");
        return 0;
    }
    if (!read(ctx, base + e_lfanew, nt, sizeof(nt))) {
        na_il2cpp_str_set(why, why_len, "PE: NT headers unreadable");
        return 0;
    }
    if (nt[0] != 'P' || nt[1] != 'E' || nt[2] || nt[3]) {
        na_il2cpp_str_set(why, why_len, "PE: no PE signature");
        return 0;
    }
    num_sections = na_il2cpp_u16(nt + 4 + 2);
    opt_size = na_il2cpp_u16(nt + 4 + 16);
    if (num_sections == 0 || num_sections > NA_IL2CPP_MAX_SECTIONS) {
        na_il2cpp_str_set(why, why_len, "PE: section count unusable");
        return 0;
    }
    if (opt_size < 0x70u || opt_size > 0x200u) {
        na_il2cpp_str_set(why, why_len, "PE: optional header size unusable");
        return 0;
    }
    opt_off = 4 + 20;
    if (na_il2cpp_u16(nt + opt_off) != 0x20Bu) {
        na_il2cpp_str_set(why, why_len, "PE: not PE32+ (x64)");
        return 0;
    }
    pe->time_date_stamp = na_il2cpp_u32(nt + 4 + 4);   /* FileHeader.TimeDateStamp */
    pe->size_of_image = na_il2cpp_u32(nt + opt_off + 56);
    if (pe->size_of_image < 0x1000u || pe->size_of_image > 0x40000000u) {
        na_il2cpp_str_set(why, why_len, "PE: SizeOfImage out of range");
        pe->size_of_image = 0;
        return 0;
    }
    /* Data directory array starts at optional header + 112 for PE32+;
     * entry 0 is the export directory. */
    dd_off = opt_off + 112;
    if (dd_off + 8u <= opt_off + opt_size) {
        pe->export_rva = na_il2cpp_u32(nt + dd_off);
        pe->export_size = na_il2cpp_u32(nt + dd_off + 4);
    }
    if (pe->export_rva >= pe->size_of_image) {
        pe->export_rva = 0;
        pe->export_size = 0;
    }
    n = num_sections * 40u;
    if (!read(ctx, base + e_lfanew + 4 + 20 + opt_size, sec, n)) {
        na_il2cpp_str_set(why, why_len, "PE: section table unreadable");
        return 0;
    }
    for (i = 0; i < num_sections; ++i) {
        na_il2cpp_section* s = &pe->sections[i];
        const NA_U8* raw = sec + i * 40u;
        s->vsize = na_il2cpp_u32(raw + 8);
        s->va = na_il2cpp_u32(raw + 12);
        s->characteristics = na_il2cpp_u32(raw + 36);
        if (!s->va || s->va >= pe->size_of_image) {
            s->va = 0;
            s->vsize = 0;
        } else if (s->vsize > pe->size_of_image - s->va) {
            s->vsize = pe->size_of_image - s->va;
        }
    }
    pe->num_sections = num_sections;
    return 1;
}

/* VA of one export by name. The name pointer table is read in 4 KiB pages
 * with a one-page cache: export names are packed together, so the cache hits
 * for nearly every entry and the lookup costs a handful of reads instead of
 * one per name. */
static inline int na_il2cpp_export_va(na_il2cpp_read_fn read, void* ctx, NA_U64 base,
                                      const na_il2cpp_pe* pe, const char* want,
                                      NA_U64* out_va)
{
    NA_U8 dir[40];
    NA_U8 page[NA_IL2CPP_PAGE];
    NA_U32 funcs_rva, names_rva, ords_rva, count, funcs_count, i;
    NA_U64 cached_page = 0;

    if (out_va) *out_va = 0;
    if (!read || !pe || !want || !out_va) return 0;
    if (!pe->export_rva || !pe->export_size) return 0;
    if (!read(ctx, base + pe->export_rva, dir, sizeof(dir))) return 0;
    (void)na_il2cpp_u32(dir + 16);        /* OrdinalBase: not needed, the
                                           * ordinal table already indexes
                                           * AddressOfFunctions directly */
    count = na_il2cpp_u32(dir + 24);            /* NumberOfNames   */
    funcs_count = na_il2cpp_u32(dir + 20);      /* NumberOfFunctions */
    funcs_rva = na_il2cpp_u32(dir + 28);        /* AddressOfFunctions */
    names_rva = na_il2cpp_u32(dir + 32);        /* AddressOfNames     */
    ords_rva = na_il2cpp_u32(dir + 36);         /* AddressOfNameOrdinals */
    if (!count || count > NA_IL2CPP_MAX_EXPORTS) return 0;
    if (!funcs_rva || !names_rva || !ords_rva) return 0;
    if (names_rva >= pe->size_of_image || funcs_rva >= pe->size_of_image ||
        ords_rva >= pe->size_of_image)
        return 0;

    for (i = 0; i < count; ++i) {
        NA_U8 raw[4];
        NA_U32 name_rva, in_page, k;
        NA_U64 page_base;
        char text[NA_IL2CPP_MAX_EXPORT_NAME];

        if (!read(ctx, base + names_rva + i * 4u, raw, sizeof(raw))) return 0;
        name_rva = na_il2cpp_u32(raw);
        if (!name_rva || name_rva >= pe->size_of_image) continue;
        page_base = base + (name_rva & ~(NA_IL2CPP_PAGE - 1u));
        if (page_base != cached_page) {
            if (!read(ctx, page_base, page, NA_IL2CPP_PAGE)) continue;
            cached_page = page_base;
        }
        in_page = name_rva & (NA_IL2CPP_PAGE - 1u);
        if (in_page + NA_IL2CPP_MAX_EXPORT_NAME > NA_IL2CPP_PAGE) continue;
        for (k = 0; k + 1 < NA_IL2CPP_MAX_EXPORT_NAME; ++k) {
            text[k] = (char)page[in_page + k];
            if (!text[k]) break;
        }
        text[NA_IL2CPP_MAX_EXPORT_NAME - 1] = '\0';
        if (!na_il2cpp_streq(text, want)) continue;
        {
            NA_U8 ord_bytes[2];
            NA_U8 func_bytes[4];
            NA_U32 ordinal, func_rva;
            if (!read(ctx, base + ords_rva + i * 2u, ord_bytes, sizeof(ord_bytes)))
                return 0;
            ordinal = na_il2cpp_u16(ord_bytes);
            if (ordinal >= funcs_count) continue;
            if (!read(ctx, base + funcs_rva + ordinal * 4u, func_bytes, sizeof(func_bytes)))
                return 0;
            func_rva = na_il2cpp_u32(func_bytes);
            if (!func_rva || func_rva >= pe->size_of_image) return 0;
            *out_va = base + func_rva;
            return 1;
        }
    }
    return 0;
}

/* ---- stub decoding ---------------------------------------------------- */

static inline int na_il2cpp_read_code(na_il2cpp_read_fn read, void* ctx, NA_U64 va,
                                      NA_U8* code)
{
    if (!read || !code) return 0;
    if (!na_user_range(va, NA_IL2CPP_CODE_BYTES)) return 0;
    return read(ctx, va, code, NA_IL2CPP_CODE_BYTES);
}

/* Follows `jmp rel32` (E9) and `jmp qword ptr [rip+disp32]` (FF 25) thunks so
 * the decoder sees real code. Returns 1 with *out_va and the code bytes at the
 * final address, or 0 when the very first bytes are already code (which is not
 * an error: *out_va is then the input address and `code` holds its bytes). */
static inline int na_il2cpp_resolve_stub(na_il2cpp_read_fn read, void* ctx, NA_U64 va,
                                        NA_U64* out_va, NA_U8* code)
{
    NA_U32 hop;
    NA_U64 at = va;
    if (!read || !out_va || !code) return 0;
    for (hop = 0; hop < NA_IL2CPP_THUNK_HOPS; ++hop) {
        NA_U64 target;
        if (!na_il2cpp_read_code(read, ctx, at, code)) return 0;
        if (code[0] == 0xE9u) {
            target = na_il2cpp_add_rel(at + 5u, (NA_I32)na_il2cpp_u32(code + 1));
        } else if (code[0] == 0xFFu && code[1] == 0x25u) {
            NA_U8 slot[8];
            const NA_U64 slot_va = na_il2cpp_add_rel(at + 6u, (NA_I32)na_il2cpp_u32(code + 2));
            if (!read(ctx, slot_va, slot, sizeof(slot))) return 0;
            target = na_il2cpp_u64(slot);
        } else {
            *out_va = at;
            return 1;
        }
        if (!target || !na_user_range(target, 16)) return 0;
        at = target;
    }
    *out_va = at;
    return na_il2cpp_read_code(read, ctx, at, code);
}

/* First `mov r64/eax, [rcx + disp]` in a stub:
 *   48 8B 41 10            mov rax, [rcx+0x10]
 *   48 8B 81 10 00 00 00   mov rax, [rcx+0x10]
 *   48 8B 01               mov rax, [rcx]
 *   8B 41 18               mov eax, [rcx+0x18]
 *   any REX prefix is accepted (4C 8B 41 08 -> mov r8, [rcx+0x08]).
 * Scanning stops at the first `ret` so an immediate cannot be mistaken for an
 * opcode deeper in the function. Returns 1 and the displacement, else 0. */
static inline int na_il2cpp_decode_field(const NA_U8* code, NA_U32 size, NA_U32* out_off)
{
    NA_U32 i;
    if (out_off) *out_off = 0;
    if (!code || !out_off) return 0;
    for (i = 0; i + 2 < size; ++i) {
        NA_U32 j = i;
        NA_U8 op, modrm;
        if (code[j] == 0xC3u) return 0;                 /* ret  */
        if (code[j] == 0xC2u && j + 2 < size) return 0u; /* ret imm16 */
        if (code[j] >= 0x40u && code[j] <= 0x4Fu) {
            j++;
            if (j + 1 >= size) return 0;
        }
        op = code[j];
        if (op != 0x8Bu) continue;
        modrm = code[j + 1];
        if ((modrm & 0xC7u) == 0x01u) {                 /* [rcx]        */
            *out_off = 0;
            return 1;
        }
        if ((modrm & 0xC7u) == 0x41u) {                 /* [rcx+disp8]  */
            if (j + 2 >= size) return 0;
            *out_off = (NA_U32)code[j + 2];
            return 1;
        }
        if ((modrm & 0xC7u) == 0x81u) {                 /* [rcx+disp32] */
            if (j + 5 >= size) return 0;
            *out_off = na_il2cpp_u32(code + j + 2);
            return 1;
        }
    }
    return 0;
}

/* `mov rax, [rip+disp32]` (48 8B 05), the shape of a singleton getter such as
 * il2cpp_domain_get(). Returns the VA of the global it reads. */
static inline int na_il2cpp_decode_rip_global(const NA_U8* code, NA_U32 size,
                                             NA_U64 func_va, NA_U64* out_va)
{
    NA_U32 i;
    if (out_va) *out_va = 0;
    if (!code || !out_va || size < 7) return 0;
    for (i = 0; i + 6 < size; ++i) {
        if (code[i] == 0xC3u) return 0;
        if (code[i] != 0x48u || code[i + 1] != 0x8Bu) continue;
        if ((code[i + 2] & 0xC7u) != 0x05u) continue;   /* mod=00 rm=101 */
        *out_va = na_il2cpp_add_rel(func_va + i + 7u, (NA_I32)na_il2cpp_u32(code + i + 3));
        return 1;
    }
    return 0;
}

/* Resolves one exported getter and decodes a field offset out of it. Returns 1
 * with *out_off (0 = field at +0, which is legal, so the return value — not
 * the offset — is the "measured" flag).
 *
 * `loaded` (may be NULL) tells the caller whether the decoded instruction really
 * loaded from memory. It matters because a stub that loads nothing (`xor
 * eax,eax; ret` on a compiler that constant-folds the result) produces the same
 * "+0" as a field that genuinely sits at offset 0, and only one of those two is
 * a measurement. Il2CppImage starts with imageDefinition and FieldInfo::name
 * lives at +0, so a blanket "reject +0" rule would be wrong for the second. */
static inline int na_il2cpp_export_field_ex(na_il2cpp_read_fn read, void* ctx, NA_U64 ga,
                                           const na_il2cpp_pe* pe, const char* export_name,
                                           NA_U32* out_off, NA_U64* out_stub_va,
                                           int* loaded)
{
    NA_U64 api_va = 0, code_va = 0;
    NA_U8 code[NA_IL2CPP_CODE_BYTES];
    if (out_off) *out_off = 0;
    if (out_stub_va) *out_stub_va = 0;
    if (loaded) *loaded = 0;
    if (!na_il2cpp_export_va(read, ctx, ga, pe, export_name, &api_va)) return 0;
    if (!na_il2cpp_resolve_stub(read, ctx, api_va, &code_va, code)) return 0;
    if (out_stub_va) *out_stub_va = code_va;
    if (!na_il2cpp_decode_field(code, NA_IL2CPP_CODE_BYTES, out_off)) return 0;
    if (*out_off > NA_IL2CPP_OFFSET_LIMIT) {
        *out_off = 0;
        return 0;
    }
    if (loaded) {
        /* `mov`/`movzx` opcodes are 0x8A/0x8B; anything else that reached here
         * came from na_il2cpp_decode_field, which only accepts 0x8B. Keep the
         * test explicit rather than assuming it. */
        NA_U32 i;
        for (i = 0; i + 1 < NA_IL2CPP_CODE_BYTES; ++i) {
            if (code[i] == 0xC3u) break;
            if (code[i] >= 0x40u && code[i] <= 0x4Fu && i + 1 < NA_IL2CPP_CODE_BYTES) {
                if (code[i + 1] == 0x8Bu || code[i + 1] == 0x8Au) { *loaded = 1; break; }
                continue;
            }
            if (code[i] == 0x8Bu || code[i] == 0x8Au) { *loaded = 1; break; }
        }
    }
    return 1;
}

/* Backwards-compatible wrapper: same behaviour, no load flag. */
static inline int na_il2cpp_export_field(na_il2cpp_read_fn read, void* ctx, NA_U64 ga,
                                        const na_il2cpp_pe* pe, const char* export_name,
                                        NA_U32* out_off, NA_U64* out_stub_va)
{
    return na_il2cpp_export_field_ex(read, ctx, ga, pe, export_name, out_off, out_stub_va,
                                     (int*)0);
}

/* Reads the string a class/image name field points at. */
static inline int na_il2cpp_read_name_field(na_il2cpp_read_fn read, void* ctx,
                                            NA_U64 object, NA_U32 name_off,
                                            char* out, NA_U32 out_len)
{
    NA_U8 raw[8];
    NA_U64 text_va;
    NA_U32 n;
    if (out && out_len) out[0] = '\0';
    if (!read || !out || out_len < 3) return 0;
    if (!object || object > 0xFFFFFFFFFFFFFFFFull - name_off) return 0;
    if (!read(ctx, object + name_off, raw, sizeof(raw))) return 0;
    text_va = na_il2cpp_u64(raw);
    if (!na_il2cpp_heap_ptr(text_va) && text_va <= 0x10000ull) return 0;
    if (!na_user_range(text_va, out_len - 1)) return 0;
    if (!read(ctx, text_va, out, out_len - 1)) return 0;
    out[out_len - 1] = '\0';
    n = na_il2cpp_text_len(out, out_len - 1);
    if (!n) {
        out[0] = '\0';
        return 0;
    }
    out[n] = '\0';
    return 1;
}

/* Exact match of two NUL-terminated ASCII strings, no libc. */
static inline int na_il2cpp_text_equal(const char* a, const char* b)
{
    NA_U32 i = 0;
    if (!a || !b) return 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

/* Where inside an Il2CppClass object the name pointer lives, found by reading.
 *
 * WHY THIS EXISTS: "Profile class check failed: Game" was the owner's whole
 * message after the 2026-12-01 patch, and it is the least informative failure in
 * the tool - it is printed both when the TypeInfo slot moved and when only
 * Il2CppClass::name moved, and those need opposite fixes. The slot can be
 * checked without any scan: read the class pointer from the profile's slot, then
 * try the small offsets a class object has ever used for its name and see which
 * one produces the expected string. That is a handful of reads and it either
 * recovers the session or names the real reason.
 *
 * Returns 1 and stores the matching offset in *out_off; 0 when no candidate
 * yields the expected name. Offsets above 0xFFF and zero are skipped: a class
 * object is a heap allocation, its name field is not at +0x10000. */
static inline int na_il2cpp_sweep_class_name_off(na_il2cpp_read_fn read, void* ctx,
                                                 NA_U64 class_va, const NA_U32* candidates,
                                                 NA_U32 count, const char* expected,
                                                 NA_U32* out_off)
{
    char text[NA_IL2CPP_MAX_NAME];
    NA_U32 i;
    if (out_off) *out_off = 0;
    if (!read || !class_va || !candidates || !expected || !expected[0]) return 0;
    for (i = 0; i < count; ++i) {
        if (!candidates[i] || candidates[i] > 0xFFFu) continue;
        if (!na_il2cpp_read_name_field(read, ctx, class_va, candidates[i], text, sizeof(text)))
            continue;
        if (na_il2cpp_text_equal(text, expected)) {
            if (out_off) *out_off = candidates[i];
            return 1;
        }
    }
    return 0;
}

/* The offsets worth trying, in the order they appear in IL2CPP builds: 0x10 is
 * the current profile value, 0x18 was measured on 2026-12-01 (round 17), 0x08
 * and 0x20+ are the neighbours nobody has needed yet. */
/* Reads a class object's name WITHOUT knowing where the name pointer lives.
 *
 * This is the scan-side twin of na_il2cpp_sweep_class_name_off(): the sweep asks
 * "which offset holds the name" about one class the caller trusts, this one asks
 * the same question about a class found by scanning, where nothing is trusted.
 * The header is read once per candidate and each candidate offset is followed as
 * a string pointer, so the cost is one read per candidate plus one per plausible
 * pointer - the reason the image scan can afford it.
 *
 * `expected` (may be NULL) selects what counts as success: when given, only an
 * exact match returns 1. When no candidate matches, the first printable name is
 * still returned in `out` with *out_off set and the return value 0, because
 * "offset +0x18 reads \"GameModel\"" is the sentence that ends these rounds.
 */
static inline int na_il2cpp_class_name_any(na_il2cpp_read_fn read, void* ctx, NA_U64 klass,
                                           const NA_U32* candidates, NA_U32 count,
                                           const char* expected, char* out, NA_U32 out_len,
                                           NA_U32* out_off)
{
    NA_U8 header[0x60];
    char text[NA_IL2CPP_MAX_NAME];
    NA_U32 i;
    NA_U32 best_off = 0, best_len = 0;
    if (out && out_len) out[0] = '\0';
    if (out_off) *out_off = 0;
    if (!read || !klass || !candidates || !out || out_len < 3) return 0;
    if (!read(ctx, klass, header, sizeof(header))) return 0;
    for (i = 0; i < count; ++i) {
        const NA_U32 off = candidates[i];
        NA_U64 text_va;
        NA_U32 n;
        if (off + 8u > sizeof(header)) continue;
        text_va = na_il2cpp_u64(header + off);
        /* Interned metadata strings are NOT 8-byte aligned (round 17: a real
         * name lived at 0x1F18D039A06), so alignment must not be required. */
        if (text_va <= 0x10000ull || text_va >= NA_USER_LIMIT) continue;
        if (!na_user_range(text_va, 2u)) continue;
        if (!read(ctx, text_va, text, sizeof(text) - 1u)) continue;
        text[sizeof(text) - 1u] = '\0';
        /* An identifier, not merely printable bytes: the live scan on
         * 2026-12-02 reported "MO3" and "J}U" as class names because a single
         * printable qword is far too cheap a test on a 150 MB image. */
        /* With an expected name, any identifier will do (the compare decides).
         * Without one, four characters: "MO3" survived the character filter on
         * the owner's 2026-12-02 run and was reported as a class name. */
        n = na_il2cpp_ident_len(text, sizeof(text) - 1u,
                                (expected && expected[0]) ? 1u : 4u);
        if (!n) continue;
        text[n] = '\0';
        if (expected && expected[0] && na_il2cpp_text_equal(text, expected)) {
            for (NA_U32 k = 0; k <= n && k < out_len; ++k) out[k] = text[k];
            if (out_off) *out_off = off;
            return 1;
        }
        /* No expected name (the scan): keep the LONGEST candidate rather than
         * the first one. On a real class the right offset holds a name of ten to
         * thirty characters; a neighbouring field that happens to point at a
         * short string wins the "first" contest but loses this one. */
        if (n > best_len) {
            best_len = n;
            best_off = off;
            for (NA_U32 k = 0; k <= n && k < out_len; ++k) out[k] = text[k];
            if (out_off) *out_off = off;
        }
    }
    return 0;
}

#define NA_IL2CPP_NAME_OFF_CANDIDATES 8u
static inline void na_il2cpp_name_off_candidates(NA_U32* out)
{
    if (!out) return;
    out[0] = 0x10u; out[1] = 0x18u; out[2] = 0x08u; out[3] = 0x20u;
    out[4] = 0x28u; out[5] = 0x30u; out[6] = 0x38u; out[7] = 0x40u;
}

/* ---- layout measurement ---------------------------------------------- */

/* Fills a layout from the exports alone: field offsets decoded out of the
 * getters plus the domain pointer taken from its global. Returns the number of
 * measurements obtained (0..5). Nothing is inferred when an export is missing;
 * `why` names the first step that did not work. */
static inline NA_U32 na_il2cpp_measure(na_il2cpp_read_fn read, void* ctx, NA_U64 ga,
                                       const na_il2cpp_pe* pe, na_il2cpp_layout* L,
                                       char* why, NA_U32 why_len)
{
    NA_U32 got = 0;
    NA_U64 stub = 0;

    if (why && why_len) why[0] = '\0';
    if (!read || !pe || !L) {
        na_il2cpp_str_set(why, why_len, "measure: bad arguments");
        return 0;
    }
    L->class_name_off = 0;
    L->image_name_off = 0;
    L->image_types_off = 0;
    L->image_type_count_off = 0;
    L->assembly_image_off = 0;
    L->domain_assemblies_off = 0;
    L->domain_assembly_count_off = 0;
    L->domain_global_va = 0;
    L->domain_va = 0;
    L->image_va = 0;
    L->class_name_evidence = NA_IL2CPP_EV_NONE;
    L->image_name_evidence = NA_IL2CPP_EV_NONE;
    L->types_evidence = NA_IL2CPP_EV_NONE;
    L->image_found = 0;
    L->image_fail = 0;
    L->image_name_decode_zero = 0;
    L->types_decode_zero = 0;
    L->exports_found = 0;
    L->exports_decode_ok = 0;
    L->reads_used = 0;

    if (na_il2cpp_export_field(read, ctx, ga, pe, "il2cpp_class_get_name",
                               &L->class_name_off, &stub)) {
        L->class_name_evidence = NA_IL2CPP_EV_EXPORT_DECODE;
        got++;
        L->exports_decode_ok++;
    }
    /* il2cpp_image_get_name decoding to +0x0 is not a measurement: it is a stub
     * whose prologue this decoder cannot read (a `ret` with no load, or a load
     * this decoder does not know, both end up as "field at +0"). Round 25f took
     * it as decoded, and the owner's 2026-12-02 19:36 run paid for it: the anchor
     * read Il2CppImage+0 as the name pointer and reported "domain walked, nothing
     * named Assembly-CSharp.dll" - a true sentence about a lookup that could
     * never succeed. In an Il2CppImage, +0x0 is imageDefinition, so leaving the
     * offset honest (unknown, to be probed) is also the correct layout. */
    {
        NA_U32 nm_off = 0;
        int nm_loaded = 0;
        if (na_il2cpp_export_field_ex(read, ctx, ga, pe, "il2cpp_image_get_name", &nm_off,
                                      &stub, &nm_loaded)) {
            got++;
            /* Two different failures look like this and only one of them was
             * true on 2026-12-02 19:36:
             *
             *  - `loaded == 0`: the stub loads nothing (`xor eax,eax; ret`), the
             *    decoder gives up, +0 means "no answer";
             *  - `loaded == 1` with displacement 0: the stub really does
             *    `mov rax,[rcx]`, i.e. it returns whatever is at Il2CppImage+0,
             *    which in Il2CppImage is imageDefinition - never a name.
             *
             * A verified local build shows the first form (`xor/ret` is rejected
             * by na_il2cpp_decode_field), so the live build most likely produced
             * the second: a `mov` from the start of the object. Either way +0 is
             * not an offset the name can live at, so it is recorded as a failed
             * decode and the layout is probed - but the log now says which of the
             * two it saw instead of leaving the next round guessing. */
            if (nm_off && !nm_loaded) {
                L->image_name_decode_zero = 2;   /* decoded, but loads nothing */
            } else if (nm_off) {
                L->image_name_off = nm_off;
                L->image_name_evidence = NA_IL2CPP_EV_EXPORT_DECODE;
                L->exports_decode_ok++;
            } else {
                L->image_name_decode_zero = 1;
            }
        }
    }
    /* Same rule for the types array: +0 is the decoder giving up, not a field at
     * the start of the image object. */
    {
        NA_U32 ty_off = 0;
        if (na_il2cpp_export_field(read, ctx, ga, pe, "il2cpp_image_get_class", &ty_off,
                                   &stub)) {
            got++;
            if (ty_off) {
                L->image_types_off = ty_off;
                L->types_evidence = NA_IL2CPP_EV_EXPORT_DECODE;
                L->exports_decode_ok++;
            } else {
                L->types_decode_zero = 1;
            }
        }
    }
    if (na_il2cpp_export_field(read, ctx, ga, pe, "il2cpp_image_get_class_count",
                               &L->image_type_count_off, &stub)) {
        got++;
        L->exports_decode_ok++;
    }

    /* il2cpp_domain_get() is `mov rax, [rip+disp]; ret` over s_domain. */
    {
        NA_U64 api_va = 0, code_va = 0, global = 0;
        NA_U8 code[NA_IL2CPP_CODE_BYTES];
        NA_U8 raw[8];
        if (na_il2cpp_export_va(read, ctx, ga, pe, "il2cpp_domain_get", &api_va) &&
            na_il2cpp_resolve_stub(read, ctx, api_va, &code_va, code) &&
            na_il2cpp_decode_rip_global(code, NA_IL2CPP_CODE_BYTES, code_va, &global) &&
            read(ctx, global, raw, sizeof(raw))) {
            NA_U64 domain = na_il2cpp_u64(raw);
            L->domain_global_va = global;
            if (na_il2cpp_heap_ptr(domain)) {
                L->domain_va = domain;
                got++;
            }
        }
    }

    L->exports_found = got;
    if (!got) {
        na_il2cpp_str_set(why, why_len, "measure: no IL2CPP export resolved "
                                        "(exports stripped or names changed)");
        return 0;
    }
    if (!L->domain_va) {
        na_il2cpp_str_set(why, why_len, "measure: il2cpp_domain_get did not yield "
                                        "a heap domain pointer");
        return got;
    }
    return got;
}

/* Finds Il2CppImage for `image_name` ("Assembly-CSharp.dll") by walking
 * domain -> assemblies[] -> assembly->image. Everything that has to be an
 * offset (domain_assemblies_off, assembly_image_off, and image_name_off when
 * the export decode failed) is discovered by trying candidates and requiring
 * the image *name string* to match, so a wrong offset cannot pass. Bounded:
 * <= 96 domain slots, <= 32 assemblies, <= 8+6 candidate offsets. */
static inline int na_il2cpp_find_image(na_il2cpp_read_fn read, void* ctx,
                                       na_il2cpp_layout* L, const char* image_name,
                                       char* why, NA_U32 why_len)
{
    static const NA_U32 k_name_offs[] = {0x00u, 0x08u, 0x10u, 0x18u, 0x20u, 0x28u};
    NA_U8 domain_buf[0x400];
    NA_U8 arr_buf[0x100];
    NA_U8 asm_buf[0x60];
    NA_U32 d_off, a_i, a_off, n_off, domain_len, pass;
    char text[NA_IL2CPP_MAX_NAME];
    /* "Assembly-CSharp.dll" asked for, "Assembly-CSharp" accepted. Built here so
     * both comparisons below are plain string compares. */
    char image_name_noext[NA_IL2CPP_MAX_NAME];
    {
        NA_U32 k = 0;
        while (image_name[k] && k + 1u < sizeof(image_name_noext)) {
            image_name_noext[k] = image_name[k];
            ++k;
        }
        if (k > 4u && image_name_noext[k - 4u] == '.' &&
            (image_name_noext[k - 3u] | 0x20) == 'd' &&
            (image_name_noext[k - 2u] | 0x20) == 'l' &&
            (image_name_noext[k - 1u] | 0x20) == 'l')
            k -= 4u;
        image_name_noext[k] = '\0';
    }

    if (why && why_len) why[0] = '\0';
    if (!read || !L || !image_name) return 0;
    L->image_fail = 0;
    if (!L->domain_va) {
        L->image_fail = 1;
        na_il2cpp_str_set(why, why_len, "image: no domain pointer");
        return 0;
    }
    /* The domain object may sit at the end of a page; a 1 KiB read can fail
     * where 64 bytes succeed, and a failed read here would look exactly like
     * "no assemblies". Shrink instead of giving up. */
    {
        NA_U32 probe = sizeof(domain_buf);
        while (probe >= 0x40u) {
            if (read(ctx, L->domain_va, domain_buf, probe)) break;
            probe /= 4u;
        }
        if (probe < 0x40u) {
            L->image_fail = 2;
            na_il2cpp_str_set(why, why_len, "image: domain unreadable");
            return 0;
        }
        domain_len = probe;
    }
    /* Pass 1 trusts the offset decoded from il2cpp_image_get_name. If that
     * decoder picked the wrong field (Il2CppImage holds `name` and `nameNoExt`
     * eight bytes apart, and either stub can be optimised into a plain load),
     * pass 2 tries every known layout. The image *name string* is what decides,
     * so a wrong pass-1 offset cannot produce a false match here. */
    /* Pass 0: trust the decoded offset to `name`. Pass 1: every known layout,
     * strict `name`. Pass 2: every known layout, `name` OR `nameNoExt` - last
     * resort, because the two fields are eight bytes apart and a build may only
     * expose the extension-less one. Layout E in the tests pins passes 0-1 to
     * the strict name so a wrong decode is still corrected rather than accepted. */
    for (pass = 0; pass < 3u; ++pass) {
        const int trust_decode = (pass == 0u);
        const int allow_noext = (pass == 2u);
        if (trust_decode && L->image_name_evidence != NA_IL2CPP_EV_EXPORT_DECODE)
            continue;   /* nothing decoded: go straight to the probe pass */
        for (d_off = 0; d_off + 8u <= domain_len; d_off += 8u) {
            const NA_U64 arr = na_il2cpp_u64(domain_buf + d_off);
            if (!na_il2cpp_heap_ptr(arr)) continue;
            if (!read(ctx, arr, arr_buf, sizeof(arr_buf))) continue;
            for (a_i = 0; a_i < sizeof(arr_buf) / 8u; ++a_i) {
                const NA_U64 asm_va = na_il2cpp_u64(arr_buf + a_i * 8u);
                if (!na_il2cpp_heap_ptr(asm_va)) continue;
                if (!read(ctx, asm_va, asm_buf, sizeof(asm_buf))) continue;
                for (a_off = 0; a_off + 8u <= sizeof(asm_buf); a_off += 8u) {
                    const NA_U64 img = na_il2cpp_u64(asm_buf + a_off);
                    if (!na_il2cpp_heap_ptr(img)) continue;
                    for (n_off = 0; n_off < sizeof(k_name_offs) / sizeof(k_name_offs[0]);
                         ++n_off) {
                        const NA_U32 cand = k_name_offs[n_off];
                        if (trust_decode && cand != L->image_name_off) continue;
                        if (!na_il2cpp_read_name_field(read, ctx, img, cand, text,
                                                       sizeof(text)))
                            continue;
                        /* Il2CppImage carries two name fields eight bytes apart:
                         * `name` ("Assembly-CSharp.dll") and `nameNoExt`
                         * ("Assembly-CSharp"). Which one a given build puts at
                         * the offset we decoded is a coin toss, and the owner's
                         * 2026-12-02 log lost the whole IL2CPP anchor to that
                         * coin: "no assembly image named Assembly-CSharp.dll"
                         * while the image was sitting one field away. Accept
                         * either spelling. */
                        if (!na_il2cpp_streq(text, image_name) &&
                            !(allow_noext && na_il2cpp_streq(text, image_name_noext)))
                            continue;
                        L->domain_assemblies_off = d_off;
                        L->assembly_image_off = a_off;
                        if (cand != L->image_name_off ||
                            L->image_name_evidence != NA_IL2CPP_EV_EXPORT_DECODE)
                            L->image_name_evidence = NA_IL2CPP_EV_PROBE;
                        L->image_name_off = cand;
                        L->image_va = img;
                        L->image_found = 1;
                        return 1;
                    }
                }
            }
        }
    }
    L->image_fail = 3;
    na_il2cpp_str_cat(why, why_len, "image: domain walked, nothing named ");
    na_il2cpp_str_cat(why, why_len, image_name);
    return 0;
}

/* ---- what the domain actually looks like --------------------------------
 *
 * Three rounds of "domain walked, nothing named Assembly-CSharp.dll" produced no
 * new information, because that sentence is equally true of an unreadable
 * domain, of a domain whose assemblies live behind a layer this walk never
 * visits, and of a driver that answers a refused page with zeros. Guessing the
 * structure again is what produced three wrong fixes in a row.
 *
 * So this does not guess. It prints the bytes: the first qwords of the domain
 * object, then the first qwords of each target those qwords point at, and
 * whether any of them leads to a string containing "Assembly". Whoever reads the
 * log (human or the next round) can see the shape instead of inferring it.
 */
typedef struct na_il2cpp_digest {
    NA_U64 domain_va;
    NA_U32 readable;                 /* bytes of the domain actually read      */
    NA_U32 qwords[12];               /* first 12 qwords, printed as hex        */
    NA_U64 targets[2];               /* first two heap pointers in the domain  */
    NA_U32 target_qwords[2][6];      /* their first six qwords                 */
    NA_U32 target_read[2];           /* 1 when that target was readable        */
    NA_U32 name_hits;                /* qwords anywhere above -> "Assembly"    */
    char   name_seen[40];            /* the first such string                 */
} na_il2cpp_digest;

/* Reads a NUL-terminated printable string of at least 6 characters. Used only
 * by the digest, so a false positive costs one confusing log line, not a wrong
 * offset. */
static inline int na_il2cpp_digest_string(na_il2cpp_read_fn read, void* ctx, NA_U64 va,
                                          char* out, NA_U32 out_len)
{
    NA_U32 i;
    if (!read || !out || out_len < 8u) return 0;
    out[0] = '\0';
    if (va <= 0x10000ull || va >= NA_USER_LIMIT) return 0;
    if (!na_user_range(va, out_len - 1u)) return 0;
    if (!read(ctx, va, out, out_len - 1u)) return 0;
    out[out_len - 1u] = '\0';
    for (i = 0; i + 1u < out_len && out[i]; ++i) {
        const unsigned char c = (unsigned char)out[i];
        if (c < 0x20 || c > 0x7E) { out[i] = '\0'; break; }
    }
    return i >= 6u;
}

/* Substring test without libc (this header never links one). */
static inline int na_il2cpp_text_contains(const char* haystack, const char* needle)
{
    NA_U32 i, j;
    if (!haystack || !needle || !needle[0]) return 0;
    for (i = 0; haystack[i]; ++i) {
        for (j = 0; needle[j] && haystack[i + j] == needle[j]; ++j) {
        }
        if (!needle[j]) return 1;
    }
    return 0;
}

static inline void na_il2cpp_digest_windows(na_il2cpp_read_fn read, void* ctx, NA_U64 domain,
                                            na_il2cpp_digest* out)
{
    NA_U8 buf[0x60];
    NA_U32 i, t = 0, want;
    if (!out) return;
    out->domain_va = domain;
    out->readable = 0;
    out->name_hits = 0;
    out->name_seen[0] = '\0';
    for (i = 0; i < 12u; ++i) out->qwords[i] = 0;
    for (i = 0; i < 2u; ++i) {
        out->targets[i] = 0;
        out->target_read[i] = 0;
        for (NA_U32 k = 0; k < 6u; ++k) out->target_qwords[i][k] = 0;
    }
    if (!read || !domain) return;
    want = sizeof(buf);
    while (want >= 0x40u) {
        if (read(ctx, domain, buf, want)) break;
        want /= 2u;
    }
    if (want < 0x40u) return;
    out->readable = want;
    for (i = 0; i < 12u && (i + 1u) * 8u <= want; ++i)
        out->qwords[i] = (NA_U32)(na_il2cpp_u64(buf + i * 8u) & 0xFFFFFFFFull);
    /* The top halves matter for pointers, so keep them separately in the log by
     * printing the full qwords; this struct copies low 32 bits only because the
     * formatter is narrow. Store the full pointers in `targets` instead. */
    for (i = 0; i < 12u && (i + 1u) * 8u <= want && t < 2u; ++i) {
        const NA_U64 v = na_il2cpp_u64(buf + i * 8u);
        if (!na_il2cpp_heap_ptr(v)) continue;
        out->targets[t] = v;
        {
            NA_U8 tb[0x30];
            if (read(ctx, v, tb, sizeof(tb))) {
                NA_U32 k;
                out->target_read[t] = 1;
                for (k = 0; k < 6u; ++k)
                    out->target_qwords[t][k] = (NA_U32)(na_il2cpp_u64(tb + k * 8u) & 0xFFFFFFFFull);
            }
        }
        ++t;
    }
    /* Does any pointer in either window lead to something that reads like an
     * assembly name? That single bit separates "the list is right here" from
     * "this object points somewhere else entirely". */
    for (i = 0; i < 12u && (i + 1u) * 8u <= want; ++i) {
        char text[40];
        const NA_U64 v = na_il2cpp_u64(buf + i * 8u);
        if (!na_il2cpp_digest_string(read, ctx, v, text, sizeof(text))) continue;
        if (!na_il2cpp_text_contains(text, "Assembly")) continue;
        ++out->name_hits;
        if (!out->name_seen[0]) na_il2cpp_str_set(out->name_seen, sizeof(out->name_seen), text);
    }
    for (i = 0; i < 2u; ++i) {
        NA_U32 k;
        for (k = 0; k < 6u; ++k) {
            char text[40];
            if (!out->target_read[i]) break;
            if (!na_il2cpp_digest_string(read, ctx, out->targets[i] + (NA_U64)k * 8u, text,
                                         sizeof(text)))
                continue;
            if (!na_il2cpp_text_contains(text, "Assembly")) continue;
            ++out->name_hits;
            if (!out->name_seen[0])
                na_il2cpp_str_set(out->name_seen, sizeof(out->name_seen), text);
        }
    }
}

/* Appends decimal / hex without libc: this header is compiled into the overlay,
 * the probe and the tests, and none of them share a printf. */
static inline NA_U32 na_il2cpp_append(char* out, NA_U32 out_len, NA_U32 at,
                                      const char* text)
{
    NA_U32 i = 0;
    if (!out || !text || at >= out_len) return at;
    while (text[i] && at + 1u < out_len) out[at++] = text[i++];
    out[at] = '\0';
    return at;
}

static inline NA_U32 na_il2cpp_append_u64(char* out, NA_U32 out_len, NA_U32 at,
                                          NA_U64 value, NA_U32 base, NA_U32 width)
{
    char tmp[24];
    NA_U32 n = 0, i;
    if (!out || at >= out_len) return at;
    if (!value) {
        tmp[n++] = '0';
    } else {
        while (value && n < sizeof(tmp)) {
            const NA_U32 d = (NA_U32)(value % base);
            tmp[n++] = (char)(d < 10u ? ('0' + d) : ('A' + (d - 10u)));
            value /= base;
        }
    }
    while (n < width && n < sizeof(tmp)) tmp[n++] = '0';
    for (i = 0; i < n && at + 1u < out_len; ++i) out[at++] = tmp[n - 1u - i];
    out[at] = '\0';
    return at;
}

/* "domain=0x... read=96 qwords=<lo32 of first six> targets=<two pointers and
 * their first three qwords> names=<count> first=\"...\"" - one line, no lies. */
static inline NA_U32 na_il2cpp_digest_line(const na_il2cpp_digest* d, char* out,
                                           NA_U32 out_len)
{
    NA_U32 at = 0, i;
    if (!d || !out || out_len < 64u) return 0;
    out[0] = '\0';
    at = na_il2cpp_append(out, out_len, at, "domain=0x");
    at = na_il2cpp_append_u64(out, out_len, at, d->domain_va, 16u, 1u);
    at = na_il2cpp_append(out, out_len, at, " read=");
    at = na_il2cpp_append_u64(out, out_len, at, d->readable, 10u, 1u);
    at = na_il2cpp_append(out, out_len, at, " q0..q5=");
    for (i = 0; i < 6u; ++i) {
        if (i) at = na_il2cpp_append(out, out_len, at, ",");
        at = na_il2cpp_append_u64(out, out_len, at, d->qwords[i], 16u, 1u);
    }
    for (i = 0; i < 2u; ++i) {
        at = na_il2cpp_append(out, out_len, at, i ? " t1=0x" : " t0=0x");
        at = na_il2cpp_append_u64(out, out_len, at, d->targets[i], 16u, 1u);
        at = na_il2cpp_append(out, out_len, at, d->target_read[i] ? "[" : "[unreadable");
        if (d->target_read[i]) {
            NA_U32 k;
            for (k = 0; k < 3u; ++k) {
                if (k) at = na_il2cpp_append(out, out_len, at, ",");
                at = na_il2cpp_append_u64(out, out_len, at, d->target_qwords[i][k], 16u, 1u);
            }
        }
        at = na_il2cpp_append(out, out_len, at, "]");
    }
    at = na_il2cpp_append(out, out_len, at, " names=");
    at = na_il2cpp_append_u64(out, out_len, at, d->name_hits, 10u, 1u);
    at = na_il2cpp_append(out, out_len, at, " first=\"");
    at = na_il2cpp_append(out, out_len, at, d->name_seen);
    at = na_il2cpp_append(out, out_len, at, "\"");
    return at;
}

/* Re-measures the Il2CppClass::name offset and the image types/count offsets
 * against live memory. A decoded offset is used as the first candidate, a probe
 * decides: a valid (name_off, types_off) pair answers with printable names for
 * at least 80% of the first 16 classes. This is what makes a stripped or
 * re-generated export table survivable — and it is why a forum "0x10" is never
 * trusted alone. */
static inline int na_il2cpp_calibrate_types(na_il2cpp_read_fn read, void* ctx,
                                            na_il2cpp_layout* L, char* why,
                                            NA_U32 why_len)
{
    NA_U32 name_c[6];
    NA_U32 type_c[6];
    NA_U32 n_name = 0, n_type = 0, i, j;
    NA_U8 ptrs[16 * 8];

    if (why && why_len) why[0] = '\0';
    if (!read || !L || !L->image_va) return 0;
    if (L->class_name_evidence == NA_IL2CPP_EV_EXPORT_DECODE) name_c[n_name++] = L->class_name_off;
    {
        static const NA_U32 k[] = {0x10u, 0x08u, 0x18u, 0x00u, 0x20u, 0x28u};
        for (i = 0; i < 6 && n_name < 6; ++i) {
            NA_U32 dup = 0, k2;
            for (k2 = 0; k2 < n_name; ++k2)
                if (name_c[k2] == k[i]) dup = 1;
            if (!dup) name_c[n_name++] = k[i];
        }
    }
    if (L->types_evidence == NA_IL2CPP_EV_EXPORT_DECODE) type_c[n_type++] = L->image_types_off;
    {
        static const NA_U32 k[] = {0x18u, 0x20u, 0x10u, 0x28u, 0x30u, 0x08u};
        for (i = 0; i < 6 && n_type < 6; ++i) {
            NA_U32 dup = 0, k2;
            for (k2 = 0; k2 < n_type; ++k2)
                if (type_c[k2] == k[i]) dup = 1;
            if (!dup) type_c[n_type++] = k[i];
        }
    }

    for (i = 0; i < n_type; ++i) {
        NA_U8 types_raw[8];
        NA_U64 types_va;
        if (!read(ctx, L->image_va + type_c[i], types_raw, sizeof(types_raw))) continue;
        types_va = na_il2cpp_u64(types_raw);
        if (!na_il2cpp_heap_ptr(types_va)) continue;
        if (!read(ctx, types_va, ptrs, sizeof(ptrs))) continue;
        for (j = 0; j < n_name; ++j) {
            NA_U32 k, printable = 0, plausible = 0;
            char text[NA_IL2CPP_MAX_NAME];
            for (k = 0; k < 16; ++k) {
                const NA_U64 klass = na_il2cpp_u64(ptrs + k * 8u);
                if (!na_il2cpp_heap_ptr(klass)) continue;
                ++plausible;
                if (na_il2cpp_read_name_field(read, ctx, klass, name_c[j], text,
                                              sizeof(text)))
                    ++printable;
            }
            /* 80% of the plausible entries must yield printable names. The
             * ratio, not an absolute count, is what survives a small types
             * array (a test scene can hold a dozen types) as well as a
             * 20 000-type Assembly-CSharp. */
            if (plausible < 6u) continue;
            if ((NA_U64)printable * 10u < (NA_U64)plausible * 8u) continue;
            /* Keep the evidence honest: the export-decoded value keeps its
             * provenance only when the probe agreed with it, and anything the
             * probe had to search for is marked as probed. */
            if (!(L->types_evidence == NA_IL2CPP_EV_EXPORT_DECODE &&
                  L->image_types_off == type_c[i]))
                L->types_evidence = NA_IL2CPP_EV_PROBE;
            if (!(L->class_name_evidence == NA_IL2CPP_EV_EXPORT_DECODE &&
                  L->class_name_off == name_c[j]))
                L->class_name_evidence = NA_IL2CPP_EV_PROBE;
            L->image_types_off = type_c[i];
            L->class_name_off = name_c[j];
            return 1;
        }
    }
    na_il2cpp_str_cat(why, why_len, "calibrate: no (name, types) offset pair "
                                    "produced printable class names");
    return 0;
}

/* One pass over image->types looking for the wanted names. Split out of
 * na_il2cpp_find_classes so a short walk (bounded by the declared type count)
 * can be followed by a full one when the declared count turned out to be wrong
 * or unreadable. Returns how many names were resolved. */
static inline NA_U32 na_il2cpp_count_set(const NA_U64* values, NA_U32 count)
{
    NA_U32 i, n = 0;
    if (!values) return 0;
    for (i = 0; i < count; ++i)
        if (values[i]) ++n;
    return n;
}

/* One pass over image->types looking for the wanted names. Split out of
 * na_il2cpp_find_classes so a short walk (bounded by the declared type count)
 * can be followed by a full one when the declared count turned out to be wrong
 * or unreadable. Returns the TOTAL number of resolved names, not just the ones
 * this pass added, so a retry cannot lose the first pass's result. */
static inline NA_U32 na_il2cpp_walk_types(na_il2cpp_read_fn read, void* ctx,
                                          const na_il2cpp_layout* L,
                                          const char* const* names, NA_U32 count,
                                          NA_U64* out_klass, NA_U64 types_va,
                                          NA_U32 type_count, NA_U32 max_reads,
                                          NA_U32* reads_io)
{
    NA_U8 klass_raw[8];
    NA_U8 page[NA_IL2CPP_PAGE];
    NA_U8 text_page[NA_IL2CPP_PAGE];
    NA_U64 cached_text_page = 0;
    NA_U32 i, found, reads = reads_io ? *reads_io : 0;
    char text[NA_IL2CPP_MAX_NAME];

    found = na_il2cpp_count_set(out_klass, count);

    if (type_count > NA_IL2CPP_MAX_TYPES) type_count = NA_IL2CPP_MAX_TYPES;
    for (i = 0; i < type_count; i += NA_IL2CPP_PAGE / 8u) {
        const NA_U32 chunk = (type_count - i >= NA_IL2CPP_PAGE / 8u)
                                 ? NA_IL2CPP_PAGE
                                 : (type_count - i) * 8u;
        NA_U32 k;
        if (reads + 3u >= max_reads) break;
        if (!read(ctx, types_va + (NA_U64)i * 8u, page, chunk)) {
            ++reads;
            continue;
        }
        ++reads;
        for (k = 0; k < chunk / 8u; ++k) {
            const NA_U64 klass = na_il2cpp_u64(page + k * 8u);
            const NA_U64 name_page = 0;   /* placeholder, set below */
            NA_U64 name_va;
            NA_U32 off_in_page, m, len;
            (void)name_page;
            if (!na_il2cpp_heap_ptr(klass)) continue;
            if (reads + 2u >= max_reads) break;
            if (!read(ctx, klass + L->class_name_off, klass_raw, sizeof(klass_raw))) continue;
            ++reads;
            name_va = na_il2cpp_u64(klass_raw);
            if (!na_user_range(name_va, NA_IL2CPP_MAX_NAME - 1)) continue;
            off_in_page = (NA_U32)(name_va & (NA_IL2CPP_PAGE - 1u));
            if (off_in_page + NA_IL2CPP_MAX_NAME > NA_IL2CPP_PAGE) continue;
            if ((name_va & ~(NA_U64)(NA_IL2CPP_PAGE - 1u)) != cached_text_page) {
                const NA_U64 base = name_va & ~(NA_U64)(NA_IL2CPP_PAGE - 1u);
                if (!read(ctx, base, text_page, NA_IL2CPP_PAGE)) continue;
                cached_text_page = base;
                ++reads;
            }
            for (len = 0; len + 1 < NA_IL2CPP_MAX_NAME; ++len) {
                text[len] = (char)text_page[off_in_page + len];
                if (!text[len]) break;
            }
            text[NA_IL2CPP_MAX_NAME - 1] = '\0';
            if (!na_il2cpp_text_len(text, NA_IL2CPP_MAX_NAME - 1)) continue;
            for (m = 0; m < count; ++m) {
                if (out_klass[m]) continue;
                if (!na_il2cpp_streq(text, names[m])) continue;
                out_klass[m] = klass;
                ++found;
            }
            if (found >= count) break;
        }
        if (found >= count) break;
    }
    if (reads_io) *reads_io = reads;
    return found;
}

/* Finds the requested class names among image->types. The array is walked in
 * 512-pointer pages; each class costs one 8-byte read plus one string read that
 * is served from a one-page cache (class names are packed in the metadata blob,
 * so the cache absorbs most of them). Stops early when every name is found;
 * `max_reads` bounds the worst case. Returns how many of `count` names were
 * found, so a partial result is visible instead of being rounded to "ok".
 *
 * The declared type count is a hint, not a fact: when the export that yields it
 * does not decode, the layout is probed, and when a bounded walk misses names
 * the walk is repeated once with the ceiling. A stale count must never hide a
 * class. */
static inline NA_U32 na_il2cpp_find_classes(na_il2cpp_read_fn read, void* ctx,
                                            na_il2cpp_layout* L,
                                            const char* const* names, NA_U32 count,
                                            NA_U64* out_klass, NA_U32 max_reads,
                                            char* why, NA_U32 why_len)
{
    NA_U8 raw[8];
    /* MSVC C4701: the probe loop below assigns this only on the found-path,
     * and the not-found path returns early - but the compiler cannot prove
     * that, so initialise it. Behaviour is unchanged. */
    NA_U64 types_va = 0;
    NA_U32 type_count = NA_IL2CPP_MAX_TYPES, found, i, reads = 0;

    if (why && why_len) why[0] = '\0';
    if (!read || !L || !names || !out_klass || !count) return 0;
    if (!L->image_va) {
        na_il2cpp_str_set(why, why_len, "classes: image not resolved");
        return 0;
    }
    if (!max_reads) max_reads = 400000u;
    for (i = 0; i < count; ++i) out_klass[i] = 0;
    if (!L->class_name_off && L->class_name_evidence != NA_IL2CPP_EV_EXPORT_DECODE) {
        /* Fall back to the layouts Il2CppClass has used, ordered by how recently
         * they were seen: the walk requires an exact name match, so a wrong
         * candidate costs reads, not correctness. Only the first candidate is
         * probed: the old for-loop broke unconditionally on iteration one, so
         * its tail was unreachable and MSVC flagged it (C4702). Same behaviour,
         * no dead code. */
        static const NA_U32 k_name_offs[] = {0x10u, 0x18u, 0x08u, 0x20u};
        L->class_name_off = k_name_offs[0];
        L->class_name_evidence = NA_IL2CPP_EV_PROBE;
        na_il2cpp_str_cat(why, why_len, "classes: class name offset not decoded, "
                                        "probing with +0x");
        if (why && why_len) {
            char hex[8];
            NA_U32 n = 0, v = L->class_name_off;
            static const char* digits = "0123456789ABCDEF";
            hex[n++] = digits[(v >> 4) & 0xF];
            hex[n++] = digits[v & 0xF];
            hex[n] = '\0';
            na_il2cpp_str_cat(why, why_len, hex);
        }
    }
    /* image->types can be found without the export that normally yields its
     * offset. The owner's 2026-12-02 19:36 run decoded il2cpp_image_get_class to
     * +0x0, and the old code answered "types array offset not measured" and gave
     * up - with the image object already in hand, which is the one thing that
     * made the lookup cheap. A class array pointer plus a plausible count is a
     * sufficiently rare pair in a 0x160-byte object; six candidate offsets are
     * six reads. */
    if (!L->image_types_off) {
        static const NA_U32 k_types_offs[] = {0x18u, 0x20u, 0x10u, 0x28u, 0x30u, 0x38u};
        for (i = 0; i < sizeof(k_types_offs) / sizeof(k_types_offs[0]); ++i) {
            NA_U64 cand = 0;
            if (!read(ctx, L->image_va + k_types_offs[i], raw, sizeof(raw))) continue;
            ++reads;
            cand = na_il2cpp_u64(raw);
            if (!na_il2cpp_heap_ptr(cand)) continue;
            L->image_types_off = k_types_offs[i];
            L->types_evidence = NA_IL2CPP_EV_PROBE;
            types_va = cand;
            break;
        }
        if (!L->image_types_off) {
            na_il2cpp_str_set(why, why_len,
                              "classes: image->types not found at any known offset "
                              "(getter decoded to +0)");
            return 0;
        }
    } else {
        if (!read(ctx, L->image_va + L->image_types_off, raw, sizeof(raw))) {
            na_il2cpp_str_set(why, why_len, "classes: image->types unreadable");
            return 0;
        }
        types_va = na_il2cpp_u64(raw);
        if (!na_il2cpp_heap_ptr(types_va)) {
            na_il2cpp_str_set(why, why_len, "classes: image->types is not a heap pointer");
            return 0;
        }
    }
    if (L->image_type_count_off) {
        if (read(ctx, L->image_va + L->image_type_count_off, raw, sizeof(raw))) {
            const NA_U32 declared = na_il2cpp_u32(raw);
            if (declared && declared < NA_IL2CPP_MAX_TYPES) type_count = declared;
            ++reads;
        }
    } else {
        /* No decoded count: probe the two fields Unity has always kept
         * adjacent in Il2CppImage (typeStart then typeCount) plus the layouts
         * seen in newer metadata revisions. */
        static const NA_U32 k_count_offs[] = {0x1Cu, 0x18u, 0x20u, 0x28u, 0x30u, 0x34u};
        for (i = 0; i < sizeof(k_count_offs) / sizeof(k_count_offs[0]); ++i) {
            if (!read(ctx, L->image_va + k_count_offs[i], raw, sizeof(raw))) continue;
            ++reads;
            {
                const NA_U32 declared = na_il2cpp_u32(raw);
                if (declared >= 8u && declared < NA_IL2CPP_MAX_TYPES) {
                    L->image_type_count_off = k_count_offs[i];
                    type_count = declared;
                    break;
                }
            }
        }
    }

    found = na_il2cpp_walk_types(read, ctx, L, names, count, out_klass, types_va,
                                 type_count, max_reads, &reads);
    if (found < count && type_count < NA_IL2CPP_MAX_TYPES) {
        /* The count lied or was cut short: walk with the ceiling once. */
        found = na_il2cpp_walk_types(read, ctx, L, names, count, out_klass, types_va,
                                     NA_IL2CPP_MAX_TYPES, max_reads, &reads);
    }
    L->reads_used += reads;
    if (found < count) {
        for (i = 0; i < count; ++i) {
            if (out_klass[i]) continue;
            na_il2cpp_str_cat(why, why_len, "classes: not found ");
            na_il2cpp_str_cat(why, why_len, names[i]);
            na_il2cpp_str_cat(why, why_len, " ");
        }
    }
    return found;
}

/* ---- FieldInfo: chain offsets by name, not by dump ---------------------
 *
 * After a patch the class pointers are not the only thing that moves: the
 * chain offsets (Game.GameModel, GameModel.Battle, BattleEntitiesModel._models,
 * ...) are field offsets of those same classes, and every one of them can be
 * read from the binary instead of from an Il2CppDumper dump that predates the
 * patch.
 *
 * Il2CppClass::fields points at a FieldInfo array; FieldInfo holds `name` and,
 * in metadata v27+, `offset`. Two more exported getters give both offsets:
 *
 *   il2cpp_field_get_name(field)    -> field->name
 *   il2cpp_field_get_offset(field)  -> field->offset
 *
 * The array offset inside Il2CppClass and sizeof(FieldInfo) are not exported,
 * so they are probed: a candidate pair is accepted only when the entries it
 * produces really are printable, distinct field names with plausible offsets.
 */

/* 2026-12-04: 128 -> 256. BattleModel on the 27096853 build has ~199 table
 * entries (statics interleave with instance fields); the camera the retune
 * hunts for lives at 0x358, whose entry index with statics included is close
 * to the old cap. A too-small cap silently truncates the dump before the
 * very field the chain needs. */
#define NA_IL2CPP_MAX_FIELDS 256u

typedef struct na_il2cpp_fieldinfo {
    NA_U32 name_off;          /* FieldInfo::name   */
    NA_U32 offset_off;        /* FieldInfo::offset */
    NA_U32 stride;            /* sizeof(FieldInfo) */
    NA_U32 class_fields_off;  /* Il2CppClass::fields */
    NA_U8 name_evidence;
    NA_U8 offset_evidence;
    NA_U8 stride_evidence;
} na_il2cpp_fieldinfo;

typedef struct na_il2cpp_field {
    char name[NA_IL2CPP_MAX_NAME];
    NA_I32 offset;
} na_il2cpp_field;

/* Reads one FieldInfo: its name string and its offset. */
static inline int na_il2cpp_read_field(na_il2cpp_read_fn read, void* ctx, NA_U64 field_va,
                                       const na_il2cpp_fieldinfo* fi, na_il2cpp_field* out)
{
    NA_U8 raw[4];
    if (!read || !fi || !out || !field_va) return 0;
    out->name[0] = '\0';
    out->offset = 0;
    if (!na_il2cpp_read_name_field(read, ctx, field_va, fi->name_off, out->name,
                                   sizeof(out->name)))
        return 0;
    if (fi->offset_off) {
        if (!read(ctx, field_va + fi->offset_off, raw, sizeof(raw))) return 0;
        out->offset = (NA_I32)na_il2cpp_u32(raw);
    }
    return 1;
}

/* Measures FieldInfo::name and FieldInfo::offset from the two exported getters.
 * Returns how many were decoded (0..2); unmeasured values stay zero and the
 * array probe will fill them in when it can. */
static inline NA_U32 na_il2cpp_measure_fieldinfo(na_il2cpp_read_fn read, void* ctx,
                                                 NA_U64 ga, const na_il2cpp_pe* pe,
                                                 na_il2cpp_fieldinfo* fi)
{
    NA_U32 got = 0;
    NA_U64 stub = 0;
    if (!read || !pe || !fi) return 0;
    fi->name_off = 0;
    fi->offset_off = 0;
    fi->stride = 0;
    fi->class_fields_off = 0;
    fi->name_evidence = NA_IL2CPP_EV_NONE;
    fi->offset_evidence = NA_IL2CPP_EV_NONE;
    fi->stride_evidence = NA_IL2CPP_EV_NONE;
    /* FieldInfo::name at +0 is legal (`mov rax,[rcx]`), but a stub that loaded
     * nothing also decodes to +0, and the two are indistinguishable here. Rather
     * than guess, the offset is left at EV_NONE: na_il2cpp_probe_field_array()
     * then tries +0x00 alongside +0x08..+0x28 and the field names themselves
     * decide. Treating +0 as authoritative is what would pin a dead decoder to
     * the value it failed to read. */
    /* FieldInfo::name is at +0x00 in real builds, so a decoded 0 is a real
     * measurement here - but only when the stub actually loaded from memory. A
     * stub that loads nothing (`xor eax,eax; ret`) decodes to the same 0 and must
     * not be taken as authority, or a dead decoder pins the layout to the value
     * it failed to read. */
    {
        NA_U32 nm = 0;
        int loaded = 0;
        if (na_il2cpp_export_field_ex(read, ctx, ga, pe, "il2cpp_field_get_name", &nm,
                                      &stub, &loaded) &&
            loaded) {
            fi->name_off = nm;
            fi->name_evidence = NA_IL2CPP_EV_EXPORT_DECODE;
            ++got;
        } else {
            fi->name_off = 0;
        }
    }
    {
        NA_U32 of = 0;
        int loaded = 0;
        if (na_il2cpp_export_field_ex(read, ctx, ga, pe, "il2cpp_field_get_offset", &of,
                                      &stub, &loaded) &&
            loaded && of < 0x40u) {
            fi->offset_off = of;
            fi->offset_evidence = NA_IL2CPP_EV_EXPORT_DECODE;
            ++got;
        } else {
            fi->offset_off = 0;
        }
    }
    return got;
}

/* Discovers Il2CppClass::fields and sizeof(FieldInfo) on `klass`, verifying
 * every candidate against the field names it produces: at least six of the
 * first eight entries must be printable, distinct names. Bounded to
 * 12 array offsets x 7 strides x 3 name offsets, and it stops at the first
 * pair that passes. */
static inline int na_il2cpp_probe_field_array(na_il2cpp_read_fn read, void* ctx,
                                              NA_U64 klass, na_il2cpp_fieldinfo* fi,
                                              char* why, NA_U32 why_len)
{
    /* 0x78/0x80/0x88 sit past the stock list: on the 2026-12-02 build
     * (metadata v39) Il2CppClass::fields is at +0x80 - measured live, parent
     * match on all seven chain classes (8/96/96/29/96/27/20), tables read back
     * Game/<GameModel>k__BackingField=0xD8 and friends. The stock list never
     * reached it, which is why the probe reported "no (array, stride, name)
     * candidate" on a build whose tables were readable all along. */
    static const NA_U32 k_array_offs[] = {0x80u, 0x78u, 0x88u,
                                          0x28u, 0x30u, 0x20u, 0x38u, 0x40u, 0x48u,
                                          0x50u, 0x58u, 0x60u, 0x18u, 0x68u, 0x70u};
    static const NA_U32 k_strides[] = {0x20u, 0x18u, 0x28u, 0x10u, 0x30u, 0x38u, 0x40u};
    /* A patched FieldInfo can move its name pointer too; the export decoder
     * settles it when it works, and these candidates cover it when the exports
     * changed shape and nothing could be decoded. */
    static const NA_U32 k_name_offs[] = {0x00u, 0x08u, 0x10u, 0x18u, 0x20u, 0x28u};
    NA_U32 a, s, n, k;
    NA_U8 raw[8];

    if (why && why_len) why[0] = '\0';
    if (!read || !fi || !klass) return 0;
    for (a = 0; a < sizeof(k_array_offs) / sizeof(k_array_offs[0]); ++a) {
        NA_U64 array_va;
        if (!read(ctx, klass + k_array_offs[a], raw, sizeof(raw))) continue;
        array_va = na_il2cpp_u64(raw);
        if (!na_il2cpp_heap_ptr(array_va)) continue;
        for (s = 0; s < sizeof(k_strides) / sizeof(k_strides[0]); ++s) {
            for (n = 0; n < sizeof(k_name_offs) / sizeof(k_name_offs[0]); ++n) {
                const NA_U32 name_off = k_name_offs[n];
                char seen[8][NA_IL2CPP_MAX_NAME];
                NA_U32 printable = 0, unique = 0, i, j;
                if (fi->name_evidence == NA_IL2CPP_EV_EXPORT_DECODE &&
                    name_off != fi->name_off)
                    continue;   /* a decoded name offset is authoritative */
                for (i = 0; i < 8; ++i) {
                    char text[NA_IL2CPP_MAX_NAME];
                    seen[i][0] = '\0';
                    if (!na_il2cpp_read_name_field(read, ctx,
                                                   array_va + (NA_U64)i * k_strides[s],
                                                   name_off, text, sizeof(text)))
                        continue;
                    ++printable;
                    na_il2cpp_str_set(seen[i], sizeof(seen[i]), text);
                }
                if (printable < 6u) continue;
                /* Six *distinct* names: a wrong stride can land on the same
                 * readable string twice and would otherwise pass. */
                for (i = 0; i < 8; ++i) {
                    NA_U32 dup = 0;
                    if (!seen[i][0]) continue;
                    for (j = 0; j < i; ++j)
                        if (seen[j][0] && na_il2cpp_streq(seen[j], seen[i])) dup = 1;
                    if (!dup) ++unique;
                }
                if (unique < 6u) continue;
                fi->class_fields_off = k_array_offs[a];
                fi->stride = k_strides[s];
                if (fi->name_evidence != NA_IL2CPP_EV_EXPORT_DECODE)
                    fi->name_evidence = NA_IL2CPP_EV_PROBE;
                fi->name_off = name_off;
                fi->stride_evidence = NA_IL2CPP_EV_PROBE;
                /* The offset field is validated the same way once the array is
                 * known: every entry must answer with a small non-negative
                 * offset. */
                if (fi->offset_evidence != NA_IL2CPP_EV_EXPORT_DECODE) {
                    static const NA_U32 k_offset_offs[] = {0x18u, 0x1Cu, 0x20u, 0x14u};
                    for (k = 0; k < sizeof(k_offset_offs) / sizeof(k_offset_offs[0]); ++k) {
                        NA_U32 good = 0, i2;
                        for (i2 = 0; i2 < 6; ++i2) {
                            NA_U8 off_raw[4];
                            if (!read(ctx, array_va + (NA_U64)i2 * fi->stride +
                                               k_offset_offs[k],
                                      off_raw, sizeof(off_raw)))
                                break;
                            {
                                const NA_I32 off = (NA_I32)na_il2cpp_u32(off_raw);
                                if (off >= 0 && off < 0x10000) ++good;
                            }
                        }
                        if (good >= 5u) {
                            fi->offset_off = k_offset_offs[k];
                            fi->offset_evidence = NA_IL2CPP_EV_PROBE;
                            break;
                        }
                    }
                }
                return 1;
            }
        }
    }
    na_il2cpp_str_set(why, why_len, "fields: no (array, stride, name) candidate "
                                    "produced six printable field names");
    return 0;
}

/* Enumerates the fields of `klass` into `out` (names + offsets). Stops at the
 * first entry that is not a printable name, at `cap`, or after NA_IL2CPP_MAX_FIELDS.
 * Returns the number of fields written. */
static inline NA_U32 na_il2cpp_dump_fields(na_il2cpp_read_fn read, void* ctx, NA_U64 klass,
                                           const na_il2cpp_fieldinfo* fi,
                                           na_il2cpp_field* out, NA_U32 cap)
{
    NA_U8 raw[8];
    NA_U64 array_va;
    NA_U32 i, cap_eff;
    if (!read || !fi || !out || !cap || !klass) return 0;
    if (!fi->class_fields_off || !fi->stride) return 0;
    cap_eff = cap < NA_IL2CPP_MAX_FIELDS ? cap : NA_IL2CPP_MAX_FIELDS;
    if (!read(ctx, klass + fi->class_fields_off, raw, sizeof(raw))) return 0;
    array_va = na_il2cpp_u64(raw);
    if (!na_il2cpp_heap_ptr(array_va)) return 0;
    for (i = 0; i < cap_eff; ++i) {
        if (!na_il2cpp_read_field(read, ctx, array_va + (NA_U64)i * fi->stride, fi, &out[i]))
            break;
    }
    return i;
}

/* Finds the data slots that hold the given class pointers and returns each as
 * an image-relative RVA — the form game_profile.h stores. Only writable,
 * non-executable sections are walked (that is where `Il2CppClass* Foo_TypeInfo`
 * globals live), one page at a time, stopping as soon as every class has a
 * slot. A slot with a *different* class pointer in it is not reported. */
static inline NA_U32 na_il2cpp_find_slot_rvas(na_il2cpp_read_fn read, void* ctx,
                                              NA_U64 base, const na_il2cpp_pe* pe,
                                              const NA_U64* klass, NA_U32 count,
                                              NA_U64* out_rva, NA_U32 max_pages)
{
    NA_U8 page[NA_IL2CPP_PAGE];
    NA_U32 s, found = 0, pages = 0;
    if (!read || !pe || !klass || !out_rva || !count) return 0;
    if (!max_pages) max_pages = 65536u;
    for (s = 0; s < count; ++s) out_rva[s] = 0;
    for (s = 0; s < pe->num_sections && found < count; ++s) {
        const na_il2cpp_section* sec = &pe->sections[s];
        NA_U32 off;
        if (!sec->va || !sec->vsize) continue;
        if (!(sec->characteristics & NA_IL2CPP_SCN_MEM_WRITE)) continue;
        if (sec->characteristics & NA_IL2CPP_SCN_MEM_EXECUTE) continue;
        for (off = 0; off + 8u <= sec->vsize && found < count && pages < max_pages;
             off += NA_IL2CPP_PAGE) {
            const NA_U32 chunk =
                (sec->vsize - off >= NA_IL2CPP_PAGE) ? NA_IL2CPP_PAGE : sec->vsize - off;
            NA_U32 w;
            if (!read(ctx, base + sec->va + off, page, chunk)) {
                ++pages;
                continue;
            }
            ++pages;
            for (w = 0; w + 8u <= chunk; w += 8u) {
                const NA_U64 value = na_il2cpp_u64(page + w);
                NA_U32 k;
                if (!na_il2cpp_heap_ptr(value)) continue;
                for (k = 0; k < count; ++k) {
                    if (out_rva[k] || value != klass[k]) continue;
                    out_rva[k] = (NA_U64)sec->va + off + w;
                    ++found;
                }
                if (found >= count) break;
            }
        }
    }
    return found;
}

#endif /* NZL_NA_IL2CPP_H */
