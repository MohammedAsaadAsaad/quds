#define _POSIX_C_SOURCE 200809L
#include "quds_rt.h"

static QudsMemStats g_mem_stats = {0, 0, 0, 0, 0, 0};

void *quds_rt_alloc(size_t size) {
    if (size == 0) size = 1;
    void *p = malloc(size);
    if (!p) {
        fprintf(stderr, "quds_rt: out of memory allocating %zu bytes\n", size);
        abort();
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
    if (!ptr) {
        return quds_rt_alloc(new_size);
    }
    if (new_size == 0) new_size = 1;
    void *p = realloc(ptr, new_size);
    if (!p) {
        fprintf(stderr, "quds_rt: out of memory reallocating %zu bytes\n", new_size);
        abort();
    }
    if (new_size >= old_size) {
        g_mem_stats.live_bytes += (new_size - old_size);
    } else if (g_mem_stats.live_bytes >= (old_size - new_size)) {
        g_mem_stats.live_bytes -= (old_size - new_size);
    }
    if (g_mem_stats.live_bytes > g_mem_stats.peak_bytes) {
        g_mem_stats.peak_bytes = g_mem_stats.live_bytes;
    }
    return p;
}

void quds_rt_free(void *ptr, size_t size) {
    if (!ptr) return;
    free(ptr);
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
        fprintf(stderr,
                "quds_rt: memory leak detected (%" PRIu64 " live allocations, %" PRIu64 " bytes)\n",
                g_mem_stats.live_allocs, g_mem_stats.live_bytes);
        exit(2);
    }
}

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
        s.u.heap->rc++;
    }
    return s;
}

void quds_str_release(QudsString s) {
    if (s.tag == 2 && s.u.heap) {
        if (--s.u.heap->rc == 0) {
            quds_rt_free(s.u.heap, sizeof(QudsStrHeap) + s.u.heap->cap);
        }
    }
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
    if (a.tag == 2 && a.u.heap && a.u.heap->rc == 1) {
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
        char buf[96];
        int n = snprintf(buf, sizeof(buf),
                         "index %" PRId64 " out of bounds for length %" PRId64, idx, len);
        quds_panic(file, line, quds_str_lit(buf, n > 0 ? n : 0));
    }
}

int64_t quds_idiv_i64(const char *file, uint32_t line, int64_t a, int64_t b) {
    if (b == 0) {
        quds_panic(file, line, quds_str_lit("integer division by zero", 24));
    }
    if (a == INT64_MIN && b == -1) {
        quds_panic(file, line, quds_str_lit("integer division overflow", 25));
    }
    return a / b;
}

int64_t quds_mod_i64(const char *file, uint32_t line, int64_t a, int64_t b) {
    if (b == 0) {
        quds_panic(file, line, quds_str_lit("integer modulo by zero", 22));
    }
    if (a == INT64_MIN && b == -1) {
        return 0;
    }
    return a % b;
}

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

static void orc_push_root(QudsRcHeader *hdr) {
    if (!g_orc_enabled || !hdr || !hdr->type_info || !hdr->type_info->is_cyclic || hdr->buffered) {
        return;
    }
    hdr->buffered = 1;
    hdr->color = QUDS_COLOR_PURPLE;
    if (g_orc_root_count >= g_orc_root_cap) {
        size_t nc = g_orc_root_cap ? g_orc_root_cap * 2 : 64;
        g_orc_roots = (QudsRcHeader **)realloc(g_orc_roots, sizeof(QudsRcHeader *) * nc);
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
    hdr->rc++;
    hdr->color = QUDS_COLOR_BLACK;
}

void quds_rc_release(QudsRcHeader *hdr) {
    if (!hdr || hdr->destroyed) return;
    if (hdr->rc == 0) return;
    hdr->rc--;
    if (hdr->rc == 0) {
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
        size_t nc = *wcap ? (*wcap) * 2 : 32;
        *whites = (QudsRcHeader **)realloc(*whites, sizeof(QudsRcHeader *) * nc);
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

    free(whites);
    free(roots);
    g_orc_collecting = false;
}

/* =========================================================================
 * Phase 3: Built-in Lightweight Profiler Instrumentation (--profile)
 * ========================================================================= */
#include <time.h>

typedef struct ProfEntry {
    const char *name;
    uint64_t calls;
    uint64_t total_ns;
} ProfEntry;

static ProfEntry g_prof_entries[256];
static size_t g_prof_count = 0;

uint64_t quds_prof_now_ns(void) {
#if defined(CLOCK_MONOTONIC)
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
