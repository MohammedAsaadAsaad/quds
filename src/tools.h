#ifndef QUDS_TOOLS_H
#define QUDS_TOOLS_H

#include "driver.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct QudsManifestDep {
    char name[128];
    char path[512];
} QudsManifestDep;

typedef struct QudsTargetConfig {
    char cc[128];
    char links[16][128];
    size_t link_count;
    char include_dirs[16][256];
    size_t include_dir_count;
    char c_sources[16][256];
    size_t c_source_count;
    char asm_sources[16][256];
    size_t asm_source_count;
    char cflags[16][128];
    size_t cflag_count;
    char ldflags[16][128];
    size_t ldflag_count;
    QudsManifestDep deps[16];
    size_t dep_count;
} QudsTargetConfig;

typedef struct QudsManifest {
    char name[256];
    char version[64];
    char entry[512];
    char lib[512];
    char cc[128];
    char opt[32]; /* "debug" | "release" | "" */
    bool has_cycle_check;
    bool cycle_check;
    bool has_freestanding;
    bool freestanding;
    bool has_shared;
    bool shared;
    char linker_script[256];
    char links[16][128];
    size_t link_count;
    char include_dirs[16][256];
    size_t include_dir_count;
    char c_sources[16][256];
    size_t c_source_count;
    char asm_sources[16][256];
    size_t asm_source_count;
    char cflags[16][128];
    size_t cflag_count;
    char ldflags[16][128];
    size_t ldflag_count;
    QudsTargetConfig target_linux;
    QudsTargetConfig target_windows;
    QudsTargetConfig target_macos;
    QudsTargetConfig target_android;
    QudsTargetConfig target_wasm;
    QudsManifestDep deps[32];
    size_t dep_count;
} QudsManifest;

/* Format a .quds file deterministically (stdout or in-place with write_in_place). */
int quds_fmt_run(const char *path, bool write_in_place);

/* Initialize a new Quds project (app or library when is_lib=true) with quds.toml, .gitignore, src/, tests/. */
int quds_init_run(const char *dir_or_name, bool is_lib);

/* Parse full quds.toml manifest ([package], [build], [dependencies]). */
bool quds_manifest_load(const char *toml_path, QudsManifest *out);

/* Convenience helper to read `entry` and `name` from quds.toml if present. */
bool quds_toml_read(const char *toml_path, char *entry_out, size_t entry_cap,
                    char *name_out, size_t name_cap);

/* Discover and execute test_*() functions in a .quds file or directory. */
int quds_test_run(const char *target_path, const QudsDriverOptions *base_opts);

#endif /* QUDS_TOOLS_H */
