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

/* =========================================================================
 * quds fmt — Deterministic Indentation & Whitespace Formatter
 * ========================================================================= */
int quds_fmt_run(const char *path, bool write_in_place) {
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

/* =========================================================================
 * quds.toml Manifest Parser ([package], [build], [dependencies])
 * ========================================================================= */
static size_t skip_ws(const char *s, size_t len, size_t i) {
    while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
    return i;
}

static bool parse_quoted_str(const char *s, size_t len, size_t *pos, char *out, size_t cap) {
    size_t i = skip_ws(s, len, *pos);
    if (i >= len || s[i] != '"') return false;
    i++;
    size_t start = i;
    while (i < len && s[i] != '"') i++;
    if (i >= len) return false;
    size_t vlen = i - start;
    if (vlen >= cap) vlen = cap - 1;
    memcpy(out, s + start, vlen);
    out[vlen] = '\0';
    *pos = i + 1;
    return true;
}

static void parse_string_array(const char *s, size_t len, size_t pos,
                               char *arr_base, size_t stride, size_t max_items, size_t *count) {
    size_t i = skip_ws(s, len, pos);
    if (i >= len || s[i] != '[') return;
    i++;
    while (i < len) {
        i = skip_ws(s, len, i);
        if (i >= len || s[i] == ']') break;
        char item[256];
        if (parse_quoted_str(s, len, &i, item, sizeof(item))) {
            if (*count < max_items) {
                char *dst = arr_base + (*count) * stride;
                size_t n = strlen(item);
                if (n >= stride) n = stride - 1;
                memcpy(dst, item, n);
                dst[n] = '\0';
                (*count)++;
            }
        } else {
            break;
        }
        i = skip_ws(s, len, i);
        if (i < len && s[i] == ',') i++;
    }
}

bool quds_manifest_load(const char *toml_path, QudsManifest *out) {
    memset(out, 0, sizeof(*out));
    out->cycle_check = true;

    QudsSource src;
    if (!quds_source_from_file(&src, toml_path)) return false;

    enum {
        SEC_NONE = 0,
        SEC_PACKAGE,
        SEC_BUILD,
        SEC_DEPS,
        SEC_TARGET_LINUX,
        SEC_TARGET_WINDOWS,
        SEC_TARGET_MACOS,
        SEC_TARGET_ANDROID,
        SEC_TARGET_WASM,
        SEC_TARGET_LINUX_DEPS,
        SEC_TARGET_WINDOWS_DEPS,
        SEC_TARGET_MACOS_DEPS,
        SEC_TARGET_ANDROID_DEPS,
        SEC_TARGET_WASM_DEPS
    } sec = SEC_NONE;

    for (uint32_t ln = 1; ln <= src.line_count; ln++) {
        QudsStrView lv = quds_source_line(&src, ln);
        /* Strip trailing comments outside quotes */
        size_t len = lv.len;
        bool in_q = false;
        for (size_t k = 0; k < lv.len; k++) {
            if (lv.data[k] == '"') in_q = !in_q;
            else if (!in_q && lv.data[k] == '#') { len = k; break; }
        }
        size_t i = skip_ws(lv.data, len, 0);
        if (i >= len) continue;

        /* Section header: [package], [build], [dependencies], [target.<os>], [target.<os>.dependencies] */
        if (lv.data[i] == '[') {
            i++;
            size_t sstart = i;
            while (i < len && lv.data[i] != ']') i++;
            QudsStrView sname = quds_sv_from_parts(lv.data + sstart, i - sstart);
            if (quds_sv_eq_cstr(sname, "package")) sec = SEC_PACKAGE;
            else if (quds_sv_eq_cstr(sname, "build")) sec = SEC_BUILD;
            else if (quds_sv_eq_cstr(sname, "dependencies")) sec = SEC_DEPS;
            else if (quds_sv_eq_cstr(sname, "target.linux")) sec = SEC_TARGET_LINUX;
            else if (quds_sv_eq_cstr(sname, "target.windows")) sec = SEC_TARGET_WINDOWS;
            else if (quds_sv_eq_cstr(sname, "target.macos")) sec = SEC_TARGET_MACOS;
            else if (quds_sv_eq_cstr(sname, "target.android")) sec = SEC_TARGET_ANDROID;
            else if (quds_sv_eq_cstr(sname, "target.wasm")) sec = SEC_TARGET_WASM;
            else if (quds_sv_eq_cstr(sname, "target.linux.dependencies")) sec = SEC_TARGET_LINUX_DEPS;
            else if (quds_sv_eq_cstr(sname, "target.windows.dependencies")) sec = SEC_TARGET_WINDOWS_DEPS;
            else if (quds_sv_eq_cstr(sname, "target.macos.dependencies")) sec = SEC_TARGET_MACOS_DEPS;
            else if (quds_sv_eq_cstr(sname, "target.android.dependencies")) sec = SEC_TARGET_ANDROID_DEPS;
            else if (quds_sv_eq_cstr(sname, "target.wasm.dependencies")) sec = SEC_TARGET_WASM_DEPS;
            else sec = SEC_NONE;
            continue;
        }

        /* Key = Value */
        size_t kstart = i;
        while (i < len && (isalnum((unsigned char)lv.data[i]) || lv.data[i] == '_' || lv.data[i] == '-')) i++;
        size_t klen = i - kstart;
        if (klen == 0) continue;
        QudsStrView key = quds_sv_from_parts(lv.data + kstart, klen);

        i = skip_ws(lv.data, len, i);
        if (i >= len || lv.data[i] != '=') continue;
        i = skip_ws(lv.data, len, i + 1);

        if (sec == SEC_PACKAGE || sec == SEC_NONE) {
            if (quds_sv_eq_cstr(key, "name")) parse_quoted_str(lv.data, len, &i, out->name, sizeof(out->name));
            else if (quds_sv_eq_cstr(key, "version")) parse_quoted_str(lv.data, len, &i, out->version, sizeof(out->version));
            else if (quds_sv_eq_cstr(key, "entry")) parse_quoted_str(lv.data, len, &i, out->entry, sizeof(out->entry));
            else if (quds_sv_eq_cstr(key, "lib")) parse_quoted_str(lv.data, len, &i, out->lib, sizeof(out->lib));
        } else if (sec == SEC_BUILD) {
            if (quds_sv_eq_cstr(key, "cc")) parse_quoted_str(lv.data, len, &i, out->cc, sizeof(out->cc));
            else if (quds_sv_eq_cstr(key, "opt")) parse_quoted_str(lv.data, len, &i, out->opt, sizeof(out->opt));
            else if (quds_sv_eq_cstr(key, "cycle_check")) {
                if (i + 5 <= len && memcmp(lv.data + i, "false", 5) == 0) {
                    out->has_cycle_check = true;
                    out->cycle_check = false;
                } else if (i + 4 <= len && memcmp(lv.data + i, "true", 4) == 0) {
                    out->has_cycle_check = true;
                    out->cycle_check = true;
                }
            } else if (quds_sv_eq_cstr(key, "freestanding")) {
                if (i + 5 <= len && memcmp(lv.data + i, "false", 5) == 0) {
                    out->has_freestanding = true;
                    out->freestanding = false;
                } else if (i + 4 <= len && memcmp(lv.data + i, "true", 4) == 0) {
                    out->has_freestanding = true;
                    out->freestanding = true;
                }
            } else if (quds_sv_eq_cstr(key, "shared")) {
                if (i + 5 <= len && memcmp(lv.data + i, "false", 5) == 0) {
                    out->has_shared = true;
                    out->shared = false;
                } else if (i + 4 <= len && memcmp(lv.data + i, "true", 4) == 0) {
                    out->has_shared = true;
                    out->shared = true;
                }
            } else if (quds_sv_eq_cstr(key, "linker_script")) {
                parse_quoted_str(lv.data, len, &i, out->linker_script, sizeof(out->linker_script));
            } else if (quds_sv_eq_cstr(key, "links")) {
                parse_string_array(lv.data, len, i, &out->links[0][0], sizeof(out->links[0]), 16, &out->link_count);
            } else if (quds_sv_eq_cstr(key, "include_dirs")) {
                parse_string_array(lv.data, len, i, &out->include_dirs[0][0], sizeof(out->include_dirs[0]), 16, &out->include_dir_count);
            } else if (quds_sv_eq_cstr(key, "c_sources")) {
                parse_string_array(lv.data, len, i, &out->c_sources[0][0], sizeof(out->c_sources[0]), 16, &out->c_source_count);
            } else if (quds_sv_eq_cstr(key, "asm_sources")) {
                parse_string_array(lv.data, len, i, &out->asm_sources[0][0], sizeof(out->asm_sources[0]), 16, &out->asm_source_count);
            } else if (quds_sv_eq_cstr(key, "cflags")) {
                parse_string_array(lv.data, len, i, &out->cflags[0][0], sizeof(out->cflags[0]), 16, &out->cflag_count);
            } else if (quds_sv_eq_cstr(key, "ldflags")) {
                parse_string_array(lv.data, len, i, &out->ldflags[0][0], sizeof(out->ldflags[0]), 16, &out->ldflag_count);
            }
        } else if (sec == SEC_TARGET_LINUX || sec == SEC_TARGET_WINDOWS ||
                   sec == SEC_TARGET_MACOS || sec == SEC_TARGET_ANDROID ||
                   sec == SEC_TARGET_WASM) {
            QudsTargetConfig *tc = (sec == SEC_TARGET_LINUX) ? &out->target_linux :
                                   (sec == SEC_TARGET_WINDOWS) ? &out->target_windows :
                                   (sec == SEC_TARGET_MACOS) ? &out->target_macos :
                                   (sec == SEC_TARGET_ANDROID) ? &out->target_android :
                                   &out->target_wasm;
            if (quds_sv_eq_cstr(key, "cc")) parse_quoted_str(lv.data, len, &i, tc->cc, sizeof(tc->cc));
            else if (quds_sv_eq_cstr(key, "links"))
                parse_string_array(lv.data, len, i, &tc->links[0][0], sizeof(tc->links[0]), 16, &tc->link_count);
            else if (quds_sv_eq_cstr(key, "include_dirs"))
                parse_string_array(lv.data, len, i, &tc->include_dirs[0][0], sizeof(tc->include_dirs[0]), 16, &tc->include_dir_count);
            else if (quds_sv_eq_cstr(key, "c_sources"))
                parse_string_array(lv.data, len, i, &tc->c_sources[0][0], sizeof(tc->c_sources[0]), 16, &tc->c_source_count);
            else if (quds_sv_eq_cstr(key, "asm_sources"))
                parse_string_array(lv.data, len, i, &tc->asm_sources[0][0], sizeof(tc->asm_sources[0]), 16, &tc->asm_source_count);
            else if (quds_sv_eq_cstr(key, "cflags"))
                parse_string_array(lv.data, len, i, &tc->cflags[0][0], sizeof(tc->cflags[0]), 16, &tc->cflag_count);
            else if (quds_sv_eq_cstr(key, "ldflags"))
                parse_string_array(lv.data, len, i, &tc->ldflags[0][0], sizeof(tc->ldflags[0]), 16, &tc->ldflag_count);
        } else if (sec == SEC_DEPS || sec == SEC_TARGET_LINUX_DEPS ||
                   sec == SEC_TARGET_WINDOWS_DEPS || sec == SEC_TARGET_MACOS_DEPS ||
                   sec == SEC_TARGET_ANDROID_DEPS || sec == SEC_TARGET_WASM_DEPS) {
            QudsManifestDep *dep_arr = out->deps;
            size_t *dep_cnt = &out->dep_count;
            size_t dep_cap = 32;
            if (sec == SEC_TARGET_LINUX_DEPS) {
                dep_arr = out->target_linux.deps;
                dep_cnt = &out->target_linux.dep_count;
                dep_cap = 16;
            } else if (sec == SEC_TARGET_WINDOWS_DEPS) {
                dep_arr = out->target_windows.deps;
                dep_cnt = &out->target_windows.dep_count;
                dep_cap = 16;
            } else if (sec == SEC_TARGET_MACOS_DEPS) {
                dep_arr = out->target_macos.deps;
                dep_cnt = &out->target_macos.dep_count;
                dep_cap = 16;
            } else if (sec == SEC_TARGET_ANDROID_DEPS) {
                dep_arr = out->target_android.deps;
                dep_cnt = &out->target_android.dep_count;
                dep_cap = 16;
            } else if (sec == SEC_TARGET_WASM_DEPS) {
                dep_arr = out->target_wasm.deps;
                dep_cnt = &out->target_wasm.dep_count;
                dep_cap = 16;
            }
            if (*dep_cnt < dep_cap) {
                char dep_path[512] = {0};
                if (i < len && lv.data[i] == '"') {
                    parse_quoted_str(lv.data, len, &i, dep_path, sizeof(dep_path));
                } else if (i < len && lv.data[i] == '{') {
                    /* Inline table: { path = "../foo" } */
                    const char *pp = strstr(lv.data + i, "path");
                    if (pp && (size_t)(pp - lv.data) < len) {
                        size_t pi = (size_t)(pp - lv.data) + 4;
                        pi = skip_ws(lv.data, len, pi);
                        if (pi < len && lv.data[pi] == '=') {
                            pi++;
                            parse_quoted_str(lv.data, len, &pi, dep_path, sizeof(dep_path));
                        }
                    }
                }
                if (dep_path[0]) {
                    QudsManifestDep *d = &dep_arr[(*dep_cnt)++];
                    size_t dn = key.len < sizeof(d->name) - 1 ? key.len : sizeof(d->name) - 1;
                    memcpy(d->name, key.data, dn);
                    d->name[dn] = '\0';
                    snprintf(d->path, sizeof(d->path), "%s", dep_path);
                }
            }
        }
    }

    quds_source_free(&src);
    return true;
}

bool quds_toml_read(const char *toml_path, char *entry_out, size_t entry_cap,
                    char *name_out, size_t name_cap) {
    QudsManifest m;
    if (!quds_manifest_load(toml_path, &m)) return false;
    const char *src_entry = m.entry[0] ? m.entry : m.lib;
    if (entry_out && entry_cap > 0) snprintf(entry_out, entry_cap, "%s", src_entry);
    if (name_out && name_cap > 0) snprintf(name_out, name_cap, "%s", m.name);
    return src_entry[0] != '\0';
}

/* =========================================================================
 * `quds init` — Standard Project & Library Scaffolding
 * ========================================================================= */
static bool write_str_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    fwrite(content, 1, strlen(content), fp);
    fclose(fp);
    return true;
}

int quds_init_run(const char *dir_or_name, bool is_lib) {
    const char *dir = (dir_or_name && dir_or_name[0]) ? dir_or_name : ".";
    const char *proj_name = "quds_app";
    if (strcmp(dir, ".") != 0) {
        mkdir(dir, 0755);
        const char *slash = strrchr(dir, '/');
        proj_name = slash ? slash + 1 : dir;
    }
    char src_dir[512], tests_dir[512], native_dir[512];
    char toml_path[512], gitignore_path[512], code_path[512], test_path[512];
    snprintf(src_dir, sizeof(src_dir), "%s/src", dir);
    snprintf(tests_dir, sizeof(tests_dir), "%s/tests", dir);
    snprintf(native_dir, sizeof(native_dir), "%s/native", dir);
    snprintf(toml_path, sizeof(toml_path), "%s/quds.toml", dir);
    snprintf(gitignore_path, sizeof(gitignore_path), "%s/.gitignore", dir);
    snprintf(code_path, sizeof(code_path), "%s/src/%s", dir, is_lib ? "lib.quds" : "main.quds");
    snprintf(test_path, sizeof(test_path), "%s/tests/basic_test.quds", dir);

    mkdir(src_dir, 0755);
    mkdir(tests_dir, 0755);
    mkdir(native_dir, 0755);

    char toml_buf[1024];
    snprintf(toml_buf, sizeof(toml_buf),
             "[package]\n"
             "name = \"%s\"\n"
             "version = \"0.1.0\"\n"
             "%s = \"src/%s\"\n"
             "\n"
             "[build]\n"
             "# cc = \"clang\"\n"
             "# opt = \"release\"\n"
             "# cycle_check = true\n"
             "# links = [\"m\"]\n"
             "# include_dirs = [\"native\"]\n"
             "# c_sources = [\"native/glue.c\"]\n"
             "\n"
             "[dependencies]\n"
             "# mylib = { path = \"../mylib\" }\n",
             proj_name,
             is_lib ? "lib" : "entry",
             is_lib ? "lib.quds" : "main.quds");

    if (!write_str_file(toml_path, toml_buf)) {
        fprintf(stderr, "quds init: failed to write '%s'\n", toml_path);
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
static bool ends_with_cstr(const char *s, const char *suf) {
    size_t sl = strlen(s), sufl = strlen(suf);
    return sl >= sufl && strcmp(s + sl - sufl, suf) == 0;
}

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
