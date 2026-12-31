#ifndef QUDS_FREESTANDING
#define _POSIX_C_SOURCE 200809L
#endif
#include "quds_rt.h"

static QudsMemStats g_mem_stats = {0, 0, 0, 0, 0, 0};

#ifdef QUDS_FREESTANDING

QUDS_WEAK void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

QUDS_WEAK void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dst;
}

QUDS_WEAK void *memset(void *dst, int c, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    unsigned char v = (unsigned char)c;
    for (size_t i = 0; i < n; i++) d[i] = v;
    return dst;
}

QUDS_WEAK int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    for (size_t i = 0; i < n; i++) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

QUDS_WEAK size_t strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

#ifdef QUDS_WASM

__attribute__((import_module("env"), import_name("quds_wasm_write")))
extern void quds_wasm_write(const char *data, int32_t len);

extern unsigned char __heap_base;

typedef struct QudsWasmBlock {
    size_t size;
    size_t is_free;
    struct QudsWasmBlock *next;
    size_t _pad;
} QudsWasmBlock;

static QudsWasmBlock *g_wasm_head = NULL;
static QudsWasmBlock *g_wasm_tail = NULL;
static uintptr_t g_wasm_brk = 0;
static uintptr_t g_wasm_end = 0;

void quds_kprint(const char *data, size_t len) {
    if (data && len > 0) {
        quds_wasm_write(data, (int32_t)len);
    }
}

_Noreturn void quds_kpanic(const char *file, uint32_t line, const char *msg, size_t len) {
    (void)file;
    (void)line;
    quds_kprint("panic: ", 7);
    if (msg && len > 0) quds_kprint(msg, len);
    quds_kprint("\n", 1);
    __builtin_trap();
}

void *quds_kalloc(size_t size) {
    if (size == 0) size = 16;
    size = (size + 15U) & ~(size_t)15U;

    if (g_wasm_brk == 0) {
        g_wasm_brk = ((uintptr_t)&__heap_base + 15U) & ~(uintptr_t)15U;
        g_wasm_end = (uintptr_t)__builtin_wasm_memory_size(0) * (uintptr_t)65536U;
    }

    /* First-fit search with adjacent free-block coalescing */
    for (QudsWasmBlock *cur = g_wasm_head; cur != NULL; cur = cur->next) {
        if (cur->is_free) {
            while (cur->next && cur->next->is_free &&
                   ((uintptr_t)(cur + 1) + cur->size) == (uintptr_t)cur->next) {
                cur->size += sizeof(QudsWasmBlock) + cur->next->size;
                cur->next = cur->next->next;
                if (cur->next == NULL) g_wasm_tail = cur;
            }
            if (cur->size >= size) {
                if (cur->size >= size + sizeof(QudsWasmBlock) + 16U) {
                    QudsWasmBlock *rem = (QudsWasmBlock *)((unsigned char *)(cur + 1) + size);
                    rem->size = cur->size - size - sizeof(QudsWasmBlock);
                    rem->is_free = 1;
                    rem->next = cur->next;
                    rem->_pad = 0;
                    cur->size = size;
                    cur->next = rem;
                    if (g_wasm_tail == cur) g_wasm_tail = rem;
                }
                cur->is_free = 0;
                return (void *)(cur + 1);
            }
        }
    }

    size_t total = sizeof(QudsWasmBlock) + size;
    if (g_wasm_brk + total > g_wasm_end) {
        size_t deficit = (size_t)((g_wasm_brk + total) - g_wasm_end);
        size_t pages = (deficit + 65535U) / 65536U;
        if (__builtin_wasm_memory_grow(0, pages) == (size_t)-1) {
            quds_kpanic("quds_rt", 0, "wasm out of memory", 18);
        }
        g_wasm_end += (uintptr_t)pages * (uintptr_t)65536U;
    }

    QudsWasmBlock *blk = (QudsWasmBlock *)g_wasm_brk;
    g_wasm_brk += total;
    blk->size = size;
    blk->is_free = 0;
    blk->next = NULL;
    blk->_pad = 0;
    if (!g_wasm_head) {
        g_wasm_head = blk;
        g_wasm_tail = blk;
    } else {
        g_wasm_tail->next = blk;
        g_wasm_tail = blk;
    }
    return (void *)(blk + 1);
}

void quds_kfree(void *ptr, size_t size) {
    (void)size;
    if (!ptr) return;
    QudsWasmBlock *blk = ((QudsWasmBlock *)ptr) - 1;
    blk->is_free = 1;
}

QudsString quds_env_os(void) {
    return quds_str_lit("wasm", 4);
}

QudsString quds_env_arch(void) {
    return quds_str_lit("wasm32", 6);
}

/* Self-contained IEEE-754 math for WebAssembly (hardware ops + high-precision C11) */
double sqrt(double x) { return __builtin_sqrt(x); }
double floor(double x) { return __builtin_floor(x); }
double ceil(double x) { return __builtin_ceil(x); }
double fabs(double x) { return __builtin_fabs(x); }

double fmod(double x, double y) {
    if (y == 0.0) return 0.0;
    double q = __builtin_trunc(x / y);
    return x - q * y;
}

static double quds_wasm_sin_reduced(double r) {
    double r2 = r * r;
    return r * (1.0 + r2 * (-1.66666666666666657e-1 +
                      r2 * ( 8.33333333333333322e-3 +
                      r2 * (-1.98412698412698413e-4 +
                      r2 * ( 2.75573192239858925e-6 +
                      r2 * (-2.50521083854417202e-8 +
                      r2 * ( 1.60590438368216133e-10 +
                      r2 * (-7.64716373181981641e-13))))))));
}

static double quds_wasm_cos_reduced(double r) {
    double r2 = r * r;
    return 1.0 + r2 * (-0.5 +
                 r2 * ( 4.16666666666666644e-2 +
                 r2 * (-1.38888888888888894e-3 +
                 r2 * ( 2.48015873015873016e-5 +
                 r2 * (-2.75573192239858925e-7 +
                 r2 * ( 2.08767569878680990e-9 +
                 r2 * (-1.14707455977297247e-11)))))));
}

double sin(double x) {
    const double INV_HALF_PI = 0.63661977236758134308;
    const double HALF_PI_HI = 1.57079632673412561417;
    const double HALF_PI_LO = 6.07710050650619224932e-11;
    double qd = __builtin_floor(x * INV_HALF_PI + 0.5);
    int64_t q = (int64_t)qd;
    double r = (x - qd * HALF_PI_HI) - qd * HALF_PI_LO;
    int quad = (int)(q & 3);
    if (quad == 0) return quds_wasm_sin_reduced(r);
    if (quad == 1) return quds_wasm_cos_reduced(r);
    if (quad == 2) return -quds_wasm_sin_reduced(r);
    return -quds_wasm_cos_reduced(r);
}

double cos(double x) {
    const double INV_HALF_PI = 0.63661977236758134308;
    const double HALF_PI_HI = 1.57079632673412561417;
    const double HALF_PI_LO = 6.07710050650619224932e-11;
    double qd = __builtin_floor(x * INV_HALF_PI + 0.5);
    int64_t q = (int64_t)qd;
    double r = (x - qd * HALF_PI_HI) - qd * HALF_PI_LO;
    int quad = (int)(q & 3);
    if (quad == 0) return quds_wasm_cos_reduced(r);
    if (quad == 1) return -quds_wasm_sin_reduced(r);
    if (quad == 2) return -quds_wasm_cos_reduced(r);
    return quds_wasm_sin_reduced(r);
}

double tan(double x) {
    double c = cos(x);
    if (c == 0.0) return 0.0;
    return sin(x) / c;
}

static double quds_wasm_atan_pos(double x) {
    const double HALF_PI = 1.57079632679489661923;
    const double SIXTH_PI = 0.52359877559829887308;
    const double SQRT3 = 1.73205080756887729353;
    const double TAN_PI_12 = 0.26794919243112270647;
    bool invert = false;
    bool shift = false;
    if (x > 1.0) {
        x = 1.0 / x;
        invert = true;
    }
    if (x > TAN_PI_12) {
        x = (x * SQRT3 - 1.0) / (SQRT3 + x);
        shift = true;
    }
    double x2 = x * x;
    double res = x * (1.0 + x2 * (-1.0/3.0 +
                       x2 * ( 1.0/5.0 +
                       x2 * (-1.0/7.0 +
                       x2 * ( 1.0/9.0 +
                       x2 * (-1.0/11.0 +
                       x2 * ( 1.0/13.0 +
                       x2 * (-1.0/15.0 +
                       x2 * ( 1.0/17.0)))))))));
    if (shift) res += SIXTH_PI;
    if (invert) res = HALF_PI - res;
    return res;
}

double atan2(double y, double x) {
    const double PI = 3.14159265358979323846;
    const double HALF_PI = 1.57079632679489661923;
    if (x == 0.0) {
        if (y > 0.0) return HALF_PI;
        if (y < 0.0) return -HALF_PI;
        return 0.0;
    }
    double a = quds_wasm_atan_pos(fabs(y / x));
    if (x > 0.0) return y < 0.0 ? -a : a;
    return y < 0.0 ? -(PI - a) : (PI - a);
}

double asin(double x) {
    if (x <= -1.0) return -1.57079632679489661923;
    if (x >= 1.0) return 1.57079632679489661923;
    return atan2(x, sqrt(1.0 - x * x));
}

double acos(double x) {
    if (x <= -1.0) return 3.14159265358979323846;
    if (x >= 1.0) return 0.0;
    return atan2(sqrt(1.0 - x * x), x);
}

double exp(double x) {
    if (x > 709.78) return 1.7976931348623157e308;
    if (x < -745.13) return 0.0;
    const double INV_LN2 = 1.44269504088896340736;
    const double LN2_HI = 0.69314718036912381649;
    const double LN2_LO = 1.90821492927058770002e-10;
    double kd = __builtin_floor(x * INV_LN2 + 0.5);
    int64_t k = (int64_t)kd;
    double r = (x - kd * LN2_HI) - kd * LN2_LO;
    double p = 1.0 + r * (1.0 + r * (0.5 + r * (1.0/6.0 + r * (1.0/24.0 +
                     r * (1.0/120.0 + r * (1.0/720.0 + r * (1.0/5040.0 +
                     r * (1.0/40320.0 + r * (1.0/362880.0 + r * (1.0/3628800.0))))))))));
    union { double d; uint64_t u; } scale;
    int64_t biased = k + 1023;
    if (biased <= 0) return 0.0;
    if (biased >= 2047) return 1.7976931348623157e308;
    scale.u = (uint64_t)biased << 52;
    return p * scale.d;
}

double log(double x) {
    if (x <= 0.0) return -1.7976931348623157e308;
    const double LN2 = 0.69314718055994530942;
    union { double d; uint64_t u; } v;
    v.d = x;
    int64_t k = (int64_t)((v.u >> 52) & 0x7FFULL) - 1023;
    v.u = (v.u & 0x000FFFFFFFFFFFFFULL) | (1023ULL << 52);
    double m = v.d;
    if (m > 1.4142135623730950488) {
        m *= 0.5;
        k += 1;
    }
    double t = (m - 1.0) / (m + 1.0);
    double t2 = t * t;
    double s = t * (1.0 + t2 * (1.0/3.0 + t2 * (1.0/5.0 + t2 * (1.0/7.0 +
                    t2 * (1.0/9.0 + t2 * (1.0/11.0 + t2 * (1.0/13.0 + t2 * (1.0/15.0))))))));
    return 2.0 * s + (double)k * LN2;
}

double pow(double x, double y) {
    if (y == 0.0) return 1.0;
    if (x == 0.0) return 0.0;
    double yi = __builtin_trunc(y);
    if (y == yi && fabs(yi) < 1e9) {
        int64_t n = (int64_t)yi;
        bool neg = n < 0;
        uint64_t e = neg ? (uint64_t)(-n) : (uint64_t)n;
        double base = x;
        double acc = 1.0;
        while (e > 0) {
            if (e & 1ULL) acc *= base;
            base *= base;
            e >>= 1;
        }
        return neg ? (1.0 / acc) : acc;
    }
    if (x < 0.0) return 0.0;
    return exp(y * log(x));
}

#else /* Bare-metal freestanding kernel hooks */

QUDS_WEAK _Noreturn void quds_kpanic(const char *file, uint32_t line, const char *msg, size_t len) {
    (void)file;
    (void)line;
    (void)msg;
    (void)len;
    for (;;) {
    }
}

QUDS_WEAK void *quds_kalloc(size_t size) {
    (void)size;
    quds_kpanic("quds_rt", 0, "no kernel allocator registered", 30);
}

QUDS_WEAK void quds_kfree(void *ptr, size_t size) {
    (void)ptr;
    (void)size;
}

QUDS_WEAK void quds_kprint(const char *data, size_t len) {
    (void)data;
    (void)len;
}

#endif /* QUDS_WASM */

void *quds_rt_alloc(size_t size) {
    if (size == 0) size = 1;
    void *p = quds_kalloc(size);
    if (!p) {
        quds_kpanic("quds_rt", 0, "kernel out of memory", 20);
    }
    g_mem_stats.total_allocs++;
    g_mem_stats.live_allocs++;
    g_mem_stats.live_bytes += size;
    if (g_mem_stats.live_bytes > g_mem_stats.peak_bytes) {
        g_mem_stats.peak_bytes = g_mem_stats.live_bytes;
    }
    return p;
}

void *quds_rt_realloc(void *ptr, size_t old_size, size_t new_size) {
    if (!ptr) return quds_rt_alloc(new_size);
    if (new_size == 0) new_size = 1;
    void *p = quds_rt_alloc(new_size);
    size_t copy_n = old_size < new_size ? old_size : new_size;
    if (copy_n > 0) memcpy(p, ptr, copy_n);
    quds_rt_free(ptr, old_size);
    return p;
}

void quds_rt_free(void *ptr, size_t size) {
    if (!ptr) return;
    quds_kfree(ptr, size);
    g_mem_stats.total_frees++;
    if (g_mem_stats.live_allocs > 0) g_mem_stats.live_allocs--;
    if (g_mem_stats.live_bytes >= size) {
        g_mem_stats.live_bytes -= size;
    } else {
        g_mem_stats.live_bytes = 0;
    }
}

QudsMemStats quds_rt_mem_stats(void) {
    return g_mem_stats;
}

void quds_rt_record_reuse(void) {
    g_mem_stats.in_place_reuses++;
}

void quds_rt_assert_no_leaks(void) {
    if (g_mem_stats.live_allocs != 0) {
        quds_kpanic("quds_rt", 0, "memory leak detected", 20);
    }
}

#else /* Hosted OS runtime */

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sys/stat.h>

typedef SRWLOCK QudsOsMutex;
typedef CONDITION_VARIABLE QudsOsCond;
typedef HANDLE QudsOsThread;
#define QUDS_OS_MUTEX_INIT SRWLOCK_INIT
static inline void quds_os_mutex_init(QudsOsMutex *m) { InitializeSRWLock(m); }
static inline void quds_os_mutex_destroy(QudsOsMutex *m) { (void)m; }
static inline void quds_os_mutex_lock(QudsOsMutex *m) { AcquireSRWLockExclusive(m); }
static inline void quds_os_mutex_unlock(QudsOsMutex *m) { ReleaseSRWLockExclusive(m); }
static inline void quds_os_cond_init(QudsOsCond *c) { InitializeConditionVariable(c); }
static inline void quds_os_cond_destroy(QudsOsCond *c) { (void)c; }
static inline void quds_os_cond_wait(QudsOsCond *c, QudsOsMutex *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static inline void quds_os_cond_signal(QudsOsCond *c) { WakeConditionVariable(c); }
static inline void quds_os_cond_broadcast(QudsOsCond *c) { WakeAllConditionVariable(c); }
#else
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>

typedef pthread_mutex_t QudsOsMutex;
typedef pthread_cond_t QudsOsCond;
typedef pthread_t QudsOsThread;
#define QUDS_OS_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
static inline void quds_os_mutex_init(QudsOsMutex *m) { pthread_mutex_init(m, NULL); }
static inline void quds_os_mutex_destroy(QudsOsMutex *m) { pthread_mutex_destroy(m); }
static inline void quds_os_mutex_lock(QudsOsMutex *m) { pthread_mutex_lock(m); }
static inline void quds_os_mutex_unlock(QudsOsMutex *m) { pthread_mutex_unlock(m); }
static inline void quds_os_cond_init(QudsOsCond *c) { pthread_cond_init(c, NULL); }
static inline void quds_os_cond_destroy(QudsOsCond *c) { pthread_cond_destroy(c); }
static inline void quds_os_cond_wait(QudsOsCond *c, QudsOsMutex *m) { pthread_cond_wait(c, m); }
static inline void quds_os_cond_signal(QudsOsCond *c) { pthread_cond_signal(c); }
static inline void quds_os_cond_broadcast(QudsOsCond *c) { pthread_cond_broadcast(c); }
#endif

static QudsOsMutex g_mem_mtx = QUDS_OS_MUTEX_INIT;

void *quds_rt_alloc(size_t size) {
    if (size == 0) size = 1;
    void *p = malloc(size);
    if (!p) {
        fprintf(stderr, "quds_rt: out of memory allocating %zu bytes\n", size);
        abort();
    }
    quds_os_mutex_lock(&g_mem_mtx);
    g_mem_stats.total_allocs++;
    g_mem_stats.live_allocs++;
    g_mem_stats.live_bytes += size;
    if (g_mem_stats.live_bytes > g_mem_stats.peak_bytes) {
        g_mem_stats.peak_bytes = g_mem_stats.live_bytes;
    }
    quds_os_mutex_unlock(&g_mem_mtx);
    return p;
}

void *quds_rt_realloc(void *ptr, size_t old_size, size_t new_size) {
    if (!ptr) {
        return quds_rt_alloc(new_size);
    }
    if (new_size == 0) new_size = 1;
    void *p = realloc(ptr, new_size);
    if (!p) {
        fprintf(stderr, "quds_rt: out of memory reallocating %zu bytes\n", new_size);
        abort();
    }
    quds_os_mutex_lock(&g_mem_mtx);
    if (new_size >= old_size) {
        g_mem_stats.live_bytes += (new_size - old_size);
    } else if (g_mem_stats.live_bytes >= (old_size - new_size)) {
        g_mem_stats.live_bytes -= (old_size - new_size);
    }
    if (g_mem_stats.live_bytes > g_mem_stats.peak_bytes) {
        g_mem_stats.peak_bytes = g_mem_stats.live_bytes;
    }
    quds_os_mutex_unlock(&g_mem_mtx);
    return p;
}

void quds_rt_free(void *ptr, size_t size) {
    if (!ptr) return;
    free(ptr);
    quds_os_mutex_lock(&g_mem_mtx);
    g_mem_stats.total_frees++;
    if (g_mem_stats.live_allocs > 0) g_mem_stats.live_allocs--;
    if (g_mem_stats.live_bytes >= size) {
        g_mem_stats.live_bytes -= size;
    } else {
        g_mem_stats.live_bytes = 0;
    }
    quds_os_mutex_unlock(&g_mem_mtx);
}

QudsMemStats quds_rt_mem_stats(void) {
    quds_os_mutex_lock(&g_mem_mtx);
    QudsMemStats s = g_mem_stats;
    quds_os_mutex_unlock(&g_mem_mtx);
    return s;
}

void quds_rt_record_reuse(void) {
    quds_os_mutex_lock(&g_mem_mtx);
    g_mem_stats.in_place_reuses++;
    quds_os_mutex_unlock(&g_mem_mtx);
}

void quds_rt_assert_no_leaks(void) {
    QudsMemStats s = quds_rt_mem_stats();
    if (s.live_allocs != 0) {
        fprintf(stderr,
                "quds_rt: memory leak detected (%" PRIu64 " live allocations, %" PRIu64 " bytes)\n",
                s.live_allocs, s.live_bytes);
        exit(2);
    }
}

#endif /* QUDS_FREESTANDING */

/* =========================================================================
 * Scoped Linear Arena Allocator
 * ========================================================================= */
QudsRtArena quds_rt_arena_new(size_t chunk_size) {
    QudsRtArena a;
    a.head = NULL;
    a.default_chunk_size = chunk_size ? chunk_size : 16384;
    a.total_bytes = 0;
    return a;
}

void *quds_rt_arena_alloc(QudsRtArena *arena, size_t size, size_t align) {
    if (size == 0) size = 1;
    if (align == 0) align = sizeof(void *);
    if (arena->head) {
        size_t aligned = (arena->head->used + (align - 1)) & ~(align - 1);
        if (aligned + size <= arena->head->cap) {
            void *p = arena->head->data + aligned;
            memset(p, 0, size);
            arena->head->used = aligned + size;
            arena->total_bytes += size;
            return p;
        }
    }
    size_t cap = arena->default_chunk_size;
    if (size + align > cap) cap = size + align;
    QudsRtArenaChunk *ch = (QudsRtArenaChunk *)quds_rt_alloc(sizeof(QudsRtArenaChunk) + cap);
    ch->next = arena->head;
    ch->cap = cap;
    ch->used = 0;
    arena->head = ch;
    size_t aligned = (ch->used + (align - 1)) & ~(align - 1);
    void *p = ch->data + aligned;
    memset(p, 0, size);
    ch->used = aligned + size;
    arena->total_bytes += size;
    return p;
}

void quds_rt_arena_reset(QudsRtArena *arena) {
    for (QudsRtArenaChunk *ch = arena->head; ch != NULL; ch = ch->next) {
        ch->used = 0;
    }
    arena->total_bytes = 0;
}

void quds_rt_arena_destroy(QudsRtArena *arena) {
    QudsRtArenaChunk *ch = arena->head;
    while (ch) {
        QudsRtArenaChunk *next = ch->next;
        quds_rt_free(ch, sizeof(QudsRtArenaChunk) + ch->cap);
        ch = next;
    }
    arena->head = NULL;
    arena->total_bytes = 0;
}

/* =========================================================================
 * UTF-8 SSO String + RC + Perceus Reuse + Unicode Views
 * ========================================================================= */
static QudsString str_alloc_heap(const char *data, int64_t len, size_t min_cap) {
    size_t cap = min_cap < (size_t)len + 1 ? (size_t)len + 1 : min_cap;
    QudsStrHeap *h = (QudsStrHeap *)quds_rt_alloc(sizeof(QudsStrHeap) + cap);
    h->rc = 1;
    h->flags = 0;
    h->cap = cap;
    h->byte_len = len;
    if (len > 0 && data) {
        memcpy(h->data, data, (size_t)len);
    }
    h->data[len] = '\0';
    QudsString s;
    memset(&s, 0, sizeof(s));
    s.tag = 2;
    s.u.heap = h;
    return s;
}

QudsString quds_str_from_utf8(const char *data, int64_t byte_len) {
    if (byte_len <= 0) {
        return quds_str_lit("", 0);
    }
    if (byte_len <= QUDS_STR_SSO_MAX) {
        return quds_str_lit(data, byte_len);
    }
    return str_alloc_heap(data, byte_len, (size_t)byte_len + 1);
}

QudsString quds_str_retain(QudsString s) {
    if (s.tag == 2 && s.u.heap) {
        quds_rc_inc(&s.u.heap->rc);
    }
    return s;
}

void quds_str_release(QudsString s) {
    if (s.tag == 2 && s.u.heap) {
        if (quds_rc_dec(&s.u.heap->rc) == 0) {
            quds_rt_free(s.u.heap, sizeof(QudsStrHeap) + s.u.heap->cap);
        }
    }
}

QudsString quds_str_from_raw(const uint8_t *data, int64_t byte_len) {
    if (!data || byte_len <= 0) return quds_str_lit("", 0);
    return quds_str_from_utf8((const char *)data, byte_len);
}

QudsString quds_str_from_cstr(const uint8_t *cstr) {
    if (!cstr) return quds_str_lit("", 0);
    int64_t len = 0;
    while (cstr[len] != 0) len++;
    if (len <= 0) return quds_str_lit("", 0);
    return quds_str_from_utf8((const char *)cstr, len);
}

static uint32_t quds_utf8_decode_next(const uint8_t *s, int64_t len, int64_t *pos) {
    int64_t i = *pos;
    if (i >= len) return 0;
    uint8_t c = s[i++];
    if (c < 0x80) { *pos = i; return (uint32_t)c; }
    if ((c & 0xE0) == 0xC0 && i < len) {
        uint32_t cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(s[i++] & 0x3F);
        *pos = i; return cp;
    }
    if ((c & 0xF0) == 0xE0 && i + 1 < len) {
        uint32_t cp = ((uint32_t)(c & 0x0F) << 12) |
                      ((uint32_t)(s[i] & 0x3F) << 6) |
                      (uint32_t)(s[i + 1] & 0x3F);
        *pos = i + 2; return cp;
    }
    if ((c & 0xF8) == 0xF0 && i + 2 < len) {
        uint32_t cp = ((uint32_t)(c & 0x07) << 18) |
                      ((uint32_t)(s[i] & 0x3F) << 12) |
                      ((uint32_t)(s[i + 1] & 0x3F) << 6) |
                      (uint32_t)(s[i + 2] & 0x3F);
        *pos = i + 3; return cp;
    }
    *pos = i;
    return 0xFFFD;
}

int64_t quds_str_utf16_len(QudsString s) {
    const uint8_t *p = (const uint8_t *)quds_str_data(&s);
    int64_t len = quds_str_len(s);
    int64_t pos = 0, units = 0;
    while (pos < len) {
        uint32_t cp = quds_utf8_decode_next(p, len, &pos);
        units += (cp > 0xFFFF) ? 2 : 1;
    }
    return units;
}

int64_t quds_str_encode_utf16(QudsString s, uint16_t *out, int64_t cap) {
    if (!out || cap <= 0) return 0;
    const uint8_t *p = (const uint8_t *)quds_str_data(&s);
    int64_t len = quds_str_len(s);
    int64_t pos = 0, n = 0;
    while (pos < len && n + 1 < cap) {
        uint32_t cp = quds_utf8_decode_next(p, len, &pos);
        if (cp <= 0xFFFF) {
            out[n++] = (uint16_t)cp;
        } else if (n + 2 < cap) {
            cp -= 0x10000;
            out[n++] = (uint16_t)(0xD800 | (cp >> 10));
            out[n++] = (uint16_t)(0xDC00 | (cp & 0x3FF));
        } else {
            break;
        }
    }
    out[n] = 0;
    return n;
}

QudsString quds_str_from_utf16(const uint16_t *wstr, int64_t len) {
    if (!wstr) return quds_str_lit("", 0);
    if (len < 0) {
        len = 0;
        while (wstr[len] != 0) len++;
    }
    if (len == 0) return quds_str_lit("", 0);
    /* Worst-case UTF-8 expansion is 3 bytes per UTF-16 code unit */
    size_t cap = (size_t)len * 3 + 1;
    char *tmp = (char *)quds_rt_alloc(cap);
    int64_t out_n = 0;
    for (int64_t i = 0; i < len; i++) {
        uint32_t cp = (uint32_t)wstr[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            uint32_t lo = (uint32_t)wstr[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                i++;
            }
        }
        if (cp < 0x80) {
            tmp[out_n++] = (char)cp;
        } else if (cp < 0x800) {
            tmp[out_n++] = (char)(0xC0 | (cp >> 6));
            tmp[out_n++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            tmp[out_n++] = (char)(0xE0 | (cp >> 12));
            tmp[out_n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[out_n++] = (char)(0x80 | (cp & 0x3F));
        } else {
            tmp[out_n++] = (char)(0xF0 | (cp >> 18));
            tmp[out_n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            tmp[out_n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[out_n++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    QudsString res = quds_str_from_utf8(tmp, out_n);
    quds_rt_free(tmp, cap);
    return res;
}

int64_t quds_str_copy_bytes(QudsString s, uint8_t *dst, int64_t max_len) {
    int64_t n = quds_str_len(s);
    if (!dst || max_len <= 0 || n <= 0) return 0;
    if (n > max_len) n = max_len;
    memcpy(dst, quds_str_data(&s), (size_t)n);
    return n;
}

QudsString quds_str_concat(QudsString a, QudsString b) {
    int64_t la = quds_str_len(a);
    int64_t lb = quds_str_len(b);
    if (la == 0) return quds_str_retain(b);
    if (lb == 0) return quds_str_retain(a);
    int64_t total = la + lb;
    if (total <= QUDS_STR_SSO_MAX) {
        QudsString out;
        memset(&out, 0, sizeof(out));
        out.tag = 1;
        out.inline_len = (uint8_t)total;
        memcpy(out.u.sso, quds_str_data(&a), (size_t)la);
        memcpy(out.u.sso + la, quds_str_data(&b), (size_t)lb);
        out.u.sso[total] = '\0';
        return out;
    }
    /* Allocate slightly extra headroom so future owned appends reuse in place */
    size_t cap = (size_t)total + 1;
    if (cap < 64) cap = 64;
    QudsString out = str_alloc_heap(NULL, total, cap);
    memcpy(out.u.heap->data, quds_str_data(&a), (size_t)la);
    memcpy(out.u.heap->data + la, quds_str_data(&b), (size_t)lb);
    out.u.heap->data[total] = '\0';
    return out;
}

QudsString quds_str_concat_owned(QudsString a, QudsString b) {
    int64_t la = quds_str_len(a);
    int64_t lb = quds_str_len(b);
    if (lb == 0) return a;
    if (la == 0) {
        quds_str_release(a);
        return quds_str_retain(b);
    }
    int64_t total = la + lb;
    /* Perceus in-place reuse when `a` is a uniquely owned heap string (rc == 1) */
    if (a.tag == 2 && a.u.heap && quds_rc_load(&a.u.heap->rc) == 1) {
        if ((size_t)total + 1 <= a.u.heap->cap) {
            memcpy(a.u.heap->data + la, quds_str_data(&b), (size_t)lb);
            a.u.heap->byte_len = total;
            a.u.heap->data[total] = '\0';
            quds_rt_record_reuse();
            return a;
        }
        size_t old_cap = a.u.heap->cap;
        size_t new_cap = old_cap * 2;
        while (new_cap < (size_t)total + 1) new_cap *= 2;
        QudsStrHeap *h = (QudsStrHeap *)quds_rt_realloc(
            a.u.heap, sizeof(QudsStrHeap) + old_cap, sizeof(QudsStrHeap) + new_cap);
        h->cap = new_cap;
        memcpy(h->data + la, quds_str_data(&b), (size_t)lb);
        h->byte_len = total;
        h->data[total] = '\0';
        a.u.heap = h;
        quds_rt_record_reuse();
        return a;
    }
    QudsString out = quds_str_concat(a, b);
    quds_str_release(a);
    return out;
}

QudsString quds_str_slice_copy(QudsString s, int64_t start, int64_t end) {
    int64_t len = quds_str_len(s);
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (end <= start) return quds_str_lit("", 0);
    return quds_str_from_utf8(quds_str_data(&s) + start, end - start);
}

QudsStringView quds_str_view(const QudsString *s, int64_t start, int64_t end) {
    int64_t len = quds_str_len(*s);
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (end <= start) {
        QudsStringView empty = {"", 0};
        return empty;
    }
    QudsStringView v;
    v.data = quds_str_data(s) + start;
    v.byte_len = end - start;
    return v;
}

static uint32_t utf8_decode_one(const unsigned char *p, size_t rem, size_t *consumed) {
    if (rem == 0) {
        *consumed = 0;
        return 0;
    }
    unsigned char b0 = p[0];
    if (b0 < 0x80) {
        *consumed = 1;
        return b0;
    } else if ((b0 & 0xE0) == 0xC0 && rem >= 2) {
        *consumed = 2;
        return ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
    } else if ((b0 & 0xF0) == 0xE0 && rem >= 3) {
        *consumed = 3;
        return ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (uint32_t)(p[2] & 0x3F);
    } else if ((b0 & 0xF8) == 0xF0 && rem >= 4) {
        *consumed = 4;
        return ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
               ((uint32_t)(p[2] & 0x3F) << 6) | (uint32_t)(p[3] & 0x3F);
    }
    *consumed = 1;
    return 0xFFFD;
}

static bool is_combining_mark(uint32_t cp) {
    /* Combining Diacritical Marks, Arabic tashkeel/harakat, Hebrew points, Variation Selectors */
    if (cp >= 0x0300 && cp <= 0x036F) return true;
    if (cp >= 0x064B && cp <= 0x065F) return true; /* Arabic Fathatan..Wavy Hamza Below */
    if (cp == 0x0670) return true;                 /* Arabic Superscript Alef */
    if (cp >= 0x06D6 && cp <= 0x06ED) return true; /* Arabic Koranic annotation marks */
    if (cp >= 0x0591 && cp <= 0x05BD) return true; /* Hebrew points */
    if (cp >= 0xFE00 && cp <= 0xFE0F) return true; /* Variation selectors */
    if (cp >= 0x1F3FB && cp <= 0x1F3FF) return true; /* Emoji skin-tone modifiers */
    return false;
}

int64_t quds_str_char_count(QudsString s) {
    const unsigned char *p = (const unsigned char *)quds_str_data(&s);
    size_t len = (size_t)quds_str_len(s);
    int64_t count = 0;
    size_t i = 0;
    while (i < len) {
        size_t adv = 0;
        (void)utf8_decode_one(p + i, len - i, &adv);
        i += adv ? adv : 1;
        count++;
    }
    return count;
}

QudsString quds_str_from_codepoint(int64_t cp) {
    if (cp < 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return quds_str_lit("", 0);
    }
    char buf[4];
    int64_t n = 0;
    uint32_t u = (uint32_t)cp;
    if (u < 0x80) {
        buf[0] = (char)u;
        n = 1;
    } else if (u < 0x800) {
        buf[0] = (char)(0xC0 | (u >> 6));
        buf[1] = (char)(0x80 | (u & 0x3F));
        n = 2;
    } else if (u < 0x10000) {
        buf[0] = (char)(0xE0 | (u >> 12));
        buf[1] = (char)(0x80 | ((u >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (u & 0x3F));
        n = 3;
    } else {
        buf[0] = (char)(0xF0 | (u >> 18));
        buf[1] = (char)(0x80 | ((u >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((u >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (u & 0x3F));
        n = 4;
    }
    return quds_str_from_utf8(buf, n);
}

QudsString quds_str_char_slice(QudsString s, int64_t start_char, int64_t end_char) {
    if (start_char < 0) start_char = 0;
    if (end_char <= start_char) return quds_str_lit("", 0);
    const unsigned char *p = (const unsigned char *)quds_str_data(&s);
    size_t len = (size_t)quds_str_len(s);
    size_t byte_start = len;
    size_t byte_end = len;
    int64_t idx = 0;
    size_t i = 0;
    while (i < len) {
        if (idx == start_char) byte_start = i;
        if (idx == end_char) {
            byte_end = i;
            break;
        }
        size_t adv = 0;
        (void)utf8_decode_one(p + i, len - i, &adv);
        i += adv ? adv : 1;
        idx++;
    }
    if (byte_start >= len || byte_end <= byte_start) {
        return quds_str_lit("", 0);
    }
    return quds_str_from_utf8((const char *)(p + byte_start), (int64_t)(byte_end - byte_start));
}

int64_t quds_str_codepoint_at(QudsString s, int64_t char_idx) {
    if (char_idx < 0) return -1;
    const unsigned char *p = (const unsigned char *)quds_str_data(&s);
    size_t len = (size_t)quds_str_len(s);
    int64_t idx = 0;
    size_t i = 0;
    while (i < len) {
        size_t adv = 0;
        uint32_t cp = utf8_decode_one(p + i, len - i, &adv);
        if (idx == char_idx) return (int64_t)cp;
        i += adv ? adv : 1;
        idx++;
    }
    return -1;
}

int64_t quds_str_grapheme_count(QudsString s) {
    const unsigned char *p = (const unsigned char *)quds_str_data(&s);
    size_t len = (size_t)quds_str_len(s);
    int64_t count = 0;
    size_t i = 0;
    bool prev_zwj = false;
    while (i < len) {
        size_t adv = 0;
        uint32_t cp = utf8_decode_one(p + i, len - i, &adv);
        i += adv ? adv : 1;
        if (cp == 0x200D) { /* Zero-Width Joiner joins next emoji/character */
            prev_zwj = true;
            continue;
        }
        if (prev_zwj) {
            prev_zwj = false;
            continue;
        }
        if (count > 0 && is_combining_mark(cp)) {
            continue;
        }
        count++;
    }
    return count;
}

bool quds_str_contains(QudsString s, QudsString sub) {
    int64_t ls = quds_str_len(s);
    int64_t lsub = quds_str_len(sub);
    if (lsub == 0) return true;
    if (lsub > ls) return false;
    const char *ds = quds_str_data(&s);
    const char *dsub = quds_str_data(&sub);
    for (int64_t i = 0; i <= ls - lsub; i++) {
        if (memcmp(ds + i, dsub, (size_t)lsub) == 0) {
            return true;
        }
    }
    return false;
}

bool quds_str_starts_with(QudsString s, QudsString prefix) {
    int64_t ls = quds_str_len(s);
    int64_t lp = quds_str_len(prefix);
    if (lp > ls) return false;
    if (lp == 0) return true;
    return memcmp(quds_str_data(&s), quds_str_data(&prefix), (size_t)lp) == 0;
}

bool quds_str_ends_with(QudsString s, QudsString suffix) {
    int64_t ls = quds_str_len(s);
    int64_t lf = quds_str_len(suffix);
    if (lf > ls) return false;
    if (lf == 0) return true;
    return memcmp(quds_str_data(&s) + (ls - lf), quds_str_data(&suffix), (size_t)lf) == 0;
}

#ifdef QUDS_FREESTANDING

static int fs_fmt_u64(char *buf, uint64_t v) {
    char tmp[24];
    int n = 0;
    if (v == 0) {
        buf[0] = '0';
        return 1;
    }
    while (v > 0) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    for (int i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
    return n;
}

static int fs_fmt_i64(char *buf, int64_t v) {
    if (v < 0) {
        buf[0] = '-';
        uint64_t uv = (uint64_t)(-(v + 1)) + 1;
        return 1 + fs_fmt_u64(buf + 1, uv);
    }
    return fs_fmt_u64(buf, (uint64_t)v);
}

QudsString quds_i64_to_str(int64_t v) {
    char buf[32];
    int n = fs_fmt_i64(buf, v);
    return quds_str_from_utf8(buf, n);
}

QudsString quds_u64_to_str(uint64_t v) {
    char buf[32];
    int n = fs_fmt_u64(buf, v);
    return quds_str_from_utf8(buf, n);
}

QudsString quds_f64_to_str(double v) {
    return quds_i64_to_str((int64_t)v);
}

QudsString quds_bool_to_str(bool v) {
    return v ? quds_str_lit("true", 4) : quds_str_lit("false", 5);
}

void quds_write_i64(int64_t v) {
    char buf[32];
    int n = fs_fmt_i64(buf, v);
    quds_kprint(buf, (size_t)n);
}

void quds_write_u64(uint64_t v) {
    char buf[32];
    int n = fs_fmt_u64(buf, v);
    quds_kprint(buf, (size_t)n);
}

void quds_write_f64(double v) {
    quds_write_i64((int64_t)v);
}

void quds_write_bool(bool v) {
    quds_kprint(v ? "true" : "false", v ? 4 : 5);
}

void quds_write_str(QudsString v) {
    int64_t len = quds_str_len(v);
    if (len > 0) quds_kprint(quds_str_data(&v), (size_t)len);
}

void quds_print_i64(int64_t v) { quds_write_i64(v); quds_kprint("\n", 1); }
void quds_print_u64(uint64_t v) { quds_write_u64(v); quds_kprint("\n", 1); }
void quds_print_f64(double v) { quds_write_f64(v); quds_kprint("\n", 1); }
void quds_print_bool(bool v) { quds_write_bool(v); quds_kprint("\n", 1); }
void quds_print_str(QudsString v) { quds_write_str(v); quds_kprint("\n", 1); }

_Noreturn void quds_panic(const char *file, uint32_t line, QudsString msg) {
    quds_kpanic(file, line, quds_str_data(&msg), (size_t)quds_str_len(msg));
}

#else

QudsString quds_i64_to_str(int64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRId64, v);
    return quds_str_from_utf8(buf, n > 0 ? n : 0);
}

QudsString quds_u64_to_str(uint64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRIu64, v);
    return quds_str_from_utf8(buf, n > 0 ? n : 0);
}

QudsString quds_f64_to_str(double v) {
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%.15g", v);
    return quds_str_from_utf8(buf, n > 0 ? n : 0);
}

QudsString quds_bool_to_str(bool v) {
    return v ? quds_str_lit("true", 4) : quds_str_lit("false", 5);
}

/* =========================================================================
 * I/O & Safety Checks
 * ========================================================================= */
void quds_write_i64(int64_t v) {
    printf("%" PRId64, v);
}

void quds_write_u64(uint64_t v) {
    printf("%" PRIu64, v);
}

void quds_write_f64(double v) {
    printf("%.15g", v);
}

void quds_write_bool(bool v) {
    fputs(v ? "true" : "false", stdout);
}

void quds_write_str(QudsString v) {
    int64_t len = quds_str_len(v);
    if (len > 0) {
        fwrite(quds_str_data(&v), 1, (size_t)len, stdout);
    }
}

void quds_print_i64(int64_t v) {
    quds_write_i64(v);
    fputc('\n', stdout);
}

void quds_print_u64(uint64_t v) {
    quds_write_u64(v);
    fputc('\n', stdout);
}

void quds_print_f64(double v) {
    quds_write_f64(v);
    fputc('\n', stdout);
}

void quds_print_bool(bool v) {
    quds_write_bool(v);
    fputc('\n', stdout);
}

void quds_print_str(QudsString v) {
    quds_write_str(v);
    fputc('\n', stdout);
}

_Noreturn void quds_panic(const char *file, uint32_t line, QudsString msg) {
    fprintf(stderr, "panic at %s:%u: ", file ? file : "<unknown>", line);
    int64_t len = quds_str_len(msg);
    if (len > 0) {
        fwrite(quds_str_data(&msg), 1, (size_t)len, stderr);
    }
    fputc('\n', stderr);
    exit(1);
}

#endif /* QUDS_FREESTANDING */

void quds_check_step(const char *file, uint32_t line, int64_t step) {
    if (step == 0) {
        quds_panic(file, line, quds_str_lit("range step cannot be 0", 22));
    }
}

void quds_check_repeat(const char *file, uint32_t line, int64_t count) {
    if (count < 0) {
        quds_panic(file, line, quds_str_lit("repeat count cannot be negative", 31));
    }
}

void quds_check_bounds(const char *file, uint32_t line, int64_t idx, int64_t len) {
    if (idx < 0 || idx >= len) {
#ifdef QUDS_FREESTANDING
        quds_panic(file, line, quds_str_lit("index out of bounds", 19));
#else
        char buf[96];
        int n = snprintf(buf, sizeof(buf),
                         "index %" PRId64 " out of bounds for length %" PRId64, idx, len);
        quds_panic(file, line, quds_str_lit(buf, n > 0 ? n : 0));
#endif
    }
}

/* quds_idiv_i64 and quds_mod_i64 are static inline in quds_rt.h */

/* =========================================================================
 * Phase 3: Heap Class RC + Weak References + Localized ORC Cycle Breaker
 * ========================================================================= */
static bool g_orc_enabled = true;
static uint64_t g_orc_cycles_freed = 0;
static QudsRcHeader **g_orc_roots = NULL;
static size_t g_orc_root_count = 0;
static size_t g_orc_root_cap = 0;
static bool g_orc_collecting = false;

void quds_orc_set_enabled(bool enabled) {
    g_orc_enabled = enabled;
}

uint64_t quds_orc_cycles_freed(void) {
    return g_orc_cycles_freed;
}

static void *orc_realloc(void *ptr, size_t old_bytes, size_t new_bytes) {
#ifdef QUDS_FREESTANDING
    void *np = quds_kalloc(new_bytes);
    if (ptr && old_bytes > 0) {
        size_t cp = old_bytes < new_bytes ? old_bytes : new_bytes;
        memcpy(np, ptr, cp);
        quds_kfree(ptr, old_bytes);
    }
    return np;
#else
    (void)old_bytes;
    return realloc(ptr, new_bytes);
#endif
}

static void orc_free(void *ptr, size_t bytes) {
    if (!ptr) return;
#ifdef QUDS_FREESTANDING
    quds_kfree(ptr, bytes);
#else
    (void)bytes;
    free(ptr);
#endif
}

static void orc_push_root(QudsRcHeader *hdr) {
    if (!g_orc_enabled || !hdr || !hdr->type_info || !hdr->type_info->is_cyclic || hdr->buffered) {
        return;
    }
    hdr->buffered = 1;
    hdr->color = QUDS_COLOR_PURPLE;
    if (g_orc_root_count >= g_orc_root_cap) {
        size_t oc = g_orc_root_cap;
        size_t nc = oc ? oc * 2 : 64;
        g_orc_roots = (QudsRcHeader **)orc_realloc(g_orc_roots, sizeof(QudsRcHeader *) * oc, sizeof(QudsRcHeader *) * nc);
        g_orc_root_cap = nc;
    }
    g_orc_roots[g_orc_root_count++] = hdr;
}

static void rc_free_memory_if_unreferenced(QudsRcHeader *hdr) {
    if (hdr->rc == 0 && hdr->weak_rc == 0 && !hdr->buffered) {
        quds_rt_free(hdr, hdr->type_info->size);
    }
}

void *quds_rc_alloc(const QudsTypeInfo *info) {
    QudsRcHeader *hdr = (QudsRcHeader *)quds_rt_alloc(info->size);
    memset(hdr, 0, info->size);
    hdr->rc = 1;
    hdr->weak_rc = 0;
    hdr->color = QUDS_COLOR_BLACK;
    hdr->buffered = 0;
    hdr->destroyed = 0;
    hdr->type_info = info;
    return (void *)hdr;
}

void quds_rc_retain(QudsRcHeader *hdr) {
    if (!hdr) return;
    quds_rc_inc(&hdr->rc);
    hdr->color = QUDS_COLOR_BLACK;
}

void quds_rc_release(QudsRcHeader *hdr) {
    if (!hdr || hdr->destroyed) return;
    if (quds_rc_load(&hdr->rc) == 0) return;
    uint32_t rem = quds_rc_dec(&hdr->rc);
    if (rem == 0) {
        hdr->destroyed = 1;
        if (hdr->type_info && hdr->type_info->destroy_fields) {
            hdr->type_info->destroy_fields(hdr);
        }
        rc_free_memory_if_unreferenced(hdr);
    } else if (g_orc_enabled && !g_orc_collecting && hdr->type_info && hdr->type_info->is_cyclic) {
        orc_push_root(hdr);
    }
}

QudsWeakRef quds_weak_create(QudsRcHeader *hdr) {
    QudsWeakRef w = { hdr };
    if (hdr) hdr->weak_rc++;
    return w;
}

QudsWeakRef quds_weak_retain(QudsWeakRef w) {
    if (w.hdr) w.hdr->weak_rc++;
    return w;
}

void quds_weak_release(QudsWeakRef w) {
    if (!w.hdr) return;
    if (w.hdr->weak_rc > 0) w.hdr->weak_rc--;
    rc_free_memory_if_unreferenced(w.hdr);
}

void *quds_weak_upgrade(QudsWeakRef w) {
    if (!w.hdr || w.hdr->destroyed || w.hdr->rc == 0) {
        return NULL;
    }
    quds_rc_retain(w.hdr);
    return (void *)w.hdr;
}

/* Bacon-Rajan / Nim-ORC Localized Cycle Collection */
static void orc_mark_gray(QudsRcHeader *s);
static void orc_scan(QudsRcHeader *s);
static void orc_scan_black(QudsRcHeader *s);
static void orc_collect_white(QudsRcHeader *s, QudsRcHeader ***whites, size_t *wcount, size_t *wcap);

static void visit_mark_gray(QudsRcHeader *child, void *ctx) {
    (void)ctx;
    if (!child || child->destroyed) return;
    if (child->rc > 0) child->rc--;
    orc_mark_gray(child);
}

static void orc_mark_gray(QudsRcHeader *s) {
    if (!s || s->destroyed || s->color == QUDS_COLOR_GRAY) return;
    s->color = QUDS_COLOR_GRAY;
    if (s->type_info && s->type_info->trace_children) {
        s->type_info->trace_children(s, visit_mark_gray, NULL);
    }
}

static void visit_scan_black(QudsRcHeader *child, void *ctx) {
    (void)ctx;
    if (!child || child->destroyed) return;
    child->rc++;
    if (child->color != QUDS_COLOR_BLACK) {
        orc_scan_black(child);
    }
}

static void orc_scan_black(QudsRcHeader *s) {
    if (!s || s->destroyed) return;
    s->color = QUDS_COLOR_BLACK;
    if (s->type_info && s->type_info->trace_children) {
        s->type_info->trace_children(s, visit_scan_black, NULL);
    }
}

static void visit_scan(QudsRcHeader *child, void *ctx) {
    (void)ctx;
    orc_scan(child);
}

static void orc_scan(QudsRcHeader *s) {
    if (!s || s->destroyed || s->color != QUDS_COLOR_GRAY) return;
    if (s->rc > 0) {
        orc_scan_black(s);
    } else {
        s->color = QUDS_COLOR_WHITE;
        if (s->type_info && s->type_info->trace_children) {
            s->type_info->trace_children(s, visit_scan, NULL);
        }
    }
}

typedef struct WhiteList {
    QudsRcHeader ***items;
    size_t *count;
    size_t *cap;
} WhiteList;

static void visit_collect_white(QudsRcHeader *child, void *ctx) {
    WhiteList *wl = (WhiteList *)ctx;
    orc_collect_white(child, wl->items, wl->count, wl->cap);
}

static void orc_collect_white(QudsRcHeader *s, QudsRcHeader ***whites, size_t *wcount, size_t *wcap) {
    if (!s || s->destroyed || s->color != QUDS_COLOR_WHITE) return;
    s->color = QUDS_COLOR_BLACK;
    s->buffered = 0;
    s->destroyed = 1;
    if (*wcount >= *wcap) {
        size_t oc = *wcap;
        size_t nc = oc ? oc * 2 : 32;
        *whites = (QudsRcHeader **)orc_realloc(*whites, sizeof(QudsRcHeader *) * oc, sizeof(QudsRcHeader *) * nc);
        *wcap = nc;
    }
    (*whites)[(*wcount)++] = s;
    if (s->type_info && s->type_info->trace_children) {
        WhiteList wl = { whites, wcount, wcap };
        s->type_info->trace_children(s, visit_collect_white, &wl);
    }
}

void quds_orc_collect(void) {
    if (!g_orc_enabled || g_orc_root_count == 0 || g_orc_collecting) return;
    g_orc_collecting = true;

    size_t count = g_orc_root_count;
    size_t root_cap = g_orc_root_cap;
    QudsRcHeader **roots = g_orc_roots;
    g_orc_roots = NULL;
    g_orc_root_count = 0;
    g_orc_root_cap = 0;

    /* Phase A: Mark Roots */
    for (size_t i = 0; i < count; i++) {
        QudsRcHeader *s = roots[i];
        if (!s) continue;
        if (s->destroyed) {
            s->buffered = 0;
            rc_free_memory_if_unreferenced(s);
            roots[i] = NULL;
        } else if (s->color == QUDS_COLOR_PURPLE && s->rc > 0) {
            orc_mark_gray(s);
        } else {
            s->buffered = 0;
            roots[i] = NULL;
        }
    }

    /* Phase B: Scan Roots */
    for (size_t i = 0; i < count; i++) {
        if (roots[i]) orc_scan(roots[i]);
    }

    /* Phase C: Collect White Cycles */
    QudsRcHeader **whites = NULL;
    size_t wcount = 0, wcap = 0;
    for (size_t i = 0; i < count; i++) {
        QudsRcHeader *s = roots[i];
        if (!s) continue;
        s->buffered = 0;
        if (s->color == QUDS_COLOR_WHITE) {
            orc_collect_white(s, &whites, &wcount, &wcap);
        }
    }

    /* Destroy non-cyclic fields & free cycle nodes */
    for (size_t i = 0; i < wcount; i++) {
        QudsRcHeader *s = whites[i];
        s->rc = 0;
        if (s->type_info && s->type_info->destroy_fields) {
            s->type_info->destroy_fields(s);
        }
    }
    for (size_t i = 0; i < wcount; i++) {
        g_orc_cycles_freed++;
        rc_free_memory_if_unreferenced(whites[i]);
    }

    orc_free(whites, sizeof(QudsRcHeader *) * wcap);
    orc_free(roots, sizeof(QudsRcHeader *) * root_cap);
    g_orc_collecting = false;
}

/* =========================================================================
 * Phase 3: Built-in Lightweight Profiler Instrumentation (--profile)
 * ========================================================================= */
#ifdef QUDS_FREESTANDING
uint64_t quds_prof_now_ns(void) { return 0; }
void quds_prof_record(const char *fn_name, uint64_t elapsed_ns) { (void)fn_name; (void)elapsed_ns; }
void quds_prof_dump(void) {}
#else
#include <time.h>

typedef struct ProfEntry {
    const char *name;
    uint64_t calls;
    uint64_t total_ns;
} ProfEntry;

static ProfEntry g_prof_entries[256];
static size_t g_prof_count = 0;

uint64_t quds_prof_now_ns(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq, cnt;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&cnt);
    return (uint64_t)((cnt.QuadPart * 1000000000LL) / (freq.QuadPart ? freq.QuadPart : 1));
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
#else
    return (uint64_t)clock() * (UINT64_C(1000000000) / (uint64_t)CLOCKS_PER_SEC);
#endif
}

void quds_prof_record(const char *fn_name, uint64_t elapsed_ns) {
    for (size_t i = 0; i < g_prof_count; i++) {
        if (strcmp(g_prof_entries[i].name, fn_name) == 0) {
            g_prof_entries[i].calls++;
            g_prof_entries[i].total_ns += elapsed_ns;
            return;
        }
    }
    if (g_prof_count < 256) {
        g_prof_entries[g_prof_count].name = fn_name;
        g_prof_entries[g_prof_count].calls = 1;
        g_prof_entries[g_prof_count].total_ns = elapsed_ns;
        g_prof_count++;
    }
}

void quds_prof_dump(void) {
    fprintf(stderr, "\n=== Quds Runtime Profile ===\n");
    fprintf(stderr, "%-28s %10s %14s %14s\n", "Function", "Calls", "Total (us)", "Avg (us)");
    for (size_t i = 0; i < g_prof_count; i++) {
        double tot_us = (double)g_prof_entries[i].total_ns / 1000.0;
        double avg_us = g_prof_entries[i].calls ? (tot_us / (double)g_prof_entries[i].calls) : 0.0;
        fprintf(stderr, "%-28s %10" PRIu64 " %14.2f %14.2f\n",
                g_prof_entries[i].name, g_prof_entries[i].calls, tot_us, avg_us);
    }
    fprintf(stderr, "Memory: total_allocs=%" PRIu64 " total_frees=%" PRIu64
                    " live=%" PRIu64 " peak_bytes=%" PRIu64 " reuses=%" PRIu64
                    " orc_cycles_freed=%" PRIu64 "\n",
            g_mem_stats.total_allocs, g_mem_stats.total_frees,
            g_mem_stats.live_allocs, g_mem_stats.peak_bytes,
            g_mem_stats.in_place_reuses, g_orc_cycles_freed);
}
#endif /* QUDS_FREESTANDING */

/* =========================================================================
 * Phase 4: Stackless Async Coroutine Executor
 * ========================================================================= */
static uint64_t g_async_polls_total = 0;

uint64_t quds_async_polls_total(void) {
    return g_async_polls_total;
}

void quds_block_on(QudsFuture fut, void *out_val) {
    if (!fut.frame) return;
    for (;;) {
        g_async_polls_total++;
        QudsPollStatus st = fut.frame->poll(fut.frame, out_val);
        if (st == QUDS_POLL_READY) break;
    }
    if (fut.frame->destroy) fut.frame->destroy(fut.frame);
}

void quds_future_drop(QudsFuture fut) {
    if (fut.frame && fut.frame->destroy) {
        fut.frame->destroy(fut.frame);
    }
}

typedef struct YieldFrame {
    QudsAsyncFrame base;
} YieldFrame;

static QudsPollStatus yield_poll(QudsAsyncFrame *f, void *out_val) {
    if (f->state == 0) {
        f->state = 1;
        return QUDS_POLL_PENDING;
    }
    f->state = 2;
    if (out_val) *(int64_t *)out_val = 1;
    return QUDS_POLL_READY;
}

static void yield_destroy(QudsAsyncFrame *f) {
    quds_rt_free(f, sizeof(YieldFrame));
}

QudsFuture quds_async_yield_new(void) {
    YieldFrame *yf = (YieldFrame *)quds_rt_alloc(sizeof(YieldFrame));
    yf->base.state = 0;
    yf->base.poll = yield_poll;
    yf->base.destroy = yield_destroy;
    QudsFuture fut = { &yf->base };
    return fut;
}

#ifndef QUDS_FREESTANDING
void quds_sleep_ms(int64_t ms) {
    if (ms <= 0) return;
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)((ms % 1000) * 1000000);
    nanosleep(&ts, NULL);
#endif
}

/* =========================================================================
 * Phase 4: Mutex<int> (Cross-platform thread-safe RC wrapper)
 * ========================================================================= */
struct QudsMutexData {
    QudsOsMutex mtx;
    QudsOsMutex user_mtx;
    uint32_t rc;
    int64_t value;
};

QudsMutex quds_mutex_new(int64_t init) {
    QudsMutexData *d = (QudsMutexData *)quds_rt_alloc(sizeof(QudsMutexData));
    quds_os_mutex_init(&d->mtx);
    quds_os_mutex_init(&d->user_mtx);
    d->rc = 1;
    d->value = init;
    QudsMutex m = { d };
    return m;
}

QudsMutex quds_mutex_retain(QudsMutex m) {
    if (!m.ptr) return m;
    quds_os_mutex_lock(&m.ptr->mtx);
    m.ptr->rc++;
    quds_os_mutex_unlock(&m.ptr->mtx);
    return m;
}

void quds_mutex_release(QudsMutex m) {
    if (!m.ptr) return;
    quds_os_mutex_lock(&m.ptr->mtx);
    uint32_t rem = --m.ptr->rc;
    quds_os_mutex_unlock(&m.ptr->mtx);
    if (rem == 0) {
        quds_os_mutex_destroy(&m.ptr->user_mtx);
        quds_os_mutex_destroy(&m.ptr->mtx);
        quds_rt_free(m.ptr, sizeof(QudsMutexData));
    }
}

int64_t quds_mutex_get(QudsMutex m) {
    quds_os_mutex_lock(&m.ptr->mtx);
    int64_t v = m.ptr->value;
    quds_os_mutex_unlock(&m.ptr->mtx);
    return v;
}

void quds_mutex_set(QudsMutex m, int64_t val) {
    quds_os_mutex_lock(&m.ptr->mtx);
    m.ptr->value = val;
    quds_os_mutex_unlock(&m.ptr->mtx);
}

int64_t quds_mutex_add(QudsMutex m, int64_t delta) {
    quds_os_mutex_lock(&m.ptr->mtx);
    m.ptr->value += delta;
    int64_t v = m.ptr->value;
    quds_os_mutex_unlock(&m.ptr->mtx);
    return v;
}

void quds_mutex_lock(QudsMutex m) {
    if (!m.ptr) return;
    quds_os_mutex_lock(&m.ptr->user_mtx);
}

void quds_mutex_unlock(QudsMutex m) {
    if (!m.ptr) return;
    quds_os_mutex_unlock(&m.ptr->user_mtx);
}

/* =========================================================================
 * Phase 4: Bounded Thread-Safe Channel<int>
 * ========================================================================= */
struct QudsChannelData {
    QudsOsMutex mtx;
    QudsOsCond not_empty;
    QudsOsCond not_full;
    uint32_t rc;
    int64_t *buf;
    int64_t cap;
    int64_t head;
    int64_t tail;
    int64_t count;
    bool closed;
};

QudsChannel quds_chan_new(int64_t capacity) {
    if (capacity < 1) capacity = 1;
    QudsChannelData *d = (QudsChannelData *)quds_rt_alloc(sizeof(QudsChannelData));
    quds_os_mutex_init(&d->mtx);
    quds_os_cond_init(&d->not_empty);
    quds_os_cond_init(&d->not_full);
    d->rc = 1;
    d->cap = capacity;
    d->head = 0;
    d->tail = 0;
    d->count = 0;
    d->closed = false;
    d->buf = (int64_t *)quds_rt_alloc(sizeof(int64_t) * (size_t)capacity);
    QudsChannel ch = { d };
    return ch;
}

QudsChannel quds_chan_retain(QudsChannel ch) {
    if (!ch.ptr) return ch;
    quds_os_mutex_lock(&ch.ptr->mtx);
    ch.ptr->rc++;
    quds_os_mutex_unlock(&ch.ptr->mtx);
    return ch;
}

void quds_chan_release(QudsChannel ch) {
    if (!ch.ptr) return;
    quds_os_mutex_lock(&ch.ptr->mtx);
    uint32_t rem = --ch.ptr->rc;
    quds_os_mutex_unlock(&ch.ptr->mtx);
    if (rem == 0) {
        quds_os_cond_destroy(&ch.ptr->not_empty);
        quds_os_cond_destroy(&ch.ptr->not_full);
        quds_os_mutex_destroy(&ch.ptr->mtx);
        quds_rt_free(ch.ptr->buf, sizeof(int64_t) * (size_t)ch.ptr->cap);
        quds_rt_free(ch.ptr, sizeof(QudsChannelData));
    }
}

bool quds_chan_send(QudsChannel ch, int64_t val) {
    QudsChannelData *d = ch.ptr;
    quds_os_mutex_lock(&d->mtx);
    while (d->count == d->cap && !d->closed) {
        quds_os_cond_wait(&d->not_full, &d->mtx);
    }
    if (d->closed) {
        quds_os_mutex_unlock(&d->mtx);
        return false;
    }
    d->buf[d->tail] = val;
    d->tail = (d->tail + 1) % d->cap;
    d->count++;
    quds_os_cond_signal(&d->not_empty);
    quds_os_mutex_unlock(&d->mtx);
    return true;
}

bool quds_chan_recv(QudsChannel ch, int64_t *out_val) {
    QudsChannelData *d = ch.ptr;
    quds_os_mutex_lock(&d->mtx);
    while (d->count == 0 && !d->closed) {
        quds_os_cond_wait(&d->not_empty, &d->mtx);
    }
    if (d->count == 0 && d->closed) {
        quds_os_mutex_unlock(&d->mtx);
        return false;
    }
    int64_t v = d->buf[d->head];
    d->head = (d->head + 1) % d->cap;
    d->count--;
    quds_os_cond_signal(&d->not_full);
    quds_os_mutex_unlock(&d->mtx);
    if (out_val) *out_val = v;
    return true;
}

void quds_chan_close(QudsChannel ch) {
    QudsChannelData *d = ch.ptr;
    quds_os_mutex_lock(&d->mtx);
    d->closed = true;
    quds_os_cond_broadcast(&d->not_empty);
    quds_os_cond_broadcast(&d->not_full);
    quds_os_mutex_unlock(&d->mtx);
}

/* =========================================================================
 * Generic Bounded Thread-Safe Channel<T> (any element size + drop callback)
 * ========================================================================= */
struct QudsGenChanData {
    QudsOsMutex mtx;
    QudsOsCond not_empty;
    QudsOsCond not_full;
    uint32_t rc;
    uint8_t *buf;
    size_t elem_size;
    QudsElemDropFn drop_elem;
    int64_t cap;
    int64_t head;
    int64_t tail;
    int64_t count;
    bool closed;
};

QudsGenChan quds_gchan_new(int64_t capacity, size_t elem_size, QudsElemDropFn drop_elem) {
    if (capacity < 1) capacity = 1;
    if (elem_size < 1) elem_size = 1;
    QudsGenChanData *d = (QudsGenChanData *)quds_rt_alloc(sizeof(QudsGenChanData));
    quds_os_mutex_init(&d->mtx);
    quds_os_cond_init(&d->not_empty);
    quds_os_cond_init(&d->not_full);
    d->rc = 1;
    d->elem_size = elem_size;
    d->drop_elem = drop_elem;
    d->cap = capacity;
    d->head = 0;
    d->tail = 0;
    d->count = 0;
    d->closed = false;
    d->buf = (uint8_t *)quds_rt_alloc(elem_size * (size_t)capacity);
    QudsGenChan ch = { d };
    return ch;
}

QudsGenChan quds_gchan_retain(QudsGenChan ch) {
    if (!ch.ptr) return ch;
    quds_os_mutex_lock(&ch.ptr->mtx);
    ch.ptr->rc++;
    quds_os_mutex_unlock(&ch.ptr->mtx);
    return ch;
}

void quds_gchan_release(QudsGenChan ch) {
    if (!ch.ptr) return;
    quds_os_mutex_lock(&ch.ptr->mtx);
    uint32_t rem = --ch.ptr->rc;
    quds_os_mutex_unlock(&ch.ptr->mtx);
    if (rem == 0) {
        QudsGenChanData *d = ch.ptr;
        if (d->drop_elem) {
            while (d->count > 0) {
                d->drop_elem(d->buf + ((size_t)d->head * d->elem_size));
                d->head = (d->head + 1) % d->cap;
                d->count--;
            }
        }
        quds_os_cond_destroy(&d->not_empty);
        quds_os_cond_destroy(&d->not_full);
        quds_os_mutex_destroy(&d->mtx);
        quds_rt_free(d->buf, d->elem_size * (size_t)d->cap);
        quds_rt_free(d, sizeof(QudsGenChanData));
    }
}

bool quds_gchan_send(QudsGenChan ch, const void *src) {
    QudsGenChanData *d = ch.ptr;
    quds_os_mutex_lock(&d->mtx);
    while (d->count == d->cap && !d->closed) {
        quds_os_cond_wait(&d->not_full, &d->mtx);
    }
    if (d->closed) {
        quds_os_mutex_unlock(&d->mtx);
        return false;
    }
    memcpy(d->buf + ((size_t)d->tail * d->elem_size), src, d->elem_size);
    d->tail = (d->tail + 1) % d->cap;
    d->count++;
    quds_os_cond_signal(&d->not_empty);
    quds_os_mutex_unlock(&d->mtx);
    return true;
}

bool quds_gchan_recv(QudsGenChan ch, void *dst) {
    QudsGenChanData *d = ch.ptr;
    quds_os_mutex_lock(&d->mtx);
    while (d->count == 0 && !d->closed) {
        quds_os_cond_wait(&d->not_empty, &d->mtx);
    }
    if (d->count == 0 && d->closed) {
        quds_os_mutex_unlock(&d->mtx);
        return false;
    }
    if (dst) memcpy(dst, d->buf + ((size_t)d->head * d->elem_size), d->elem_size);
    d->head = (d->head + 1) % d->cap;
    d->count--;
    quds_os_cond_signal(&d->not_full);
    quds_os_mutex_unlock(&d->mtx);
    return true;
}

void quds_gchan_close(QudsGenChan ch) {
    QudsGenChanData *d = ch.ptr;
    quds_os_mutex_lock(&d->mtx);
    d->closed = true;
    quds_os_cond_broadcast(&d->not_empty);
    quds_os_cond_broadcast(&d->not_full);
    quds_os_mutex_unlock(&d->mtx);
}

/* =========================================================================
 * Phase 4: OS Thread Tasks & Structured TaskGroup
 * ========================================================================= */
struct QudsTaskData {
    QudsOsThread thread;
    QudsOsMutex mtx;
    uint32_t rc;
    bool joined;
    QudsTaskEntryFn fn;
    void *env;
    QudsTaskDropEnvFn drop_env;
    int64_t result;
};

#ifdef _WIN32
static DWORD WINAPI quds_task_trampoline(LPVOID arg) {
    QudsTaskData *d = (QudsTaskData *)arg;
    d->result = d->fn(d->env);
    if (d->env && d->drop_env) {
        d->drop_env(d->env);
        d->env = NULL;
    }
    return 0;
}
#else
static void *quds_task_trampoline(void *arg) {
    QudsTaskData *d = (QudsTaskData *)arg;
    d->result = d->fn(d->env);
    if (d->env && d->drop_env) {
        d->drop_env(d->env);
        d->env = NULL;
    }
    return NULL;
}
#endif

QudsTask quds_task_spawn(QudsTaskEntryFn fn, void *env, QudsTaskDropEnvFn drop_env) {
    QudsTaskData *d = (QudsTaskData *)quds_rt_alloc(sizeof(QudsTaskData));
    quds_os_mutex_init(&d->mtx);
    d->rc = 1;
    d->joined = false;
    d->fn = fn;
    d->env = env;
    d->drop_env = drop_env;
    d->result = 0;
#ifdef _WIN32
    d->thread = CreateThread(NULL, 0, quds_task_trampoline, d, 0, NULL);
    if (!d->thread) {
        fprintf(stderr, "quds_rt: CreateThread failed\n");
        abort();
    }
#else
    if (pthread_create(&d->thread, NULL, quds_task_trampoline, d) != 0) {
        fprintf(stderr, "quds_rt: pthread_create failed\n");
        abort();
    }
#endif
    QudsTask t = { d };
    return t;
}

QudsTask quds_task_retain(QudsTask t) {
    if (!t.ptr) return t;
    quds_os_mutex_lock(&t.ptr->mtx);
    t.ptr->rc++;
    quds_os_mutex_unlock(&t.ptr->mtx);
    return t;
}

int64_t quds_task_join(QudsTask t) {
    if (!t.ptr) return 0;
    quds_os_mutex_lock(&t.ptr->mtx);
    bool do_join = !t.ptr->joined;
    if (do_join) t.ptr->joined = true;
    quds_os_mutex_unlock(&t.ptr->mtx);
    if (do_join) {
#ifdef _WIN32
        WaitForSingleObject(t.ptr->thread, INFINITE);
        CloseHandle(t.ptr->thread);
#else
        pthread_join(t.ptr->thread, NULL);
#endif
    }
    return t.ptr->result;
}

void quds_task_release(QudsTask t) {
    if (!t.ptr) return;
    quds_os_mutex_lock(&t.ptr->mtx);
    uint32_t rem = --t.ptr->rc;
    bool need_join = (rem == 0 && !t.ptr->joined);
    if (need_join) t.ptr->joined = true;
    quds_os_mutex_unlock(&t.ptr->mtx);
    if (rem == 0) {
        if (need_join) {
#ifdef _WIN32
            WaitForSingleObject(t.ptr->thread, INFINITE);
            CloseHandle(t.ptr->thread);
#else
            pthread_join(t.ptr->thread, NULL);
#endif
        }
        quds_os_mutex_destroy(&t.ptr->mtx);
        quds_rt_free(t.ptr, sizeof(QudsTaskData));
    }
}

QudsTaskGroup quds_task_group_new(void) {
    QudsTaskGroup g = { NULL, 0, 0 };
    return g;
}

void quds_task_group_spawn(QudsTaskGroup *g, QudsTaskEntryFn fn, void *env, QudsTaskDropEnvFn drop_env) {
    if (g->count >= g->cap) {
        size_t oc = g->cap;
        size_t nc = oc ? oc * 2 : 8;
        g->tasks = (QudsTask *)quds_rt_realloc(g->tasks, sizeof(QudsTask) * oc, sizeof(QudsTask) * nc);
        g->cap = nc;
    }
    g->tasks[g->count++] = quds_task_spawn(fn, env, drop_env);
}

void quds_task_group_wait_all(QudsTaskGroup *g) {
    for (size_t i = 0; i < g->count; i++) {
        quds_task_join(g->tasks[i]);
        quds_task_release(g->tasks[i]);
    }
    if (g->tasks) {
        quds_rt_free(g->tasks, sizeof(QudsTask) * g->cap);
        g->tasks = NULL;
    }
    g->count = 0;
    g->cap = 0;
}
#endif /* !QUDS_FREESTANDING */

/* =========================================================================
 * Phase 4: CLI Arguments, Extended String Helpers & File System I/O
 * ========================================================================= */
static int g_cli_argc = 0;
static char **g_cli_argv = NULL;

void quds_rt_init_args(int argc, char **argv) {
    g_cli_argc = argc;
    g_cli_argv = argv;
}

int64_t quds_cli_argc(void) {
    return (int64_t)g_cli_argc;
}

QudsString quds_cli_arg(int64_t idx) {
    if (idx < 0 || idx >= (int64_t)g_cli_argc || !g_cli_argv) {
        return quds_str_lit("", 0);
    }
    const char *s = g_cli_argv[idx];
    return quds_str_from_utf8(s, (int64_t)strlen(s));
}

int64_t quds_str_byte_at(const char *file, uint32_t line, QudsString s, int64_t idx) {
    int64_t len = quds_str_len(s);
    quds_check_bounds(file, line, idx, len);
    return (int64_t)(unsigned char)quds_str_data(&s)[idx];
}

QudsString quds_str_slice(QudsString s, int64_t start, int64_t end) {
    int64_t len = quds_str_len(s);
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (start >= end) return quds_str_lit("", 0);
    return quds_str_from_utf8(quds_str_data(&s) + start, end - start);
}

QudsString quds_str_from_byte(int64_t b) {
    char c = (char)(b & 0xFF);
    return quds_str_from_utf8(&c, 1);
}

int64_t quds_str_index_of(QudsString s, QudsString sub, int64_t from) {
    int64_t slen = quds_str_len(s);
    int64_t nlen = quds_str_len(sub);
    if (from < 0) from = 0;
    if (nlen == 0) return from <= slen ? from : -1;
    if (from + nlen > slen) return -1;
    const char *sd = quds_str_data(&s);
    const char *nd = quds_str_data(&sub);
    for (int64_t i = from; i <= slen - nlen; i++) {
        if (memcmp(sd + i, nd, (size_t)nlen) == 0) return i;
    }
    return -1;
}

int64_t quds_str_last_index_of(QudsString s, QudsString sub) {
    int64_t slen = quds_str_len(s);
    int64_t nlen = quds_str_len(sub);
    if (nlen == 0) return slen;
    if (nlen > slen) return -1;
    const char *sd = quds_str_data(&s);
    const char *nd = quds_str_data(&sub);
    for (int64_t i = slen - nlen; i >= 0; i--) {
        if (memcmp(sd + i, nd, (size_t)nlen) == 0) return i;
    }
    return -1;
}

QudsString quds_str_replace(QudsString s, QudsString old_s, QudsString new_s) {
    int64_t slen = quds_str_len(s);
    int64_t olen = quds_str_len(old_s);
    int64_t nlen = quds_str_len(new_s);
    if (olen == 0 || slen == 0) return quds_str_from_utf8(quds_str_data(&s), slen);
    const char *sd = quds_str_data(&s);
    const char *od = quds_str_data(&old_s);
    const char *nd = quds_str_data(&new_s);

    size_t cap = (size_t)slen + 32;
    size_t out_len = 0;
    char *buf = (char *)quds_rt_alloc(cap);
    int64_t i = 0;
    while (i < slen) {
        if (i <= slen - olen && memcmp(sd + i, od, (size_t)olen) == 0) {
            if (out_len + (size_t)nlen + 1 > cap) {
                size_t nc = (out_len + (size_t)nlen + 1) * 2;
                buf = (char *)quds_rt_realloc(buf, cap, nc);
                cap = nc;
            }
            if (nlen > 0) memcpy(buf + out_len, nd, (size_t)nlen);
            out_len += (size_t)nlen;
            i += olen;
        } else {
            if (out_len + 2 > cap) {
                size_t nc = cap * 2;
                buf = (char *)quds_rt_realloc(buf, cap, nc);
                cap = nc;
            }
            buf[out_len++] = sd[i++];
        }
    }
    QudsString res = quds_str_from_utf8(buf, (int64_t)out_len);
    quds_rt_free(buf, cap);
    return res;
}

QudsString quds_str_trim(QudsString s) {
    int64_t len = quds_str_len(s);
    const char *d = quds_str_data(&s);
    int64_t start = 0, end = len;
    while (start < end && (d[start] == ' ' || d[start] == '\t' || d[start] == '\r' || d[start] == '\n')) start++;
    while (end > start && (d[end - 1] == ' ' || d[end - 1] == '\t' || d[end - 1] == '\r' || d[end - 1] == '\n')) end--;
    return quds_str_from_utf8(d + start, end - start);
}

QudsString quds_str_trim_start(QudsString s) {
    int64_t len = quds_str_len(s);
    const char *d = quds_str_data(&s);
    int64_t start = 0;
    while (start < len && (d[start] == ' ' || d[start] == '\t' || d[start] == '\r' || d[start] == '\n')) start++;
    return quds_str_from_utf8(d + start, len - start);
}

QudsString quds_str_trim_end(QudsString s) {
    int64_t len = quds_str_len(s);
    const char *d = quds_str_data(&s);
    int64_t end = len;
    while (end > 0 && (d[end - 1] == ' ' || d[end - 1] == '\t' || d[end - 1] == '\r' || d[end - 1] == '\n')) end--;
    return quds_str_from_utf8(d, end);
}

QudsString quds_str_repeat(QudsString s, int64_t count) {
    int64_t len = quds_str_len(s);
    if (count <= 0 || len <= 0) return quds_str_lit("", 0);
    const char *d = quds_str_data(&s);
    if (count > 0 && len > (INT64_MAX / count)) {
        quds_panic(__FILE__, (uint32_t)__LINE__, quds_str_lit("String.repeat size overflow", 27));
    }
    int64_t total = len * count;
    char stack_buf[64] = {0};
    char *buf = (total < (int64_t)sizeof(stack_buf)) ? stack_buf : (char *)quds_rt_alloc((size_t)total);
    for (int64_t i = 0; i < count; i++) {
        memcpy(buf + (size_t)(i * len), d, (size_t)len);
    }
    QudsString res = quds_str_from_utf8(buf, total);
    if (buf != stack_buf) quds_rt_free(buf, (size_t)total);
    return res;
}

QudsString quds_str_to_lower(QudsString s) {
    int64_t len = quds_str_len(s);
    if (len <= 0) return quds_str_lit("", 0);
    const char *d = quds_str_data(&s);
    char stack_buf[64];
    char *buf = (len < (int64_t)sizeof(stack_buf)) ? stack_buf : (char *)quds_rt_alloc((size_t)len);
    for (int64_t i = 0; i < len; i++) {
        char c = d[i];
        buf[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    QudsString res = quds_str_from_utf8(buf, len);
    if (buf != stack_buf) quds_rt_free(buf, (size_t)len);
    return res;
}

QudsString quds_str_to_upper(QudsString s) {
    int64_t len = quds_str_len(s);
    if (len <= 0) return quds_str_lit("", 0);
    const char *d = quds_str_data(&s);
    char stack_buf[64];
    char *buf = (len < (int64_t)sizeof(stack_buf)) ? stack_buf : (char *)quds_rt_alloc((size_t)len);
    for (int64_t i = 0; i < len; i++) {
        char c = d[i];
        buf[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
    QudsString res = quds_str_from_utf8(buf, len);
    if (buf != stack_buf) quds_rt_free(buf, (size_t)len);
    return res;
}

bool quds_str_parse_i64(QudsString s, int64_t *out_val) {
    int64_t len = quds_str_len(s);
    const char *d = quds_str_data(&s);
    int64_t i = 0;
    while (i < len && (d[i] == ' ' || d[i] == '\t')) i++;
    if (i >= len) return false;
    bool neg = false;
    if (d[i] == '-') { neg = true; i++; }
    else if (d[i] == '+') { i++; }
    if (i >= len || d[i] < '0' || d[i] > '9') return false;
    uint64_t acc = 0;
    while (i < len && d[i] >= '0' && d[i] <= '9') {
        acc = acc * 10 + (uint64_t)(d[i] - '0');
        i++;
    }
    while (i < len && (d[i] == ' ' || d[i] == '\t')) i++;
    if (i != len) return false;
    if (out_val) *out_val = neg ? -(int64_t)acc : (int64_t)acc;
    return true;
}

bool quds_str_parse_f64(QudsString s, double *out_val) {
    int64_t len = quds_str_len(s);
    const char *d = quds_str_data(&s);
    int64_t i = 0;
    while (i < len && (d[i] == ' ' || d[i] == '\t')) i++;
    if (i >= len) return false;
    bool neg = false;
    if (d[i] == '-') { neg = true; i++; }
    else if (d[i] == '+') { i++; }
    bool has_digits = false;
    double val = 0.0;
    while (i < len && d[i] >= '0' && d[i] <= '9') {
        val = val * 10.0 + (double)(d[i] - '0');
        has_digits = true;
        i++;
    }
    if (i < len && d[i] == '.') {
        i++;
        double frac = 0.0;
        double div = 1.0;
        while (i < len && d[i] >= '0' && d[i] <= '9') {
            frac = frac * 10.0 + (double)(d[i] - '0');
            div *= 10.0;
            has_digits = true;
            i++;
        }
        val += frac / div;
    }
    if (!has_digits) return false;
    if (i < len && (d[i] == 'e' || d[i] == 'E')) {
        i++;
        bool exp_neg = false;
        if (i < len && d[i] == '-') { exp_neg = true; i++; }
        else if (i < len && d[i] == '+') { i++; }
        if (i >= len || d[i] < '0' || d[i] > '9') return false;
        int64_t exp_val = 0;
        while (i < len && d[i] >= '0' && d[i] <= '9') {
            if (exp_val < 1000) exp_val = exp_val * 10 + (int64_t)(d[i] - '0');
            i++;
        }
        double p10 = 1.0;
        double base = 10.0;
        int64_t e = exp_val > 308 ? 308 : exp_val;
        while (e > 0) {
            if (e & 1) p10 *= base;
            base *= base;
            e >>= 1;
        }
        val = exp_neg ? (val / p10) : (val * p10);
    }
    while (i < len && (d[i] == ' ' || d[i] == '\t')) i++;
    if (i != len) return false;
    if (out_val) *out_val = neg ? -val : val;
    return true;
}

#ifndef QUDS_FREESTANDING
QudsString quds_fs_read_file(QudsString path, bool *out_ok) {
    const char *p = quds_str_cstr(&path);
    FILE *fp = fopen(p, "rb");
    if (!fp) {
        if (out_ok) *out_ok = false;
        return quds_str_lit("", 0);
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        if (out_ok) *out_ok = false;
        return quds_str_lit("", 0);
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        if (out_ok) *out_ok = false;
        return quds_str_lit("", 0);
    }
    rewind(fp);
    char *buf = (char *)quds_rt_alloc((size_t)sz + 1);
    size_t rd = sz > 0 ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    buf[rd] = '\0';
    QudsString res = quds_str_from_utf8(buf, (int64_t)rd);
    quds_rt_free(buf, (size_t)sz + 1);
    if (out_ok) *out_ok = true;
    return res;
}

bool quds_fs_write_file(QudsString path, QudsString content) {
    const char *p = quds_str_cstr(&path);
    FILE *fp = fopen(p, "wb");
    if (!fp) return false;
    int64_t len = quds_str_len(content);
    size_t wr = len > 0 ? fwrite(quds_str_data(&content), 1, (size_t)len, fp) : 0;
    fclose(fp);
    return wr == (size_t)len;
}

bool quds_fs_exists(QudsString path) {
#ifdef _WIN32
    struct _stat st;
    return _stat(quds_str_cstr(&path), &st) == 0;
#else
    struct stat st;
    return stat(quds_str_cstr(&path), &st) == 0;
#endif
}

bool quds_fs_remove(QudsString path) {
    return remove(quds_str_cstr(&path)) == 0;
}

bool quds_fs_is_dir(QudsString path) {
    const char *p = quds_str_cstr(&path);
    if (!p || !p[0]) return false;
#ifdef _WIN32
    wchar_t wp[1024];
    int n = MultiByteToWideChar(CP_UTF8, 0, p, -1, wp, 1024);
    if (n <= 0) return false;
    DWORD attr = GetFileAttributesW(wp);
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
#else
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static int quds_cstr_ptr_cmp(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    size_t la = strlen(sa);
    size_t lb = strlen(sb);
    bool da = (la > 0 && sa[la - 1] == '/');
    bool db = (lb > 0 && sb[lb - 1] == '/');
    if (da != db) return da ? -1 : 1;
    return strcmp(sa, sb);
}

QudsString quds_fs_list_dir(QudsString path) {
    const char *p = quds_str_cstr(&path);
    if (!p || !p[0]) return quds_str_lit("", 0);
    size_t count = 0;
    size_t cap = 32;
    char **items = (char **)malloc(sizeof(char *) * cap);
    if (!items) return quds_str_lit("", 0);

#ifdef _WIN32
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\*", p);
    wchar_t wpat[1024];
    if (MultiByteToWideChar(CP_UTF8, 0, pattern, -1, wpat, 1024) > 0) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(wpat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                char name[512];
                if (WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, (int)sizeof(name), NULL, NULL) <= 0) continue;
                bool is_d = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                size_t nl = strlen(name);
                char *entry = (char *)malloc(nl + (is_d ? 2 : 1));
                if (!entry) continue;
                memcpy(entry, name, nl);
                if (is_d) { entry[nl] = '/'; entry[nl + 1] = '\0'; }
                else { entry[nl] = '\0'; }
                if (count >= cap) {
                    cap *= 2;
                    char **ni = (char **)realloc(items, sizeof(char *) * cap);
                    if (!ni) { free(entry); break; }
                    items = ni;
                }
                items[count++] = entry;
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
#else
    DIR *d = opendir(p);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char full[1024];
            snprintf(full, sizeof(full), "%s/%s", p, de->d_name);
            struct stat st;
            bool is_d = (stat(full, &st) == 0 && S_ISDIR(st.st_mode));
            size_t nl = strlen(de->d_name);
            char *entry = (char *)malloc(nl + (is_d ? 2 : 1));
            if (!entry) continue;
            memcpy(entry, de->d_name, nl);
            if (is_d) { entry[nl] = '/'; entry[nl + 1] = '\0'; }
            else { entry[nl] = '\0'; }
            if (count >= cap) {
                cap *= 2;
                char **ni = (char **)realloc(items, sizeof(char *) * cap);
                if (!ni) { free(entry); break; }
                items = ni;
            }
            items[count++] = entry;
        }
        closedir(d);
    }
#endif

    if (count == 0) {
        free(items);
        return quds_str_lit("", 0);
    }
    qsort(items, count, sizeof(char *), quds_cstr_ptr_cmp);

    size_t total = 0;
    for (size_t i = 0; i < count; i++) total += strlen(items[i]) + 1;
    char *buf = (char *)malloc(total + 1);
    QudsString out = quds_str_lit("", 0);
    if (buf) {
        size_t pos = 0;
        for (size_t i = 0; i < count; i++) {
            size_t nl = strlen(items[i]);
            memcpy(buf + pos, items[i], nl);
            pos += nl;
            if (i + 1 < count) buf[pos++] = '\n';
        }
        buf[pos] = '\0';
        out = quds_str_from_utf8(buf, (int64_t)pos);
        free(buf);
    }
    for (size_t i = 0; i < count; i++) free(items[i]);
    free(items);
    return out;
}

/* =========================================================================
 * Hosted OS Essentials: Time, Environment, Console I/O, TCP/UDP Networking
 * ========================================================================= */
int64_t quds_time_monotonic_ns(void) {
    return (int64_t)quds_prof_now_ns();
}

int64_t quds_time_monotonic_ms(void) {
    return (int64_t)(quds_prof_now_ns() / UINT64_C(1000000));
}

int64_t quds_time_unix_sec(void) {
    return (int64_t)time(NULL);
}

bool quds_env_has(QudsString key) {
    return getenv(quds_str_cstr(&key)) != NULL;
}

QudsString quds_env_get(QudsString key) {
    const char *v = getenv(quds_str_cstr(&key));
    if (!v) return quds_str_lit("", 0);
    return quds_str_from_utf8(v, (int64_t)strlen(v));
}

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dlfcn.h>
#endif

/* ---- Binary & Random-Access File Handles (Cross-Platform POSIX + Win32) ---- */
#define QUDS_MAX_OPEN_FILES 256
static FILE *g_quds_files[QUDS_MAX_OPEN_FILES];
static QudsOsMutex g_quds_files_mtx = QUDS_OS_MUTEX_INIT;

bool quds_fs_mkdir(QudsString path) {
    const char *p = quds_str_cstr(&path);
    if (!p || !p[0]) return false;
#ifdef _WIN32
    return _mkdir(p) == 0;
#else
    return mkdir(p, 0755) == 0;
#endif
}

bool quds_fs_rename(QudsString old_path, QudsString new_path) {
    const char *op = quds_str_cstr(&old_path);
    const char *np = quds_str_cstr(&new_path);
    if (!op || !np || !op[0] || !np[0]) return false;
#ifdef _WIN32
    remove(np);
#endif
    return rename(op, np) == 0;
}

int64_t quds_fs_path_size(QudsString path) {
    const char *p = quds_str_cstr(&path);
    if (!p || !p[0]) return -1;
#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(p, &st) != 0) return -1;
    return (int64_t)st.st_size;
#else
    struct stat st;
    if (stat(p, &st) != 0) return -1;
    return (int64_t)st.st_size;
#endif
}

static FILE *quds_fs_lookup_file(int64_t handle) {
    if (handle < 1 || handle > QUDS_MAX_OPEN_FILES) return NULL;
    quds_os_mutex_lock(&g_quds_files_mtx);
    FILE *fp = g_quds_files[handle - 1];
    quds_os_mutex_unlock(&g_quds_files_mtx);
    return fp;
}

int64_t quds_fs_file_open(QudsString path, int64_t mode) {
    const char *p = quds_str_cstr(&path);
    if (!p || !p[0]) return -1;
    FILE *fp = NULL;
    if (mode == 0) {
        fp = fopen(p, "rb");
    } else if (mode == 1) {
        fp = fopen(p, "r+b");
        if (!fp) fp = fopen(p, "w+b");
    } else if (mode == 2) {
        fp = fopen(p, "w+b");
    } else if (mode == 3) {
        fp = fopen(p, "a+b");
    } else {
        return -1;
    }
    if (!fp) return -1;
    quds_os_mutex_lock(&g_quds_files_mtx);
    int64_t handle = -1;
    for (int i = 0; i < QUDS_MAX_OPEN_FILES; i++) {
        if (!g_quds_files[i]) {
            g_quds_files[i] = fp;
            handle = (int64_t)(i + 1);
            break;
        }
    }
    quds_os_mutex_unlock(&g_quds_files_mtx);
    if (handle < 0) {
        fclose(fp);
        return -1;
    }
    return handle;
}

int64_t quds_fs_file_read(int64_t handle, uint8_t *dst, int64_t count) {
    if (!dst || count <= 0) return 0;
    FILE *fp = quds_fs_lookup_file(handle);
    if (!fp) return -1;
    size_t n = fread(dst, 1, (size_t)count, fp);
    return (int64_t)n;
}

int64_t quds_fs_file_write(int64_t handle, const uint8_t *src, int64_t count) {
    if (!src || count <= 0) return 0;
    FILE *fp = quds_fs_lookup_file(handle);
    if (!fp) return -1;
    size_t n = fwrite(src, 1, (size_t)count, fp);
    return (int64_t)n;
}

int64_t quds_fs_file_seek(int64_t handle, int64_t offset, int64_t whence) {
    FILE *fp = quds_fs_lookup_file(handle);
    if (!fp) return -1;
    int w = SEEK_SET;
    if (whence == 1) w = SEEK_CUR;
    else if (whence == 2) w = SEEK_END;
#ifdef _WIN32
    if (_fseeki64(fp, offset, w) != 0) return -1;
    return (int64_t)_ftelli64(fp);
#else
    if (fseeko(fp, (off_t)offset, w) != 0) return -1;
    return (int64_t)ftello(fp);
#endif
}

int64_t quds_fs_file_tell(int64_t handle) {
    FILE *fp = quds_fs_lookup_file(handle);
    if (!fp) return -1;
#ifdef _WIN32
    return (int64_t)_ftelli64(fp);
#else
    return (int64_t)ftello(fp);
#endif
}

int64_t quds_fs_file_size(int64_t handle) {
    FILE *fp = quds_fs_lookup_file(handle);
    if (!fp) return -1;
    fflush(fp);
#ifdef _WIN32
    int64_t cur = (int64_t)_ftelli64(fp);
    if (_fseeki64(fp, 0, SEEK_END) != 0) return -1;
    int64_t end = (int64_t)_ftelli64(fp);
    if (cur >= 0) _fseeki64(fp, cur, SEEK_SET);
    return end;
#else
    off_t cur = ftello(fp);
    if (fseeko(fp, 0, SEEK_END) != 0) return -1;
    off_t end = ftello(fp);
    if (cur >= 0) fseeko(fp, cur, SEEK_SET);
    return (int64_t)end;
#endif
}

bool quds_fs_file_flush(int64_t handle) {
    FILE *fp = quds_fs_lookup_file(handle);
    if (!fp) return false;
    if (fflush(fp) != 0) return false;
#ifdef _WIN32
    return _commit(_fileno(fp)) == 0;
#else
    return fsync(fileno(fp)) == 0;
#endif
}

bool quds_fs_file_truncate(int64_t handle, int64_t size) {
    if (size < 0) return false;
    FILE *fp = quds_fs_lookup_file(handle);
    if (!fp) return false;
    fflush(fp);
#ifdef _WIN32
    return _chsize_s(_fileno(fp), size) == 0;
#else
    return ftruncate(fileno(fp), (off_t)size) == 0;
#endif
}

void quds_fs_file_close(int64_t handle) {
    if (handle < 1 || handle > QUDS_MAX_OPEN_FILES) return;
    quds_os_mutex_lock(&g_quds_files_mtx);
    FILE *fp = g_quds_files[handle - 1];
    g_quds_files[handle - 1] = NULL;
    quds_os_mutex_unlock(&g_quds_files_mtx);
    if (fp) fclose(fp);
}

QudsString quds_env_cwd(void) {
    char buf[1024];
#ifdef _WIN32
    if (!_getcwd(buf, (int)sizeof(buf))) return quds_str_lit("", 0);
#else
    if (!getcwd(buf, sizeof(buf))) return quds_str_lit("", 0);
#endif
    return quds_str_from_utf8(buf, (int64_t)strlen(buf));
}

QudsString quds_env_os(void) {
#if defined(_WIN32)
    const char *s = "windows";
#elif defined(__APPLE__)
    const char *s = "macos";
#elif defined(__ANDROID__)
    const char *s = "android";
#elif defined(__linux__)
    const char *s = "linux";
#else
    const char *s = "unix";
#endif
    return quds_str_from_utf8(s, (int64_t)strlen(s));
}

QudsString quds_env_arch(void) {
#if defined(__x86_64__) || defined(_M_X64)
    const char *s = "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    const char *s = "aarch64";
#elif defined(__arm__) || defined(_M_ARM)
    const char *s = "arm";
#elif defined(__i386__) || defined(_M_IX86)
    const char *s = "x86";
#elif defined(__riscv)
    const char *s = "riscv";
#else
    const char *s = "unknown";
#endif
    return quds_str_from_utf8(s, (int64_t)strlen(s));
}

void quds_io_eprint(QudsString s) {
    int64_t len = quds_str_len(s);
    if (len > 0) fwrite(quds_str_data(&s), 1, (size_t)len, stderr);
    fputc('\n', stderr);
    fflush(stderr);
}

void quds_io_write_stdout(QudsString s) {
    int64_t len = quds_str_len(s);
    if (len > 0) fwrite(quds_str_data(&s), 1, (size_t)len, stdout);
    fflush(stdout);
}

QudsString quds_io_read_line(void) {
    size_t cap = 128;
    size_t len = 0;
    char *buf = (char *)quds_rt_alloc(cap);
    int ch;
    while ((ch = fgetc(stdin)) != EOF) {
        if (ch == '\n') break;
        if (len + 1 >= cap) {
            size_t nc = cap * 2;
            buf = (char *)quds_rt_realloc(buf, cap, nc);
            cap = nc;
        }
        buf[len++] = (char)ch;
    }
    if (len > 0 && buf[len - 1] == '\r') len--;
    QudsString res = quds_str_from_utf8(buf, (int64_t)len);
    quds_rt_free(buf, cap);
    return res;
}

/* ---- Cross-Platform TCP & UDP Sockets (POSIX + dynamic WinSock2) ---- */
static bool quds_parse_ipv4_be(const char *host, uint32_t *out_be) {
    if (!host || !host[0] || strcmp(host, "0.0.0.0") == 0) {
        *out_be = 0;
        return true;
    }
    if (strcmp(host, "localhost") == 0) host = "127.0.0.1";
    unsigned int a = 0, b = 0, c = 0, d = 0;
    if (sscanf(host, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    uint8_t bytes[4] = { (uint8_t)a, (uint8_t)b, (uint8_t)c, (uint8_t)d };
    memcpy(out_be, bytes, 4);
    return true;
}

static uint16_t quds_htons_u16(uint16_t v) {
    uint8_t b[2] = { (uint8_t)((v >> 8) & 0xFF), (uint8_t)(v & 0xFF) };
    uint16_t r;
    memcpy(&r, b, 2);
    return r;
}

static uint16_t quds_ntohs_u16(uint16_t v) {
    uint8_t b[2];
    memcpy(b, &v, 2);
    return (uint16_t)(((uint16_t)b[0] << 8) | (uint16_t)b[1]);
}

#ifdef _WIN32

typedef uintptr_t QudsSockHandle;
#define QUDS_SOCK_INVALID ((QudsSockHandle)(~(uintptr_t)0))

typedef struct QudsSockAddrIn {
    uint16_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    char sin_zero[8];
} QudsSockAddrIn;

typedef struct QudsWsaData {
    uint16_t wVersion;
    uint16_t wHighVersion;
    char padding[512];
} QudsWsaData;

typedef int (WINAPI *FnWSAStartup)(uint16_t, QudsWsaData *);
typedef QudsSockHandle (WINAPI *FnSocket)(int, int, int);
typedef int (WINAPI *FnSetsockopt)(QudsSockHandle, int, int, const char *, int);
typedef int (WINAPI *FnBind)(QudsSockHandle, const void *, int);
typedef int (WINAPI *FnListen)(QudsSockHandle, int);
typedef QudsSockHandle (WINAPI *FnAccept)(QudsSockHandle, void *, int *);
typedef int (WINAPI *FnConnect)(QudsSockHandle, const void *, int);
typedef int (WINAPI *FnSend)(QudsSockHandle, const char *, int, int);
typedef int (WINAPI *FnRecv)(QudsSockHandle, char *, int, int);
typedef int (WINAPI *FnSendto)(QudsSockHandle, const char *, int, int, const void *, int);
typedef int (WINAPI *FnRecvfrom)(QudsSockHandle, char *, int, int, void *, int *);
typedef int (WINAPI *FnGetsockname)(QudsSockHandle, void *, int *);
typedef int (WINAPI *FnClosesocket)(QudsSockHandle);

typedef struct QudsWs2 {
    bool initialized;
    bool ok;
    FnWSAStartup pWSAStartup;
    FnSocket psocket;
    FnSetsockopt psetsockopt;
    FnBind pbind;
    FnListen plisten;
    FnAccept paccept;
    FnConnect pconnect;
    FnSend psend;
    FnRecv precv;
    FnSendto psendto;
    FnRecvfrom precvfrom;
    FnGetsockname pgetsockname;
    FnClosesocket pclosesocket;
} QudsWs2;

static QudsWs2 g_ws2;

static bool quds_ws2_load_sym(HMODULE mod, const char *name, void *dst_fn) {
    FARPROC p = GetProcAddress(mod, name);
    if (!p) return false;
    memcpy(dst_fn, &p, sizeof(p));
    return true;
}

static bool quds_ws2_ensure(void) {
    if (g_ws2.initialized) return g_ws2.ok;
    g_ws2.initialized = true;
    HMODULE mod = LoadLibraryA("ws2_32.dll");
    if (!mod) return false;
    bool ok = quds_ws2_load_sym(mod, "WSAStartup", &g_ws2.pWSAStartup) &&
              quds_ws2_load_sym(mod, "socket", &g_ws2.psocket) &&
              quds_ws2_load_sym(mod, "setsockopt", &g_ws2.psetsockopt) &&
              quds_ws2_load_sym(mod, "bind", &g_ws2.pbind) &&
              quds_ws2_load_sym(mod, "listen", &g_ws2.plisten) &&
              quds_ws2_load_sym(mod, "accept", &g_ws2.paccept) &&
              quds_ws2_load_sym(mod, "connect", &g_ws2.pconnect) &&
              quds_ws2_load_sym(mod, "send", &g_ws2.psend) &&
              quds_ws2_load_sym(mod, "recv", &g_ws2.precv) &&
              quds_ws2_load_sym(mod, "sendto", &g_ws2.psendto) &&
              quds_ws2_load_sym(mod, "recvfrom", &g_ws2.precvfrom) &&
              quds_ws2_load_sym(mod, "getsockname", &g_ws2.pgetsockname) &&
              quds_ws2_load_sym(mod, "closesocket", &g_ws2.pclosesocket);
    if (!ok) return false;
    QudsWsaData wsa;
    memset(&wsa, 0, sizeof(wsa));
    if (g_ws2.pWSAStartup(0x0202, &wsa) != 0) return false;
    g_ws2.ok = true;
    return true;
}

int64_t quds_net_tcp_listen(QudsString host, int64_t port) {
    if (!quds_ws2_ensure() || port < 0 || port > 65535) return -1;
    uint32_t addr_be = 0;
    if (!quds_parse_ipv4_be(quds_str_cstr(&host), &addr_be)) return -1;
    QudsSockHandle s = g_ws2.psocket(2 /* AF_INET */, 1 /* SOCK_STREAM */, 6 /* IPPROTO_TCP */);
    if (s == QUDS_SOCK_INVALID) return -1;
    int yes = 1;
    g_ws2.psetsockopt(s, 0xFFFF /* SOL_SOCKET */, 0x0004 /* SO_REUSEADDR */, (const char *)&yes, (int)sizeof(yes));
    QudsSockAddrIn sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = 2;
    sin.sin_port = quds_htons_u16((uint16_t)port);
    sin.sin_addr = addr_be;
    if (g_ws2.pbind(s, &sin, (int)sizeof(sin)) != 0 || g_ws2.plisten(s, 16) != 0) {
        g_ws2.pclosesocket(s);
        return -1;
    }
    return (int64_t)s;
}

int64_t quds_net_socket_port(int64_t fd) {
    if (fd < 0 || !quds_ws2_ensure()) return -1;
    QudsSockAddrIn sin;
    int len = (int)sizeof(sin);
    memset(&sin, 0, sizeof(sin));
    if (g_ws2.pgetsockname((QudsSockHandle)fd, &sin, &len) != 0) return -1;
    return (int64_t)quds_ntohs_u16(sin.sin_port);
}

int64_t quds_net_tcp_accept(int64_t listener_fd) {
    if (listener_fd < 0 || !quds_ws2_ensure()) return -1;
    QudsSockHandle c = g_ws2.paccept((QudsSockHandle)listener_fd, NULL, NULL);
    if (c == QUDS_SOCK_INVALID) return -1;
    return (int64_t)c;
}

int64_t quds_net_tcp_connect(QudsString host, int64_t port) {
    if (!quds_ws2_ensure() || port <= 0 || port > 65535) return -1;
    uint32_t addr_be = 0;
    if (!quds_parse_ipv4_be(quds_str_cstr(&host), &addr_be)) return -1;
    QudsSockHandle s = g_ws2.psocket(2, 1, 6);
    if (s == QUDS_SOCK_INVALID) return -1;
    QudsSockAddrIn sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = 2;
    sin.sin_port = quds_htons_u16((uint16_t)port);
    sin.sin_addr = addr_be;
    if (g_ws2.pconnect(s, &sin, (int)sizeof(sin)) != 0) {
        g_ws2.pclosesocket(s);
        return -1;
    }
    return (int64_t)s;
}

int64_t quds_net_tcp_send(int64_t fd, QudsString data) {
    if (fd < 0 || !quds_ws2_ensure()) return -1;
    int64_t len = quds_str_len(data);
    if (len <= 0) return 0;
    return (int64_t)g_ws2.psend((QudsSockHandle)fd, quds_str_data(&data), (int)len, 0);
}

QudsString quds_net_tcp_recv(int64_t fd, int64_t max_bytes) {
    if (fd < 0 || max_bytes <= 0 || !quds_ws2_ensure()) return quds_str_lit("", 0);
    if (max_bytes > 1048576) max_bytes = 1048576;
    char *buf = (char *)quds_rt_alloc((size_t)max_bytes);
    int n = g_ws2.precv((QudsSockHandle)fd, buf, (int)max_bytes, 0);
    QudsString res = n > 0 ? quds_str_from_utf8(buf, (int64_t)n) : quds_str_lit("", 0);
    quds_rt_free(buf, (size_t)max_bytes);
    return res;
}

int64_t quds_net_tcp_send_raw(int64_t fd, const uint8_t *src, int64_t len) {
    if (fd < 0 || !src || len < 0 || !quds_ws2_ensure()) return -1;
    if (len == 0) return 0;
    return (int64_t)g_ws2.psend((QudsSockHandle)fd, (const char *)src, (int)len, 0);
}

int64_t quds_net_tcp_recv_raw(int64_t fd, uint8_t *dst, int64_t max_len) {
    if (fd < 0 || !dst || max_len <= 0 || !quds_ws2_ensure()) return -1;
    return (int64_t)g_ws2.precv((QudsSockHandle)fd, (char *)dst, (int)max_len, 0);
}

bool quds_net_set_timeout_ms(int64_t fd, int64_t ms) {
    if (fd < 0 || ms < 0 || !quds_ws2_ensure()) return false;
    DWORD tv = (DWORD)ms;
    int r1 = g_ws2.psetsockopt((QudsSockHandle)fd, 0xFFFF, 0x1006 /* SO_RCVTIMEO */, (const char *)&tv, (int)sizeof(tv));
    int r2 = g_ws2.psetsockopt((QudsSockHandle)fd, 0xFFFF, 0x1005 /* SO_SNDTIMEO */, (const char *)&tv, (int)sizeof(tv));
    return r1 == 0 && r2 == 0;
}

int64_t quds_net_udp_bind(QudsString host, int64_t port) {
    if (!quds_ws2_ensure() || port < 0 || port > 65535) return -1;
    uint32_t addr_be = 0;
    if (!quds_parse_ipv4_be(quds_str_cstr(&host), &addr_be)) return -1;
    QudsSockHandle s = g_ws2.psocket(2, 2 /* SOCK_DGRAM */, 17 /* IPPROTO_UDP */);
    if (s == QUDS_SOCK_INVALID) return -1;
    QudsSockAddrIn sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = 2;
    sin.sin_port = quds_htons_u16((uint16_t)port);
    sin.sin_addr = addr_be;
    if (g_ws2.pbind(s, &sin, (int)sizeof(sin)) != 0) {
        g_ws2.pclosesocket(s);
        return -1;
    }
    return (int64_t)s;
}

int64_t quds_net_udp_send_to(int64_t fd, QudsString host, int64_t port, QudsString data) {
    if (fd < 0 || port <= 0 || port > 65535 || !quds_ws2_ensure()) return -1;
    uint32_t addr_be = 0;
    if (!quds_parse_ipv4_be(quds_str_cstr(&host), &addr_be)) return -1;
    QudsSockAddrIn sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = 2;
    sin.sin_port = quds_htons_u16((uint16_t)port);
    sin.sin_addr = addr_be;
    int64_t len = quds_str_len(data);
    return (int64_t)g_ws2.psendto((QudsSockHandle)fd, quds_str_data(&data), (int)len, 0, &sin, (int)sizeof(sin));
}

QudsString quds_net_udp_recv(int64_t fd, int64_t max_bytes) {
    if (fd < 0 || max_bytes <= 0 || !quds_ws2_ensure()) return quds_str_lit("", 0);
    if (max_bytes > 65536) max_bytes = 65536;
    char *buf = (char *)quds_rt_alloc((size_t)max_bytes);
    int n = g_ws2.precvfrom((QudsSockHandle)fd, buf, (int)max_bytes, 0, NULL, NULL);
    QudsString res = n > 0 ? quds_str_from_utf8(buf, (int64_t)n) : quds_str_lit("", 0);
    quds_rt_free(buf, (size_t)max_bytes);
    return res;
}

void quds_net_close(int64_t fd) {
    if (fd >= 0 && quds_ws2_ensure()) g_ws2.pclosesocket((QudsSockHandle)fd);
}

#else /* POSIX sockets */

int64_t quds_net_tcp_listen(QudsString host, int64_t port) {
    if (port < 0 || port > 65535) return -1;
    uint32_t addr_be = 0;
    if (!quds_parse_ipv4_be(quds_str_cstr(&host), &addr_be)) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, (socklen_t)sizeof(yes));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = quds_htons_u16((uint16_t)port);
    sin.sin_addr.s_addr = addr_be;
    if (bind(fd, (struct sockaddr *)&sin, (socklen_t)sizeof(sin)) != 0 || listen(fd, 16) != 0) {
        close(fd);
        return -1;
    }
    return (int64_t)fd;
}

int64_t quds_net_socket_port(int64_t fd) {
    if (fd < 0) return -1;
    struct sockaddr_in sin;
    socklen_t len = (socklen_t)sizeof(sin);
    memset(&sin, 0, sizeof(sin));
    if (getsockname((int)fd, (struct sockaddr *)&sin, &len) != 0) return -1;
    return (int64_t)quds_ntohs_u16(sin.sin_port);
}

int64_t quds_net_tcp_accept(int64_t listener_fd) {
    if (listener_fd < 0) return -1;
    int c = accept((int)listener_fd, NULL, NULL);
    return c < 0 ? -1 : (int64_t)c;
}

int64_t quds_net_tcp_connect(QudsString host, int64_t port) {
    if (port <= 0 || port > 65535) return -1;
    uint32_t addr_be = 0;
    if (!quds_parse_ipv4_be(quds_str_cstr(&host), &addr_be)) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = quds_htons_u16((uint16_t)port);
    sin.sin_addr.s_addr = addr_be;
    if (connect(fd, (struct sockaddr *)&sin, (socklen_t)sizeof(sin)) != 0) {
        close(fd);
        return -1;
    }
    return (int64_t)fd;
}

int64_t quds_net_tcp_send(int64_t fd, QudsString data) {
    if (fd < 0) return -1;
    int64_t len = quds_str_len(data);
    if (len <= 0) return 0;
    ssize_t n = send((int)fd, quds_str_data(&data), (size_t)len, 0);
    return (int64_t)n;
}

QudsString quds_net_tcp_recv(int64_t fd, int64_t max_bytes) {
    if (fd < 0 || max_bytes <= 0) return quds_str_lit("", 0);
    if (max_bytes > 1048576) max_bytes = 1048576;
    char *buf = (char *)quds_rt_alloc((size_t)max_bytes);
    ssize_t n = recv((int)fd, buf, (size_t)max_bytes, 0);
    QudsString res = n > 0 ? quds_str_from_utf8(buf, (int64_t)n) : quds_str_lit("", 0);
    quds_rt_free(buf, (size_t)max_bytes);
    return res;
}

int64_t quds_net_tcp_send_raw(int64_t fd, const uint8_t *src, int64_t len) {
    if (fd < 0 || !src || len < 0) return -1;
    if (len == 0) return 0;
    ssize_t n = send((int)fd, src, (size_t)len, 0);
    return (int64_t)n;
}

int64_t quds_net_tcp_recv_raw(int64_t fd, uint8_t *dst, int64_t max_len) {
    if (fd < 0 || !dst || max_len <= 0) return -1;
    ssize_t n = recv((int)fd, dst, (size_t)max_len, 0);
    return (int64_t)n;
}

bool quds_net_set_timeout_ms(int64_t fd, int64_t ms) {
    if (fd < 0 || ms < 0) return false;
    struct timeval tv;
    tv.tv_sec = (time_t)(ms / 1000);
    tv.tv_usec = (suseconds_t)((ms % 1000) * 1000);
    int r1 = setsockopt((int)fd, SOL_SOCKET, SO_RCVTIMEO, &tv, (socklen_t)sizeof(tv));
    int r2 = setsockopt((int)fd, SOL_SOCKET, SO_SNDTIMEO, &tv, (socklen_t)sizeof(tv));
    return r1 == 0 && r2 == 0;
}

int64_t quds_net_udp_bind(QudsString host, int64_t port) {
    if (port < 0 || port > 65535) return -1;
    uint32_t addr_be = 0;
    if (!quds_parse_ipv4_be(quds_str_cstr(&host), &addr_be)) return -1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = quds_htons_u16((uint16_t)port);
    sin.sin_addr.s_addr = addr_be;
    if (bind(fd, (struct sockaddr *)&sin, (socklen_t)sizeof(sin)) != 0) {
        close(fd);
        return -1;
    }
    return (int64_t)fd;
}

int64_t quds_net_udp_send_to(int64_t fd, QudsString host, int64_t port, QudsString data) {
    if (fd < 0 || port <= 0 || port > 65535) return -1;
    uint32_t addr_be = 0;
    if (!quds_parse_ipv4_be(quds_str_cstr(&host), &addr_be)) return -1;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = quds_htons_u16((uint16_t)port);
    sin.sin_addr.s_addr = addr_be;
    int64_t len = quds_str_len(data);
    ssize_t n = sendto((int)fd, quds_str_data(&data), (size_t)len, 0,
                       (struct sockaddr *)&sin, (socklen_t)sizeof(sin));
    return (int64_t)n;
}

QudsString quds_net_udp_recv(int64_t fd, int64_t max_bytes) {
    if (fd < 0 || max_bytes <= 0) return quds_str_lit("", 0);
    if (max_bytes > 65536) max_bytes = 65536;
    char *buf = (char *)quds_rt_alloc((size_t)max_bytes);
    ssize_t n = recvfrom((int)fd, buf, (size_t)max_bytes, 0, NULL, NULL);
    QudsString res = n > 0 ? quds_str_from_utf8(buf, (int64_t)n) : quds_str_lit("", 0);
    quds_rt_free(buf, (size_t)max_bytes);
    return res;
}

void quds_net_close(int64_t fd) {
    if (fd >= 0) close((int)fd);
}

#endif /* _WIN32 */

/* ---- Cross-Platform Subprocess Execution ---- */
QudsString quds_proc_run(QudsString cmd, int64_t *out_exit_code) {
    if (out_exit_code) *out_exit_code = -1;
    const char *c = quds_str_cstr(&cmd);
    if (!c || !c[0]) return quds_str_lit("", 0);
#ifdef _WIN32
    FILE *p = _popen(c, "rb");
#else
    FILE *p = popen(c, "r");
#endif
    if (!p) return quds_str_lit("", 0);
    size_t cap = 256;
    size_t len = 0;
    char *buf = (char *)quds_rt_alloc(cap);
    for (;;) {
        if (len + 256 > cap) {
            size_t nc = cap * 2;
            buf = (char *)quds_rt_realloc(buf, cap, nc);
            cap = nc;
        }
        size_t n = fread(buf + len, 1, cap - len, p);
        if (n == 0) break;
        len += n;
    }
#ifdef _WIN32
    int st = _pclose(p);
    if (out_exit_code) *out_exit_code = (int64_t)st;
#else
    int st = pclose(p);
    if (out_exit_code) {
        if (st >= 0 && WIFEXITED(st)) *out_exit_code = (int64_t)WEXITSTATUS(st);
        else *out_exit_code = (int64_t)st;
    }
#endif
    QudsString res = quds_str_from_utf8(buf, (int64_t)len);
    quds_rt_free(buf, cap);
    return res;
}

int64_t quds_proc_exec(QudsString cmd) {
    const char *c = quds_str_cstr(&cmd);
    if (!c || !c[0]) return -1;
    int st = system(c);
#ifndef _WIN32
    if (st >= 0 && WIFEXITED(st)) return (int64_t)WEXITSTATUS(st);
#endif
    return (int64_t)st;
}

/* ---- Cross-Platform Runtime Dynamic Library Loader (std/dynlib) ---- */
void *quds_dynlib_open(QudsString path, QudsString *err_out) {
    if (err_out) *err_out = quds_str_lit("", 0);
    const char *c = quds_str_cstr(&path);
    if (!c || !c[0]) {
        if (err_out) *err_out = quds_str_lit("empty library path", 18);
        return NULL;
    }
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, c, -1, NULL, 0);
    if (wlen <= 0) {
        if (err_out) *err_out = quds_str_lit("invalid UTF-8 library path", 26);
        return NULL;
    }
    wchar_t *wbuf = (wchar_t *)quds_rt_alloc((size_t)wlen * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, c, -1, wbuf, wlen);
    HMODULE h = LoadLibraryW(wbuf);
    quds_rt_free(wbuf, (size_t)wlen * sizeof(wchar_t));
    if (!h && err_out) {
        *err_out = quds_str_lit("LoadLibraryW failed", 19);
    }
    return (void *)h;
#else
    void *h = dlopen(c, RTLD_LAZY | RTLD_LOCAL);
    if (!h && err_out) {
        const char *e = dlerror();
        if (e) *err_out = quds_str_from_utf8(e, (int64_t)strlen(e));
        else *err_out = quds_str_lit("dlopen failed", 13);
    }
    return h;
#endif
}

void *quds_dynlib_sym(void *handle, QudsString name) {
    if (!handle) return NULL;
    const char *c = quds_str_cstr(&name);
    if (!c || !c[0]) return NULL;
#ifdef _WIN32
    FARPROC fp = GetProcAddress((HMODULE)handle, c);
    return (void *)(uintptr_t)fp;
#else
    return dlsym(handle, c);
#endif
}

void quds_dynlib_close(void *handle) {
    if (!handle) return;
#ifdef _WIN32
    FreeLibrary((HMODULE)handle);
#else
    dlclose(handle);
#endif
}

#endif /* !QUDS_FREESTANDING */
