#include "source.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void build_line_table(QudsSource *src) {
    size_t count = 1;
    for (size_t i = 0; i < src->length; i++) {
        if (src->text[i] == '\n') {
            count++;
        }
    }
    src->line_starts = (uint32_t *)malloc(sizeof(uint32_t) * count);
    if (!src->line_starts) {
        fprintf(stderr, "qudsc: out of memory building line table\n");
        abort();
    }
    size_t idx = 0;
    src->line_starts[idx++] = 0;
    for (size_t i = 0; i < src->length; i++) {
        if (src->text[i] == '\n' && idx < count) {
            src->line_starts[idx++] = (uint32_t)(i + 1);
        }
    }
    src->line_count = idx;
}

bool quds_source_from_string(QudsSource *src, const char *filename, const char *text, size_t len) {
    memset(src, 0, sizeof(*src));
    const char *name = filename ? filename : "<memory>";
    size_t name_len = strlen(name);
    src->filename = (char *)malloc(name_len + 1);
    if (!src->filename) {
        return false;
    }
    memcpy(src->filename, name, name_len + 1);

    src->text = (char *)malloc(len + 1);
    if (!src->text) {
        free(src->filename);
        src->filename = NULL;
        return false;
    }
    if (len > 0 && text) {
        memcpy(src->text, text, len);
    }
    src->text[len] = '\0';
    src->length = len;
    build_line_table(src);
    return true;
}

bool quds_source_from_file(QudsSource *src, const char *filepath) {
    FILE *fp = fopen(filepath, "rb");
    if (!fp) {
        return false;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long fsize = ftell(fp);
    if (fsize < 0) {
        fclose(fp);
        return false;
    }
    rewind(fp);
    char *buf = (char *)malloc((size_t)fsize + 1);
    if (!buf) {
        fclose(fp);
        return false;
    }
    size_t nread = fread(buf, 1, (size_t)fsize, fp);
    fclose(fp);
    buf[nread] = '\0';

    bool ok = quds_source_from_string(src, filepath, buf, nread);
    free(buf);
    return ok;
}

void quds_source_free(QudsSource *src) {
    free(src->filename);
    free(src->text);
    free(src->line_starts);
    memset(src, 0, sizeof(*src));
}

QudsStrView quds_source_line(const QudsSource *src, uint32_t line_1based) {
    if (!src || line_1based == 0 || line_1based > src->line_count) {
        return quds_sv_from_parts("", 0);
    }
    uint32_t start = src->line_starts[line_1based - 1];
    uint32_t end = (line_1based < src->line_count)
                       ? src->line_starts[line_1based]
                       : (uint32_t)src->length;
    while (end > start && (src->text[end - 1] == '\n' || src->text[end - 1] == '\r')) {
        end--;
    }
    return quds_sv_from_parts(src->text + start, (size_t)(end - start));
}

QudsSpan quds_span_make(uint32_t offset, uint32_t length, uint32_t line, uint32_t col) {
    QudsSpan s;
    s.offset = offset;
    s.length = length;
    s.line = line;
    s.col = col;
    return s;
}

QudsSpan quds_span_merge(QudsSpan a, QudsSpan b) {
    if (a.line == 0) {
        return b;
    }
    if (b.line == 0) {
        return a;
    }
    uint32_t start = a.offset < b.offset ? a.offset : b.offset;
    uint32_t a_end = a.offset + a.length;
    uint32_t b_end = b.offset + b.length;
    uint32_t end = a_end > b_end ? a_end : b_end;
    QudsSpan out = (a.offset <= b.offset) ? a : b;
    out.offset = start;
    out.length = end >= start ? (end - start) : 0;
    return out;
}
