#include "driver.h"
#include "tools.h"

#include <stdio.h>
#include <string.h>

static void print_usage(void) {
    fprintf(stderr,
            "Quds Native Compiler (v0.5 — Universal Systems & Bare-Metal)\n"
            "Usage:\n"
            "  quds check   [file.quds] [--memory-report]\n"
            "  quds emit-c  [file.quds] [-o out.c] [--freestanding] [--no-main] [--no-line-directives] [--leak-check] [--profile] [--cycle-check=off] [--target <triple>]\n"
            "  quds build   [file.quds] [-o out] [--debug | --release] [--freestanding] [-c | --emit-obj] [--no-main] [-T | --linker-script <file.ld>] [--sanitize] [--leak-check] [--memory-report] [--profile] [--cycle-check=off|on] [--keep-c] [--no-cache] [--link <lib>] [--include-dir <dir>] [--c-src <file.c>] [--asm-src <file.S>] [--cflag <flag>] [--ldflag <flag>] [--target <triple>] [--cc <cc>] [--runtime-dir <dir>]\n"
            "  quds run     [file.quds] [--debug | --release] [--sanitize] [--leak-check] [--memory-report] [--profile] [--cycle-check=off|on] [--no-cache] [--link <lib>] [--include-dir <dir>] [--c-src <file.c>] [--cc <cc>] [--runtime-dir <dir>]\n"
            "  quds test    [file_or_dir] [--cc <cc>] [--sanitize] [--runtime-dir <dir>]\n"
            "  quds fmt     <file.quds> [--write]\n"
            "  quds init    [project_dir] [--lib]\n"
            "  quds lsp\n"
            "  quds bindgen <header.h>  [--include <name>] [-o out.quds]\n");
}

static bool str_list_contains(const char *const *list, size_t count, const char *val) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(list[i], val) == 0) return true;
    }
    return false;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0) {
        printf("quds 0.5.0 (native C11 + freestanding bare-metal backend)\n");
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
    else {
        fprintf(stderr, "quds: unknown command '%s'\n", argv[1]);
        print_usage();
        return 1;
    }

    bool cli_cc = false;
    bool cli_opt = false;
    bool cli_cycle = false;
    bool cli_freestanding = false;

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
            if (opts.include_dir_count < 16) opts.include_dirs[opts.include_dir_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--c-src") == 0 && i + 1 < argc) {
            if (opts.c_source_count < 16) opts.c_sources[opts.c_source_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--asm-src") == 0 && i + 1 < argc) {
            if (opts.asm_source_count < 16) opts.asm_sources[opts.asm_source_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--cflag") == 0 && i + 1 < argc) {
            if (opts.extra_cflag_count < 16) opts.extra_cflags[opts.extra_cflag_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--ldflag") == 0 && i + 1 < argc) {
            if (opts.extra_ldflag_count < 16) opts.extra_ldflags[opts.extra_ldflag_count++] = argv[++i];
            else ++i;
        } else if ((strcmp(argv[i], "--linker-script") == 0 || strcmp(argv[i], "-T") == 0) && i + 1 < argc) {
            opts.linker_script = argv[++i];
        } else if (strcmp(argv[i], "--link") == 0 && i + 1 < argc) {
            if (opts.link_lib_count < 16) opts.link_libs[opts.link_lib_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--release") == 0) {
            opts.release = true;
            opts.debug = false;
            cli_opt = true;
        } else if (strcmp(argv[i], "--debug") == 0) {
            opts.debug = true;
            opts.release = false;
            cli_opt = true;
        } else if (strcmp(argv[i], "--freestanding") == 0) {
            opts.freestanding = true;
            cli_freestanding = true;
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
        has_manifest = quds_manifest_load("quds.toml", &manifest);
    }

    if (has_manifest) {
        if (!opts.input_path && opts.command != CMD_TEST) {
            const char *src_entry = manifest.entry[0] ? manifest.entry : manifest.lib;
            if (src_entry[0]) opts.input_path = src_entry;
            if (opts.command == CMD_BUILD && !opts.output_path && manifest.name[0]) {
                opts.output_path = manifest.name;
            }
        }
        if (!cli_cc && manifest.cc[0]) {
            opts.cc_path = manifest.cc;
        }
        if (!cli_opt && manifest.opt[0]) {
            if (strcmp(manifest.opt, "release") == 0) {
                opts.release = true;
                opts.debug = false;
            } else if (strcmp(manifest.opt, "debug") == 0) {
                opts.debug = true;
                opts.release = false;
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
        for (size_t i = 0; i < manifest.link_count && opts.link_lib_count < 16; i++) {
            if (!str_list_contains(opts.link_libs, opts.link_lib_count, manifest.links[i])) {
                opts.link_libs[opts.link_lib_count++] = manifest.links[i];
            }
        }
        for (size_t i = 0; i < manifest.include_dir_count && opts.include_dir_count < 16; i++) {
            if (!str_list_contains(opts.include_dirs, opts.include_dir_count, manifest.include_dirs[i])) {
                opts.include_dirs[opts.include_dir_count++] = manifest.include_dirs[i];
            }
        }
        for (size_t i = 0; i < manifest.c_source_count && opts.c_source_count < 16; i++) {
            if (!str_list_contains(opts.c_sources, opts.c_source_count, manifest.c_sources[i])) {
                opts.c_sources[opts.c_source_count++] = manifest.c_sources[i];
            }
        }
        for (size_t i = 0; i < manifest.asm_source_count && opts.asm_source_count < 16; i++) {
            if (!str_list_contains(opts.asm_sources, opts.asm_source_count, manifest.asm_sources[i])) {
                opts.asm_sources[opts.asm_source_count++] = manifest.asm_sources[i];
            }
        }
        for (size_t i = 0; i < manifest.cflag_count && opts.extra_cflag_count < 16; i++) {
            if (!str_list_contains(opts.extra_cflags, opts.extra_cflag_count, manifest.cflags[i])) {
                opts.extra_cflags[opts.extra_cflag_count++] = manifest.cflags[i];
            }
        }
        for (size_t i = 0; i < manifest.ldflag_count && opts.extra_ldflag_count < 16; i++) {
            if (!str_list_contains(opts.extra_ldflags, opts.extra_ldflag_count, manifest.ldflags[i])) {
                opts.extra_ldflags[opts.extra_ldflag_count++] = manifest.ldflags[i];
            }
        }
        for (size_t i = 0; i < manifest.dep_count && opts.dep_count < 32; i++) {
            opts.deps[opts.dep_count].name = manifest.deps[i].name;
            opts.deps[opts.dep_count].path = manifest.deps[i].path;
            opts.dep_count++;
        }
    }

    if (!opts.input_path &&
        opts.command != CMD_LSP && opts.command != CMD_INIT && opts.command != CMD_TEST) {
        fprintf(stderr, "quds: missing input file (and no quds.toml found)\n");
        print_usage();
        return 1;
    }

    return quds_driver_run(&opts);
}
