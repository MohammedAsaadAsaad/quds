#include "driver.h"
#include "manifest.h"
#include "tools.h"

#include <stdio.h>
#include <string.h>

static void print_usage(void) {
    fprintf(stderr,
            "Quds Native Compiler (v0.5 — Universal Systems & Bare-Metal)\n"
            "Usage:\n"
            "  quds check   [file.quds] [--locked] [--offline] [--memory-report]\n"
            "  quds emit-c  [file.quds] [-o out.c] [--locked] [--offline] [--freestanding] [--no-main] [--no-line-directives] [--leak-check] [--profile] [--cycle-check=off] [--target <triple>]\n"
            "  quds build   [file.quds] [-o out] [--debug | --release | --size] [--locked] [--offline] [--freestanding] [--shared] [-c | --emit-obj] [--no-main] [-T | --linker-script <file.ld>] [--sanitize] [--leak-check] [--memory-report] [--profile] [--cycle-check=off|on] [--keep-c] [--no-cache] [--link <lib>] [--include-dir <dir>] [--c-src <file.c>] [--asm-src <file.S>] [--cflag <flag>] [--ldflag <flag>] [--target <triple>] [--cc <cc>] [--runtime-dir <dir>]\n"
            "  quds run     [file.quds] [--debug | --release | --size] [--locked] [--offline] [--sanitize] [--leak-check] [--memory-report] [--profile] [--cycle-check=off|on] [--no-cache] [--link <lib>] [--include-dir <dir>] [--c-src <file.c>] [--cc <cc>] [--runtime-dir <dir>]\n"
            "  quds test    [file_or_dir] [--locked] [--offline] [--cc <cc>] [--sanitize] [--runtime-dir <dir>]\n"
            "  quds fmt     <file.quds | quds.spec> [--write]\n"
            "  quds init    [project_dir] [--lib]\n"
            "  quds migrate [dir | quds.toml] [--rm]\n"
            "  quds add     <name> (--path <dir> | --git <url> [--tag <t> | --branch <b> | --rev <sha>] [--subdir <p>]) [--package <real_name>] [--target-os <os>]\n"
            "  quds update  [name] [--offline] [--target <triple>]\n"
            "  quds lsp\n"
            "  quds bindgen <header.h>  [--include <name>] [-o out.quds]\n");
}

static bool str_list_contains(const char *const *list, size_t count, const char *val) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(list[i], val) == 0) return true;
    }
    return false;
}

typedef enum ActiveTargetOS {
    TARGET_OS_LINUX = 0,
    TARGET_OS_WINDOWS,
    TARGET_OS_MACOS,
    TARGET_OS_ANDROID,
    TARGET_OS_WASM
} ActiveTargetOS;

static ActiveTargetOS resolve_active_target(const char *triple) {
    if (triple && triple[0]) {
        if (strstr(triple, "wasm")) {
            return TARGET_OS_WASM;
        }
        if (strstr(triple, "android")) {
            return TARGET_OS_ANDROID;
        }
        if (strstr(triple, "windows") || strstr(triple, "mingw") ||
            strstr(triple, "win64") || strstr(triple, "win32")) {
            return TARGET_OS_WINDOWS;
        }
        if (strstr(triple, "macos") || strstr(triple, "darwin") || strstr(triple, "apple")) {
            return TARGET_OS_MACOS;
        }
        if (strstr(triple, "linux")) {
            return TARGET_OS_LINUX;
        }
    }
#if defined(_WIN32)
    return TARGET_OS_WINDOWS;
#elif defined(__APPLE__)
    return TARGET_OS_MACOS;
#elif defined(__ANDROID__)
    return TARGET_OS_ANDROID;
#elif defined(__wasm__)
    return TARGET_OS_WASM;
#else
    return TARGET_OS_LINUX;
#endif
}

static char g_opt_str_pool[512][512];
static size_t g_opt_str_pool_used = 0;

static const char *pool_copy_str(const char *s) {
    if (!s || g_opt_str_pool_used >= 512) return s;
    char *slot = g_opt_str_pool[g_opt_str_pool_used++];
    snprintf(slot, 512, "%s", s);
    return slot;
}

static const char *pool_join_path(const char *base_dir, const char *rel) {
    if (!base_dir || !base_dir[0] || !rel || !rel[0]) return pool_copy_str(rel);
    if (rel[0] == '/' || (rel[0] != '\0' && rel[1] == ':')) return pool_copy_str(rel);
    if (g_opt_str_pool_used >= 512) return rel;
    char *slot = g_opt_str_pool[g_opt_str_pool_used++];
    snprintf(slot, 512, "%s/%s", base_dir, rel);
    return slot;
}

static void add_opt_unique(const char **dst, size_t *count, size_t cap, const char *val) {
    if (!val || !val[0] || *count >= cap) return;
    if (!str_list_contains(dst, *count, val)) {
        dst[(*count)++] = val;
    }
}

static const QudsTargetConfig *manifest_target_config(const QudsManifest *m, ActiveTargetOS os) {
    if (os == TARGET_OS_WINDOWS) return &m->target_windows;
    if (os == TARGET_OS_MACOS) return &m->target_macos;
    if (os == TARGET_OS_ANDROID) return &m->target_android;
    if (os == TARGET_OS_WASM) return &m->target_wasm;
    return &m->target_linux;
}

static void merge_target_config(QudsDriverOptions *opts, const QudsTargetConfig *tc,
                                bool allow_cc, const char *base_dir) {
    if (allow_cc && tc->cc[0]) {
        opts->cc_path = pool_copy_str(tc->cc);
    }
    for (size_t i = 0; i < tc->link_count; i++) {
        add_opt_unique(opts->link_libs, &opts->link_lib_count, 32, pool_copy_str(tc->links[i]));
    }
    for (size_t i = 0; i < tc->include_dir_count; i++) {
        add_opt_unique(opts->include_dirs, &opts->include_dir_count, 32,
                       pool_join_path(base_dir, tc->include_dirs[i]));
    }
    for (size_t i = 0; i < tc->c_source_count; i++) {
        add_opt_unique(opts->c_sources, &opts->c_source_count, 32,
                       pool_join_path(base_dir, tc->c_sources[i]));
    }
    for (size_t i = 0; i < tc->asm_source_count; i++) {
        add_opt_unique(opts->asm_sources, &opts->asm_source_count, 32,
                       pool_join_path(base_dir, tc->asm_sources[i]));
    }
    for (size_t i = 0; i < tc->cflag_count; i++) {
        add_opt_unique(opts->extra_cflags, &opts->extra_cflag_count, 32, pool_copy_str(tc->cflags[i]));
    }
    for (size_t i = 0; i < tc->ldflag_count; i++) {
        add_opt_unique(opts->extra_ldflags, &opts->extra_ldflag_count, 32, pool_copy_str(tc->ldflags[i]));
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0) {
        printf("quds %s (native C11 + freestanding bare-metal backend)\n", QUDS_COMPILER_VERSION);
        return 0;
    }
    if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        print_usage();
        return 0;
    }

    QudsDriverOptions opts;
    memset(&opts, 0, sizeof(opts));
    opts.emit_line_directives = true;

    if (strcmp(argv[1], "check") == 0) opts.command = CMD_CHECK;
    else if (strcmp(argv[1], "emit-c") == 0) opts.command = CMD_EMIT_C;
    else if (strcmp(argv[1], "build") == 0) opts.command = CMD_BUILD;
    else if (strcmp(argv[1], "run") == 0) opts.command = CMD_RUN;
    else if (strcmp(argv[1], "bindgen") == 0) opts.command = CMD_BINDGEN;
    else if (strcmp(argv[1], "test") == 0) opts.command = CMD_TEST;
    else if (strcmp(argv[1], "fmt") == 0) opts.command = CMD_FMT;
    else if (strcmp(argv[1], "lsp") == 0) opts.command = CMD_LSP;
    else if (strcmp(argv[1], "init") == 0) opts.command = CMD_INIT;
    else if (strcmp(argv[1], "migrate") == 0) opts.command = CMD_MIGRATE;
    else if (strcmp(argv[1], "add") == 0) opts.command = CMD_ADD;
    else if (strcmp(argv[1], "update") == 0) opts.command = CMD_UPDATE;
    else {
        fprintf(stderr, "quds: unknown command '%s'\n", argv[1]);
        print_usage();
        return 1;
    }

    bool cli_cc = false;
    bool cli_opt = false;
    bool cli_cycle = false;
    bool cli_freestanding = false;
    bool cli_shared = false;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            opts.output_path = argv[++i];
        } else if (strcmp(argv[i], "--cc") == 0 && i + 1 < argc) {
            opts.cc_path = argv[++i];
            cli_cc = true;
        } else if (strcmp(argv[i], "--runtime-dir") == 0 && i + 1 < argc) {
            opts.runtime_dir = argv[++i];
        } else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) {
            opts.target_triple = argv[++i];
        } else if (strcmp(argv[i], "--include") == 0 && i + 1 < argc) {
            opts.bindgen_include = argv[++i];
        } else if ((strcmp(argv[i], "--include-dir") == 0 || strcmp(argv[i], "-I") == 0) && i + 1 < argc) {
            if (opts.include_dir_count < 32) opts.include_dirs[opts.include_dir_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--c-src") == 0 && i + 1 < argc) {
            if (opts.c_source_count < 32) opts.c_sources[opts.c_source_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--asm-src") == 0 && i + 1 < argc) {
            if (opts.asm_source_count < 32) opts.asm_sources[opts.asm_source_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--cflag") == 0 && i + 1 < argc) {
            if (opts.extra_cflag_count < 32) opts.extra_cflags[opts.extra_cflag_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--ldflag") == 0 && i + 1 < argc) {
            if (opts.extra_ldflag_count < 32) opts.extra_ldflags[opts.extra_ldflag_count++] = argv[++i];
            else ++i;
        } else if ((strcmp(argv[i], "--linker-script") == 0 || strcmp(argv[i], "-T") == 0) && i + 1 < argc) {
            opts.linker_script = argv[++i];
        } else if (strcmp(argv[i], "--link") == 0 && i + 1 < argc) {
            if (opts.link_lib_count < 32) opts.link_libs[opts.link_lib_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--path") == 0 && i + 1 < argc) {
            opts.add_path = argv[++i];
        } else if (strcmp(argv[i], "--git") == 0 && i + 1 < argc) {
            opts.add_git = argv[++i];
        } else if (strcmp(argv[i], "--tag") == 0 && i + 1 < argc) {
            opts.add_tag = argv[++i];
        } else if (strcmp(argv[i], "--branch") == 0 && i + 1 < argc) {
            opts.add_branch = argv[++i];
        } else if (strcmp(argv[i], "--rev") == 0 && i + 1 < argc) {
            opts.add_rev = argv[++i];
        } else if (strcmp(argv[i], "--subdir") == 0 && i + 1 < argc) {
            opts.add_subdir = argv[++i];
        } else if (strcmp(argv[i], "--package") == 0 && i + 1 < argc) {
            opts.add_package = argv[++i];
        } else if (strcmp(argv[i], "--target-os") == 0 && i + 1 < argc) {
            opts.add_target = argv[++i];
        } else if (strcmp(argv[i], "--release") == 0) {
            opts.release = true;
            opts.debug = false;
            opts.opt_size = false;
            cli_opt = true;
        } else if (strcmp(argv[i], "--debug") == 0) {
            opts.debug = true;
            opts.release = false;
            opts.opt_size = false;
            cli_opt = true;
        } else if (strcmp(argv[i], "--size") == 0) {
            opts.opt_size = true;
            opts.release = false;
            opts.debug = false;
            cli_opt = true;
        } else if (strcmp(argv[i], "--locked") == 0) {
            opts.locked = true;
        } else if (strcmp(argv[i], "--offline") == 0) {
            opts.offline = true;
        } else if (strcmp(argv[i], "--rm") == 0) {
            opts.migrate_rm = true;
        } else if (strcmp(argv[i], "--freestanding") == 0) {
            opts.freestanding = true;
            cli_freestanding = true;
        } else if (strcmp(argv[i], "--shared") == 0) {
            opts.shared_lib = true;
            opts.no_main = true;
            cli_shared = true;
        } else if (strcmp(argv[i], "--emit-obj") == 0 || strcmp(argv[i], "-c") == 0) {
            opts.emit_obj = true;
        } else if (strcmp(argv[i], "--no-main") == 0) {
            opts.no_main = true;
        } else if (strcmp(argv[i], "--sanitize") == 0) {
            opts.sanitize = true;
        } else if (strcmp(argv[i], "--leak-check") == 0) {
            opts.leak_check = true;
        } else if (strcmp(argv[i], "--memory-report") == 0) {
            opts.memory_report = true;
        } else if (strcmp(argv[i], "--profile") == 0) {
            opts.profile = true;
        } else if (strcmp(argv[i], "--cycle-check=off") == 0) {
            opts.cycle_check_off = true;
            cli_cycle = true;
        } else if (strcmp(argv[i], "--cycle-check=on") == 0) {
            opts.cycle_check_off = false;
            cli_cycle = true;
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            opts.no_cache = true;
        } else if (strcmp(argv[i], "--keep-c") == 0) {
            opts.keep_c = true;
        } else if (strcmp(argv[i], "--lib") == 0) {
            opts.init_lib = true;
        } else if (strcmp(argv[i], "--write") == 0 || strcmp(argv[i], "-w") == 0) {
            opts.fmt_write = true;
        } else if (strcmp(argv[i], "--no-line-directives") == 0) {
            opts.emit_line_directives = false;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "quds: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            opts.input_path = argv[i];
        }
    }

    QudsManifest manifest;
    memset(&manifest, 0, sizeof(manifest));
    bool has_manifest = false;
    if (opts.command == CMD_CHECK || opts.command == CMD_EMIT_C ||
        opts.command == CMD_BUILD || opts.command == CMD_RUN || opts.command == CMD_TEST) {
        char mpath[1024];
        bool m_legacy = false;
        if (quds_manifest_find_in_dir(".", mpath, sizeof(mpath), &m_legacy)) {
            if (!quds_manifest_load_ex(mpath, &manifest, NULL, true)) {
                return 1;
            }
            has_manifest = true;
        }
    }

    if (has_manifest) {
        ActiveTargetOS active_os = resolve_active_target(opts.target_triple);
        if (!cli_shared && manifest.has_shared) {
            opts.shared_lib = manifest.shared;
        }
        if (opts.shared_lib) {
            opts.no_main = true;
        }
        if (!opts.input_path && opts.command != CMD_TEST) {
            const char *src_entry = manifest.entry[0] ? manifest.entry : manifest.lib;
            if (src_entry[0]) opts.input_path = src_entry;
            if (opts.command == CMD_BUILD && !opts.output_path && manifest.name[0]) {
                if (active_os == TARGET_OS_WASM) {
                    char w_name[320];
                    snprintf(w_name, sizeof(w_name), "%s.wasm", manifest.name);
                    opts.output_path = pool_copy_str(w_name);
                } else if (opts.shared_lib) {
                    char sh_name[320];
                    if (active_os == TARGET_OS_WINDOWS) {
                        snprintf(sh_name, sizeof(sh_name), "%s.dll", manifest.name);
                    } else if (active_os == TARGET_OS_MACOS) {
                        snprintf(sh_name, sizeof(sh_name), "lib%s.dylib", manifest.name);
                    } else {
                        snprintf(sh_name, sizeof(sh_name), "lib%s.so", manifest.name);
                    }
                    opts.output_path = pool_copy_str(sh_name);
                } else if (active_os == TARGET_OS_WINDOWS) {
                    char exe_name[320];
                    snprintf(exe_name, sizeof(exe_name), "%s.exe", manifest.name);
                    opts.output_path = pool_copy_str(exe_name);
                } else {
                    opts.output_path = manifest.name;
                }
            }
        }
        if (!cli_cc && manifest.cc[0]) {
            opts.cc_path = manifest.cc;
        }
        if (!cli_opt && manifest.opt[0]) {
            if (strcmp(manifest.opt, "release") == 0) {
                opts.release = true;
                opts.debug = false;
                opts.opt_size = false;
            } else if (strcmp(manifest.opt, "debug") == 0) {
                opts.debug = true;
                opts.release = false;
                opts.opt_size = false;
            } else if (strcmp(manifest.opt, "size") == 0) {
                opts.opt_size = true;
                opts.release = false;
                opts.debug = false;
            }
        }
        if (!cli_cycle && manifest.has_cycle_check) {
            opts.cycle_check_off = !manifest.cycle_check;
        }
        if (!cli_freestanding && manifest.has_freestanding) {
            opts.freestanding = manifest.freestanding;
        }
        if (!opts.linker_script && manifest.linker_script[0]) {
            opts.linker_script = manifest.linker_script;
        }
        for (size_t i = 0; i < manifest.link_count; i++) {
            add_opt_unique(opts.link_libs, &opts.link_lib_count, 32, manifest.links[i]);
        }
        for (size_t i = 0; i < manifest.include_dir_count; i++) {
            add_opt_unique(opts.include_dirs, &opts.include_dir_count, 32, manifest.include_dirs[i]);
        }
        for (size_t i = 0; i < manifest.c_source_count; i++) {
            add_opt_unique(opts.c_sources, &opts.c_source_count, 32, manifest.c_sources[i]);
        }
        for (size_t i = 0; i < manifest.asm_source_count; i++) {
            add_opt_unique(opts.asm_sources, &opts.asm_source_count, 32, manifest.asm_sources[i]);
        }
        for (size_t i = 0; i < manifest.cflag_count; i++) {
            add_opt_unique(opts.extra_cflags, &opts.extra_cflag_count, 32, manifest.cflags[i]);
        }
        for (size_t i = 0; i < manifest.ldflag_count; i++) {
            add_opt_unique(opts.extra_ldflags, &opts.extra_ldflag_count, 32, manifest.ldflags[i]);
        }
        merge_target_config(&opts, manifest_target_config(&manifest, active_os), !cli_cc, NULL);

        /* Resolve direct, target-specific, and transitive (path + git) dependencies & verify/update quds.lock */
        QudsResolveOptions ropts;
        memset(&ropts, 0, sizeof(ropts));
        ropts.locked = opts.locked;
        ropts.offline = opts.offline;
        ropts.active_os = (int)active_os;
        if (!quds_manifest_resolve_deps(".", &manifest, &ropts, opts.deps, &opts.dep_count, 64, NULL)) {
            return 1;
        }

        /* Inherit native build & target configs from all resolved dependencies */
        for (size_t i = 0; i < opts.dep_count; i++) {
            const char *dep_dir = opts.deps[i].path;
            QudsManifest dep_m;
            memset(&dep_m, 0, sizeof(dep_m));
            if (quds_manifest_load_dir(dep_dir, &dep_m, NULL, false)) {
                for (size_t j = 0; j < dep_m.link_count; j++) {
                    add_opt_unique(opts.link_libs, &opts.link_lib_count, 32, pool_copy_str(dep_m.links[j]));
                }
                for (size_t j = 0; j < dep_m.include_dir_count; j++) {
                    add_opt_unique(opts.include_dirs, &opts.include_dir_count, 32,
                                   pool_join_path(dep_dir, dep_m.include_dirs[j]));
                }
                for (size_t j = 0; j < dep_m.c_source_count; j++) {
                    add_opt_unique(opts.c_sources, &opts.c_source_count, 32,
                                   pool_join_path(dep_dir, dep_m.c_sources[j]));
                }
                for (size_t j = 0; j < dep_m.asm_source_count; j++) {
                    add_opt_unique(opts.asm_sources, &opts.asm_source_count, 32,
                                   pool_join_path(dep_dir, dep_m.asm_sources[j]));
                }
                for (size_t j = 0; j < dep_m.cflag_count; j++) {
                    add_opt_unique(opts.extra_cflags, &opts.extra_cflag_count, 32, pool_copy_str(dep_m.cflags[j]));
                }
                for (size_t j = 0; j < dep_m.ldflag_count; j++) {
                    add_opt_unique(opts.extra_ldflags, &opts.extra_ldflag_count, 32, pool_copy_str(dep_m.ldflags[j]));
                }
                const QudsTargetConfig *dep_tc = manifest_target_config(&dep_m, active_os);
                merge_target_config(&opts, dep_tc, false, dep_dir);
            }
        }
    }

    if (!opts.input_path &&
        opts.command != CMD_LSP && opts.command != CMD_INIT && opts.command != CMD_TEST &&
        opts.command != CMD_MIGRATE && opts.command != CMD_ADD && opts.command != CMD_UPDATE) {
        fprintf(stderr, "quds: missing input file (and no quds.spec found)\n");
        print_usage();
        return 1;
    }

    return quds_driver_run(&opts);
}
