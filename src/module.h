#ifndef QUDS_MODULE_H
#define QUDS_MODULE_H

#include "arena.h"
#include "ast.h"
#include "diag.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct QudsDepSpec {
    const char *name;
    const char *path;
} QudsDepSpec;

/* Recursively resolve `use` imports for `prog` relative to `entry_path` and merge declarations. */
bool quds_load_modules(QudsProgram *prog, const char *entry_path, QudsArena *arena, QudsDiagList *diags);

/* Same as quds_load_modules, plus named local path dependencies from `quds.toml`. */
bool quds_load_modules_ex(QudsProgram *prog, const char *entry_path,
                          const QudsDepSpec *deps, size_t dep_count,
                          QudsArena *arena, QudsDiagList *diags);

#endif /* QUDS_MODULE_H */
