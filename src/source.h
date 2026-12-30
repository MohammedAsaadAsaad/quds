#ifndef QUDS_SOURCE_H
#define QUDS_SOURCE_H

#include "arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct QudsSpan {
    uint32_t offset;
    uint32_t length;
    uint32_t line; /* 1-indexed */
    uint32_t col;  /* 1-indexed byte column on line */
} QudsSpan;

typedef struct QudsSource {
    char *filename;
    char *text;
    size_t length;
    uint32_t *line_starts;
    size_t line_count;
} QudsSource;

bool quds_source_from_string(QudsSource *src, const char *filename, const char *text, size_t len);
bool quds_source_from_file(QudsSource *src, const char *filepath);
void quds_source_free(QudsSource *src);

QudsStrView quds_source_line(const QudsSource *src, uint32_t line_1based);
QudsSpan quds_span_make(uint32_t offset, uint32_t length, uint32_t line, uint32_t col);
QudsSpan quds_span_merge(QudsSpan a, QudsSpan b);

#endif /* QUDS_SOURCE_H */
