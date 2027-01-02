#ifndef QUDS_MANIFEST_H
#define QUDS_MANIFEST_H

#include "diag.h"
#include "module.h"
#include "source.h"

#include <stdbool.h>
#include <stddef.h>

#define QUDS_COMPILER_VERSION "0.5.0"

typedef enum QudsDepSourceKind {
    DEP_SRC_NONE = 0,
    DEP_SRC_PATH = 1,
    DEP_SRC_GIT  = 2
} QudsDepSourceKind;

typedef struct QudsManifestDep {
    char name[128];         /* local import name (`use <name>`) */
    char package_name[128]; /* optional real package.name when aliasing */
    QudsDepSourceKind source_kind;
    char path[512];         /* relative path for DEP_SRC_PATH, or resolved dir for git */
    char git_url[512];
    char git_tag[128];
    char git_branch[128];
    char git_rev[64];
    char subdir[256];
} QudsManifestDep;

typedef struct QudsManifestExport {
    char name[128]; /* subpath import name (`use <pkg>/<name>`) */
    char path[512]; /* relative path to sub-package dir or .quds file */
} QudsManifestExport;

typedef struct QudsTargetConfig {
    bool present;
    char cc[128];
    char links[32][128];
    size_t link_count;
    char include_dirs[32][256];
    size_t include_dir_count;
    char c_sources[32][256];
    size_t c_source_count;
    char asm_sources[32][256];
    size_t asm_source_count;
    char cflags[32][128];
    size_t cflag_count;
    char ldflags[32][128];
    size_t ldflag_count;
    QudsManifestDep deps[16];
    size_t dep_count;
    QudsManifestExport exports[32];
    size_t export_count;
} QudsTargetConfig;

typedef struct QudsManifest {
    char name[256];
    char version[64];
    char entry[512];
    char lib[512];
    char description[512];
    char license[128];
    char authors[16][128];
    size_t author_count;
    char quds_min_version[64];

    char cc[128];
    char opt[32]; /* "debug" | "release" | "size" | "" */
    bool has_cycle_check;
    bool cycle_check;
    bool has_freestanding;
    bool freestanding;
    bool has_shared;
    bool shared;
    char linker_script[256];
    char links[32][128];
    size_t link_count;
    char include_dirs[32][256];
    size_t include_dir_count;
    char c_sources[32][256];
    size_t c_source_count;
    char asm_sources[32][256];
    size_t asm_source_count;
    char cflags[32][128];
    size_t cflag_count;
    char ldflags[32][128];
    size_t ldflag_count;

    QudsTargetConfig target_linux;
    QudsTargetConfig target_windows;
    QudsTargetConfig target_macos;
    QudsTargetConfig target_android;
    QudsTargetConfig target_wasm;

    QudsManifestDep deps[32];
    size_t dep_count;

    QudsManifestExport exports[64];
    size_t export_count;

    bool is_legacy_toml;
    char loaded_path[512];
} QudsManifest;

typedef struct QudsLockEntry {
    char name[128];
    char version[64];
    char source[768];
    char commit[64];
    char checksum[80];
    char deps[32][128];
    size_t dep_count;
} QudsLockEntry;

typedef struct QudsLockFile {
    int lock_version;
    QudsLockEntry entries[128];
    size_t entry_count;
} QudsLockFile;

typedef struct QudsResolveOptions {
    bool locked;
    bool offline;
    bool force_update;
    const char *update_pkg;
    int active_os; /* 0=linux, 1=windows, 2=macos, 3=android, 4=wasm */
} QudsResolveOptions;

/* Discover `quds.spec` (preferred) or legacy `quds.toml` inside `dir`. */
bool quds_manifest_find_in_dir(const char *dir, char *out_path, size_t cap, bool *is_legacy_toml);

/* Parse a `quds.spec` source buffer with full schema/type validation (E300..E320). */
bool quds_spec_parse_source(const QudsSource *src, QudsManifest *out, QudsDiagList *diags);

/* Load a manifest file (`quds.spec` or legacy `quds.toml`). Prints diagnostics if diags==NULL. */
bool quds_manifest_load_ex(const char *path, QudsManifest *out, QudsDiagList *diags, bool warn_legacy);
bool quds_manifest_load(const char *path, QudsManifest *out);

/* Find & load the manifest in `dir` (`quds.spec` first, then `quds.toml` with optional W300). */
bool quds_manifest_load_dir(const char *dir, QudsManifest *out, QudsDiagList *diags, bool warn_legacy);

/* Format a QudsManifest into canonical `quds.spec` layout. */
void quds_spec_format_buf(const QudsManifest *m, const char *leading_comments, QudsBuf *out);

/* Format a `quds.spec` file (stdout or in-place). */
int quds_spec_fmt_file(const char *path, bool write_in_place);

/* Migrate `quds.toml` -> `quds.spec` in a file or directory. */
int quds_migrate_run(const char *dir_or_file, bool remove_old_toml);

/* Add or update a dependency in `./quds.spec` and format it canonically. */
int quds_add_run(const char *dep_name, const char *path_val, const char *git_url,
                 const char *tag_val, const char *branch_val, const char *rev_val,
                 const char *subdir_val, const char *pkg_alias, const char *target_os);

/* SHA-256 helpers (pure C11, FIPS 180-4). */
bool quds_sha256_bytes(const void *data, size_t len, char out_hex[65]);
bool quds_sha256_package_tree(const char *pkg_dir, char out_hex[65]);

/* `quds.lock` reader & writer. */
bool quds_lock_load(const char *lock_path, QudsLockFile *out);
bool quds_lock_write(const char *lock_path, const QudsLockFile *lock);

/* Resolve direct & transitive path/git dependencies, verify/update `quds.lock`. */
bool quds_manifest_resolve_deps(const char *root_dir, const QudsManifest *root_manifest,
                                const QudsResolveOptions *ropts,
                                QudsDepSpec *out_deps, size_t *out_dep_count, size_t max_deps,
                                QudsDiagList *diags);

/* Re-resolve git dependencies and rewrite `./quds.lock`. */
int quds_update_run(const char *pkg_name, bool offline, int active_os);

#endif /* QUDS_MANIFEST_H */
