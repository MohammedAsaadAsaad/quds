#ifndef QUDS_ARENA_H
#define QUDS_ARENA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct QudsArenaChunk {
    struct QudsArenaChunk *next;
    size_t capacity;
    size_t used;
    unsigned char data[];
} QudsArenaChunk;

typedef struct QudsArena {
    QudsArenaChunk *head;
    size_t default_chunk_size;
    size_t total_allocated;
} QudsArena;

typedef struct QudsStrView {
    const char *data;
    size_t len;
} QudsStrView;

typedef struct QudsBuf {
    char *data;
    size_t len;
    size_t cap;
} QudsBuf;

void quds_arena_init(QudsArena *arena, size_t default_chunk_size);
void *quds_arena_alloc(QudsArena *arena, size_t size, size_t align);
char *quds_arena_strdup(QudsArena *arena, const char *s, size_t len);
void quds_arena_free(QudsArena *arena);

QudsStrView quds_sv_from_cstr(const char *s);
QudsStrView quds_sv_from_parts(const char *s, size_t len);
bool quds_sv_eq(QudsStrView a, QudsStrView b);
bool quds_sv_eq_cstr(QudsStrView a, const char *b);

void quds_buf_init(QudsBuf *buf);
void quds_buf_free(QudsBuf *buf);
void quds_buf_clear(QudsBuf *buf);
void quds_buf_push_char(QudsBuf *buf, char c);
void quds_buf_append_n(QudsBuf *buf, const char *s, size_t len);
void quds_buf_append(QudsBuf *buf, const char *s);
void quds_buf_appendf(QudsBuf *buf, const char *fmt, ...);

#define QUDS_ARENA_NEW(arena, T) ((T *)quds_arena_alloc((arena), sizeof(T), _Alignof(T)))
#define QUDS_ARENA_NEW_ARRAY(arena, T, count) \
    ((T *)quds_arena_alloc((arena), sizeof(T) * (size_t)(count), _Alignof(T)))

#endif /* QUDS_ARENA_H */
