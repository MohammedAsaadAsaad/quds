#include "driver.h"

#include "arena.h"
#include "ast.h"
#include "codegen_c.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"
#include "sema.h"
#include "source.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static bool file_exists(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0;
}

static bool write_text_file(const char *path, const char *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        return false;
    }
    size_t written = len > 0 ? fwrite(data, 1, len, fp) : 0;
    fclose(fp);
    return written == len;
}

static const char *resolve_runtime_dir(const QudsDriverOptions *opts, char *buf, size_t buf_size) {
    if (opts->runtime_dir && file_exists(opts->runtime_dir)) {
        return opts->runtime_dir;
    }
    const char *env_home = getenv("QUDS_HOME");
    if (env_home) {
        snprintf(buf, buf_size, "%s/runtime", env_home);
        char hdr[1024];
        snprintf(hdr, sizeof(hdr), "%s/quds_rt.h", buf);
        if (file_exists(hdr)) {
            return buf;
        }
    }
    if (file_exists("runtime/quds_rt.h")) {
        return "runtime";
    }
    if (file_exists("../runtime/quds_rt.h")) {
        return "../runtime";
    }
    return "runtime";
}

static int run_shell_exit_code(const char *cmd) {
    int status = system(cmd);
    if (status == -1) {
        return 1;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return 1;
}

int quds_driver_run(const QudsDriverOptions *opts) {
    QudsSource src;
    if (!quds_source_from_file(&src, opts->input_path)) {
        fprintf(stderr, "quds: failed to read input file '%s'\n", opts->input_path);
        return 1;
    }

    QudsArena arena;
    quds_arena_init(&arena, 65536);

    QudsDiagList diags;
    quds_diag_init(&diags);

    QudsTokenList tokens;
    bool ok = quds_lex(&src, &arena, &diags, &tokens);

    QudsProgram prog;
    memset(&prog, 0, sizeof(prog));
    if (ok) {
        ok = quds_parse(&tokens, &arena, &diags, &prog);
    }
    if (ok) {
        ok = quds_sema_check(&prog, &arena, &diags);
    }

    if (diags.count > 0) {
        quds_diag_print(&diags, &src, stderr);
    }
    if (!ok || quds_diag_has_errors(&diags)) {
        quds_token_list_free(&tokens);
        quds_diag_free(&diags);
        quds_arena_free(&arena);
        quds_source_free(&src);
        return 1;
    }

    if (opts->command == CMD_CHECK) {
        quds_token_list_free(&tokens);
        quds_diag_free(&diags);
        quds_arena_free(&arena);
        quds_source_free(&src);
        return 0;
    }

    QudsBuf c_out;
    quds_buf_init(&c_out);
    QudsCodegenOptions cg_opts;
    cg_opts.emit_line_directives = opts->emit_line_directives;
    quds_codegen_c(&prog, &src, cg_opts, &c_out);

    int exit_code = 0;
    if (opts->command == CMD_EMIT_C) {
        if (opts->output_path) {
            if (!write_text_file(opts->output_path, c_out.data, c_out.len)) {
                fprintf(stderr, "quds: failed to write '%s'\n", opts->output_path);
                exit_code = 1;
            }
        } else {
            fwrite(c_out.data, 1, c_out.len, stdout);
        }
    } else {
        char rt_buf[512];
        const char *rt_dir = resolve_runtime_dir(opts, rt_buf, sizeof(rt_buf));
        const char *cc = opts->cc_path ? opts->cc_path : (getenv("CC") ? getenv("CC") : "cc");

        pid_t pid = getpid();
        char c_path[512];
        char bin_path[512];
        if (opts->command == CMD_BUILD && opts->output_path) {
            snprintf(bin_path, sizeof(bin_path), "%s", opts->output_path);
            snprintf(c_path, sizeof(c_path), "%s.gen.c", opts->output_path);
        } else if (opts->command == CMD_BUILD) {
            snprintf(bin_path, sizeof(bin_path), "a.out");
            snprintf(c_path, sizeof(c_path), "a.out.gen.c");
        } else {
            snprintf(bin_path, sizeof(bin_path), "/tmp/quds_run_%ld.bin", (long)pid);
            snprintf(c_path, sizeof(c_path), "/tmp/quds_run_%ld.gen.c", (long)pid);
        }

        if (!write_text_file(c_path, c_out.data, c_out.len)) {
            fprintf(stderr, "quds: failed to write generated C file '%s'\n", c_path);
            exit_code = 1;
        } else {
            const char *opt_flags = opts->release ? "-O3 -DNDEBUG" :
                                    opts->debug ? "-g -O0" : "-O2";
            const char *san_flags = opts->sanitize ? "-fsanitize=address,undefined -fno-omit-frame-pointer" : "";
            QudsBuf cmd;
            quds_buf_init(&cmd);
            quds_buf_appendf(&cmd,
                             "%s -std=c11 -Wall -Wextra -Werror %s %s -I'%s' '%s' '%s/quds_rt.c' -o '%s'",
                             cc, opt_flags, san_flags, rt_dir, c_path, rt_dir, bin_path);
            exit_code = run_shell_exit_code(cmd.data);
            quds_buf_free(&cmd);
            if (!opts->keep_c) {
                remove(c_path);
            }
            if (exit_code == 0 && opts->command == CMD_RUN) {
                QudsBuf run_cmd;
                quds_buf_init(&run_cmd);
                quds_buf_appendf(&run_cmd, "'%s'", bin_path);
                exit_code = run_shell_exit_code(run_cmd.data);
                quds_buf_free(&run_cmd);
                remove(bin_path);
            }
        }
    }

    quds_buf_free(&c_out);
    quds_token_list_free(&tokens);
    quds_diag_free(&diags);
    quds_arena_free(&arena);
    quds_source_free(&src);
    return exit_code;
}
