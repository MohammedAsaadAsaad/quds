#include "sema.h"

#include <stdlib.h>
#include <string.h>

typedef struct Symbol {
    QudsStrView name;
    QudsType type;
    uint32_t sym_id;
    bool is_mutable;
    bool is_mut_param;
    bool is_take_param;
    bool is_const;
    bool is_top_const;
    bool is_moved;
    QudsSpan moved_span;
    QudsMemTier mem_tier;
    QudsSpan decl_span;
} Symbol;

typedef struct Scope {
    struct Scope *parent;
    Symbol *syms;
    size_t count;
    size_t cap;
} Scope;

typedef struct TypeBinding {
    QudsStrView name;
    QudsType type;
} TypeBinding;

typedef struct TypeEnv {
    const TypeBinding *bindings;
    size_t count;
} TypeEnv;

typedef struct Sema {
    QudsProgram *prog;
    QudsArena *arena;
    QudsDiagList *diags;
    Scope *scope;
    QudsFuncDecl *cur_func;
    TypeEnv type_env;
    QudsType *try_catch_err_slot; /* non-NULL when checking inside `try:` block */
    int loop_depth;
    uint32_t next_sym_id;
} Sema;

/* =========================================================================
 * AST Deep Cloning (for Monomorphization of Generic Functions & Value Classes)
 * ========================================================================= */
static QudsExpr *clone_expr(QudsArena *arena, const QudsExpr *e);
static QudsStmt *clone_stmt(QudsArena *arena, const QudsStmt *st);
static QudsBlock clone_block(QudsArena *arena, QudsBlock b);

static QudsTypeRef clone_type_ref(QudsArena *arena, QudsTypeRef tr) {
    QudsTypeRef out = tr;
    out.resolved = quds_type_primitive(TY_UNKNOWN);
    if (tr.type_arg_count > 0) {
        out.type_args = QUDS_ARENA_NEW_ARRAY(arena, QudsTypeRef, tr.type_arg_count);
        for (size_t i = 0; i < tr.type_arg_count; i++) {
            out.type_args[i] = clone_type_ref(arena, tr.type_args[i]);
        }
    }
    return out;
}

static QudsExpr *clone_expr(QudsArena *arena, const QudsExpr *e) {
    if (!e) return NULL;
    QudsExpr *c = QUDS_ARENA_NEW(arena, QudsExpr);
    *c = *e;
    c->type = quds_type_primitive(TY_UNKNOWN);
    c->is_perceus_reuse = false;
    switch (e->kind) {
        case EXPR_INTERP:
            c->as.interp.parts = QUDS_ARENA_NEW_ARRAY(arena, QudsExpr *, e->as.interp.count ? e->as.interp.count : 1);
            for (size_t i = 0; i < e->as.interp.count; i++) {
                c->as.interp.parts[i] = clone_expr(arena, e->as.interp.parts[i]);
            }
            break;
        case EXPR_LIST_LIT:
            c->as.list_lit.items = QUDS_ARENA_NEW_ARRAY(arena, QudsExpr *, e->as.list_lit.count ? e->as.list_lit.count : 1);
            for (size_t i = 0; i < e->as.list_lit.count; i++) {
                c->as.list_lit.items[i] = clone_expr(arena, e->as.list_lit.items[i]);
            }
            break;
        case EXPR_MAP_LIT:
            c->as.map_lit.entries = QUDS_ARENA_NEW_ARRAY(arena, QudsMapEntry, e->as.map_lit.count ? e->as.map_lit.count : 1);
            for (size_t i = 0; i < e->as.map_lit.count; i++) {
                c->as.map_lit.entries[i].key = clone_expr(arena, e->as.map_lit.entries[i].key);
                c->as.map_lit.entries[i].value = clone_expr(arena, e->as.map_lit.entries[i].value);
                c->as.map_lit.entries[i].span = e->as.map_lit.entries[i].span;
            }
            break;
        case EXPR_UNARY:
            c->as.unary.operand = clone_expr(arena, e->as.unary.operand);
            break;
        case EXPR_BINARY:
            c->as.binary.left = clone_expr(arena, e->as.binary.left);
            c->as.binary.right = clone_expr(arena, e->as.binary.right);
            break;
        case EXPR_CAST:
            c->as.cast.expr = clone_expr(arena, e->as.cast.expr);
            c->as.cast.target = clone_type_ref(arena, e->as.cast.target);
            break;
        case EXPR_CALL:
            c->as.call.callee = clone_expr(arena, e->as.call.callee);
            c->as.call.resolved_func = NULL;
            c->as.call.resolved_ctor = NULL;
            c->as.call.builtin_method = BM_NONE;
            c->as.call.is_method_call = false;
            c->as.call.method_receiver = NULL;
            c->as.call.arg_order = NULL;
            if (e->as.call.type_arg_count > 0) {
                c->as.call.type_args = QUDS_ARENA_NEW_ARRAY(arena, QudsTypeRef, e->as.call.type_arg_count);
                for (size_t i = 0; i < e->as.call.type_arg_count; i++) {
                    c->as.call.type_args[i] = clone_type_ref(arena, e->as.call.type_args[i]);
                }
            }
            if (e->as.call.arg_count > 0) {
                c->as.call.args = QUDS_ARENA_NEW_ARRAY(arena, QudsArg, e->as.call.arg_count);
                for (size_t i = 0; i < e->as.call.arg_count; i++) {
                    c->as.call.args[i] = e->as.call.args[i];
                    c->as.call.args[i].value = clone_expr(arena, e->as.call.args[i].value);
                }
            }
            break;
        case EXPR_FIELD:
            c->as.field.object = clone_expr(arena, e->as.field.object);
            c->as.field.field_index = -1;
            c->as.field.builtin_prop = BP_NONE;
            break;
        case EXPR_INDEX:
            c->as.index_expr.object = clone_expr(arena, e->as.index_expr.object);
            c->as.index_expr.index = clone_expr(arena, e->as.index_expr.index);
            break;
        case EXPR_IF:
            c->as.if_expr.cond = clone_expr(arena, e->as.if_expr.cond);
            c->as.if_expr.then_expr = clone_expr(arena, e->as.if_expr.then_expr);
            c->as.if_expr.else_expr = clone_expr(arena, e->as.if_expr.else_expr);
            break;
        case EXPR_COALESCE:
            c->as.coalesce.left = clone_expr(arena, e->as.coalesce.left);
            c->as.coalesce.right = clone_expr(arena, e->as.coalesce.right);
            break;
        case EXPR_TRY_PROP:
            c->as.try_prop.inner = clone_expr(arena, e->as.try_prop.inner);
            break;
        case EXPR_TRY_ELSE:
            c->as.try_else.inner = clone_expr(arena, e->as.try_else.inner);
            c->as.try_else.fallback = clone_expr(arena, e->as.try_else.fallback);
            break;
        case EXPR_OK:
        case EXPR_ERR:
            c->as.wrap.value = clone_expr(arena, e->as.wrap.value);
            break;
        case EXPR_MOVE:
            c->as.move_expr.inner = clone_expr(arena, e->as.move_expr.inner);
            break;
        default:
            break;
    }
    return c;
}

static QudsStmt *clone_stmt(QudsArena *arena, const QudsStmt *st) {
    if (!st) return NULL;
    QudsStmt *c = QUDS_ARENA_NEW(arena, QudsStmt);
    *c = *st;
    switch (st->kind) {
        case STMT_BINDING:
            c->as.binding.type_ref = clone_type_ref(arena, st->as.binding.type_ref);
            c->as.binding.init = clone_expr(arena, st->as.binding.init);
            c->as.binding.resolved_as_assign = false;
            c->as.binding.is_perceus_string_reuse = false;
            break;
        case STMT_ASSIGN:
            c->as.assign.target = clone_expr(arena, st->as.assign.target);
            c->as.assign.value = clone_expr(arena, st->as.assign.value);
            c->as.assign.is_perceus_string_reuse = false;
            break;
        case STMT_IF:
            c->as.if_stmt.branches = QUDS_ARENA_NEW_ARRAY(arena, QudsIfBranch, st->as.if_stmt.branch_count);
            for (size_t i = 0; i < st->as.if_stmt.branch_count; i++) {
                c->as.if_stmt.branches[i].cond = clone_expr(arena, st->as.if_stmt.branches[i].cond);
                c->as.if_stmt.branches[i].body = clone_block(arena, st->as.if_stmt.branches[i].body);
                c->as.if_stmt.branches[i].span = st->as.if_stmt.branches[i].span;
            }
            break;
        case STMT_IF_LET:
            c->as.if_let.opt_expr = clone_expr(arena, st->as.if_let.opt_expr);
            c->as.if_let.then_body = clone_block(arena, st->as.if_let.then_body);
            if (st->as.if_let.has_else) {
                c->as.if_let.else_body = clone_block(arena, st->as.if_let.else_body);
            }
            break;
        case STMT_WHILE:
            c->as.while_stmt.cond = clone_expr(arena, st->as.while_stmt.cond);
            c->as.while_stmt.body = clone_block(arena, st->as.while_stmt.body);
            break;
        case STMT_FOR_RANGE:
            c->as.for_range.start = clone_expr(arena, st->as.for_range.start);
            c->as.for_range.end = clone_expr(arena, st->as.for_range.end);
            c->as.for_range.step = clone_expr(arena, st->as.for_range.step);
            c->as.for_range.body = clone_block(arena, st->as.for_range.body);
            break;
        case STMT_FOR_IN:
            c->as.for_in.iterable = clone_expr(arena, st->as.for_in.iterable);
            c->as.for_in.body = clone_block(arena, st->as.for_in.body);
            break;
        case STMT_REPEAT:
            c->as.repeat_stmt.count = clone_expr(arena, st->as.repeat_stmt.count);
            c->as.repeat_stmt.body = clone_block(arena, st->as.repeat_stmt.body);
            break;
        case STMT_RETURN:
            c->as.ret.value = clone_expr(arena, st->as.ret.value);
            break;
        case STMT_DEFER:
            c->as.defer_stmt.body = clone_block(arena, st->as.defer_stmt.body);
            break;
        case STMT_USING_ARENA:
            c->as.using_arena.body = clone_block(arena, st->as.using_arena.body);
            break;
        case STMT_TRY_CATCH:
            c->as.try_catch.try_body = clone_block(arena, st->as.try_catch.try_body);
            c->as.try_catch.catch_body = clone_block(arena, st->as.try_catch.catch_body);
            break;
        case STMT_PRINT:
            c->as.print_stmt.value = clone_expr(arena, st->as.print_stmt.value);
            break;
        case STMT_PANIC:
            c->as.panic_stmt.value = clone_expr(arena, st->as.panic_stmt.value);
            break;
        case STMT_EXPR:
            c->as.expr_stmt.expr = clone_expr(arena, st->as.expr_stmt.expr);
            break;
        default:
            break;
    }
    return c;
}

static QudsBlock clone_block(QudsArena *arena, QudsBlock b) {
    QudsBlock out = b;
    if (b.count > 0) {
        out.stmts = QUDS_ARENA_NEW_ARRAY(arena, QudsStmt *, b.count);
        for (size_t i = 0; i < b.count; i++) {
            out.stmts[i] = clone_stmt(arena, b.stmts[i]);
        }
    }
    return out;
}

static QudsFuncDecl *clone_func(QudsArena *arena, const QudsFuncDecl *fn, QudsValueClassDecl *new_owner) {
    QudsFuncDecl *c = QUDS_ARENA_NEW(arena, QudsFuncDecl);
    *c = *fn;
    c->owner_vclass = new_owner;
    c->type_params = NULL;
    c->type_param_count = 0;
    c->is_checked = false;
    c->resolved_return_type = quds_type_primitive(TY_UNKNOWN);
    c->return_type_ref = clone_type_ref(arena, fn->return_type_ref);
    if (fn->param_count > 0) {
        c->params = QUDS_ARENA_NEW_ARRAY(arena, QudsParam, fn->param_count);
        for (size_t i = 0; i < fn->param_count; i++) {
            c->params[i] = fn->params[i];
            c->params[i].type_ref = clone_type_ref(arena, fn->params[i].type_ref);
        }
    }
    if (fn->is_expr_body) {
        c->expr_body = clone_expr(arena, fn->expr_body);
    } else {
        c->block_body = clone_block(arena, fn->block_body);
    }
    return c;
}

/* =========================================================================
 * Scopes & Monomorphization Registry
 * ========================================================================= */
static void push_scope(Sema *s) {
    Scope *sc = (Scope *)calloc(1, sizeof(Scope));
    sc->parent = s->scope;
    s->scope = sc;
}

static void pop_scope(Sema *s) {
    Scope *sc = s->scope;
    s->scope = sc->parent;
    free(sc->syms);
    free(sc);
}

static Symbol *scope_find_local(Scope *sc, QudsStrView name) {
    for (size_t i = 0; i < sc->count; i++) {
        if (quds_sv_eq(sc->syms[i].name, name)) return &sc->syms[i];
    }
    return NULL;
}

static Symbol *scope_find_any(Scope *sc, QudsStrView name) {
    for (Scope *cur = sc; cur != NULL; cur = cur->parent) {
        Symbol *found = scope_find_local(cur, name);
        if (found) return found;
    }
    return NULL;
}

static Symbol *scope_add(Sema *s, QudsStrView name, QudsType type, bool is_mut,
                         bool is_mut_param, bool is_take_param, bool is_const,
                         bool is_top_const, QudsMemTier tier, QudsSpan span) {
    Scope *sc = s->scope;
    if (sc->count >= sc->cap) {
        size_t next_cap = sc->cap ? sc->cap * 2 : 8;
        sc->syms = (Symbol *)realloc(sc->syms, sizeof(Symbol) * next_cap);
        sc->cap = next_cap;
    }
    Symbol *sym = &sc->syms[sc->count++];
    memset(sym, 0, sizeof(*sym));
    sym->name = name;
    sym->type = type;
    sym->sym_id = ++s->next_sym_id;
    sym->is_mutable = is_mut;
    sym->is_mut_param = is_mut_param;
    sym->is_take_param = is_take_param;
    sym->is_const = is_const;
    sym->is_top_const = is_top_const;
    sym->mem_tier = tier;
    sym->decl_span = span;
    return sym;
}

static void register_mono_type(Sema *s, QudsType t);

static void register_mono_opt(Sema *s, QudsType t) {
    if (t.elem) register_mono_type(s, *t.elem);
    for (size_t i = 0; i < s->prog->mono_opt_count; i++) {
        if (quds_type_eq(s->prog->mono_optionals[i], t)) return;
    }
    if (s->prog->mono_opt_count >= s->prog->mono_opt_cap) {
        size_t nc = s->prog->mono_opt_cap ? s->prog->mono_opt_cap * 2 : 8;
        QudsType *next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, nc);
        if (s->prog->mono_opt_count > 0) {
            memcpy(next, s->prog->mono_optionals, sizeof(QudsType) * s->prog->mono_opt_count);
        }
        s->prog->mono_optionals = next;
        s->prog->mono_opt_cap = nc;
    }
    s->prog->mono_optionals[s->prog->mono_opt_count++] = t;
}

static void register_mono_list(Sema *s, QudsType t) {
    if (t.elem) register_mono_type(s, *t.elem);
    for (size_t i = 0; i < s->prog->mono_list_count; i++) {
        if (quds_type_eq(s->prog->mono_lists[i], t)) return;
    }
    if (s->prog->mono_list_count >= s->prog->mono_list_cap) {
        size_t nc = s->prog->mono_list_cap ? s->prog->mono_list_cap * 2 : 8;
        QudsType *next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, nc);
        if (s->prog->mono_list_count > 0) {
            memcpy(next, s->prog->mono_lists, sizeof(QudsType) * s->prog->mono_list_count);
        }
        s->prog->mono_lists = next;
        s->prog->mono_list_cap = nc;
    }
    s->prog->mono_lists[s->prog->mono_list_count++] = t;
}

static void register_mono_map(Sema *s, QudsType t) {
    if (t.key) register_mono_type(s, *t.key);
    if (t.val) {
        register_mono_type(s, *t.val);
        register_mono_opt(s, quds_type_optional(s->arena, *t.val));
    }
    for (size_t i = 0; i < s->prog->mono_map_count; i++) {
        if (quds_type_eq(s->prog->mono_maps[i], t)) return;
    }
    if (s->prog->mono_map_count >= s->prog->mono_map_cap) {
        size_t nc = s->prog->mono_map_cap ? s->prog->mono_map_cap * 2 : 8;
        QudsType *next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, nc);
        if (s->prog->mono_map_count > 0) {
            memcpy(next, s->prog->mono_maps, sizeof(QudsType) * s->prog->mono_map_count);
        }
        s->prog->mono_maps = next;
        s->prog->mono_map_cap = nc;
    }
    s->prog->mono_maps[s->prog->mono_map_count++] = t;
}

static void register_mono_res(Sema *s, QudsType t) {
    if (t.ok) register_mono_type(s, *t.ok);
    if (t.err) register_mono_type(s, *t.err);
    for (size_t i = 0; i < s->prog->mono_res_count; i++) {
        if (quds_type_eq(s->prog->mono_results[i], t)) return;
    }
    if (s->prog->mono_res_count >= s->prog->mono_res_cap) {
        size_t nc = s->prog->mono_res_cap ? s->prog->mono_res_cap * 2 : 8;
        QudsType *next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, nc);
        if (s->prog->mono_res_count > 0) {
            memcpy(next, s->prog->mono_results, sizeof(QudsType) * s->prog->mono_res_count);
        }
        s->prog->mono_results = next;
        s->prog->mono_res_cap = nc;
    }
    s->prog->mono_results[s->prog->mono_res_count++] = t;
}

static void register_mono_type(Sema *s, QudsType t) {
    switch (t.kind) {
        case TY_LIST: register_mono_list(s, t); break;
        case TY_MAP: register_mono_map(s, t); break;
        case TY_OPTIONAL: register_mono_opt(s, t); break;
        case TY_RESULT: register_mono_res(s, t); break;
        default: break;
    }
}

static QudsValueClassDecl *find_vclass(const QudsProgram *prog, QudsStrView name) {
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (quds_sv_eq(prog->vclasses[i]->name, name)) return prog->vclasses[i];
    }
    return NULL;
}

static QudsFuncDecl *find_top_func(const QudsProgram *prog, QudsStrView name) {
    for (size_t i = 0; i < prog->func_count; i++) {
        if (quds_sv_eq(prog->funcs[i]->name, name)) return prog->funcs[i];
    }
    return NULL;
}

static QudsFuncDecl *find_method(const QudsValueClassDecl *vc, QudsStrView name) {
    for (size_t i = 0; i < vc->method_count; i++) {
        if (quds_sv_eq(vc->methods[i]->name, name)) return vc->methods[i];
    }
    return NULL;
}

static int find_field_index(const QudsValueClassDecl *vc, QudsStrView name) {
    for (size_t i = 0; i < vc->field_count; i++) {
        if (quds_sv_eq(vc->fields[i].name, name)) return (int)i;
    }
    return -1;
}

static void check_noalloc_violation(Sema *s, QudsSpan span, const char *what) {
    if (s->cur_func && s->cur_func->is_noalloc) {
        quds_diag_errorf(s->diags, span, "E251",
                         "%s is not allowed inside '@noalloc' function '%.*s'",
                         what, (int)s->cur_func->name.len, s->cur_func->name.data);
    }
}

static QudsType resolve_type_ref(Sema *s, QudsTypeRef *tr);
static void check_func_body(Sema *s, QudsFuncDecl *fn);

static QudsValueClassDecl *instantiate_vclass(Sema *s, QudsValueClassDecl *tmpl,
                                              const QudsType *args, size_t arg_count, QudsSpan span) {
    if (arg_count != tmpl->type_param_count) {
        quds_diag_errorf(s->diags, span, "E200",
                         "value class '%.*s' expects %zu type arguments, got %zu",
                         (int)tmpl->name.len, tmpl->name.data, tmpl->type_param_count, arg_count);
        return NULL;
    }

    QudsBuf mname;
    quds_buf_init(&mname);
    quds_buf_append_n(&mname, tmpl->name.data, tmpl->name.len);
    for (size_t i = 0; i < arg_count; i++) {
        quds_buf_append(&mname, "__");
        quds_type_mangle(args[i], &mname);
    }
    QudsStrView mangled = quds_sv_from_cstr(quds_arena_strdup(s->arena, mname.data, mname.len));
    quds_buf_free(&mname);

    for (size_t i = 0; i < s->prog->mono_vclass_count; i++) {
        if (quds_sv_eq(s->prog->mono_vclasses[i]->mangled_name, mangled)) {
            return s->prog->mono_vclasses[i];
        }
    }

    QudsValueClassDecl *spec = QUDS_ARENA_NEW(s->arena, QudsValueClassDecl);
    spec->name = tmpl->name;
    spec->mangled_name = mangled;
    spec->span = tmpl->span;
    spec->field_count = tmpl->field_count;
    spec->fields = QUDS_ARENA_NEW_ARRAY(s->arena, QudsFieldDecl, tmpl->field_count ? tmpl->field_count : 1);
    for (size_t f = 0; f < tmpl->field_count; f++) {
        spec->fields[f] = tmpl->fields[f];
        spec->fields[f].type_ref = clone_type_ref(s->arena, tmpl->fields[f].type_ref);
        spec->fields[f].default_expr = clone_expr(s->arena, tmpl->fields[f].default_expr);
    }
    spec->method_count = tmpl->method_count;
    spec->methods = QUDS_ARENA_NEW_ARRAY(s->arena, QudsFuncDecl *, tmpl->method_count ? tmpl->method_count : 1);
    for (size_t m = 0; m < tmpl->method_count; m++) {
        spec->methods[m] = clone_func(s->arena, tmpl->methods[m], spec);
    }

    if (s->prog->mono_vclass_count >= s->prog->mono_vclass_cap) {
        size_t nc = s->prog->mono_vclass_cap ? s->prog->mono_vclass_cap * 2 : 8;
        QudsValueClassDecl **next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsValueClassDecl *, nc);
        if (s->prog->mono_vclass_count > 0) {
            memcpy(next, s->prog->mono_vclasses, sizeof(QudsValueClassDecl *) * s->prog->mono_vclass_count);
        }
        s->prog->mono_vclasses = next;
        s->prog->mono_vclass_cap = nc;
    }
    s->prog->mono_vclasses[s->prog->mono_vclass_count++] = spec;

    TypeBinding *binds = QUDS_ARENA_NEW_ARRAY(s->arena, TypeBinding, arg_count ? arg_count : 1);
    for (size_t i = 0; i < arg_count; i++) {
        binds[i].name = tmpl->type_params[i];
        binds[i].type = args[i];
    }

    TypeEnv saved_env = s->type_env;
    QudsFuncDecl *saved_fn = s->cur_func;
    s->type_env.bindings = binds;
    s->type_env.count = arg_count;

    for (size_t f = 0; f < spec->field_count; f++) {
        resolve_type_ref(s, &spec->fields[f].type_ref);
    }
    for (size_t m = 0; m < spec->method_count; m++) {
        QudsFuncDecl *fn = spec->methods[m];
        for (size_t p = 0; p < fn->param_count; p++) {
            resolve_type_ref(s, &fn->params[p].type_ref);
        }
        if (fn->has_return_type) {
            fn->resolved_return_type = resolve_type_ref(s, &fn->return_type_ref);
        } else if (!fn->is_expr_body) {
            fn->resolved_return_type = quds_type_primitive(TY_VOID);
        }
        check_func_body(s, fn);
    }

    s->type_env = saved_env;
    s->cur_func = saved_fn;
    return spec;
}

static QudsFuncDecl *instantiate_func(Sema *s, QudsFuncDecl *tmpl,
                                      const QudsType *args, size_t arg_count, QudsSpan span) {
    if (arg_count != tmpl->type_param_count) {
        quds_diag_errorf(s->diags, span, "E200",
                         "generic function '%.*s' expects %zu type arguments, got %zu",
                         (int)tmpl->name.len, tmpl->name.data, tmpl->type_param_count, arg_count);
        return NULL;
    }

    QudsBuf mname;
    quds_buf_init(&mname);
    quds_buf_append_n(&mname, tmpl->name.data, tmpl->name.len);
    for (size_t i = 0; i < arg_count; i++) {
        quds_buf_append(&mname, "__");
        quds_type_mangle(args[i], &mname);
    }
    QudsStrView mangled = quds_sv_from_cstr(quds_arena_strdup(s->arena, mname.data, mname.len));
    quds_buf_free(&mname);

    for (size_t i = 0; i < s->prog->mono_func_count; i++) {
        if (quds_sv_eq(s->prog->mono_funcs[i]->mangled_name, mangled)) {
            return s->prog->mono_funcs[i];
        }
    }

    QudsFuncDecl *spec = clone_func(s->arena, tmpl, tmpl->owner_vclass);
    spec->mangled_name = mangled;

    if (s->prog->mono_func_count >= s->prog->mono_func_cap) {
        size_t nc = s->prog->mono_func_cap ? s->prog->mono_func_cap * 2 : 8;
        QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsFuncDecl *, nc);
        if (s->prog->mono_func_count > 0) {
            memcpy(next, s->prog->mono_funcs, sizeof(QudsFuncDecl *) * s->prog->mono_func_count);
        }
        s->prog->mono_funcs = next;
        s->prog->mono_func_cap = nc;
    }
    s->prog->mono_funcs[s->prog->mono_func_count++] = spec;

    TypeBinding *binds = QUDS_ARENA_NEW_ARRAY(s->arena, TypeBinding, arg_count ? arg_count : 1);
    for (size_t i = 0; i < arg_count; i++) {
        binds[i].name = tmpl->type_params[i];
        binds[i].type = args[i];
    }

    TypeEnv saved_env = s->type_env;
    QudsFuncDecl *saved_fn = s->cur_func;
    Scope *saved_scope = s->scope;
    /* Jump to global scope while checking top-level specialization */
    Scope *global = s->scope;
    while (global->parent) global = global->parent;
    s->scope = global;
    s->type_env.bindings = binds;
    s->type_env.count = arg_count;

    for (size_t p = 0; p < spec->param_count; p++) {
        resolve_type_ref(s, &spec->params[p].type_ref);
    }
    if (spec->has_return_type) {
        spec->resolved_return_type = resolve_type_ref(s, &spec->return_type_ref);
    } else if (!spec->is_expr_body) {
        spec->resolved_return_type = quds_type_primitive(TY_VOID);
    }
    check_func_body(s, spec);

    s->scope = saved_scope;
    s->type_env = saved_env;
    s->cur_func = saved_fn;
    return spec;
}

static QudsType resolve_type_ref(Sema *s, QudsTypeRef *tr) {
    QudsStrView n = tr->name;
    QudsType out = quds_type_primitive(TY_ERROR);

    /* 1. Check active generic TypeEnv first */
    for (size_t i = 0; i < s->type_env.count; i++) {
        if (quds_sv_eq(s->type_env.bindings[i].name, n)) {
            out = s->type_env.bindings[i].type;
            goto wrap_optional;
        }
    }

    if (quds_sv_eq_cstr(n, "void")) out = quds_type_primitive(TY_VOID);
    else if (quds_sv_eq_cstr(n, "bool")) out = quds_type_primitive(TY_BOOL);
    else if (quds_sv_eq_cstr(n, "int") || quds_sv_eq_cstr(n, "i64")) out = quds_type_primitive(TY_I64);
    else if (quds_sv_eq_cstr(n, "i8")) out = quds_type_primitive(TY_I8);
    else if (quds_sv_eq_cstr(n, "i16")) out = quds_type_primitive(TY_I16);
    else if (quds_sv_eq_cstr(n, "i32")) out = quds_type_primitive(TY_I32);
    else if (quds_sv_eq_cstr(n, "u8")) out = quds_type_primitive(TY_U8);
    else if (quds_sv_eq_cstr(n, "u16")) out = quds_type_primitive(TY_U16);
    else if (quds_sv_eq_cstr(n, "u32")) out = quds_type_primitive(TY_U32);
    else if (quds_sv_eq_cstr(n, "u64")) out = quds_type_primitive(TY_U64);
    else if (quds_sv_eq_cstr(n, "isize")) out = quds_type_primitive(TY_ISIZE);
    else if (quds_sv_eq_cstr(n, "usize")) out = quds_type_primitive(TY_USIZE);
    else if (quds_sv_eq_cstr(n, "f32")) out = quds_type_primitive(TY_F32);
    else if (quds_sv_eq_cstr(n, "double") || quds_sv_eq_cstr(n, "float") || quds_sv_eq_cstr(n, "f64"))
        out = quds_type_primitive(TY_F64);
    else if (quds_sv_eq_cstr(n, "String")) out = quds_type_primitive(TY_STRING);
    else if (quds_sv_eq_cstr(n, "Arena")) out = quds_type_primitive(TY_ARENA);
    else if (quds_sv_eq_cstr(n, "List")) {
        if (tr->type_arg_count != 1) {
            quds_diag_errorf(s->diags, tr->span, "E200", "List<T> requires 1 type argument");
        } else {
            QudsType elem = resolve_type_ref(s, &tr->type_args[0]);
            out = quds_type_list(s->arena, elem);
            register_mono_list(s, out);
        }
    } else if (quds_sv_eq_cstr(n, "Map")) {
        if (tr->type_arg_count != 2) {
            quds_diag_errorf(s->diags, tr->span, "E200", "Map<K, V> requires 2 type arguments");
        } else {
            QudsType k = resolve_type_ref(s, &tr->type_args[0]);
            QudsType v = resolve_type_ref(s, &tr->type_args[1]);
            out = quds_type_map(s->arena, k, v);
            register_mono_map(s, out);
        }
    } else if (quds_sv_eq_cstr(n, "Optional")) {
        if (tr->type_arg_count != 1) {
            quds_diag_errorf(s->diags, tr->span, "E200", "Optional<T> requires 1 type argument");
        } else {
            QudsType elem = resolve_type_ref(s, &tr->type_args[0]);
            out = quds_type_optional(s->arena, elem);
            register_mono_opt(s, out);
        }
    } else if (quds_sv_eq_cstr(n, "Result")) {
        if (tr->type_arg_count != 2) {
            quds_diag_errorf(s->diags, tr->span, "E200", "Result<T, E> requires 2 type arguments");
        } else {
            QudsType ok = resolve_type_ref(s, &tr->type_args[0]);
            QudsType err = resolve_type_ref(s, &tr->type_args[1]);
            out = quds_type_result(s->arena, ok, err);
            register_mono_res(s, out);
        }
    } else {
        QudsValueClassDecl *vc = find_vclass(s->prog, n);
        if (vc) {
            if (vc->type_param_count > 0) {
                QudsType *targs = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, tr->type_arg_count ? tr->type_arg_count : 1);
                for (size_t i = 0; i < tr->type_arg_count; i++) {
                    targs[i] = resolve_type_ref(s, &tr->type_args[i]);
                }
                QudsValueClassDecl *spec = instantiate_vclass(s, vc, targs, tr->type_arg_count, tr->span);
                if (spec) out = quds_type_vclass(spec);
            } else {
                out = quds_type_vclass(vc);
            }
        } else {
            quds_diag_errorf(s->diags, tr->span, "E200", "unknown type '%.*s'", (int)n.len, n.data);
        }
    }

wrap_optional:
    if (tr->is_optional_suffix && out.kind != TY_ERROR) {
        out = quds_type_optional(s->arena, out);
        register_mono_opt(s, out);
    }
    tr->resolved = out;
    return out;
}

static bool eval_const_int(const QudsExpr *e, int64_t *out) {
    if (!e) return false;
    switch (e->kind) {
        case EXPR_INT: *out = e->as.int_val; return true;
        case EXPR_UNARY:
            if (e->as.unary.op == UNOP_NEG && eval_const_int(e->as.unary.operand, out)) {
                *out = -(*out);
                return true;
            }
            return false;
        case EXPR_BINARY: {
            int64_t l = 0, r = 0;
            if (!eval_const_int(e->as.binary.left, &l) || !eval_const_int(e->as.binary.right, &r)) return false;
            switch (e->as.binary.op) {
                case BINOP_ADD: *out = l + r; return true;
                case BINOP_SUB: *out = l - r; return true;
                case BINOP_MUL: *out = l * r; return true;
                case BINOP_IDIV: if (r == 0) return false; *out = l / r; return true;
                default: return false;
            }
        }
        default: return false;
    }
}

static bool is_const_expr(const QudsExpr *e) {
    if (!e) return false;
    switch (e->kind) {
        case EXPR_INT:
        case EXPR_FLOAT:
        case EXPR_BOOL:
        case EXPR_STRING:
            return true;
        case EXPR_IDENT:
            return e->as.ident.is_top_const;
        case EXPR_UNARY:
            return is_const_expr(e->as.unary.operand);
        case EXPR_BINARY:
            return is_const_expr(e->as.binary.left) && is_const_expr(e->as.binary.right);
        case EXPR_CAST:
            return is_const_expr(e->as.cast.expr);
        default:
            return false;
    }
}

static bool check_assignable(QudsExpr *expr, QudsType target) {
    if (expr->type.kind == TY_ERROR || target.kind == TY_ERROR) return true;
    if (quds_type_eq(expr->type, target)) return true;
    if (expr->kind == EXPR_NULL && target.kind == TY_OPTIONAL) {
        expr->type = target;
        return true;
    }
    /* Implicit lift T -> Optional<T> */
    if (target.kind == TY_OPTIONAL && target.elem && check_assignable(expr, *target.elem)) {
        return true;
    }
    if (expr->kind == EXPR_INT && quds_type_is_int(target)) {
        expr->type = target;
        return true;
    }
    if (expr->kind == EXPR_FLOAT && quds_type_is_float(target)) {
        expr->type = target;
        return true;
    }
    if (expr->kind == EXPR_UNARY && expr->as.unary.op == UNOP_NEG) {
        if (expr->as.unary.operand->kind == EXPR_INT && quds_type_is_signed_int(target)) {
            expr->as.unary.operand->type = target;
            expr->type = target;
            return true;
        }
        if (expr->as.unary.operand->kind == EXPR_FLOAT && quds_type_is_float(target)) {
            expr->as.unary.operand->type = target;
            expr->type = target;
            return true;
        }
    }
    return false;
}

static QudsType check_expr(Sema *s, QudsExpr *e, QudsType expected_hint);

static void check_call_args_against_params(Sema *s, QudsExpr *call,
                                           const char *callee_label,
                                           const QudsParam *params, size_t param_count,
                                           const QudsFieldDecl *fields, size_t field_count) {
    bool is_ctor = (fields != NULL);
    size_t target_count = is_ctor ? field_count : param_count;
    int *order = QUDS_ARENA_NEW_ARRAY(s->arena, int, target_count ? target_count : 1);
    for (size_t i = 0; i < target_count; i++) order[i] = -1;

    size_t next_pos = 0;
    bool seen_named = false;
    for (size_t i = 0; i < call->as.call.arg_count; i++) {
        QudsArg *arg = &call->as.call.args[i];
        int idx = -1;
        if (arg->is_named) {
            seen_named = true;
            for (size_t j = 0; j < target_count; j++) {
                QudsStrView pname = is_ctor ? fields[j].name : params[j].name;
                if (quds_sv_eq(pname, arg->name)) {
                    idx = (int)j;
                    break;
                }
            }
            if (idx < 0) {
                check_expr(s, arg->value, quds_type_primitive(TY_UNKNOWN));
                quds_diag_errorf(s->diags, arg->span, "E210",
                                 "unknown named argument '%.*s' in call to '%s'",
                                 (int)arg->name.len, arg->name.data, callee_label);
                continue;
            }
        } else {
            if (seen_named) {
                check_expr(s, arg->value, quds_type_primitive(TY_UNKNOWN));
                quds_diag_errorf(s->diags, arg->span, "E211",
                                 "positional argument cannot follow named argument in call to '%s'",
                                 callee_label);
                continue;
            }
            if (next_pos >= target_count) {
                check_expr(s, arg->value, quds_type_primitive(TY_UNKNOWN));
                quds_diag_errorf(s->diags, arg->span, "E212",
                                 "too many arguments in call to '%s' (expected at most %zu)",
                                 callee_label, target_count);
                continue;
            }
            idx = (int)next_pos++;
        }

        if (order[idx] != -1) {
            check_expr(s, arg->value, quds_type_primitive(TY_UNKNOWN));
            QudsStrView pname = is_ctor ? fields[idx].name : params[idx].name;
            quds_diag_errorf(s->diags, arg->span, "E213",
                             "duplicate argument for parameter '%.*s' in call to '%s'",
                             (int)pname.len, pname.data, callee_label);
            continue;
        }

        QudsType expected = is_ctor ? fields[idx].type_ref.resolved : params[idx].type_ref.resolved;
        check_expr(s, arg->value, expected);
        if (!check_assignable(arg->value, expected)) {
            quds_diag_errorf(s->diags, arg->span, "E214",
                             "argument type mismatch in call to '%s': expected '%s', got '%s'",
                             callee_label, quds_type_name(expected), quds_type_name(arg->value->type));
        }

        if (!is_ctor && params[idx].is_mut) {
            if (arg->value->kind != EXPR_IDENT) {
                quds_diag_errorf(s->diags, arg->span, "E215",
                                 "'mut' parameter '%.*s' requires a mutable variable",
                                 (int)params[idx].name.len, params[idx].name.data);
            } else {
                Symbol *sym = scope_find_any(s->scope, arg->value->as.ident.name);
                if (!sym || !sym->is_mutable) {
                    quds_diag_errorf(s->diags, arg->span, "E215",
                                     "cannot pass immutable binding '%.*s' to 'mut' parameter '%.*s'",
                                     (int)arg->value->as.ident.name.len, arg->value->as.ident.name.data,
                                     (int)params[idx].name.len, params[idx].name.data);
                }
            }
        }
        /* Ownership transfer for `take` parameter */
        if (!is_ctor && params[idx].is_take) {
            QudsExpr *src_id = arg->value;
            if (src_id->kind == EXPR_MOVE) src_id = src_id->as.move_expr.inner;
            if (src_id->kind == EXPR_IDENT) {
                Symbol *sym = scope_find_any(s->scope, src_id->as.ident.name);
                if (sym && quds_type_needs_drop(sym->type)) {
                    sym->is_moved = true;
                    sym->moved_span = arg->span;
                    sym->mem_tier = MEM_MOVED;
                }
            }
        }
        order[idx] = (int)i;
    }

    for (size_t j = 0; j < target_count; j++) {
        if (order[j] == -1) {
            if (is_ctor && fields[j].default_expr != NULL) continue;
            QudsStrView pname = is_ctor ? fields[j].name : params[j].name;
            quds_diag_errorf(s->diags, call->span, "E216",
                             "missing required argument '%.*s' in call to '%s'",
                             (int)pname.len, pname.data, callee_label);
        }
    }

    call->as.call.arg_order = order;
    call->as.call.param_count = target_count;
}

static bool require_mutable_receiver(Sema *s, QudsExpr *recv, QudsSpan span, const char *method_name) {
    if (recv->kind == EXPR_IDENT) {
        Symbol *sym = scope_find_any(s->scope, recv->as.ident.name);
        if (sym && sym->is_mutable) return true;
        quds_diag_errorf(s->diags, span, "E223",
                         "cannot call mutating method '%s' on immutable binding '%.*s'",
                         method_name, (int)recv->as.ident.name.len, recv->as.ident.name.data);
        return false;
    }
    return true;
}

static QudsType check_expr(Sema *s, QudsExpr *e, QudsType expected_hint) {
    if (!e) return quds_type_primitive(TY_ERROR);

    switch (e->kind) {
        case EXPR_INT:
            e->type = quds_type_primitive(TY_I64);
            return e->type;
        case EXPR_FLOAT:
            e->type = quds_type_primitive(TY_F64);
            return e->type;
        case EXPR_BOOL:
            e->type = quds_type_primitive(TY_BOOL);
            return e->type;
        case EXPR_STRING:
            e->type = quds_type_primitive(TY_STRING);
            return e->type;
        case EXPR_NULL:
            if (expected_hint.kind == TY_OPTIONAL) {
                e->type = expected_hint;
                register_mono_opt(s, expected_hint);
                return e->type;
            }
            quds_diag_errorf(s->diags, e->span, "E219",
                             "cannot infer Optional type for 'null'/'missing'; add a type annotation (e.g. 'int?')");
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        case EXPR_ARENA_NEW:
            e->type = quds_type_primitive(TY_ARENA);
            return e->type;
        case EXPR_INTERP:
            check_noalloc_violation(s, e->span, "string interpolation");
            for (size_t i = 0; i < e->as.interp.count; i++) {
                QudsType pt = check_expr(s, e->as.interp.parts[i], quds_type_primitive(TY_UNKNOWN));
                if (pt.kind == TY_VOID) {
                    quds_diag_errorf(s->diags, e->as.interp.parts[i]->span, "E234",
                                     "cannot interpolate 'void' expression");
                }
            }
            e->type = quds_type_primitive(TY_STRING);
            return e->type;
        case EXPR_LIST_LIT: {
            check_noalloc_violation(s, e->span, "List literal allocation");
            QudsType elem_t = quds_type_primitive(TY_UNKNOWN);
            if (expected_hint.kind == TY_LIST && expected_hint.elem) {
                elem_t = *expected_hint.elem;
            }
            if (e->as.list_lit.count == 0) {
                if (elem_t.kind == TY_UNKNOWN) {
                    quds_diag_errorf(s->diags, e->span, "E219",
                                     "empty list literal '[]' requires an explicit List<T> type annotation");
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
            } else {
                for (size_t i = 0; i < e->as.list_lit.count; i++) {
                    QudsType it = check_expr(s, e->as.list_lit.items[i], elem_t);
                    if (elem_t.kind == TY_UNKNOWN) {
                        elem_t = it;
                    } else if (!check_assignable(e->as.list_lit.items[i], elem_t)) {
                        quds_diag_errorf(s->diags, e->as.list_lit.items[i]->span, "E221",
                                         "list element type mismatch: expected '%s', got '%s'",
                                         quds_type_name(elem_t), quds_type_name(it));
                    }
                }
            }
            e->type = quds_type_list(s->arena, elem_t);
            register_mono_list(s, e->type);
            return e->type;
        }
        case EXPR_MAP_LIT: {
            check_noalloc_violation(s, e->span, "Map literal allocation");
            QudsType kt = quds_type_primitive(TY_UNKNOWN);
            QudsType vt = quds_type_primitive(TY_UNKNOWN);
            if (expected_hint.kind == TY_MAP && expected_hint.key && expected_hint.val) {
                kt = *expected_hint.key;
                vt = *expected_hint.val;
            }
            if (e->as.map_lit.count == 0) {
                if (kt.kind == TY_UNKNOWN || vt.kind == TY_UNKNOWN) {
                    quds_diag_errorf(s->diags, e->span, "E219",
                                     "empty 'map:' literal requires an explicit Map<K, V> type annotation");
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
            } else {
                for (size_t i = 0; i < e->as.map_lit.count; i++) {
                    QudsType ek = check_expr(s, e->as.map_lit.entries[i].key, kt);
                    QudsType ev = check_expr(s, e->as.map_lit.entries[i].value, vt);
                    if (kt.kind == TY_UNKNOWN) kt = ek;
                    else if (!check_assignable(e->as.map_lit.entries[i].key, kt)) {
                        quds_diag_errorf(s->diags, e->as.map_lit.entries[i].key->span, "E221",
                                         "map key type mismatch: expected '%s', got '%s'",
                                         quds_type_name(kt), quds_type_name(ek));
                    }
                    if (vt.kind == TY_UNKNOWN) vt = ev;
                    else if (!check_assignable(e->as.map_lit.entries[i].value, vt)) {
                        quds_diag_errorf(s->diags, e->as.map_lit.entries[i].value->span, "E221",
                                         "map value type mismatch: expected '%s', got '%s'",
                                         quds_type_name(vt), quds_type_name(ev));
                    }
                }
            }
            e->type = quds_type_map(s->arena, kt, vt);
            register_mono_map(s, e->type);
            return e->type;
        }
        case EXPR_OK: {
            QudsType ok_hint = (expected_hint.kind == TY_RESULT && expected_hint.ok)
                                   ? *expected_hint.ok
                                   : quds_type_primitive(TY_UNKNOWN);
            QudsType vt = check_expr(s, e->as.wrap.value, ok_hint);
            if (expected_hint.kind == TY_RESULT && expected_hint.ok && expected_hint.err) {
                if (!check_assignable(e->as.wrap.value, *expected_hint.ok)) {
                    quds_diag_errorf(s->diags, e->span, "E221",
                                     "Ok(...) value type '%s' does not match expected '%s'",
                                     quds_type_name(vt), quds_type_name(*expected_hint.ok));
                }
                e->type = expected_hint;
                register_mono_res(s, e->type);
                return e->type;
            }
            quds_diag_errorf(s->diags, e->span, "E219",
                             "cannot infer Result<T, E> error type for Ok(...); add a Result<T, E> type annotation or return type");
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_ERR: {
            QudsType err_hint = (expected_hint.kind == TY_RESULT && expected_hint.err)
                                    ? *expected_hint.err
                                    : quds_type_primitive(TY_UNKNOWN);
            QudsType vt = check_expr(s, e->as.wrap.value, err_hint);
            if (expected_hint.kind == TY_RESULT && expected_hint.ok && expected_hint.err) {
                if (!check_assignable(e->as.wrap.value, *expected_hint.err)) {
                    quds_diag_errorf(s->diags, e->span, "E221",
                                     "Error(...) value type '%s' does not match expected '%s'",
                                     quds_type_name(vt), quds_type_name(*expected_hint.err));
                }
                e->type = expected_hint;
                register_mono_res(s, e->type);
                return e->type;
            }
            quds_diag_errorf(s->diags, e->span, "E219",
                             "cannot infer Result<T, E> ok type for Error(...); add a Result<T, E> type annotation or return type");
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_MOVE: {
            QudsType inner_t = check_expr(s, e->as.move_expr.inner, expected_hint);
            if (e->as.move_expr.inner->kind == EXPR_IDENT) {
                Symbol *sym = scope_find_any(s->scope, e->as.move_expr.inner->as.ident.name);
                if (sym && quds_type_needs_drop(sym->type)) {
                    sym->is_moved = true;
                    sym->moved_span = e->span;
                    sym->mem_tier = MEM_MOVED;
                }
            }
            e->type = inner_t;
            return e->type;
        }
        case EXPR_IDENT: {
            Symbol *sym = scope_find_any(s->scope, e->as.ident.name);
            if (sym) {
                if (sym->is_moved) {
                    quds_diag_errorf(s->diags, e->span, "E250",
                                     "use of moved value '%.*s' (ownership was previously transferred at line %u)",
                                     (int)sym->name.len, sym->name.data, sym->moved_span.line);
                }
                e->as.ident.sym_id = sym->sym_id;
                e->as.ident.is_mut_param = sym->is_mut_param;
                e->as.ident.is_top_const = sym->is_top_const;
                e->type = sym->type;
                return e->type;
            }
            if (s->cur_func && s->cur_func->owner_vclass) {
                int fi = find_field_index(s->cur_func->owner_vclass, e->as.ident.name);
                if (fi >= 0) {
                    e->as.ident.is_field_of_self = true;
                    e->type = s->cur_func->owner_vclass->fields[fi].type_ref.resolved;
                    return e->type;
                }
            }
            quds_diag_errorf(s->diags, e->span, "E201",
                             "undefined identifier '%.*s'",
                             (int)e->as.ident.name.len, e->as.ident.name.data);
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_UNARY: {
            QudsType ot = check_expr(s, e->as.unary.operand, expected_hint);
            if (ot.kind == TY_ERROR) {
                e->type = ot;
                return ot;
            }
            switch (e->as.unary.op) {
                case UNOP_NEG:
                    if (!quds_type_is_signed_int(ot) && !quds_type_is_float(ot)) {
                        quds_diag_errorf(s->diags, e->span, "E202",
                                         "unary '-' cannot be applied to type '%s'", quds_type_name(ot));
                        e->type = quds_type_primitive(TY_ERROR);
                    } else {
                        e->type = ot;
                    }
                    break;
                case UNOP_NOT:
                    if (ot.kind != TY_BOOL) {
                        quds_diag_errorf(s->diags, e->span, "E202",
                                         "'not' requires 'bool', got '%s'", quds_type_name(ot));
                        e->type = quds_type_primitive(TY_ERROR);
                    } else {
                        e->type = quds_type_primitive(TY_BOOL);
                    }
                    break;
                case UNOP_BITNOT:
                    if (!quds_type_is_int(ot)) {
                        quds_diag_errorf(s->diags, e->span, "E202",
                                         "'~' requires integer type, got '%s'", quds_type_name(ot));
                        e->type = quds_type_primitive(TY_ERROR);
                    } else {
                        e->type = ot;
                    }
                    break;
            }
            return e->type;
        }
        case EXPR_BINARY: {
            QudsType lt = check_expr(s, e->as.binary.left, quds_type_primitive(TY_UNKNOWN));
            QudsType rt = check_expr(s, e->as.binary.right, lt);
            if (lt.kind == TY_ERROR || rt.kind == TY_ERROR) {
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            if (!quds_type_eq(lt, rt)) {
                if (check_assignable(e->as.binary.right, lt)) rt = e->as.binary.right->type;
                else if (check_assignable(e->as.binary.left, rt)) lt = e->as.binary.left->type;
            }
            QudsBinOp op = e->as.binary.op;
            if (op == BINOP_ADD && lt.kind == TY_STRING && rt.kind == TY_STRING) {
                check_noalloc_violation(s, e->span, "String concatenation");
                e->type = quds_type_primitive(TY_STRING);
                return e->type;
            }
            if (op == BINOP_AND || op == BINOP_OR) {
                if (lt.kind != TY_BOOL || rt.kind != TY_BOOL) {
                    quds_diag_errorf(s->diags, e->span, "E203",
                                     "logical operator requires 'bool' operands, got '%s' and '%s'",
                                     quds_type_name(lt), quds_type_name(rt));
                    e->type = quds_type_primitive(TY_ERROR);
                } else {
                    e->type = quds_type_primitive(TY_BOOL);
                }
                return e->type;
            }
            if (op == BINOP_EQ || op == BINOP_NEQ) {
                if (!quds_type_eq(lt, rt)) {
                    quds_diag_errorf(s->diags, e->span, "E204",
                                     "cannot compare '%s' with '%s'", quds_type_name(lt), quds_type_name(rt));
                    e->type = quds_type_primitive(TY_ERROR);
                } else {
                    e->type = quds_type_primitive(TY_BOOL);
                }
                return e->type;
            }
            if (op == BINOP_LT || op == BINOP_LTE || op == BINOP_GT || op == BINOP_GTE) {
                if (!quds_type_eq(lt, rt) || (!quds_type_is_numeric(lt) && lt.kind != TY_STRING)) {
                    quds_diag_errorf(s->diags, e->span, "E204",
                                     "ordering comparison requires matching numeric or String types, got '%s' and '%s'",
                                     quds_type_name(lt), quds_type_name(rt));
                    e->type = quds_type_primitive(TY_ERROR);
                } else {
                    e->type = quds_type_primitive(TY_BOOL);
                }
                return e->type;
            }
            if (op == BINOP_BITAND || op == BINOP_BITOR || op == BINOP_BITXOR ||
                op == BINOP_SHL || op == BINOP_SHR || op == BINOP_MOD || op == BINOP_IDIV) {
                if (!quds_type_eq(lt, rt) || !quds_type_is_int(lt)) {
                    quds_diag_errorf(s->diags, e->span, "E205",
                                     "integer operator requires matching integer operands, got '%s' and '%s'",
                                     quds_type_name(lt), quds_type_name(rt));
                    e->type = quds_type_primitive(TY_ERROR);
                } else {
                    e->type = lt;
                }
                return e->type;
            }
            if (!quds_type_eq(lt, rt) || !quds_type_is_numeric(lt)) {
                quds_diag_errorf(s->diags, e->span, "E206",
                                 "arithmetic requires matching numeric types (use 'to Type' to convert), got '%s' and '%s'",
                                 quds_type_name(lt), quds_type_name(rt));
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->type = lt;
            return e->type;
        }
        case EXPR_CAST: {
            QudsType src_t = check_expr(s, e->as.cast.expr, quds_type_primitive(TY_UNKNOWN));
            QudsType dst_t = resolve_type_ref(s, &e->as.cast.target);
            if (src_t.kind == TY_ERROR || dst_t.kind == TY_ERROR) {
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            bool ok = quds_type_eq(src_t, dst_t) ||
                      (quds_type_is_numeric(src_t) && quds_type_is_numeric(dst_t)) ||
                      (src_t.kind == TY_BOOL && quds_type_is_int(dst_t)) ||
                      (dst_t.kind == TY_STRING && (quds_type_is_numeric(src_t) || src_t.kind == TY_BOOL));
            if (!ok) {
                quds_diag_errorf(s->diags, e->span, "E207",
                                 "cannot convert '%s' to '%s'", quds_type_name(src_t), quds_type_name(dst_t));
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->type = dst_t;
            return e->type;
        }
        case EXPR_INDEX: {
            QudsType obj_t = check_expr(s, e->as.index_expr.object, quds_type_primitive(TY_UNKNOWN));
            if (obj_t.kind == TY_LIST && obj_t.elem) {
                QudsType it = check_expr(s, e->as.index_expr.index, quds_type_primitive(TY_I64));
                if (it.kind != TY_ERROR && !quds_type_is_int(it)) {
                    quds_diag_errorf(s->diags, e->as.index_expr.index->span, "E230",
                                     "List index must be integer, got '%s'", quds_type_name(it));
                }
                e->type = *obj_t.elem;
                return e->type;
            }
            if (obj_t.kind == TY_MAP && obj_t.key && obj_t.val) {
                QudsType kt = check_expr(s, e->as.index_expr.index, *obj_t.key);
                if (!check_assignable(e->as.index_expr.index, *obj_t.key)) {
                    quds_diag_errorf(s->diags, e->as.index_expr.index->span, "E221",
                                     "Map key type mismatch: expected '%s', got '%s'",
                                     quds_type_name(*obj_t.key), quds_type_name(kt));
                }
                e->type = quds_type_optional(s->arena, *obj_t.val);
                register_mono_opt(s, e->type);
                return e->type;
            }
            quds_diag_errorf(s->diags, e->span, "E208",
                             "type '%s' does not support indexing", quds_type_name(obj_t));
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_COALESCE: {
            QudsType lt = check_expr(s, e->as.coalesce.left, quds_type_primitive(TY_UNKNOWN));
            if (lt.kind != TY_OPTIONAL || !lt.elem) {
                if (lt.kind != TY_ERROR) {
                    quds_diag_errorf(s->diags, e->as.coalesce.left->span, "E218",
                                     "operator ?\? requires an Optional<T> on the left, got '%s'", quds_type_name(lt));
                }
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            QudsType rt = check_expr(s, e->as.coalesce.right, *lt.elem);
            if (!check_assignable(e->as.coalesce.right, *lt.elem)) {
                quds_diag_errorf(s->diags, e->as.coalesce.right->span, "E218",
                                 "operator ?\? fallback type '%s' does not match '%s'",
                                 quds_type_name(rt), quds_type_name(*lt.elem));
            }
            e->type = *lt.elem;
            return e->type;
        }
        case EXPR_TRY_PROP: {
            QudsType it = check_expr(s, e->as.try_prop.inner, quds_type_primitive(TY_UNKNOWN));
            if (it.kind != TY_RESULT || !it.ok || !it.err) {
                if (it.kind != TY_ERROR) {
                    quds_diag_errorf(s->diags, e->span, "E252",
                                     "'?' propagation requires Result<T, E>, got '%s'", quds_type_name(it));
                }
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->as.try_prop.err_type = *it.err;
            if (s->try_catch_err_slot != NULL) {
                e->as.try_prop.inside_try_catch = true;
                if (s->try_catch_err_slot->kind == TY_UNKNOWN) {
                    *s->try_catch_err_slot = *it.err;
                } else if (!quds_type_eq(*s->try_catch_err_slot, *it.err)) {
                    quds_diag_errorf(s->diags, e->span, "E252",
                                     "incompatible error types inside 'try:' block ('%s' vs '%s')",
                                     quds_type_name(*s->try_catch_err_slot), quds_type_name(*it.err));
                }
            } else {
                QudsType fn_ret = s->cur_func ? s->cur_func->resolved_return_type : quds_type_primitive(TY_VOID);
                if (fn_ret.kind != TY_RESULT || !fn_ret.err || !quds_type_eq(*fn_ret.err, *it.err)) {
                    quds_diag_errorf(s->diags, e->span, "E252",
                                     "'?' requires enclosing function to return Result<_, %s> (or be inside 'try:')",
                                     quds_type_name(*it.err));
                }
            }
            e->type = *it.ok;
            return e->type;
        }
        case EXPR_TRY_ELSE: {
            QudsType it = check_expr(s, e->as.try_else.inner, quds_type_primitive(TY_UNKNOWN));
            if (it.kind != TY_RESULT || !it.ok) {
                if (it.kind != TY_ERROR) {
                    quds_diag_errorf(s->diags, e->as.try_else.inner->span, "E252",
                                     "'try <expr> else <fallback>' requires Result<T, E>, got '%s'",
                                     quds_type_name(it));
                }
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            QudsType ft = check_expr(s, e->as.try_else.fallback, *it.ok);
            if (!check_assignable(e->as.try_else.fallback, *it.ok)) {
                quds_diag_errorf(s->diags, e->as.try_else.fallback->span, "E218",
                                 "'try ... else' fallback type '%s' does not match '%s'",
                                 quds_type_name(ft), quds_type_name(*it.ok));
            }
            e->type = *it.ok;
            return e->type;
        }
        case EXPR_FIELD: {
            QudsType obj_t = check_expr(s, e->as.field.object, quds_type_primitive(TY_UNKNOWN));
            if (obj_t.kind == TY_ERROR) {
                e->type = obj_t;
                return obj_t;
            }
            QudsStrView fn = e->as.field.field_name;
            if (obj_t.kind == TY_STRING) {
                if (quds_sv_eq_cstr(fn, "byteLength")) { e->as.field.builtin_prop = BP_STR_BYTE_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
                if (quds_sv_eq_cstr(fn, "charLength")) { e->as.field.builtin_prop = BP_STR_CHAR_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
                if (quds_sv_eq_cstr(fn, "graphemeLength")) { e->as.field.builtin_prop = BP_STR_GRAPHEME_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
                if (quds_sv_eq_cstr(fn, "isSso")) { e->as.field.builtin_prop = BP_STR_IS_SSO; e->type = quds_type_primitive(TY_BOOL); return e->type; }
            } else if (obj_t.kind == TY_LIST) {
                if (quds_sv_eq_cstr(fn, "length") || quds_sv_eq_cstr(fn, "len")) { e->as.field.builtin_prop = BP_LIST_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
                if (quds_sv_eq_cstr(fn, "isEmpty")) { e->as.field.builtin_prop = BP_LIST_IS_EMPTY; e->type = quds_type_primitive(TY_BOOL); return e->type; }
            } else if (obj_t.kind == TY_MAP) {
                if (quds_sv_eq_cstr(fn, "length") || quds_sv_eq_cstr(fn, "len")) { e->as.field.builtin_prop = BP_MAP_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
                if (quds_sv_eq_cstr(fn, "isEmpty")) { e->as.field.builtin_prop = BP_MAP_IS_EMPTY; e->type = quds_type_primitive(TY_BOOL); return e->type; }
            } else if (obj_t.kind == TY_RESULT) {
                if (quds_sv_eq_cstr(fn, "isOk")) { e->as.field.builtin_prop = BP_RES_IS_OK; e->type = quds_type_primitive(TY_BOOL); return e->type; }
                if (quds_sv_eq_cstr(fn, "isError")) { e->as.field.builtin_prop = BP_RES_IS_ERR; e->type = quds_type_primitive(TY_BOOL); return e->type; }
            } else if (obj_t.kind == TY_OPTIONAL) {
                if (quds_sv_eq_cstr(fn, "isPresent")) { e->as.field.builtin_prop = BP_OPT_IS_PRESENT; e->type = quds_type_primitive(TY_BOOL); return e->type; }
                if (quds_sv_eq_cstr(fn, "isMissing")) { e->as.field.builtin_prop = BP_OPT_IS_MISSING; e->type = quds_type_primitive(TY_BOOL); return e->type; }
            } else if (obj_t.kind == TY_ARENA) {
                if (quds_sv_eq_cstr(fn, "usedBytes")) { e->as.field.builtin_prop = BP_ARENA_USED; e->type = quds_type_primitive(TY_I64); return e->type; }
            } else if (obj_t.kind == TY_VALUE_CLASS) {
                int idx = find_field_index(obj_t.vclass, fn);
                if (idx >= 0) {
                    e->as.field.field_index = idx;
                    e->type = obj_t.vclass->fields[idx].type_ref.resolved;
                    return e->type;
                }
            }
            quds_diag_errorf(s->diags, e->span, "E208",
                             "type '%s' has no field '%.*s'", quds_type_name(obj_t), (int)fn.len, fn.data);
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_CALL: {
            QudsExpr *callee = e->as.call.callee;
            /* Built-in & value class method calls: obj.method(...) */
            if (callee->kind == EXPR_FIELD) {
                QudsExpr *recv = callee->as.field.object;
                QudsStrView mname = callee->as.field.field_name;
                QudsType recv_t = check_expr(s, recv, quds_type_primitive(TY_UNKNOWN));
                if (recv_t.kind == TY_ERROR) {
                    e->type = recv_t;
                    return recv_t;
                }
                e->as.call.is_method_call = true;
                e->as.call.method_receiver = recv;

                if (recv_t.kind == TY_STRING) {
                    if (quds_sv_eq_cstr(mname, "contains") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        e->as.call.builtin_method = BM_STR_CONTAINS;
                        e->type = quds_type_primitive(TY_BOOL);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "startsWith") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        e->as.call.builtin_method = BM_STR_STARTS_WITH;
                        e->type = quds_type_primitive(TY_BOOL);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "endsWith") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        e->as.call.builtin_method = BM_STR_ENDS_WITH;
                        e->type = quds_type_primitive(TY_BOOL);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "slice") && e->as.call.arg_count == 2) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        check_expr(s, e->as.call.args[1].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_STR_SLICE;
                        e->type = quds_type_primitive(TY_STRING);
                        return e->type;
                    }
                } else if (recv_t.kind == TY_LIST && recv_t.elem) {
                    if (quds_sv_eq_cstr(mname, "add") && e->as.call.arg_count == 1) {
                        check_noalloc_violation(s, e->span, "List.add allocation");
                        require_mutable_receiver(s, recv, e->span, "add");
                        QudsType at = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214",
                                             "List.add expects '%s', got '%s'",
                                             quds_type_name(*recv_t.elem), quds_type_name(at));
                        }
                        e->as.call.builtin_method = BM_LIST_ADD;
                        e->type = quds_type_primitive(TY_VOID);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "pop") && e->as.call.arg_count == 0) {
                        require_mutable_receiver(s, recv, e->span, "pop");
                        e->as.call.builtin_method = BM_LIST_POP;
                        e->type = *recv_t.elem;
                        return e->type;
                    }
                } else if (recv_t.kind == TY_MAP && recv_t.key && recv_t.val) {
                    if (quds_sv_eq_cstr(mname, "set") && e->as.call.arg_count == 2) {
                        check_noalloc_violation(s, e->span, "Map.set allocation");
                        require_mutable_receiver(s, recv, e->span, "set");
                        check_expr(s, e->as.call.args[0].value, *recv_t.key);
                        check_expr(s, e->as.call.args[1].value, *recv_t.val);
                        if (!check_assignable(e->as.call.args[0].value, *recv_t.key) ||
                            !check_assignable(e->as.call.args[1].value, *recv_t.val)) {
                            quds_diag_errorf(s->diags, e->span, "E214", "Map.set key/value type mismatch");
                        }
                        e->as.call.builtin_method = BM_MAP_SET;
                        e->type = quds_type_primitive(TY_VOID);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "contains") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, *recv_t.key);
                        e->as.call.builtin_method = BM_MAP_CONTAINS;
                        e->type = quds_type_primitive(TY_BOOL);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "remove") && e->as.call.arg_count == 1) {
                        require_mutable_receiver(s, recv, e->span, "remove");
                        check_expr(s, e->as.call.args[0].value, *recv_t.key);
                        e->as.call.builtin_method = BM_MAP_REMOVE;
                        e->type = quds_type_primitive(TY_BOOL);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "getOr") && e->as.call.arg_count == 2) {
                        check_expr(s, e->as.call.args[0].value, *recv_t.key);
                        check_expr(s, e->as.call.args[1].value, *recv_t.val);
                        e->as.call.builtin_method = BM_MAP_GET_OR;
                        e->type = *recv_t.val;
                        return e->type;
                    }
                } else if (recv_t.kind == TY_RESULT && recv_t.ok) {
                    if (quds_sv_eq_cstr(mname, "unwrapOr") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, *recv_t.ok);
                        check_assignable(e->as.call.args[0].value, *recv_t.ok);
                        e->as.call.builtin_method = BM_RES_UNWRAP_OR;
                        e->type = *recv_t.ok;
                        return e->type;
                    }
                } else if (recv_t.kind == TY_OPTIONAL && recv_t.elem) {
                    if (quds_sv_eq_cstr(mname, "unwrapOr") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        check_assignable(e->as.call.args[0].value, *recv_t.elem);
                        e->as.call.builtin_method = BM_OPT_UNWRAP_OR;
                        e->type = *recv_t.elem;
                        return e->type;
                    }
                } else if (recv_t.kind == TY_VALUE_CLASS) {
                    QudsFuncDecl *m = find_method(recv_t.vclass, mname);
                    if (m) {
                        if (!m->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc method");
                        e->as.call.resolved_func = m;
                        check_call_args_against_params(s, e, m->name.data, m->params, m->param_count, NULL, 0);
                        e->type = m->resolved_return_type;
                        return e->type;
                    }
                }

                quds_diag_errorf(s->diags, callee->span, "E209",
                                 "type '%s' has no matching method '%.*s'",
                                 quds_type_name(recv_t), (int)mname.len, mname.data);
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }

            if (callee->kind == EXPR_IDENT) {
                if (s->cur_func && s->cur_func->owner_vclass) {
                    QudsFuncDecl *m = find_method(s->cur_func->owner_vclass, callee->as.ident.name);
                    if (m) {
                        e->as.call.is_method_call = true;
                        e->as.call.method_receiver = NULL;
                        e->as.call.resolved_func = m;
                        check_call_args_against_params(s, e, m->name.data, m->params, m->param_count, NULL, 0);
                        e->type = m->resolved_return_type;
                        return e->type;
                    }
                }
                QudsFuncDecl *fn = find_top_func(s->prog, callee->as.ident.name);
                if (fn) {
                    if (fn->type_param_count > 0) {
                        QudsType *targs = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, fn->type_param_count);
                        if (e->as.call.type_arg_count > 0) {
                            for (size_t i = 0; i < e->as.call.type_arg_count && i < fn->type_param_count; i++) {
                                targs[i] = resolve_type_ref(s, &e->as.call.type_args[i]);
                            }
                            fn = instantiate_func(s, fn, targs, e->as.call.type_arg_count, e->span);
                        } else {
                            /* Infer generic type params from positional call argument types */
                            for (size_t i = 0; i < fn->type_param_count; i++) {
                                targs[i] = quds_type_primitive(TY_UNKNOWN);
                            }
                            for (size_t a = 0; a < e->as.call.arg_count && a < fn->param_count; a++) {
                                QudsType at = check_expr(s, e->as.call.args[a].value, quds_type_primitive(TY_UNKNOWN));
                                for (size_t tp = 0; tp < fn->type_param_count; tp++) {
                                    if (quds_sv_eq(fn->params[a].type_ref.name, fn->type_params[tp]) &&
                                        targs[tp].kind == TY_UNKNOWN) {
                                        targs[tp] = at;
                                    }
                                }
                            }
                            fn = instantiate_func(s, fn, targs, fn->type_param_count, e->span);
                        }
                        if (!fn) {
                            e->type = quds_type_primitive(TY_ERROR);
                            return e->type;
                        }
                    }
                    if (!fn->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc function");
                    e->as.call.resolved_func = fn;
                    check_call_args_against_params(s, e, fn->name.data, fn->params, fn->param_count, NULL, 0);
                    e->type = fn->resolved_return_type;
                    return e->type;
                }
                QudsValueClassDecl *vc = find_vclass(s->prog, callee->as.ident.name);
                if (vc) {
                    if (vc->type_param_count > 0) {
                        QudsType *targs = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, vc->type_param_count);
                        if (e->as.call.type_arg_count > 0) {
                            for (size_t i = 0; i < e->as.call.type_arg_count && i < vc->type_param_count; i++) {
                                targs[i] = resolve_type_ref(s, &e->as.call.type_args[i]);
                            }
                            vc = instantiate_vclass(s, vc, targs, e->as.call.type_arg_count, e->span);
                        } else {
                            for (size_t i = 0; i < vc->type_param_count; i++) {
                                targs[i] = quds_type_primitive(TY_UNKNOWN);
                            }
                            for (size_t a = 0; a < e->as.call.arg_count && a < vc->field_count; a++) {
                                QudsType at = check_expr(s, e->as.call.args[a].value, quds_type_primitive(TY_UNKNOWN));
                                for (size_t tp = 0; tp < vc->type_param_count; tp++) {
                                    if (quds_sv_eq(vc->fields[a].type_ref.name, vc->type_params[tp]) &&
                                        targs[tp].kind == TY_UNKNOWN) {
                                        targs[tp] = at;
                                    }
                                }
                            }
                            vc = instantiate_vclass(s, vc, targs, vc->type_param_count, e->span);
                        }
                        if (!vc) {
                            e->type = quds_type_primitive(TY_ERROR);
                            return e->type;
                        }
                    }
                    e->as.call.resolved_ctor = vc;
                    check_call_args_against_params(s, e, vc->name.data, NULL, 0, vc->fields, vc->field_count);
                    e->type = quds_type_vclass(vc);
                    return e->type;
                }
                quds_diag_errorf(s->diags, callee->span, "E209",
                                 "undefined function or type '%.*s'",
                                 (int)callee->as.ident.name.len, callee->as.ident.name.data);
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            quds_diag_errorf(s->diags, callee->span, "E209", "expression is not callable");
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_IF: {
            QudsType ct = check_expr(s, e->as.if_expr.cond, quds_type_primitive(TY_BOOL));
            if (ct.kind != TY_BOOL && ct.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, e->as.if_expr.cond->span, "E217",
                                 "if-expression condition must be 'bool', got '%s'", quds_type_name(ct));
            }
            QudsType tt = check_expr(s, e->as.if_expr.then_expr, expected_hint);
            QudsType et = check_expr(s, e->as.if_expr.else_expr, tt.kind != TY_UNKNOWN ? tt : expected_hint);
            if (tt.kind == TY_ERROR || et.kind == TY_ERROR) {
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            if (!quds_type_eq(tt, et)) {
                if (check_assignable(e->as.if_expr.else_expr, tt)) et = e->as.if_expr.else_expr->type;
                else if (check_assignable(e->as.if_expr.then_expr, et)) tt = e->as.if_expr.then_expr->type;
            }
            if (!quds_type_eq(tt, et)) {
                quds_diag_errorf(s->diags, e->span, "E218",
                                 "if-expression branches must have the same type (got '%s' and '%s')",
                                 quds_type_name(tt), quds_type_name(et));
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->type = tt;
            return e->type;
        }
    }
    return quds_type_primitive(TY_ERROR);
}

static bool check_block(Sema *s, QudsBlock *block);

static bool check_stmt(Sema *s, QudsStmt *st) {
    switch (st->kind) {
        case STMT_BINDING: {
            QudsType hint = quds_type_primitive(TY_UNKNOWN);
            if (st->as.binding.has_type) {
                hint = resolve_type_ref(s, &st->as.binding.type_ref);
            }
            Symbol *existing_local = scope_find_local(s->scope, st->as.binding.name);
            Symbol *existing_any = scope_find_any(s->scope, st->as.binding.name);
            if (st->as.binding.is_bare && existing_any != NULL && existing_any->is_mutable) {
                hint = existing_any->type;
            }

            QudsType init_t = check_expr(s, st->as.binding.init, hint);
            if (st->as.binding.is_const && !is_const_expr(st->as.binding.init)) {
                quds_diag_errorf(s->diags, st->as.binding.init->span, "E220",
                                 "'const' binding requires a compile-time constant initializer");
            }
            if (st->as.binding.has_type) {
                if (!check_assignable(st->as.binding.init, hint)) {
                    quds_diag_errorf(s->diags, st->span, "E221",
                                     "type mismatch for '%.*s': declared '%s', initialized with '%s'",
                                     (int)st->as.binding.name.len, st->as.binding.name.data,
                                     quds_type_name(hint), quds_type_name(init_t));
                }
                init_t = hint;
            }

            if (st->as.binding.is_bare && existing_any != NULL) {
                if (existing_any->is_mutable) {
                    if (!check_assignable(st->as.binding.init, existing_any->type)) {
                        quds_diag_errorf(s->diags, st->span, "E222",
                                         "cannot assign '%s' to mutable variable '%.*s' of type '%s'",
                                         quds_type_name(st->as.binding.init->type),
                                         (int)st->as.binding.name.len, st->as.binding.name.data,
                                         quds_type_name(existing_any->type));
                    }
                    /* Detect Perceus in-place reuse: `s = s + rhs` */
                    if (existing_any->type.kind == TY_STRING &&
                        st->as.binding.init->kind == EXPR_BINARY &&
                        st->as.binding.init->as.binary.op == BINOP_ADD &&
                        st->as.binding.init->as.binary.left->kind == EXPR_IDENT &&
                        st->as.binding.init->as.binary.left->as.ident.sym_id == existing_any->sym_id) {
                        st->as.binding.is_perceus_string_reuse = true;
                        existing_any->mem_tier = MEM_REUSED;
                    }
                    existing_any->is_moved = false;
                    st->as.binding.resolved_as_assign = true;
                    st->as.binding.sym_id = existing_any->sym_id;
                    st->as.binding.target_is_mut_param = existing_any->is_mut_param;
                    st->as.binding.resolved_type = existing_any->type;
                    st->as.binding.mem_tier = existing_any->mem_tier;
                    return false;
                }
                quds_diag_errorf(s->diags, st->span, "E223",
                                 "cannot reassign immutable binding '%.*s' (use 'var' to make mutable or 'shadow' to intentionally shadow)",
                                 (int)st->as.binding.name.len, st->as.binding.name.data);
                return false;
            }

            if (existing_local != NULL) {
                quds_diag_errorf(s->diags, st->span, "E224",
                                 "binding '%.*s' is already declared in this scope",
                                 (int)st->as.binding.name.len, st->as.binding.name.data);
                return false;
            }

            if (existing_any != NULL && !st->as.binding.is_shadow) {
                quds_diag_errorf(s->diags, st->span, "E225",
                                 "binding '%.*s' shadows an outer binding; add 'shadow' keyword to shadow intentionally (QUDS-090)",
                                 (int)st->as.binding.name.len, st->as.binding.name.data);
                return false;
            }

            if (init_t.kind == TY_VOID) {
                quds_diag_errorf(s->diags, st->span, "E226",
                                 "cannot bind 'void' expression to '%.*s'",
                                 (int)st->as.binding.name.len, st->as.binding.name.data);
            }

            QudsMemTier tier = quds_type_needs_drop(init_t) ? MEM_OWNED : MEM_STACK;
            if (init_t.kind == TY_ARENA) tier = MEM_ARENA;
            Symbol *sym = scope_add(s, st->as.binding.name, init_t,
                                    st->as.binding.is_var, false, false,
                                    st->as.binding.is_const, false, tier, st->span);
            st->as.binding.sym_id = sym->sym_id;
            st->as.binding.resolved_type = init_t;
            st->as.binding.mem_tier = tier;
            return false;
        }
        case STMT_ASSIGN: {
            QudsExpr *target = st->as.assign.target;
            QudsType tt = check_expr(s, target, quds_type_primitive(TY_UNKNOWN));
            QudsType vt = check_expr(s, st->as.assign.value, tt);
            if (target->kind == EXPR_IDENT) {
                Symbol *sym = scope_find_any(s->scope, target->as.ident.name);
                if (sym && !sym->is_mutable) {
                    quds_diag_errorf(s->diags, st->span, "E223",
                                     "cannot mutate immutable binding '%.*s'",
                                     (int)target->as.ident.name.len, target->as.ident.name.data);
                } else if (sym && st->as.assign.op == ASSIGN_ADD && tt.kind == TY_STRING && vt.kind == TY_STRING) {
                    check_noalloc_violation(s, st->span, "String += concatenation");
                    st->as.assign.is_perceus_string_reuse = true;
                    sym->mem_tier = MEM_REUSED;
                }
            } else if (target->kind == EXPR_FIELD) {
                QudsExpr *root = target->as.field.object;
                while (root->kind == EXPR_FIELD) root = root->as.field.object;
                if (root->kind != EXPR_IDENT) {
                    quds_diag_errorf(s->diags, target->span, "E227", "invalid assignment target");
                } else {
                    Symbol *sym = scope_find_any(s->scope, root->as.ident.name);
                    if (!sym || !sym->is_mutable) {
                        quds_diag_errorf(s->diags, target->span, "E223",
                                         "cannot mutate field of immutable value '%.*s'",
                                         (int)root->as.ident.name.len, root->as.ident.name.data);
                    }
                }
            } else if (target->kind == EXPR_INDEX) {
                QudsExpr *obj = target->as.index_expr.object;
                if (obj->type.kind != TY_LIST) {
                    quds_diag_errorf(s->diags, target->span, "E227",
                                     "index assignment is only supported on mutable List<T> (use m.set(k, v) for Map)");
                } else if (obj->kind == EXPR_IDENT) {
                    Symbol *sym = scope_find_any(s->scope, obj->as.ident.name);
                    if (!sym || !sym->is_mutable) {
                        quds_diag_errorf(s->diags, target->span, "E223",
                                         "cannot mutate element of immutable List '%.*s'",
                                         (int)obj->as.ident.name.len, obj->as.ident.name.data);
                    }
                }
            } else {
                quds_diag_errorf(s->diags, target->span, "E227", "invalid assignment target");
            }
            if (st->as.assign.op != ASSIGN_EQ && !st->as.assign.is_perceus_string_reuse) {
                if (tt.kind != TY_ERROR && !quds_type_is_numeric(tt)) {
                    quds_diag_errorf(s->diags, st->span, "E228",
                                     "compound assignment requires numeric type, got '%s'", quds_type_name(tt));
                }
                if (st->as.assign.op == ASSIGN_MOD && tt.kind != TY_ERROR && !quds_type_is_int(tt)) {
                    quds_diag_errorf(s->diags, st->span, "E228",
                                     "'%%=' requires integer type, got '%s'", quds_type_name(tt));
                }
            }
            if (!check_assignable(st->as.assign.value, tt)) {
                quds_diag_errorf(s->diags, st->span, "E222",
                                 "cannot assign '%s' to target of type '%s'",
                                 quds_type_name(vt), quds_type_name(tt));
            }
            return false;
        }
        case STMT_IF: {
            bool has_else = false;
            bool all_return = true;
            for (size_t i = 0; i < st->as.if_stmt.branch_count; i++) {
                QudsIfBranch *br = &st->as.if_stmt.branches[i];
                if (br->cond) {
                    QudsType ct = check_expr(s, br->cond, quds_type_primitive(TY_BOOL));
                    if (ct.kind != TY_BOOL && ct.kind != TY_ERROR) {
                        quds_diag_errorf(s->diags, br->cond->span, "E217",
                                         "if condition must be 'bool', got '%s'", quds_type_name(ct));
                    }
                } else {
                    has_else = true;
                }
                push_scope(s);
                bool br_ret = check_block(s, &br->body);
                pop_scope(s);
                if (!br_ret) all_return = false;
            }
            return has_else && all_return;
        }
        case STMT_IF_LET: {
            QudsType ot = check_expr(s, st->as.if_let.opt_expr, quds_type_primitive(TY_UNKNOWN));
            QudsType inner = quds_type_primitive(TY_ERROR);
            if (ot.kind == TY_OPTIONAL && ot.elem) {
                inner = *ot.elem;
            } else if (ot.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, st->as.if_let.opt_expr->span, "E217",
                                 "'if let' requires an Optional<T> expression, got '%s'", quds_type_name(ot));
            }
            push_scope(s);
            Symbol *sym = scope_add(s, st->as.if_let.var_name, inner, false, false, false, false, false,
                                    quds_type_needs_drop(inner) ? MEM_BORROWED : MEM_STACK, st->span);
            st->as.if_let.sym_id = sym->sym_id;
            st->as.if_let.bound_type = inner;
            bool then_ret = check_block(s, &st->as.if_let.then_body);
            pop_scope(s);
            bool else_ret = false;
            if (st->as.if_let.has_else) {
                push_scope(s);
                else_ret = check_block(s, &st->as.if_let.else_body);
                pop_scope(s);
            }
            return st->as.if_let.has_else && then_ret && else_ret;
        }
        case STMT_WHILE: {
            QudsType ct = check_expr(s, st->as.while_stmt.cond, quds_type_primitive(TY_BOOL));
            if (ct.kind != TY_BOOL && ct.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, st->as.while_stmt.cond->span, "E217",
                                 "while condition must be 'bool', got '%s'", quds_type_name(ct));
            }
            s->loop_depth++;
            push_scope(s);
            check_block(s, &st->as.while_stmt.body);
            pop_scope(s);
            s->loop_depth--;
            return false;
        }
        case STMT_FOR_RANGE: {
            QudsType st_t = check_expr(s, st->as.for_range.start, quds_type_primitive(TY_I64));
            QudsType en_t = check_expr(s, st->as.for_range.end, quds_type_primitive(TY_I64));
            if (st_t.kind != TY_ERROR && !quds_type_is_int(st_t)) {
                quds_diag_errorf(s->diags, st->as.for_range.start->span, "E230",
                                 "range start must be integer, got '%s'", quds_type_name(st_t));
            }
            if (en_t.kind != TY_ERROR && !quds_type_is_int(en_t)) {
                quds_diag_errorf(s->diags, st->as.for_range.end->span, "E230",
                                 "range end must be integer, got '%s'", quds_type_name(en_t));
            }
            if (st->as.for_range.step) {
                QudsType step_t = check_expr(s, st->as.for_range.step, quds_type_primitive(TY_I64));
                if (step_t.kind != TY_ERROR && !quds_type_is_int(step_t)) {
                    quds_diag_errorf(s->diags, st->as.for_range.step->span, "E230",
                                     "range step must be integer, got '%s'", quds_type_name(step_t));
                }
                int64_t step_val = 0;
                if (eval_const_int(st->as.for_range.step, &step_val) && step_val == 0) {
                    quds_diag_errorf(s->diags, st->as.for_range.step->span, "E231",
                                     "range step cannot be 0 (QUDS-006)");
                }
            }
            s->loop_depth++;
            push_scope(s);
            Symbol *ivar = scope_add(s, st->as.for_range.var_name, quds_type_primitive(TY_I64),
                                     false, false, false, false, false, MEM_STACK, st->span);
            st->as.for_range.sym_id = ivar->sym_id;
            check_block(s, &st->as.for_range.body);
            pop_scope(s);
            s->loop_depth--;
            return false;
        }
        case STMT_FOR_IN: {
            QudsType it = check_expr(s, st->as.for_in.iterable, quds_type_primitive(TY_UNKNOWN));
            QudsType elem = quds_type_primitive(TY_ERROR);
            if (it.kind == TY_LIST && it.elem) {
                elem = *it.elem;
            } else if (it.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, st->as.for_in.iterable->span, "E230",
                                 "'for ... in' expects a List<T> or range, got '%s'", quds_type_name(it));
            }
            s->loop_depth++;
            push_scope(s);
            Symbol *v = scope_add(s, st->as.for_in.var_name, elem, false, false, false, false, false,
                                  quds_type_needs_drop(elem) ? MEM_BORROWED : MEM_STACK, st->span);
            st->as.for_in.sym_id = v->sym_id;
            st->as.for_in.elem_type = elem;
            check_block(s, &st->as.for_in.body);
            pop_scope(s);
            s->loop_depth--;
            return false;
        }
        case STMT_REPEAT: {
            QudsType ct = check_expr(s, st->as.repeat_stmt.count, quds_type_primitive(TY_I64));
            if (ct.kind != TY_ERROR && !quds_type_is_int(ct)) {
                quds_diag_errorf(s->diags, st->as.repeat_stmt.count->span, "E230",
                                 "repeat count must be integer, got '%s'", quds_type_name(ct));
            }
            s->loop_depth++;
            push_scope(s);
            check_block(s, &st->as.repeat_stmt.body);
            pop_scope(s);
            s->loop_depth--;
            return false;
        }
        case STMT_DEFER: {
            push_scope(s);
            check_block(s, &st->as.defer_stmt.body);
            pop_scope(s);
            return false;
        }
        case STMT_USING_ARENA: {
            push_scope(s);
            Symbol *sym = scope_add(s, st->as.using_arena.var_name, quds_type_primitive(TY_ARENA),
                                    false, false, false, false, false, MEM_ARENA, st->span);
            st->as.using_arena.sym_id = sym->sym_id;
            bool ret = check_block(s, &st->as.using_arena.body);
            pop_scope(s);
            return ret;
        }
        case STMT_TRY_CATCH: {
            QudsType inferred_err = quds_type_primitive(TY_UNKNOWN);
            QudsType *saved_slot = s->try_catch_err_slot;
            s->try_catch_err_slot = &inferred_err;
            push_scope(s);
            bool try_ret = check_block(s, &st->as.try_catch.try_body);
            pop_scope(s);
            s->try_catch_err_slot = saved_slot;

            if (inferred_err.kind == TY_UNKNOWN) {
                inferred_err = quds_type_primitive(TY_STRING);
            }
            st->as.try_catch.err_type = inferred_err;
            push_scope(s);
            Symbol *esym = scope_add(s, st->as.try_catch.err_name, inferred_err, false, false, false, false, false,
                                     quds_type_needs_drop(inferred_err) ? MEM_OWNED : MEM_STACK, st->span);
            st->as.try_catch.err_sym_id = esym->sym_id;
            bool catch_ret = check_block(s, &st->as.try_catch.catch_body);
            pop_scope(s);
            return try_ret && catch_ret;
        }
        case STMT_RETURN: {
            QudsType expected = s->cur_func ? s->cur_func->resolved_return_type : quds_type_primitive(TY_VOID);
            if (st->as.ret.value == NULL) {
                if (expected.kind != TY_VOID && expected.kind != TY_ERROR) {
                    quds_diag_errorf(s->diags, st->span, "E232",
                                     "missing return value; function expects '%s'", quds_type_name(expected));
                }
            } else {
                QudsType got = check_expr(s, st->as.ret.value, expected);
                if (expected.kind == TY_VOID) {
                    quds_diag_errorf(s->diags, st->span, "E232",
                                     "void function cannot return a value of type '%s'", quds_type_name(got));
                } else if (!check_assignable(st->as.ret.value, expected)) {
                    quds_diag_errorf(s->diags, st->span, "E232",
                                     "return type mismatch: expected '%s', got '%s'",
                                     quds_type_name(expected), quds_type_name(got));
                }
            }
            return true;
        }
        case STMT_BREAK:
        case STMT_CONTINUE:
            if (s->loop_depth == 0) {
                quds_diag_errorf(s->diags, st->span, "E233",
                                 "'%s' is only allowed inside a loop",
                                 st->kind == STMT_BREAK ? "break" : "continue");
            }
            return false;
        case STMT_PRINT: {
            QudsType vt = check_expr(s, st->as.print_stmt.value, quds_type_primitive(TY_UNKNOWN));
            if (vt.kind == TY_VOID) {
                quds_diag_errorf(s->diags, st->span, "E234", "cannot print 'void' expression");
            }
            return false;
        }
        case STMT_PANIC: {
            QudsType vt = check_expr(s, st->as.panic_stmt.value, quds_type_primitive(TY_STRING));
            if (vt.kind != TY_STRING && vt.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, st->span, "E235",
                                 "panic message must be 'String', got '%s'", quds_type_name(vt));
            }
            return true;
        }
        case STMT_EXPR:
            check_expr(s, st->as.expr_stmt.expr, quds_type_primitive(TY_UNKNOWN));
            return false;
    }
    return false;
}

static bool check_block(Sema *s, QudsBlock *block) {
    bool returns = false;
    for (size_t i = 0; i < block->count; i++) {
        if (check_stmt(s, block->stmts[i])) returns = true;
    }
    return returns;
}

static void check_func_body(Sema *s, QudsFuncDecl *fn) {
    if (fn->is_checked) return;
    fn->is_checked = true;
    s->cur_func = fn;
    s->loop_depth = 0;
    push_scope(s);

    fn->param_sym_ids = QUDS_ARENA_NEW_ARRAY(s->arena, uint32_t, fn->param_count ? fn->param_count : 1);
    for (size_t i = 0; i < fn->param_count; i++) {
        if (scope_find_local(s->scope, fn->params[i].name)) {
            quds_diag_errorf(s->diags, fn->params[i].span, "E224",
                             "duplicate parameter '%.*s'",
                             (int)fn->params[i].name.len, fn->params[i].name.data);
            continue;
        }
        QudsType pt = fn->params[i].type_ref.resolved;
        QudsMemTier tier = MEM_STACK;
        if (fn->params[i].is_take) tier = quds_type_needs_drop(pt) ? MEM_OWNED : MEM_STACK;
        else if (fn->params[i].is_mut || quds_type_needs_drop(pt)) tier = MEM_BORROWED;
        fn->params[i].mem_tier = tier;
        Symbol *sym = scope_add(s, fn->params[i].name, pt,
                                fn->params[i].is_mut, fn->params[i].is_mut,
                                fn->params[i].is_take, false, false, tier, fn->params[i].span);
        fn->param_sym_ids[i] = sym->sym_id;
    }

    if (fn->is_expr_body) {
        QudsType hint = fn->has_return_type ? fn->resolved_return_type : quds_type_primitive(TY_UNKNOWN);
        QudsType body_t = check_expr(s, fn->expr_body, hint);
        if (fn->has_return_type) {
            if (!check_assignable(fn->expr_body, fn->resolved_return_type)) {
                quds_diag_errorf(s->diags, fn->expr_body->span, "E232",
                                 "expression body type '%s' does not match declared return type '%s'",
                                 quds_type_name(body_t), quds_type_name(fn->resolved_return_type));
            }
        } else {
            fn->resolved_return_type = body_t;
        }
    } else {
        bool all_paths_return = check_block(s, &fn->block_body);
        if (fn->resolved_return_type.kind != TY_VOID &&
            fn->resolved_return_type.kind != TY_ERROR &&
            !all_paths_return) {
            quds_diag_errorf(s->diags, fn->span, "E236",
                             "function '%.*s' must explicitly return '%s' on all code paths (QUDS-032)",
                             (int)fn->name.len, fn->name.data,
                             quds_type_name(fn->resolved_return_type));
        }
    }

    pop_scope(s);
    s->cur_func = NULL;
}

bool quds_sema_check(QudsProgram *prog, QudsArena *arena, QudsDiagList *diags) {
    Sema s;
    memset(&s, 0, sizeof(s));
    s.prog = prog;
    s.arena = arena;
    s.diags = diags;
    push_scope(&s);

    /* Pass 1: Non-generic value classes */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        QudsValueClassDecl *vc = prog->vclasses[i];
        for (size_t j = 0; j < i; j++) {
            if (quds_sv_eq(prog->vclasses[j]->name, vc->name)) {
                quds_diag_errorf(diags, vc->span, "E240",
                                 "duplicate value class '%.*s'", (int)vc->name.len, vc->name.data);
            }
        }
    }
    for (size_t i = 0; i < prog->vclass_count; i++) {
        QudsValueClassDecl *vc = prog->vclasses[i];
        if (vc->type_param_count > 0) continue; /* checked per concrete instantiation */
        for (size_t f = 0; f < vc->field_count; f++) {
            resolve_type_ref(&s, &vc->fields[f].type_ref);
            for (size_t pf = 0; pf < f; pf++) {
                if (quds_sv_eq(vc->fields[pf].name, vc->fields[f].name)) {
                    quds_diag_errorf(diags, vc->fields[f].span, "E241",
                                     "duplicate field '%.*s' in value class '%.*s'",
                                     (int)vc->fields[f].name.len, vc->fields[f].name.data,
                                     (int)vc->name.len, vc->name.data);
                }
            }
        }
        for (size_t m = 0; m < vc->method_count; m++) {
            QudsFuncDecl *fn = vc->methods[m];
            for (size_t p = 0; p < fn->param_count; p++) {
                resolve_type_ref(&s, &fn->params[p].type_ref);
            }
            if (fn->has_return_type) {
                fn->resolved_return_type = resolve_type_ref(&s, &fn->return_type_ref);
            } else if (!fn->is_expr_body) {
                fn->resolved_return_type = quds_type_primitive(TY_VOID);
            }
        }
    }

    /* Pass 2: Top-level consts */
    for (size_t i = 0; i < prog->const_count; i++) {
        QudsConstDecl *cd = prog->consts[i];
        QudsType hint = cd->has_type ? resolve_type_ref(&s, &cd->type_ref) : quds_type_primitive(TY_UNKNOWN);
        QudsType init_t = check_expr(&s, cd->init, hint);
        if (!is_const_expr(cd->init)) {
            quds_diag_errorf(diags, cd->init->span, "E220",
                             "top-level 'const' requires a compile-time constant expression");
        }
        if (cd->has_type) {
            if (!check_assignable(cd->init, hint)) {
                quds_diag_errorf(diags, cd->span, "E221",
                                 "const '%.*s' type mismatch: declared '%s', got '%s'",
                                 (int)cd->name.len, cd->name.data,
                                 quds_type_name(hint), quds_type_name(init_t));
            }
            init_t = hint;
        }
        cd->resolved_type = init_t;
        Symbol *sym = scope_add(&s, cd->name, init_t, false, false, false, true, true, MEM_STACK, cd->span);
        cd->sym_id = sym->sym_id;
    }

    /* Pass 3: Non-generic top-level function signatures */
    for (size_t i = 0; i < prog->func_count; i++) {
        QudsFuncDecl *fn = prog->funcs[i];
        for (size_t j = 0; j < i; j++) {
            if (quds_sv_eq(prog->funcs[j]->name, fn->name)) {
                quds_diag_errorf(diags, fn->span, "E242",
                                 "duplicate function '%.*s'", (int)fn->name.len, fn->name.data);
            }
        }
        if (fn->type_param_count > 0) continue; /* specialized on call */
        for (size_t p = 0; p < fn->param_count; p++) {
            resolve_type_ref(&s, &fn->params[p].type_ref);
        }
        if (fn->has_return_type) {
            fn->resolved_return_type = resolve_type_ref(&s, &fn->return_type_ref);
        } else if (!fn->is_expr_body) {
            fn->resolved_return_type = quds_type_primitive(TY_VOID);
        }
    }

    /* Pass 4: Non-generic value class field defaults & method bodies */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        QudsValueClassDecl *vc = prog->vclasses[i];
        if (vc->type_param_count > 0) continue;
        for (size_t f = 0; f < vc->field_count; f++) {
            if (vc->fields[f].default_expr) {
                QudsType dt = check_expr(&s, vc->fields[f].default_expr, vc->fields[f].type_ref.resolved);
                if (!check_assignable(vc->fields[f].default_expr, vc->fields[f].type_ref.resolved)) {
                    quds_diag_errorf(diags, vc->fields[f].default_expr->span, "E221",
                                     "default value for field '%.*s' has type '%s', expected '%s'",
                                     (int)vc->fields[f].name.len, vc->fields[f].name.data,
                                     quds_type_name(dt), quds_type_name(vc->fields[f].type_ref.resolved));
                }
            }
        }
        for (size_t m = 0; m < vc->method_count; m++) {
            check_func_body(&s, vc->methods[m]);
        }
    }

    /* Pass 5: Non-generic top-level function bodies */
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->type_param_count == 0 && prog->funcs[i]->is_expr_body) {
            check_func_body(&s, prog->funcs[i]);
        }
    }
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->type_param_count == 0 && !prog->funcs[i]->is_expr_body) {
            check_func_body(&s, prog->funcs[i]);
        }
    }

    pop_scope(&s);
    return !quds_diag_has_errors(diags);
}

static void print_block_mem_report(const QudsBlock *b, FILE *out) {
    for (size_t i = 0; i < b->count; i++) {
        const QudsStmt *st = b->stmts[i];
        if (st->kind == STMT_BINDING && !st->as.binding.resolved_as_assign) {
            QudsBuf tb;
            quds_buf_init(&tb);
            quds_type_format(st->as.binding.resolved_type, &tb);
            fprintf(out, "    local %.*s: %s -> [%s]\n",
                    (int)st->as.binding.name.len, st->as.binding.name.data,
                    tb.data ? tb.data : "?",
                    quds_mem_tier_name(st->as.binding.mem_tier));
            quds_buf_free(&tb);
        } else if (st->kind == STMT_BINDING && st->as.binding.is_perceus_string_reuse) {
            fprintf(out, "    update %.*s -> [reused in-place (Perceus)]\n",
                    (int)st->as.binding.name.len, st->as.binding.name.data);
        } else if (st->kind == STMT_ASSIGN && st->as.assign.is_perceus_string_reuse) {
            fprintf(out, "    append -> [reused in-place (Perceus)]\n");
        } else if (st->kind == STMT_USING_ARENA) {
            fprintf(out, "    using %.*s: Arena -> [arena]\n",
                    (int)st->as.using_arena.var_name.len, st->as.using_arena.var_name.data);
            print_block_mem_report(&st->as.using_arena.body, out);
        } else if (st->kind == STMT_IF) {
            for (size_t j = 0; j < st->as.if_stmt.branch_count; j++) {
                print_block_mem_report(&st->as.if_stmt.branches[j].body, out);
            }
        } else if (st->kind == STMT_WHILE) {
            print_block_mem_report(&st->as.while_stmt.body, out);
        } else if (st->kind == STMT_FOR_RANGE) {
            print_block_mem_report(&st->as.for_range.body, out);
        } else if (st->kind == STMT_FOR_IN) {
            print_block_mem_report(&st->as.for_in.body, out);
        } else if (st->kind == STMT_TRY_CATCH) {
            print_block_mem_report(&st->as.try_catch.try_body, out);
            print_block_mem_report(&st->as.try_catch.catch_body, out);
        }
    }
}

static void print_func_mem_report(const QudsFuncDecl *fn, FILE *out) {
    QudsStrView name = fn->mangled_name.len ? fn->mangled_name : fn->name;
    fprintf(out, "  fn %.*s%s:\n",
            (int)name.len, name.data,
            fn->is_noalloc ? " [@noalloc]" : "");
    for (size_t p = 0; p < fn->param_count; p++) {
        QudsBuf tb;
        quds_buf_init(&tb);
        quds_type_format(fn->params[p].type_ref.resolved, &tb);
        fprintf(out, "    param %s%.*s: %s -> [%s]\n",
                fn->params[p].is_take ? "take " : (fn->params[p].is_mut ? "mut " : ""),
                (int)fn->params[p].name.len, fn->params[p].name.data,
                tb.data ? tb.data : "?",
                quds_mem_tier_name(fn->params[p].mem_tier));
        quds_buf_free(&tb);
    }
    if (!fn->is_expr_body) {
        print_block_mem_report(&fn->block_body, out);
    }
}

void quds_sema_print_memory_report(const QudsProgram *prog, FILE *out) {
    fprintf(out, "=== Quds Memory Tier Report ===\n");
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->type_param_count == 0) {
            print_func_mem_report(prog->funcs[i], out);
        }
    }
    for (size_t i = 0; i < prog->mono_func_count; i++) {
        print_func_mem_report(prog->mono_funcs[i], out);
    }
    fprintf(out, "Monomorphized types: %zu Lists, %zu Maps, %zu Optionals, %zu Results, %zu generic value classes, %zu generic functions\n",
            prog->mono_list_count, prog->mono_map_count, prog->mono_opt_count,
            prog->mono_res_count, prog->mono_vclass_count, prog->mono_func_count);
}
