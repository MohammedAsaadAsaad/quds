#include "diag.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

void quds_diag_init(QudsDiagList *list) {
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
    list->error_count = 0;
}

void quds_diag_free(QudsDiagList *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].message);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
    list->error_count = 0;
}

static void push_diag(QudsDiagList *list, QudsDiagLevel level, QudsSpan span,
                      const char *code, const char *fmt, va_list ap) {
    if (list->count >= list->cap) {
        size_t next_cap = list->cap ? list->cap * 2 : 16;
        QudsDiag *next = (QudsDiag *)realloc(list->items, sizeof(QudsDiag) * next_cap);
        if (!next) {
            fprintf(stderr, "qudsc: out of memory storing diagnostic\n");
            abort();
        }
        list->items = next;
        list->cap = next_cap;
    }

    va_list ap_copy;
    va_copy(ap_copy, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    char *msg = (char *)malloc((size_t)(n > 0 ? n : 0) + 1);
    if (!msg) {
        va_end(ap_copy);
        fprintf(stderr, "qudsc: out of memory formatting diagnostic\n");
        abort();
    }
    if (n > 0) {
        vsnprintf(msg, (size_t)n + 1, fmt, ap_copy);
    } else {
        msg[0] = '\0';
    }
    va_end(ap_copy);

    QudsDiag *d = &list->items[list->count++];
    d->level = level;
    d->code[0] = '\0';
    if (code) {
        strncpy(d->code, code, sizeof(d->code) - 1);
        d->code[sizeof(d->code) - 1] = '\0';
    }
    d->message = msg;
    d->span = span;
    if (level == QUDS_DIAG_ERROR) {
        list->error_count++;
    }
}

void quds_diag_errorf(QudsDiagList *list, QudsSpan span, const char *code, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    push_diag(list, QUDS_DIAG_ERROR, span, code, fmt, ap);
    va_end(ap);
}

void quds_diag_warnf(QudsDiagList *list, QudsSpan span, const char *code, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    push_diag(list, QUDS_DIAG_WARNING, span, code, fmt, ap);
    va_end(ap);
}

bool quds_diag_has_errors(const QudsDiagList *list) {
    return list && list->error_count > 0;
}

void quds_diag_print(const QudsDiagList *list, const QudsSource *src, FILE *out) {
    if (!list || !out) {
        return;
    }
    const char *fname = (src && src->filename) ? src->filename : "<unknown>";
    for (size_t i = 0; i < list->count; i++) {
        const QudsDiag *d = &list->items[i];
        const char *lvl = (d->level == QUDS_DIAG_ERROR) ? "error" : "warning";
        fprintf(out, "%s:%u:%u: %s[%s]: %s\n",
                fname, d->span.line, d->span.col, lvl,
                d->code[0] ? d->code : "E000", d->message);
        if (src && d->span.line > 0 && d->span.line <= src->line_count) {
            QudsStrView line = quds_source_line(src, d->span.line);
            fprintf(out, "  %4u | %.*s\n", d->span.line, (int)line.len, line.data);
            fprintf(out, "       | ");
            uint32_t col = d->span.col > 0 ? d->span.col - 1 : 0;
            for (uint32_t c = 0; c < col; c++) {
                fputc(' ', out);
            }
            uint32_t caret_len = d->span.length > 0 ? d->span.length : 1;
            if (col + caret_len > line.len + 1) {
                caret_len = (line.len >= col) ? (uint32_t)(line.len - col) : 1;
                if (caret_len == 0) {
                    caret_len = 1;
                }
            }
            for (uint32_t c = 0; c < caret_len; c++) {
                fputc('^', out);
            }
            fputc('\n', out);
        }
    }
}
