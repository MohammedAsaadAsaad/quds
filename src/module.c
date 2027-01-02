#define _XOPEN_SOURCE 700
#include "module.h"

#include "lexer.h"
#include "manifest.h"
#include "parser.h"
#include "source.h"
#include "tools.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool path_exists(const char *p) {
    struct stat st;
    return p && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static void get_dirname(const char *path, char *out, size_t cap) {
    const char *slash = strrchr(path, '/');
    if (!slash) {
        snprintf(out, cap, ".");
        return;
    }
    size_t len = (size_t)(slash - path);
    if (len == 0) {
        snprintf(out, cap, "/");
        return;
    }
    if (len >= cap) len = cap - 1;
    memcpy(out, path, len);
    out[len] = '\0';
}

static bool has_quds_ext(const char *p) {
    size_t n = strlen(p);
    return n >= 5 && strcmp(p + n - 5, ".quds") == 0;
}

static bool dir_exists(const char *p) {
    struct stat st;
    return p && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

bool quds_canonical_path(const char *path, char *out, size_t cap) {
    char abs[4096];
    if (!path || !path[0] || !out || cap == 0 || !realpath(path, abs)) return false;
    snprintf(out, cap, "%s", abs);
    return true;
}

bool quds_package_root_of(const char *file_path, char *out, size_t cap) {
    if (!file_path || !file_path[0] || !out || cap == 0) return false;
    char abs[4096];
    if (!realpath(file_path, abs)) return false;
    char dir[4096];
    get_dirname(abs, dir, sizeof(dir));
    for (int guard = 0; guard < 64; guard++) {
        char mpath[4200];
        if (quds_manifest_find_in_dir(dir, mpath, sizeof(mpath), NULL)) {
            snprintf(out, cap, "%s", dir);
            return true;
        }
        if (strcmp(dir, "/") == 0 || dir[0] == '\0') break;
        char parent[4096];
        get_dirname(dir, parent, sizeof(parent));
        if (strcmp(parent, dir) == 0) break;
        snprintf(dir, sizeof(dir), "%s", parent);
    }
    return false;
}

const char *quds_home_dir(void) {
    static char home[4096];
    static int state = 0; /* 0 = unknown, 1 = found, 2 = none */
    if (state == 1) return home;
    if (state == 2) return NULL;
    const char *env = getenv("QUDS_HOME");
    if (env && env[0]) {
        snprintf(home, sizeof(home), "%s", env);
        state = 1;
        return home;
    }
#if defined(__linux__)
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char bin_dir[4096], root[4096], probe[4200];
        get_dirname(exe, bin_dir, sizeof(bin_dir));
        get_dirname(bin_dir, root, sizeof(root));
        const char *cands[2] = { root, bin_dir };
        for (int i = 0; i < 2; i++) {
            snprintf(probe, sizeof(probe), "%s/std", cands[i]);
            if (dir_exists(probe)) {
                snprintf(home, sizeof(home), "%s", cands[i]);
                state = 1;
                return home;
            }
        }
    }
#endif
    state = 2;
    return NULL;
}

typedef struct ModResolveInfo {
    bool legacy_cwd;     /* resolved only through a deprecated current-directory fallback */
    int dep_index;       /* index of the dependency this path was resolved through, or -1 */
    bool dep_deep;       /* `use dep/sub` (not the dependency root) */
    char dep_root_file[1536];
} ModResolveInfo;

static bool dep_root_file(const QudsDepSpec *dep, char *out, size_t cap) {
    QudsManifest dm;
    if (quds_manifest_load_dir(dep->path, &dm, NULL, false)) {
        const char *target = dm.lib[0] ? dm.lib : dm.entry;
        if (target[0]) {
            snprintf(out, cap, "%s/%s", dep->path, target);
            if (path_exists(out)) return true;
        }
    }
    snprintf(out, cap, "%s/src/lib.quds", dep->path);
    if (path_exists(out)) return true;
    snprintf(out, cap, "%s/src/%s.quds", dep->path, dep->name);
    if (path_exists(out)) return true;
    snprintf(out, cap, "%s/%s.quds", dep->path, dep->name);
    if (path_exists(out)) return true;
    return false;
}

static const QudsTargetConfig *pick_mod_target_cfg(const QudsManifest *m, int active_os) {
    if (!m) return NULL;
    if (active_os == 1) return &m->target_windows;
    if (active_os == 2) return &m->target_macos;
    if (active_os == 3) return &m->target_android;
    if (active_os == 4) return &m->target_wasm;
    return &m->target_linux;
}

static bool resolve_dep_export(const QudsDepSpec *dep, const char *sub, int active_os,
                               char *out, size_t cap) {
    QudsManifest dm;
    memset(&dm, 0, sizeof(dm));
    if (!quds_manifest_load_dir(dep->path, &dm, NULL, false)) return false;

    const char *exp_rel = NULL;
    const QudsTargetConfig *tc = pick_mod_target_cfg(&dm, active_os);
    if (tc) {
        for (size_t i = 0; i < tc->export_count; i++) {
            if (strcmp(tc->exports[i].name, sub) == 0) {
                exp_rel = tc->exports[i].path;
                break;
            }
        }
    }
    if (!exp_rel) {
        for (size_t i = 0; i < dm.export_count; i++) {
            if (strcmp(dm.exports[i].name, sub) == 0) {
                exp_rel = dm.exports[i].path;
                break;
            }
        }
    }
    if (!exp_rel || !exp_rel[0]) return false;

    char joined[1536];
    snprintf(joined, sizeof(joined), "%s/%s", dep->path, exp_rel);
    /* Direct .quds file export */
    if (has_quds_ext(joined) && path_exists(joined)) {
        snprintf(out, cap, "%s", joined);
        return true;
    }
    /* Sub-package directory export (e.g. packages/buraq_m3) */
    QudsDepSpec sub_dep;
    sub_dep.name = sub;
    sub_dep.path = joined;
    if (dep_root_file(&sub_dep, out, cap)) return true;

    snprintf(out, cap, "%s.quds", joined);
    return path_exists(out);
}

static bool resolve_module_path(const char *importer_path, QudsStrView mod_path,
                                const QudsDepSpec *deps, size_t dep_count,
                                int active_os,
                                char *out, size_t cap, ModResolveInfo *info) {
    ModResolveInfo scratch;
    if (!info) info = &scratch;
    info->legacy_cwd = false;
    info->dep_index = -1;
    info->dep_deep = false;
    info->dep_root_file[0] = '\0';

    char raw[512];
    size_t rlen = mod_path.len < sizeof(raw) - 1 ? mod_path.len : sizeof(raw) - 1;
    memcpy(raw, mod_path.data, rlen);
    raw[rlen] = '\0';

    const char *ext = has_quds_ext(raw) ? "" : ".quds";
    char dir[512];
    get_dirname(importer_path, dir, sizeof(dir));

    /* 1. Named dependencies declared in quds.spec dependencies: */
    for (size_t i = 0; i < dep_count; i++) {
        if (!deps[i].name || !deps[i].path) continue;
        size_t dlen = strlen(deps[i].name);
        if (strcmp(raw, deps[i].name) == 0) {
            if (dep_root_file(&deps[i], out, cap)) {
                info->dep_index = (int)i;
                snprintf(info->dep_root_file, sizeof(info->dep_root_file), "%s", out);
                return true;
            }
        } else if (strncmp(raw, deps[i].name, dlen) == 0 && raw[dlen] == '/') {
            const char *sub = raw + dlen + 1;
            /* 1a. Explicit SDK subpath export declared in dep's quds.spec `exports:` */
            if (resolve_dep_export(&deps[i], sub, active_os, out, cap)) {
                info->dep_index = (int)i;
                info->dep_deep = false;
                return true;
            }
            /* 1b. Sub-file lookup (subject to strict root re-export check) */
            bool found = false;
            snprintf(out, cap, "%s/src/%s%s", deps[i].path, sub, ext);
            found = path_exists(out);
            if (!found) {
                snprintf(out, cap, "%s/%s%s", deps[i].path, sub, ext);
                found = path_exists(out);
            }
            if (found) {
                info->dep_index = (int)i;
                info->dep_deep = true;
                char tmp[1536];
                if (dep_root_file(&deps[i], tmp, sizeof(tmp))) {
                    snprintf(info->dep_root_file, sizeof(info->dep_root_file), "%s", tmp);
                }
                return true;
            }
        }
    }

    /* 2. Relative to importer's directory */
    snprintf(out, cap, "%s/%s%s", dir, raw, ext);
    if (path_exists(out)) return true;

    /* 3. Relative to the importer's sibling src/ directory (e.g., tests/ importing src/lib.quds) */
    snprintf(out, cap, "%s/../src/%s%s", dir, raw, ext);
    if (path_exists(out)) return true;

    /* 4. Compiler home ($QUDS_HOME, else the directory above the `quds` executable) */
    const char *qhome = quds_home_dir();
    if (qhome) {
        static const char *const tiers[4] = { "", "std/", "core/", "alloc/" };
        for (int t = 0; t < 4; t++) {
            snprintf(out, cap, "%s/%s%s%s", qhome, tiers[t], raw, ext);
            if (path_exists(out)) return true;
        }
    }

    /* 5. DEPRECATED: current working directory fallbacks (removed in the next release) */
    {
        static const char *const legacy[5] = { "src/", "", "std/", "core/", "alloc/" };
        for (int t = 0; t < 5; t++) {
            snprintf(out, cap, "%s%s%s", legacy[t], raw, ext);
            if (path_exists(out)) {
                info->legacy_cwd = true;
                return true;
            }
        }
    }

    return false;
}

/* Strict package privacy: `use dep/sub` from outside the package is allowed only when the
 * dependency's root file re-exports that module with `public use sub`. */
static bool pkg_root_exports(const char *root_file, const char *target_file, QudsArena *arena) {
    char target_canon[4096];
    if (!realpath(target_file, target_canon)) return false;
    char root_canon[4096];
    if (realpath(root_file, root_canon) && strcmp(root_canon, target_canon) == 0) return true;

    QudsSource src;
    if (!quds_source_from_file(&src, root_file)) return false;
    bool exported = false;
    QudsDiagList scratch;
    quds_diag_init(&scratch);
    QudsTokenList toks;
    QudsProgram rp;
    memset(&rp, 0, sizeof(rp));
    if (quds_lex(&src, arena, &scratch, &toks)) {
        if (quds_parse(&toks, arena, &scratch, &rp)) {
            for (size_t i = 0; i < rp.use_count && !exported; i++) {
                if (!rp.uses[i].is_pub) continue;
                char cand[1536], canon[4096];
                if (resolve_module_path(root_file, rp.uses[i].path, NULL, 0, 0, cand, sizeof(cand), NULL) &&
                    realpath(cand, canon) && strcmp(canon, target_canon) == 0) {
                    exported = true;
                }
            }
        }
        quds_token_list_free(&toks);
    }
    quds_diag_free(&scratch);
    quds_source_free(&src);
    return exported;
}

typedef struct LoadedSet {
    char **paths;
    uint32_t *mod_ids;
    size_t count;
    size_t cap;
} LoadedSet;

static void canonicalize_path(const char *path, char *out, size_t cap) {
    if (!out || cap == 0) return;
    char resolved[4096];
    const char *src = (path && realpath(path, resolved)) ? resolved : (path ? path : "");
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(out, src, n);
    out[n] = '\0';
}

static int loaded_find(const LoadedSet *set, const char *path) {
    char canon[1536];
    canonicalize_path(path, canon, sizeof(canon));
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->paths[i], canon) == 0) return (int)set->mod_ids[i];
    }
    return -1;
}

static uint32_t loaded_add(LoadedSet *set, const char *path) {
    char canon[1536];
    canonicalize_path(path, canon, sizeof(canon));
    if (set->count >= set->cap) {
        size_t nc = set->cap ? set->cap * 2 : 16;
        set->paths = (char **)realloc(set->paths, sizeof(char *) * nc);
        set->mod_ids = (uint32_t *)realloc(set->mod_ids, sizeof(uint32_t) * nc);
        set->cap = nc;
    }
    size_t n = strlen(canon);
    char *copy = (char *)malloc(n + 1);
    memcpy(copy, canon, n + 1);
    uint32_t id = (uint32_t)set->count;
    set->paths[set->count] = copy;
    set->mod_ids[set->count] = id;
    set->count++;
    return id;
}

static void loaded_free(LoadedSet *set) {
    for (size_t i = 0; i < set->count; i++) free(set->paths[i]);
    free(set->paths);
    free(set->mod_ids);
}

static bool prog_has_pub_decls(const QudsProgram *p) {
    for (size_t i = 0; i < p->func_count; i++) if (p->funcs[i]->is_pub) return true;
    for (size_t i = 0; i < p->vclass_count; i++) if (p->vclasses[i]->is_pub) return true;
    for (size_t i = 0; i < p->class_count; i++) if (p->classes[i]->is_pub) return true;
    for (size_t i = 0; i < p->iface_count; i++) if (p->interfaces[i]->is_pub) return true;
    for (size_t i = 0; i < p->sealed_count; i++) if (p->sealeds[i]->is_pub) return true;
    for (size_t i = 0; i < p->type_alias_count; i++) if (p->type_aliases[i]->is_pub) return true;
    for (size_t i = 0; i < p->const_count; i++) if (p->consts[i]->is_pub) return true;
    for (size_t i = 0; i < p->top_when_count; i++) {
        if (p->top_whens[i]->then_prog && prog_has_pub_decls(p->top_whens[i]->then_prog)) return true;
        if (p->top_whens[i]->has_else && p->top_whens[i]->else_prog &&
            prog_has_pub_decls(p->top_whens[i]->else_prog)) return true;
    }
    return false;
}

static void add_module_info(QudsProgram *root, uint32_t mod_id, const char *path,
                            bool has_pub, QudsArena *arena) {
    size_t total = root->module_count + 1;
    QudsModuleInfo *arr = QUDS_ARENA_NEW_ARRAY(arena, QudsModuleInfo, total);
    if (root->module_count > 0) memcpy(arr, root->modules, sizeof(QudsModuleInfo) * root->module_count);
    arr[root->module_count].mod_id = mod_id;
    arr[root->module_count].path = quds_sv_from_cstr(quds_arena_strdup(arena, path ? path : "", path ? strlen(path) : 0));
    arr[root->module_count].has_pub_decls = has_pub;
    root->modules = arr;
    root->module_count = total;
}

static void add_module_import(QudsProgram *root, uint32_t owner_mod_id, uint32_t target_mod_id,
                              QudsStrView alias, QudsArena *arena) {
    for (size_t i = 0; i < root->mod_import_count; i++) {
        if (root->mod_imports[i].owner_mod_id == owner_mod_id &&
            root->mod_imports[i].target_mod_id == target_mod_id &&
            quds_sv_eq(root->mod_imports[i].alias, alias)) {
            return;
        }
    }
    size_t total = root->mod_import_count + 1;
    QudsModuleImport *arr = QUDS_ARENA_NEW_ARRAY(arena, QudsModuleImport, total);
    if (root->mod_import_count > 0) memcpy(arr, root->mod_imports, sizeof(QudsModuleImport) * root->mod_import_count);
    arr[root->mod_import_count].owner_mod_id = owner_mod_id;
    arr[root->mod_import_count].target_mod_id = target_mod_id;
    arr[root->mod_import_count].alias = alias;
    root->mod_imports = arr;
    root->mod_import_count = total;
}

static void tag_module_decls(QudsProgram *mprog, uint32_t mod_id, QudsArena *arena) {
    for (size_t i = 0; i < mprog->vclass_count; i++) {
        mprog->vclasses[i]->mod_id = mod_id;
        for (size_t m = 0; m < mprog->vclasses[i]->method_count; m++) {
            mprog->vclasses[i]->methods[m]->mod_id = mod_id;
        }
        for (size_t s = 0; s < mprog->vclasses[i]->static_method_count; s++) {
            mprog->vclasses[i]->static_methods[s]->mod_id = mod_id;
        }
        for (size_t c = 0; c < mprog->vclasses[i]->cast_count; c++) {
            mprog->vclasses[i]->casts[c]->mod_id = mod_id;
        }
    }
    for (size_t i = 0; i < mprog->iface_count; i++) mprog->interfaces[i]->mod_id = mod_id;
    for (size_t i = 0; i < mprog->class_count; i++) {
        mprog->classes[i]->mod_id = mod_id;
        for (size_t m = 0; m < mprog->classes[i]->method_count; m++) {
            mprog->classes[i]->methods[m]->mod_id = mod_id;
        }
        for (size_t s = 0; s < mprog->classes[i]->static_method_count; s++) {
            mprog->classes[i]->static_methods[s]->mod_id = mod_id;
        }
        for (size_t c = 0; c < mprog->classes[i]->cast_count; c++) {
            mprog->classes[i]->casts[c]->mod_id = mod_id;
        }
    }
    for (size_t i = 0; i < mprog->sealed_count; i++) mprog->sealeds[i]->mod_id = mod_id;
    for (size_t i = 0; i < mprog->type_alias_count; i++) mprog->type_aliases[i]->mod_id = mod_id;
    for (size_t i = 0; i < mprog->extend_count; i++) {
        mprog->extends[i]->mod_id = mod_id;
        for (size_t m = 0; m < mprog->extends[i]->method_count; m++) {
            mprog->extends[i]->methods[m]->mod_id = mod_id;
        }
        for (size_t c = 0; c < mprog->extends[i]->cast_count; c++) {
            mprog->extends[i]->casts[c]->mod_id = mod_id;
        }
    }
    for (size_t i = 0; i < mprog->top_when_count; i++) {
        mprog->top_whens[i]->mod_id = mod_id;
        if (mprog->top_whens[i]->then_prog) {
            tag_module_decls(mprog->top_whens[i]->then_prog, mod_id, arena);
        }
        if (mprog->top_whens[i]->has_else && mprog->top_whens[i]->else_prog) {
            tag_module_decls(mprog->top_whens[i]->else_prog, mod_id, arena);
        }
    }
    for (size_t i = 0; i < mprog->extern_count; i++) {
        mprog->externs[i]->mod_id = mod_id;
        for (size_t f = 0; f < mprog->externs[i]->func_count; f++) {
            mprog->externs[i]->funcs[f]->mod_id = mod_id;
        }
    }
    for (size_t i = 0; i < mprog->const_count; i++) mprog->consts[i]->mod_id = mod_id;
    for (size_t i = 0; i < mprog->func_count; i++) {
        QudsFuncDecl *fn = mprog->funcs[i];
        fn->mod_id = mod_id;
        if (mod_id > 0 && fn->type_param_count == 0 && !fn->is_extern && !fn->is_export &&
            !quds_sv_eq_cstr(fn->name, "main") && fn->mangled_name.len == 0) {
            char mbuf[256];
            int mn = snprintf(mbuf, sizeof(mbuf), "m%u__%.*s", mod_id, (int)fn->name.len, fn->name.data);
            if (mn > 0) {
                fn->mangled_name = quds_sv_from_cstr(quds_arena_strdup(arena, mbuf, (size_t)mn));
            }
        }
    }
}

/* Load transitive local dependencies from a package's own quds.spec / quds.toml (if present). */
static size_t collect_pkg_deps(const char *mod_file_path,
                               const QudsDepSpec *parent_deps, size_t parent_dep_count,
                               int active_os,
                               QudsDepSpec *out_deps, size_t max_deps, QudsArena *arena) {
    size_t count = 0;
    char mod_dir[512];
    get_dirname(mod_file_path, mod_dir, sizeof(mod_dir));

    char c0[600], c1[600];
    snprintf(c0, sizeof(c0), "%s", mod_dir);
    snprintf(c1, sizeof(c1), "%s/..", mod_dir);
    const char *cand_dirs[2] = { c0, c1 };

    for (int ci = 0; ci < 2; ci++) {
        QudsManifest dm;
        memset(&dm, 0, sizeof(dm));
        if (!quds_manifest_load_dir(cand_dirs[ci], &dm, NULL, false)) continue;
        for (size_t i = 0; i < dm.dep_count && count < max_deps; i++) {
            if (dm.deps[i].source_kind != DEP_SRC_PATH || !dm.deps[i].path[0]) continue;
            const char *dname = dm.deps[i].name;
            const char *dpath = dm.deps[i].path;
            char joined[1024];
            if (dpath[0] == '/') snprintf(joined, sizeof(joined), "%s", dpath);
            else snprintf(joined, sizeof(joined), "%s/%s", cand_dirs[ci], dpath);
            out_deps[count].name = quds_arena_strdup(arena, dname, strlen(dname));
            out_deps[count].path = quds_arena_strdup(arena, joined, strlen(joined));
            count++;
        }
        const QudsTargetConfig *tc = pick_mod_target_cfg(&dm, active_os);
        if (tc) {
            for (size_t i = 0; i < tc->dep_count && count < max_deps; i++) {
                if (tc->deps[i].source_kind != DEP_SRC_PATH || !tc->deps[i].path[0]) continue;
                const char *dname = tc->deps[i].name;
                const char *dpath = tc->deps[i].path;
                char joined[1024];
                if (dpath[0] == '/') snprintf(joined, sizeof(joined), "%s", dpath);
                else snprintf(joined, sizeof(joined), "%s/%s", cand_dirs[ci], dpath);
                out_deps[count].name = quds_arena_strdup(arena, dname, strlen(dname));
                out_deps[count].path = quds_arena_strdup(arena, joined, strlen(joined));
                count++;
            }
        }
        break;
    }

    for (size_t i = 0; i < parent_dep_count && count < max_deps; i++) {
        bool dup = false;
        for (size_t j = 0; j < count; j++) {
            if (strcmp(out_deps[j].name, parent_deps[i].name) == 0) { dup = true; break; }
        }
        if (!dup) {
            out_deps[count++] = parent_deps[i];
        }
    }
    return count;
}

static void merge_program(QudsProgram *dst, const QudsProgram *src, QudsArena *arena) {
    if (src->vclass_count > 0) {
        size_t total = dst->vclass_count + src->vclass_count;
        QudsValueClassDecl **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsValueClassDecl *, total);
        if (dst->vclass_count > 0) memcpy(arr, dst->vclasses, sizeof(QudsValueClassDecl *) * dst->vclass_count);
        memcpy(arr + dst->vclass_count, src->vclasses, sizeof(QudsValueClassDecl *) * src->vclass_count);
        dst->vclasses = arr;
        dst->vclass_count = total;
    }
    if (src->iface_count > 0) {
        size_t total = dst->iface_count + src->iface_count;
        QudsInterfaceDecl **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsInterfaceDecl *, total);
        if (dst->iface_count > 0) memcpy(arr, dst->interfaces, sizeof(QudsInterfaceDecl *) * dst->iface_count);
        memcpy(arr + dst->iface_count, src->interfaces, sizeof(QudsInterfaceDecl *) * src->iface_count);
        dst->interfaces = arr;
        dst->iface_count = total;
    }
    if (src->class_count > 0) {
        size_t total = dst->class_count + src->class_count;
        QudsClassDecl **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsClassDecl *, total);
        if (dst->class_count > 0) memcpy(arr, dst->classes, sizeof(QudsClassDecl *) * dst->class_count);
        memcpy(arr + dst->class_count, src->classes, sizeof(QudsClassDecl *) * src->class_count);
        dst->classes = arr;
        dst->class_count = total;
    }
    if (src->sealed_count > 0) {
        size_t total = dst->sealed_count + src->sealed_count;
        QudsSealedDecl **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsSealedDecl *, total);
        if (dst->sealed_count > 0) memcpy(arr, dst->sealeds, sizeof(QudsSealedDecl *) * dst->sealed_count);
        memcpy(arr + dst->sealed_count, src->sealeds, sizeof(QudsSealedDecl *) * src->sealed_count);
        dst->sealeds = arr;
        dst->sealed_count = total;
    }
    if (src->type_alias_count > 0) {
        size_t total = dst->type_alias_count + src->type_alias_count;
        QudsTypeAliasDecl **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsTypeAliasDecl *, total);
        if (dst->type_alias_count > 0) memcpy(arr, dst->type_aliases, sizeof(QudsTypeAliasDecl *) * dst->type_alias_count);
        memcpy(arr + dst->type_alias_count, src->type_aliases, sizeof(QudsTypeAliasDecl *) * src->type_alias_count);
        dst->type_aliases = arr;
        dst->type_alias_count = total;
    }
    if (src->extend_count > 0) {
        size_t total = dst->extend_count + src->extend_count;
        QudsExtendDecl **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsExtendDecl *, total);
        if (dst->extend_count > 0) memcpy(arr, dst->extends, sizeof(QudsExtendDecl *) * dst->extend_count);
        memcpy(arr + dst->extend_count, src->extends, sizeof(QudsExtendDecl *) * src->extend_count);
        dst->extends = arr;
        dst->extend_count = total;
    }
    if (src->top_when_count > 0) {
        size_t total = dst->top_when_count + src->top_when_count;
        QudsTopWhenDecl **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsTopWhenDecl *, total);
        if (dst->top_when_count > 0) memcpy(arr, dst->top_whens, sizeof(QudsTopWhenDecl *) * dst->top_when_count);
        memcpy(arr + dst->top_when_count, src->top_whens, sizeof(QudsTopWhenDecl *) * src->top_when_count);
        dst->top_whens = arr;
        dst->top_when_count = total;
    }
    if (src->extern_count > 0) {
        size_t total = dst->extern_count + src->extern_count;
        QudsExternBlock **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsExternBlock *, total);
        if (dst->extern_count > 0) memcpy(arr, dst->externs, sizeof(QudsExternBlock *) * dst->extern_count);
        memcpy(arr + dst->extern_count, src->externs, sizeof(QudsExternBlock *) * src->extern_count);
        dst->externs = arr;
        dst->extern_count = total;
    }
    if (src->const_count > 0) {
        size_t total = dst->const_count + src->const_count;
        QudsConstDecl **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsConstDecl *, total);
        if (dst->const_count > 0) memcpy(arr, dst->consts, sizeof(QudsConstDecl *) * dst->const_count);
        memcpy(arr + dst->const_count, src->consts, sizeof(QudsConstDecl *) * src->const_count);
        dst->consts = arr;
        dst->const_count = total;
    }
    if (src->func_count > 0) {
        size_t add = 0;
        for (size_t i = 0; i < src->func_count; i++) {
            if (!quds_sv_eq_cstr(src->funcs[i]->name, "main")) add++;
        }
        if (add > 0) {
            size_t total = dst->func_count + add;
            QudsFuncDecl **arr = QUDS_ARENA_NEW_ARRAY(arena, QudsFuncDecl *, total);
            if (dst->func_count > 0) memcpy(arr, dst->funcs, sizeof(QudsFuncDecl *) * dst->func_count);
            size_t k = dst->func_count;
            for (size_t i = 0; i < src->func_count; i++) {
                if (!quds_sv_eq_cstr(src->funcs[i]->name, "main")) {
                    arr[k++] = src->funcs[i];
                }
            }
            dst->funcs = arr;
            dst->func_count = total;
        }
    }
}

static bool load_recursive(QudsProgram *root, uint32_t owner_mod_id,
                           QudsUseDecl *uses, size_t use_count,
                           const char *importer_path,
                           const QudsDepSpec *deps, size_t dep_count,
                           int active_os,
                           LoadedSet *loaded, QudsArena *arena, QudsDiagList *diags) {
    bool ok = true;
    for (size_t i = 0; i < use_count; i++) {
        char resolved[1536];
        ModResolveInfo rinfo;
        if (!resolve_module_path(importer_path, uses[i].path, deps, dep_count, active_os, resolved, sizeof(resolved), &rinfo)) {
            quds_diag_errorf(diags, uses[i].span, "E270", "cannot find imported module '%.*s'",
                             (int)uses[i].path.len, uses[i].path.data);
            ok = false;
            continue;
        }
        if (rinfo.legacy_cwd) {
            quds_diag_warnf(diags, uses[i].span, "W270",
                            "module '%.*s' was found only relative to the current directory ('%s'); this fallback is "
                            "deprecated and will be removed in the next release (declare it in [dependencies], use a "
                            "path relative to the importing file, or set QUDS_HOME)",
                            (int)uses[i].path.len, uses[i].path.data, resolved);
        }
        if (rinfo.dep_deep && rinfo.dep_index >= 0) {
            const char *dname = deps[rinfo.dep_index].name;
            char imp_root[4096], dep_canon[4096];
            bool same_pkg = quds_package_root_of(importer_path, imp_root, sizeof(imp_root)) &&
                            realpath(deps[rinfo.dep_index].path, dep_canon) && strcmp(imp_root, dep_canon) == 0;
            if (!same_pkg && (!rinfo.dep_root_file[0] || !pkg_root_exports(rinfo.dep_root_file, resolved, arena))) {
                quds_diag_errorf(diags, uses[i].span, "E276",
                                 "module '%.*s' is private to package '%s'; only modules re-exported by its root "
                                 "file with 'public use ...' can be imported from other packages",
                                 (int)uses[i].path.len, uses[i].path.data, dname);
                ok = false;
                continue;
            }
        }
        int existing_id = loaded_find(loaded, resolved);
        if (existing_id >= 0) {
            uses[i].target_mod_id = (uint32_t)existing_id;
            add_module_import(root, owner_mod_id, (uint32_t)existing_id, uses[i].alias, arena);
            continue;
        }
        uint32_t this_mod_id = loaded_add(loaded, resolved);
        uses[i].target_mod_id = this_mod_id;
        add_module_import(root, owner_mod_id, this_mod_id, uses[i].alias, arena);

        QudsSource msrc;
        if (!quds_source_from_file(&msrc, resolved)) {
            quds_diag_errorf(diags, uses[i].span, "E270", "failed to read module '%s'", resolved);
            ok = false;
            continue;
        }
        /* Copy module source text into arena so string views stay valid after msrc is freed! */
        char *arena_text = quds_arena_strdup(arena, msrc.text, msrc.length);
        char *arena_fname = quds_arena_strdup(arena, resolved, strlen(resolved));
        QudsSource msrc_arena;
        quds_source_from_string(&msrc_arena, arena_fname, arena_text, msrc.length);
        quds_source_free(&msrc);

        QudsTokenList mtoks;
        QudsDiagList mdiags;
        quds_diag_init(&mdiags);
        bool mok = quds_lex(&msrc_arena, arena, &mdiags, &mtoks);
        QudsProgram mprog;
        memset(&mprog, 0, sizeof(mprog));
        if (mok) mok = quds_parse(&mtoks, arena, &mdiags, &mprog);
        if (mdiags.count > 0) {
            quds_diag_print(&mdiags, &msrc_arena, stderr);
        }
        if (!mok || quds_diag_has_errors(&mdiags)) {
            quds_diag_errorf(diags, uses[i].span, "E271", "errors while loading module '%s'", resolved);
            ok = false;
        } else {
            tag_module_decls(&mprog, this_mod_id, arena);
            add_module_info(root, this_mod_id, resolved, prog_has_pub_decls(&mprog), arena);

            QudsDepSpec sub_deps[64];
            size_t sub_dep_count = collect_pkg_deps(resolved, deps, dep_count, active_os, sub_deps, 64, arena);
            if (!load_recursive(root, this_mod_id, mprog.uses, mprog.use_count, resolved,
                                sub_deps, sub_dep_count, active_os, loaded, arena, diags)) {
                ok = false;
            }
            merge_program(root, &mprog, arena);
        }
        quds_token_list_free(&mtoks);
        quds_diag_free(&mdiags);
        quds_source_free(&msrc_arena);
    }
    return ok;
}

bool quds_load_modules_target(QudsProgram *prog, const char *entry_path,
                              const QudsDepSpec *deps, size_t dep_count,
                              int active_os,
                              QudsArena *arena, QudsDiagList *diags) {
    if (!prog) return true;
    add_module_info(prog, 0, entry_path ? entry_path : "<entry>", prog_has_pub_decls(prog), arena);
    if (prog->use_count == 0) return true;
    LoadedSet loaded;
    memset(&loaded, 0, sizeof(loaded));
    loaded_add(&loaded, entry_path ? entry_path : "<entry>");
    bool ok = load_recursive(prog, 0, prog->uses, prog->use_count, entry_path ? entry_path : ".",
                             deps, dep_count, active_os, &loaded, arena, diags);
    loaded_free(&loaded);
    return ok;
}

bool quds_load_modules_ex(QudsProgram *prog, const char *entry_path,
                          const QudsDepSpec *deps, size_t dep_count,
                          QudsArena *arena, QudsDiagList *diags) {
    return quds_load_modules_target(prog, entry_path, deps, dep_count, 0, arena, diags);
}

bool quds_load_modules(QudsProgram *prog, const char *entry_path, QudsArena *arena, QudsDiagList *diags) {
    return quds_load_modules_ex(prog, entry_path, NULL, 0, arena, diags);
}
