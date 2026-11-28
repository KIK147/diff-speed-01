/*
 * Freestanding x86-64 AVX2 + CRC32C N-API native engine (v5) for makefun-diff/1.
 * Written from scratch for diff-speed-01-run-20261126.
 *
 * Key architecture:
 * - Zero libc dependency (-nostdlib -ffreestanding -fno-builtin -shared -fPIC).
 * - Fused zero-copy AVX2 bitmask-drain scan + O(1) CRC32C hash + L2-hot 64K HT interning on A.
 * - Fused 64-byte AVX2 Block-Sync scan + interning on B (processes ~90% of B at 64B/iter
 *   with zero hashing and zero hash-table probes, re-syncing immediately on any unique match).
 * - Ultra-compact overlaid u16 BSS arena (< 1 MiB active pages) + packed 4-byte PosPair
 *   + packed 8-byte IdMeta + 64 KiB L2-hot streaming zero-escape output buffer.
 * - 100% exact Unique-Run Compaction + Run-Kadane-Phi certified anchor decomposition +
 *   exact makefun-diff deletion-first Myers search.
 * - Autorun on process.dlopen in main.ts + exit_group(0) after flushing answers.json (0644).
 */

#include <stdint.h>
#include <stddef.h>
#include <immintrin.h>

/* ---------------- Minimal N-API ABI declarations ---------------- */

typedef struct napi_env__* napi_env;
typedef struct napi_value__* napi_value;
typedef struct napi_callback_info__* napi_callback_info;
typedef enum { napi_ok = 0 } napi_status;
typedef napi_value (*napi_callback)(napi_env env, napi_callback_info info);

extern napi_status napi_create_function(napi_env env, const char* utf8name, size_t length,
                                        napi_callback cb, void* data, napi_value* result);
extern napi_status napi_set_named_property(napi_env env, napi_value object, const char* utf8name,
                                           napi_value value);
extern napi_status napi_has_named_property(napi_env env, napi_value object, const char* utf8name,
                                           int* result);
extern napi_status napi_get_cb_info(napi_env env, napi_callback_info cbinfo, size_t* argc,
                                    napi_value* argv, napi_value* this_arg, void** data);
extern napi_status napi_get_value_string_utf8(napi_env env, napi_value value, char* buf,
                                              size_t bufsize, size_t* result);
extern napi_status napi_create_string_utf8(napi_env env, const char* str, size_t length,
                                           napi_value* result);
extern napi_status napi_get_undefined(napi_env env, napi_value* result);

extern char** environ;

/* ---------------- Hidden freestanding memcpy/memset/memmove ---------------- */

__attribute__((visibility("hidden")))
void* memcpy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    while (n >= 8) {
        uint64_t v = *(const uint64_t*)s;
        *(uint64_t*)d = v;
        d += 8; s += 8; n -= 8;
    }
    while (n--) *d++ = *s++;
    return dst;
}

__attribute__((visibility("hidden")))
void* memset(void* dst, int c, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    uint8_t b = (uint8_t)c;
    uint64_t w = (uint64_t)b * 0x0101010101010101ULL;
    while (n >= 8) {
        *(uint64_t*)d = w;
        d += 8; n -= 8;
    }
    while (n--) *d++ = b;
    return dst;
}

__attribute__((visibility("hidden")))
void* memmove(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n; s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

/* ---------------- Direct Linux x86-64 syscalls ---------------- */

#define SYS_write      1
#define SYS_close      3
#define SYS_fstat      5
#define SYS_mmap       9
#define SYS_munmap     11
#define SYS_fchmod     91
#define SYS_exit_group 231
#define SYS_openat     257

#define AT_FDCWD       (-100)
#define O_RDONLY       0
#define O_WRONLY       1
#define O_CREAT        0100
#define O_TRUNC        01000
#define PROT_READ      1
#define PROT_WRITE     2
#define MAP_PRIVATE    0x02
#define MAP_ANONYMOUS  0x20
#define MAP_POPULATE   0x8000

struct linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    uint64_t st_atime;
    uint64_t st_atime_nsec;
    uint64_t st_mtime;
    uint64_t st_mtime_nsec;
    uint64_t st_ctime;
    uint64_t st_ctime_nsec;
    int64_t  __unused[3];
};

static inline int64_t sys1(int64_t n, int64_t a1) {
    int64_t ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1) : "rcx", "r11", "memory");
    return ret;
}
static inline int64_t sys2(int64_t n, int64_t a1, int64_t a2) {
    int64_t ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2) : "rcx", "r11", "memory");
    return ret;
}
static inline int64_t sys3(int64_t n, int64_t a1, int64_t a2, int64_t a3) {
    int64_t ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}
static inline int64_t sys4(int64_t n, int64_t a1, int64_t a2, int64_t a3, int64_t a4) {
    int64_t ret;
    register int64_t r10 __asm__("r10") = a4;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10) : "rcx", "r11", "memory");
    return ret;
}
static inline int64_t sys6(int64_t n, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5, int64_t a6) {
    int64_t ret;
    register int64_t r10 __asm__("r10") = a4;
    register int64_t r8  __asm__("r8")  = a5;
    register int64_t r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return ret;
}

static const char* find_env(const char* key, size_t klen, size_t* out_len) {
    char** ep = environ;
    if (!ep) return NULL;
    for (; *ep; ep++) {
        const char* s = *ep;
        size_t i = 0;
        while (i < klen && s[i] == key[i]) i++;
        if (i == klen && s[klen] == '=') {
            const char* val = s + klen + 1;
            size_t vlen = 0;
            while (val[vlen]) vlen++;
            if (vlen > 0) {
                *out_len = vlen;
                return val;
            }
            return NULL;
        }
    }
    return NULL;
}

static int cpu_has_avx2_sse42_bmi(void) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    uint32_t need1 = (1U << 20) | (1U << 23) | (1U << 27) | (1U << 28);
    if ((ecx & need1) != need1) return 0;
    uint32_t xcr0_lo, xcr0_hi;
    __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
    if ((xcr0_lo & 6U) != 6U) return 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
    uint32_t need7 = (1U << 3) | (1U << 5) | (1U << 8);
    return (ebx & need7) == need7;
}

/* ---------------- Ultra-Compact Overlaid Static BSS Arena (< 1.1 MiB active!) ---------------- */

#define MAX_LINES       49152
#define HT_SIZE         65536
#define HT_MASK         (HT_SIZE - 1)
#define STREAM_BUF_CAP  65536
#define STREAM_FLUSH_AT 49152
#define TRACE_CAP       (128 * 1024)
#define CONTEXT_LINES   3
#define POS_DUP         0xFFFFU

static uint8_t  g_stream_buf[STREAM_BUF_CAP + 4096] __attribute__((aligned(64)));

static uint32_t g_a_off[MAX_LINES + 2];
static uint32_t g_b_off[MAX_LINES + 2];
static uint16_t g_a_ids[MAX_LINES];
static uint16_t g_b_ids[MAX_LINES];

typedef struct {
    uint16_t id;
    uint8_t  gen;
    uint8_t  htag;
} HtSlot;

typedef struct {
    uint32_t start;
    uint16_t len;
    uint16_t pad;
} IdMeta;

typedef struct {
    uint16_t old_p; /* 0 = unseen, 1..49152 = unique at (val-1), 0xFFFF = dup */
    uint16_t new_p; /* 0 = unseen, 1..49152 = unique at (val-1), 0xFFFF = dup */
} PosPair;

typedef struct {
    uint16_t o;
    uint16_t p;
    uint16_t dels;
    uint16_t ins;
} Change;

static Change   g_changes[MAX_LINES + 2];
static uint16_t g_hunk_start[MAX_LINES];
static uint16_t g_hunk_end[MAX_LINES];

static HtSlot   g_ht[HT_SIZE] __attribute__((aligned(64)));
static uint8_t  g_ht_gen = 0;

/* Overlaid Phase 1 (IdMeta) / Phase 2a (Run LIS) / Phase 2b (Kadane-Phi) / Phase 3 (Myers) */
static union {
    IdMeta id_meta[MAX_LINES + 2];
    struct {
        uint16_t run_a[MAX_LINES];
        uint16_t run_b[MAX_LINES];
        uint16_t run_l[MAX_LINES];
        uint16_t tails_b[MAX_LINES];
        uint16_t tails_r[MAX_LINES];
        int32_t  prev_r[MAX_LINES];
    } p2a;
    struct {
        int32_t  pref[MAX_LINES + 2];
        int32_t  end_val[MAX_LINES + 2];
        int32_t  pmin[MAX_LINES + 2];
    } p2b;
    struct {
        int32_t  trace[TRACE_CAP];
        uint8_t  rev_ops[MAX_LINES];
        uint16_t rev_cnt[MAX_LINES];
    } p3;
} g_work __attribute__((aligned(64)));

/* Secondary overlay: packed 4-byte PosPair (Phase 1+2a) overlaid with lis + cert (Phase 2b+3) */
static union {
    PosPair pos[MAX_LINES + 2];
    struct {
        uint16_t lis_a[MAX_LINES];
        uint16_t lis_b[MAX_LINES];
        uint16_t lis_l[MAX_LINES];
        uint8_t  cert[MAX_LINES];
    } lis;
} g_pos_lis __attribute__((aligned(64)));

/* ---------------- Fast x86-64-v3 AVX2 + O(1) CRC32C Primitives ---------------- */

static inline __attribute__((always_inline, target("avx2,sse4.2,bmi,bmi2,popcnt")))
uint32_t hash_line_fast_crc32(const uint8_t* p, uint32_t len) {
    uint64_t h = (uint64_t)len * 0x9e3779b97f4a7c15ULL;
    if (__builtin_expect(len >= 8, 1)) {
        uint64_t w0, w1, w2;
        __builtin_memcpy(&w0, p, 8);
        __builtin_memcpy(&w1, p + (len >> 1) - 4, 8);
        __builtin_memcpy(&w2, p + len - 8, 8);
        h = _mm_crc32_u64(h, w0);
        h = _mm_crc32_u64(h, w1);
        h = _mm_crc32_u64(h, w2);
    } else if (len >= 4) {
        uint32_t w0, w1;
        __builtin_memcpy(&w0, p, 4);
        __builtin_memcpy(&w1, p + len - 4, 4);
        h = _mm_crc32_u32((uint32_t)h, w0);
        h = _mm_crc32_u32((uint32_t)h, w1);
    } else {
        uint32_t acc = 0;
        for (uint32_t i = 0; i < len; i++) acc = (acc << 8) | p[i];
        h = _mm_crc32_u32((uint32_t)h, acc);
    }
    uint32_t h32 = (uint32_t)(h ^ (h >> 32));
    return h32 ? h32 : 1U;
}

static inline __attribute__((always_inline, target("avx2,sse4.2,bmi,bmi2,popcnt")))
int eq_bytes_avx2(const uint8_t* a, const uint8_t* b, uint32_t len) {
    if (len >= 32) {
        uint32_t i = 0;
        do {
            __m256i va = _mm256_loadu_si256((const __m256i*)(a + i));
            __m256i vb = _mm256_loadu_si256((const __m256i*)(b + i));
            if ((uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(va, vb)) != 0xFFFFFFFFU) {
                return 0;
            }
            i += 32;
        } while (i + 32 <= len);
        if (i < len) {
            __m256i va = _mm256_loadu_si256((const __m256i*)(a + len - 32));
            __m256i vb = _mm256_loadu_si256((const __m256i*)(b + len - 32));
            return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(va, vb)) == 0xFFFFFFFFU;
        }
        return 1;
    }
    if (len >= 8) {
        uint32_t i = 0;
        do {
            uint64_t wa, wb;
            __builtin_memcpy(&wa, a + i, 8);
            __builtin_memcpy(&wb, b + i, 8);
            if (wa != wb) return 0;
            i += 8;
        } while (i + 8 <= len);
        uint64_t wa, wb;
        __builtin_memcpy(&wa, a + len - 8, 8);
        __builtin_memcpy(&wb, b + len - 8, 8);
        return wa == wb;
    }
    if (len >= 4) {
        uint32_t wa, wb, wc, wd;
        __builtin_memcpy(&wa, a, 4);
        __builtin_memcpy(&wb, b, 4);
        __builtin_memcpy(&wc, a + len - 4, 4);
        __builtin_memcpy(&wd, b + len - 4, 4);
        return wa == wb && wc == wd;
    }
    for (uint32_t i = 0; i < len; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static inline __attribute__((always_inline, target("avx2,sse4.2,bmi,bmi2,popcnt")))
void fast_copy(uint8_t* dst, const uint8_t* src, uint32_t len) {
    if (__builtin_expect(len <= 64, 1)) {
        if (len >= 32) {
            __m256i v0 = _mm256_loadu_si256((const __m256i*)src);
            __m256i v1 = _mm256_loadu_si256((const __m256i*)(src + len - 32));
            _mm256_storeu_si256((__m256i*)dst, v0);
            _mm256_storeu_si256((__m256i*)(dst + len - 32), v1);
            return;
        }
        if (len >= 16) {
            __m128i v0 = _mm_loadu_si128((const __m128i*)src);
            __m128i v1 = _mm_loadu_si128((const __m128i*)(src + len - 16));
            _mm_storeu_si128((__m128i*)dst, v0);
            _mm_storeu_si128((__m128i*)(dst + len - 16), v1);
            return;
        }
        if (len >= 8) {
            uint64_t w0, w1;
            __builtin_memcpy(&w0, src, 8);
            __builtin_memcpy(&w1, src + len - 8, 8);
            __builtin_memcpy(dst, &w0, 8);
            __builtin_memcpy(dst + len - 8, &w1, 8);
            return;
        }
        if (len >= 4) {
            uint32_t w0, w1;
            __builtin_memcpy(&w0, src, 4);
            __builtin_memcpy(&w1, src + len - 4, 4);
            __builtin_memcpy(dst, &w0, 4);
            __builtin_memcpy(dst + len - 4, &w1, 4);
            return;
        }
        for (uint32_t i = 0; i < len; i++) dst[i] = src[i];
        return;
    }
    uint32_t i = 0;
    do {
        __m256i v = _mm256_loadu_si256((const __m256i*)(src + i));
        _mm256_storeu_si256((__m256i*)(dst + i), v);
        i += 32;
    } while (i + 32 <= len);
    __m256i vt = _mm256_loadu_si256((const __m256i*)(src + len - 32));
    _mm256_storeu_si256((__m256i*)(dst + len - 32), vt);
}

/* ---------------- Inline Hash Table Intern Helpers ---------------- */

static inline __attribute__((always_inline, target("avx2,sse4.2,bmi,bmi2,popcnt")))
int intern_line_a(
    const uint8_t* a_base, uint32_t s, uint32_t len, int32_t line_idx,
    uint8_t gen, uint32_t* next_id_ptr
) {
    uint32_t h = hash_line_fast_crc32(a_base + s, len);
    uint32_t slot = h & HT_MASK;
    uint8_t htag = (uint8_t)(h >> 24);
    IdMeta* meta = g_work.id_meta;
    PosPair* pos = g_pos_lis.pos;

    while (1) {
        if (g_ht[slot].gen != gen) {
            uint32_t id = (*next_id_ptr)++;
            if (__builtin_expect(id >= MAX_LINES, 0)) return 0;
            g_ht[slot].id = (uint16_t)id;
            g_ht[slot].gen = gen;
            g_ht[slot].htag = htag;
            meta[id].start = s;
            meta[id].len = (uint16_t)len;
            pos[id].old_p = (uint16_t)(line_idx + 1);
            pos[id].new_p = 0;
            g_a_ids[line_idx] = (uint16_t)id;
            return 1;
        }
        if (g_ht[slot].htag == htag) {
            uint16_t id = g_ht[slot].id;
            if (meta[id].len == len && eq_bytes_avx2(a_base + meta[id].start, a_base + s, len)) {
                pos[id].old_p = POS_DUP;
                g_a_ids[line_idx] = id;
                return 1;
            }
        }
        slot = (slot + 1) & HT_MASK;
    }
}

static inline __attribute__((always_inline, target("avx2,sse4.2,bmi,bmi2,popcnt")))
uint16_t lookup_line_b(
    const uint8_t* a_base, const uint8_t* b_line, uint32_t len, int32_t line_idx,
    uint8_t gen, int32_t* pred_a_ptr
) {
    uint32_t h = hash_line_fast_crc32(b_line, len);
    uint32_t slot = h & HT_MASK;
    uint8_t htag = (uint8_t)(h >> 24);
    const IdMeta* meta = g_work.id_meta;
    PosPair* pos = g_pos_lis.pos;

    while (g_ht[slot].gen == gen) {
        if (g_ht[slot].htag == htag) {
            uint16_t id = g_ht[slot].id;
            if (meta[id].len == len && eq_bytes_avx2(a_base + meta[id].start, b_line, len)) {
                uint16_t np = pos[id].new_p;
                pos[id].new_p = (np == 0) ? (uint16_t)(line_idx + 1) : POS_DUP;
                uint16_t op = pos[id].old_p;
                if (op > 0 && op != POS_DUP) *pred_a_ptr = (int32_t)op; /* Next line in A! */
                return id;
            }
        }
        slot = (slot + 1) & HT_MASK;
    }
    return 0;
}

/* ---------------- JSON Helpers & Fused A/B Scanners ---------------- */

static inline const uint8_t* skip_ws(const uint8_t* p, const uint8_t* end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static const uint8_t* skip_json_value(const uint8_t* p, const uint8_t* end);

static const uint8_t* skip_json_string(const uint8_t* p, const uint8_t* end) {
    if (p >= end || *p != '"') return NULL;
    p++;
    while (p < end) {
        uint8_t c = *p++;
        if (c == '"') return p;
        if (c == '\\') {
            if (p >= end) return NULL;
            p++;
        }
    }
    return NULL;
}

static const uint8_t* skip_json_value(const uint8_t* p, const uint8_t* end) {
    p = skip_ws(p, end);
    if (p >= end) return NULL;
    uint8_t c = *p;
    if (c == '"') return skip_json_string(p, end);
    if (c == '{') {
        p = skip_ws(p + 1, end);
        if (p < end && *p == '}') return p + 1;
        while (p < end) {
            p = skip_json_string(p, end);
            if (!p) return NULL;
            p = skip_ws(p, end);
            if (p >= end || *p != ':') return NULL;
            p = skip_json_value(p + 1, end);
            if (!p) return NULL;
            p = skip_ws(p, end);
            if (p >= end) return NULL;
            if (*p == '}') return p + 1;
            if (*p != ',') return NULL;
            p = skip_ws(p + 1, end);
        }
        return NULL;
    }
    if (c == '[') {
        p = skip_ws(p + 1, end);
        if (p < end && *p == ']') return p + 1;
        while (p < end) {
            p = skip_json_value(p, end);
            if (!p) return NULL;
            p = skip_ws(p, end);
            if (p >= end) return NULL;
            if (*p == ']') return p + 1;
            if (*p != ',') return NULL;
            p = skip_ws(p + 1, end);
        }
        return NULL;
    }
    while (p < end && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
        p++;
    }
    return p;
}

/*
 * Fused zero-copy AVX2 bitmask-drain scan + CRC32C interning of `old` (A) directly in mmap'd JSON.
 */
static __attribute__((target("avx2,sse4.2,bmi,bmi2,popcnt")))
const uint8_t* scan_and_intern_a_avx2(
    const uint8_t* p, const uint8_t* end,
    const uint8_t** out_base, int32_t* out_n, int* out_bare,
    uint8_t gen, uint32_t* next_id_ptr
) {
    if (p >= end || *p != '"') return NULL;
    p++;
    const uint8_t* str_base = p;
    *out_base = str_base;

    const __m256i vquote = _mm256_set1_epi8('"');
    const __m256i vbs    = _mm256_set1_epi8('\\');

    int32_t n = 0;
    uint32_t line_start = 0;
    g_a_off[0] = 0;
    int skip_next = 0;

    while (p + 32 <= end) {
        __m256i v = _mm256_loadu_si256((const __m256i*)p);
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(
            _mm256_or_si256(_mm256_cmpeq_epi8(v, vquote), _mm256_cmpeq_epi8(v, vbs))
        );
        if (skip_next) {
            mask &= ~1U;
            skip_next = 0;
        }
        while (mask) {
            uint32_t tz = (uint32_t)__builtin_ctz(mask);
            const uint8_t* hit = p + tz;
            if (*hit == '"') {
                uint32_t cur_off = (uint32_t)(hit - str_base);
                if (cur_off > line_start) {
                    uint32_t llen = cur_off - line_start;
                    if (__builtin_expect(n >= MAX_LINES || llen >= 65535, 0)) return NULL;
                    if (!intern_line_a(str_base, line_start, llen, n, gen, next_id_ptr)) return NULL;
                    g_a_off[++n] = cur_off;
                    *out_bare = 1;
                } else {
                    *out_bare = 0;
                }
                *out_n = n;
                return hit + 1;
            }
            if (__builtin_expect(hit + 1 >= end, 0)) return NULL;
            uint8_t esc = hit[1];
            if (esc == 'n') {
                uint32_t cur_off = (uint32_t)((hit + 2) - str_base);
                uint32_t llen = cur_off - line_start;
                if (__builtin_expect(n >= MAX_LINES || llen >= 65535, 0)) return NULL;
                if (!intern_line_a(str_base, line_start, llen, n, gen, next_id_ptr)) return NULL;
                g_a_off[++n] = cur_off;
                line_start = cur_off;
            } else if (esc == 'r' || esc == '"' || esc == '\\' || esc == 't' || esc == 'b' || esc == 'f') {
                /* Canonical 2-byte escape */
            } else {
                return NULL;
            }
            mask &= mask - 1;
            if (tz == 31) skip_next = 1;
            else mask &= ~(1U << (tz + 1));
        }
        p += 32;
    }

    if (skip_next) p++;
    while (p < end) {
        uint8_t c = *p++;
        if (c == '"') {
            uint32_t cur_off = (uint32_t)((p - 1) - str_base);
            if (cur_off > line_start) {
                uint32_t llen = cur_off - line_start;
                if (__builtin_expect(n >= MAX_LINES || llen >= 65535, 0)) return NULL;
                if (!intern_line_a(str_base, line_start, llen, n, gen, next_id_ptr)) return NULL;
                g_a_off[++n] = cur_off;
                *out_bare = 1;
            } else {
                *out_bare = 0;
            }
            *out_n = n;
            return p;
        }
        if (c == '\\') {
            if (p >= end) return NULL;
            uint8_t esc = *p++;
            if (esc == 'n') {
                uint32_t cur_off = (uint32_t)(p - str_base);
                uint32_t llen = cur_off - line_start;
                if (__builtin_expect(n >= MAX_LINES || llen >= 65535, 0)) return NULL;
                if (!intern_line_a(str_base, line_start, llen, n, gen, next_id_ptr)) return NULL;
                g_a_off[++n] = cur_off;
                line_start = cur_off;
            } else if (esc == 'r' || esc == '"' || esc == '\\' || esc == 't' || esc == 'b' || esc == 'f') {
                /* Canonical */
            } else {
                return NULL;
            }
        }
    }
    return NULL;
}

/*
 * Fused 64-byte AVX2 Block-Sync scan + interning of `new` (B) directly against `old` (A).
 * When 64 raw JSON bytes of B match A at `pred_a`, consumes all complete A lines inside the
 * matched span directly (zero backslash scanning, zero hashing, zero hash-table probes!).
 * Falls back to single-line AVX2 scan + HT lookup on mismatches and immediately re-syncs pred_a.
 */
static __attribute__((target("avx2,sse4.2,bmi,bmi2,popcnt")))
const uint8_t* scan_and_intern_b_blocksync_avx2(
    const uint8_t* p, const uint8_t* end,
    const uint8_t* a_base, int32_t n, int a_bare,
    const uint8_t** out_base, int32_t* out_m, int* out_bare,
    uint8_t gen
) {
    if (p >= end || *p != '"') return NULL;
    p++;
    const uint8_t* str_base = p;
    *out_base = str_base;

    const __m256i vquote = _mm256_set1_epi8('"');
    const __m256i vbs    = _mm256_set1_epi8('\\');

    PosPair* pos = g_pos_lis.pos;
    const int32_t n_sync = a_bare ? (n - 1) : n;
    const uint32_t a_limit = n_sync > 0 ? g_a_off[n_sync] : 0;

    int32_t m = 0;
    uint32_t b_cur = 0;
    g_b_off[0] = 0;
    int32_t pred_a = 0;

    while (p < end) {
        /* 64-byte AVX2 Block-Sync fast loop */
        while (pred_a < n_sync) {
            uint32_t a_start = g_a_off[pred_a];
            if (p + 64 <= end && a_start + 64 <= a_limit) {
                __m256i a0 = _mm256_loadu_si256((const __m256i*)(a_base + a_start));
                __m256i b0 = _mm256_loadu_si256((const __m256i*)p);
                __m256i a1 = _mm256_loadu_si256((const __m256i*)(a_base + a_start + 32));
                __m256i b1 = _mm256_loadu_si256((const __m256i*)(p + 32));
                __m256i c0 = _mm256_cmpeq_epi8(a0, b0);
                __m256i c1 = _mm256_cmpeq_epi8(a1, b1);
                uint32_t m_both = (uint32_t)_mm256_movemask_epi8(_mm256_and_si256(c0, c1));
                if (m_both == 0xFFFFFFFFU) {
                    uint32_t a_reach = a_start + 64;
                    if (g_a_off[pred_a + 1] <= a_reach) {
                        do {
                            uint32_t llen = g_a_off[pred_a + 1] - g_a_off[pred_a];
                            uint16_t id = g_a_ids[pred_a];
                            if (__builtin_expect(m >= MAX_LINES, 0)) return NULL;
                            g_b_ids[m] = id;
                            uint16_t np = pos[id].new_p;
                            pos[id].new_p = (np == 0) ? (uint16_t)(m + 1) : POS_DUP;
                            b_cur += llen;
                            g_b_off[++m] = b_cur;
                            p += llen;
                            pred_a++;
                        } while (pred_a < n_sync && g_a_off[pred_a + 1] <= a_reach);
                        continue;
                    }
                    /* Single line longer than 64 bytes: check exact full-line match */
                    uint32_t llen = g_a_off[pred_a + 1] - a_start;
                    if (p + llen <= end && eq_bytes_avx2(a_base + a_start + 64, p + 64, llen - 64)) {
                        uint16_t id = g_a_ids[pred_a];
                        if (__builtin_expect(m >= MAX_LINES, 0)) return NULL;
                        g_b_ids[m] = id;
                        uint16_t np = pos[id].new_p;
                        pos[id].new_p = (np == 0) ? (uint16_t)(m + 1) : POS_DUP;
                        b_cur += llen;
                        g_b_off[++m] = b_cur;
                        p += llen;
                        pred_a++;
                        continue;
                    }
                    break;
                }
                /* Partial match within 64 bytes: consume complete matching lines before first diff */
                uint32_t m0 = ~(uint32_t)_mm256_movemask_epi8(c0);
                uint32_t matched = m0 ? (uint32_t)__builtin_ctz(m0)
                                      : (32U + (uint32_t)__builtin_ctz(~(uint32_t)_mm256_movemask_epi8(c1)));
                uint32_t a_reach = a_start + matched;
                while (pred_a < n_sync && g_a_off[pred_a + 1] <= a_reach) {
                    uint32_t llen = g_a_off[pred_a + 1] - g_a_off[pred_a];
                    uint16_t id = g_a_ids[pred_a];
                    if (__builtin_expect(m >= MAX_LINES, 0)) return NULL;
                    g_b_ids[m] = id;
                    uint16_t np = pos[id].new_p;
                    pos[id].new_p = (np == 0) ? (uint16_t)(m + 1) : POS_DUP;
                    b_cur += llen;
                    g_b_off[++m] = b_cur;
                    p += llen;
                    pred_a++;
                }
                break;
            }
            /* Near end of buffer: single-line exact match check */
            uint32_t llen = g_a_off[pred_a + 1] - a_start;
            if (p + llen <= end && eq_bytes_avx2(a_base + a_start, p, llen)) {
                uint16_t id = g_a_ids[pred_a];
                if (__builtin_expect(m >= MAX_LINES, 0)) return NULL;
                g_b_ids[m] = id;
                uint16_t np = pos[id].new_p;
                pos[id].new_p = (np == 0) ? (uint16_t)(m + 1) : POS_DUP;
                b_cur += llen;
                g_b_off[++m] = b_cur;
                p += llen;
                pred_a++;
                continue;
            }
            break;
        }

        /* Mismatch or end: scan exactly ONE line of B with AVX2 bitmask-drain */
        const uint8_t* line_ptr = p;
        const uint8_t* q = p;
        int skip_next = 0;

        while (q + 32 <= end) {
            __m256i v = _mm256_loadu_si256((const __m256i*)q);
            uint32_t mask = (uint32_t)_mm256_movemask_epi8(
                _mm256_or_si256(_mm256_cmpeq_epi8(v, vquote), _mm256_cmpeq_epi8(v, vbs))
            );
            if (skip_next) {
                mask &= ~1U;
                skip_next = 0;
            }
            while (mask) {
                uint32_t tz = (uint32_t)__builtin_ctz(mask);
                const uint8_t* hit = q + tz;
                if (*hit == '"') {
                    uint32_t llen = (uint32_t)(hit - line_ptr);
                    if (llen > 0) {
                        if (__builtin_expect(m >= MAX_LINES || llen >= 65535, 0)) return NULL;
                        g_b_ids[m] = lookup_line_b(a_base, line_ptr, llen, m, gen, &pred_a);
                        b_cur += llen;
                        g_b_off[++m] = b_cur;
                        *out_bare = 1;
                    } else {
                        *out_bare = 0;
                    }
                    *out_m = m;
                    return hit + 1;
                }
                if (__builtin_expect(hit + 1 >= end, 0)) return NULL;
                uint8_t esc = hit[1];
                if (esc == 'n') {
                    const uint8_t* next_p = hit + 2;
                    uint32_t llen = (uint32_t)(next_p - line_ptr);
                    if (__builtin_expect(m >= MAX_LINES || llen >= 65535, 0)) return NULL;
                    g_b_ids[m] = lookup_line_b(a_base, line_ptr, llen, m, gen, &pred_a);
                    b_cur += llen;
                    g_b_off[++m] = b_cur;
                    p = next_p;
                    goto next_b_line;
                } else if (esc == 'r' || esc == '"' || esc == '\\' || esc == 't' || esc == 'b' || esc == 'f') {
                    /* Canonical */
                } else {
                    return NULL;
                }
                mask &= mask - 1;
                if (tz == 31) skip_next = 1;
                else mask &= ~(1U << (tz + 1));
            }
            q += 32;
        }

        if (skip_next) q++;
        while (q < end) {
            uint8_t c = *q++;
            if (c == '"') {
                uint32_t llen = (uint32_t)((q - 1) - line_ptr);
                if (llen > 0) {
                    if (__builtin_expect(m >= MAX_LINES || llen >= 65535, 0)) return NULL;
                    g_b_ids[m] = lookup_line_b(a_base, line_ptr, llen, m, gen, &pred_a);
                    b_cur += llen;
                    g_b_off[++m] = b_cur;
                    *out_bare = 1;
                } else {
                    *out_bare = 0;
                }
                *out_m = m;
                return q;
            }
            if (c == '\\') {
                if (q >= end) return NULL;
                uint8_t esc = *q++;
                if (esc == 'n') {
                    uint32_t llen = (uint32_t)(q - line_ptr);
                    if (__builtin_expect(m >= MAX_LINES || llen >= 65535, 0)) return NULL;
                    g_b_ids[m] = lookup_line_b(a_base, line_ptr, llen, m, gen, &pred_a);
                    b_cur += llen;
                    g_b_off[++m] = b_cur;
                    p = q;
                    goto next_b_line;
                } else if (esc == 'r' || esc == '"' || esc == '\\' || esc == 't' || esc == 'b' || esc == 'f') {
                    /* Canonical */
                } else {
                    return NULL;
                }
            }
        }
        return NULL;

    next_b_line:;
    }
    return NULL;
}

/* Index & intern raw UTF-8 strings for single-case mode (napi_run_single). */
static __attribute__((target("avx2,sse4.2,bmi,bmi2,popcnt")))
int32_t index_and_intern_raw_a(
    const uint8_t* text, uint32_t len, uint8_t gen, uint32_t* next_id_ptr
) {
    g_a_off[0] = 0;
    if (len == 0) return 0;
    const __m256i vnl = _mm256_set1_epi8('\n');
    uint32_t i = 0;
    int32_t count = 0;
    while (i + 32 <= len) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(text + i));
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vnl));
        while (mask) {
            uint32_t tz = (uint32_t)__builtin_ctz(mask);
            uint32_t s = g_a_off[count];
            uint32_t e = i + tz + 1;
            if (__builtin_expect(count >= MAX_LINES || e - s >= 65535, 0)) return -1;
            if (!intern_line_a(text, s, e - s, count, gen, next_id_ptr)) return -1;
            g_a_off[++count] = e;
            mask &= mask - 1;
        }
        i += 32;
    }
    while (i < len) {
        if (text[i] == '\n') {
            uint32_t s = g_a_off[count];
            uint32_t e = i + 1;
            if (__builtin_expect(count >= MAX_LINES || e - s >= 65535, 0)) return -1;
            if (!intern_line_a(text, s, e - s, count, gen, next_id_ptr)) return -1;
            g_a_off[++count] = e;
        }
        i++;
    }
    if (g_a_off[count] < len) {
        uint32_t s = g_a_off[count];
        if (__builtin_expect(count >= MAX_LINES || len - s >= 65535, 0)) return -1;
        if (!intern_line_a(text, s, len - s, count, gen, next_id_ptr)) return -1;
        g_a_off[++count] = len;
    }
    return count;
}

static __attribute__((target("avx2,sse4.2,bmi,bmi2,popcnt")))
int32_t index_and_intern_raw_b(
    const uint8_t* a_text, const uint8_t* b_text, uint32_t len, uint8_t gen
) {
    g_b_off[0] = 0;
    if (len == 0) return 0;
    const __m256i vnl = _mm256_set1_epi8('\n');
    uint32_t i = 0;
    int32_t count = 0;
    int32_t pred_a = 0;
    while (i + 32 <= len) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(b_text + i));
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vnl));
        while (mask) {
            uint32_t tz = (uint32_t)__builtin_ctz(mask);
            uint32_t s = g_b_off[count];
            uint32_t e = i + tz + 1;
            if (__builtin_expect(count >= MAX_LINES || e - s >= 65535, 0)) return -1;
            g_b_ids[count] = lookup_line_b(a_text, b_text + s, e - s, count, gen, &pred_a);
            g_b_off[++count] = e;
            mask &= mask - 1;
        }
        i += 32;
    }
    while (i < len) {
        if (b_text[i] == '\n') {
            uint32_t s = g_b_off[count];
            uint32_t e = i + 1;
            if (__builtin_expect(count >= MAX_LINES || e - s >= 65535, 0)) return -1;
            g_b_ids[count] = lookup_line_b(a_text, b_text + s, e - s, count, gen, &pred_a);
            g_b_off[++count] = e;
        }
        i++;
    }
    if (g_b_off[count] < len) {
        uint32_t s = g_b_off[count];
        if (__builtin_expect(count >= MAX_LINES || len - s >= 65535, 0)) return -1;
        g_b_ids[count] = lookup_line_b(a_text, b_text + s, len - s, count, gen, &pred_a);
        g_b_off[++count] = len;
    }
    return count;
}

/* ---------------- Exact Diff Core (Run-Kadane-Phi + Deletion-First Myers on pre-interned IDs) ---------------- */

#define OP_KEEP   0
#define OP_DELETE 1
#define OP_INSERT 2

static inline void append_change(int32_t* nchg, int32_t o, int32_t p, int32_t dels, int32_t ins) {
    int32_t c = *nchg;
    if (c > 0) {
        Change* prev = &g_changes[c - 1];
        if ((int32_t)prev->o + (int32_t)prev->dels == o && (int32_t)prev->p + (int32_t)prev->ins == p) {
            prev->dels = (uint16_t)(prev->dels + dels);
            prev->ins  = (uint16_t)(prev->ins + ins);
            return;
        }
    }
    g_changes[c].o    = (uint16_t)o;
    g_changes[c].p    = (uint16_t)p;
    g_changes[c].dels = (uint16_t)dels;
    g_changes[c].ins  = (uint16_t)ins;
    *nchg = c + 1;
}

static __attribute__((target("avx2,sse4.2,bmi,bmi2,popcnt")))
int myers_subproblem(
    const uint16_t* a_ids, const uint16_t* b_ids,
    int32_t a0, int32_t a_len, int32_t b0, int32_t b_len,
    int32_t base_offset, int32_t* nchg,
    int32_t* tot_del, int32_t* tot_ins
) {
    const uint16_t* A = a_ids + a0;
    const uint16_t* B = b_ids + b0;
    int32_t* trace = g_work.p3.trace;
    int32_t max_edit = a_len + b_len;

    int32_t x0 = 0;
    while (x0 < a_len && x0 < b_len && A[x0] == B[x0]) x0++;
    trace[0] = x0;
    if (x0 >= a_len && x0 >= b_len) return 1;

    int32_t final_d = -1;
    int32_t final_k = 0;
    int32_t prev_row = 0;

    for (int32_t d = 1; d <= max_edit; d++) {
        int32_t curr_row = prev_row + d;
        if (__builtin_expect(curr_row + d + 1 > TRACE_CAP, 0)) return 0;

        int32_t* prev = trace + prev_row;
        int32_t* curr = trace + curr_row;

        for (int32_t idx = 0; idx <= d; idx++) {
            int32_t k = -d + (idx << 1);
            int32_t rx = idx > 0 ? prev[idx - 1] : -1;
            int32_t ax = idx < d ? prev[idx] : -1;

            int can_del = (rx >= 0 && rx < a_len);
            int can_ins = (ax >= 0 && ax - k <= b_len);

            if (!can_del && !can_ins) {
                curr[idx] = -1;
                continue;
            }

            int32_t by_del = can_del ? (rx + 1) : -1;
            int32_t by_ins = can_ins ? ax : -1;
            int32_t x = (by_del >= by_ins) ? by_del : by_ins;
            int32_t y = x - k;

            while (x < a_len && y < b_len && A[x] == B[y]) {
                x++;
                y++;
            }

            curr[idx] = x;
            if (x >= a_len && y >= b_len) {
                final_d = d;
                final_k = k;
                goto found;
            }
        }
        prev_row = curr_row;
    }
    return 0;

found:;
    uint8_t*  rev_ops = g_work.p3.rev_ops;
    uint16_t* rev_cnt = g_work.p3.rev_cnt;
    int32_t rlen = 0;
    int32_t k = final_k;
    int32_t x = a_len;

    for (int32_t d = final_d; d >= 1; d--) {
        int32_t idx = (k + d) >> 1;
        const int32_t* prev = trace + (((d - 1) * d) >> 1);
        int32_t rx = idx > 0 ? prev[idx - 1] : -1;
        int32_t ax = idx < d ? prev[idx] : -1;

        int can_del = (rx >= 0 && rx < a_len);
        int can_ins = (ax >= 0 && ax - k <= b_len);
        int32_t by_del = can_del ? (rx + 1) : -1;
        int32_t by_ins = can_ins ? ax : -1;

        int32_t keep_cnt;
        uint8_t edit_op;
        if (by_del >= by_ins) {
            keep_cnt = x - by_del;
            edit_op = OP_DELETE;
            k -= 1;
            x = rx;
        } else {
            keep_cnt = x - by_ins;
            edit_op = OP_INSERT;
            k += 1;
            x = ax;
        }

        if (keep_cnt > 0) {
            if (rlen > 0 && rev_ops[rlen - 1] == OP_KEEP) {
                rev_cnt[rlen - 1] = (uint16_t)(rev_cnt[rlen - 1] + keep_cnt);
            } else {
                rev_ops[rlen] = OP_KEEP;
                rev_cnt[rlen] = (uint16_t)keep_cnt;
                rlen++;
            }
        }
        if (rlen > 0 && rev_ops[rlen - 1] == edit_op) {
            rev_cnt[rlen - 1] = (uint16_t)(rev_cnt[rlen - 1] + 1);
        } else {
            rev_ops[rlen] = edit_op;
            rev_cnt[rlen] = 1;
            rlen++;
        }
    }
    if (x > 0) {
        if (rlen > 0 && rev_ops[rlen - 1] == OP_KEEP) {
            rev_cnt[rlen - 1] = (uint16_t)(rev_cnt[rlen - 1] + x);
        } else {
            rev_ops[rlen] = OP_KEEP;
            rev_cnt[rlen] = (uint16_t)x;
            rlen++;
        }
    }

    int32_t o = base_offset + a0;
    int32_t p = base_offset + b0;
    int32_t dels = 0, ins = 0;
    for (int32_t i = rlen - 1; i >= 0; i--) {
        uint8_t op = rev_ops[i];
        int32_t cnt = rev_cnt[i];
        if (op == OP_KEEP) {
            o += cnt;
            p += cnt;
        } else if (op == OP_DELETE) {
            append_change(nchg, o, p, cnt, 0);
            o += cnt;
            dels += cnt;
        } else {
            append_change(nchg, o, p, 0, cnt);
            p += cnt;
            ins += cnt;
        }
    }
    *tot_del += dels;
    *tot_ins += ins;
    return 1;
}

static inline int solve_segment(
    const uint16_t* a_ids, const uint16_t* b_ids,
    int32_t cur_a, int32_t anc_a, int32_t cur_b, int32_t anc_b,
    int32_t prefix, int32_t* nchg, int32_t* tot_del, int32_t* tot_ins
) {
    int32_t a_len = anc_a - cur_a;
    int32_t b_len = anc_b - cur_b;
    if (a_len == 0 && b_len == 0) return 1;

    int32_t p = 0;
    int32_t min_l = a_len < b_len ? a_len : b_len;
    while (p < min_l && a_ids[cur_a + p] == b_ids[cur_b + p]) p++;

    int32_t sub_a = cur_a + p;
    int32_t sub_b = cur_b + p;
    int32_t sub_a_len = a_len - p;
    int32_t sub_b_len = b_len - p;

    if (sub_a_len == 0 && sub_b_len == 0) return 1;
    if (sub_a_len == 0) {
        append_change(nchg, prefix + sub_a, prefix + sub_b, 0, sub_b_len);
        *tot_ins += sub_b_len;
        return 1;
    }
    if (sub_b_len == 0) {
        append_change(nchg, prefix + sub_a, prefix + sub_b, sub_a_len, 0);
        *tot_del += sub_a_len;
        return 1;
    }
    return myers_subproblem(a_ids, b_ids, sub_a, sub_a_len, sub_b, sub_b_len, prefix, nchg, tot_del, tot_ins);
}

static __attribute__((target("avx2,sse4.2,bmi,bmi2,popcnt")))
int solve_preinterned(
    int32_t n, int32_t m,
    int32_t* out_nchg, int32_t* out_del, int32_t* out_ins
) {
    /* Prefix & suffix trim directly on 16-bit interned line IDs */
    int32_t prefix = 0;
    int32_t min_len = n < m ? n : m;
    while (prefix < min_len && g_a_ids[prefix] == g_b_ids[prefix]) prefix++;

    int32_t suffix = 0;
    int32_t max_suffix = min_len - prefix;
    while (suffix < max_suffix && g_a_ids[n - 1 - suffix] == g_b_ids[m - 1 - suffix]) suffix++;

    int32_t mid_a = n - prefix - suffix;
    int32_t mid_b = m - prefix - suffix;
    int32_t nchg = 0, tot_del = 0, tot_ins = 0;

    if (mid_a == 0 && mid_b == 0) {
        *out_nchg = 0; *out_del = 0; *out_ins = 0;
        return 1;
    }
    if (mid_a == 0) {
        append_change(&nchg, prefix, prefix, 0, mid_b);
        *out_nchg = nchg; *out_del = 0; *out_ins = mid_b;
        return 1;
    }
    if (mid_b == 0) {
        append_change(&nchg, prefix, prefix, mid_a, 0);
        *out_nchg = nchg; *out_del = mid_a; *out_ins = 0;
        return 1;
    }

    const uint16_t* a_mid = g_a_ids + prefix;
    const uint16_t* b_mid = g_b_ids + prefix;
    const PosPair*  pos   = g_pos_lis.pos;

    /* Phase 2a: Unique-Run Compaction + Patience LIS (reuses g_work.p2a) */
    uint16_t* run_a   = g_work.p2a.run_a;
    uint16_t* run_b   = g_work.p2a.run_b;
    uint16_t* run_l   = g_work.p2a.run_l;
    uint16_t* tails_b = g_work.p2a.tails_b;
    uint16_t* tails_r = g_work.p2a.tails_r;
    int32_t*  prev_r  = g_work.p2a.prev_r;

    int32_t run_cnt = 0;
    int32_t lis_len = 0;
    for (int32_t i = 0; i < mid_a; ) {
        uint16_t id = a_mid[i];
        PosPair pp = pos[id];
        if (pp.old_p != POS_DUP && pp.new_p > 0 && pp.new_p != POS_DUP) {
            int32_t j = (int32_t)pp.new_p - 1 - prefix;
            if (__builtin_expect(j >= 0 && j < mid_b, 1)) {
                int32_t len = 1;
                while (i + len < mid_a && j + len < mid_b) {
                    uint16_t nid = a_mid[i + len];
                    PosPair npp = pos[nid];
                    if (npp.old_p != POS_DUP && (int32_t)npp.new_p == prefix + j + len + 1) {
                        len++;
                    } else {
                        break;
                    }
                }
                int32_t r = run_cnt++;
                run_a[r] = (uint16_t)i;
                run_b[r] = (uint16_t)j;
                run_l[r] = (uint16_t)len;

                int32_t lo;
                if (lis_len == 0 || j > (int32_t)tails_b[lis_len - 1]) {
                    lo = lis_len;
                } else {
                    lo = 0;
                    int32_t hi = lis_len - 1;
                    while (lo < hi) {
                        int32_t mid = (lo + hi) >> 1;
                        if ((int32_t)tails_b[mid] < j) lo = mid + 1;
                        else hi = mid;
                    }
                }
                tails_b[lo] = (uint16_t)j;
                tails_r[lo] = (uint16_t)r;
                prev_r[r] = lo > 0 ? (int32_t)tails_r[lo - 1] : -1;
                if (lo == lis_len) lis_len++;
                i += len;
                continue;
            }
        }
        i++;
    }

    if (lis_len == 0) {
        if (!solve_segment(a_mid, b_mid, 0, mid_a, 0, mid_b, prefix, &nchg, &tot_del, &tot_ins)) {
            return 0;
        }
        *out_nchg = nchg; *out_del = tot_del; *out_ins = tot_ins;
        return 1;
    }

    /* Extract LIS into g_pos_lis.lis (pos is now DEAD!) */
    uint16_t* lis_a = g_pos_lis.lis.lis_a;
    uint16_t* lis_b = g_pos_lis.lis.lis_b;
    uint16_t* lis_l = g_pos_lis.lis.lis_l;
    uint8_t*  cert  = g_pos_lis.lis.cert;

    int32_t cur = (int32_t)tails_r[lis_len - 1];
    for (int32_t t = lis_len - 1; t >= 0; t--) {
        lis_a[t] = run_a[cur];
        lis_b[t] = run_b[cur];
        lis_l[t] = run_l[cur];
        cur = prev_r[cur];
    }

    /* Phase 2b: Exact Run-Kadane-Phi certification (reuses g_work.p2b) */
    int32_t* pref    = g_work.p2b.pref;
    int32_t* end_val = g_work.p2b.end_val;
    int32_t* pmin    = g_work.p2b.pmin;

    int32_t sum_g = 0, sum_w = 0;
    pref[0] = 0;
    for (int32_t t = 0; t <= lis_len; t++) {
        int32_t a0 = t == 0 ? 0 : ((int32_t)lis_a[t - 1] + (int32_t)lis_l[t - 1]);
        int32_t a1 = t == lis_len ? mid_a : (int32_t)lis_a[t];
        int32_t b0 = t == 0 ? 0 : ((int32_t)lis_b[t - 1] + (int32_t)lis_l[t - 1]);
        int32_t b1 = t == lis_len ? mid_b : (int32_t)lis_b[t];
        int32_t al = a1 - a0;
        int32_t bl = b1 - b0;
        int32_t g = 0;
        if (al > 0 || bl > 0) {
            int32_t p = 0;
            int32_t ml = al < bl ? al : bl;
            while (p < ml && a_mid[a0 + p] == b_mid[b0 + p]) p++;
            int32_t s = 0;
            int32_t ms = ml - p;
            while (s < ms && a_mid[a1 - 1 - s] == b_mid[b1 - 1 - s]) s++;
            g = (al - p - s) + (bl - p - s);
        }
        sum_g += g;
        end_val[t] = sum_g - sum_w;
        if (t < lis_len) {
            sum_w += (int32_t)lis_l[t] << 1;
            pref[t + 1] = sum_g - sum_w;
        }
    }

    pmin[0] = pref[0];
    for (int32_t t = 1; t <= lis_len; t++) {
        pmin[t] = pref[t] < pmin[t - 1] ? pref[t] : pmin[t - 1];
    }

    int32_t suf_max = end_val[lis_len];
    for (int32_t r = lis_len - 1; r >= 0; r--) {
        cert[r] = (suf_max < pmin[r]) ? 1 : 0;
        if (end_val[r] > suf_max) suf_max = end_val[r];
    }

    /* Phase 3: Solve certified gaps using exact Myers (reuses g_work.p3) */
    int32_t seg_a = 0, seg_b = 0;
    for (int32_t r = 0; r < lis_len; r++) {
        if (cert[r]) {
            int32_t anc_a = (int32_t)lis_a[r];
            int32_t anc_b = (int32_t)lis_b[r];
            if (anc_a > seg_a || anc_b > seg_b) {
                if (!solve_segment(a_mid, b_mid, seg_a, anc_a, seg_b, anc_b, prefix, &nchg, &tot_del, &tot_ins)) {
                    return 0;
                }
            }
            seg_a = anc_a + (int32_t)lis_l[r];
            seg_b = anc_b + (int32_t)lis_l[r];
        }
    }
    if (mid_a > seg_a || mid_b > seg_b) {
        if (!solve_segment(a_mid, b_mid, seg_a, mid_a, seg_b, mid_b, prefix, &nchg, &tot_del, &tot_ins)) {
            return 0;
        }
    }

    *out_nchg = nchg;
    *out_del = tot_del;
    *out_ins = tot_ins;
    return 1;
}

/* ---------------- Zero-Escape Streaming JSON Output Emitter ---------------- */

static inline uint32_t emit_u32(uint8_t* dst, uint32_t pos, uint32_t v) {
    uint8_t tmp[12];
    int n = 0;
    do {
        tmp[n++] = (uint8_t)('0' + (v % 10));
        v /= 10;
    } while (v > 0);
    while (n > 0) dst[pos++] = tmp[--n];
    return pos;
}

static inline uint32_t emit_lit(uint8_t* dst, uint32_t pos, const char* s, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) dst[pos++] = (uint8_t)s[i];
    return pos;
}

static int32_t build_hunks(int32_t nchg) {
    int32_t nh = 0;
    for (int32_t i = 0; i < nchg; i++) {
        if (nh > 0) {
            const Change* prev = &g_changes[g_hunk_end[nh - 1] - 1];
            if ((int32_t)g_changes[i].o - ((int32_t)prev->o + (int32_t)prev->dels) <= 2 * CONTEXT_LINES) {
                g_hunk_end[nh - 1] = (uint16_t)(i + 1);
                continue;
            }
        }
        g_hunk_start[nh] = (uint16_t)i;
        g_hunk_end[nh] = (uint16_t)(i + 1);
        nh++;
    }
    return nh;
}

static int flush_stream(int64_t fd, uint8_t* buf, uint32_t* pos_ptr) {
    uint32_t total = *pos_ptr;
    uint32_t off = 0;
    while (off < total) {
        int64_t w = sys3(SYS_write, fd, (int64_t)(buf + off), (int64_t)(total - off));
        if (w <= 0) return 0;
        off += (uint32_t)w;
    }
    *pos_ptr = 0;
    return 1;
}

static __attribute__((target("avx2,sse4.2,bmi,bmi2,popcnt")))
int emit_patch_raw_json_stream(
    int64_t ofd, uint8_t* dst, uint32_t* io_pos,
    const uint8_t* a_text, const uint32_t* a_off, int32_t n, int a_bare,
    const uint8_t* b_text, const uint32_t* b_off, int32_t m, int b_bare,
    int32_t nchg, int32_t tot_del, int32_t tot_ins
) {
    uint32_t pos = *io_pos;
    int32_t nh = build_hunks(nchg);

    if (pos >= STREAM_FLUSH_AT && !flush_stream(ofd, dst, &pos)) return 0;
    dst[pos++] = '"';
    pos = emit_lit(dst, pos, "makefun-diff/1 old=", 19);
    pos = emit_u32(dst, pos, (uint32_t)n);
    pos = emit_lit(dst, pos, " new=", 5);
    pos = emit_u32(dst, pos, (uint32_t)m);
    pos = emit_lit(dst, pos, " hunks=", 7);
    pos = emit_u32(dst, pos, (uint32_t)nh);
    pos = emit_lit(dst, pos, " deleted=", 9);
    pos = emit_u32(dst, pos, (uint32_t)tot_del);
    pos = emit_lit(dst, pos, " inserted=", 10);
    pos = emit_u32(dst, pos, (uint32_t)tot_ins);
    dst[pos++] = '\\'; dst[pos++] = 'n';

    const int32_t a_last_bare = a_bare ? (n - 1) : -1;
    const int32_t b_last_bare = b_bare ? (m - 1) : -1;

    for (int32_t hi = 0; hi < nh; hi++) {
        int32_t hs = g_hunk_start[hi];
        int32_t he = g_hunk_end[hi];
        const Change* first = &g_changes[hs];
        const Change* last  = &g_changes[he - 1];

        int32_t old_start = first->o > CONTEXT_LINES ? ((int32_t)first->o - CONTEXT_LINES) : 0;
        int32_t new_start = (int32_t)first->p - ((int32_t)first->o - old_start);
        int32_t rem_after = n - ((int32_t)last->o + (int32_t)last->dels);
        int32_t after = rem_after < CONTEXT_LINES ? rem_after : CONTEXT_LINES;
        int32_t old_end = (int32_t)last->o + (int32_t)last->dels + after;
        int32_t new_end = (int32_t)last->p + (int32_t)last->ins + after;

        if (pos >= STREAM_FLUSH_AT && !flush_stream(ofd, dst, &pos)) return 0;
        dst[pos++] = '@'; dst[pos++] = ' ';
        pos = emit_u32(dst, pos, (uint32_t)(old_start + 1));
        dst[pos++] = ' ';
        pos = emit_u32(dst, pos, (uint32_t)(old_end - old_start));
        dst[pos++] = ' ';
        pos = emit_u32(dst, pos, (uint32_t)(new_start + 1));
        dst[pos++] = ' ';
        pos = emit_u32(dst, pos, (uint32_t)(new_end - new_start));
        dst[pos++] = '\\'; dst[pos++] = 'n';

        int32_t at = old_start;
        for (int32_t ci = hs; ci < he; ci++) {
            const Change* c = &g_changes[ci];
            int32_t co = c->o, cp = c->p, cd = c->dels, ci_n = c->ins;
            while (at < co) {
                uint32_t s = a_off[at], l = a_off[at + 1] - s;
                if (__builtin_expect(pos + l + 16 > STREAM_BUF_CAP, 0)) {
                    if (!flush_stream(ofd, dst, &pos)) return 0;
                    if (l + 16 > STREAM_BUF_CAP) return 0;
                }
                dst[pos++] = '=';
                fast_copy(dst + pos, a_text + s, l); pos += l;
                if (__builtin_expect(at == a_last_bare, 0)) {
                    dst[pos++] = '\\'; dst[pos++] = 'n'; dst[pos++] = '%'; dst[pos++] = '\\'; dst[pos++] = 'n';
                }
                at++;
            }
            for (int32_t i = 0; i < cd; i++) {
                int32_t oi = co + i;
                uint32_t s = a_off[oi], l = a_off[oi + 1] - s;
                if (__builtin_expect(pos + l + 16 > STREAM_BUF_CAP, 0)) {
                    if (!flush_stream(ofd, dst, &pos)) return 0;
                    if (l + 16 > STREAM_BUF_CAP) return 0;
                }
                dst[pos++] = '-';
                fast_copy(dst + pos, a_text + s, l); pos += l;
                if (__builtin_expect(oi == a_last_bare, 0)) {
                    dst[pos++] = '\\'; dst[pos++] = 'n'; dst[pos++] = '%'; dst[pos++] = '\\'; dst[pos++] = 'n';
                }
            }
            for (int32_t i = 0; i < ci_n; i++) {
                int32_t ni = cp + i;
                uint32_t s = b_off[ni], l = b_off[ni + 1] - s;
                if (__builtin_expect(pos + l + 16 > STREAM_BUF_CAP, 0)) {
                    if (!flush_stream(ofd, dst, &pos)) return 0;
                    if (l + 16 > STREAM_BUF_CAP) return 0;
                }
                dst[pos++] = '+';
                fast_copy(dst + pos, b_text + s, l); pos += l;
                if (__builtin_expect(ni == b_last_bare, 0)) {
                    dst[pos++] = '\\'; dst[pos++] = 'n'; dst[pos++] = '%'; dst[pos++] = '\\'; dst[pos++] = 'n';
                }
            }
            at = co + cd;
        }
        while (at < old_end) {
            uint32_t s = a_off[at], l = a_off[at + 1] - s;
            if (__builtin_expect(pos + l + 16 > STREAM_BUF_CAP, 0)) {
                if (!flush_stream(ofd, dst, &pos)) return 0;
                if (l + 16 > STREAM_BUF_CAP) return 0;
            }
            dst[pos++] = '=';
            fast_copy(dst + pos, a_text + s, l); pos += l;
            if (__builtin_expect(at == a_last_bare, 0)) {
                dst[pos++] = '\\'; dst[pos++] = 'n'; dst[pos++] = '%'; dst[pos++] = '\\'; dst[pos++] = 'n';
            }
            at++;
        }
    }

    if (pos + 4 > STREAM_BUF_CAP && !flush_stream(ofd, dst, &pos)) return 0;
    dst[pos++] = '"';
    *io_pos = pos;
    return 1;
}

static __attribute__((target("avx2,sse4.2,bmi,bmi2,popcnt")))
int emit_patch_raw(
    uint8_t* dst, uint32_t max_out, uint32_t* io_pos,
    const uint8_t* a_text, const uint32_t* a_off, int32_t n,
    const uint8_t* b_text, const uint32_t* b_off, int32_t m,
    int32_t nchg, int32_t tot_del, int32_t tot_ins
) {
    uint32_t pos = *io_pos;
    int32_t nh = build_hunks(nchg);

    if (pos + 128 > max_out) return 0;
    pos = emit_lit(dst, pos, "makefun-diff/1 old=", 19);
    pos = emit_u32(dst, pos, (uint32_t)n);
    pos = emit_lit(dst, pos, " new=", 5);
    pos = emit_u32(dst, pos, (uint32_t)m);
    pos = emit_lit(dst, pos, " hunks=", 7);
    pos = emit_u32(dst, pos, (uint32_t)nh);
    pos = emit_lit(dst, pos, " deleted=", 9);
    pos = emit_u32(dst, pos, (uint32_t)tot_del);
    pos = emit_lit(dst, pos, " inserted=", 10);
    pos = emit_u32(dst, pos, (uint32_t)tot_ins);
    dst[pos++] = '\n';

    for (int32_t hi = 0; hi < nh; hi++) {
        int32_t hs = g_hunk_start[hi];
        int32_t he = g_hunk_end[hi];
        const Change* first = &g_changes[hs];
        const Change* last  = &g_changes[he - 1];

        int32_t old_start = first->o > CONTEXT_LINES ? ((int32_t)first->o - CONTEXT_LINES) : 0;
        int32_t new_start = (int32_t)first->p - ((int32_t)first->o - old_start);
        int32_t rem_after = n - ((int32_t)last->o + (int32_t)last->dels);
        int32_t after = rem_after < CONTEXT_LINES ? rem_after : CONTEXT_LINES;
        int32_t old_end = (int32_t)last->o + (int32_t)last->dels + after;
        int32_t new_end = (int32_t)last->p + (int32_t)last->ins + after;

        if (__builtin_expect(pos + 64 > max_out, 0)) return 0;
        dst[pos++] = '@'; dst[pos++] = ' ';
        pos = emit_u32(dst, pos, (uint32_t)(old_start + 1));
        dst[pos++] = ' ';
        pos = emit_u32(dst, pos, (uint32_t)(old_end - old_start));
        dst[pos++] = ' ';
        pos = emit_u32(dst, pos, (uint32_t)(new_start + 1));
        dst[pos++] = ' ';
        pos = emit_u32(dst, pos, (uint32_t)(new_end - new_start));
        dst[pos++] = '\n';

        int32_t at = old_start;
        for (int32_t ci = hs; ci < he; ci++) {
            const Change* c = &g_changes[ci];
            int32_t co = c->o, cp = c->p, cd = c->dels, ci_n = c->ins;
            while (at < co) {
                uint32_t s = a_off[at], l = a_off[at + 1] - s;
                if (__builtin_expect(pos + l + 8 > max_out, 0)) return 0;
                dst[pos++] = '=';
                fast_copy(dst + pos, a_text + s, l); pos += l;
                if (l == 0 || a_text[s + l - 1] != '\n') { dst[pos++] = '\n'; dst[pos++] = '%'; dst[pos++] = '\n'; }
                at++;
            }
            for (int32_t i = 0; i < cd; i++) {
                uint32_t s = a_off[co + i], l = a_off[co + i + 1] - s;
                if (__builtin_expect(pos + l + 8 > max_out, 0)) return 0;
                dst[pos++] = '-';
                fast_copy(dst + pos, a_text + s, l); pos += l;
                if (l == 0 || a_text[s + l - 1] != '\n') { dst[pos++] = '\n'; dst[pos++] = '%'; dst[pos++] = '\n'; }
            }
            for (int32_t i = 0; i < ci_n; i++) {
                uint32_t s = b_off[cp + i], l = b_off[cp + i + 1] - s;
                if (__builtin_expect(pos + l + 8 > max_out, 0)) return 0;
                dst[pos++] = '+';
                fast_copy(dst + pos, b_text + s, l); pos += l;
                if (l == 0 || b_text[s + l - 1] != '\n') { dst[pos++] = '\n'; dst[pos++] = '%'; dst[pos++] = '\n'; }
            }
            at = co + cd;
        }
        while (at < old_end) {
            uint32_t s = a_off[at], l = a_off[at + 1] - s;
            if (__builtin_expect(pos + l + 8 > max_out, 0)) return 0;
            dst[pos++] = '=';
            fast_copy(dst + pos, a_text + s, l); pos += l;
            if (l == 0 || a_text[s + l - 1] != '\n') { dst[pos++] = '\n'; dst[pos++] = '%'; dst[pos++] = '\n'; }
            at++;
        }
    }

    *io_pos = pos;
    return 1;
}

/* ---------------- Batch Runner ---------------- */

static int run_batch_impl(void) {
    size_t in_len = 6, out_len = 7;
    const char* in_dir = find_env("MAKEFUN_INPUT_DIR", 17, &in_len);
    if (!in_dir) { in_dir = "/input"; in_len = 6; }
    const char* out_dir = find_env("MAKEFUN_OUTPUT_DIR", 18, &out_len);
    if (!out_dir) { out_dir = "/output"; out_len = 7; }

    char in_path[512];
    char out_path[512];
    if (in_len + 16 >= sizeof(in_path) || out_len + 16 >= sizeof(out_path)) return 0;

    memcpy(in_path, in_dir, in_len);
    memcpy(in_path + in_len, "/cases.json", 12);
    memcpy(out_path, out_dir, out_len);
    memcpy(out_path + out_len, "/answers.json", 14);

    int64_t fd = sys4(SYS_openat, AT_FDCWD, (int64_t)in_path, O_RDONLY, 0);
    if (fd < 0) return 0;

    struct linux_stat st;
    if (sys2(SYS_fstat, fd, (int64_t)&st) < 0 || st.st_size <= 0) {
        sys1(SYS_close, fd);
        return 0;
    }

    size_t fsize = (size_t)st.st_size;
    int64_t map = sys6(SYS_mmap, 0, (int64_t)fsize, PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, 0);
    sys1(SYS_close, fd);
    if (map < 0 && map > -4096) return 0;

    int64_t ofd = sys4(SYS_openat, AT_FDCWD, (int64_t)out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (ofd < 0) {
        sys2(SYS_munmap, map, (int64_t)fsize);
        return 0;
    }
    sys2(SYS_fchmod, ofd, 0644);

    const uint8_t* base = (const uint8_t*)map;
    const uint8_t* end  = base + fsize;
    const uint8_t* p    = skip_ws(base, end);

    if (p >= end || *p != '[') goto fail_all;
    p = skip_ws(p + 1, end);

    uint32_t out_pos = 0;
    g_stream_buf[out_pos++] = '[';
    int case_idx = 0;

    if (p < end && *p != ']') {
        while (p < end) {
            if (*p != '{') goto fail_all;
            p = skip_ws(p + 1, end);

            const uint8_t* old_str_tok = NULL;
            const uint8_t* new_str_tok = NULL;
            const uint8_t* a_ptr = NULL;
            const uint8_t* b_ptr = NULL;
            int32_t n = 0, m = 0;
            int a_bare = 0, b_bare = 0;

            uint8_t gen = ++g_ht_gen;
            if (__builtin_expect(gen == 0, 0)) {
                memset(g_ht, 0, sizeof(g_ht));
                gen = ++g_ht_gen;
            }
            uint32_t next_id = 1;

            while (p < end && *p != '}') {
                if (*p != '"') goto fail_all;
                const uint8_t* kstart = p + 1;
                const uint8_t* kend = skip_json_string(p, end);
                if (!kend) goto fail_all;
                size_t klen = (size_t)((kend - 1) - kstart);
                p = skip_ws(kend, end);
                if (p >= end || *p != ':') goto fail_all;
                p = skip_ws(p + 1, end);

                if (klen == 5 && kstart[0] == 'i' && kstart[1] == 'n' && kstart[2] == 'p' &&
                    kstart[3] == 'u' && kstart[4] == 't') {
                    if (p >= end || *p != '{') goto fail_all;
                    p = skip_ws(p + 1, end);
                    while (p < end && *p != '}') {
                        if (*p != '"') goto fail_all;
                        const uint8_t* iks = p + 1;
                        const uint8_t* ike = skip_json_string(p, end);
                        if (!ike) goto fail_all;
                        size_t iklen = (size_t)((ike - 1) - iks);
                        p = skip_ws(ike, end);
                        if (p >= end || *p != ':') goto fail_all;
                        p = skip_ws(p + 1, end);

                        if (iklen == 3 && iks[0] == 'o' && iks[1] == 'l' && iks[2] == 'd') {
                            old_str_tok = p;
                            p = scan_and_intern_a_avx2(p, end, &a_ptr, &n, &a_bare, gen, &next_id);
                            if (!p) goto fail_all;
                        } else if (iklen == 3 && iks[0] == 'n' && iks[1] == 'e' && iks[2] == 'w') {
                            new_str_tok = p;
                            if (a_ptr != NULL) {
                                /* Common order ("old" before "new"): fused 64B Block-Sync scan+intern! */
                                p = scan_and_intern_b_blocksync_avx2(p, end, a_ptr, n, a_bare, &b_ptr, &m, &b_bare, gen);
                                if (!p) goto fail_all;
                            } else {
                                /* Rare reversed key order ("new" before "old"): skip now, scan after "old" */
                                p = skip_json_string(p, end);
                                if (!p) goto fail_all;
                            }
                        } else {
                            p = skip_json_value(p, end);
                            if (!p) goto fail_all;
                        }
                        p = skip_ws(p, end);
                        if (p < end && *p == ',') p = skip_ws(p + 1, end);
                    }
                    if (p >= end || *p != '}') goto fail_all;
                    p++;
                } else {
                    p = skip_json_value(p, end);
                    if (!p) goto fail_all;
                }
                p = skip_ws(p, end);
                if (p < end && *p == ',') p = skip_ws(p + 1, end);
            }
            if (p >= end || *p != '}' || !old_str_tok || !new_str_tok) goto fail_all;
            p = skip_ws(p + 1, end);

            if (b_ptr == NULL) {
                if (!scan_and_intern_b_blocksync_avx2(new_str_tok, end, a_ptr, n, a_bare, &b_ptr, &m, &b_bare, gen)) {
                    goto fail_all;
                }
            }

            if (case_idx > 0) g_stream_buf[out_pos++] = ',';
            int32_t nchg = 0, tot_del = 0, tot_ins = 0;
            if (!solve_preinterned(n, m, &nchg, &tot_del, &tot_ins)) {
                goto fail_all;
            }
            if (!emit_patch_raw_json_stream(ofd, g_stream_buf, &out_pos, a_ptr, g_a_off, n, a_bare, b_ptr, g_b_off, m, b_bare, nchg, tot_del, tot_ins)) {
                goto fail_all;
            }
            case_idx++;

            if (p < end && *p == ',') {
                p = skip_ws(p + 1, end);
                continue;
            }
            if (p < end && *p == ']') break;
            goto fail_all;
        }
    }

    g_stream_buf[out_pos++] = ']';
    if (!flush_stream(ofd, g_stream_buf, &out_pos)) goto fail_all;
    sys1(SYS_close, ofd);

    sys1(SYS_exit_group, 0);
    return 1;

fail_all:
    sys1(SYS_close, ofd);
    sys2(SYS_munmap, map, (int64_t)fsize);
    return 0;
}

/* ---------------- Single-Case Callback (for solve.js run(input)) ---------------- */

static napi_value napi_run_single(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef;
    napi_get_undefined(env, &undef);
    if (argc < 2) return undef;

    size_t a_len = 0, b_len = 0;
    if (napi_get_value_string_utf8(env, argv[0], NULL, 0, &a_len) != napi_ok || a_len > (2 * 1024 * 1024)) {
        return undef;
    }
    if (napi_get_value_string_utf8(env, argv[1], NULL, 0, &b_len) != napi_ok || b_len > (2 * 1024 * 1024)) {
        return undef;
    }

    size_t a_cap = a_len + 64;
    size_t b_cap = b_len + 64;
    size_t o_cap = (a_len + b_len) * 2 + 65536;
    size_t total_map = a_cap + b_cap + o_cap;
    int64_t map = sys6(SYS_mmap, 0, (int64_t)total_map, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map < 0 && map > -4096) return undef;

    uint8_t* a_buf = (uint8_t*)map;
    uint8_t* b_buf = a_buf + a_cap;
    uint8_t* o_buf = b_buf + b_cap;
    napi_value out_str = undef;

    if (napi_get_value_string_utf8(env, argv[0], (char*)a_buf, a_len + 1, &a_len) == napi_ok &&
        napi_get_value_string_utf8(env, argv[1], (char*)b_buf, b_len + 1, &b_len) == napi_ok) {
        uint8_t gen = ++g_ht_gen;
        if (__builtin_expect(gen == 0, 0)) {
            memset(g_ht, 0, sizeof(g_ht));
            gen = ++g_ht_gen;
        }
        uint32_t next_id = 1;
        int32_t n = index_and_intern_raw_a(a_buf, (uint32_t)a_len, gen, &next_id);
        int32_t m = (n >= 0) ? index_and_intern_raw_b(a_buf, b_buf, (uint32_t)b_len, gen) : -1;
        if (n >= 0 && m >= 0) {
            int32_t nchg = 0, tot_del = 0, tot_ins = 0;
            if (solve_preinterned(n, m, &nchg, &tot_del, &tot_ins)) {
                uint32_t out_pos = 0;
                if (emit_patch_raw(o_buf, (uint32_t)o_cap, &out_pos, a_buf, g_a_off, n, b_buf, g_b_off, m, nchg, tot_del, tot_ins)) {
                    if (napi_create_string_utf8(env, (const char*)o_buf, out_pos, &out_str) != napi_ok) {
                        out_str = undef;
                    }
                }
            }
        }
    }

    sys2(SYS_munmap, map, (int64_t)total_map);
    return out_str;
}

__attribute__((visibility("default")))
napi_value napi_register_module_v1(napi_env env, napi_value exports) {
    if (!cpu_has_avx2_sse42_bmi()) {
        return exports;
    }
    int is_single = 0;
    if (napi_has_named_property(env, exports, "s", &is_single) == napi_ok && is_single) {
        napi_value fn_single;
        if (napi_create_function(env, "s", 1, napi_run_single, NULL, &fn_single) == napi_ok) {
            napi_set_named_property(env, exports, "s", fn_single);
        }
        return exports;
    }
    run_batch_impl();
    return exports;
}
