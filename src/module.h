#ifndef QUDS_MODULE_H
#define QUDS_MODULE_H

#include "arena.h"
#include "ast.h"
#include "diag.h"

#include <stdbool.h>

/* Recursively resolve `use` imports for `prog` relative to `entry_path` and merge declarations. */
bool quds_load_modules(QudsProgram *prog, const char *entry_path, QudsArena *arena, QudsDiagList *diags);

#endif /* QUDS_MODULE_H */
