#include "driver.h"

#include "arena.h"
#include "ast.h"
#include "bindgen.h"
#include "codegen_c.h"
#include "diag.h"
#include "lexer.h"
#include "lsp.h"
#include "manifest.h"
#include "module.h"
#include "parser.h"
#include "sema.h"
#include "source.h"
#include "tools.h"

#include <ctype.h>
#include <dirent.h>
#include <stdint.h>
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
    if (!fp) return false;
    size_t written = len > 0 ? fwrite(data, 1, len, fp) : 0;
    fclose(fp);
    return written == len;
}

static uint64_t fnv1a_update(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t fnv1a_str(uint64_t h, const char *s) {
    if (!s) return h;
    return fnv1a_update(h, s, strlen(s));
}

static bool fnv1a_file(uint64_t *h, const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    unsigned char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        *h = fnv1a_update(*h, buf, n);
    }
    fclose(fp);
    return true;
}

static const char *resolve_runtime_dir(const QudsDriverOptions *opts, char *buf, size_t buf_size) {
    if (opts->runtime_dir && file_exists(opts->runtime_dir)) return opts->runtime_dir;
    const char *env_home = quds_home_dir();
    if (env_home) {
        snprintf(buf, buf_size, "%s/runtime", env_home);
        char hdr[1024];
        snprintf(hdr, sizeof(hdr), "%s/quds_rt.h", buf);
        if (file_exists(hdr)) return buf;
    }
    if (file_exists("runtime/quds_rt.h")) return "runtime";
    if (file_exists("../runtime/quds_rt.h")) return "../runtime";
    return "runtime";
}

static int run_shell_exit_code(const char *cmd) {
    int status = system(cmd);
    if (status == -1) return 1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
}

static bool ensure_dir(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) return S_ISDIR(st.st_mode);
    return mkdir(path, 0755) == 0;
}

static bool c_uses_math(const QudsBuf *c_out) {
    return c_out->data && strstr(c_out->data, "#include <math.h>") != NULL;
}

static bool probe_ndk_clang(const char *ndk_root, const char *host_tag, const char *wrapper,
                            char *buf, size_t buf_size) {
    if (!ndk_root || !ndk_root[0]) return false;
    snprintf(buf, buf_size, "%s/toolchains/llvm/prebuilt/%s/bin/%s", ndk_root, host_tag, wrapper);
    return file_exists(buf);
}

static bool probe_sdk_ndk_dir(const char *sdk_root, const char *host_tag, const char *wrapper,
                              char *buf, size_t buf_size) {
    if (!sdk_root || !sdk_root[0]) return false;
    char ndk_parent[512];
    snprintf(ndk_parent, sizeof(ndk_parent), "%s/ndk", sdk_root);
    DIR *dp = opendir(ndk_parent);
    if (!dp) return false;
    char best_ver[256] = {0};
    char candidate[1024];
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        int n = snprintf(candidate, sizeof(candidate), "%s/%s/toolchains/llvm/prebuilt/%s/bin/%s",
                         ndk_parent, de->d_name, host_tag, wrapper);
        if (n > 0 && (size_t)n < sizeof(candidate) && file_exists(candidate)) {
            if (!best_ver[0] || strcmp(de->d_name, best_ver) > 0) {
                snprintf(best_ver, sizeof(best_ver), "%.255s", de->d_name);
            }
        }
    }
    closedir(dp);
    if (best_ver[0]) {
        int n = snprintf(buf, buf_size, "%s/%s/toolchains/llvm/prebuilt/%s/bin/%s",
                         ndk_parent, best_ver, host_tag, wrapper);
        return n > 0 && (size_t)n < buf_size;
    }
    return false;
}

static const char *resolve_android_ndk_cc(const char *triple, char *buf, size_t buf_size) {
    const char *arch_prefix = "aarch64-linux-android";
    if (triple) {
        if (strstr(triple, "x86_64")) arch_prefix = "x86_64-linux-android";
        else if (strstr(triple, "armv7") || strstr(triple, "armeabi")) arch_prefix = "armv7a-linux-androideabi";
        else if (strstr(triple, "i686") || (strstr(triple, "x86") && !strstr(triple, "x86_64"))) arch_prefix = "i686-linux-android";
    }
    int api_level = 24;
    if (triple) {
        const char *p = strstr(triple, "androideabi");
        if (p) p += 11;
        else {
            p = strstr(triple, "android");
            if (p) p += 7;
        }
        if (p && isdigit((unsigned char)*p)) {
            int parsed = atoi(p);
            if (parsed >= 21 && parsed <= 99) api_level = parsed;
        }
    }
    char wrapper[128];
    snprintf(wrapper, sizeof(wrapper), "%s%d-clang", arch_prefix, api_level);

#if defined(__APPLE__)
    const char *host_tag = "darwin-x86_64";
#else
    const char *host_tag = "linux-x86_64";
#endif

    if (probe_ndk_clang(getenv("ANDROID_NDK_HOME"), host_tag, wrapper, buf, buf_size)) return buf;
    if (probe_ndk_clang(getenv("ANDROID_NDK_ROOT"), host_tag, wrapper, buf, buf_size)) return buf;
    if (probe_ndk_clang(getenv("NDK_HOME"), host_tag, wrapper, buf, buf_size)) return buf;
    if (probe_sdk_ndk_dir(getenv("ANDROID_HOME"), host_tag, wrapper, buf, buf_size)) return buf;
    if (probe_sdk_ndk_dir(getenv("ANDROID_SDK_ROOT"), host_tag, wrapper, buf, buf_size)) return buf;
    if (probe_sdk_ndk_dir("/opt/android-sdk", host_tag, wrapper, buf, buf_size)) return buf;

    snprintf(buf, buf_size, "%s", wrapper);
    return buf;
}

static int driver_active_os(const char *triple) {
    if (triple && triple[0]) {
        if (strstr(triple, "wasm")) return 4;
        if (strstr(triple, "android")) return 3;
        if (strstr(triple, "windows") || strstr(triple, "mingw") ||
            strstr(triple, "win64") || strstr(triple, "win32")) return 1;
        if (strstr(triple, "macos") || strstr(triple, "darwin") || strstr(triple, "apple")) return 2;
        if (strstr(triple, "linux")) return 0;
    }
#if defined(_WIN32)
    return 1;
#elif defined(__APPLE__)
    return 2;
#elif defined(__ANDROID__)
    return 3;
#elif defined(__wasm__)
    return 4;
#else
    return 0;
#endif
}

static void driver_add_opt_unique(const char **arr, size_t *cnt, size_t cap, const char *val) {
    if (!val || !val[0]) return;
    for (size_t i = 0; i < *cnt; i++) {
        if (strcmp(arr[i], val) == 0) return;
    }
    if (*cnt < cap) arr[(*cnt)++] = val;
}

static const char *driver_join_arena(QudsArena *arena, const char *base, const char *rel) {
    if (!rel || !rel[0]) return "";
    if (!base || !base[0] || rel[0] == '/') return quds_arena_strdup(arena, rel, strlen(rel));
    char buf[1536];
    snprintf(buf, sizeof(buf), "%s/%s", base, rel);
    return quds_arena_strdup(arena, buf, strlen(buf));
}

static const QudsTargetConfig *driver_pick_target_cfg(const QudsManifest *m, int active_os) {
    if (!m) return NULL;
    if (active_os == 1) return &m->target_windows;
    if (active_os == 2) return &m->target_macos;
    if (active_os == 3) return &m->target_android;
    if (active_os == 4) return &m->target_wasm;
    return &m->target_linux;
}

static void driver_merge_pkg_flags(QudsDriverOptions *eff, const char *pkg_dir,
                                   const QudsManifest *m, int active_os, QudsArena *arena) {
    for (size_t j = 0; j < m->link_count; j++) {
        driver_add_opt_unique(eff->link_libs, &eff->link_lib_count, 32,
                              quds_arena_strdup(arena, m->links[j], strlen(m->links[j])));
    }
    for (size_t j = 0; j < m->include_dir_count; j++) {
        driver_add_opt_unique(eff->include_dirs, &eff->include_dir_count, 32,
                              driver_join_arena(arena, pkg_dir, m->include_dirs[j]));
    }
    for (size_t j = 0; j < m->c_source_count; j++) {
        driver_add_opt_unique(eff->c_sources, &eff->c_source_count, 32,
                              driver_join_arena(arena, pkg_dir, m->c_sources[j]));
    }
    for (size_t j = 0; j < m->asm_source_count; j++) {
        driver_add_opt_unique(eff->asm_sources, &eff->asm_source_count, 32,
                              driver_join_arena(arena, pkg_dir, m->asm_sources[j]));
    }
    for (size_t j = 0; j < m->cflag_count; j++) {
        driver_add_opt_unique(eff->extra_cflags, &eff->extra_cflag_count, 32,
                              quds_arena_strdup(arena, m->cflags[j], strlen(m->cflags[j])));
    }
    for (size_t j = 0; j < m->ldflag_count; j++) {
        driver_add_opt_unique(eff->extra_ldflags, &eff->extra_ldflag_count, 32,
                              quds_arena_strdup(arena, m->ldflags[j], strlen(m->ldflags[j])));
    }
    const QudsTargetConfig *tc = driver_pick_target_cfg(m, active_os);
    if (tc && tc->present) {
        for (size_t j = 0; j < tc->link_count; j++) {
            driver_add_opt_unique(eff->link_libs, &eff->link_lib_count, 32,
                                  quds_arena_strdup(arena, tc->links[j], strlen(tc->links[j])));
        }
        for (size_t j = 0; j < tc->include_dir_count; j++) {
            driver_add_opt_unique(eff->include_dirs, &eff->include_dir_count, 32,
                                  driver_join_arena(arena, pkg_dir, tc->include_dirs[j]));
        }
        for (size_t j = 0; j < tc->c_source_count; j++) {
            driver_add_opt_unique(eff->c_sources, &eff->c_source_count, 32,
                                  driver_join_arena(arena, pkg_dir, tc->c_sources[j]));
        }
        for (size_t j = 0; j < tc->asm_source_count; j++) {
            driver_add_opt_unique(eff->asm_sources, &eff->asm_source_count, 32,
                                  driver_join_arena(arena, pkg_dir, tc->asm_sources[j]));
        }
        for (size_t j = 0; j < tc->cflag_count; j++) {
            driver_add_opt_unique(eff->extra_cflags, &eff->extra_cflag_count, 32,
                                  quds_arena_strdup(arena, tc->cflags[j], strlen(tc->cflags[j])));
        }
        for (size_t j = 0; j < tc->ldflag_count; j++) {
            driver_add_opt_unique(eff->extra_ldflags, &eff->extra_ldflag_count, 32,
                                  quds_arena_strdup(arena, tc->ldflags[j], strlen(tc->ldflags[j])));
        }
    }
}

/* Tree-shake native build flags: inherit links/c_sources/flags ONLY from reachable loaded packages. */
static void collect_reachable_pkg_flags(const QudsProgram *prog, int active_os,
                                        QudsDriverOptions *eff, QudsArena *arena) {
    char seen[64][512];
    size_t seen_count = 0;
    for (size_t i = 0; i < prog->module_count; i++) {
        QudsStrView mp = prog->modules[i].path;
        if (!mp.data || mp.len == 0 || mp.data[0] == '<') continue;
        char mpath[1024];
        size_t mlen = mp.len < sizeof(mpath) - 1 ? mp.len : sizeof(mpath) - 1;
        memcpy(mpath, mp.data, mlen);
        mpath[mlen] = '\0';
        char pkg_root[512];
        if (!quds_package_root_of(mpath, pkg_root, sizeof(pkg_root))) continue;
        bool dup = false;
        for (size_t s = 0; s < seen_count; s++) {
            if (strcmp(seen[s], pkg_root) == 0) { dup = true; break; }
        }
        if (dup) continue;
        if (seen_count < 64) {
            snprintf(seen[seen_count++], sizeof(seen[0]), "%s", pkg_root);
        }
        QudsManifest pm;
        memset(&pm, 0, sizeof(pm));
        if (quds_manifest_load_dir(pkg_root, &pm, NULL, false)) {
            driver_merge_pkg_flags(eff, pkg_root, &pm, active_os, arena);
        }
    }
}

int quds_driver_run(const QudsDriverOptions *opts) {
    if (opts->command == CMD_BINDGEN) {
        return quds_bindgen_run(opts->input_path, opts->bindgen_include, opts->output_path);
    }
    if (opts->command == CMD_FMT) {
        return quds_fmt_run(opts->input_path, opts->fmt_write);
    }
    if (opts->command == CMD_LSP) {
        return quds_lsp_run();
    }
    if (opts->command == CMD_INIT) {
        return quds_init_run(opts->input_path, opts->init_lib);
    }
    if (opts->command == CMD_MIGRATE) {
        return quds_migrate_run(opts->input_path, opts->migrate_rm);
    }
    if (opts->command == CMD_ADD) {
        return quds_add_run(opts->input_path, opts->add_path, opts->add_git,
                            opts->add_tag, opts->add_branch, opts->add_rev,
                            opts->add_subdir, opts->add_package, opts->add_target);
    }
    if (opts->command == CMD_UPDATE) {
        return quds_update_run(opts->input_path, opts->offline, driver_active_os(opts->target_triple));
    }
    if (opts->command == CMD_TEST) {
        return quds_test_run(opts->input_path, opts);
    }

    QudsSource src;
    if (!quds_source_from_file(&src, opts->input_path)) {
        fprintf(stderr, "quds: failed to read input file '%s'\n", opts->input_path);
        return 1;
    }

    QudsArena arena;
    quds_arena_init(&arena, 65536);

    QudsDiagList diags;
    quds_diag_init(&diags);

    int active_os = driver_active_os(opts->target_triple);
    QudsDriverOptions eff_opts = *opts;

    QudsTokenList tokens;
    bool ok = quds_lex(&src, &arena, &diags, &tokens);

    QudsProgram prog;
    memset(&prog, 0, sizeof(prog));
    if (ok) ok = quds_parse(&tokens, &arena, &diags, &prog);
    if (ok) ok = quds_load_modules_target(&prog, opts->input_path, opts->deps, opts->dep_count, active_os, &arena, &diags);
    if (ok) {
        collect_reachable_pkg_flags(&prog, active_os, &eff_opts, &arena);
        opts = &eff_opts;
    }
    quds_sema_set_target(opts->target_triple, opts->freestanding, opts->debug, opts->release);
    if (ok) ok = quds_sema_check(&prog, &arena, &diags);

    if (diags.count > 0) quds_diag_print(&diags, &src, stderr);
    if (!ok || quds_diag_has_errors(&diags)) {
        quds_token_list_free(&tokens);
        quds_diag_free(&diags);
        quds_arena_free(&arena);
        quds_source_free(&src);
        return 1;
    }

    if (opts->memory_report) {
        quds_sema_print_memory_report(&prog, stdout);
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
    if (opts->target_triple) {
        quds_buf_appendf(&c_out, "/* Target triple: %s */\n", opts->target_triple);
    }
    QudsCodegenOptions cg_opts;
    cg_opts.emit_line_directives = opts->emit_line_directives;
    cg_opts.leak_check = (opts->leak_check || opts->sanitize) && !opts->freestanding;
    cg_opts.profile = opts->profile && !opts->freestanding;
    cg_opts.cycle_check_off = opts->cycle_check_off;
    cg_opts.freestanding = opts->freestanding;
    cg_opts.no_main = opts->no_main || opts->emit_obj || opts->shared_lib;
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
        bool is_wasm_target = (opts->target_triple && strstr(opts->target_triple, "wasm") != NULL);
        bool is_android_target = (!is_wasm_target && opts->target_triple && strstr(opts->target_triple, "android") != NULL);
        bool is_win_target = false;
        if (opts->target_triple && !is_android_target && !is_wasm_target) {
            if (strstr(opts->target_triple, "windows") || strstr(opts->target_triple, "mingw") ||
                strstr(opts->target_triple, "win64") || strstr(opts->target_triple, "win32")) {
                is_win_target = true;
            }
        }
        char ndk_cc_buf[768];
        const char *cc = opts->cc_path ? opts->cc_path :
                         (is_wasm_target ? "clang" :
                         (is_android_target ? resolve_android_ndk_cc(opts->target_triple, ndk_cc_buf, sizeof(ndk_cc_buf)) :
                         (is_win_target ? "x86_64-w64-mingw32-gcc" :
                         (getenv("CC") ? getenv("CC") : "cc"))));
        bool cc_is_clang = (strstr(cc, "clang") != NULL);
        bool cc_has_android_triple = (is_android_target && strstr(cc, "android") != NULL);

        pid_t pid = getpid();
        char c_path[512];
        char bin_path[512];
        if (opts->command == CMD_BUILD && opts->output_path) {
            size_t olen = strlen(opts->output_path);
            bool has_exe = (olen >= 4 && strcmp(opts->output_path + olen - 4, ".exe") == 0);
            if (is_win_target && !opts->emit_obj && !opts->shared_lib && !has_exe) {
                snprintf(bin_path, sizeof(bin_path), "%s.exe", opts->output_path);
            } else {
                snprintf(bin_path, sizeof(bin_path), "%s", opts->output_path);
            }
            snprintf(c_path, sizeof(c_path), "%s.gen.c", opts->output_path);
        } else if (opts->command == CMD_BUILD && opts->emit_obj) {
            snprintf(bin_path, sizeof(bin_path), "a.o");
            snprintf(c_path, sizeof(c_path), "a.o.gen.c");
        } else if (opts->command == CMD_BUILD && is_wasm_target) {
            snprintf(bin_path, sizeof(bin_path), "a.wasm");
            snprintf(c_path, sizeof(c_path), "a.wasm.gen.c");
        } else if (opts->command == CMD_BUILD && opts->shared_lib) {
            snprintf(bin_path, sizeof(bin_path), is_win_target ? "a.dll" : "liba.so");
            snprintf(c_path, sizeof(c_path), "liba.so.gen.c");
        } else if (opts->command == CMD_BUILD) {
            snprintf(bin_path, sizeof(bin_path), is_win_target ? "a.exe" : "a.out");
            snprintf(c_path, sizeof(c_path), "a.out.gen.c");
        } else {
            snprintf(bin_path, sizeof(bin_path), "/tmp/quds_run_%ld.bin", (long)pid);
            snprintf(c_path, sizeof(c_path), "/tmp/quds_run_%ld.gen.c", (long)pid);
        }

        const char *opt_flags = opts->opt_size ? "-Os -fno-math-errno -DNDEBUG" :
                                opts->release ? "-O3 -fno-math-errno -DNDEBUG" :
                                opts->debug ? "-g -O0" : "-O2";
        const char *san_flags = (opts->sanitize && !opts->freestanding && !is_win_target && !is_android_target && !is_wasm_target) ?
                                "-fsanitize=address,undefined -fno-omit-frame-pointer" : "";
        QudsBuf mode_cf_buf;
        quds_buf_init(&mode_cf_buf);
        if (is_wasm_target) {
            quds_buf_append(&mode_cf_buf, "-ffreestanding -fno-builtin -ffunction-sections -fdata-sections -DQUDS_FREESTANDING -DQUDS_WASM");
        } else if (opts->freestanding) {
            quds_buf_append(&mode_cf_buf, "-ffreestanding -fno-builtin -ffunction-sections -fdata-sections -DQUDS_FREESTANDING");
        } else if (is_win_target || is_android_target) {
            quds_buf_append(&mode_cf_buf, "-ffunction-sections -fdata-sections");
        } else {
            quds_buf_append(&mode_cf_buf, "-pthread -ffunction-sections -fdata-sections");
        }
        if (opts->shared_lib && !is_win_target && !is_wasm_target) {
            quds_buf_append(&mode_cf_buf, " -fPIC");
        }
        const char *mode_cflags = mode_cf_buf.data ? mode_cf_buf.data : "";

        QudsBuf target_flag;
        quds_buf_init(&target_flag);
        if (is_wasm_target && cc_is_clang) {
            const char *wt = (strcmp(opts->target_triple, "wasm") == 0 || strcmp(opts->target_triple, "wasm32") == 0)
                                 ? "wasm32-unknown-unknown"
                                 : opts->target_triple;
            quds_buf_appendf(&target_flag, "-target '%s'", wt);
        } else if (opts->target_triple && cc_is_clang && !cc_has_android_triple) {
            quds_buf_appendf(&target_flag, "-target '%s'", opts->target_triple);
        }

        QudsBuf extra_cf;
        quds_buf_init(&extra_cf);
        for (size_t i = 0; i < opts->extra_cflag_count; i++) {
            quds_buf_appendf(&extra_cf, " %s", opts->extra_cflags[i]);
        }

        QudsBuf inc_flags;
        quds_buf_init(&inc_flags);
        for (size_t i = 0; i < opts->include_dir_count; i++) {
            quds_buf_appendf(&inc_flags, " -I'%s'", opts->include_dirs[i]);
        }

        QudsBuf link_flags;
        quds_buf_init(&link_flags);
        if (is_wasm_target) {
            quds_buf_append(&link_flags, " -nostdlib -Wl,--no-entry -Wl,--gc-sections -Wl,--allow-undefined -Wl,--export-memory");
            if ((opts->release || opts->opt_size) && !opts->debug) {
                quds_buf_append(&link_flags, " -Wl,--strip-all");
            }
        } else {
            if (opts->shared_lib) {
                quds_buf_append(&link_flags, " -shared");
            }
            if (opts->freestanding) {
                quds_buf_append(&link_flags, " -ffreestanding -nostdlib");
            } else if (!is_win_target && !is_android_target) {
                quds_buf_append(&link_flags, " -pthread");
            }
            if (is_android_target && opts->shared_lib) {
                quds_buf_append(&link_flags, " -Wl,-z,max-page-size=16384");
            }
#if defined(__APPLE__)
            if (!opts->freestanding) quds_buf_append(&link_flags, " -Wl,-dead_strip");
            if ((opts->release || opts->opt_size) && !opts->debug && !opts->sanitize && !opts->freestanding) {
                quds_buf_append(&link_flags, " -Wl,-x");
            }
#else
            if (!opts->sanitize) {
                quds_buf_append(&link_flags, " -Wl,--gc-sections");
                if (!is_win_target) {
                    quds_buf_append(&link_flags, " -Wl,--as-needed");
                }
            }
            if ((opts->release || opts->opt_size) && !opts->debug && !opts->sanitize && !opts->freestanding) {
                quds_buf_append(&link_flags, " -s");
            }
#endif
        }
        if (opts->linker_script && opts->linker_script[0]) {
            quds_buf_appendf(&link_flags, " -T '%s'", opts->linker_script);
        }
        for (size_t i = 0; i < opts->extra_ldflag_count; i++) {
            quds_buf_appendf(&link_flags, " %s", opts->extra_ldflags[i]);
        }
        bool has_m = false;
        for (size_t i = 0; i < opts->link_lib_count; i++) {
            if (strcmp(opts->link_libs[i], "m") == 0) has_m = true;
            if (!is_wasm_target) {
                quds_buf_appendf(&link_flags, " -l%s", opts->link_libs[i]);
            }
        }
        if (!opts->freestanding && !is_wasm_target && !has_m && c_uses_math(&c_out)) {
            quds_buf_append(&link_flags, " -lm");
        }

        if (opts->command == CMD_BUILD && opts->emit_obj) {
            if (!write_text_file(c_path, c_out.data, c_out.len)) {
                fprintf(stderr, "quds: failed to write generated C file '%s'\n", c_path);
                exit_code = 1;
            } else {
                QudsBuf cmd;
                quds_buf_init(&cmd);
                quds_buf_appendf(&cmd,
                                 "%s -std=c11 %s -Wall -Wextra -Werror %s %s %s%s -I'%s'%s -c '%s' -o '%s'",
                                 cc, mode_cflags, opt_flags, san_flags,
                                 target_flag.data ? target_flag.data : "",
                                 extra_cf.data ? extra_cf.data : "",
                                 rt_dir, inc_flags.data ? inc_flags.data : "",
                                 c_path, bin_path);
                exit_code = run_shell_exit_code(cmd.data);
                quds_buf_free(&cmd);
                if (!opts->keep_c) remove(c_path);
            }
        } else {
            bool use_cache = !opts->no_cache && ensure_dir(".quds_cache");
            if (use_cache) {
                char rt_h_path[640], rt_c_path[640];
                snprintf(rt_h_path, sizeof(rt_h_path), "%s/quds_rt.h", rt_dir);
                snprintf(rt_c_path, sizeof(rt_c_path), "%s/quds_rt.c", rt_dir);

                uint64_t base_h = 14695981039346656037ULL;
                base_h = fnv1a_str(base_h, cc);
                base_h = fnv1a_str(base_h, mode_cflags);
                base_h = fnv1a_str(base_h, opt_flags);
                base_h = fnv1a_str(base_h, san_flags);
                base_h = fnv1a_str(base_h, opts->shared_lib ? "shared" : "bin");
                if (opts->target_triple) base_h = fnv1a_str(base_h, opts->target_triple);
                if (extra_cf.data) base_h = fnv1a_str(base_h, extra_cf.data);
                if (inc_flags.data) base_h = fnv1a_str(base_h, inc_flags.data);
                fnv1a_file(&base_h, rt_h_path);

                uint64_t rt_h = base_h;
                fnv1a_file(&rt_h, rt_c_path);

                uint64_t mod_h = base_h;
                mod_h = fnv1a_update(mod_h, c_out.data, c_out.len);

                char rt_obj[128], mod_obj[128];
                snprintf(rt_obj, sizeof(rt_obj), ".quds_cache/rt_%016llx.o", (unsigned long long)rt_h);
                snprintf(mod_obj, sizeof(mod_obj), ".quds_cache/mod_%016llx.o", (unsigned long long)mod_h);

                if (!file_exists(rt_obj)) {
                    QudsBuf cmd;
                    quds_buf_init(&cmd);
                    quds_buf_appendf(&cmd,
                                     "%s -std=c11 %s -Wall -Wextra -Werror %s %s %s%s -I'%s' -c '%s' -o '%s'",
                                     cc, mode_cflags, opt_flags, san_flags,
                                     target_flag.data ? target_flag.data : "",
                                     extra_cf.data ? extra_cf.data : "",
                                     rt_dir, rt_c_path, rt_obj);
                    exit_code = run_shell_exit_code(cmd.data);
                    quds_buf_free(&cmd);
                }

                if (exit_code == 0 && (opts->keep_c || !file_exists(mod_obj))) {
                    if (!write_text_file(c_path, c_out.data, c_out.len)) {
                        fprintf(stderr, "quds: failed to write generated C file '%s'\n", c_path);
                        exit_code = 1;
                    } else if (!file_exists(mod_obj)) {
                        QudsBuf cmd;
                        quds_buf_init(&cmd);
                        quds_buf_appendf(&cmd,
                                         "%s -std=c11 %s -Wall -Wextra -Werror %s %s %s%s -I'%s'%s -c '%s' -o '%s'",
                                         cc, mode_cflags, opt_flags, san_flags,
                                         target_flag.data ? target_flag.data : "",
                                         extra_cf.data ? extra_cf.data : "",
                                         rt_dir, inc_flags.data ? inc_flags.data : "", c_path, mod_obj);
                        exit_code = run_shell_exit_code(cmd.data);
                        quds_buf_free(&cmd);
                    }
                    if (!opts->keep_c) remove(c_path);
                }

                QudsBuf extra_objs;
                quds_buf_init(&extra_objs);
                for (size_t i = 0; i < opts->c_source_count && exit_code == 0; i++) {
                    uint64_t ch = base_h;
                    ch = fnv1a_str(ch, opts->c_sources[i]);
                    if (!fnv1a_file(&ch, opts->c_sources[i])) {
                        fprintf(stderr, "quds: failed to read C source '%s'\n", opts->c_sources[i]);
                        exit_code = 1;
                        break;
                    }
                    char c_obj[128];
                    snprintf(c_obj, sizeof(c_obj), ".quds_cache/csrc_%016llx.o", (unsigned long long)ch);
                    if (!file_exists(c_obj)) {
                        QudsBuf cmd;
                        quds_buf_init(&cmd);
                        quds_buf_appendf(&cmd,
                                         "%s -std=c11 %s %s %s %s%s -I'%s'%s -c '%s' -o '%s'",
                                         cc, mode_cflags, opt_flags, san_flags,
                                         target_flag.data ? target_flag.data : "",
                                         extra_cf.data ? extra_cf.data : "",
                                         rt_dir, inc_flags.data ? inc_flags.data : "",
                                         opts->c_sources[i], c_obj);
                        exit_code = run_shell_exit_code(cmd.data);
                        quds_buf_free(&cmd);
                    }
                    quds_buf_appendf(&extra_objs, " '%s'", c_obj);
                }
                for (size_t i = 0; i < opts->asm_source_count && exit_code == 0; i++) {
                    uint64_t ah = base_h;
                    ah = fnv1a_str(ah, opts->asm_sources[i]);
                    if (!fnv1a_file(&ah, opts->asm_sources[i])) {
                        fprintf(stderr, "quds: failed to read assembly source '%s'\n", opts->asm_sources[i]);
                        exit_code = 1;
                        break;
                    }
                    char a_obj[128];
                    snprintf(a_obj, sizeof(a_obj), ".quds_cache/asm_%016llx.o", (unsigned long long)ah);
                    if (!file_exists(a_obj)) {
                        QudsBuf cmd;
                        quds_buf_init(&cmd);
                        quds_buf_appendf(&cmd,
                                         "%s %s %s %s%s -I'%s'%s -c '%s' -o '%s'",
                                         cc, mode_cflags, opt_flags,
                                         target_flag.data ? target_flag.data : "",
                                         extra_cf.data ? extra_cf.data : "",
                                         rt_dir, inc_flags.data ? inc_flags.data : "",
                                         opts->asm_sources[i], a_obj);
                        exit_code = run_shell_exit_code(cmd.data);
                        quds_buf_free(&cmd);
                    }
                    quds_buf_appendf(&extra_objs, " '%s'", a_obj);
                }

                if (exit_code == 0) {
                    QudsBuf cmd;
                    quds_buf_init(&cmd);
                    quds_buf_appendf(&cmd,
                                     "%s %s %s %s%s '%s' '%s'%s -o '%s'%s",
                                     cc, opt_flags, san_flags,
                                     target_flag.data ? target_flag.data : "",
                                     extra_cf.data ? extra_cf.data : "",
                                     mod_obj, rt_obj,
                                     extra_objs.data ? extra_objs.data : "",
                                     bin_path,
                                     link_flags.data ? link_flags.data : "");
                    exit_code = run_shell_exit_code(cmd.data);
                    quds_buf_free(&cmd);
                }
                quds_buf_free(&extra_objs);
            } else {
                if (!write_text_file(c_path, c_out.data, c_out.len)) {
                    fprintf(stderr, "quds: failed to write generated C file '%s'\n", c_path);
                    exit_code = 1;
                } else {
                    QudsBuf extra_srcs;
                    quds_buf_init(&extra_srcs);
                    for (size_t i = 0; i < opts->c_source_count; i++) {
                        quds_buf_appendf(&extra_srcs, " '%s'", opts->c_sources[i]);
                    }
                    for (size_t i = 0; i < opts->asm_source_count; i++) {
                        quds_buf_appendf(&extra_srcs, " '%s'", opts->asm_sources[i]);
                    }
                    const char *werr = (opts->c_source_count == 0 && opts->asm_source_count == 0) ? " -Werror" : "";
                    QudsBuf cmd;
                    quds_buf_init(&cmd);
                    quds_buf_appendf(&cmd,
                                     "%s -std=c11 %s -Wall -Wextra%s %s %s %s%s -I'%s'%s '%s' '%s/quds_rt.c'%s -o '%s'%s",
                                     cc, mode_cflags, werr, opt_flags, san_flags,
                                     target_flag.data ? target_flag.data : "",
                                     extra_cf.data ? extra_cf.data : "",
                                     rt_dir, inc_flags.data ? inc_flags.data : "",
                                     c_path, rt_dir,
                                     extra_srcs.data ? extra_srcs.data : "",
                                     bin_path,
                                     link_flags.data ? link_flags.data : "");
                    exit_code = run_shell_exit_code(cmd.data);
                    quds_buf_free(&cmd);
                    quds_buf_free(&extra_srcs);
                    if (!opts->keep_c) remove(c_path);
                }
            }
        }

        quds_buf_free(&mode_cf_buf);
        quds_buf_free(&extra_cf);
        quds_buf_free(&inc_flags);
        quds_buf_free(&target_flag);
        quds_buf_free(&link_flags);

        if (exit_code == 0 && opts->command == CMD_RUN) {
            QudsBuf run_cmd;
            quds_buf_init(&run_cmd);
            quds_buf_appendf(&run_cmd, "'%s'", bin_path);
            exit_code = run_shell_exit_code(run_cmd.data);
            quds_buf_free(&run_cmd);
            remove(bin_path);
        }
    }

    quds_buf_free(&c_out);
    quds_token_list_free(&tokens);
    quds_diag_free(&diags);
    quds_arena_free(&arena);
    quds_source_free(&src);
    return exit_code;
}
