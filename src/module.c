#define _XOPEN_SOURCE 700
#include "module.h"

#include "lexer.h"
#include "parser.h"
#include "source.h"
#include "tools.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

static bool resolve_module_path(const char *importer_path, QudsStrView mod_path,
                                const QudsDepSpec *deps, size_t dep_count,
                                char *out, size_t cap) {
    char raw[512];
    size_t rlen = mod_path.len < sizeof(raw) - 1 ? mod_path.len : sizeof(raw) - 1;
    memcpy(raw, mod_path.data, rlen);
    raw[rlen] = '\0';

    const char *ext = has_quds_ext(raw) ? "" : ".quds";
    char dir[512];
    get_dirname(importer_path, dir, sizeof(dir));

    /* 1. Named local dependencies declared in quds.toml [dependencies] */
    for (size_t i = 0; i < dep_count; i++) {
        if (!deps[i].name || !deps[i].path) continue;
        size_t dlen = strlen(deps[i].name);
        if (strcmp(raw, deps[i].name) == 0) {
            char dep_toml[1024];
            snprintf(dep_toml, sizeof(dep_toml), "%s/quds.toml", deps[i].path);
            QudsManifest dm;
            if (quds_manifest_load(dep_toml, &dm)) {
                const char *target = dm.lib[0] ? dm.lib : dm.entry;
                if (target[0]) {
                    snprintf(out, cap, "%s/%s", deps[i].path, target);
                    if (path_exists(out)) return true;
                }
            }
            snprintf(out, cap, "%s/src/lib.quds", deps[i].path);
            if (path_exists(out)) return true;
            snprintf(out, cap, "%s/src/%s.quds", deps[i].path, deps[i].name);
            if (path_exists(out)) return true;
            snprintf(out, cap, "%s/%s.quds", deps[i].path, deps[i].name);
            if (path_exists(out)) return true;
        } else if (strncmp(raw, deps[i].name, dlen) == 0 && raw[dlen] == '/') {
            const char *sub = raw + dlen + 1;
            snprintf(out, cap, "%s/src/%s%s", deps[i].path, sub, ext);
            if (path_exists(out)) return true;
            snprintf(out, cap, "%s/%s%s", deps[i].path, sub, ext);
            if (path_exists(out)) return true;
        }
    }

    /* 2. Relative to importer's directory */
    snprintf(out, cap, "%s/%s%s", dir, raw, ext);
    if (path_exists(out)) return true;

    /* 3. Relative to sibling src/ directory (e.g., tests/ importing src/lib.quds) */
    snprintf(out, cap, "src/%s%s", raw, ext);
    if (path_exists(out)) return true;
    snprintf(out, cap, "%s/../src/%s%s", dir, raw, ext);
    if (path_exists(out)) return true;

    /* 4. Relative to current working directory (e.g. core/math, alloc/buf, std/net) */
    snprintf(out, cap, "%s%s", raw, ext);
    if (path_exists(out)) return true;

    /* 5. Tiered standard library directories (core/, alloc/, std/) */
    snprintf(out, cap, "std/%s%s", raw, ext);
    if (path_exists(out)) return true;
    snprintf(out, cap, "core/%s%s", raw, ext);
    if (path_exists(out)) return true;
    snprintf(out, cap, "alloc/%s%s", raw, ext);
    if (path_exists(out)) return true;

    /* 6. Under $QUDS_HOME */
    const char *qhome = getenv("QUDS_HOME");
    if (qhome) {
        snprintf(out, cap, "%s/%s%s", qhome, raw, ext);
        if (path_exists(out)) return true;
        snprintf(out, cap, "%s/std/%s%s", qhome, raw, ext);
        if (path_exists(out)) return true;
        snprintf(out, cap, "%s/core/%s%s", qhome, raw, ext);
        if (path_exists(out)) return true;
        snprintf(out, cap, "%s/alloc/%s%s", qhome, raw, ext);
        if (path_exists(out)) return true;
    }

    return false;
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

/* Load transitive [dependencies] from a package's own quds.toml (if present). */
static size_t collect_pkg_deps(const char *mod_file_path,
                               const QudsDepSpec *parent_deps, size_t parent_dep_count,
                               QudsDepSpec *out_deps, size_t max_deps, QudsArena *arena) {
    size_t count = 0;
    char mod_dir[512];
    get_dirname(mod_file_path, mod_dir, sizeof(mod_dir));

    const char *candidates[2];
    char c0[600], c1[600];
    snprintf(c0, sizeof(c0), "%s/quds.toml", mod_dir);
    snprintf(c1, sizeof(c1), "%s/../quds.toml", mod_dir);
    candidates[0] = c0;
    candidates[1] = c1;

    for (int ci = 0; ci < 2; ci++) {
        QudsManifest dm;
        if (!quds_manifest_load(candidates[ci], &dm)) continue;
        char pkg_root[600];
        get_dirname(candidates[ci], pkg_root, sizeof(pkg_root));
        for (size_t i = 0; i < dm.dep_count && count < max_deps; i++) {
            const char *dname = dm.deps[i].name;
            const char *dpath = dm.deps[i].path;
            char joined[1024];
            if (dpath[0] == '/') snprintf(joined, sizeof(joined), "%s", dpath);
            else snprintf(joined, sizeof(joined), "%s/%s", pkg_root, dpath);
            out_deps[count].name = quds_arena_strdup(arena, dname, strlen(dname));
            out_deps[count].path = quds_arena_strdup(arena, joined, strlen(joined));
            count++;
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
                           LoadedSet *loaded, QudsArena *arena, QudsDiagList *diags) {
    bool ok = true;
    for (size_t i = 0; i < use_count; i++) {
        char resolved[1536];
        if (!resolve_module_path(importer_path, uses[i].path, deps, dep_count, resolved, sizeof(resolved))) {
            quds_diag_errorf(diags, uses[i].span, "E270", "cannot find imported module '%.*s'",
                             (int)uses[i].path.len, uses[i].path.data);
            ok = false;
            continue;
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
            size_t sub_dep_count = collect_pkg_deps(resolved, deps, dep_count, sub_deps, 64, arena);
            if (!load_recursive(root, this_mod_id, mprog.uses, mprog.use_count, resolved,
                                sub_deps, sub_dep_count, loaded, arena, diags)) {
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

bool quds_load_modules_ex(QudsProgram *prog, const char *entry_path,
                          const QudsDepSpec *deps, size_t dep_count,
                          QudsArena *arena, QudsDiagList *diags) {
    if (!prog) return true;
    add_module_info(prog, 0, entry_path ? entry_path : "<entry>", prog_has_pub_decls(prog), arena);
    if (prog->use_count == 0) return true;
    LoadedSet loaded;
    memset(&loaded, 0, sizeof(loaded));
    loaded_add(&loaded, entry_path ? entry_path : "<entry>");
    bool ok = load_recursive(prog, 0, prog->uses, prog->use_count, entry_path ? entry_path : ".",
                             deps, dep_count, &loaded, arena, diags);
    loaded_free(&loaded);
    return ok;
}

bool quds_load_modules(QudsProgram *prog, const char *entry_path, QudsArena *arena, QudsDiagList *diags) {
    return quds_load_modules_ex(prog, entry_path, NULL, 0, arena, diags);
}
