#ifndef QUDS_SEMA_H
#define QUDS_SEMA_H

#include "arena.h"
#include "ast.h"
#include "diag.h"

#include <stdbool.h>

bool quds_sema_check(QudsProgram *prog, QudsArena *arena, QudsDiagList *diags);

#endif /* QUDS_SEMA_H */
