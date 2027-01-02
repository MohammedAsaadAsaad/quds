#ifndef QUDS_TOOLS_H
#define QUDS_TOOLS_H

#include "driver.h"
#include "manifest.h"

#include <stdbool.h>
#include <stddef.h>

/* Format a .quds or quds.spec file deterministically (stdout or in-place with write_in_place). */
int quds_fmt_run(const char *path, bool write_in_place);

/* Initialize a new Quds project (app or library when is_lib=true) with quds.spec, .gitignore, src/, tests/. */
int quds_init_run(const char *dir_or_name, bool is_lib);

/* Convenience helper to read `entry` and `name` from a manifest if present. */
bool quds_toml_read(const char *manifest_path, char *entry_out, size_t entry_cap,
                    char *name_out, size_t name_cap);

/* Discover and execute test_*() functions in a .quds file or directory. */
int quds_test_run(const char *target_path, const QudsDriverOptions *base_opts);

#endif /* QUDS_TOOLS_H */
