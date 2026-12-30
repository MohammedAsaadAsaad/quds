#include "module.h"

#include "lexer.h"
#include "parser.h"
#include "source.h"
#include "tools.h"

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

    /* 4. Relative to current working directory (e.g. std/math -> std/math.quds) */
    snprintf(out, cap, "%s%s", raw, ext);
    if (path_exists(out)) return true;

    /* 5. Under ./std/ if user wrote bare name like `use math` */
    snprintf(out, cap, "std/%s%s", raw, ext);
    if (path_exists(out)) return true;

    /* 6. Under $QUDS_HOME */
    const char *qhome = getenv("QUDS_HOME");
    if (qhome) {
        snprintf(out, cap, "%s/%s%s", qhome, raw, ext);
        if (path_exists(out)) return true;
        snprintf(out, cap, "%s/std/%s%s", qhome, raw, ext);
        if (path_exists(out)) return true;
    }

    return false;
}

typedef struct LoadedSet {
    char **paths;
    size_t count;
    size_t cap;
} LoadedSet;

static bool loaded_contains(const LoadedSet *set, const char *path) {
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->paths[i], path) == 0) return true;
    }
    return false;
}

static void loaded_add(LoadedSet *set, const char *path) {
    if (set->count >= set->cap) {
        size_t nc = set->cap ? set->cap * 2 : 16;
        set->paths = (char **)realloc(set->paths, sizeof(char *) * nc);
        set->cap = nc;
    }
    size_t n = strlen(path);
    char *copy = (char *)malloc(n + 1);
    memcpy(copy, path, n + 1);
    set->paths[set->count++] = copy;
}

static void loaded_free(LoadedSet *set) {
    for (size_t i = 0; i < set->count; i++) free(set->paths[i]);
    free(set->paths);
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

static bool load_recursive(QudsProgram *root, const QudsUseDecl *uses, size_t use_count,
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
        if (loaded_contains(loaded, resolved)) continue;
        loaded_add(loaded, resolved);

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
            if (!load_recursive(root, mprog.uses, mprog.use_count, resolved, deps, dep_count, loaded, arena, diags)) {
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
    if (!prog || prog->use_count == 0) return true;
    LoadedSet loaded;
    memset(&loaded, 0, sizeof(loaded));
    if (entry_path) loaded_add(&loaded, entry_path);
    bool ok = load_recursive(prog, prog->uses, prog->use_count, entry_path ? entry_path : ".",
                             deps, dep_count, &loaded, arena, diags);
    loaded_free(&loaded);
    return ok;
}

bool quds_load_modules(QudsProgram *prog, const char *entry_path, QudsArena *arena, QudsDiagList *diags) {
    return quds_load_modules_ex(prog, entry_path, NULL, 0, arena, diags);
}
