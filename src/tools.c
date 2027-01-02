#include "tools.h"

#include "arena.h"
#include "ast.h"
#include "diag.h"
#include "lexer.h"
#include "module.h"
#include "parser.h"
#include "source.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool ends_with_cstr(const char *s, const char *suf) {
    if (!s || !suf) return false;
    size_t sl = strlen(s), sufl = strlen(suf);
    return sl >= sufl && strcmp(s + sl - sufl, suf) == 0;
}

/* =========================================================================
 * quds fmt — Deterministic Indentation & Whitespace Formatter
 * ========================================================================= */
int quds_fmt_run(const char *path, bool write_in_place) {
    if (ends_with_cstr(path, ".spec")) {
        return quds_spec_fmt_file(path, write_in_place);
    }

    QudsSource src;
    if (!quds_source_from_file(&src, path)) {
        fprintf(stderr, "quds fmt: failed to read '%s'\n", path);
        return 1;
    }

    QudsBuf out;
    quds_buf_init(&out);

    uint32_t raw_stack[256];
    int stack_top = 0;
    raw_stack[0] = 0;
    bool prev_blank = true;

    for (uint32_t ln = 1; ln <= src.line_count; ln++) {
        QudsStrView lv = quds_source_line(&src, ln);
        size_t len = lv.len;
        while (len > 0 && (lv.data[len - 1] == '\r' || lv.data[len - 1] == '\n' ||
                           lv.data[len - 1] == ' ' || lv.data[len - 1] == '\t')) {
            len--;
        }
        size_t i = 0;
        uint32_t raw_indent = 0;
        while (i < len && (lv.data[i] == ' ' || lv.data[i] == '\t')) {
            raw_indent += (lv.data[i] == '\t') ? 2 : 1;
            i++;
        }
        if (i >= len) {
            if (!prev_blank) {
                quds_buf_push_char(&out, '\n');
                prev_blank = true;
            }
            continue;
        }
        prev_blank = false;

        if (raw_indent > raw_stack[stack_top]) {
            if (stack_top + 1 < 255) raw_stack[++stack_top] = raw_indent;
        } else {
            while (stack_top > 0 && raw_indent < raw_stack[stack_top]) stack_top--;
        }

        for (int k = 0; k < stack_top * 2; k++) quds_buf_push_char(&out, ' ');

        bool in_str = false;
        for (size_t j = i; j < len; j++) {
            char c = lv.data[j];
            if (c == '"' && (j == i || lv.data[j - 1] != '\\')) in_str = !in_str;
            if (!in_str && c == '#') {
                quds_buf_append_n(&out, lv.data + j, len - j);
                break;
            }
            if (!in_str && c == ',' && j + 1 < len && lv.data[j + 1] != ' ') {
                quds_buf_push_char(&out, ',');
                quds_buf_push_char(&out, ' ');
                continue;
            }
            quds_buf_push_char(&out, c);
        }
        quds_buf_push_char(&out, '\n');
    }

    while (out.len >= 2 && out.data[out.len - 1] == '\n' && out.data[out.len - 2] == '\n') {
        out.len--;
        out.data[out.len] = '\0';
    }

    int rc = 0;
    if (write_in_place) {
        FILE *fp = fopen(path, "wb");
        if (!fp) {
            fprintf(stderr, "quds fmt: failed to write '%s'\n", path);
            rc = 1;
        } else {
            fwrite(out.data, 1, out.len, fp);
            fclose(fp);
        }
    } else {
        fwrite(out.data, 1, out.len, stdout);
    }

    quds_buf_free(&out);
    quds_source_free(&src);
    return rc;
}

bool quds_toml_read(const char *manifest_path, char *entry_out, size_t entry_cap,
                    char *name_out, size_t name_cap) {
    QudsManifest m;
    if (!quds_manifest_load(manifest_path, &m)) return false;
    const char *src_entry = m.entry[0] ? m.entry : m.lib;
    if (entry_out && entry_cap > 0) snprintf(entry_out, entry_cap, "%s", src_entry);
    if (name_out && name_cap > 0) snprintf(name_out, name_cap, "%s", m.name);
    return src_entry[0] != '\0';
}

/* =========================================================================
 * `quds init` — Standard Project & Library Scaffolding (`quds.spec`)
 * ========================================================================= */
static bool write_str_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    fwrite(content, 1, strlen(content), fp);
    fclose(fp);
    return true;
}

static void sanitize_init_name(const char *raw, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; raw && raw[i] && o + 1 < cap; i++) {
        char c = (char)tolower((unsigned char)raw[i]);
        if ((c >= 'a' && c <= 'z') || (o > 0 && c >= '0' && c <= '9') || c == '_') {
            out[o++] = c;
        } else if (c == '-') {
            if (o > 0) out[o++] = '_';
        }
    }
    out[o] = '\0';
    if (o == 0 || !(out[0] >= 'a' && out[0] <= 'z')) {
        snprintf(out, cap, "quds_app");
    }
}

int quds_init_run(const char *dir_or_name, bool is_lib) {
    const char *dir = (dir_or_name && dir_or_name[0]) ? dir_or_name : ".";
    const char *raw_name = "quds_app";
    if (strcmp(dir, ".") != 0) {
        mkdir(dir, 0755);
        const char *slash = strrchr(dir, '/');
        raw_name = slash ? slash + 1 : dir;
    }
    char proj_name[128];
    sanitize_init_name(raw_name, proj_name, sizeof(proj_name));

    char src_dir[512], tests_dir[512], native_dir[512];
    char spec_path[512], gitignore_path[512], code_path[512], test_path[512];
    snprintf(src_dir, sizeof(src_dir), "%s/src", dir);
    snprintf(tests_dir, sizeof(tests_dir), "%s/tests", dir);
    snprintf(native_dir, sizeof(native_dir), "%s/native", dir);
    snprintf(spec_path, sizeof(spec_path), "%s/quds.spec", dir);
    snprintf(gitignore_path, sizeof(gitignore_path), "%s/.gitignore", dir);
    snprintf(code_path, sizeof(code_path), "%s/src/%s", dir, is_lib ? "lib.quds" : "main.quds");
    snprintf(test_path, sizeof(test_path), "%s/tests/basic_test.quds", dir);

    mkdir(src_dir, 0755);
    mkdir(tests_dir, 0755);
    mkdir(native_dir, 0755);

    char spec_buf[1024];
    snprintf(spec_buf, sizeof(spec_buf),
             "package:\n"
             "  name: %s\n"
             "  version: 0.1.0\n"
             "  %s: src/%s\n"
             "\n"
             "# build:\n"
             "#   opt: release\n"
             "#   cycle_check: true\n"
             "#   links: m\n"
             "#   include_dirs: native\n"
             "#   c_sources:\n"
             "#     - native/glue.c\n"
             "\n"
             "# dependencies:\n"
             "#   mylib:\n"
             "#     path: ../mylib\n",
             proj_name,
             is_lib ? "lib" : "entry",
             is_lib ? "lib.quds" : "main.quds");

    if (!write_str_file(spec_path, spec_buf)) {
        fprintf(stderr, "quds init: failed to write '%s'\n", spec_path);
        return 1;
    }

    write_str_file(gitignore_path,
                   "build/\n"
                   ".quds_cache/\n"
                   "*.o\n"
                   "*.out\n"
                   "*.gen.c\n");

    if (is_lib) {
        write_str_file(code_path,
                       "greet(name: String) -> String:\n"
                       "  return \"Hello, {name}!\"\n");
        write_str_file(test_path,
                       "use std/testing\n"
                       "use lib\n\n"
                       "@test\n"
                       "test_greet():\n"
                       "  assert_eq_str(greet(\"Quds\"), \"Hello, Quds!\", \"greet\")\n");
    } else {
        write_str_file(code_path,
                       "main():\n"
                       "  print \"Hello from Quds project!\"\n");
        write_str_file(test_path,
                       "use std/testing\n\n"
                       "@test\n"
                       "test_addition():\n"
                       "  assert_eq_int(2 + 2, 4, \"2+2\")\n");
    }

    printf("Initialized Quds %s '%s' in %s\n", is_lib ? "library" : "project", proj_name, dir);
    return 0;
}

/* =========================================================================
 * quds test — Native Test Discovery & Runner
 * ========================================================================= */

static int run_single_test_file(const char *file_path, const QudsDriverOptions *base_opts,
                                int *passed_out, int *failed_out) {
    QudsSource src;
    if (!quds_source_from_file(&src, file_path)) {
        fprintf(stderr, "quds test: failed to read '%s'\n", file_path);
        (*failed_out)++;
        return 1;
    }
    QudsArena arena;
    quds_arena_init(&arena, 32768);
    QudsDiagList diags;
    quds_diag_init(&diags);
    QudsTokenList toks;
    bool ok = quds_lex(&src, &arena, &diags, &toks);
    QudsProgram prog;
    memset(&prog, 0, sizeof(prog));
    if (ok) ok = quds_parse(&toks, &arena, &diags, &prog);

    if (!ok || quds_diag_has_errors(&diags)) {
        quds_diag_print(&diags, &src, stderr);
        (*failed_out)++;
        quds_token_list_free(&toks);
        quds_diag_free(&diags);
        quds_arena_free(&arena);
        quds_source_free(&src);
        return 1;
    }

    QudsBuf runner;
    quds_buf_init(&runner);
    size_t test_count = 0;
    quds_buf_append_n(&runner, src.text, src.length);
    quds_buf_append(&runner, "\n\nmain():\n");
    for (size_t i = 0; i < prog.func_count; i++) {
        const QudsFuncDecl *fn = prog.funcs[i];
        if (fn->param_count == 0 && fn->name.len > 5 && memcmp(fn->name.data, "test_", 5) == 0) {
            quds_buf_appendf(&runner, "  %.*s()\n", (int)fn->name.len, fn->name.data);
            quds_buf_appendf(&runner, "  print \"  [TEST PASS] %.*s\"\n", (int)fn->name.len, fn->name.data);
            test_count++;
        }
    }

    int rc = 0;
    if (test_count == 0) {
        bool has_main = false;
        for (size_t i = 0; i < prog.func_count; i++) {
            if (quds_sv_eq_cstr(prog.funcs[i]->name, "main")) has_main = true;
        }
        if (has_main) {
            QudsDriverOptions opts = *base_opts;
            opts.command = CMD_RUN;
            opts.input_path = file_path;
            opts.leak_check = true;
            rc = quds_driver_run(&opts);
            if (rc == 0) (*passed_out)++;
            else (*failed_out)++;
        }
    } else {
        char tmp_path[512];
        /* Place the runner next to the test file so imports and package-root
         * asset paths resolve exactly as they do for the test itself. */
        const char *slash = strrchr(file_path, '/');
        int dir_len = slash ? (int)(slash - file_path) : 0;
        if (slash) {
            snprintf(tmp_path, sizeof(tmp_path), "%.*s/.quds_test_runner_%ld.quds",
                     dir_len, file_path, (long)getpid());
        } else {
            snprintf(tmp_path, sizeof(tmp_path), ".quds_test_runner_%ld.quds", (long)getpid());
        }
        if (!write_str_file(tmp_path, runner.data)) {
            (*failed_out)++;
            rc = 1;
        } else {
            printf("Running %zu tests in %s:\n", test_count, file_path);
            QudsDriverOptions opts = *base_opts;
            opts.command = CMD_RUN;
            opts.input_path = tmp_path;
            opts.leak_check = true;
            rc = quds_driver_run(&opts);
            remove(tmp_path);
            if (rc == 0) *passed_out += (int)test_count;
            else *failed_out += (int)test_count;
        }
    }

    quds_buf_free(&runner);
    quds_token_list_free(&toks);
    quds_diag_free(&diags);
    quds_arena_free(&arena);
    quds_source_free(&src);
    return rc;
}

int quds_test_run(const char *target_path, const QudsDriverOptions *base_opts) {
    const char *path = (target_path && target_path[0]) ? target_path : "tests";
    struct stat st;
    if (stat(path, &st) != 0) {
        fprintf(stderr, "quds test: path '%s' not found\n", path);
        return 1;
    }

    int passed = 0, failed = 0;
    if (S_ISREG(st.st_mode)) {
        run_single_test_file(path, base_opts, &passed, &failed);
    } else if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        if (!dir) {
            fprintf(stderr, "quds test: failed to open directory '%s'\n", path);
            return 1;
        }
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ends_with_cstr(ent->d_name, ".quds")) {
                char full[1024];
                snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);
                run_single_test_file(full, base_opts, &passed, &failed);
            }
        }
        closedir(dir);
    }

    printf("Quds Test Summary: %d passed, %d failed\n", passed, failed);
    return (failed == 0 && passed > 0) ? 0 : 1;
}
