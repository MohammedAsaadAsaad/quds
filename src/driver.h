#ifndef QUDS_DRIVER_H
#define QUDS_DRIVER_H

#include "module.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum QudsCommand {
    CMD_CHECK = 0,
    CMD_EMIT_C,
    CMD_BUILD,
    CMD_RUN,
    CMD_BINDGEN,
    CMD_TEST,
    CMD_FMT,
    CMD_LSP,
    CMD_INIT,
    CMD_MIGRATE,
    CMD_ADD,
    CMD_UPDATE
} QudsCommand;

typedef struct QudsDriverOptions {
    QudsCommand command;
    const char *input_path;
    const char *output_path;
    const char *cc_path;
    const char *runtime_dir;
    const char *target_triple;
    const char *bindgen_include;
    const char *link_libs[32];
    size_t link_lib_count;
    const char *include_dirs[32];
    size_t include_dir_count;
    const char *c_sources[32];
    size_t c_source_count;
    const char *asm_sources[32];
    size_t asm_source_count;
    const char *extra_cflags[32];
    size_t extra_cflag_count;
    const char *extra_ldflags[32];
    size_t extra_ldflag_count;
    const char *linker_script;
    QudsDepSpec deps[64];
    size_t dep_count;
    bool release;
    bool debug;
    bool opt_size;
    bool sanitize;
    bool keep_c;
    bool emit_line_directives;
    bool memory_report;
    bool leak_check;
    bool profile;
    bool cycle_check_off;
    bool no_cache;
    bool fmt_write;
    bool init_lib;
    bool freestanding;
    bool emit_obj;
    bool no_main;
    bool shared_lib;
    bool locked;
    bool offline;
    bool migrate_rm;
    const char *add_path;
    const char *add_git;
    const char *add_tag;
    const char *add_branch;
    const char *add_rev;
    const char *add_subdir;
    const char *add_package;
    const char *add_target;
} QudsDriverOptions;

int quds_driver_run(const QudsDriverOptions *opts);

#endif /* QUDS_DRIVER_H */
