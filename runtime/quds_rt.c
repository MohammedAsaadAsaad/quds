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
