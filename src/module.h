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

/* Same as quds_load_modules, plus named local path dependencies from `quds.spec`. */
bool quds_load_modules_ex(QudsProgram *prog, const char *entry_path,
                          const QudsDepSpec *deps, size_t dep_count,
                          QudsArena *arena, QudsDiagList *diags);

/* Target-aware module loader (active_os: 0=linux, 1=windows, 2=macos, 3=android, 4=wasm). */
bool quds_load_modules_target(QudsProgram *prog, const char *entry_path,
                              const QudsDepSpec *deps, size_t dep_count,
                              int active_os,
                              QudsArena *arena, QudsDiagList *diags);

/* realpath() wrapper usable from strict-C11 translation units. */
bool quds_canonical_path(const char *path, char *out, size_t cap);

/* Directory of the nearest enclosing quds.toml for `file_path` (canonical). False if none. */
bool quds_package_root_of(const char *file_path, char *out, size_t cap);

/* Compiler home: $QUDS_HOME, else the directory above the `quds` executable that contains std/. */
const char *quds_home_dir(void);

#endif /* QUDS_MODULE_H */
