#include "arena.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static QudsArenaChunk *chunk_create(size_t capacity) {
    QudsArenaChunk *chunk = (QudsArenaChunk *)malloc(sizeof(QudsArenaChunk) + capacity);
    if (!chunk) {
        fprintf(stderr, "qudsc: out of memory allocating arena chunk (%zu bytes)\n", capacity);
        abort();
    }
    chunk->next = NULL;
    chunk->capacity = capacity;
    chunk->used = 0;
    return chunk;
}

void quds_arena_init(QudsArena *arena, size_t default_chunk_size) {
    arena->head = NULL;
    arena->default_chunk_size = default_chunk_size ? default_chunk_size : 65536;
    arena->total_allocated = 0;
}

void *quds_arena_alloc(QudsArena *arena, size_t size, size_t align) {
    if (size == 0) {
        size = 1;
    }
    if (align == 0) {
        align = sizeof(void *);
    }

    QudsArenaChunk *chunk = arena->head;
    if (chunk) {
        size_t aligned = (chunk->used + (align - 1)) & ~(align - 1);
        if (aligned + size <= chunk->capacity) {
            void *ptr = chunk->data + aligned;
            memset(ptr, 0, size);
            chunk->used = aligned + size;
            arena->total_allocated += size;
            return ptr;
        }
    }

    size_t cap = arena->default_chunk_size;
    if (size + align > cap) {
        cap = size + align;
    }
    QudsArenaChunk *next_chunk = chunk_create(cap);
    next_chunk->next = arena->head;
    arena->head = next_chunk;

    size_t aligned = (next_chunk->used + (align - 1)) & ~(align - 1);
    void *ptr = next_chunk->data + aligned;
    memset(ptr, 0, size);
    next_chunk->used = aligned + size;
    arena->total_allocated += size;
    return ptr;
}

char *quds_arena_strdup(QudsArena *arena, const char *s, size_t len) {
    char *copy = (char *)quds_arena_alloc(arena, len + 1, 1);
    if (len > 0 && s) {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    return copy;
}

void quds_arena_free(QudsArena *arena) {
    QudsArenaChunk *cur = arena->head;
    while (cur) {
        QudsArenaChunk *next = cur->next;
        free(cur);
        cur = next;
    }
    arena->head = NULL;
    arena->total_allocated = 0;
}

QudsStrView quds_sv_from_cstr(const char *s) {
    QudsStrView sv;
    sv.data = s ? s : "";
    sv.len = s ? strlen(s) : 0;
    return sv;
}

QudsStrView quds_sv_from_parts(const char *s, size_t len) {
    QudsStrView sv;
    sv.data = s;
    sv.len = len;
    return sv;
}

bool quds_sv_eq(QudsStrView a, QudsStrView b) {
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        return true;
    }
    return memcmp(a.data, b.data, a.len) == 0;
}

bool quds_sv_eq_cstr(QudsStrView a, const char *b) {
    return quds_sv_eq(a, quds_sv_from_cstr(b));
}

void quds_buf_init(QudsBuf *buf) {
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void quds_buf_free(QudsBuf *buf) {
    free(buf->data);
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void quds_buf_clear(QudsBuf *buf) {
    buf->len = 0;
    if (buf->data) {
        buf->data[0] = '\0';
    }
}

static void buf_reserve(QudsBuf *buf, size_t extra) {
    size_t needed = buf->len + extra + 1;
    if (needed <= buf->cap) {
        return;
    }
    size_t new_cap = buf->cap ? buf->cap * 2 : 256;
    while (new_cap < needed) {
        new_cap *= 2;
    }
    char *next = (char *)realloc(buf->data, new_cap);
    if (!next) {
        fprintf(stderr, "qudsc: out of memory growing buffer (%zu bytes)\n", new_cap);
        abort();
    }
    buf->data = next;
    buf->cap = new_cap;
}

void quds_buf_push_char(QudsBuf *buf, char c) {
    buf_reserve(buf, 1);
    buf->data[buf->len++] = c;
    buf->data[buf->len] = '\0';
}

void quds_buf_append_n(QudsBuf *buf, const char *s, size_t len) {
    if (len == 0) {
        return;
    }
    buf_reserve(buf, len);
    memcpy(buf->data + buf->len, s, len);
    buf->len += len;
    buf->data[buf->len] = '\0';
}

void quds_buf_append(QudsBuf *buf, const char *s) {
    if (!s) {
        return;
    }
    quds_buf_append_n(buf, s, strlen(s));
}

void quds_buf_appendf(QudsBuf *buf, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n <= 0) {
        va_end(ap_copy);
        return;
    }
    buf_reserve(buf, (size_t)n);
    vsnprintf(buf->data + buf->len, (size_t)n + 1, fmt, ap_copy);
    va_end(ap_copy);
    buf->len += (size_t)n;
}
