#ifndef QUDS_TOOLS_H
#define QUDS_TOOLS_H

#include "driver.h"

#include <stdbool.h>
#include <stddef.h>

/* Format a .quds file deterministically (stdout or in-place with write_in_place). */
int quds_fmt_run(const char *path, bool write_in_place);

/* Initialize a new Quds project with quds.toml and src/main.quds. */
int quds_init_run(const char *dir_or_name);

/* Read `entry` and `name` from quds.toml if present. */
bool quds_toml_read(const char *toml_path, char *entry_out, size_t entry_cap,
                    char *name_out, size_t name_cap);

/* Discover and execute test_*() functions in a .quds file or directory. */
int quds_test_run(const char *target_path, const QudsDriverOptions *base_opts);

#endif /* QUDS_TOOLS_H */
