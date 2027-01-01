#ifndef QUDS_SEMA_H
#define QUDS_SEMA_H

#include "arena.h"
#include "ast.h"
#include "diag.h"

#include <stdbool.h>
#include <stdio.h>

void quds_sema_set_target(const char *target_triple, bool freestanding, bool debug, bool release);
bool quds_sema_check(QudsProgram *prog, QudsArena *arena, QudsDiagList *diags);
void quds_sema_print_memory_report(const QudsProgram *prog, FILE *out);

#endif /* QUDS_SEMA_H */
