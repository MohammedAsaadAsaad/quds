#include "driver.h"

#include <stdio.h>
#include <string.h>

static void print_usage(void) {
    fprintf(stderr,
            "Quds Native Compiler (v0.2 — Phase 2)\n"
            "Usage:\n"
            "  quds check  <file.quds> [--memory-report]\n"
            "  quds emit-c <file.quds> [-o out.c] [--no-line-directives] [--leak-check]\n"
            "  quds build  <file.quds> [-o out] [--debug | --release] [--sanitize] [--leak-check] [--memory-report] [--keep-c] [--cc <cc>] [--runtime-dir <dir>]\n"
            "  quds run    <file.quds> [--debug | --release] [--sanitize] [--leak-check] [--memory-report] [--cc <cc>] [--runtime-dir <dir>]\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0) {
        printf("quds 0.2.0-phase2 (native C11 backend)\n");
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
        } else if (strcmp(argv[i], "--keep-c") == 0) {
            opts.keep_c = true;
        } else if (strcmp(argv[i], "--no-line-directives") == 0) {
            opts.emit_line_directives = false;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "quds: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            opts.input_path = argv[i];
        }
    }

    if (!opts.input_path) {
        fprintf(stderr, "quds: missing input .quds file\n");
        print_usage();
        return 1;
    }

    return quds_driver_run(&opts);
}
