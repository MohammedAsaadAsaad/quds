#ifndef QUDS_DIAG_H
#define QUDS_DIAG_H

#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef enum QudsDiagLevel {
    QUDS_DIAG_ERROR = 0,
    QUDS_DIAG_WARNING = 1
} QudsDiagLevel;

typedef struct QudsDiag {
    QudsDiagLevel level;
    char code[16];
    char *message;
    QudsSpan span;
} QudsDiag;

typedef struct QudsDiagList {
    QudsDiag *items;
    size_t count;
    size_t cap;
    size_t error_count;
} QudsDiagList;

void quds_diag_init(QudsDiagList *list);
void quds_diag_free(QudsDiagList *list);
void quds_diag_errorf(QudsDiagList *list, QudsSpan span, const char *code, const char *fmt, ...);
void quds_diag_warnf(QudsDiagList *list, QudsSpan span, const char *code, const char *fmt, ...);
bool quds_diag_has_errors(const QudsDiagList *list);
void quds_diag_print(const QudsDiagList *list, const QudsSource *src, FILE *out);

#endif /* QUDS_DIAG_H */
