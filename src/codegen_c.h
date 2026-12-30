#ifndef QUDS_CODEGEN_C_H
#define QUDS_CODEGEN_C_H

#include "arena.h"
#include "ast.h"
#include "source.h"

#include <stdbool.h>

typedef struct QudsCodegenOptions {
    bool emit_line_directives;
    bool leak_check;
} QudsCodegenOptions;

bool quds_codegen_c(const QudsProgram *prog, const QudsSource *src,
                    QudsCodegenOptions opts, QudsBuf *out_c);

#endif /* QUDS_CODEGEN_C_H */
