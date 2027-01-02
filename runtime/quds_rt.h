#ifndef QUDS_RT_H
#define QUDS_RT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef QUDS_FREESTANDING
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
/* C11 freestanding mode: zero libc/OS dependency. */
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);

/* Optional kernel hooks (weak defaults provided in quds_rt.c). */
void *quds_kalloc(size_t size);
void quds_kfree(void *ptr, size_t size);
_Noreturn void quds_kpanic(const char *file, uint32_t line, const char *msg, size_t len);
void quds_kprint(const char *data, size_t len);
#endif

#if defined(__GNUC__) || defined(__clang__)
#define QUDS_UNUSED __attribute__((unused))
#define QUDS_WEAK __attribute__((weak))
#define QUDS_USED __attribute__((used))
#define QUDS_NOINLINE __attribute__((noinline))
#define QUDS_NAKED __attribute__((naked))
#define QUDS_SECTION(s) __attribute__((section(s)))
#else
#define QUDS_UNUSED
#define QUDS_WEAK
#define QUDS_USED
#define QUDS_NOINLINE
#define QUDS_NAKED
#define QUDS_SECTION(s)
#endif

#if defined(__wasm__)
#define QUDS_EXPORT(name) __attribute__((export_name(name)))
#else
#define QUDS_EXPORT(name)
#endif

#ifdef QUDS_WASM
double sqrt(double x);
double sin(double x);
double cos(double x);
double tan(double x);
double asin(double x);
double acos(double x);
double atan2(double y, double x);
double pow(double x, double y);
double floor(double x);
double ceil(double x);
double fabs(double x);
double exp(double x);
double log(double x);
double fmod(double x, double y);
#endif

static inline QUDS_UNUSED void quds_cpu_relax(void) {
#if defined(__GNUC__) || defined(__clang__)
#if defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__riscv)
    __asm__ volatile("nop" ::: "memory");
#else
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
#endif
#endif
}

#if defined(__GNUC__) || defined(__clang__)
#define QUDS_DEFINE_ATOMIC_CAS(suffix, ctype)                                                      \
    static inline QUDS_UNUSED bool quds_atomic_cas_##suffix(ctype *ptr, ctype expected,            \
                                                            ctype desired) {                       \
        ctype exp_copy = expected;                                                                 \
        return __atomic_compare_exchange_n(ptr, &exp_copy, desired, 0, __ATOMIC_SEQ_CST,           \
                                           __ATOMIC_SEQ_CST);                                      \
    }
#else
#define QUDS_DEFINE_ATOMIC_CAS(suffix, ctype)                                                      \
    static inline QUDS_UNUSED bool quds_atomic_cas_##suffix(ctype *ptr, ctype expected,            \
                                                            ctype desired) {                       \
        if (*ptr == expected) {                                                                    \
            *ptr = desired;                                                                        \
            return true;                                                                           \
        }                                                                                          \
        return false;                                                                              \
    }
#endif

QUDS_DEFINE_ATOMIC_CAS(bool, bool)
QUDS_DEFINE_ATOMIC_CAS(i8, int8_t)
QUDS_DEFINE_ATOMIC_CAS(i16, int16_t)
QUDS_DEFINE_ATOMIC_CAS(i32, int32_t)
QUDS_DEFINE_ATOMIC_CAS(i64, int64_t)
QUDS_DEFINE_ATOMIC_CAS(u8, uint8_t)
QUDS_DEFINE_ATOMIC_CAS(u16, uint16_t)
QUDS_DEFINE_ATOMIC_CAS(u32, uint32_t)
QUDS_DEFINE_ATOMIC_CAS(u64, uint64_t)
QUDS_DEFINE_ATOMIC_CAS(isize, ptrdiff_t)
QUDS_DEFINE_ATOMIC_CAS(usize, size_t)
#undef QUDS_DEFINE_ATOMIC_CAS

static inline QUDS_UNUSED void quds_rc_inc(uint32_t *rc) {
#if !defined(QUDS_FREESTANDING) && (defined(__GNUC__) || defined(__clang__))
    __atomic_fetch_add(rc, 1U, __ATOMIC_RELAXED);
#else
    (*rc)++;
#endif
}

static inline QUDS_UNUSED uint32_t quds_rc_dec(uint32_t *rc) {
#if !defined(QUDS_FREESTANDING) && (defined(__GNUC__) || defined(__clang__))
    return __atomic_sub_fetch(rc, 1U, __ATOMIC_ACQ_REL);
#else
    return --(*rc);
#endif
}

static inline QUDS_UNUSED uint32_t quds_rc_load(const uint32_t *rc) {
#if !defined(QUDS_FREESTANDING) && (defined(__GNUC__) || defined(__clang__))
    return __atomic_load_n(rc, __ATOMIC_ACQUIRE);
#else
    return *rc;
#endif
}

/* =========================================================================
 * Allocation Tracking & Memory Metrics
 * ========================================================================= */
typedef struct QudsMemStats {
    uint64_t total_allocs;
    uint64_t total_frees;
    uint64_t live_allocs;
    uint64_t live_bytes;
    uint64_t peak_bytes;
    uint64_t in_place_reuses;
} QudsMemStats;

void *quds_rt_alloc(size_t size);
void *quds_rt_realloc(void *ptr, size_t old_size, size_t new_size);
void quds_rt_free(void *ptr, size_t size);
QudsMemStats quds_rt_mem_stats(void);
void quds_rt_record_reuse(void);
void quds_rt_assert_no_leaks(void);

/* =========================================================================
 * Scoped Linear Arena Allocator (`using arena = Arena():`)
 * ========================================================================= */
typedef struct QudsRtArenaChunk {
    struct QudsRtArenaChunk *next;
    size_t cap;
    size_t used;
    unsigned char data[];
} QudsRtArenaChunk;

typedef struct QudsRtArena {
    QudsRtArenaChunk *head;
    size_t default_chunk_size;
    size_t total_bytes;
} QudsRtArena;

QudsRtArena quds_rt_arena_new(size_t chunk_size);
void *quds_rt_arena_alloc(QudsRtArena *arena, size_t size, size_t align);
void quds_rt_arena_reset(QudsRtArena *arena);
void quds_rt_arena_destroy(QudsRtArena *arena);

/* =========================================================================
 * UTF-8 String with Small-String Optimization (SSO), Trailing NUL, RC & Reuse
 *
 * Layout (24 bytes on 64-bit):
 *   tag == 0: Static/Literal view (zero heap alloc, zero RC)
 *   tag == 1: Inline SSO (up to 22 UTF-8 bytes + trailing '\0', ZERO heap alloc!)
 *   tag == 2: Heap RC buffer (always '\0'-terminated, Perceus in-place reuse!)
 * ========================================================================= */
#define QUDS_STR_SSO_MAX 22

typedef struct QudsStrHeap {
    uint32_t rc;
    uint32_t flags;
    size_t cap;
    int64_t byte_len;
    char data[]; /* byte_len + 1 bytes (always NUL-terminated) */
} QudsStrHeap;

typedef struct QudsString {
    uint8_t tag;
    uint8_t inline_len;
    union {
        struct {
            const char *data;
            int64_t byte_len;
        } lit;
        char sso[QUDS_STR_SSO_MAX + 1]; /* +1 for trailing NUL */
        QudsStrHeap *heap;
    } u;
} QudsString;

/* Zero-copy slice view into a UTF-8 String */
typedef struct QudsStringView {
    const char *data;
    int64_t byte_len;
} QudsStringView;

static inline QudsString quds_str_lit(const char *data, int64_t byte_len) {
    QudsString s;
    memset(&s, 0, sizeof(s));
    if (byte_len < 0) byte_len = 0;
    size_t ulen = (size_t)byte_len;
    if (ulen <= QUDS_STR_SSO_MAX) {
        s.tag = 1;
        s.inline_len = (uint8_t)ulen;
        if (ulen > 0 && data) {
            memcpy(s.u.sso, data, ulen);
        }
        s.u.sso[ulen] = '\0';
    } else {
        s.tag = 0;
        s.u.lit.data = data ? data : "";
        s.u.lit.byte_len = byte_len;
    }
    return s;
}

static inline const char *quds_str_data(const QudsString *s) {
    if (s->tag == 1) return s->u.sso;
    if (s->tag == 2) return s->u.heap->data;
    return s->u.lit.data ? s->u.lit.data : "";
}

static inline int64_t quds_str_len(QudsString s) {
    if (s.tag == 1) return (int64_t)s.inline_len;
    if (s.tag == 2) return s.u.heap->byte_len;
    return s.u.lit.byte_len;
}

static inline const char *quds_str_cstr(const QudsString *s) {
    return quds_str_data(s);
}

static inline bool quds_str_is_sso(QudsString s) {
    return s.tag == 1;
}

QudsString quds_str_from_utf8(const char *data, int64_t byte_len);
QudsString quds_str_retain(QudsString s);
void quds_str_release(QudsString s);
QudsString quds_str_concat(QudsString a, QudsString b);
/* Perceus in-place reuse concat when caller transfers ownership of `a` (rc==1) */
QudsString quds_str_concat_owned(QudsString a, QudsString b);
/* Interpolation supplies two owned operands. concat_owned borrows its RHS. */
static inline QudsString quds_str_join_owned(QudsString a, QudsString b) {
    QudsString result = quds_str_concat_owned(a, b);
    quds_str_release(b);
    return result;
}
QudsString quds_str_slice_copy(QudsString s, int64_t start, int64_t end);
QudsString quds_str_char_slice(QudsString s, int64_t start_char, int64_t end_char);
QudsString quds_str_from_codepoint(int64_t cp);
int64_t quds_str_codepoint_at(QudsString s, int64_t char_idx);
QudsStringView quds_str_view(const QudsString *s, int64_t start, int64_t end);

int64_t quds_str_char_count(QudsString s);
int64_t quds_str_grapheme_count(QudsString s);
bool quds_str_contains(QudsString s, QudsString sub);
bool quds_str_starts_with(QudsString s, QudsString prefix);
bool quds_str_ends_with(QudsString s, QudsString suffix);

QudsString quds_i64_to_str(int64_t v);
QudsString quds_u64_to_str(uint64_t v);
QudsString quds_f64_to_str(double v);
QudsString quds_bool_to_str(bool v);

static inline bool quds_str_eq(QudsString a, QudsString b) {
    int64_t la = quds_str_len(a);
    int64_t lb = quds_str_len(b);
    if (la != lb) {
        return false;
    }
    if (la == 0) {
        return true;
    }
    return memcmp(quds_str_data(&a), quds_str_data(&b), (size_t)la) == 0;
}

static inline int quds_str_cmp(QudsString a, QudsString b) {
    int64_t la = quds_str_len(a);
    int64_t lb = quds_str_len(b);
    int64_t min_len = la < lb ? la : lb;
    int cmp = min_len > 0 ? memcmp(quds_str_data(&a), quds_str_data(&b), (size_t)min_len) : 0;
    if (cmp != 0) {
        return cmp;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

static inline uint64_t quds_hash_bytes(const void *data, size_t len) {
    /* FNV-1a 64-bit */
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h ? h : 1;
}

static inline uint64_t quds_hash_str(QudsString s) {
    return quds_hash_bytes(quds_str_data(&s), (size_t)quds_str_len(s));
}

static inline uint64_t quds_hash_i64(int64_t v) {
    uint64_t x = (uint64_t)v;
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return x ? x : 1;
}

/* =========================================================================
 * I/O, Bounds & Runtime Safety Checks
 * ========================================================================= */
void quds_print_i64(int64_t v);
void quds_print_u64(uint64_t v);
void quds_print_f64(double v);
void quds_print_bool(bool v);
void quds_print_str(QudsString v);

void quds_write_i64(int64_t v);
void quds_write_u64(uint64_t v);
void quds_write_f64(double v);
void quds_write_bool(bool v);
void quds_write_str(QudsString v);

static inline QUDS_UNUSED void quds_write_cstr(const char *s) {
#ifdef QUDS_FREESTANDING
    if (s) quds_kprint(s, strlen(s));
#else
    if (s) fputs(s, stdout);
#endif
}

static inline QUDS_UNUSED void quds_write_ch(char c) {
#ifdef QUDS_FREESTANDING
    quds_kprint(&c, 1);
#else
    fputc(c, stdout);
#endif
}

static inline QUDS_UNUSED void quds_write_ptr(const char *tag, const void *p) {
#ifdef QUDS_FREESTANDING
    (void)p;
    if (tag) quds_kprint(tag, strlen(tag));
#else
    printf("%s@%p", tag ? tag : "ptr", p);
#endif
}

_Noreturn void quds_panic(const char *file, uint32_t line, QudsString msg);
void quds_check_step(const char *file, uint32_t line, int64_t step);
void quds_check_repeat(const char *file, uint32_t line, int64_t count);
void quds_check_bounds(const char *file, uint32_t line, int64_t idx, int64_t len);
static inline QUDS_UNUSED int64_t quds_arr_idx(const char *file, uint32_t line, int64_t idx, int64_t len) {
#ifdef QUDS_FREESTANDING
    (void)file;
    (void)line;
    if (idx < 0 || idx >= len) {
        __builtin_trap();
    }
    return idx;
#else
    if ((uint64_t)idx >= (uint64_t)len) {
        quds_check_bounds(file, line, idx, len);
        return 0;
    }
    return idx;
#endif
}
static inline QUDS_UNUSED int64_t quds_idiv_i64(const char *file, uint32_t line, int64_t a, int64_t b) {
    if (b == 0) {
#ifdef QUDS_FREESTANDING
        (void)file;
        (void)line;
        __builtin_trap();
#else
        quds_panic(file, line, quds_str_lit("integer division by zero", 24));
#endif
    }
    if (a == INT64_MIN && b == -1) {
#ifdef QUDS_FREESTANDING
        __builtin_trap();
#else
        quds_panic(file, line, quds_str_lit("integer division overflow", 25));
#endif
    }
    return a / b;
}

static inline QUDS_UNUSED int64_t quds_mod_i64(const char *file, uint32_t line, int64_t a, int64_t b) {
    if (b == 0) {
#ifdef QUDS_FREESTANDING
        (void)file;
        (void)line;
        __builtin_trap();
#else
        quds_panic(file, line, quds_str_lit("integer modulo by zero", 22));
#endif
    }
    if (a == INT64_MIN && b == -1) {
        return 0;
    }
    return a % b;
}

/* =========================================================================
 * Phase 3: Heap Class RC + Weak References + Localized ORC Cycle Breaker
 * ========================================================================= */
typedef struct QudsRcHeader QudsRcHeader;
typedef void (*QudsRcVisitFn)(QudsRcHeader *child, void *ctx);
typedef void (*QudsRcTraceFn)(QudsRcHeader *obj, QudsRcVisitFn visit, void *ctx);
typedef void (*QudsRcDestroyFn)(QudsRcHeader *obj);

typedef struct QudsTypeInfo {
    const char *name;
    size_t size;
    bool is_cyclic;
    QudsRcTraceFn trace_children;
    QudsRcDestroyFn destroy_fields;
} QudsTypeInfo;

typedef enum QudsOrcColor {
    QUDS_COLOR_BLACK = 0,
    QUDS_COLOR_PURPLE = 1,
    QUDS_COLOR_GRAY = 2,
    QUDS_COLOR_WHITE = 3
} QudsOrcColor;

struct QudsRcHeader {
    uint32_t rc;
    uint32_t weak_rc;
    uint8_t color;
    uint8_t buffered;
    uint8_t destroyed;
    const QudsTypeInfo *type_info;
};

typedef struct QudsWeakRef {
    QudsRcHeader *hdr;
} QudsWeakRef;

void *quds_rc_alloc(const QudsTypeInfo *info);
void quds_rc_retain(QudsRcHeader *hdr);
void quds_rc_release(QudsRcHeader *hdr);
QudsWeakRef quds_weak_create(QudsRcHeader *hdr);
QudsWeakRef quds_weak_retain(QudsWeakRef w);
void quds_weak_release(QudsWeakRef w);
void *quds_weak_upgrade(QudsWeakRef w);

void quds_orc_set_enabled(bool enabled);
void quds_orc_collect(void);
uint64_t quds_orc_cycles_freed(void);

/* =========================================================================
 * Phase 3: Built-in Lightweight Profiler Instrumentation (--profile)
 * ========================================================================= */
uint64_t quds_prof_now_ns(void);
void quds_prof_record(const char *fn_name, uint64_t elapsed_ns);
void quds_prof_dump(void);

/* =========================================================================
 * Phase 4: Concurrency (Threads, Mutex, Channel, TaskGroup) & Async Executor
 * ========================================================================= */
typedef enum QudsPollStatus {
    QUDS_POLL_PENDING = 0,
    QUDS_POLL_READY = 1
} QudsPollStatus;

typedef struct QudsAsyncFrame QudsAsyncFrame;
typedef QudsPollStatus (*QudsPollFn)(QudsAsyncFrame *frame, void *out_val);
typedef void (*QudsFrameDestroyFn)(QudsAsyncFrame *frame);

struct QudsAsyncFrame {
    int32_t state;
    QudsPollFn poll;
    QudsFrameDestroyFn destroy;
};

typedef struct QudsFuture {
    QudsAsyncFrame *frame;
} QudsFuture;

void quds_block_on(QudsFuture fut, void *out_val);
void quds_future_drop(QudsFuture fut);
QudsFuture quds_async_yield_new(void);
uint64_t quds_async_polls_total(void);
#ifndef QUDS_FREESTANDING
void quds_sleep_ms(int64_t ms);

typedef struct QudsMutexData QudsMutexData;
typedef struct QudsMutex {
    QudsMutexData *ptr;
} QudsMutex;

QudsMutex quds_mutex_new(int64_t init);
QudsMutex quds_mutex_retain(QudsMutex m);
void quds_mutex_release(QudsMutex m);
int64_t quds_mutex_get(QudsMutex m);
void quds_mutex_set(QudsMutex m, int64_t val);
int64_t quds_mutex_add(QudsMutex m, int64_t delta);
void quds_mutex_lock(QudsMutex m);
void quds_mutex_unlock(QudsMutex m);

typedef struct QudsChannelData QudsChannelData;
typedef struct QudsChannel {
    QudsChannelData *ptr;
} QudsChannel;

QudsChannel quds_chan_new(int64_t capacity);
QudsChannel quds_chan_retain(QudsChannel ch);
void quds_chan_release(QudsChannel ch);
bool quds_chan_send(QudsChannel ch, int64_t val);
bool quds_chan_recv(QudsChannel ch, int64_t *out_val);
void quds_chan_close(QudsChannel ch);

typedef void (*QudsElemDropFn)(void *elem);
typedef struct QudsGenChanData QudsGenChanData;
typedef struct QudsGenChan {
    QudsGenChanData *ptr;
} QudsGenChan;

QudsGenChan quds_gchan_new(int64_t capacity, size_t elem_size, QudsElemDropFn drop_elem);
QudsGenChan quds_gchan_retain(QudsGenChan ch);
void quds_gchan_release(QudsGenChan ch);
bool quds_gchan_send(QudsGenChan ch, const void *src);
bool quds_gchan_recv(QudsGenChan ch, void *dst);
void quds_gchan_close(QudsGenChan ch);

typedef int64_t (*QudsTaskEntryFn)(void *env);
typedef void (*QudsTaskDropEnvFn)(void *env);

typedef struct QudsTaskData QudsTaskData;
typedef struct QudsTask {
    QudsTaskData *ptr;
} QudsTask;

QudsTask quds_task_spawn(QudsTaskEntryFn fn, void *env, QudsTaskDropEnvFn drop_env);
QudsTask quds_task_retain(QudsTask t);
void quds_task_release(QudsTask t);
int64_t quds_task_join(QudsTask t);

typedef struct QudsTaskGroup {
    QudsTask *tasks;
    size_t count;
    size_t cap;
} QudsTaskGroup;

QudsTaskGroup quds_task_group_new(void);
void quds_task_group_spawn(QudsTaskGroup *g, QudsTaskEntryFn fn, void *env, QudsTaskDropEnvFn drop_env);
void quds_task_group_wait_all(QudsTaskGroup *g);
#endif /* !QUDS_FREESTANDING */

/* =========================================================================
 * Phase 4: CLI Arguments, Extended String Helpers & File System I/O
 * ========================================================================= */
void quds_rt_init_args(int argc, char **argv);
int64_t quds_cli_argc(void);
QudsString quds_cli_arg(int64_t idx);

int64_t quds_str_byte_at(const char *file, uint32_t line, QudsString s, int64_t idx);
QudsString quds_str_slice(QudsString s, int64_t start, int64_t end);
QudsString quds_str_from_byte(int64_t b);
QudsString quds_str_from_raw(const uint8_t *data, int64_t byte_len);
QudsString quds_str_from_cstr(const uint8_t *cstr);
QudsString quds_str_from_utf16(const uint16_t *wstr, int64_t len);
int64_t quds_str_utf16_len(QudsString s);
int64_t quds_str_encode_utf16(QudsString s, uint16_t *out, int64_t cap);
int64_t quds_str_copy_bytes(QudsString s, uint8_t *dst, int64_t max_len);
int64_t quds_str_index_of(QudsString s, QudsString sub, int64_t from);
int64_t quds_str_last_index_of(QudsString s, QudsString sub);
QudsString quds_str_replace(QudsString s, QudsString old_s, QudsString new_s);
QudsString quds_str_trim(QudsString s);
QudsString quds_str_trim_start(QudsString s);
QudsString quds_str_trim_end(QudsString s);
QudsString quds_str_repeat(QudsString s, int64_t count);
QudsString quds_str_to_lower(QudsString s);
QudsString quds_str_to_upper(QudsString s);
bool quds_str_parse_i64(QudsString s, int64_t *out_val);
bool quds_str_parse_f64(QudsString s, double *out_val);

#ifndef QUDS_FREESTANDING
QudsString quds_fs_read_file(QudsString path, bool *out_ok);
bool quds_fs_write_file(QudsString path, QudsString content);
bool quds_fs_exists(QudsString path);
bool quds_fs_remove(QudsString path);
bool quds_fs_is_dir(QudsString path);
QudsString quds_fs_list_dir(QudsString path);
bool quds_fs_mkdir(QudsString path);
bool quds_fs_rename(QudsString old_path, QudsString new_path);
int64_t quds_fs_path_size(QudsString path);

/* Random-access binary file handles (cross-platform POSIX + Win32) */
int64_t quds_fs_file_open(QudsString path, int64_t mode);
int64_t quds_fs_file_read(int64_t handle, uint8_t *dst, int64_t count);
int64_t quds_fs_file_write(int64_t handle, const uint8_t *src, int64_t count);
int64_t quds_fs_file_seek(int64_t handle, int64_t offset, int64_t whence);
int64_t quds_fs_file_tell(int64_t handle);
int64_t quds_fs_file_size(int64_t handle);
bool quds_fs_file_flush(int64_t handle);
bool quds_fs_file_truncate(int64_t handle, int64_t size);
void quds_fs_file_close(int64_t handle);

/* Hosted OS Essentials: Time, Environment, Console I/O, TCP/UDP Networking, Process */
int64_t quds_time_monotonic_ms(void);
int64_t quds_time_monotonic_ns(void);
int64_t quds_time_unix_sec(void);

bool quds_env_has(QudsString key);
QudsString quds_env_get(QudsString key);
QudsString quds_env_cwd(void);
QudsString quds_env_os(void);
QudsString quds_env_arch(void);

void quds_io_eprint(QudsString s);
void quds_io_write_stdout(QudsString s);
QudsString quds_io_read_line(void);

int64_t quds_net_tcp_listen(QudsString host, int64_t port);
int64_t quds_net_socket_port(int64_t fd);
int64_t quds_net_tcp_accept(int64_t listener_fd);
int64_t quds_net_tcp_connect(QudsString host, int64_t port);
int64_t quds_net_tcp_send(int64_t fd, QudsString data);
QudsString quds_net_tcp_recv(int64_t fd, int64_t max_bytes);
int64_t quds_net_tcp_send_raw(int64_t fd, const uint8_t *src, int64_t len);
int64_t quds_net_tcp_recv_raw(int64_t fd, uint8_t *dst, int64_t max_len);
bool quds_net_set_timeout_ms(int64_t fd, int64_t ms);
int64_t quds_net_udp_bind(QudsString host, int64_t port);
int64_t quds_net_udp_send_to(int64_t fd, QudsString host, int64_t port, QudsString data);
QudsString quds_net_udp_recv(int64_t fd, int64_t max_bytes);
void quds_net_close(int64_t fd);

QudsString quds_proc_run(QudsString cmd, int64_t *out_exit_code);
int64_t quds_proc_exec(QudsString cmd);

void *quds_dynlib_open(QudsString path, QudsString *err_out);
void *quds_dynlib_sym(void *handle, QudsString name);
void  quds_dynlib_close(void *handle);
#elif defined(QUDS_WASM)
QudsString quds_env_os(void);
QudsString quds_env_arch(void);
#endif

static inline int32_t quds_enum_tag_checked(int64_t v, int32_t count) {
    return (v >= 0 && v < (int64_t)count) ? (int32_t)v : 0;
}

#endif /* QUDS_RT_H */
