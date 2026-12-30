#include "driver.h"
#include "tools.h"

#include <stdio.h>
#include <string.h>

static void print_usage(void) {
    fprintf(stderr,
            "Quds Native Compiler (v0.4 — Phase 4)\n"
            "Usage:\n"
            "  quds check   [file.quds] [--memory-report]\n"
            "  quds emit-c  <file.quds> [-o out.c] [--no-line-directives] [--leak-check] [--profile] [--cycle-check=off] [--target <triple>]\n"
            "  quds build   [file.quds] [-o out] [--debug | --release] [--sanitize] [--leak-check] [--memory-report] [--profile] [--cycle-check=off] [--keep-c] [--no-cache] [--link <lib>] [--target <triple>] [--cc <cc>] [--runtime-dir <dir>]\n"
            "  quds run     [file.quds] [--debug | --release] [--sanitize] [--leak-check] [--memory-report] [--profile] [--cycle-check=off] [--no-cache] [--link <lib>] [--cc <cc>] [--runtime-dir <dir>]\n"
            "  quds test    [file_or_dir] [--cc <cc>] [--sanitize] [--runtime-dir <dir>]\n"
            "  quds fmt     <file.quds> [--write]\n"
            "  quds init    [project_dir]\n"
            "  quds lsp\n"
            "  quds bindgen <header.h>  [--include <name>] [-o out.quds]\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0) {
        printf("quds 0.4.0-phase4 (native C11 backend)\n");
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

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            opts.output_path = argv[++i];
        } else if (strcmp(argv[i], "--cc") == 0 && i + 1 < argc) {
            opts.cc_path = argv[++i];
        } else if (strcmp(argv[i], "--runtime-dir") == 0 && i + 1 < argc) {
            opts.runtime_dir = argv[++i];
        } else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) {
            opts.target_triple = argv[++i];
        } else if (strcmp(argv[i], "--include") == 0 && i + 1 < argc) {
            opts.bindgen_include = argv[++i];
        } else if (strcmp(argv[i], "--link") == 0 && i + 1 < argc) {
            if (opts.link_lib_count < 16) opts.link_libs[opts.link_lib_count++] = argv[++i];
            else ++i;
        } else if (strcmp(argv[i], "--release") == 0) {
            opts.release = true;
            opts.debug = false;
        } else if (strcmp(argv[i], "--debug") == 0) {
            opts.debug = true;
            opts.release = false;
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
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            opts.no_cache = true;
        } else if (strcmp(argv[i], "--keep-c") == 0) {
            opts.keep_c = true;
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

    char toml_entry[512] = {0};
    char toml_name[256] = {0};
    if (!opts.input_path &&
        (opts.command == CMD_CHECK || opts.command == CMD_BUILD || opts.command == CMD_RUN)) {
        if (quds_toml_read("quds.toml", toml_entry, sizeof(toml_entry), toml_name, sizeof(toml_name))) {
            opts.input_path = toml_entry;
            if (opts.command == CMD_BUILD && !opts.output_path && toml_name[0]) {
                opts.output_path = toml_name;
            }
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
