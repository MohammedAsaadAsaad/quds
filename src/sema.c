#include "sema.h"
#include "module.h"

#include <ctype.h>
#include <stdio.h>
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

/* `for f in fields_of<T>()`: compile-time field descriptor bound while checking one unrolled copy */
typedef struct ReflectBinding {
    QudsStrView var;
    const QudsFieldDecl *field;
    int index;
} ReflectBinding;

#define SEMA_MAX_REFLECT 16

typedef struct ClassInstance {
    QudsClassDecl *decl;
    TypeEnv env;
    struct ClassInstance *next;
} ClassInstance;

typedef struct Sema {
    ClassInstance *instances, *last_instance;
    size_t instance_count;
    QudsProgram *prog;
    QudsArena *arena;
    QudsDiagList *diags;
    Scope *scope;
    QudsFuncDecl *cur_func;
    uint32_t cur_mod_id;
    TypeEnv type_env;
    QudsType *try_catch_err_slot;
    int loop_depth;
    int unsafe_depth;
    int alias_depth;
    uint32_t next_sym_id;
    uint32_t next_lambda_id;
    ReflectBinding reflect[SEMA_MAX_REFLECT];
    int reflect_count;
    void *ctfe_cache; /* CtfeCacheEntry[]: evaluated top-level constants */
    size_t ctfe_cache_count, ctfe_cache_cap;
} Sema;

typedef struct SemaTarget {
    char os[32];
    char arch[32];
    bool freestanding;
    bool debug;
    bool release;
    bool initialized;
} SemaTarget;

static SemaTarget g_sema_target = { "linux", "x86_64", false, false, false, false };

static void ensure_sema_target_defaults(void) {
    if (g_sema_target.initialized) return;
#if defined(_WIN32)
    snprintf(g_sema_target.os, sizeof(g_sema_target.os), "windows");
#elif defined(__APPLE__)
    snprintf(g_sema_target.os, sizeof(g_sema_target.os), "macos");
#else
    snprintf(g_sema_target.os, sizeof(g_sema_target.os), "linux");
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    snprintf(g_sema_target.arch, sizeof(g_sema_target.arch), "arm64");
#elif defined(__riscv)
    snprintf(g_sema_target.arch, sizeof(g_sema_target.arch), "riscv64");
#else
    snprintf(g_sema_target.arch, sizeof(g_sema_target.arch), "x86_64");
#endif
    g_sema_target.initialized = true;
}

void quds_sema_set_target(const char *target_triple, bool freestanding, bool debug, bool release) {
    g_sema_target.initialized = false;
    ensure_sema_target_defaults();
    g_sema_target.freestanding = freestanding;
    g_sema_target.debug = debug;
    g_sema_target.release = release;
    if (target_triple && target_triple[0]) {
        if (strstr(target_triple, "windows") || strstr(target_triple, "mingw") || strstr(target_triple, "win32")) {
            snprintf(g_sema_target.os, sizeof(g_sema_target.os), "windows");
        } else if (strstr(target_triple, "android")) {
            snprintf(g_sema_target.os, sizeof(g_sema_target.os), "android");
        } else if (strstr(target_triple, "wasm")) {
            snprintf(g_sema_target.os, sizeof(g_sema_target.os), "wasm");
        } else if (strstr(target_triple, "darwin") || strstr(target_triple, "macos") || strstr(target_triple, "apple")) {
            snprintf(g_sema_target.os, sizeof(g_sema_target.os), "macos");
        } else if (strstr(target_triple, "linux")) {
            snprintf(g_sema_target.os, sizeof(g_sema_target.os), "linux");
        } else if (strstr(target_triple, "none") || strstr(target_triple, "elf")) {
            snprintf(g_sema_target.os, sizeof(g_sema_target.os), "none");
        }
        if (strstr(target_triple, "aarch64") || strstr(target_triple, "arm64")) {
            snprintf(g_sema_target.arch, sizeof(g_sema_target.arch), "arm64");
        } else if (strstr(target_triple, "wasm32")) {
            snprintf(g_sema_target.arch, sizeof(g_sema_target.arch), "wasm32");
        } else if (strstr(target_triple, "wasm64")) {
            snprintf(g_sema_target.arch, sizeof(g_sema_target.arch), "wasm64");
        } else if (strstr(target_triple, "riscv64")) {
            snprintf(g_sema_target.arch, sizeof(g_sema_target.arch), "riscv64");
        } else if (strstr(target_triple, "x86_64") || strstr(target_triple, "amd64")) {
            snprintf(g_sema_target.arch, sizeof(g_sema_target.arch), "x86_64");
        } else if (strstr(target_triple, "i686") || strstr(target_triple, "i386")) {
            snprintf(g_sema_target.arch, sizeof(g_sema_target.arch), "x86");
        }
    }
}

/* =========================================================================
 * AST Deep Cloning (for Monomorphization)
 * ========================================================================= */
static QudsExpr *clone_expr(QudsArena *arena, const QudsExpr *e);
static QudsStmt *clone_stmt(QudsArena *arena, const QudsStmt *st);
static QudsBlock clone_block(QudsArena *arena, QudsBlock b);

static QudsListElem *clone_list_elem(QudsArena *arena, const QudsListElem *le) {
    if (!le) return NULL;
    QudsListElem *c = QUDS_ARENA_NEW(arena, QudsListElem);
    *c = *le;
    c->expr = clone_expr(arena, le->expr);
    c->cond = clone_expr(arena, le->cond);
    c->then_elem = clone_list_elem(arena, le->then_elem);
    c->else_elem = clone_list_elem(arena, le->else_elem);
    c->start_expr = clone_expr(arena, le->start_expr);
    c->end_expr = clone_expr(arena, le->end_expr);
    c->step_expr = clone_expr(arena, le->step_expr);
    c->iterable = clone_expr(arena, le->iterable);
    c->body_elem = clone_list_elem(arena, le->body_elem);
    return c;
}

static QudsTypeRef clone_type_ref(QudsArena *arena, QudsTypeRef tr) {
    QudsTypeRef out = tr;
    out.resolved = quds_type_primitive(TY_UNKNOWN);
    if (tr.type_arg_count > 0) {
        out.type_args = QUDS_ARENA_NEW_ARRAY(arena, QudsTypeRef, tr.type_arg_count);
        for (size_t i = 0; i < tr.type_arg_count; i++) out.type_args[i] = clone_type_ref(arena, tr.type_args[i]);
    }
    if (tr.is_func_type) {
        if (tr.fn_param_count > 0) {
            out.fn_params = QUDS_ARENA_NEW_ARRAY(arena, QudsTypeRef, tr.fn_param_count);
            for (size_t i = 0; i < tr.fn_param_count; i++) out.fn_params[i] = clone_type_ref(arena, tr.fn_params[i]);
        }
        if (tr.fn_ret) {
            out.fn_ret = QUDS_ARENA_NEW(arena, QudsTypeRef);
            *out.fn_ret = clone_type_ref(arena, *tr.fn_ret);
        }
    }
    if (tr.is_array_type) {
        if (tr.array_elem) {
            out.array_elem = QUDS_ARENA_NEW(arena, QudsTypeRef);
            *out.array_elem = clone_type_ref(arena, *tr.array_elem);
        }
        out.array_len_expr = clone_expr(arena, tr.array_len_expr);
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
            for (size_t i = 0; i < e->as.interp.count; i++) c->as.interp.parts[i] = clone_expr(arena, e->as.interp.parts[i]);
            break;
        case EXPR_LIST_LIT:
            c->as.list_lit.items = QUDS_ARENA_NEW_ARRAY(arena, QudsExpr *, e->as.list_lit.count ? e->as.list_lit.count : 1);
            for (size_t i = 0; i < e->as.list_lit.count; i++) c->as.list_lit.items[i] = clone_expr(arena, e->as.list_lit.items[i]);
            if (e->as.list_lit.elem_count > 0) {
                c->as.list_lit.elems = QUDS_ARENA_NEW_ARRAY(arena, QudsListElem *, e->as.list_lit.elem_count);
                for (size_t i = 0; i < e->as.list_lit.elem_count; i++) {
                    c->as.list_lit.elems[i] = clone_list_elem(arena, e->as.list_lit.elems[i]);
                }
            }
            break;
        case EXPR_LAMBDA:
            // Each specialization assigns its own capture and parameter symbols.
            if (e->as.lambda.capture_count) {
                c->as.lambda.captures = QUDS_ARENA_NEW_ARRAY(arena, QudsCapture, e->as.lambda.capture_count);
                memcpy(c->as.lambda.captures, e->as.lambda.captures, sizeof(QudsCapture) * e->as.lambda.capture_count);
            }
            if (e->as.lambda.param_count) {
                c->as.lambda.params = QUDS_ARENA_NEW_ARRAY(arena, QudsParam, e->as.lambda.param_count);
                for (size_t i = 0; i < e->as.lambda.param_count; i++) {
                    c->as.lambda.params[i] = e->as.lambda.params[i];
                    c->as.lambda.params[i].type_ref = clone_type_ref(arena, e->as.lambda.params[i].type_ref);
                }
            }
            c->as.lambda.param_sym_ids = NULL;
            c->as.lambda.return_type_ref = clone_type_ref(arena, e->as.lambda.return_type_ref);
            c->as.lambda.body_expr = clone_expr(arena, e->as.lambda.body_expr);
            break;
        case EXPR_ARRAY_REPEAT:
            c->as.array_repeat.value = clone_expr(arena, e->as.array_repeat.value);
            c->as.array_repeat.count_expr = clone_expr(arena, e->as.array_repeat.count_expr);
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
            c->as.unary.resolved_op_fn = NULL;
            break;
        case EXPR_BINARY:
            c->as.binary.left = clone_expr(arena, e->as.binary.left);
            c->as.binary.right = clone_expr(arena, e->as.binary.right);
            c->as.binary.resolved_op_fn = NULL;
            break;
        case EXPR_CAST:
            c->as.cast.expr = clone_expr(arena, e->as.cast.expr);
            c->as.cast.target = clone_type_ref(arena, e->as.cast.target);
            c->as.cast.resolved_cast_fn = NULL;
            break;
        case EXPR_CALL:
            c->as.call.callee = clone_expr(arena, e->as.call.callee);
            c->as.call.resolved_func = NULL;
            c->as.call.resolved_ctor = NULL;
            c->as.call.resolved_class_ctor = NULL;
            c->as.call.resolved_sealed = NULL;
            c->as.call.resolved_variant_idx = -1;
            c->as.call.resolved_iface = NULL;
            c->as.call.resolved_iface_method_idx = -1;
            c->as.call.is_closure_call = false;
            c->as.call.builtin_method = BM_NONE;
            c->as.call.is_method_call = false;
            c->as.call.method_receiver = NULL;
            c->as.call.arg_order = NULL;
            if (e->as.call.type_arg_count > 0) {
                c->as.call.type_args = QUDS_ARENA_NEW_ARRAY(arena, QudsTypeRef, e->as.call.type_arg_count);
                for (size_t i = 0; i < e->as.call.type_arg_count; i++) c->as.call.type_args[i] = clone_type_ref(arena, e->as.call.type_args[i]);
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
            c->as.field.resolved_const = NULL;
            c->as.field.resolved_enum = NULL;
            c->as.field.resolved_enum_idx = -1;
            c->as.field.resolved_prop_getter = NULL;
            c->as.field.resolved_prop_setter = NULL;
            break;
        case EXPR_INDEX:
            c->as.index_expr.object = clone_expr(arena, e->as.index_expr.object);
            c->as.index_expr.index = clone_expr(arena, e->as.index_expr.index);
            c->as.index_expr.resolved_op_fn = NULL;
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
        case EXPR_TRY_PROP: c->as.try_prop.inner = clone_expr(arena, e->as.try_prop.inner); break;
        case EXPR_TRY_ELSE:
            c->as.try_else.inner = clone_expr(arena, e->as.try_else.inner);
            c->as.try_else.fallback = clone_expr(arena, e->as.try_else.fallback);
            break;
        case EXPR_OK:
        case EXPR_ERR: c->as.wrap.value = clone_expr(arena, e->as.wrap.value); break;
        case EXPR_MOVE: c->as.move_expr.inner = clone_expr(arena, e->as.move_expr.inner); break;
        default: break;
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
            if (st->as.if_let.has_else) c->as.if_let.else_body = clone_block(arena, st->as.if_let.else_body);
            break;
        case STMT_WHEN:
            c->as.when_stmt.cond = clone_expr(arena, st->as.when_stmt.cond);
            c->as.when_stmt.then_body = clone_block(arena, st->as.when_stmt.then_body);
            if (st->as.when_stmt.has_else) c->as.when_stmt.else_body = clone_block(arena, st->as.when_stmt.else_body);
            c->as.when_stmt.resolved_branch = 0;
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
        case STMT_RETURN: c->as.ret.value = clone_expr(arena, st->as.ret.value); break;
        case STMT_DEFER: c->as.defer_stmt.body = clone_block(arena, st->as.defer_stmt.body); break;
        case STMT_USING_ARENA: c->as.using_arena.body = clone_block(arena, st->as.using_arena.body); break;
        case STMT_TASK_GROUP: c->as.task_group.body = clone_block(arena, st->as.task_group.body); break;
        case STMT_UNSAFE: c->as.unsafe_stmt.body = clone_block(arena, st->as.unsafe_stmt.body); break;
        case STMT_ASM:
            if (st->as.asm_stmt.output_count > 0) {
                c->as.asm_stmt.outputs = QUDS_ARENA_NEW_ARRAY(arena, QudsAsmOperand, st->as.asm_stmt.output_count);
                for (size_t i = 0; i < st->as.asm_stmt.output_count; i++) {
                    c->as.asm_stmt.outputs[i] = st->as.asm_stmt.outputs[i];
                    c->as.asm_stmt.outputs[i].expr = clone_expr(arena, st->as.asm_stmt.outputs[i].expr);
                }
            }
            if (st->as.asm_stmt.input_count > 0) {
                c->as.asm_stmt.inputs = QUDS_ARENA_NEW_ARRAY(arena, QudsAsmOperand, st->as.asm_stmt.input_count);
                for (size_t i = 0; i < st->as.asm_stmt.input_count; i++) {
                    c->as.asm_stmt.inputs[i] = st->as.asm_stmt.inputs[i];
                    c->as.asm_stmt.inputs[i].expr = clone_expr(arena, st->as.asm_stmt.inputs[i].expr);
                }
            }
            break;
        case STMT_TRY_CATCH:
            c->as.try_catch.try_body = clone_block(arena, st->as.try_catch.try_body);
            c->as.try_catch.catch_body = clone_block(arena, st->as.try_catch.catch_body);
            break;
        case STMT_PRINT: c->as.print_stmt.value = clone_expr(arena, st->as.print_stmt.value); break;
        case STMT_PANIC: c->as.panic_stmt.value = clone_expr(arena, st->as.panic_stmt.value); break;
        case STMT_EXPR: c->as.expr_stmt.expr = clone_expr(arena, st->as.expr_stmt.expr); break;
        default: break;
    }
    return c;
}

static QudsBlock clone_block(QudsArena *arena, QudsBlock b) {
    QudsBlock out = b;
    if (b.count > 0) {
        out.stmts = QUDS_ARENA_NEW_ARRAY(arena, QudsStmt *, b.count);
        for (size_t i = 0; i < b.count; i++) out.stmts[i] = clone_stmt(arena, b.stmts[i]);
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
            c->params[i].default_expr = clone_expr(arena, fn->params[i].default_expr);
        }
    }
    if (fn->is_expr_body) c->expr_body = clone_expr(arena, fn->expr_body);
    else c->block_body = clone_block(arena, fn->block_body);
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
        size_t nc = sc->cap ? sc->cap * 2 : 8;
        sc->syms = (Symbol *)realloc(sc->syms, sizeof(Symbol) * nc);
        sc->cap = nc;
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
        if (s->prog->mono_opt_count > 0) memcpy(next, s->prog->mono_optionals, sizeof(QudsType) * s->prog->mono_opt_count);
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
        if (s->prog->mono_list_count > 0) memcpy(next, s->prog->mono_lists, sizeof(QudsType) * s->prog->mono_list_count);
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
        if (s->prog->mono_map_count > 0) memcpy(next, s->prog->mono_maps, sizeof(QudsType) * s->prog->mono_map_count);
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
        if (s->prog->mono_res_count > 0) memcpy(next, s->prog->mono_results, sizeof(QudsType) * s->prog->mono_res_count);
        s->prog->mono_results = next;
        s->prog->mono_res_cap = nc;
    }
    s->prog->mono_results[s->prog->mono_res_count++] = t;
}

static void register_mono_func_type(Sema *s, QudsType t) {
    if (t.fn_type) {
        for (size_t i = 0; i < t.fn_type->param_count; i++) register_mono_type(s, t.fn_type->param_types[i]);
        if (t.fn_type->ret_type) register_mono_type(s, *t.fn_type->ret_type);
    }
    for (size_t i = 0; i < s->prog->mono_fn_type_count; i++) {
        if (quds_type_eq(s->prog->mono_func_types[i], t)) return;
    }
    if (s->prog->mono_fn_type_count >= s->prog->mono_fn_type_cap) {
        size_t nc = s->prog->mono_fn_type_cap ? s->prog->mono_fn_type_cap * 2 : 8;
        QudsType *next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, nc);
        if (s->prog->mono_fn_type_count > 0) {
            memcpy(next, s->prog->mono_func_types, sizeof(QudsType) * s->prog->mono_fn_type_count);
        }
        s->prog->mono_func_types = next;
        s->prog->mono_fn_type_cap = nc;
    }
    s->prog->mono_func_types[s->prog->mono_fn_type_count++] = t;
}

static void register_mono_cfn_type(Sema *s, QudsType t) {
    if (t.fn_type) {
        for (size_t i = 0; i < t.fn_type->param_count; i++) register_mono_type(s, t.fn_type->param_types[i]);
        if (t.fn_type->ret_type) register_mono_type(s, *t.fn_type->ret_type);
    }
    for (size_t i = 0; i < s->prog->mono_cfn_type_count; i++) {
        if (quds_type_eq(s->prog->mono_cfn_types[i], t)) return;
    }
    if (s->prog->mono_cfn_type_count >= s->prog->mono_cfn_type_cap) {
        size_t nc = s->prog->mono_cfn_type_cap ? s->prog->mono_cfn_type_cap * 2 : 8;
        QudsType *next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, nc);
        if (s->prog->mono_cfn_type_count > 0) {
            memcpy(next, s->prog->mono_cfn_types, sizeof(QudsType) * s->prog->mono_cfn_type_count);
        }
        s->prog->mono_cfn_types = next;
        s->prog->mono_cfn_type_cap = nc;
    }
    s->prog->mono_cfn_types[s->prog->mono_cfn_type_count++] = t;
}

static void register_mono_array(Sema *s, QudsType t) {
    if (t.elem) register_mono_type(s, *t.elem);
    for (size_t i = 0; i < s->prog->mono_array_count; i++) {
        if (quds_type_eq(s->prog->mono_arrays[i], t)) return;
    }
    if (s->prog->mono_array_count >= s->prog->mono_array_cap) {
        size_t nc = s->prog->mono_array_cap ? s->prog->mono_array_cap * 2 : 8;
        QudsType *next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, nc);
        if (s->prog->mono_array_count > 0) memcpy(next, s->prog->mono_arrays, sizeof(QudsType) * s->prog->mono_array_count);
        s->prog->mono_arrays = next;
        s->prog->mono_array_cap = nc;
    }
    s->prog->mono_arrays[s->prog->mono_array_count++] = t;
}

static void register_mono_slice(Sema *s, QudsType t) {
    if (t.elem) register_mono_type(s, *t.elem);
    for (size_t i = 0; i < s->prog->mono_slice_count; i++) {
        if (quds_type_eq(s->prog->mono_slices[i], t)) return;
    }
    if (s->prog->mono_slice_count >= s->prog->mono_slice_cap) {
        size_t nc = s->prog->mono_slice_cap ? s->prog->mono_slice_cap * 2 : 8;
        QudsType *next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, nc);
        if (s->prog->mono_slice_count > 0) memcpy(next, s->prog->mono_slices, sizeof(QudsType) * s->prog->mono_slice_count);
        s->prog->mono_slices = next;
        s->prog->mono_slice_cap = nc;
    }
    s->prog->mono_slices[s->prog->mono_slice_count++] = t;
}

static void register_mono_channel(Sema *s, QudsType t) {
    if (!quds_type_is_generic_channel(t)) return;
    if (t.elem) {
        register_mono_type(s, *t.elem);
        register_mono_opt(s, quds_type_optional(s->arena, *t.elem));
    }
    for (size_t i = 0; i < s->prog->mono_chan_count; i++) {
        if (quds_type_eq(s->prog->mono_channels[i], t)) return;
    }
    if (s->prog->mono_chan_count >= s->prog->mono_chan_cap) {
        size_t nc = s->prog->mono_chan_cap ? s->prog->mono_chan_cap * 2 : 8;
        QudsType *next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, nc);
        if (s->prog->mono_chan_count > 0) memcpy(next, s->prog->mono_channels, sizeof(QudsType) * s->prog->mono_chan_count);
        s->prog->mono_channels = next;
        s->prog->mono_chan_cap = nc;
    }
    s->prog->mono_channels[s->prog->mono_chan_count++] = t;
}

static void register_mono_type(Sema *s, QudsType t) {
    switch (t.kind) {
        case TY_ARRAY: register_mono_array(s, t); break;
        case TY_SLICE: register_mono_slice(s, t); break;
        case TY_LIST: register_mono_list(s, t); break;
        case TY_MAP: register_mono_map(s, t); break;
        case TY_OPTIONAL: register_mono_opt(s, t); break;
        case TY_RESULT: register_mono_res(s, t); break;
        case TY_FUNC: register_mono_func_type(s, t); break;
        case TY_CFN: register_mono_cfn_type(s, t); break;
        case TY_CHANNEL: register_mono_channel(s, t); break;
        default: break;
    }
}

static QudsValueClassDecl *find_vclass(const QudsProgram *prog, QudsStrView name) {
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (quds_sv_eq(prog->vclasses[i]->name, name)) return prog->vclasses[i];
    }
    return NULL;
}

static QudsClassDecl *find_class(const QudsProgram *prog, QudsStrView name) {
    for (size_t i = 0; i < prog->class_count; i++) {
        if (quds_sv_eq(prog->classes[i]->name, name)) return prog->classes[i];
    }
    return NULL;
}

static QudsInterfaceDecl *find_interface(const QudsProgram *prog, QudsStrView name) {
    for (size_t i = 0; i < prog->iface_count; i++) {
        if (quds_sv_eq(prog->interfaces[i]->name, name)) return prog->interfaces[i];
    }
    return NULL;
}

static QudsSealedDecl *find_sealed(const QudsProgram *prog, QudsStrView name) {
    for (size_t i = 0; i < prog->sealed_count; i++) {
        if (quds_sv_eq(prog->sealeds[i]->name, name)) return prog->sealeds[i];
    }
    return NULL;
}

static uint32_t sema_cur_mod(const Sema *s) {
    return s->cur_func ? s->cur_func->mod_id : s->cur_mod_id;
}

static bool mod_has_pub(const QudsProgram *prog, uint32_t mod_id) {
    for (size_t i = 0; i < prog->module_count; i++) {
        if (prog->modules[i].mod_id == mod_id) return prog->modules[i].has_pub_decls;
    }
    return false;
}

static bool mod_bare_reaches(const QudsProgram *prog, uint32_t from_mod, uint32_t target_mod) {
    if (from_mod == target_mod) return true;
    if (prog->mod_import_count == 0) return true; /* single-module or unit test without module loader */
    uint32_t queue[64];
    size_t head = 0, tail = 0;
    queue[tail++] = from_mod;
    while (head < tail) {
        uint32_t cur = queue[head++];
        for (size_t i = 0; i < prog->mod_import_count; i++) {
            const QudsModuleImport *imp = &prog->mod_imports[i];
            if (imp->owner_mod_id == cur && imp->alias.len == 0) {
                if (imp->target_mod_id == target_mod) return true;
                bool seen = false;
                for (size_t k = 0; k < tail; k++) {
                    if (queue[k] == imp->target_mod_id) { seen = true; break; }
                }
                if (!seen && tail < 64) queue[tail++] = imp->target_mod_id;
            }
        }
    }
    return false;
}

static bool find_mod_alias(const QudsProgram *prog, uint32_t owner_mod, QudsStrView alias, uint32_t *out_target) {
    for (size_t i = 0; i < prog->mod_import_count; i++) {
        const QudsModuleImport *imp = &prog->mod_imports[i];
        if (imp->owner_mod_id == owner_mod && imp->alias.len > 0 && quds_sv_eq(imp->alias, alias)) {
            if (out_target) *out_target = imp->target_mod_id;
            return true;
        }
    }
    return false;
}

static bool check_decl_visibility(Sema *s, uint32_t decl_mod, bool is_pub, bool is_private,
                                  QudsStrView name, QudsSpan span) {
    if (decl_mod == sema_cur_mod(s)) return true;
    if (is_private || (mod_has_pub(s->prog, decl_mod) && !is_pub)) {
        quds_diag_errorf(s->diags, span, "E274",
                         "symbol '%.*s' is private to its module (mark it 'public' to export)",
                         (int)name.len, name.data);
        return false;
    }
    return true;
}

static QudsFuncDecl *find_top_func_in_mod(const QudsProgram *prog, uint32_t target_mod, QudsStrView name) {
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->mod_id == target_mod && quds_sv_eq(prog->funcs[i]->name, name)) return prog->funcs[i];
    }
    for (size_t i = 0; i < prog->func_count; i++) {
        if (mod_bare_reaches(prog, target_mod, prog->funcs[i]->mod_id) && quds_sv_eq(prog->funcs[i]->name, name)) {
            return prog->funcs[i];
        }
    }
    for (size_t e = 0; e < prog->extern_count; e++) {
        if (!mod_bare_reaches(prog, target_mod, prog->externs[e]->mod_id)) continue;
        for (size_t f = 0; f < prog->externs[e]->func_count; f++) {
            if (quds_sv_eq(prog->externs[e]->funcs[f]->name, name)) return prog->externs[e]->funcs[f];
        }
    }
    return NULL;
}

static QudsValueClassDecl *find_vclass_in_mod(const QudsProgram *prog, uint32_t target_mod, QudsStrView name) {
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (prog->vclasses[i]->mod_id == target_mod && quds_sv_eq(prog->vclasses[i]->name, name)) return prog->vclasses[i];
    }
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (mod_bare_reaches(prog, target_mod, prog->vclasses[i]->mod_id) && quds_sv_eq(prog->vclasses[i]->name, name)) {
            return prog->vclasses[i];
        }
    }
    return NULL;
}

static QudsClassDecl *find_class_in_mod(const QudsProgram *prog, uint32_t target_mod, QudsStrView name) {
    for (size_t i = 0; i < prog->class_count; i++) {
        if (prog->classes[i]->mod_id == target_mod && quds_sv_eq(prog->classes[i]->name, name)) return prog->classes[i];
    }
    for (size_t i = 0; i < prog->class_count; i++) {
        if (mod_bare_reaches(prog, target_mod, prog->classes[i]->mod_id) && quds_sv_eq(prog->classes[i]->name, name)) {
            return prog->classes[i];
        }
    }
    return NULL;
}

static QudsSealedDecl *find_sealed_in_mod(const QudsProgram *prog, uint32_t target_mod, QudsStrView name) {
    for (size_t i = 0; i < prog->sealed_count; i++) {
        if (prog->sealeds[i]->mod_id == target_mod && quds_sv_eq(prog->sealeds[i]->name, name)) return prog->sealeds[i];
    }
    for (size_t i = 0; i < prog->sealed_count; i++) {
        if (mod_bare_reaches(prog, target_mod, prog->sealeds[i]->mod_id) && quds_sv_eq(prog->sealeds[i]->name, name)) {
            return prog->sealeds[i];
        }
    }
    return NULL;
}

static QudsTypeAliasDecl *find_type_alias(const QudsProgram *prog, QudsStrView name) {
    for (size_t i = 0; i < prog->type_alias_count; i++) {
        if (quds_sv_eq(prog->type_aliases[i]->name, name)) return prog->type_aliases[i];
    }
    return NULL;
}

static QudsTypeAliasDecl *find_type_alias_in_mod(const QudsProgram *prog, uint32_t target_mod, QudsStrView name) {
    for (size_t i = 0; i < prog->type_alias_count; i++) {
        if (prog->type_aliases[i]->mod_id == target_mod && quds_sv_eq(prog->type_aliases[i]->name, name)) {
            return prog->type_aliases[i];
        }
    }
    for (size_t i = 0; i < prog->type_alias_count; i++) {
        if (mod_bare_reaches(prog, target_mod, prog->type_aliases[i]->mod_id) &&
            quds_sv_eq(prog->type_aliases[i]->name, name)) {
            return prog->type_aliases[i];
        }
    }
    return NULL;
}

static QudsSealedDecl *find_sealed_variant_in_mod(const QudsProgram *prog, uint32_t target_mod,
                                                  QudsStrView vname, int *out_idx) {
    for (size_t i = 0; i < prog->sealed_count; i++) {
        QudsSealedDecl *sd = prog->sealeds[i];
        if (sd->is_enum) continue;
        if (!mod_bare_reaches(prog, target_mod, sd->mod_id)) continue;
        for (size_t v = 0; v < sd->variant_count; v++) {
            if (quds_sv_eq(sd->variants[v].name, vname)) {
                *out_idx = (int)v;
                return sd;
            }
        }
    }
    return NULL;
}

static QudsConstDecl *find_const_in_mod(const QudsProgram *prog, uint32_t target_mod, QudsStrView name) {
    for (size_t i = 0; i < prog->const_count; i++) {
        if (prog->consts[i]->mod_id == target_mod && quds_sv_eq(prog->consts[i]->name, name)) return prog->consts[i];
    }
    for (size_t i = 0; i < prog->const_count; i++) {
        if (mod_bare_reaches(prog, target_mod, prog->consts[i]->mod_id) && quds_sv_eq(prog->consts[i]->name, name)) {
            return prog->consts[i];
        }
    }
    return NULL;
}

static QudsFuncDecl *find_top_func_scoped(Sema *s, QudsStrView name) {
    return find_top_func_in_mod(s->prog, sema_cur_mod(s), name);
}

static QudsFuncDecl *find_vclass_method(const QudsValueClassDecl *vc, QudsStrView name) {
    for (size_t i = 0; i < vc->method_count; i++) {
        QudsFuncDecl *m = vc->methods[i];
        if (m->is_prop_getter || m->is_prop_setter || m->is_operator) continue;
        if (quds_sv_eq(m->name, name)) return m;
    }
    return NULL;
}

static QudsFuncDecl *find_class_method(const QudsClassDecl *cls, QudsStrView name) {
    for (const QudsClassDecl *c = cls; c != NULL; c = c->base_class) {
        for (size_t i = 0; i < c->method_count; i++) {
            QudsFuncDecl *m = c->methods[i];
            if (m->is_prop_getter || m->is_prop_setter || m->is_operator) continue;
            if (quds_sv_eq(m->name, name)) return m;
        }
    }
    return NULL;
}

static QudsFuncDecl *find_vclass_static(const QudsValueClassDecl *vc, QudsStrView name) {
    for (size_t i = 0; i < vc->static_method_count; i++) {
        if (quds_sv_eq(vc->static_methods[i]->name, name)) return vc->static_methods[i];
    }
    return NULL;
}

static QudsFuncDecl *find_class_static(const QudsClassDecl *cls, QudsStrView name) {
    for (const QudsClassDecl *c = cls; c != NULL; c = c->base_class) {
        for (size_t i = 0; i < c->static_method_count; i++) {
            if (quds_sv_eq(c->static_methods[i]->name, name)) return c->static_methods[i];
        }
    }
    return NULL;
}

static bool ext_method_visible(const Sema *s, const QudsExtendDecl *ex, const QudsFuncDecl *m) {
    uint32_t cur_mod = sema_cur_mod(s);
    if (ex->mod_id == cur_mod) return true;
    if (!mod_bare_reaches(s->prog, cur_mod, ex->mod_id)) return false;
    if (m->is_private || ex->is_private) return false;
    return true;
}

static QudsFuncDecl *find_prop_getter(const Sema *s, QudsType obj_t, QudsStrView pname) {
    if (obj_t.kind == TY_VALUE_CLASS && obj_t.vclass) {
        for (size_t i = 0; i < obj_t.vclass->method_count; i++) {
            QudsFuncDecl *m = obj_t.vclass->methods[i];
            if (m->is_prop_getter && quds_sv_eq(m->prop_name, pname)) return m;
        }
    } else if (obj_t.kind == TY_CLASS && obj_t.cls) {
        for (const QudsClassDecl *c = obj_t.cls; c != NULL; c = c->base_class) {
            for (size_t i = 0; i < c->method_count; i++) {
                QudsFuncDecl *m = c->methods[i];
                if (m->is_prop_getter && quds_sv_eq(m->prop_name, pname)) return m;
            }
        }
    }
    for (size_t i = 0; i < s->prog->extend_count; i++) {
        const QudsExtendDecl *ex = s->prog->extends[i];
        if (!quds_type_eq(ex->target_type.resolved, obj_t)) continue;
        for (size_t m = 0; m < ex->method_count; m++) {
            QudsFuncDecl *fn = ex->methods[m];
            if (fn->is_prop_getter && quds_sv_eq(fn->prop_name, pname) && ext_method_visible(s, ex, fn)) return fn;
        }
    }
    return NULL;
}

static QudsFuncDecl *find_prop_setter(const Sema *s, QudsType obj_t, QudsStrView pname) {
    (void)s;
    if (obj_t.kind == TY_VALUE_CLASS && obj_t.vclass) {
        for (size_t i = 0; i < obj_t.vclass->method_count; i++) {
            QudsFuncDecl *m = obj_t.vclass->methods[i];
            if (m->is_prop_setter && quds_sv_eq(m->prop_name, pname)) return m;
        }
    } else if (obj_t.kind == TY_CLASS && obj_t.cls) {
        for (const QudsClassDecl *c = obj_t.cls; c != NULL; c = c->base_class) {
            for (size_t i = 0; i < c->method_count; i++) {
                QudsFuncDecl *m = c->methods[i];
                if (m->is_prop_setter && quds_sv_eq(m->prop_name, pname)) return m;
            }
        }
    }
    return NULL;
}

static QudsFuncDecl *find_ext_method(const Sema *s, QudsType recv_t, QudsStrView mname) {
    for (size_t i = 0; i < s->prog->extend_count; i++) {
        const QudsExtendDecl *ex = s->prog->extends[i];
        if (!quds_type_eq(ex->target_type.resolved, recv_t)) continue;
        for (size_t m = 0; m < ex->method_count; m++) {
            QudsFuncDecl *fn = ex->methods[m];
            if (fn->is_prop_getter || fn->is_prop_setter || fn->is_operator) continue;
            if (quds_sv_eq(fn->name, mname) && ext_method_visible(s, ex, fn)) return fn;
        }
    }
    return NULL;
}

static QudsFuncDecl *find_binary_op_exact(const Sema *s, QudsType lt, QudsBinOp op) {
    if (lt.kind == TY_VALUE_CLASS && lt.vclass) {
        for (size_t i = 0; i < lt.vclass->method_count; i++) {
            QudsFuncDecl *m = lt.vclass->methods[i];
            if (m->is_operator && !m->is_op_unary && !m->is_op_index && m->op_bin == op && m->param_count == 1) return m;
        }
    } else if (lt.kind == TY_CLASS && lt.cls) {
        for (const QudsClassDecl *c = lt.cls; c != NULL; c = c->base_class) {
            for (size_t i = 0; i < c->method_count; i++) {
                QudsFuncDecl *m = c->methods[i];
                if (m->is_operator && !m->is_op_unary && !m->is_op_index && m->op_bin == op && m->param_count == 1) return m;
            }
        }
    }
    for (size_t i = 0; i < s->prog->extend_count; i++) {
        const QudsExtendDecl *ex = s->prog->extends[i];
        if (!quds_type_eq(ex->target_type.resolved, lt)) continue;
        for (size_t m = 0; m < ex->method_count; m++) {
            QudsFuncDecl *fn = ex->methods[m];
            if (fn->is_operator && !fn->is_op_unary && !fn->is_op_index && fn->op_bin == op &&
                fn->param_count == 1 && ext_method_visible(s, ex, fn)) return fn;
        }
    }
    return NULL;
}

static QudsFuncDecl *find_unary_op(const Sema *s, QudsType ot, QudsUnaryOp op) {
    if (ot.kind == TY_VALUE_CLASS && ot.vclass) {
        for (size_t i = 0; i < ot.vclass->method_count; i++) {
            QudsFuncDecl *m = ot.vclass->methods[i];
            if (m->is_operator && m->is_op_unary && m->op_un == op && m->param_count == 0) return m;
        }
    } else if (ot.kind == TY_CLASS && ot.cls) {
        for (const QudsClassDecl *c = ot.cls; c != NULL; c = c->base_class) {
            for (size_t i = 0; i < c->method_count; i++) {
                QudsFuncDecl *m = c->methods[i];
                if (m->is_operator && m->is_op_unary && m->op_un == op && m->param_count == 0) return m;
            }
        }
    }
    for (size_t i = 0; i < s->prog->extend_count; i++) {
        const QudsExtendDecl *ex = s->prog->extends[i];
        if (!quds_type_eq(ex->target_type.resolved, ot)) continue;
        for (size_t m = 0; m < ex->method_count; m++) {
            QudsFuncDecl *fn = ex->methods[m];
            if (fn->is_operator && fn->is_op_unary && fn->op_un == op &&
                fn->param_count == 0 && ext_method_visible(s, ex, fn)) return fn;
        }
    }
    return NULL;
}

static QudsFuncDecl *find_index_op(const Sema *s, QudsType obj_t) {
    if (obj_t.kind == TY_VALUE_CLASS && obj_t.vclass) {
        for (size_t i = 0; i < obj_t.vclass->method_count; i++) {
            QudsFuncDecl *m = obj_t.vclass->methods[i];
            if (m->is_operator && m->is_op_index && m->param_count == 1) return m;
        }
    } else if (obj_t.kind == TY_CLASS && obj_t.cls) {
        for (const QudsClassDecl *c = obj_t.cls; c != NULL; c = c->base_class) {
            for (size_t i = 0; i < c->method_count; i++) {
                QudsFuncDecl *m = c->methods[i];
                if (m->is_operator && m->is_op_index && m->param_count == 1) return m;
            }
        }
    }
    for (size_t i = 0; i < s->prog->extend_count; i++) {
        const QudsExtendDecl *ex = s->prog->extends[i];
        if (!quds_type_eq(ex->target_type.resolved, obj_t)) continue;
        for (size_t m = 0; m < ex->method_count; m++) {
            QudsFuncDecl *fn = ex->methods[m];
            if (fn->is_operator && fn->is_op_index && fn->param_count == 1 && ext_method_visible(s, ex, fn)) return fn;
        }
    }
    return NULL;
}

static bool eval_when_string(const QudsExpr *e, const char **out_str) {
    ensure_sema_target_defaults();
    if (!e) return false;
    if (e->kind == EXPR_STRING) {
        *out_str = e->as.str_val.data;
        return true;
    }
    if (e->kind == EXPR_IDENT) {
        if (quds_sv_eq_cstr(e->as.ident.name, "os")) { *out_str = g_sema_target.os; return true; }
        if (quds_sv_eq_cstr(e->as.ident.name, "arch")) { *out_str = g_sema_target.arch; return true; }
    }
    return false;
}

static bool ctfe_eval_bool(Sema *s, const QudsExpr *e, bool *out);

static bool eval_when_cond(Sema *s, const QudsExpr *e, bool *out) {
    ensure_sema_target_defaults();
    if (!e) return false;
    if (e->kind == EXPR_FIELD || e->kind == EXPR_CALL) return ctfe_eval_bool(s, e, out);
    if (e->kind == EXPR_BOOL) { *out = e->as.bool_val; return true; }
    if (e->kind == EXPR_IDENT) {
        if (quds_sv_eq_cstr(e->as.ident.name, "freestanding")) { *out = g_sema_target.freestanding; return true; }
        if (quds_sv_eq_cstr(e->as.ident.name, "debug")) { *out = g_sema_target.debug; return true; }
        if (quds_sv_eq_cstr(e->as.ident.name, "release")) { *out = g_sema_target.release; return true; }
        QudsConstDecl *cd = find_const_in_mod(s->prog, sema_cur_mod(s), e->as.ident.name);
        if (cd && !cd->is_static_var && cd->init) {
            return eval_when_cond(s, cd->init, out);
        }
        return false;
    }
    if (e->kind == EXPR_UNARY && e->as.unary.op == UNOP_NOT) {
        bool v = false;
        if (!eval_when_cond(s, e->as.unary.operand, &v)) return false;
        *out = !v;
        return true;
    }
    if (e->kind == EXPR_BINARY) {
        QudsBinOp op = e->as.binary.op;
        if (op == BINOP_AND || op == BINOP_OR) {
            bool l = false, r = false;
            if (!eval_when_cond(s, e->as.binary.left, &l) || !eval_when_cond(s, e->as.binary.right, &r)) return false;
            *out = (op == BINOP_AND) ? (l && r) : (l || r);
            return true;
        }
        if (op == BINOP_EQ || op == BINOP_NEQ) {
            const char *ls = NULL, *rs = NULL;
            if (eval_when_string(e->as.binary.left, &ls) && eval_when_string(e->as.binary.right, &rs)) {
                bool eq = (strcmp(ls, rs) == 0);
                *out = (op == BINOP_EQ) ? eq : !eq;
                return true;
            }
            bool lb = false, rb = false;
            if (eval_when_cond(s, e->as.binary.left, &lb) && eval_when_cond(s, e->as.binary.right, &rb)) {
                *out = (op == BINOP_EQ) ? (lb == rb) : (lb != rb);
                return true;
            }
        }
    }
    return ctfe_eval_bool(s, e, out);
}

static void merge_prog_decls_sema(QudsProgram *dst, const QudsProgram *src, QudsArena *arena) {
    if (!src) return;
    if (src->vclass_count > 0) {
        size_t t = dst->vclass_count + src->vclass_count;
        QudsValueClassDecl **a = QUDS_ARENA_NEW_ARRAY(arena, QudsValueClassDecl *, t);
        if (dst->vclass_count > 0) memcpy(a, dst->vclasses, sizeof(QudsValueClassDecl *) * dst->vclass_count);
        memcpy(a + dst->vclass_count, src->vclasses, sizeof(QudsValueClassDecl *) * src->vclass_count);
        dst->vclasses = a; dst->vclass_count = t;
    }
    if (src->iface_count > 0) {
        size_t t = dst->iface_count + src->iface_count;
        QudsInterfaceDecl **a = QUDS_ARENA_NEW_ARRAY(arena, QudsInterfaceDecl *, t);
        if (dst->iface_count > 0) memcpy(a, dst->interfaces, sizeof(QudsInterfaceDecl *) * dst->iface_count);
        memcpy(a + dst->iface_count, src->interfaces, sizeof(QudsInterfaceDecl *) * src->iface_count);
        dst->interfaces = a; dst->iface_count = t;
    }
    if (src->class_count > 0) {
        size_t t = dst->class_count + src->class_count;
        QudsClassDecl **a = QUDS_ARENA_NEW_ARRAY(arena, QudsClassDecl *, t);
        if (dst->class_count > 0) memcpy(a, dst->classes, sizeof(QudsClassDecl *) * dst->class_count);
        memcpy(a + dst->class_count, src->classes, sizeof(QudsClassDecl *) * src->class_count);
        dst->classes = a; dst->class_count = t;
    }
    if (src->sealed_count > 0) {
        size_t t = dst->sealed_count + src->sealed_count;
        QudsSealedDecl **a = QUDS_ARENA_NEW_ARRAY(arena, QudsSealedDecl *, t);
        if (dst->sealed_count > 0) memcpy(a, dst->sealeds, sizeof(QudsSealedDecl *) * dst->sealed_count);
        memcpy(a + dst->sealed_count, src->sealeds, sizeof(QudsSealedDecl *) * src->sealed_count);
        dst->sealeds = a; dst->sealed_count = t;
    }
    if (src->type_alias_count > 0) {
        size_t t = dst->type_alias_count + src->type_alias_count;
        QudsTypeAliasDecl **a = QUDS_ARENA_NEW_ARRAY(arena, QudsTypeAliasDecl *, t);
        if (dst->type_alias_count > 0) memcpy(a, dst->type_aliases, sizeof(QudsTypeAliasDecl *) * dst->type_alias_count);
        memcpy(a + dst->type_alias_count, src->type_aliases, sizeof(QudsTypeAliasDecl *) * src->type_alias_count);
        dst->type_aliases = a; dst->type_alias_count = t;
    }
    if (src->extend_count > 0) {
        size_t t = dst->extend_count + src->extend_count;
        QudsExtendDecl **a = QUDS_ARENA_NEW_ARRAY(arena, QudsExtendDecl *, t);
        if (dst->extend_count > 0) memcpy(a, dst->extends, sizeof(QudsExtendDecl *) * dst->extend_count);
        memcpy(a + dst->extend_count, src->extends, sizeof(QudsExtendDecl *) * src->extend_count);
        dst->extends = a; dst->extend_count = t;
    }
    if (src->extern_count > 0) {
        size_t t = dst->extern_count + src->extern_count;
        QudsExternBlock **a = QUDS_ARENA_NEW_ARRAY(arena, QudsExternBlock *, t);
        if (dst->extern_count > 0) memcpy(a, dst->externs, sizeof(QudsExternBlock *) * dst->extern_count);
        memcpy(a + dst->extern_count, src->externs, sizeof(QudsExternBlock *) * src->extern_count);
        dst->externs = a; dst->extern_count = t;
    }
    if (src->const_count > 0) {
        size_t t = dst->const_count + src->const_count;
        QudsConstDecl **a = QUDS_ARENA_NEW_ARRAY(arena, QudsConstDecl *, t);
        if (dst->const_count > 0) memcpy(a, dst->consts, sizeof(QudsConstDecl *) * dst->const_count);
        memcpy(a + dst->const_count, src->consts, sizeof(QudsConstDecl *) * src->const_count);
        dst->consts = a; dst->const_count = t;
    }
    if (src->func_count > 0) {
        size_t t = dst->func_count + src->func_count;
        QudsFuncDecl **a = QUDS_ARENA_NEW_ARRAY(arena, QudsFuncDecl *, t);
        if (dst->func_count > 0) memcpy(a, dst->funcs, sizeof(QudsFuncDecl *) * dst->func_count);
        memcpy(a + dst->func_count, src->funcs, sizeof(QudsFuncDecl *) * src->func_count);
        dst->funcs = a; dst->func_count = t;
    }
}

static void flatten_top_whens(Sema *s, QudsProgram *prog) {
    if (!prog || prog->top_when_count == 0) return;
    QudsTopWhenDecl **list = prog->top_whens;
    size_t count = prog->top_when_count;
    prog->top_whens = NULL;
    prog->top_when_count = 0;
    for (size_t i = 0; i < count; i++) {
        QudsTopWhenDecl *tw = list[i];
        s->cur_mod_id = tw->mod_id;
        bool taken = false;
        if (!eval_when_cond(s, tw->cond, &taken)) {
            quds_diag_errorf(s->diags, tw->cond ? tw->cond->span : tw->span, "E220",
                             "compile-time 'when' condition must use os, arch, freestanding, debug, release, or bool constants");
            continue;
        }
        QudsProgram *branch = taken ? tw->then_prog : (tw->has_else ? tw->else_prog : NULL);
        if (branch) {
            flatten_top_whens(s, branch);
            merge_prog_decls_sema(prog, branch, s->arena);
        }
    }
    s->cur_mod_id = 0;
}

static int find_vclass_field_index(const QudsValueClassDecl *vc, QudsStrView name) {
    for (size_t i = 0; i < vc->field_count; i++) {
        if (quds_sv_eq(vc->fields[i].name, name)) return (int)i;
    }
    return -1;
}

static int find_class_field_index(const QudsClassDecl *cls, QudsStrView name) {
    for (size_t i = 0; i < cls->field_count; i++) {
        if (quds_sv_eq(cls->fields[i].name, name)) return (int)i;
    }
    return -1;
}

static bool class_implements(const QudsClassDecl *cls, const QudsInterfaceDecl *ifc) {
    for (const QudsClassDecl *c = cls; c != NULL; c = c->base_class) {
        for (size_t i = 0; i < c->implements_count; i++) {
            if (c->implements_ifaces && c->implements_ifaces[i] == ifc) return true;
        }
    }
    return false;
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
static void check_func_param_defaults(Sema *s, QudsFuncDecl *fn);

/* ---------------------------------------------------------------------------
 * Generic constraints: `<T: Numeric>`, `<T: Shape + Equatable>`
 * Built-ins: Numeric, Integer, Float, Equatable, Ordered (a user interface with
 * the same name shadows the built-in). Interfaces are satisfied nominally by
 * classes that implement them, or structurally by any type (value class, enum,
 * primitive, class) that provides every interface method, including through
 * `extend` blocks. Checked at every instantiation, so zero runtime cost.
 * ------------------------------------------------------------------------- */
static bool is_builtin_constraint_name(QudsStrView n) {
    return quds_sv_eq_cstr(n, "Numeric") || quds_sv_eq_cstr(n, "Integer") || quds_sv_eq_cstr(n, "Float") ||
           quds_sv_eq_cstr(n, "Equatable") || quds_sv_eq_cstr(n, "Ordered");
}

static bool type_satisfies_builtin_constraint(const Sema *s, QudsType t, QudsStrView n) {
    if (quds_sv_eq_cstr(n, "Numeric")) return quds_type_is_numeric(t);
    if (quds_sv_eq_cstr(n, "Integer")) return quds_type_is_int(t);
    if (quds_sv_eq_cstr(n, "Float")) return quds_type_is_float(t);
    if (quds_sv_eq_cstr(n, "Ordered")) {
        return quds_type_is_numeric(t) || t.kind == TY_STRING || find_binary_op_exact(s, t, BINOP_LT) != NULL;
    }
    if (quds_sv_eq_cstr(n, "Equatable")) {
        switch (t.kind) {
            case TY_BOOL: case TY_STRING: case TY_VALUE_CLASS: case TY_SEALED: case TY_OPTIONAL:
            case TY_LIST: case TY_ARRAY: case TY_CLASS: case TY_INTERFACE:
                return true;
            default:
                return quds_type_is_numeric(t) || find_binary_op_exact(s, t, BINOP_EQ) != NULL;
        }
    }
    return false;
}

static QudsFuncDecl *find_any_method(const Sema *s, QudsType t, QudsStrView name) {
    QudsFuncDecl *m = NULL;
    if (t.kind == TY_VALUE_CLASS && t.vclass) m = find_vclass_method(t.vclass, name);
    else if (t.kind == TY_CLASS && t.cls) m = find_class_method(t.cls, name);
    if (!m) m = find_ext_method(s, t, name);
    return m;
}

/* Returns NULL if satisfied, or the name of the first missing interface method. */
static const QudsFuncDecl *type_missing_iface_method(const Sema *s, QudsType t, const QudsInterfaceDecl *ifc) {
    if (t.kind == TY_INTERFACE && t.iface == ifc) return NULL;
    if (t.kind == TY_CLASS && t.cls && class_implements(t.cls, ifc)) return NULL;
    for (size_t i = 0; i < ifc->method_count; i++) {
        const QudsFuncDecl *im = ifc->methods[i];
        const QudsFuncDecl *m = find_any_method(s, t, im->name);
        if (!m || m->param_count != im->param_count) return im;
        if (m->resolved_return_type.kind != TY_UNKNOWN && im->resolved_return_type.kind != TY_UNKNOWN &&
            !quds_type_eq(m->resolved_return_type, im->resolved_return_type)) return im;
    }
    return NULL;
}

static bool check_generic_bounds(Sema *s, QudsStrView owner, const QudsStrView *params,
                                 QudsTypeParamBounds *bounds, const QudsType *args, size_t n, QudsSpan span) {
    if (!bounds) return true;
    bool ok = true;
    for (size_t i = 0; i < n; i++) {
        for (size_t b = 0; b < bounds[i].count; b++) {
            QudsTypeRef *br = &bounds[i].refs[b];
            QudsType at = args[i];
            if (at.kind == TY_ERROR || at.kind == TY_UNKNOWN) continue;
            if (br->module_alias.len == 0 && br->type_arg_count == 0 &&
                is_builtin_constraint_name(br->name) && !find_interface(s->prog, br->name)) {
                if (!type_satisfies_builtin_constraint(s, at, br->name)) {
                    quds_diag_errorf(s->diags, span, "E275",
                                     "type '%s' does not satisfy constraint '%.*s' of type parameter '%.*s' in '%.*s'",
                                     quds_type_name(at), (int)br->name.len, br->name.data,
                                     (int)params[i].len, params[i].data, (int)owner.len, owner.data);
                    ok = false;
                }
                continue;
            }
            QudsType bt = br->resolved.kind == TY_INTERFACE ? br->resolved : resolve_type_ref(s, br);
            if (bt.kind == TY_ERROR) { ok = false; continue; }
            if (bt.kind != TY_INTERFACE) {
                quds_diag_errorf(s->diags, br->span, "E275",
                                 "constraint '%.*s' on type parameter '%.*s' must be an interface or one of "
                                 "Numeric, Integer, Float, Equatable, Ordered",
                                 (int)br->name.len, br->name.data, (int)params[i].len, params[i].data);
                ok = false;
                continue;
            }
            const QudsFuncDecl *miss = type_missing_iface_method(s, at, bt.iface);
            if (miss) {
                quds_diag_errorf(s->diags, span, "E275",
                                 "type '%s' does not satisfy constraint '%.*s' of type parameter '%.*s' in '%.*s' "
                                 "(missing method '%.*s' with %zu parameter(s))",
                                 quds_type_name(at), (int)bt.iface->name.len, bt.iface->name.data,
                                 (int)params[i].len, params[i].data, (int)owner.len, owner.data,
                                 (int)miss->name.len, miss->name.data, miss->param_count);
                ok = false;
            }
        }
    }
    return ok;
}

static void resolve_and_validate_casts(Sema *s, QudsType owner_t, const char *prefix,
                                       QudsStrView owner_name, uint32_t owner_mod,
                                       QudsFuncDecl **casts, size_t cast_count) {
    for (size_t c = 0; c < cast_count; c++) {
        QudsFuncDecl *cf = casts[c];
        cf->mod_id = owner_mod;
        for (size_t p = 0; p < cf->param_count; p++) resolve_type_ref(s, &cf->params[p].type_ref);
        if (cf->has_return_type) cf->resolved_return_type = resolve_type_ref(s, &cf->return_type_ref);
        else cf->resolved_return_type = quds_type_primitive(TY_ERROR);

        char mbuf[256];
        int mn = snprintf(mbuf, sizeof(mbuf), "%s_m%u_%.*s_%zu", prefix, owner_mod,
                          (int)owner_name.len, owner_name.data, c);
        if (mn > 0) cf->mangled_name = quds_sv_from_cstr(quds_arena_strdup(s->arena, mbuf, (size_t)mn));

        if (cf->param_count != 1) {
            quds_diag_errorf(s->diags, cf->span, "E207",
                             "%s cast must declare exactly 1 source parameter",
                             cf->is_implicit_cast ? "implicit" : "explicit");
            continue;
        }
        if (!cf->has_return_type) {
            quds_diag_errorf(s->diags, cf->span, "E207",
                             "%s cast requires an explicit target return type ('-> Target')",
                             cf->is_implicit_cast ? "implicit" : "explicit");
            continue;
        }
        QudsType src_t = cf->params[0].type_ref.resolved;
        QudsType dst_t = cf->resolved_return_type;
        if (src_t.kind == TY_ERROR || dst_t.kind == TY_ERROR) continue;
        if (quds_type_eq(src_t, dst_t)) {
            quds_diag_errorf(s->diags, cf->span, "E207",
                             "cast cannot convert type '%s' to itself", quds_type_name(src_t));
            continue;
        }
        if (!quds_type_eq(src_t, owner_t) && !quds_type_eq(dst_t, owner_t)) {
            quds_diag_errorf(s->diags, cf->span, "E207",
                             "cast declared inside '%s' must convert from or to '%s'",
                             quds_type_name(owner_t), quds_type_name(owner_t));
            continue;
        }
        for (size_t prev = 0; prev < c; prev++) {
            QudsFuncDecl *pf = casts[prev];
            if (pf->param_count == 1 &&
                quds_type_eq(pf->params[0].type_ref.resolved, src_t) &&
                quds_type_eq(pf->resolved_return_type, dst_t)) {
                quds_diag_errorf(s->diags, cf->span, "E242",
                                 "duplicate cast from '%s' to '%s' on '%s'",
                                 quds_type_name(src_t), quds_type_name(dst_t), quds_type_name(owner_t));
                break;
            }
        }
    }
}

static QudsClassDecl *specialize_class(Sema *s, QudsClassDecl *tmpl,
                                              QudsTypeRef *refs, size_t arg_count, QudsSpan span) {
    if (!arg_count && !tmpl->type_param_count) return tmpl;
    if (arg_count != tmpl->type_param_count) {
        quds_diag_errorf(s->diags, span, "E200",
                         "class '%.*s' expects %zu type arguments, got %zu",
                         (int)tmpl->name.len, tmpl->name.data, tmpl->type_param_count, arg_count);
        return NULL;
    }
    QudsType *args = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, arg_count);
    for (size_t i = 0; i < arg_count; i++) {
        args[i] = resolve_type_ref(s, &refs[i]);
        if (args[i].kind == TY_ERROR) return NULL;
    }
    if (!check_generic_bounds(s, tmpl->name, tmpl->type_params, tmpl->type_param_bounds, args, arg_count, span))
        return NULL;
    QudsBuf mname;
    quds_buf_init(&mname);
    quds_buf_append_n(&mname, tmpl->name.data, tmpl->name.len);
    for (size_t i = 0; i < arg_count; i++) {
        quds_buf_append(&mname, "__");
        quds_type_mangle(args[i], &mname);
    }
    QudsStrView mangled = quds_sv_from_cstr(quds_arena_strdup(s->arena, mname.data, mname.len));
    quds_buf_free(&mname);

    for (ClassInstance *it = s->instances; it; it = it->next)
        if (it->decl->mod_id == tmpl->mod_id && quds_sv_eq(it->decl->name, mangled)) return it->decl;
    if (s->instance_count >= 1024) {
        quds_diag_errorf(s->diags, span, "E200", "generic class specialization limit exceeded");
        return NULL;
    }
    QudsClassDecl *spec = QUDS_ARENA_NEW(s->arena, QudsClassDecl);
    spec->name = mangled;
    spec->is_pub = tmpl->is_pub;
    spec->mod_id = tmpl->mod_id;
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
        spec->methods[m] = clone_func(s->arena, tmpl->methods[m], NULL);
        spec->methods[m]->owner_class = spec;
        spec->methods[m]->mod_id = spec->mod_id;
    }
    TypeBinding *binds = QUDS_ARENA_NEW_ARRAY(s->arena, TypeBinding, arg_count ? arg_count : 1);
    for (size_t i = 0; i < arg_count; i++) {
        binds[i].name = tmpl->type_params[i];
        binds[i].type = args[i];
    }

    // Publish before resolving recursive fields. Check bodies after all signatures.
    ClassInstance *entry = QUDS_ARENA_NEW(s->arena, ClassInstance);
    entry->decl = spec;
    entry->env = (TypeEnv){binds, arg_count};
    if (s->last_instance) s->last_instance->next = entry;
    else s->instances = entry;
    s->last_instance = entry;
    s->instance_count++;
    TypeEnv saved_env = s->type_env;
    QudsFuncDecl *saved_fn = s->cur_func;
    uint32_t saved_mod = s->cur_mod_id;
    s->cur_func = NULL;
    s->cur_mod_id = spec->mod_id;
    s->type_env = entry->env;
    for (size_t f = 0; f < spec->field_count; f++) resolve_type_ref(s, &spec->fields[f].type_ref);
    for (size_t m = 0; m < spec->method_count; m++) {
        QudsFuncDecl *fn = spec->methods[m];
        for (size_t p = 0; p < fn->param_count; p++) resolve_type_ref(s, &fn->params[p].type_ref);
        if (fn->has_return_type) fn->resolved_return_type = resolve_type_ref(s, &fn->return_type_ref);
        else if (!fn->is_expr_body) fn->resolved_return_type = quds_type_primitive(TY_VOID);
    }
    s->type_env = saved_env;
    s->cur_func = saved_fn;
    s->cur_mod_id = saved_mod;
    return spec;
}

static QudsValueClassDecl *instantiate_vclass(Sema *s, QudsValueClassDecl *tmpl,
                                              const QudsType *args, size_t arg_count, QudsSpan span) {
    if (arg_count != tmpl->type_param_count) {
        quds_diag_errorf(s->diags, span, "E200",
                         "value class '%.*s' expects %zu type arguments, got %zu",
                         (int)tmpl->name.len, tmpl->name.data, tmpl->type_param_count, arg_count);
        return NULL;
    }
    if (!check_generic_bounds(s, tmpl->name, tmpl->type_params, tmpl->type_param_bounds, args, arg_count, span))
        return NULL;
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
        if (quds_sv_eq(s->prog->mono_vclasses[i]->mangled_name, mangled)) return s->prog->mono_vclasses[i];
    }

    QudsValueClassDecl *spec = QUDS_ARENA_NEW(s->arena, QudsValueClassDecl);
    spec->name = tmpl->name;
    spec->mangled_name = mangled;
    spec->mod_id = tmpl->mod_id;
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
    spec->cast_count = tmpl->cast_count;
    spec->casts = QUDS_ARENA_NEW_ARRAY(s->arena, QudsFuncDecl *, tmpl->cast_count ? tmpl->cast_count : 1);
    for (size_t c = 0; c < tmpl->cast_count; c++) {
        spec->casts[c] = clone_func(s->arena, tmpl->casts[c], NULL);
        spec->casts[c]->cast_owner_vclass = spec;
    }

    if (s->prog->mono_vclass_count >= s->prog->mono_vclass_cap) {
        size_t nc = s->prog->mono_vclass_cap ? s->prog->mono_vclass_cap * 2 : 8;
        QudsValueClassDecl **next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsValueClassDecl *, nc);
        if (s->prog->mono_vclass_count > 0) memcpy(next, s->prog->mono_vclasses, sizeof(QudsValueClassDecl *) * s->prog->mono_vclass_count);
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

    for (size_t f = 0; f < spec->field_count; f++) resolve_type_ref(s, &spec->fields[f].type_ref);
    resolve_and_validate_casts(s, quds_type_vclass(spec), "cast_vc", spec->mangled_name, spec->mod_id,
                               spec->casts, spec->cast_count);
    for (size_t c = 0; c < spec->cast_count; c++) {
        check_func_body(s, spec->casts[c]);
    }
    for (size_t m = 0; m < spec->method_count; m++) {
        QudsFuncDecl *fn = spec->methods[m];
        for (size_t p = 0; p < fn->param_count; p++) resolve_type_ref(s, &fn->params[p].type_ref);
        if (fn->has_return_type) fn->resolved_return_type = resolve_type_ref(s, &fn->return_type_ref);
        else if (!fn->is_expr_body) fn->resolved_return_type = quds_type_primitive(TY_VOID);
        check_func_param_defaults(s, fn);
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
    if (!check_generic_bounds(s, tmpl->name, tmpl->type_params, tmpl->type_param_bounds, args, arg_count, span))
        return NULL;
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
        if (quds_sv_eq(s->prog->mono_funcs[i]->mangled_name, mangled)) return s->prog->mono_funcs[i];
    }

    QudsFuncDecl *spec = clone_func(s->arena, tmpl, tmpl->owner_vclass);
    spec->mangled_name = mangled;

    if (s->prog->mono_func_count >= s->prog->mono_func_cap) {
        size_t nc = s->prog->mono_func_cap ? s->prog->mono_func_cap * 2 : 8;
        QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsFuncDecl *, nc);
        if (s->prog->mono_func_count > 0) memcpy(next, s->prog->mono_funcs, sizeof(QudsFuncDecl *) * s->prog->mono_func_count);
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
    Scope *global = s->scope;
    while (global->parent) global = global->parent;
    s->scope = global;
    /* Resolve imported aliases in the defining module, independent of caller imports. */
    s->cur_func = spec;
    s->type_env.bindings = binds;
    s->type_env.count = arg_count;

    for (size_t p = 0; p < spec->param_count; p++) resolve_type_ref(s, &spec->params[p].type_ref);
    if (spec->has_return_type) spec->resolved_return_type = resolve_type_ref(s, &spec->return_type_ref);
    else if (!spec->is_expr_body) spec->resolved_return_type = quds_type_primitive(TY_VOID);
    check_func_param_defaults(s, spec);
    check_func_body(s, spec);

    s->scope = saved_scope;
    s->type_env = saved_env;
    s->cur_func = saved_fn;
    return spec;
}

static bool eval_const_int_sema(Sema *s, const QudsExpr *e, int64_t *out, int depth);

static QudsType resolve_type_ref(Sema *s, QudsTypeRef *tr) {
    if (tr->is_array_type) {
        QudsType elem = tr->array_elem ? resolve_type_ref(s, tr->array_elem) : quds_type_primitive(TY_ERROR);
        int64_t len = 0;
        if (!eval_const_int_sema(s, tr->array_len_expr, &len, 0) || len <= 0) {
            quds_diag_errorf(s->diags, tr->array_len_expr ? tr->array_len_expr->span : tr->span, "E200",
                             "fixed-size array length must be a positive compile-time integer constant");
            tr->resolved = quds_type_primitive(TY_ERROR);
            return tr->resolved;
        }
        QudsType out = quds_type_array(s->arena, elem, len);
        register_mono_array(s, out);
        if (tr->is_optional_suffix && out.kind != TY_ERROR) {
            out = quds_type_optional(s->arena, out);
            register_mono_opt(s, out);
        }
        tr->resolved = out;
        return out;
    }

    if (tr->is_func_type) {
        QudsType *pts = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, tr->fn_param_count ? tr->fn_param_count : 1);
        for (size_t i = 0; i < tr->fn_param_count; i++) pts[i] = resolve_type_ref(s, &tr->fn_params[i]);
        QudsType rt = resolve_type_ref(s, tr->fn_ret);
        QudsType out = quds_type_func(s->arena, pts, tr->fn_param_count, rt);
        register_mono_func_type(s, out);
        if (tr->is_optional_suffix && out.kind != TY_ERROR) {
            out = quds_type_optional(s->arena, out);
            register_mono_opt(s, out);
        }
        tr->resolved = out;
        return out;
    }

    QudsStrView n = tr->name;
    QudsType out = quds_type_primitive(TY_ERROR);

    if (tr->module_alias.len > 0) {
        uint32_t target_mod = 0;
        if (!find_mod_alias(s->prog, sema_cur_mod(s), tr->module_alias, &target_mod)) {
            quds_diag_errorf(s->diags, tr->span, "E200", "unknown module alias '%.*s'",
                             (int)tr->module_alias.len, tr->module_alias.data);
            goto wrap_optional;
        }
        QudsValueClassDecl *vc = find_vclass_in_mod(s->prog, target_mod, n);
        QudsClassDecl *cls = vc ? NULL : find_class_in_mod(s->prog, target_mod, n);
        QudsInterfaceDecl *ifc = NULL;
        QudsSealedDecl *sd = NULL;
        QudsTypeAliasDecl *ta = NULL;
        if (!vc && !cls) {
            for (size_t i = 0; i < s->prog->iface_count; i++) {
                if (s->prog->interfaces[i]->mod_id == target_mod && quds_sv_eq(s->prog->interfaces[i]->name, n)) {
                    ifc = s->prog->interfaces[i];
                    break;
                }
            }
        }
        if (!vc && !cls && !ifc) {
            for (size_t i = 0; i < s->prog->sealed_count; i++) {
                if (s->prog->sealeds[i]->mod_id == target_mod && quds_sv_eq(s->prog->sealeds[i]->name, n)) {
                    sd = s->prog->sealeds[i];
                    break;
                }
            }
        }
        if (!vc && !cls && !ifc && !sd) {
            ta = find_type_alias_in_mod(s->prog, target_mod, n);
        }
        if (vc) {
            check_decl_visibility(s, vc->mod_id, vc->is_pub, vc->is_private, vc->name, tr->span);
            if (vc->type_param_count > 0) {
                QudsType *targs = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, tr->type_arg_count ? tr->type_arg_count : 1);
                for (size_t i = 0; i < tr->type_arg_count; i++) targs[i] = resolve_type_ref(s, &tr->type_args[i]);
                QudsValueClassDecl *spec = instantiate_vclass(s, vc, targs, tr->type_arg_count, tr->span);
                if (spec) out = quds_type_vclass(spec);
            } else {
                out = quds_type_vclass(vc);
            }
        } else if (cls) {
            check_decl_visibility(s, cls->mod_id, cls->is_pub, cls->is_private, cls->name, tr->span);
            cls = specialize_class(s, cls, tr->type_args, tr->type_arg_count, tr->span);
            if (cls) out = quds_type_class(cls);
        } else if (ifc) {
            check_decl_visibility(s, ifc->mod_id, ifc->is_pub, ifc->is_private, ifc->name, tr->span);
            out = quds_type_interface(ifc);
        } else if (sd) {
            check_decl_visibility(s, sd->mod_id, sd->is_pub, sd->is_private, sd->name, tr->span);
            out = quds_type_sealed(sd);
        } else if (ta) {
            check_decl_visibility(s, ta->mod_id, ta->is_pub, ta->is_private, ta->name, tr->span);
            if (s->alias_depth >= 16) {
                quds_diag_errorf(s->diags, tr->span, "E200", "cyclic type alias '%.*s'", (int)ta->name.len, ta->name.data);
            } else {
                uint32_t saved_mod = s->cur_mod_id;
                s->cur_mod_id = ta->mod_id;
                s->alias_depth++;
                out = resolve_type_ref(s, &ta->target);
                s->alias_depth--;
                s->cur_mod_id = saved_mod;
            }
        } else {
            quds_diag_errorf(s->diags, tr->span, "E200", "unknown type '%.*s.%.*s'",
                             (int)tr->module_alias.len, tr->module_alias.data, (int)n.len, n.data);
        }
        goto wrap_optional;
    }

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
    else if (quds_sv_eq_cstr(n, "c_char")) out = quds_type_primitive(TY_I8);
    else if (quds_sv_eq_cstr(n, "c_uchar")) out = quds_type_primitive(TY_U8);
    else if (quds_sv_eq_cstr(n, "c_short")) out = quds_type_primitive(TY_I16);
    else if (quds_sv_eq_cstr(n, "c_ushort")) out = quds_type_primitive(TY_U16);
    else if (quds_sv_eq_cstr(n, "c_int")) out = quds_type_primitive(TY_C_INT);
    else if (quds_sv_eq_cstr(n, "c_uint")) out = quds_type_primitive(TY_C_UINT);
    else if (quds_sv_eq_cstr(n, "c_long")) out = quds_type_primitive(TY_C_LONG);
    else if (quds_sv_eq_cstr(n, "c_ulong")) out = quds_type_primitive(TY_C_ULONG);
    else if (quds_sv_eq_cstr(n, "f32")) out = quds_type_primitive(TY_F32);
    else if (quds_sv_eq_cstr(n, "double") || quds_sv_eq_cstr(n, "float") || quds_sv_eq_cstr(n, "f64"))
        out = quds_type_primitive(TY_F64);
    else if (quds_sv_eq_cstr(n, "String")) out = quds_type_primitive(TY_STRING);
    else if (quds_sv_eq_cstr(n, "Arena")) out = quds_type_primitive(TY_ARENA);
    else if (quds_sv_eq_cstr(n, "Ptr")) {
        if (tr->type_arg_count != 1) quds_diag_errorf(s->diags, tr->span, "E200", "Ptr<T> requires 1 type argument");
        else out = quds_type_ptr(s->arena, resolve_type_ref(s, &tr->type_args[0]));
    } else if (quds_sv_eq_cstr(n, "CFn")) {
        if (tr->type_arg_count != 1 || !tr->type_args[0].is_func_type) {
            quds_diag_errorf(s->diags, tr->span, "E200", "CFn<...> requires a function signature '(T1, T2) -> R'");
        } else {
            QudsTypeRef *sig = &tr->type_args[0];
            QudsType *pts = sig->fn_param_count ? QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, sig->fn_param_count) : NULL;
            for (size_t i = 0; i < sig->fn_param_count; i++) pts[i] = resolve_type_ref(s, &sig->fn_params[i]);
            QudsType rt = resolve_type_ref(s, sig->fn_ret);
            out = quds_type_cfn(s->arena, pts, sig->fn_param_count, rt, tr->cfn_callconv);
            register_mono_cfn_type(s, out);
        }
    } else if (quds_sv_eq_cstr(n, "Weak")) {
        if (tr->type_arg_count != 1) quds_diag_errorf(s->diags, tr->span, "E200", "Weak<Class> requires 1 type argument");
        else {
            QudsType target = resolve_type_ref(s, &tr->type_args[0]);
            if (target.kind != TY_CLASS) quds_diag_errorf(s->diags, tr->span, "E200", "Weak<T> requires a heap class");
            else {
                out = quds_type_weak(target.cls);
                register_mono_opt(s, quds_type_optional(s->arena, target));
            }
        }
    } else if (quds_sv_eq_cstr(n, "Slice")) {
        if (tr->type_arg_count != 1) quds_diag_errorf(s->diags, tr->span, "E200", "Slice<T> requires 1 type argument");
        else {
            out = quds_type_slice(s->arena, resolve_type_ref(s, &tr->type_args[0]));
            register_mono_slice(s, out);
        }
    } else if (quds_sv_eq_cstr(n, "List")) {
        if (tr->type_arg_count != 1) quds_diag_errorf(s->diags, tr->span, "E200", "List<T> requires 1 type argument");
        else {
            out = quds_type_list(s->arena, resolve_type_ref(s, &tr->type_args[0]));
            register_mono_list(s, out);
        }
    } else if (quds_sv_eq_cstr(n, "Map")) {
        if (tr->type_arg_count != 2) quds_diag_errorf(s->diags, tr->span, "E200", "Map<K, V> requires 2 type arguments");
        else {
            out = quds_type_map(s->arena, resolve_type_ref(s, &tr->type_args[0]), resolve_type_ref(s, &tr->type_args[1]));
            register_mono_map(s, out);
        }
    } else if (quds_sv_eq_cstr(n, "Optional")) {
        if (tr->type_arg_count != 1) quds_diag_errorf(s->diags, tr->span, "E200", "Optional<T> requires 1 type argument");
        else {
            out = quds_type_optional(s->arena, resolve_type_ref(s, &tr->type_args[0]));
            register_mono_opt(s, out);
        }
    } else if (quds_sv_eq_cstr(n, "Result")) {
        if (tr->type_arg_count != 2) quds_diag_errorf(s->diags, tr->span, "E200", "Result<T, E> requires 2 type arguments");
        else {
            out = quds_type_result(s->arena, resolve_type_ref(s, &tr->type_args[0]), resolve_type_ref(s, &tr->type_args[1]));
            register_mono_res(s, out);
        }
    } else if (quds_sv_eq_cstr(n, "Future")) {
        if (tr->type_arg_count != 1) quds_diag_errorf(s->diags, tr->span, "E200", "Future<T> requires 1 type argument");
        else out = quds_type_future(s->arena, resolve_type_ref(s, &tr->type_args[0]));
    } else if (quds_sv_eq_cstr(n, "Mutex")) {
        out = quds_type_primitive(TY_MUTEX);
    } else if (quds_sv_eq_cstr(n, "Channel")) {
        if (tr->type_arg_count == 0) {
            out = quds_type_primitive(TY_CHANNEL);
        } else if (tr->type_arg_count == 1) {
            QudsType elem = resolve_type_ref(s, &tr->type_args[0]);
            if (elem.kind == TY_I64) {
                out = quds_type_primitive(TY_CHANNEL);
            } else {
                out = quds_type_channel(s->arena, elem);
                register_mono_channel(s, out);
            }
        } else {
            quds_diag_errorf(s->diags, tr->span, "E200", "Channel<T> takes at most 1 type argument");
        }
    } else if (quds_sv_eq_cstr(n, "Task")) {
        out = quds_type_primitive(TY_TASK);
    } else if (quds_sv_eq_cstr(n, "TaskGroup")) {
        out = quds_type_primitive(TY_TASK_GROUP);
    } else {
        QudsValueClassDecl *vc = find_vclass(s->prog, n);
        QudsClassDecl *cls = vc ? NULL : find_class(s->prog, n);
        QudsInterfaceDecl *ifc = (vc || cls) ? NULL : find_interface(s->prog, n);
        QudsSealedDecl *sd = (vc || cls || ifc) ? NULL : find_sealed(s->prog, n);
        QudsTypeAliasDecl *ta = (vc || cls || ifc || sd) ? NULL : find_type_alias(s->prog, n);
        if (vc) {
            if (vc->type_param_count > 0) {
                QudsType *targs = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, tr->type_arg_count ? tr->type_arg_count : 1);
                for (size_t i = 0; i < tr->type_arg_count; i++) targs[i] = resolve_type_ref(s, &tr->type_args[i]);
                QudsValueClassDecl *spec = instantiate_vclass(s, vc, targs, tr->type_arg_count, tr->span);
                if (spec) out = quds_type_vclass(spec);
            } else {
                out = quds_type_vclass(vc);
            }
        } else if (cls) {
            cls = specialize_class(s, cls, tr->type_args, tr->type_arg_count, tr->span);
            if (cls) out = quds_type_class(cls);
        } else if (ifc) {
            out = quds_type_interface(ifc);
        } else if (sd) {
            out = quds_type_sealed(sd);
        } else if (ta) {
            if (s->alias_depth >= 16) {
                quds_diag_errorf(s->diags, tr->span, "E200", "cyclic type alias '%.*s'", (int)ta->name.len, ta->name.data);
            } else {
                uint32_t saved_mod = s->cur_mod_id;
                s->cur_mod_id = ta->mod_id;
                s->alias_depth++;
                out = resolve_type_ref(s, &ta->target);
                s->alias_depth--;
                s->cur_mod_id = saved_mod;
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

static bool ctfe_eval_int(Sema *s, const QudsExpr *e, int64_t *out);

static bool eval_const_int_sema(Sema *s, const QudsExpr *e, int64_t *out, int depth) {
    if (!e || depth > 16) return false;
    switch (e->kind) {
        case EXPR_CALL:
        case EXPR_INDEX:
        case EXPR_IF:
            return s != NULL && ctfe_eval_int(s, e, out);
        case EXPR_INT: *out = e->as.int_val; return true;
        case EXPR_IDENT:
            if (s) {
                QudsConstDecl *cd = e->as.ident.resolved_const;
                if (!cd) cd = find_const_in_mod(s->prog, sema_cur_mod(s), e->as.ident.name);
                if (cd && !cd->is_static_var) {
                    return eval_const_int_sema(s, cd->init, out, depth + 1);
                }
            }
            return false;
        case EXPR_FIELD:
            if (s) {
                QudsConstDecl *cd = e->as.field.resolved_const;
                if (!cd && e->as.field.object && e->as.field.object->kind == EXPR_IDENT) {
                    uint32_t target_mod = 0;
                    if (find_mod_alias(s->prog, sema_cur_mod(s), e->as.field.object->as.ident.name, &target_mod)) {
                        cd = find_const_in_mod(s->prog, target_mod, e->as.field.field_name);
                    }
                }
                if (cd && !cd->is_static_var) {
                    return eval_const_int_sema(s, cd->init, out, depth + 1);
                }
                /* `Enum.count` */
                if (e->as.field.builtin_prop == BP_ENUM_COUNT) { *out = e->as.field.resolved_enum_idx; return true; }
                if (!cd && e->as.field.object && e->as.field.object->kind == EXPR_IDENT &&
                    quds_sv_eq_cstr(e->as.field.field_name, "count")) {
                    QudsSealedDecl *esd = find_sealed_in_mod(s->prog, sema_cur_mod(s), e->as.field.object->as.ident.name);
                    if (!esd) esd = find_sealed(s->prog, e->as.field.object->as.ident.name);
                    if (esd && esd->is_enum) {
                        for (size_t v = 0; v < esd->variant_count; v++) {
                            if (quds_sv_eq_cstr(esd->variants[v].name, "count")) return false;
                        }
                        *out = (int64_t)esd->variant_count;
                        return true;
                    }
                }
            }
            return false;
        case EXPR_UNARY:
            if (e->as.unary.op == UNOP_NEG && eval_const_int_sema(s, e->as.unary.operand, out, depth + 1)) {
                *out = -(*out); return true;
            }
            if (e->as.unary.op == UNOP_BITNOT && eval_const_int_sema(s, e->as.unary.operand, out, depth + 1)) {
                *out = ~(*out); return true;
            }
            return false;
        case EXPR_BINARY: {
            int64_t l = 0, r = 0;
            if (!eval_const_int_sema(s, e->as.binary.left, &l, depth + 1) ||
                !eval_const_int_sema(s, e->as.binary.right, &r, depth + 1)) return false;
            switch (e->as.binary.op) {
                case BINOP_ADD: *out = l + r; return true;
                case BINOP_SUB: *out = l - r; return true;
                case BINOP_MUL: *out = l * r; return true;
                case BINOP_DIV:
                case BINOP_IDIV: if (r == 0) return false; *out = l / r; return true;
                case BINOP_MOD: if (r == 0) return false; *out = l % r; return true;
                case BINOP_SHL: if (r < 0 || r >= 63) return false; *out = l << r; return true;
                case BINOP_SHR: if (r < 0 || r >= 63) return false; *out = l >> r; return true;
                case BINOP_BITOR: *out = l | r; return true;
                case BINOP_BITAND: *out = l & r; return true;
                case BINOP_BITXOR: *out = l ^ r; return true;
                default: return false;
            }
        }
        case EXPR_CAST:
            return eval_const_int_sema(s, e->as.cast.expr, out, depth + 1);
        default: return false;
    }
}

static bool eval_const_int(const QudsExpr *e, int64_t *out) {
    return eval_const_int_sema(NULL, e, out, 0);
}

static bool is_const_expr(const QudsExpr *e) {
    if (!e) return false;
    switch (e->kind) {
        case EXPR_INT: case EXPR_FLOAT: case EXPR_BOOL: case EXPR_STRING: case EXPR_EMBED_BYTES: case EXPR_NULL: return true;
        case EXPR_IDENT:
            return e->as.ident.is_top_const &&
                   !(e->as.ident.resolved_const && e->as.ident.resolved_const->is_static_var);
        case EXPR_FIELD:
            if (e->as.field.resolved_enum != NULL) return true;
            return e->as.field.resolved_const != NULL && !e->as.field.resolved_const->is_static_var;
        case EXPR_UNARY: return !e->as.unary.resolved_op_fn && is_const_expr(e->as.unary.operand);
        case EXPR_BINARY: return !e->as.binary.resolved_op_fn && is_const_expr(e->as.binary.left) && is_const_expr(e->as.binary.right);
        case EXPR_CAST: return !e->as.cast.resolved_cast_fn && is_const_expr(e->as.cast.expr);
        case EXPR_LIST_LIT:
            if (e->type.kind != TY_ARRAY || e->as.list_lit.has_control_elems) return false;
            for (size_t i = 0; i < e->as.list_lit.count; i++) {
                if (!is_const_expr(e->as.list_lit.items[i])) return false;
            }
            return true;
        default: return false;
    }
}

static bool is_static_init_expr(const QudsExpr *e) {
    if (!e) return false;
    switch (e->kind) {
        case EXPR_INT: case EXPR_FLOAT: case EXPR_BOOL: case EXPR_EMBED_BYTES: case EXPR_NULL: return true;
        case EXPR_IDENT:
            if (e->as.ident.is_unit_variant) return true;
            return e->as.ident.is_top_const &&
                   !(e->as.ident.resolved_const && e->as.ident.resolved_const->is_static_var);
        case EXPR_FIELD:
            if (e->as.field.resolved_enum != NULL) return true;
            return e->as.field.resolved_const != NULL && !e->as.field.resolved_const->is_static_var;
        case EXPR_UNARY: return !e->as.unary.resolved_op_fn && is_static_init_expr(e->as.unary.operand);
        case EXPR_BINARY: return !e->as.binary.resolved_op_fn && is_static_init_expr(e->as.binary.left) && is_static_init_expr(e->as.binary.right);
        case EXPR_CAST: return !e->as.cast.resolved_cast_fn && is_static_init_expr(e->as.cast.expr);
        case EXPR_ARRAY_REPEAT:
            return is_static_init_expr(e->as.array_repeat.value);
        case EXPR_LIST_LIT:
            if (e->type.kind != TY_ARRAY || e->as.list_lit.has_control_elems) return false;
            for (size_t i = 0; i < e->as.list_lit.count; i++) {
                if (!is_static_init_expr(e->as.list_lit.items[i])) return false;
            }
            return true;
        case EXPR_CALL:
            if (e->as.call.resolved_ctor != NULL) {
                for (size_t i = 0; i < e->as.call.arg_count; i++) {
                    if (!is_static_init_expr(e->as.call.args[i].value)) return false;
                }
                return true;
            }
            return false;
        default:
            return false;
    }
}

#include "sema_ctfe.h"

static bool is_numeric_literal_expr(const QudsExpr *e) {
    if (!e) return false;
    if (e->kind == EXPR_INT || e->kind == EXPR_FLOAT) return true;
    if (e->kind == EXPR_UNARY && e->as.unary.op == UNOP_NEG && e->as.unary.operand) {
        return e->as.unary.operand->kind == EXPR_INT || e->as.unary.operand->kind == EXPR_FLOAT;
    }
    return false;
}

static bool int_literal_fits_type(uint64_t uv, bool is_neg, QudsType target) {
    if (!is_neg) {
        switch (target.kind) {
            case TY_U8:    return uv <= 255ULL;
            case TY_U16:   return uv <= 65535ULL;
            case TY_U32:
            case TY_C_UINT: return uv <= 4294967295ULL;
            case TY_U64:
            case TY_USIZE:
            case TY_C_ULONG: return true;
            case TY_I8:    return uv <= 127ULL;
            case TY_I16:   return uv <= 32767ULL;
            case TY_I32:
            case TY_C_INT: return uv <= 2147483647ULL;
            case TY_I64:
            case TY_ISIZE:
            case TY_C_LONG: return true;
            default:       return false;
        }
    } else {
        switch (target.kind) {
            case TY_U8:
            case TY_U16:
            case TY_U32:
            case TY_C_UINT:
            case TY_U64:
            case TY_USIZE:
            case TY_C_ULONG: return uv == 0ULL;
            case TY_I8:    return uv <= 128ULL;
            case TY_I16:   return uv <= 32768ULL;
            case TY_I32:
            case TY_C_INT: return uv <= 2147483648ULL;
            case TY_I64:
            case TY_ISIZE:
            case TY_C_LONG: return uv <= 9223372036854775808ULL;
            default:       return false;
        }
    }
}

static bool try_adapt_literal(QudsExpr *expr, QudsType target) {
    if (!expr) return false;
    if (expr->kind == EXPR_INT && quds_type_is_int(target)) {
        if (!int_literal_fits_type((uint64_t)expr->as.int_val, false, target)) return false;
        expr->type = target;
        return true;
    }
    if (expr->kind == EXPR_FLOAT && quds_type_is_float(target)) {
        expr->type = target;
        return true;
    }
    if (expr->kind == EXPR_UNARY && expr->as.unary.op == UNOP_NEG && expr->as.unary.operand) {
        if (expr->as.unary.operand->kind == EXPR_INT && quds_type_is_int(target)) {
            if (!int_literal_fits_type((uint64_t)expr->as.unary.operand->as.int_val, true, target)) return false;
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

static bool is_lossless_numeric_widening(QudsType src, QudsType dst) {
    if (quds_type_eq(src, dst)) return false;
    switch (src.kind) {
        case TY_I8:
            return dst.kind == TY_I16 || dst.kind == TY_I32 || dst.kind == TY_C_INT || dst.kind == TY_I64 || dst.kind == TY_ISIZE;
        case TY_I16:
            return dst.kind == TY_I32 || dst.kind == TY_C_INT || dst.kind == TY_I64 || dst.kind == TY_ISIZE;
        case TY_I32:
        case TY_C_INT:
            return dst.kind == TY_I64 || dst.kind == TY_ISIZE;
        case TY_U8:
            return dst.kind == TY_U16 || dst.kind == TY_U32 || dst.kind == TY_C_UINT || dst.kind == TY_U64 || dst.kind == TY_USIZE ||
                   dst.kind == TY_I16 || dst.kind == TY_I32 || dst.kind == TY_C_INT || dst.kind == TY_I64 || dst.kind == TY_ISIZE;
        case TY_U16:
            return dst.kind == TY_U32 || dst.kind == TY_C_UINT || dst.kind == TY_U64 || dst.kind == TY_USIZE ||
                   dst.kind == TY_I32 || dst.kind == TY_C_INT || dst.kind == TY_I64 || dst.kind == TY_ISIZE;
        case TY_U32:
        case TY_C_UINT:
            return dst.kind == TY_U64 || dst.kind == TY_USIZE ||
                   dst.kind == TY_I64 || dst.kind == TY_ISIZE;
        case TY_F32:
            return dst.kind == TY_F64;
        default:
            return false;
    }
}

static void wrap_expr_with_cast(Sema *s, QudsExpr *expr, QudsType target, QudsFuncDecl *cast_fn) {
    QudsExpr *inner = QUDS_ARENA_NEW(s->arena, QudsExpr);
    *inner = *expr;
    QudsSpan sp = expr->span;
    memset(expr, 0, sizeof(*expr));
    expr->kind = EXPR_CAST;
    expr->span = sp;
    expr->type = target;
    expr->as.cast.expr = inner;
    expr->as.cast.resolved_cast_fn = cast_fn;
}

static bool cast_is_accessible(Sema *s, const QudsFuncDecl *cf) {
    if (!cf || !cf->is_cast) return false;
    if (cf->mod_id == sema_cur_mod(s)) return true;
    if (cf->is_private) return false;
    return true;
}

static bool cast_matches_src(const QudsExpr *expr, QudsType src_t, QudsType param_t, bool *used_literal_adapt) {
    *used_literal_adapt = false;
    if (quds_type_eq(src_t, param_t)) return true;
    if (expr && is_numeric_literal_expr(expr)) {
        if (expr->kind == EXPR_INT && quds_type_is_int(param_t)) {
            if (int_literal_fits_type((uint64_t)expr->as.int_val, false, param_t)) {
                *used_literal_adapt = true;
                return true;
            }
        } else if (expr->kind == EXPR_FLOAT && quds_type_is_float(param_t)) {
            *used_literal_adapt = true;
            return true;
        } else if (expr->kind == EXPR_UNARY && expr->as.unary.op == UNOP_NEG && expr->as.unary.operand) {
            if (expr->as.unary.operand->kind == EXPR_INT && quds_type_is_int(param_t) &&
                int_literal_fits_type((uint64_t)expr->as.unary.operand->as.int_val, true, param_t)) {
                *used_literal_adapt = true;
                return true;
            }
            if (expr->as.unary.operand->kind == EXPR_FLOAT && quds_type_is_float(param_t)) {
                *used_literal_adapt = true;
                return true;
            }
        }
    }
    return false;
}

static void collect_user_casts_on_type(Sema *s, QudsType owner_t, const QudsExpr *expr,
                                       QudsType src_t, QudsType dst_t, bool allow_explicit,
                                       QudsFuncDecl **exact_match, int *exact_count,
                                       QudsFuncDecl **lit_match, int *lit_count) {
    if (owner_t.kind == TY_VALUE_CLASS && owner_t.vclass) {
        QudsValueClassDecl *vc = owner_t.vclass;
        for (size_t i = 0; i < vc->cast_count; i++) {
            QudsFuncDecl *cf = vc->casts[i];
            if (!cf || cf->param_count != 1) continue;
            if (!allow_explicit && !cf->is_implicit_cast) continue;
            if (!cast_is_accessible(s, cf)) continue;
            if (!quds_type_eq(cf->resolved_return_type, dst_t)) continue;
            bool used_lit = false;
            if (!cast_matches_src(expr, src_t, cf->params[0].type_ref.resolved, &used_lit)) continue;
            if (!used_lit) {
                if (*exact_match != cf) { *exact_match = cf; (*exact_count)++; }
            } else {
                if (*lit_match != cf) { *lit_match = cf; (*lit_count)++; }
            }
        }
    } else if (owner_t.kind == TY_CLASS && owner_t.cls) {
        for (QudsClassDecl *cls = owner_t.cls; cls != NULL; cls = cls->base_class) {
            for (size_t i = 0; i < cls->cast_count; i++) {
                QudsFuncDecl *cf = cls->casts[i];
                if (!cf || cf->param_count != 1) continue;
                if (!allow_explicit && !cf->is_implicit_cast) continue;
                if (!cast_is_accessible(s, cf)) continue;
                if (!quds_type_eq(cf->resolved_return_type, dst_t)) continue;
                bool used_lit = false;
                if (!cast_matches_src(expr, src_t, cf->params[0].type_ref.resolved, &used_lit)) continue;
                if (!used_lit) {
                    if (*exact_match != cf) { *exact_match = cf; (*exact_count)++; }
                } else {
                    if (*lit_match != cf) { *lit_match = cf; (*lit_count)++; }
                }
            }
        }
    }
    for (size_t e = 0; e < s->prog->extend_count; e++) {
        const QudsExtendDecl *ex = s->prog->extends[e];
        if (!quds_type_eq(ex->target_type.resolved, owner_t)) continue;
        for (size_t i = 0; i < ex->cast_count; i++) {
            QudsFuncDecl *cf = ex->casts[i];
            if (!cf || cf->param_count != 1) continue;
            if (!allow_explicit && !cf->is_implicit_cast) continue;
            if (!cast_is_accessible(s, cf) || !ext_method_visible(s, ex, cf)) continue;
            if (!quds_type_eq(cf->resolved_return_type, dst_t)) continue;
            bool used_lit = false;
            if (!cast_matches_src(expr, src_t, cf->params[0].type_ref.resolved, &used_lit)) continue;
            if (!used_lit) {
                if (*exact_match != cf) { *exact_match = cf; (*exact_count)++; }
            } else {
                if (*lit_match != cf) { *lit_match = cf; (*lit_count)++; }
            }
        }
    }
}

static QudsFuncDecl *find_user_cast(Sema *s, QudsExpr *expr, QudsType src_t, QudsType dst_t,
                                    bool allow_explicit, QudsSpan span, bool *out_ambiguous) {
    *out_ambiguous = false;
    QudsFuncDecl *exact_match = NULL;
    int exact_count = 0;
    QudsFuncDecl *lit_match = NULL;
    int lit_count = 0;
    collect_user_casts_on_type(s, src_t, expr, src_t, dst_t, allow_explicit,
                               &exact_match, &exact_count, &lit_match, &lit_count);
    collect_user_casts_on_type(s, dst_t, expr, src_t, dst_t, allow_explicit,
                               &exact_match, &exact_count, &lit_match, &lit_count);
    if (exact_count > 1) {
        *out_ambiguous = true;
        quds_diag_errorf(s->diags, span, "E207",
                         "ambiguous %s cast from '%s' to '%s'",
                         allow_explicit ? "explicit" : "implicit",
                         quds_type_name(src_t), quds_type_name(dst_t));
        return NULL;
    }
    if (exact_count == 1) return exact_match;
    if (lit_count > 1) {
        *out_ambiguous = true;
        quds_diag_errorf(s->diags, span, "E207",
                         "ambiguous %s cast from literal '%s' to '%s'",
                         allow_explicit ? "explicit" : "implicit",
                         quds_type_name(src_t), quds_type_name(dst_t));
        return NULL;
    }
    if (lit_count == 1) {
        if (expr) try_adapt_literal(expr, lit_match->params[0].type_ref.resolved);
        return lit_match;
    }
    return NULL;
}

static bool check_assignable(Sema *s, QudsExpr *expr, QudsType target) {
    if (expr->type.kind == TY_ERROR || target.kind == TY_ERROR) return true;
    if (quds_type_eq(expr->type, target)) return true;
    /* Implicit [T; N] -> Slice<T> zero-copy view coercion */
    if (target.kind == TY_SLICE && expr->type.kind == TY_ARRAY &&
        target.elem && expr->type.elem && quds_type_eq(*expr->type.elem, *target.elem)) {
        return true;
    }
    /* Implicit class -> interface fat-pointer conversion */
    if (target.kind == TY_INTERFACE && expr->type.kind == TY_CLASS &&
        class_implements(expr->type.cls, target.iface)) {
        return true;
    }
    /* Implicit class -> Weak<class> conversion */
    if (target.kind == TY_WEAK && expr->type.kind == TY_CLASS && expr->type.cls == target.cls) {
        return true;
    }
    if (expr->kind == EXPR_NULL &&
        (target.kind == TY_OPTIONAL || target.kind == TY_WEAK ||
         target.kind == TY_PTR || target.kind == TY_CFN)) {
        expr->type = target;
        return true;
    }
    if (target.kind == TY_OPTIONAL && target.elem && check_assignable(s, expr, *target.elem)) {
        return true;
    }
    /* Range-checked numeric literal adaptation (e.g. x: u32 = 1024, b: u8 = 255) */
    if (try_adapt_literal(expr, target)) {
        return true;
    }
    /* Safe lossless numeric widening (e.g. u8 -> u32, i32 -> i64, f32 -> f64) */
    if (s && is_lossless_numeric_widening(expr->type, target)) {
        wrap_expr_with_cast(s, expr, target, NULL);
        return true;
    }
    /* User-defined single-hop `implicit cast(source: Src) -> Target` */
    if (s && expr->kind != EXPR_CAST) {
        bool ambig = false;
        QudsFuncDecl *cf = find_user_cast(s, expr, expr->type, target, false, expr->span, &ambig);
        if (ambig) {
            expr->type = quds_type_primitive(TY_ERROR);
            return true;
        }
        if (cf) {
            if (s->cur_func && s->cur_func->is_noalloc && !cf->is_noalloc) {
                check_noalloc_violation(s, expr->span, "non-@noalloc implicit cast");
            }
            if (cf->params[0].is_take) {
                QudsExpr *src_id = expr;
                if (src_id->kind == EXPR_MOVE) src_id = src_id->as.move_expr.inner;
                if (src_id->kind == EXPR_IDENT) {
                    Symbol *sym = scope_find_any(s->scope, src_id->as.ident.name);
                    if (sym && quds_type_needs_drop(sym->type)) {
                        sym->is_moved = true;
                        sym->moved_span = expr->span;
                        sym->mem_tier = MEM_MOVED;
                    }
                }
            }
            wrap_expr_with_cast(s, expr, target, cf);
            return true;
        }
    }
    return false;
}

/* =========================================================================
 * Static Acyclicity Analysis for Heap Classes
 * ========================================================================= */
static bool type_can_reach_class(const QudsProgram *prog, QudsType t, const QudsClassDecl *target,
                                 bool *visited_classes) {
    switch (t.kind) {
        case TY_CLASS: {
            if (t.cls == target) return true;
            size_t idx = 0;
            for (size_t i = 0; i < prog->class_count; i++) {
                if (prog->classes[i] == t.cls) { idx = i; break; }
            }
            if (visited_classes[idx]) return false;
            visited_classes[idx] = true;
            for (size_t f = 0; f < t.cls->field_count; f++) {
                if (t.cls->fields[f].is_weak) continue; /* weak breaks cycles! */
                if (type_can_reach_class(prog, t.cls->fields[f].type_ref.resolved, target, visited_classes)) {
                    return true;
                }
            }
            return false;
        }
        case TY_WEAK:
            return false; /* weak references never create strong cycles */
        case TY_INTERFACE:
            return true; /* conservative: interface may hold cyclic class */
        case TY_OPTIONAL:
        case TY_ARRAY:
        case TY_LIST:
            return t.elem && type_can_reach_class(prog, *t.elem, target, visited_classes);
        case TY_MAP:
            return (t.key && type_can_reach_class(prog, *t.key, target, visited_classes)) ||
                   (t.val && type_can_reach_class(prog, *t.val, target, visited_classes));
        case TY_RESULT:
            return (t.ok && type_can_reach_class(prog, *t.ok, target, visited_classes)) ||
                   (t.err && type_can_reach_class(prog, *t.err, target, visited_classes));
        case TY_VALUE_CLASS:
            for (size_t f = 0; f < t.vclass->field_count; f++) {
                if (type_can_reach_class(prog, t.vclass->fields[f].type_ref.resolved, target, visited_classes)) {
                    return true;
                }
            }
            return false;
        default:
            return false;
    }
}

static void compute_class_acyclicity(QudsProgram *prog) {
    if (prog->class_count == 0) return;
    bool *visited = (bool *)calloc(prog->class_count, sizeof(bool));
    for (size_t i = 0; i < prog->class_count; i++) {
        QudsClassDecl *cls = prog->classes[i];
        bool cyclic = false;
        for (size_t f = 0; f < cls->field_count; f++) {
            if (cls->fields[f].is_weak) continue;
            memset(visited, 0, sizeof(bool) * prog->class_count);
            if (type_can_reach_class(prog, cls->fields[f].type_ref.resolved, cls, visited)) {
                cyclic = true;
                break;
            }
        }
        cls->is_cyclic = cyclic;
    }
    free(visited);
}

static bool is_mutable_lvalue(Sema *s, const QudsExpr *e, bool *out_is_immutable) {
    if (!e) return false;
    switch (e->kind) {
        case EXPR_IDENT:
            if (e->as.ident.is_class_field_of_self) {
                int fi = find_class_field_index(s->cur_func->owner_class, e->as.ident.name);
                if (fi >= 0 && s->cur_func->owner_class->fields[fi].is_var) return true;
                if (out_is_immutable) *out_is_immutable = true;
                return false;
            }
            if (e->as.ident.resolved_const) {
                if (e->as.ident.resolved_const->is_static_var) return true;
                if (out_is_immutable) *out_is_immutable = true;
                return false;
            }
            {
                Symbol *sym = scope_find_any(s->scope, e->as.ident.name);
                if (sym && sym->is_mutable) return true;
                if (sym && out_is_immutable) *out_is_immutable = true;
                return false;
            }
        case EXPR_FIELD:
            if (e->as.field.resolved_const) {
                if (e->as.field.resolved_const->is_static_var) return true;
                if (out_is_immutable) *out_is_immutable = true;
                return false;
            }
            if (e->as.field.resolved_enum != NULL) {
                if (out_is_immutable) *out_is_immutable = true;
                return false;
            }
            if (e->as.field.resolved_prop_setter != NULL) {
                if (e->as.field.object->type.kind == TY_CLASS) return true;
                return is_mutable_lvalue(s, e->as.field.object, out_is_immutable);
            }
            if (e->as.field.resolved_prop_getter != NULL) {
                if (out_is_immutable) *out_is_immutable = true;
                return false;
            }
            if (e->as.field.builtin_prop != BP_NONE) return false;
            if (e->as.field.is_class_field) {
                QudsClassDecl *cls = e->as.field.object->type.cls;
                if (cls && e->as.field.field_index >= 0 && cls->fields[e->as.field.field_index].is_var) {
                    return true;
                }
                if (out_is_immutable) *out_is_immutable = true;
                return false;
            }
            return is_mutable_lvalue(s, e->as.field.object, out_is_immutable);
        case EXPR_INDEX:
            if (e->as.index_expr.object->type.kind == TY_SLICE) {
                if (out_is_immutable) *out_is_immutable = true;
                return false;
            }
            if (e->as.index_expr.object->type.kind == TY_LIST ||
                e->as.index_expr.object->type.kind == TY_ARRAY) {
                return is_mutable_lvalue(s, e->as.index_expr.object, out_is_immutable);
            }
            return false;
        default:
            return false;
    }
}

static QudsType check_expr(Sema *s, QudsExpr *e, QudsType expected_hint);
static bool check_block(Sema *s, QudsBlock *block);

/* Lowers the trailing positional arguments bound to a variadic parameter `xs: T...`
 * into a single argument:
 *   f(a, b, c)   -> f([a, b, c])  as a stack [T; 3] viewed as Slice<T> (no heap)
 *   f()          -> f(<empty Slice<T>>)
 *   f(...xs)     -> f(xs) for Slice<T> / [T; N], f(xs.asSlice()) for List<T>
 * Returns the index of the (already type-checked) synthesized argument, or -1. */
static int lower_variadic_call_args(Sema *s, QudsExpr *call, const char *callee_label,
                                    const QudsParam *params, size_t param_count) {
    size_t v = param_count - 1;
    QudsType slice_t = params[v].type_ref.resolved;
    if (slice_t.kind != TY_SLICE || !slice_t.elem) return -1;
    QudsType elem_t = *slice_t.elem;
    if (call->as.call.variadic_lowered) return (int)v;
    call->as.call.variadic_lowered = true;

    size_t n = call->as.call.arg_count;
    size_t pos_end = 0;
    while (pos_end < n && !call->as.call.args[pos_end].is_named) pos_end++;
    for (size_t i = 0; i < n; i++) {
        if (call->as.call.args[i].is_spread && (i < v || i >= pos_end)) {
            quds_diag_errorf(s->diags, call->as.call.args[i].span, "E217",
                             "spread '...' is only allowed for the variadic parameter '%.*s' of '%s'",
                             (int)params[v].name.len, params[v].name.data, callee_label);
        }
    }
    for (size_t i = pos_end; i < n; i++) {
        if (quds_sv_eq(call->as.call.args[i].name, params[v].name)) {
            quds_diag_errorf(s->diags, call->as.call.args[i].span, "E217",
                             "variadic parameter '%.*s' cannot be passed by name",
                             (int)params[v].name.len, params[v].name.data);
            return -1;
        }
    }
    if (pos_end < v) return -1; /* missing required args: reported by the caller */

    size_t var_count = pos_end - v;
    QudsArg packed;
    memset(&packed, 0, sizeof(packed));
    packed.span = var_count > 0 ? call->as.call.args[v].span : call->span;

    if (var_count == 1 && call->as.call.args[v].is_spread) {
        QudsExpr *src = call->as.call.args[v].value;
        QudsType st = check_expr(s, src, slice_t);
        if (st.kind == TY_LIST && st.elem && quds_type_eq(*st.elem, elem_t)) {
            /* xs.asSlice(): zero-copy view over the list storage */
            QudsExpr *field = QUDS_ARENA_NEW(s->arena, QudsExpr);
            memset(field, 0, sizeof(*field));
            field->kind = EXPR_FIELD;
            field->span = src->span;
            field->as.field.object = src;
            field->as.field.field_name = quds_sv_from_cstr("asSlice");
            QudsExpr *mc = QUDS_ARENA_NEW(s->arena, QudsExpr);
            memset(mc, 0, sizeof(*mc));
            mc->kind = EXPR_CALL;
            mc->span = src->span;
            mc->as.call.callee = field;
            src->type = quds_type_primitive(TY_UNKNOWN);
            packed.value = mc;
            check_expr(s, mc, slice_t);
        } else if (st.kind == TY_ERROR || st.kind == TY_SLICE || st.kind == TY_ARRAY) {
            packed.value = src;
        } else {
            quds_diag_errorf(s->diags, src->span, "E217",
                             "spread argument must be Slice<%s>, [%s; N] or List<%s>, got '%s'",
                             quds_type_name(elem_t), quds_type_name(elem_t), quds_type_name(elem_t),
                             quds_type_name(st));
            src->type = quds_type_primitive(TY_ERROR); /* suppress follow-up E214 */
            packed.value = src;
        }
    } else {
        QudsExpr *lit = QUDS_ARENA_NEW(s->arena, QudsExpr);
        memset(lit, 0, sizeof(*lit));
        lit->kind = EXPR_LIST_LIT;
        lit->span = packed.span;
        if (var_count > 0) {
            lit->as.list_lit.items = QUDS_ARENA_NEW_ARRAY(s->arena, QudsExpr *, var_count);
            lit->as.list_lit.count = var_count;
            for (size_t i = 0; i < var_count; i++) {
                lit->as.list_lit.items[i] = call->as.call.args[v + i].value;
                if (call->as.call.args[v + i].is_spread) {
                    quds_diag_errorf(s->diags, call->as.call.args[v + i].span, "E217",
                                     "spread '...' must be the only argument for variadic parameter '%.*s'",
                                     (int)params[v].name.len, params[v].name.data);
                }
            }
            QudsType at = quds_type_array(s->arena, elem_t, (int64_t)var_count);
            check_expr(s, lit, at);
        } else {
            lit->type = slice_t; /* empty view: emitted as { NULL, 0 } */
        }
        packed.value = lit;
    }

    /* Rebuild: fixed args, packed variadic arg, then named args. */
    size_t new_n = v + 1 + (n - pos_end);
    QudsArg *na = QUDS_ARENA_NEW_ARRAY(s->arena, QudsArg, new_n);
    for (size_t i = 0; i < v; i++) na[i] = call->as.call.args[i];
    na[v] = packed;
    for (size_t i = pos_end; i < n; i++) na[v + 1 + (i - pos_end)] = call->as.call.args[i];
    call->as.call.args = na;
    call->as.call.arg_count = new_n;
    return (int)v;
}

static void check_call_args_against_params(Sema *s, QudsExpr *call,
                                           const char *callee_label,
                                           const QudsParam *params, size_t param_count,
                                           const QudsFieldDecl *fields, size_t field_count) {
    bool is_ctor = (fields != NULL);
    size_t target_count = is_ctor ? field_count : param_count;
    int prechecked_arg = -1;
    if (!is_ctor && param_count > 0 && params[param_count - 1].is_variadic) {
        prechecked_arg = lower_variadic_call_args(s, call, callee_label, params, param_count);
    }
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
                if (quds_sv_eq(pname, arg->name)) { idx = (int)j; break; }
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
                                 "positional argument cannot follow named argument in call to '%s'", callee_label);
                continue;
            }
            if (next_pos >= target_count) {
                check_expr(s, arg->value, quds_type_primitive(TY_UNKNOWN));
                quds_diag_errorf(s->diags, arg->span, "E212",
                                 "too many arguments in call to '%s' (expected at most %zu)", callee_label, target_count);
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
        if ((int)i != prechecked_arg) check_expr(s, arg->value, expected);
        if (!check_assignable(s, arg->value, expected)) {
            quds_diag_errorf(s->diags, arg->span, "E214",
                             "argument type mismatch in call to '%s': expected '%s', got '%s'",
                             callee_label, quds_type_name(expected), quds_type_name(arg->value->type));
        }

        if (!is_ctor && params[idx].is_mut) {
            bool is_imm = false;
            if (!is_mutable_lvalue(s, arg->value, &is_imm)) {
                if (is_imm) {
                    quds_diag_errorf(s->diags, arg->span, "E215",
                                     "cannot pass immutable binding to 'mut' parameter '%.*s'",
                                     (int)params[idx].name.len, params[idx].name.data);
                } else {
                    quds_diag_errorf(s->diags, arg->span, "E215",
                                     "'mut' parameter '%.*s' requires a mutable variable or storage location",
                                     (int)params[idx].name.len, params[idx].name.data);
                }
            }
        }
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

    if (call->as.call.resolved_ctor && call->as.call.resolved_ctor->is_union) {
        if (call->as.call.arg_count > 1) {
            quds_diag_errorf(s->diags, call->span, "E212",
                             "union '%s' initializer takes at most 1 field", callee_label);
        }
    } else {
        for (size_t j = 0; j < target_count; j++) {
            if (order[j] == -1) {
                if (is_ctor ? (fields[j].default_expr != NULL) : (params[j].default_expr != NULL)) continue;
                QudsStrView pname = is_ctor ? fields[j].name : params[j].name;
                quds_diag_errorf(s->diags, call->span, "E216",
                                 "missing required argument '%.*s' in call to '%s'",
                                 (int)pname.len, pname.data, callee_label);
            }
        }
    }

    call->as.call.arg_order = order;
    call->as.call.param_count = target_count;
}

static bool require_mutable_receiver(Sema *s, QudsExpr *recv, QudsSpan span, const char *method_name) {
    bool is_imm = false;
    if (is_mutable_lvalue(s, recv, &is_imm)) return true;
    if (is_imm || recv->kind == EXPR_IDENT) {
        quds_diag_errorf(s->diags, span, "E223",
                         "cannot call mutating method '%s' on immutable binding",
                         method_name);
        return false;
    }
    return true;
}

static QudsType check_match_arms(Sema *s, QudsExpr *subject, QudsMatchArm *arms, size_t arm_count,
                                 bool is_expr, QudsType expected_hint, QudsSpan match_span, bool *all_ret_out) {
    QudsType st = check_expr(s, subject, quds_type_primitive(TY_UNKNOWN));
    bool has_wildcard = false;
    bool *covered = NULL;
    if (st.kind == TY_SEALED && st.sealed && st.sealed->variant_count > 0) {
        covered = (bool *)calloc(st.sealed->variant_count, sizeof(bool));
    }

    QudsType result_t = is_expr ? quds_type_primitive(TY_UNKNOWN) : quds_type_primitive(TY_VOID);
    bool all_ret = true;

    for (size_t i = 0; i < arm_count; i++) {
        QudsMatchArm *arm = &arms[i];
        push_scope(s);
        if (arm->is_wildcard) {
            if (!arm->guard_expr) has_wildcard = true;
        } else if (arm->is_variant) {
            if (st.kind != TY_SEALED || !st.sealed) {
                quds_diag_errorf(s->diags, arm->span, "E260",
                                 "variant pattern '%.*s' requires a sealed subject, got '%s'",
                                 (int)arm->variant_name.len, arm->variant_name.data, quds_type_name(st));
            } else {
                int vidx = -1;
                for (size_t v = 0; v < st.sealed->variant_count; v++) {
                    if (quds_sv_eq(st.sealed->variants[v].name, arm->variant_name)) { vidx = (int)v; break; }
                }
                if (vidx < 0) {
                    quds_diag_errorf(s->diags, arm->span, "E260",
                                     "sealed type '%.*s' has no variant '%.*s'",
                                     (int)st.sealed->name.len, st.sealed->name.data,
                                     (int)arm->variant_name.len, arm->variant_name.data);
                } else {
                    arm->variant_index = vidx;
                    if (!arm->guard_expr) covered[vidx] = true;
                    const QudsVariantDecl *vd = &st.sealed->variants[vidx];
                    if (arm->binding_count != vd->field_count) {
                        quds_diag_errorf(s->diags, arm->span, "E260",
                                         "variant '%.*s' has %zu fields, pattern binds %zu",
                                         (int)vd->name.len, vd->name.data, vd->field_count, arm->binding_count);
                    } else if (arm->binding_count > 0) {
                        arm->binding_sym_ids = QUDS_ARENA_NEW_ARRAY(s->arena, uint32_t, arm->binding_count);
                        arm->binding_types = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, arm->binding_count);
                        for (size_t b = 0; b < arm->binding_count; b++) {
                            QudsType ft = vd->fields[b].type_ref.resolved;
                            Symbol *bs = scope_add(s, arm->bindings[b], ft, false, false, false, false, false,
                                                   quds_type_needs_drop(ft) ? MEM_BORROWED : MEM_STACK, arm->span);
                            arm->binding_sym_ids[b] = bs->sym_id;
                            arm->binding_types[b] = ft;
                        }
                    }
                }
            }
        } else if (arm->lit_expr) {
            QudsType lt = check_expr(s, arm->lit_expr, st);
            if (!check_assignable(s, arm->lit_expr, st)) {
                quds_diag_errorf(s->diags, arm->lit_expr->span, "E260",
                                 "match pattern type '%s' does not match subject type '%s'",
                                 quds_type_name(lt), quds_type_name(st));
            }
        }

        if (arm->guard_expr) {
            QudsType gt = check_expr(s, arm->guard_expr, quds_type_primitive(TY_BOOL));
            if (gt.kind != TY_BOOL && gt.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, arm->guard_expr->span, "E217",
                                 "match guard 'when' condition must be 'bool', got '%s'", quds_type_name(gt));
            }
        }

        if (is_expr) {
            QudsType bt = check_expr(s, arm->body_expr, result_t.kind != TY_UNKNOWN ? result_t : expected_hint);
            if (result_t.kind == TY_UNKNOWN) result_t = bt;
            else if (!check_assignable(s, arm->body_expr, result_t)) {
                quds_diag_errorf(s->diags, arm->body_expr->span, "E218",
                                 "match arm type '%s' does not match previous arm type '%s'",
                                 quds_type_name(bt), quds_type_name(result_t));
            }
        } else {
            if (!check_block(s, &arm->body_block)) all_ret = false;
        }
        pop_scope(s);
    }

    /* Strict exhaustiveness check (QUDS-098) */
    if (st.kind == TY_SEALED && st.sealed && !has_wildcard) {
        for (size_t v = 0; v < st.sealed->variant_count; v++) {
            if (!covered[v]) {
                quds_diag_errorf(s->diags, match_span, "E260",
                                 "non-exhaustive match on sealed type '%.*s': missing variant '%.*s'",
                                 (int)st.sealed->name.len, st.sealed->name.data,
                                 (int)st.sealed->variants[v].name.len, st.sealed->variants[v].name.data);
            }
        }
    } else if (is_expr && st.kind != TY_SEALED && !has_wildcard) {
        quds_diag_errorf(s->diags, match_span, "E260",
                         "non-exhaustive match expression on '%s' requires a '_' wildcard arm",
                         quds_type_name(st));
    }

    free(covered);
    if (all_ret_out) *all_ret_out = (arm_count > 0 && all_ret);
    return result_t;
}

static bool try_read_asset_file(const char *path, QudsArena *arena, uint8_t **out_data, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz < 0 || sz > 32 * 1024 * 1024L) {
        fclose(fp);
        return false;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return false;
    }
    size_t ulen = (size_t)sz;
    uint8_t *buf = (uint8_t *)quds_arena_alloc(arena, ulen + 1, 1);
    if (!buf) {
        fclose(fp);
        return false;
    }
    if (ulen > 0 && fread(buf, 1, ulen, fp) != ulen) {
        fclose(fp);
        return false;
    }
    buf[ulen] = 0;
    fclose(fp);
    *out_data = buf;
    *out_len = ulen;
    return true;
}

static bool dir_of_path(const char *path, char *out, size_t out_sz) {
    if (!path || !path[0]) return false;
    const char *sep = strrchr(path, '/');
    const char *bsep = strrchr(path, '\\');
    if (bsep && (!sep || bsep > sep)) sep = bsep;
    if (!sep) return false;
    size_t len = (size_t)(sep - path);
    if (len == 0) {
        snprintf(out, out_sz, "/");
        return true;
    }
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, path, len);
    out[len] = '\0';
    return true;
}

/* Asset paths are relative to the package root (the directory holding the nearest quds.toml;
 * for a manifest-less program, the entry file's directory). A leading '/' also means the
 * package root, and paths may not escape it. The previous module-relative / current-directory
 * lookup is kept for one release behind a W262 deprecation warning. */
static bool asset_path_escapes(const char *rel) {
    int depth = 0;
    const char *p = rel;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/' && *p != '\\') p++;
        size_t n = (size_t)(p - seg);
        if (n == 2 && seg[0] == '.' && seg[1] == '.') {
            if (--depth < 0) return true;
        } else if (!(n == 1 && seg[0] == '.')) {
            depth++;
        }
    }
    return false;
}

static bool sema_asset_package_root(Sema *s, char *out, size_t cap) {
    const char *mod_path = NULL;
    const char *entry_path = NULL;
    uint32_t cur_mod = sema_cur_mod(s);
    for (size_t i = 0; i < s->prog->module_count; i++) {
        if (s->prog->modules[i].mod_id == cur_mod) mod_path = s->prog->modules[i].path.data;
        if (s->prog->modules[i].mod_id == 0) entry_path = s->prog->modules[i].path.data;
    }
    if (mod_path && quds_package_root_of(mod_path, out, cap)) return true;
    const char *base = mod_path ? mod_path : entry_path;
    if (entry_path && mod_path && cur_mod != 0) base = mod_path;
    char canon[4096];
    if (base && quds_canonical_path(base, canon, sizeof(canon))) {
        if (dir_of_path(canon, out, cap)) return true;
    }
    return false;
}

static bool sema_load_embed_asset(Sema *s, QudsSpan span, const char *fn_name,
                                  const char *rel_path, size_t rel_len, bool allow_empty,
                                  uint8_t **out_data, size_t *out_len) {
    if (!rel_path || rel_len == 0 || rel_len >= 512) {
        quds_diag_errorf(s->diags, span, "E262", "%s() requires a non-empty asset path string literal", fn_name);
        return false;
    }
    char rel[512];
    memcpy(rel, rel_path, rel_len);
    rel[rel_len] = '\0';

    bool loaded = false;
    char root[4096];
    bool have_root = sema_asset_package_root(s, root, sizeof(root));

    /* 1. Package-root relative (the only non-deprecated form) */
    const char *stripped = rel;
    while (*stripped == '/') stripped++;
    if (have_root && *stripped && !asset_path_escapes(stripped)) {
        char cand[4700];
        snprintf(cand, sizeof(cand), "%s/%s", root, stripped);
        loaded = try_read_asset_file(cand, s->arena, out_data, out_len);
    }

    /* 2. DEPRECATED legacy lookup: absolute paths, module dir (+ parent), entry dir (+ parent), cwd */
    if (!loaded) {
        char found[1040];
        found[0] = '\0';
        bool is_abs = (rel[0] == '/' || rel[0] == '\\' ||
                       (rel_len >= 2 && isalpha((unsigned char)rel[0]) && rel[1] == ':'));
        if (is_abs) {
            if (try_read_asset_file(rel, s->arena, out_data, out_len)) snprintf(found, sizeof(found), "%s", rel);
        } else {
            const char *mod_path = NULL;
            const char *entry_path = NULL;
            uint32_t cur_mod = sema_cur_mod(s);
            for (size_t i = 0; i < s->prog->module_count; i++) {
                if (s->prog->modules[i].mod_id == cur_mod) mod_path = s->prog->modules[i].path.data;
                if (s->prog->modules[i].mod_id == 0) entry_path = s->prog->modules[i].path.data;
            }
            const char *bases[2] = { mod_path, entry_path };
            for (int b = 0; b < 2 && !found[0]; b++) {
                if (!bases[b] || !bases[b][0]) continue;
                char dir1[512], dir2[512], cand[1040];
                if (dir_of_path(bases[b], dir1, sizeof(dir1))) {
                    snprintf(cand, sizeof(cand), "%s/%s", dir1, rel);
                    if (try_read_asset_file(cand, s->arena, out_data, out_len)) {
                        snprintf(found, sizeof(found), "%s", cand);
                    } else if (dir_of_path(dir1, dir2, sizeof(dir2))) {
                        snprintf(cand, sizeof(cand), "%s/%s", dir2, rel);
                        if (try_read_asset_file(cand, s->arena, out_data, out_len)) snprintf(found, sizeof(found), "%s", cand);
                    }
                }
            }
            if (!found[0] && try_read_asset_file(rel, s->arena, out_data, out_len)) {
                snprintf(found, sizeof(found), "%s", rel);
            }
        }
        if (found[0]) {
            loaded = true;
            char canon[4096];
            size_t rl = have_root ? strlen(root) : 0;
            if (have_root && quds_canonical_path(found, canon, sizeof(canon)) &&
                strncmp(canon, root, rl) == 0 && canon[rl] == '/') {
                quds_diag_warnf(s->diags, span, "W262",
                                "%s(\"%s\"): asset paths are now relative to the package root; write \"%s\" instead "
                                "(the old lookup is deprecated and will be removed in the next release)",
                                fn_name, rel, canon + rl + 1);
            } else {
                quds_diag_warnf(s->diags, span, "W262",
                                "%s(\"%s\"): asset is outside the package root; this lookup is deprecated and will be "
                                "removed in the next release (move the file into the package)",
                                fn_name, rel);
            }
        }
    }

    if (!loaded) {
        quds_diag_errorf(s->diags, span, "E262", "%s(): cannot read asset '%s' (paths are relative to the package root)", fn_name, rel);
        return false;
    }
    if (!allow_empty && *out_len == 0) {
        quds_diag_errorf(s->diags, span, "E262", "%s(): asset '%s' cannot be empty (0 bytes)", fn_name, rel);
        return false;
    }
    return true;
}

static void check_list_elem(Sema *s, QudsListElem *le, QudsType *elem_t) {
    if (!le) return;
    switch (le->kind) {
        case LELEM_EXPR: {
            QudsType it = check_expr(s, le->expr, *elem_t);
            if (elem_t->kind == TY_UNKNOWN) *elem_t = it;
            else if (!check_assignable(s, le->expr, *elem_t)) {
                quds_diag_errorf(s->diags, le->expr->span, "E221",
                                 "list element type mismatch: expected '%s', got '%s'",
                                 quds_type_name(*elem_t), quds_type_name(it));
            }
            break;
        }
        case LELEM_IF: {
            QudsType ct = check_expr(s, le->cond, quds_type_primitive(TY_BOOL));
            if (ct.kind != TY_BOOL && ct.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, le->cond->span, "E217", "collection 'if' condition must be 'bool'");
            }
            check_list_elem(s, le->then_elem, elem_t);
            if (le->else_elem) check_list_elem(s, le->else_elem, elem_t);
            break;
        }
        case LELEM_FOR_RANGE: {
            QudsType st_t = check_expr(s, le->start_expr, quds_type_primitive(TY_I64));
            QudsType en_t = check_expr(s, le->end_expr, quds_type_primitive(TY_I64));
            if (st_t.kind != TY_ERROR && !quds_type_is_int(st_t)) {
                quds_diag_errorf(s->diags, le->start_expr->span, "E230", "range start must be integer");
            }
            if (en_t.kind != TY_ERROR && !quds_type_is_int(en_t)) {
                quds_diag_errorf(s->diags, le->end_expr->span, "E230", "range end must be integer");
            }
            if (le->step_expr) {
                QudsType step_t = check_expr(s, le->step_expr, quds_type_primitive(TY_I64));
                if (step_t.kind != TY_ERROR && !quds_type_is_int(step_t)) {
                    quds_diag_errorf(s->diags, le->step_expr->span, "E230", "range step must be integer");
                }
            }
            push_scope(s);
            Symbol *iv = scope_add(s, le->iter_var, quds_type_primitive(TY_I64),
                                   false, false, false, false, false, MEM_STACK, le->span);
            le->iter_sym_id = iv->sym_id;
            le->iter_type = quds_type_primitive(TY_I64);
            check_list_elem(s, le->body_elem, elem_t);
            pop_scope(s);
            break;
        }
        case LELEM_FOR_IN: {
            QudsType it = check_expr(s, le->iterable, quds_type_primitive(TY_UNKNOWN));
            QudsType elem = quds_type_primitive(TY_ERROR);
            if ((it.kind == TY_LIST || it.kind == TY_ARRAY || it.kind == TY_SLICE) && it.elem) elem = *it.elem;
            else if (it.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, le->iterable->span, "E230",
                                 "collection 'for ... in' expects List<T>, [T; N], or Slice<T>");
            }
            push_scope(s);
            Symbol *iv = scope_add(s, le->iter_var, elem, false, false, false, false, false,
                                   quds_type_needs_drop(elem) ? MEM_BORROWED : MEM_STACK, le->span);
            le->iter_sym_id = iv->sym_id;
            le->iter_type = elem;
            check_list_elem(s, le->body_elem, elem_t);
            pop_scope(s);
            break;
        }
    }
}

static QudsType check_expr(Sema *s, QudsExpr *e, QudsType expected_hint) {
    if (!e) return quds_type_primitive(TY_ERROR);

    switch (e->kind) {
        case EXPR_INT:
            if (quds_type_is_int(expected_hint) && try_adapt_literal(e, expected_hint)) return e->type;
            e->type = quds_type_primitive(TY_I64);
            return e->type;
        case EXPR_FLOAT:
            if (quds_type_is_float(expected_hint) && try_adapt_literal(e, expected_hint)) return e->type;
            e->type = quds_type_primitive(TY_F64);
            return e->type;
        case EXPR_BOOL: e->type = quds_type_primitive(TY_BOOL); return e->type;
        case EXPR_STRING: e->type = quds_type_primitive(TY_STRING); return e->type;
        case EXPR_EMBED_BYTES:
            if (e->type.kind == TY_UNKNOWN || e->type.kind == TY_ERROR) {
                e->type = quds_type_array(s->arena, quds_type_primitive(TY_U8), (int64_t)e->as.embed_bytes.len);
                register_mono_array(s, e->type);
            }
            return e->type;
        case EXPR_NULL:
            if (expected_hint.kind == TY_OPTIONAL || expected_hint.kind == TY_WEAK ||
                expected_hint.kind == TY_PTR || expected_hint.kind == TY_CFN) {
                e->type = expected_hint;
                if (expected_hint.kind == TY_OPTIONAL) register_mono_opt(s, expected_hint);
                return e->type;
            }
            quds_diag_errorf(s->diags, e->span, "E219",
                             "cannot infer Optional type for 'null'/'missing'; add a type annotation (e.g. 'int?')");
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        case EXPR_ARENA_NEW: e->type = quds_type_primitive(TY_ARENA); return e->type;
        case EXPR_MATCH:
            e->type = check_match_arms(s, e->as.match_expr.subject, e->as.match_expr.arms,
                                       e->as.match_expr.arm_count, true, expected_hint, e->span, NULL);
            return e->type;
        case EXPR_LAMBDA: {
            check_noalloc_violation(s, e->span, "closure allocation");
            e->as.lambda.lambda_id = ++s->next_lambda_id;
            /* Resolve captured bindings from enclosing scope */
            for (size_t i = 0; i < e->as.lambda.capture_count; i++) {
                QudsCapture *cap = &e->as.lambda.captures[i];
                Symbol *src_sym = scope_find_any(s->scope, cap->name);
                if (!src_sym) {
                    quds_diag_errorf(s->diags, cap->span, "E201",
                                     "cannot capture undefined variable '%.*s'",
                                     (int)cap->name.len, cap->name.data);
                    cap->type = quds_type_primitive(TY_ERROR);
                } else {
                    cap->src_sym_id = src_sym->sym_id;
                    cap->type = src_sym->type;
                }
            }

            QudsType *ptypes = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, e->as.lambda.param_count ? e->as.lambda.param_count : 1);
            e->as.lambda.param_sym_ids = QUDS_ARENA_NEW_ARRAY(s->arena, uint32_t, e->as.lambda.param_count ? e->as.lambda.param_count : 1);
            for (size_t i = 0; i < e->as.lambda.param_count; i++) {
                ptypes[i] = resolve_type_ref(s, &e->as.lambda.params[i].type_ref);
            }
            QudsType ret_hint = quds_type_primitive(TY_UNKNOWN);
            if (e->as.lambda.has_return_type) {
                ret_hint = resolve_type_ref(s, &e->as.lambda.return_type_ref);
            }

            /* Check lambda body in an isolated scope with ONLY captures + lambda params (QUDS-091) */
            Scope *saved_scope = s->scope;
            Scope *global = s->scope;
            while (global->parent) global = global->parent;
            s->scope = global;
            push_scope(s);
            for (size_t i = 0; i < e->as.lambda.capture_count; i++) {
                QudsCapture *cap = &e->as.lambda.captures[i];
                Symbol *cs = scope_add(s, cap->name, cap->type, false, false, false, false, false,
                                       quds_type_needs_drop(cap->type) ? MEM_BORROWED : MEM_STACK, cap->span);
                cap->cap_sym_id = cs->sym_id;
            }
            for (size_t i = 0; i < e->as.lambda.param_count; i++) {
                Symbol *ps = scope_add(s, e->as.lambda.params[i].name, ptypes[i], false, false, false, false, false,
                                       quds_type_needs_drop(ptypes[i]) ? MEM_BORROWED : MEM_STACK, e->as.lambda.params[i].span);
                e->as.lambda.param_sym_ids[i] = ps->sym_id;
            }
            QudsType body_t = check_expr(s, e->as.lambda.body_expr, ret_hint);
            if (e->as.lambda.has_return_type) {
                if (!check_assignable(s, e->as.lambda.body_expr, ret_hint)) {
                    quds_diag_errorf(s->diags, e->as.lambda.body_expr->span, "E232",
                                     "lambda return type mismatch: expected '%s', got '%s'",
                                     quds_type_name(ret_hint), quds_type_name(body_t));
                }
                e->as.lambda.resolved_ret = ret_hint;
            } else {
                e->as.lambda.resolved_ret = body_t;
            }
            pop_scope(s);
            s->scope = saved_scope;

            e->type = quds_type_func(s->arena, ptypes, e->as.lambda.param_count, e->as.lambda.resolved_ret);
            register_mono_func_type(s, e->type);

            if (s->prog->lambda_count >= s->prog->lambda_cap) {
                size_t nc = s->prog->lambda_cap ? s->prog->lambda_cap * 2 : 8;
                QudsExpr **next = QUDS_ARENA_NEW_ARRAY(s->arena, QudsExpr *, nc);
                if (s->prog->lambda_count > 0) memcpy(next, s->prog->lambdas, sizeof(QudsExpr *) * s->prog->lambda_count);
                s->prog->lambdas = next;
                s->prog->lambda_cap = nc;
            }
            s->prog->lambdas[s->prog->lambda_count++] = e;
            return e->type;
        }
        case EXPR_INTERP:
            check_noalloc_violation(s, e->span, "string interpolation");
            for (size_t i = 0; i < e->as.interp.count; i++) {
                QudsType pt = check_expr(s, e->as.interp.parts[i], quds_type_primitive(TY_UNKNOWN));
                if (pt.kind == TY_VOID) {
                    quds_diag_errorf(s->diags, e->as.interp.parts[i]->span, "E234", "cannot interpolate 'void' expression");
                }
            }
            e->type = quds_type_primitive(TY_STRING);
            return e->type;
        case EXPR_LIST_LIT: {
            if (e->as.list_lit.has_control_elems) {
                check_noalloc_violation(s, e->span, "List literal allocation");
                QudsType elem_t = quds_type_primitive(TY_UNKNOWN);
                if (expected_hint.kind == TY_LIST && expected_hint.elem) elem_t = *expected_hint.elem;
                for (size_t i = 0; i < e->as.list_lit.elem_count; i++) {
                    check_list_elem(s, e->as.list_lit.elems[i], &elem_t);
                }
                if (elem_t.kind == TY_UNKNOWN) {
                    quds_diag_errorf(s->diags, e->span, "E219",
                                     "collection literal requires an explicit List<T> type annotation");
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
                e->type = quds_type_list(s->arena, elem_t);
                register_mono_list(s, e->type);
                return e->type;
            }
            if (expected_hint.kind == TY_ARRAY && expected_hint.elem) {
                if ((int64_t)e->as.list_lit.count != expected_hint.array_len) {
                    quds_diag_errorf(s->diags, e->span, "E221",
                                     "fixed-size array literal length mismatch: expected %lld elements, got %zu",
                                     (long long)expected_hint.array_len, e->as.list_lit.count);
                }
                for (size_t i = 0; i < e->as.list_lit.count; i++) {
                    QudsType it = check_expr(s, e->as.list_lit.items[i], *expected_hint.elem);
                    if (!check_assignable(s, e->as.list_lit.items[i], *expected_hint.elem)) {
                        quds_diag_errorf(s->diags, e->as.list_lit.items[i]->span, "E221",
                                         "array element type mismatch: expected '%s', got '%s'",
                                         quds_type_name(*expected_hint.elem), quds_type_name(it));
                    }
                }
                e->type = expected_hint;
                register_mono_array(s, e->type);
                return e->type;
            }
            check_noalloc_violation(s, e->span, "List literal allocation");
            QudsType elem_t = quds_type_primitive(TY_UNKNOWN);
            if (expected_hint.kind == TY_LIST && expected_hint.elem) elem_t = *expected_hint.elem;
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
                    if (elem_t.kind == TY_UNKNOWN) elem_t = it;
                    else if (!check_assignable(s, e->as.list_lit.items[i], elem_t)) {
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
        case EXPR_ARRAY_REPEAT: {
            int64_t len = 0;
            if (!eval_const_int_sema(s, e->as.array_repeat.count_expr, &len, 0) || len <= 0) {
                quds_diag_errorf(s->diags, e->as.array_repeat.count_expr ? e->as.array_repeat.count_expr->span : e->span,
                                 "E200", "array repeat length must be a positive compile-time integer constant");
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->as.array_repeat.resolved_count = len;
            QudsType elem_hint = (expected_hint.kind == TY_ARRAY && expected_hint.elem)
                                     ? *expected_hint.elem
                                     : quds_type_primitive(TY_UNKNOWN);
            QudsType vt = check_expr(s, e->as.array_repeat.value, elem_hint);
            if (elem_hint.kind != TY_UNKNOWN) {
                if (!check_assignable(s, e->as.array_repeat.value, elem_hint)) {
                    quds_diag_errorf(s->diags, e->as.array_repeat.value->span, "E221",
                                     "array repeat element type mismatch: expected '%s', got '%s'",
                                     quds_type_name(elem_hint), quds_type_name(vt));
                }
                vt = elem_hint;
            }
            if (vt.kind == TY_ERROR) {
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->type = quds_type_array(s->arena, vt, len);
            register_mono_array(s, e->type);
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
                    else if (!check_assignable(s, e->as.map_lit.entries[i].key, kt)) {
                        quds_diag_errorf(s->diags, e->as.map_lit.entries[i].key->span, "E221", "map key type mismatch");
                    }
                    if (vt.kind == TY_UNKNOWN) vt = ev;
                    else if (!check_assignable(s, e->as.map_lit.entries[i].value, vt)) {
                        quds_diag_errorf(s->diags, e->as.map_lit.entries[i].value->span, "E221", "map value type mismatch");
                    }
                }
            }
            e->type = quds_type_map(s->arena, kt, vt);
            register_mono_map(s, e->type);
            return e->type;
        }
        case EXPR_OK: {
            QudsType ok_hint = (expected_hint.kind == TY_RESULT && expected_hint.ok) ? *expected_hint.ok : quds_type_primitive(TY_UNKNOWN);
            QudsType vt = check_expr(s, e->as.wrap.value, ok_hint);
            if (expected_hint.kind == TY_RESULT && expected_hint.ok && expected_hint.err) {
                if (!check_assignable(s, e->as.wrap.value, *expected_hint.ok)) {
                    quds_diag_errorf(s->diags, e->span, "E221", "Ok(...) value type '%s' does not match '%s'",
                                     quds_type_name(vt), quds_type_name(*expected_hint.ok));
                }
                e->type = expected_hint;
                register_mono_res(s, e->type);
                return e->type;
            }
            quds_diag_errorf(s->diags, e->span, "E219", "cannot infer Result<T, E> error type for Ok(...)");
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_ERR: {
            QudsType err_hint = (expected_hint.kind == TY_RESULT && expected_hint.err) ? *expected_hint.err : quds_type_primitive(TY_UNKNOWN);
            QudsType vt = check_expr(s, e->as.wrap.value, err_hint);
            if (expected_hint.kind == TY_RESULT && expected_hint.ok && expected_hint.err) {
                if (!check_assignable(s, e->as.wrap.value, *expected_hint.err)) {
                    quds_diag_errorf(s->diags, e->span, "E221", "Error(...) value type '%s' does not match '%s'",
                                     quds_type_name(vt), quds_type_name(*expected_hint.err));
                }
                e->type = expected_hint;
                register_mono_res(s, e->type);
                return e->type;
            }
            quds_diag_errorf(s->diags, e->span, "E219", "cannot infer Result<T, E> ok type for Error(...)");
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
                int fi = find_vclass_field_index(s->cur_func->owner_vclass, e->as.ident.name);
                if (fi >= 0) {
                    e->as.ident.is_field_of_self = true;
                    e->type = s->cur_func->owner_vclass->fields[fi].type_ref.resolved;
                    return e->type;
                }
            }
            if (s->cur_func && s->cur_func->owner_class) {
                int fi = find_class_field_index(s->cur_func->owner_class, e->as.ident.name);
                if (fi >= 0) {
                    e->as.ident.is_class_field_of_self = true;
                    e->type = s->cur_func->owner_class->fields[fi].type_ref.resolved;
                    return e->type;
                }
            }
            /* Check module-scoped top-level constants and static vars */
            QudsConstDecl *cd = find_const_in_mod(s->prog, sema_cur_mod(s), e->as.ident.name);
            if (cd) {
                check_decl_visibility(s, cd->mod_id, cd->is_pub, cd->is_private, cd->name, e->span);
                e->as.ident.sym_id = cd->sym_id;
                e->as.ident.is_top_const = true;
                e->as.ident.resolved_const = cd;
                e->type = cd->resolved_type;
                return e->type;
            }
            /* Check unit sealed variant (e.g. `Point`) */
            int vidx = -1;
            QudsSealedDecl *sd = find_sealed_variant_in_mod(s->prog, sema_cur_mod(s), e->as.ident.name, &vidx);
            if (sd && sd->variants[vidx].field_count == 0) {
                check_decl_visibility(s, sd->mod_id, sd->is_pub, sd->is_private, sd->name, e->span);
                e->as.ident.is_unit_variant = true;
                e->as.ident.unit_sealed = sd;
                e->as.ident.unit_variant_idx = vidx;
                e->type = quds_type_sealed(sd);
                return e->type;
            }
            quds_diag_errorf(s->diags, e->span, "E201",
                             "undefined identifier '%.*s'",
                             (int)e->as.ident.name.len, e->as.ident.name.data);
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_UNARY: {
            if (e->as.unary.op == UNOP_NEG && e->as.unary.operand &&
                (e->as.unary.operand->kind == EXPR_INT || e->as.unary.operand->kind == EXPR_FLOAT)) {
                if (quds_type_is_numeric(expected_hint) && try_adapt_literal(e, expected_hint)) {
                    return e->type;
                }
                QudsType def_t = (e->as.unary.operand->kind == EXPR_INT)
                                     ? quds_type_primitive(TY_I64)
                                     : quds_type_primitive(TY_F64);
                e->as.unary.operand->type = def_t;
                e->type = def_t;
                return e->type;
            }
            QudsType ot = check_expr(s, e->as.unary.operand, expected_hint);
            if (ot.kind == TY_ERROR) { e->type = ot; return ot; }
            QudsFuncDecl *uop = find_unary_op(s, ot, e->as.unary.op);
            if (uop) {
                if (!uop->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc unary operator");
                e->as.unary.resolved_op_fn = uop;
                e->type = uop->resolved_return_type;
                return e->type;
            }
            switch (e->as.unary.op) {
                case UNOP_NEG:
                    if (!quds_type_is_signed_int(ot) && !quds_type_is_float(ot)) {
                        quds_diag_errorf(s->diags, e->span, "E202", "unary '-' cannot be applied to '%s'", quds_type_name(ot));
                        e->type = quds_type_primitive(TY_ERROR);
                    } else e->type = ot;
                    break;
                case UNOP_NOT:
                    if (ot.kind != TY_BOOL) {
                        quds_diag_errorf(s->diags, e->span, "E202", "'not' requires 'bool', got '%s'", quds_type_name(ot));
                        e->type = quds_type_primitive(TY_ERROR);
                    } else e->type = quds_type_primitive(TY_BOOL);
                    break;
                case UNOP_BITNOT: {
                    bool is_flags_enum = (ot.kind == TY_SEALED && ot.sealed && ot.sealed->is_enum && ot.sealed->is_flags);
                    if (!quds_type_is_int(ot) && !is_flags_enum) {
                        quds_diag_errorf(s->diags, e->span, "E202", "'~' requires integer or @flags enum type, got '%s'", quds_type_name(ot));
                        e->type = quds_type_primitive(TY_ERROR);
                    } else e->type = ot;
                    break;
                }
            }
            return e->type;
        }
        case EXPR_BINARY: {
            QudsBinOp op = e->as.binary.op;
            bool is_cmp = (op == BINOP_EQ || op == BINOP_NEQ || op == BINOP_LT ||
                           op == BINOP_LTE || op == BINOP_GT || op == BINOP_GTE ||
                           op == BINOP_AND || op == BINOP_OR);
            QudsType left_hint = (!is_cmp && quds_type_is_numeric(expected_hint))
                                     ? expected_hint
                                     : quds_type_primitive(TY_UNKNOWN);
            QudsType lt = check_expr(s, e->as.binary.left, left_hint);
            QudsFuncDecl *opfn = (lt.kind != TY_ERROR) ? find_binary_op_exact(s, lt, op) : NULL;
            if (!opfn && lt.kind != TY_ERROR && op == BINOP_NEQ) {
                opfn = find_binary_op_exact(s, lt, BINOP_EQ);
            }
            QudsType right_hint = opfn ? opfn->params[0].type_ref.resolved : lt;
            QudsType rt = check_expr(s, e->as.binary.right, right_hint);
            if (lt.kind == TY_ERROR || rt.kind == TY_ERROR) { e->type = quds_type_primitive(TY_ERROR); return e->type; }
            if (opfn) {
                if (!check_assignable(s, e->as.binary.right, opfn->params[0].type_ref.resolved)) {
                    quds_diag_errorf(s->diags, e->as.binary.right->span, "E206",
                                     "operator right-hand operand mismatch: expected '%s', got '%s'",
                                     quds_type_name(opfn->params[0].type_ref.resolved), quds_type_name(rt));
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
                if (!opfn->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc operator");
                e->as.binary.resolved_op_fn = opfn;
                e->type = (op == BINOP_NEQ && opfn->op_bin == BINOP_EQ)
                              ? quds_type_primitive(TY_BOOL)
                              : opfn->resolved_return_type;
                return e->type;
            }
            if (!quds_type_eq(lt, rt)) {
                bool l_lit = is_numeric_literal_expr(e->as.binary.left);
                bool r_lit = is_numeric_literal_expr(e->as.binary.right);
                if (l_lit && !r_lit && check_assignable(s, e->as.binary.left, rt)) {
                    lt = e->as.binary.left->type;
                } else if (check_assignable(s, e->as.binary.right, lt)) {
                    rt = e->as.binary.right->type;
                } else if (check_assignable(s, e->as.binary.left, rt)) {
                    lt = e->as.binary.left->type;
                }
            }
            if (op == BINOP_ADD && lt.kind == TY_STRING && rt.kind == TY_STRING) {
                check_noalloc_violation(s, e->span, "String concatenation");
                e->type = quds_type_primitive(TY_STRING);
                return e->type;
            }
            if (op == BINOP_AND || op == BINOP_OR) {
                if (lt.kind != TY_BOOL || rt.kind != TY_BOOL) {
                    quds_diag_errorf(s->diags, e->span, "E203", "logical operator requires 'bool' operands");
                    e->type = quds_type_primitive(TY_ERROR);
                } else e->type = quds_type_primitive(TY_BOOL);
                return e->type;
            }
            if (op == BINOP_EQ || op == BINOP_NEQ) {
                if (!quds_type_eq(lt, rt)) {
                    quds_diag_errorf(s->diags, e->span, "E204", "cannot compare '%s' with '%s'", quds_type_name(lt), quds_type_name(rt));
                    e->type = quds_type_primitive(TY_ERROR);
                } else e->type = quds_type_primitive(TY_BOOL);
                return e->type;
            }
            if (op == BINOP_LT || op == BINOP_LTE || op == BINOP_GT || op == BINOP_GTE) {
                if (!quds_type_eq(lt, rt) || (!quds_type_is_numeric(lt) && lt.kind != TY_STRING)) {
                    quds_diag_errorf(s->diags, e->span, "E204", "ordering comparison requires matching numeric or String types");
                    e->type = quds_type_primitive(TY_ERROR);
                } else e->type = quds_type_primitive(TY_BOOL);
                return e->type;
            }
            if (op == BINOP_BITAND || op == BINOP_BITOR || op == BINOP_BITXOR) {
                bool is_flags_enum = (lt.kind == TY_SEALED && lt.sealed && lt.sealed->is_enum && lt.sealed->is_flags);
                if (!quds_type_eq(lt, rt) || (!quds_type_is_int(lt) && !is_flags_enum)) {
                    quds_diag_errorf(s->diags, e->span, "E205", "bitwise operator requires matching integer or @flags enum operands");
                    e->type = quds_type_primitive(TY_ERROR);
                } else e->type = lt;
                return e->type;
            }
            if (op == BINOP_SHL || op == BINOP_SHR || op == BINOP_MOD || op == BINOP_IDIV) {
                if (!quds_type_eq(lt, rt) || !quds_type_is_int(lt)) {
                    quds_diag_errorf(s->diags, e->span, "E205", "integer operator requires matching integer operands");
                    e->type = quds_type_primitive(TY_ERROR);
                } else e->type = lt;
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
            if (src_t.kind == TY_ERROR || dst_t.kind == TY_ERROR) { e->type = quds_type_primitive(TY_ERROR); return e->type; }
            /* Check user-defined explicit or implicit cast(source: Src) -> Dst first */
            if (!quds_type_eq(src_t, dst_t)) {
                bool ambig = false;
                QudsFuncDecl *cf = find_user_cast(s, e->as.cast.expr, src_t, dst_t, true, e->span, &ambig);
                if (ambig) {
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
                if (cf) {
                    if (s->cur_func && s->cur_func->is_noalloc && !cf->is_noalloc) {
                        check_noalloc_violation(s, e->span, "non-@noalloc explicit cast");
                    }
                    if (cf->params[0].is_take) {
                        QudsExpr *src_id = e->as.cast.expr;
                        if (src_id->kind == EXPR_MOVE) src_id = src_id->as.move_expr.inner;
                        if (src_id->kind == EXPR_IDENT) {
                            Symbol *sym = scope_find_any(s->scope, src_id->as.ident.name);
                            if (sym && quds_type_needs_drop(sym->type)) {
                                sym->is_moved = true;
                                sym->moved_span = e->span;
                                sym->mem_tier = MEM_MOVED;
                            }
                        }
                    }
                    e->as.cast.resolved_cast_fn = cf;
                    e->type = dst_t;
                    return e->type;
                }
            }
            bool is_ptr_cast = (src_t.kind == TY_PTR || dst_t.kind == TY_PTR || src_t.kind == TY_CFN || dst_t.kind == TY_CFN) &&
                               (((src_t.kind == TY_PTR || src_t.kind == TY_CFN) && (dst_t.kind == TY_PTR || dst_t.kind == TY_CFN)) ||
                                (quds_type_is_int(src_t) && (dst_t.kind == TY_PTR || dst_t.kind == TY_CFN)) ||
                                ((src_t.kind == TY_PTR || src_t.kind == TY_CFN) && quds_type_is_int(dst_t)));
            if (is_ptr_cast) {
                if (s->unsafe_depth == 0) {
                    quds_diag_errorf(s->diags, e->span, "E261",
                                     "pointer conversion '%s' to '%s' requires an 'unsafe:' block",
                                     quds_type_name(src_t), quds_type_name(dst_t));
                }
                e->type = dst_t;
                return e->type;
            }
            bool is_enum_to_int = (src_t.kind == TY_SEALED && src_t.sealed && src_t.sealed->is_enum && quds_type_is_int(dst_t));
            bool is_int_to_enum = (quds_type_is_int(src_t) && dst_t.kind == TY_SEALED && dst_t.sealed && dst_t.sealed->is_enum);
            bool ok = quds_type_eq(src_t, dst_t) ||
                      is_enum_to_int ||
                      is_int_to_enum ||
                      (quds_type_is_numeric(src_t) && quds_type_is_numeric(dst_t)) ||
                      (src_t.kind == TY_BOOL && quds_type_is_int(dst_t)) ||
                      (dst_t.kind == TY_STRING && (quds_type_is_numeric(src_t) || src_t.kind == TY_BOOL));
            if (!ok) {
                quds_diag_errorf(s->diags, e->span, "E207", "cannot convert '%s' to '%s'",
                                 quds_type_name(src_t), quds_type_name(dst_t));
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->type = dst_t;
            return e->type;
        }
        case EXPR_INDEX: {
            QudsType obj_t = check_expr(s, e->as.index_expr.object, quds_type_primitive(TY_UNKNOWN));
            if ((obj_t.kind == TY_LIST || obj_t.kind == TY_ARRAY || obj_t.kind == TY_SLICE) && obj_t.elem) {
                QudsType it = check_expr(s, e->as.index_expr.index, quds_type_primitive(TY_I64));
                if (it.kind != TY_ERROR && !quds_type_is_int(it)) {
                    quds_diag_errorf(s->diags, e->as.index_expr.index->span, "E230",
                                     obj_t.kind == TY_ARRAY ? "Array index must be integer"
                                     : (obj_t.kind == TY_SLICE ? "Slice index must be integer" : "List index must be integer"));
                }
                e->type = *obj_t.elem;
                return e->type;
            }
            if (obj_t.kind == TY_MAP && obj_t.key && obj_t.val) {
                QudsType kt = check_expr(s, e->as.index_expr.index, *obj_t.key);
                if (!check_assignable(s, e->as.index_expr.index, *obj_t.key)) {
                    quds_diag_errorf(s->diags, e->as.index_expr.index->span, "E221",
                                     "Map key type mismatch: expected '%s', got '%s'",
                                     quds_type_name(*obj_t.key), quds_type_name(kt));
                }
                e->type = quds_type_optional(s->arena, *obj_t.val);
                register_mono_opt(s, e->type);
                return e->type;
            }
            if (obj_t.kind != TY_ERROR) {
                QudsFuncDecl *idx_op = find_index_op(s, obj_t);
                if (idx_op) {
                    QudsType pt = idx_op->params[0].type_ref.resolved;
                    QudsType it = check_expr(s, e->as.index_expr.index, pt);
                    if (!check_assignable(s, e->as.index_expr.index, pt)) {
                        quds_diag_errorf(s->diags, e->as.index_expr.index->span, "E221",
                                         "operator [] index type mismatch: expected '%s', got '%s'",
                                         quds_type_name(pt), quds_type_name(it));
                    }
                    if (!idx_op->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc operator []");
                    e->as.index_expr.resolved_op_fn = idx_op;
                    e->type = idx_op->resolved_return_type;
                    return e->type;
                }
            }
            quds_diag_errorf(s->diags, e->span, "E208", "type '%s' does not support indexing", quds_type_name(obj_t));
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
            if (!check_assignable(s, e->as.coalesce.right, *lt.elem)) {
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
                if (it.kind != TY_ERROR) quds_diag_errorf(s->diags, e->span, "E252", "'?' propagation requires Result<T, E>");
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->as.try_prop.err_type = *it.err;
            if (s->try_catch_err_slot != NULL) {
                e->as.try_prop.inside_try_catch = true;
                if (s->try_catch_err_slot->kind == TY_UNKNOWN) *s->try_catch_err_slot = *it.err;
                else if (!quds_type_eq(*s->try_catch_err_slot, *it.err)) {
                    quds_diag_errorf(s->diags, e->span, "E252", "incompatible error types inside 'try:' block");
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
                if (it.kind != TY_ERROR) quds_diag_errorf(s->diags, e->as.try_else.inner->span, "E252", "'try ... else' requires Result<T, E>");
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            QudsType ft = check_expr(s, e->as.try_else.fallback, *it.ok);
            if (!check_assignable(s, e->as.try_else.fallback, *it.ok)) {
                quds_diag_errorf(s->diags, e->as.try_else.fallback->span, "E218",
                                 "'try ... else' fallback type '%s' does not match '%s'", quds_type_name(ft), quds_type_name(*it.ok));
            }
            e->type = *it.ok;
            return e->type;
        }
        case EXPR_FIELD: {
            /* Compile-time reflection inside an unrolled `for f in fields_of<T>()` body */
            if (e->as.field.reflect_var.len > 0) {
                const ReflectBinding *rb = ctfe_find_reflect(s, e->as.field.reflect_var);
                if (!rb) {
                    quds_diag_errorf(s->diags, e->span, "E282",
                                     "'.(%.*s)' requires '%.*s' to be a compile-time field from 'for %.*s in fields_of<T>()'",
                                     (int)e->as.field.reflect_var.len, e->as.field.reflect_var.data,
                                     (int)e->as.field.reflect_var.len, e->as.field.reflect_var.data,
                                     (int)e->as.field.reflect_var.len, e->as.field.reflect_var.data);
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
                e->as.field.field_name = rb->field->name;
                e->as.field.reflect_var = quds_sv_from_parts("", 0);
            } else if (e->as.field.object->kind == EXPR_IDENT &&
                       !scope_find_any(s->scope, e->as.field.object->as.ident.name) &&
                       ctfe_find_reflect(s, e->as.field.object->as.ident.name)) {
                const ReflectBinding *rb = ctfe_find_reflect(s, e->as.field.object->as.ident.name);
                Ctfe cx;
                CtfeVal cv;
                ctfe_init(&cx, s, e->span);
                bool ok = reflect_prop_value(&cx, rb, e->as.field.field_name, e->span, &cv);
                ctfe_free(&cx);
                if (!ok) {
                    quds_diag_errorf(s->diags, cx.err_span, "E282", "%s", cx.err);
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
                QudsType lt = quds_type_primitive(cv.k == CV_STR ? TY_STRING : (cv.k == CV_BOOL ? TY_BOOL : TY_I64));
                char merr[128];
                QudsExpr *lit = ctfe_materialize(s, &cv, lt, e->span, merr, sizeof(merr));
                if (lit) *e = *lit;
                return e->type;
            }
            /* Module-qualified enum variant: `mod.EnumName.variant` */
            if (e->as.field.object->kind == EXPR_FIELD &&
                e->as.field.object->as.field.object->kind == EXPR_IDENT &&
                !scope_find_any(s->scope, e->as.field.object->as.field.object->as.ident.name)) {
                uint32_t target_mod = 0;
                if (find_mod_alias(s->prog, sema_cur_mod(s),
                                   e->as.field.object->as.field.object->as.ident.name, &target_mod)) {
                    QudsSealedDecl *sd = find_sealed_in_mod(s->prog, target_mod,
                                                            e->as.field.object->as.field.field_name);
                    if (sd) {
                        check_decl_visibility(s, sd->mod_id, sd->is_pub, sd->is_private, sd->name, e->span);
                        QudsStrView vn = e->as.field.field_name;
                        for (size_t v = 0; v < sd->variant_count; v++) {
                            if (quds_sv_eq(sd->variants[v].name, vn)) {
                                if (sd->variants[v].field_count != 0) {
                                    quds_diag_errorf(s->diags, e->span, "E208",
                                                     "variant '%.*s.%.*s' requires payload arguments",
                                                     (int)sd->name.len, sd->name.data, (int)vn.len, vn.data);
                                }
                                e->as.field.resolved_enum = sd;
                                e->as.field.resolved_enum_idx = (int)v;
                                e->type = quds_type_sealed(sd);
                                return e->type;
                            }
                        }
                        quds_diag_errorf(s->diags, e->span, "E208",
                                         "enum/sealed type '%.*s' has no variant '%.*s'",
                                         (int)sd->name.len, sd->name.data, (int)vn.len, vn.data);
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                }
            }
            if (e->as.field.object->kind == EXPR_IDENT && !scope_find_any(s->scope, e->as.field.object->as.ident.name)) {
                uint32_t target_mod = 0;
                if (find_mod_alias(s->prog, sema_cur_mod(s), e->as.field.object->as.ident.name, &target_mod)) {
                    QudsStrView fn = e->as.field.field_name;
                    QudsConstDecl *cd = find_const_in_mod(s->prog, target_mod, fn);
                    if (cd) {
                        check_decl_visibility(s, cd->mod_id, cd->is_pub, cd->is_private, cd->name, e->span);
                        e->as.field.resolved_const = cd;
                        e->type = cd->resolved_type;
                        return e->type;
                    }
                    quds_diag_errorf(s->diags, e->span, "E208",
                                     "module '%.*s' has no constant or static var '%.*s'",
                                     (int)e->as.field.object->as.ident.name.len, e->as.field.object->as.ident.name.data,
                                     (int)fn.len, fn.data);
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
                /* Qualified enum / sealed unit variant: `Direction.north` */
                QudsSealedDecl *sd = find_sealed_in_mod(s->prog, sema_cur_mod(s), e->as.field.object->as.ident.name);
                if (!sd) sd = find_sealed(s->prog, e->as.field.object->as.ident.name);
                if (sd) {
                    check_decl_visibility(s, sd->mod_id, sd->is_pub, sd->is_private, sd->name, e->span);
                    QudsStrView vn = e->as.field.field_name;
                    for (size_t v = 0; v < sd->variant_count; v++) {
                        if (quds_sv_eq(sd->variants[v].name, vn)) {
                            if (sd->variants[v].field_count != 0) {
                                quds_diag_errorf(s->diags, e->span, "E208",
                                                 "variant '%.*s.%.*s' requires payload arguments",
                                                 (int)sd->name.len, sd->name.data, (int)vn.len, vn.data);
                            }
                            e->as.field.resolved_enum = sd;
                            e->as.field.resolved_enum_idx = (int)v;
                            e->type = quds_type_sealed(sd);
                            return e->type;
                        }
                    }
                    if (sd->is_enum && quds_sv_eq_cstr(vn, "count")) {
                        e->as.field.builtin_prop = BP_ENUM_COUNT;
                        e->as.field.resolved_enum_idx = (int)sd->variant_count;
                        e->type = quds_type_primitive(TY_I64);
                        return e->type;
                    }
                    if (sd->is_enum && quds_sv_eq_cstr(vn, "values") && sd->variant_count > 0) {
                        QudsType at = quds_type_array(s->arena, quds_type_sealed(sd), (int64_t)sd->variant_count);
                        register_mono_array(s, at);
                        e->as.field.builtin_prop = BP_ENUM_VALUES;
                        e->type = at;
                        return e->type;
                    }
                    quds_diag_errorf(s->diags, e->span, "E208",
                                     "enum/sealed type '%.*s' has no variant '%.*s'",
                                     (int)sd->name.len, sd->name.data, (int)vn.len, vn.data);
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
            }
            QudsType obj_t = check_expr(s, e->as.field.object, quds_type_primitive(TY_UNKNOWN));
            if (obj_t.kind == TY_ERROR) { e->type = obj_t; return obj_t; }
            QudsStrView fn = e->as.field.field_name;
            if (obj_t.kind == TY_STRING) {
                if (quds_sv_eq_cstr(fn, "byteLength")) { e->as.field.builtin_prop = BP_STR_BYTE_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
                if (quds_sv_eq_cstr(fn, "charLength")) { e->as.field.builtin_prop = BP_STR_CHAR_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
                if (quds_sv_eq_cstr(fn, "graphemeLength")) { e->as.field.builtin_prop = BP_STR_GRAPHEME_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
                if (quds_sv_eq_cstr(fn, "isSso")) { e->as.field.builtin_prop = BP_STR_IS_SSO; e->type = quds_type_primitive(TY_BOOL); return e->type; }
                if (quds_sv_eq_cstr(fn, "isEmpty")) { e->as.field.builtin_prop = BP_STR_IS_EMPTY; e->type = quds_type_primitive(TY_BOOL); return e->type; }
            } else if (obj_t.kind == TY_ARRAY) {
                if (quds_sv_eq_cstr(fn, "length") || quds_sv_eq_cstr(fn, "len")) { e->as.field.builtin_prop = BP_ARR_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
            } else if (obj_t.kind == TY_SLICE) {
                if (quds_sv_eq_cstr(fn, "length") || quds_sv_eq_cstr(fn, "len")) { e->as.field.builtin_prop = BP_SLICE_LEN; e->type = quds_type_primitive(TY_I64); return e->type; }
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
            } else if (obj_t.kind == TY_SEALED && obj_t.sealed && obj_t.sealed->is_enum) {
                if (quds_sv_eq_cstr(fn, "name")) { e->as.field.builtin_prop = BP_ENUM_NAME; e->type = quds_type_primitive(TY_STRING); return e->type; }
                if (quds_sv_eq_cstr(fn, "index")) { e->as.field.builtin_prop = BP_ENUM_INDEX; e->type = quds_type_primitive(TY_I64); return e->type; }
            } else if (obj_t.kind == TY_VALUE_CLASS) {
                int idx = find_vclass_field_index(obj_t.vclass, fn);
                if (idx >= 0) {
                    if (obj_t.vclass->is_union && s->unsafe_depth == 0) {
                        quds_diag_errorf(s->diags, e->span, "E261",
                                         "accessing field '%.*s' of untagged union '%.*s' requires an 'unsafe:' block",
                                         (int)fn.len, fn.data,
                                         (int)obj_t.vclass->name.len, obj_t.vclass->name.data);
                    }
                    e->as.field.field_index = idx;
                    e->type = obj_t.vclass->fields[idx].type_ref.resolved;
                    return e->type;
                }
            } else if (obj_t.kind == TY_CLASS) {
                int idx = find_class_field_index(obj_t.cls, fn);
                if (idx >= 0) {
                    e->as.field.field_index = idx;
                    e->as.field.is_class_field = true;
                    e->type = obj_t.cls->fields[idx].type_ref.resolved;
                    return e->type;
                }
            }
            /* User-defined property getter/setter on value class, class, or extend */
            QudsFuncDecl *pg = find_prop_getter(s, obj_t, fn);
            QudsFuncDecl *ps = find_prop_setter(s, obj_t, fn);
            if (pg || ps) {
                if (pg && !pg->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc property getter");
                e->as.field.resolved_prop_getter = pg;
                e->as.field.resolved_prop_setter = ps;
                e->type = pg ? pg->resolved_return_type : ps->params[0].type_ref.resolved;
                return e->type;
            }
            quds_diag_errorf(s->diags, e->span, "E208",
                             "type '%s' has no field '%.*s'", quds_type_name(obj_t), (int)fn.len, fn.data);
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_CALL: {
            QudsExpr *callee = e->as.call.callee;
            if (callee->kind == EXPR_FIELD) {
                QudsExpr *recv = callee->as.field.object;
                QudsStrView mname = callee->as.field.field_name;
                /* Module-qualified static method / factory init: `mod.Type.method(...)` */
                if (recv->kind == EXPR_FIELD &&
                    recv->as.field.object->kind == EXPR_IDENT &&
                    !scope_find_any(s->scope, recv->as.field.object->as.ident.name)) {
                    uint32_t target_mod = 0;
                    if (find_mod_alias(s->prog, sema_cur_mod(s), recv->as.field.object->as.ident.name, &target_mod)) {
                        QudsStrView tname = recv->as.field.field_name;
                        QudsValueClassDecl *vc = find_vclass_in_mod(s->prog, target_mod, tname);
                        QudsClassDecl *cls = vc ? NULL : find_class_in_mod(s->prog, target_mod, tname);
                        if (!vc && !cls) {
                            QudsTypeAliasDecl *ta = find_type_alias_in_mod(s->prog, target_mod, tname);
                            if (ta) {
                                QudsType tt = resolve_type_ref(s, &ta->target);
                                if (tt.kind == TY_VALUE_CLASS) vc = tt.vclass;
                                else if (tt.kind == TY_CLASS) cls = tt.cls;
                            }
                        }
                        if (vc) {
                            check_decl_visibility(s, vc->mod_id, vc->is_pub, vc->is_private, vc->name, e->span);
                            QudsFuncDecl *sm = find_vclass_static(vc, mname);
                            if (sm) {
                                if (!sm->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc static method");
                                e->as.call.resolved_func = sm;
                                check_call_args_against_params(s, e, sm->name.data, sm->params, sm->param_count, NULL, 0);
                                e->type = sm->resolved_return_type;
                                return e->type;
                            }
                        } else if (cls) {
                            check_decl_visibility(s, cls->mod_id, cls->is_pub, cls->is_private, cls->name, e->span);
                            QudsFuncDecl *sm = find_class_static(cls, mname);
                            if (sm) {
                                if (!sm->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc static method");
                                e->as.call.resolved_func = sm;
                                check_call_args_against_params(s, e, sm->name.data, sm->params, sm->param_count, NULL, 0);
                                e->type = sm->resolved_return_type;
                                return e->type;
                            }
                        }
                    }
                }
                /* Qualified module call: `alias.func(...)` / `alias.Type(...)` OR static call `Type.method(...)` */
                if (recv->kind == EXPR_IDENT && !scope_find_any(s->scope, recv->as.ident.name)) {
                    uint32_t target_mod = 0;
                    if (find_mod_alias(s->prog, sema_cur_mod(s), recv->as.ident.name, &target_mod)) {
                        QudsFuncDecl *fn = find_top_func_in_mod(s->prog, target_mod, mname);
                        if (fn) {
                            check_decl_visibility(s, fn->mod_id, fn->is_pub, fn->is_private, fn->name, e->span);
                            if (fn->is_extern && s->unsafe_depth == 0) {
                                quds_diag_errorf(s->diags, e->span, "E261",
                                                 "call to extern \"C\" function '%.*s' requires an 'unsafe:' block",
                                                 (int)fn->name.len, fn->name.data);
                            }
                            if (fn->type_param_count > 0) {
                                QudsType *targs = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, fn->type_param_count);
                                if (e->as.call.type_arg_count > 0) {
                                    for (size_t i = 0; i < e->as.call.type_arg_count && i < fn->type_param_count; i++) {
                                        targs[i] = resolve_type_ref(s, &e->as.call.type_args[i]);
                                    }
                                    fn = instantiate_func(s, fn, targs, e->as.call.type_arg_count, e->span);
                                } else {
                                    for (size_t i = 0; i < fn->type_param_count; i++) targs[i] = quds_type_primitive(TY_UNKNOWN);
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
                                if (!fn) { e->type = quds_type_primitive(TY_ERROR); return e->type; }
                            }
                            if (!fn->is_noalloc && !fn->is_extern) check_noalloc_violation(s, e->span, "calling non-@noalloc function");
                            e->as.call.resolved_func = fn;
                            check_call_args_against_params(s, e, fn->name.data, fn->params, fn->param_count, NULL, 0);
                            e->type = fn->is_async ? quds_type_future(s->arena, fn->resolved_return_type)
                                                   : fn->resolved_return_type;
                            return e->type;
                        }
                        QudsValueClassDecl *vc = find_vclass_in_mod(s->prog, target_mod, mname);
                        if (vc) {
                            check_decl_visibility(s, vc->mod_id, vc->is_pub, vc->is_private, vc->name, e->span);
                            e->as.call.resolved_ctor = vc;
                            check_call_args_against_params(s, e, vc->name.data, NULL, 0, vc->fields, vc->field_count);
                            e->type = quds_type_vclass(vc);
                            return e->type;
                        }
                        QudsClassDecl *cls = find_class_in_mod(s->prog, target_mod, mname);
                        if (cls) {
                            check_decl_visibility(s, cls->mod_id, cls->is_pub, cls->is_private, cls->name, e->span);
                            check_noalloc_violation(s, e->span, "heap class allocation");
                            cls = specialize_class(s, cls, e->as.call.type_args, e->as.call.type_arg_count, e->span);
                            if (!cls) return e->type = quds_type_primitive(TY_ERROR);
                            e->as.call.resolved_class_ctor = cls;
                            check_call_args_against_params(s, e, cls->name.data, NULL, 0, cls->fields, cls->field_count);
                            e->type = quds_type_class(cls);
                            return e->type;
                        }
                        int vidx = -1;
                        QudsSealedDecl *sd = find_sealed_variant_in_mod(s->prog, target_mod, mname, &vidx);
                        if (sd) {
                            check_decl_visibility(s, sd->mod_id, sd->is_pub, sd->is_private, sd->name, e->span);
                            e->as.call.resolved_sealed = sd;
                            e->as.call.resolved_variant_idx = vidx;
                            check_call_args_against_params(s, e, sd->variants[vidx].name.data, NULL, 0,
                                                           sd->variants[vidx].fields, sd->variants[vidx].field_count);
                            e->type = quds_type_sealed(sd);
                            return e->type;
                        }
                        QudsConstDecl *cd = find_const_in_mod(s->prog, target_mod, mname);
                        if (cd && cd->resolved_type.kind == TY_CFN && cd->resolved_type.fn_type) {
                            check_decl_visibility(s, cd->mod_id, cd->is_pub, cd->is_private, cd->name, e->span);
                            if (s->unsafe_depth == 0) {
                                quds_diag_errorf(s->diags, e->span, "E261",
                                                 "calling raw C function pointer '%.*s' requires an 'unsafe:' block",
                                                 (int)cd->name.len, cd->name.data);
                            }
                            callee->as.field.resolved_const = cd;
                            callee->type = cd->resolved_type;
                            QudsFuncType *ft = cd->resolved_type.fn_type;
                            if (e->as.call.arg_count != ft->param_count) {
                                quds_diag_errorf(s->diags, e->span, "E212",
                                                 "CFn '%.*s' expects %zu arguments, got %zu",
                                                 (int)cd->name.len, cd->name.data, ft->param_count, e->as.call.arg_count);
                            } else {
                                for (size_t i = 0; i < e->as.call.arg_count; i++) {
                                    check_expr(s, e->as.call.args[i].value, ft->param_types[i]);
                                    if (!check_assignable(s, e->as.call.args[i].value, ft->param_types[i])) {
                                        quds_diag_errorf(s->diags, e->as.call.args[i].span, "E214",
                                                         "function pointer argument type mismatch");
                                    }
                                }
                            }
                            e->as.call.is_cfn_call = true;
                            e->type = *ft->ret_type;
                            return e->type;
                        }
                        quds_diag_errorf(s->diags, e->span, "E209",
                                         "module '%.*s' has no function or type '%.*s'",
                                         (int)recv->as.ident.name.len, recv->as.ident.name.data,
                                         (int)mname.len, mname.data);
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    /* Unqualified static method / factory init: `TypeName.method(...)` */
                    QudsValueClassDecl *vc = find_vclass_in_mod(s->prog, sema_cur_mod(s), recv->as.ident.name);
                    if (!vc) vc = find_vclass(s->prog, recv->as.ident.name);
                    QudsClassDecl *cls = vc ? NULL : find_class_in_mod(s->prog, sema_cur_mod(s), recv->as.ident.name);
                    if (!vc && !cls) cls = find_class(s->prog, recv->as.ident.name);
                    if (!vc && !cls) {
                        QudsTypeAliasDecl *ta = find_type_alias(s->prog, recv->as.ident.name);
                        if (ta) {
                            QudsType tt = resolve_type_ref(s, &ta->target);
                            if (tt.kind == TY_VALUE_CLASS) vc = tt.vclass;
                            else if (tt.kind == TY_CLASS) cls = tt.cls;
                        }
                    }
                    if (vc) {
                        check_decl_visibility(s, vc->mod_id, vc->is_pub, vc->is_private, vc->name, e->span);
                        QudsFuncDecl *sm = find_vclass_static(vc, mname);
                        if (sm) {
                            if (!sm->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc static method");
                            e->as.call.resolved_func = sm;
                            check_call_args_against_params(s, e, sm->name.data, sm->params, sm->param_count, NULL, 0);
                            e->type = sm->resolved_return_type;
                            return e->type;
                        }
                        quds_diag_errorf(s->diags, e->span, "E209",
                                         "type '%.*s' has no static method '%.*s'",
                                         (int)vc->name.len, vc->name.data, (int)mname.len, mname.data);
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    if (cls) {
                        check_decl_visibility(s, cls->mod_id, cls->is_pub, cls->is_private, cls->name, e->span);
                        QudsFuncDecl *sm = find_class_static(cls, mname);
                        if (sm) {
                            if (!sm->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc static method");
                            e->as.call.resolved_func = sm;
                            check_call_args_against_params(s, e, sm->name.data, sm->params, sm->param_count, NULL, 0);
                            e->type = sm->resolved_return_type;
                            return e->type;
                        }
                        quds_diag_errorf(s->diags, e->span, "E209",
                                         "class '%.*s' has no static method '%.*s'",
                                         (int)cls->name.len, cls->name.data, (int)mname.len, mname.data);
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    /* Sealed variant with payload qualified as `Shape.Circle(r)` */
                    QudsSealedDecl *sd = find_sealed_in_mod(s->prog, sema_cur_mod(s), recv->as.ident.name);
                    if (!sd) sd = find_sealed(s->prog, recv->as.ident.name);
                    if (sd) {
                        check_decl_visibility(s, sd->mod_id, sd->is_pub, sd->is_private, sd->name, e->span);
                        for (size_t v = 0; v < sd->variant_count; v++) {
                            if (quds_sv_eq(sd->variants[v].name, mname)) {
                                e->as.call.resolved_sealed = sd;
                                e->as.call.resolved_variant_idx = (int)v;
                                check_call_args_against_params(s, e, sd->variants[v].name.data, NULL, 0,
                                                               sd->variants[v].fields, sd->variants[v].field_count);
                                e->type = quds_type_sealed(sd);
                                return e->type;
                            }
                        }
                        if (sd->is_enum && e->as.call.arg_count == 1 &&
                            (quds_sv_eq_cstr(mname, "from_index") || quds_sv_eq_cstr(mname, "from_name"))) {
                            bool by_name = quds_sv_eq_cstr(mname, "from_name");
                            QudsType at = check_expr(s, e->as.call.args[0].value,
                                                     by_name ? quds_type_primitive(TY_STRING) : quds_type_primitive(TY_I64));
                            if (at.kind != TY_ERROR && (by_name ? at.kind != TY_STRING : !quds_type_is_int(at))) {
                                quds_diag_errorf(s->diags, e->as.call.args[0].value->span, "E221",
                                                 "'%.*s.%.*s' expects %s argument, got '%s'",
                                                 (int)sd->name.len, sd->name.data, (int)mname.len, mname.data,
                                                 by_name ? "a String" : "an integer", quds_type_name(at));
                            }
                            QudsType ot = quds_type_optional(s->arena, quds_type_sealed(sd));
                            register_mono_opt(s, ot);
                            e->as.call.builtin_method = by_name ? BM_ENUM_FROM_NAME : BM_ENUM_FROM_INDEX;
                            e->type = ot;
                            return e->type;
                        }
                    }
                }
                QudsType recv_t = check_expr(s, recv, quds_type_primitive(TY_UNKNOWN));
                if (recv_t.kind == TY_ERROR) { e->type = recv_t; return recv_t; }
                e->as.call.is_method_call = true;
                e->as.call.method_receiver = recv;

                if (recv_t.kind == TY_SEALED && recv_t.sealed && recv_t.sealed->is_enum && recv_t.sealed->is_flags) {
                    if ((quds_sv_eq_cstr(mname, "has") || quds_sv_eq_cstr(mname, "has_flag") || quds_sv_eq_cstr(mname, "has_any")) &&
                        e->as.call.arg_count == 1) {
                        QudsType at = check_expr(s, e->as.call.args[0].value, recv_t);
                        if (at.kind != TY_ERROR && !quds_type_eq(at, recv_t)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].value->span, "E221",
                                             "'%.*s.%.*s' expects '%s', got '%s'",
                                             (int)recv_t.sealed->name.len, recv_t.sealed->name.data,
                                             (int)mname.len, mname.data,
                                             quds_type_name(recv_t), quds_type_name(at));
                        }
                        e->as.call.builtin_method = quds_sv_eq_cstr(mname, "has_any") ? BM_ENUM_HAS_ANY : BM_ENUM_HAS;
                        e->type = quds_type_primitive(TY_BOOL);
                        return e->type;
                    }
                }

                if (recv_t.kind == TY_STRING) {
                    if (quds_sv_eq_cstr(mname, "contains") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        e->as.call.builtin_method = BM_STR_CONTAINS; e->type = quds_type_primitive(TY_BOOL); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "startsWith") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        e->as.call.builtin_method = BM_STR_STARTS_WITH; e->type = quds_type_primitive(TY_BOOL); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "endsWith") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        e->as.call.builtin_method = BM_STR_ENDS_WITH; e->type = quds_type_primitive(TY_BOOL); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "slice") && e->as.call.arg_count == 2) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        check_expr(s, e->as.call.args[1].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_STR_SLICE; e->type = quds_type_primitive(TY_STRING); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "charSlice") && e->as.call.arg_count == 2) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        check_expr(s, e->as.call.args[1].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_STR_CHAR_SLICE; e->type = quds_type_primitive(TY_STRING); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "byteAt") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_STR_BYTE_AT; e->type = quds_type_primitive(TY_I64); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "codepointAt") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_STR_CODEPOINT_AT; e->type = quds_type_primitive(TY_I64); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "indexOf") && (e->as.call.arg_count == 1 || e->as.call.arg_count == 2)) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        if (e->as.call.arg_count == 2) check_expr(s, e->as.call.args[1].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_STR_INDEX_OF; e->type = quds_type_primitive(TY_I64); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "lastIndexOf") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        e->as.call.builtin_method = BM_STR_LAST_INDEX_OF; e->type = quds_type_primitive(TY_I64); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "replace") && e->as.call.arg_count == 2) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        check_expr(s, e->as.call.args[1].value, quds_type_primitive(TY_STRING));
                        e->as.call.builtin_method = BM_STR_REPLACE; e->type = quds_type_primitive(TY_STRING); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "trim") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_STR_TRIM; e->type = quds_type_primitive(TY_STRING); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "trimStart") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_STR_TRIM_START; e->type = quds_type_primitive(TY_STRING); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "trimEnd") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_STR_TRIM_END; e->type = quds_type_primitive(TY_STRING); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "repeat") && e->as.call.arg_count == 1) {
                        check_noalloc_violation(s, e->span, "String.repeat allocation");
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_STR_REPEAT; e->type = quds_type_primitive(TY_STRING); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "toLower") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_STR_TO_LOWER; e->type = quds_type_primitive(TY_STRING); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "toUpper") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_STR_TO_UPPER; e->type = quds_type_primitive(TY_STRING); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "toInt") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_STR_TO_INT;
                        e->type = quds_type_optional(s->arena, quds_type_primitive(TY_I64));
                        register_mono_opt(s, e->type);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "toFloat") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_STR_TO_FLOAT;
                        e->type = quds_type_optional(s->arena, quds_type_primitive(TY_F64));
                        register_mono_opt(s, e->type);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "split") && e->as.call.arg_count == 1) {
                        check_noalloc_violation(s, e->span, "String.split allocation");
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        e->as.call.builtin_method = BM_STR_SPLIT;
                        e->type = quds_type_list(s->arena, quds_type_primitive(TY_STRING));
                        register_mono_list(s, e->type);
                        return e->type;
                    }
                    if ((quds_sv_eq_cstr(mname, "asCStr") || quds_sv_eq_cstr(mname, "as_cstr")) && e->as.call.arg_count == 0) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "String.asCStr() requires an 'unsafe:' block");
                        }
                        if (recv->kind != EXPR_STRING && recv->kind != EXPR_IDENT &&
                            recv->kind != EXPR_FIELD && recv->kind != EXPR_INDEX) {
                            quds_diag_errorf(s->diags, recv->span, "E261",
                                             "String.asCStr() requires a string literal or addressable String variable");
                        }
                        e->as.call.builtin_method = BM_STR_AS_CSTR;
                        e->type = quds_type_ptr(s->arena, quds_type_primitive(TY_U8));
                        return e->type;
                    }
                    if ((quds_sv_eq_cstr(mname, "toUtf16") || quds_sv_eq_cstr(mname, "to_utf16")) && e->as.call.arg_count == 0) {
                        check_noalloc_violation(s, e->span, "String.toUtf16 allocation");
                        e->as.call.builtin_method = BM_STR_TO_UTF16;
                        e->type = quds_type_list(s->arena, quds_type_primitive(TY_U16));
                        register_mono_list(s, e->type);
                        return e->type;
                    }
                } else if (recv_t.kind == TY_MUTEX) {
                    if (quds_sv_eq_cstr(mname, "get") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_MUTEX_GET; e->type = quds_type_primitive(TY_I64); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "set") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_MUTEX_SET; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "add") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_MUTEX_ADD; e->type = quds_type_primitive(TY_I64); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "lock") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_MUTEX_LOCK; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "unlock") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_MUTEX_UNLOCK; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                } else if (recv_t.kind == TY_CHANNEL) {
                    QudsType elem_t = recv_t.elem ? *recv_t.elem : quds_type_primitive(TY_I64);
                    if (quds_sv_eq_cstr(mname, "send") && e->as.call.arg_count == 1) {
                        QudsType at = check_expr(s, e->as.call.args[0].value, elem_t);
                        if (!check_assignable(s, e->as.call.args[0].value, elem_t)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214",
                                             "Channel.send expects '%s', got '%s'", quds_type_name(elem_t), quds_type_name(at));
                        }
                        e->as.call.builtin_method = BM_CHAN_SEND; e->type = quds_type_primitive(TY_BOOL); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "recv") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_CHAN_RECV;
                        e->type = quds_type_optional(s->arena, elem_t);
                        register_mono_opt(s, e->type);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "close") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_CHAN_CLOSE; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                } else if (recv_t.kind == TY_TASK) {
                    if (quds_sv_eq_cstr(mname, "join") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_TASK_JOIN; e->type = quds_type_primitive(TY_I64); return e->type;
                    }
                } else if (recv_t.kind == TY_TASK_GROUP) {
                    if (quds_sv_eq_cstr(mname, "spawn") && e->as.call.arg_count == 1) {
                        QudsType ct = check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_UNKNOWN));
                        if (ct.kind != TY_FUNC || !ct.fn_type || ct.fn_type->param_count != 0 ||
                            ct.fn_type->ret_type->kind != TY_I64) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E272",
                                             "task_group.spawn expects a zero-arg closure '() -> int'");
                        }
                        e->as.call.builtin_method = BM_TG_SPAWN; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                } else if (recv_t.kind == TY_WEAK && recv_t.cls) {
                    if (quds_sv_eq_cstr(mname, "upgrade") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_WEAK_UPGRADE;
                        e->type = quds_type_optional(s->arena, quds_type_class(recv_t.cls));
                        register_mono_opt(s, e->type);
                        return e->type;
                    }
                } else if (recv_t.kind == TY_ARRAY && recv_t.elem) {
                    if ((quds_sv_eq_cstr(mname, "asPtr") || quds_sv_eq_cstr(mname, "as_ptr")) && e->as.call.arg_count == 0) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "Array.asPtr() requires an 'unsafe:' block");
                        }
                        if (recv->kind != EXPR_IDENT && recv->kind != EXPR_FIELD && recv->kind != EXPR_INDEX) {
                            quds_diag_errorf(s->diags, recv->span, "E261", "Array.asPtr() requires an addressable array storage location");
                        }
                        e->as.call.builtin_method = BM_ARR_AS_PTR;
                        e->type = quds_type_ptr(s->arena, *recv_t.elem);
                        return e->type;
                    }
                    if ((quds_sv_eq_cstr(mname, "asSlice") || quds_sv_eq_cstr(mname, "as_slice")) && e->as.call.arg_count == 0) {
                        if (recv->kind != EXPR_IDENT && recv->kind != EXPR_FIELD && recv->kind != EXPR_INDEX) {
                            quds_diag_errorf(s->diags, recv->span, "E261", "Array.asSlice() requires an addressable array storage location");
                        }
                        e->as.call.builtin_method = BM_ARR_AS_SLICE;
                        e->type = quds_type_slice(s->arena, *recv_t.elem);
                        register_mono_slice(s, e->type);
                        return e->type;
                    }
                } else if (recv_t.kind == TY_SLICE && recv_t.elem) {
                    if (quds_sv_eq_cstr(mname, "slice") && e->as.call.arg_count == 2) {
                        check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        check_expr(s, e->as.call.args[1].value, quds_type_primitive(TY_I64));
                        e->as.call.builtin_method = BM_SLICE_SUB;
                        e->type = recv_t;
                        register_mono_slice(s, e->type);
                        return e->type;
                    }
                    if ((quds_sv_eq_cstr(mname, "asPtr") || quds_sv_eq_cstr(mname, "as_ptr")) && e->as.call.arg_count == 0) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "Slice.asPtr() requires an 'unsafe:' block");
                        }
                        e->as.call.builtin_method = BM_SLICE_AS_PTR;
                        e->type = quds_type_ptr(s->arena, *recv_t.elem);
                        return e->type;
                    }
                } else if (recv_t.kind == TY_LIST && recv_t.elem) {
                    if (quds_sv_eq_cstr(mname, "add") && e->as.call.arg_count == 1) {
                        check_noalloc_violation(s, e->span, "List.add allocation");
                        require_mutable_receiver(s, recv, e->span, "add");
                        QudsType at = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214",
                                             "List.add expects '%s', got '%s'", quds_type_name(*recv_t.elem), quds_type_name(at));
                        }
                        e->as.call.builtin_method = BM_LIST_ADD; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "insert") && e->as.call.arg_count == 2) {
                        check_noalloc_violation(s, e->span, "List.insert allocation");
                        require_mutable_receiver(s, recv, e->span, "insert");
                        QudsType it = check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        if (it.kind != TY_ERROR && !quds_type_is_int(it)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E230", "List.insert index must be integer");
                        }
                        QudsType at = check_expr(s, e->as.call.args[1].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[1].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[1].span, "E214",
                                             "List.insert expects '%s', got '%s'", quds_type_name(*recv_t.elem), quds_type_name(at));
                        }
                        e->as.call.builtin_method = BM_LIST_INSERT; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "removeAt") && e->as.call.arg_count == 1) {
                        require_mutable_receiver(s, recv, e->span, "removeAt");
                        QudsType it = check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        if (it.kind != TY_ERROR && !quds_type_is_int(it)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E230", "List.removeAt index must be integer");
                        }
                        e->as.call.builtin_method = BM_LIST_REMOVE_AT; e->type = *recv_t.elem; return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "pop") && e->as.call.arg_count == 0) {
                        require_mutable_receiver(s, recv, e->span, "pop");
                        e->as.call.builtin_method = BM_LIST_POP; e->type = *recv_t.elem; return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "clear") && e->as.call.arg_count == 0) {
                        require_mutable_receiver(s, recv, e->span, "clear");
                        e->as.call.builtin_method = BM_LIST_CLEAR; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "contains") && e->as.call.arg_count == 1) {
                        QudsType at = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214",
                                             "List.contains expects '%s', got '%s'", quds_type_name(*recv_t.elem), quds_type_name(at));
                        }
                        e->as.call.builtin_method = BM_LIST_CONTAINS; e->type = quds_type_primitive(TY_BOOL); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "indexOf") && e->as.call.arg_count == 1) {
                        QudsType at = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214",
                                             "List.indexOf expects '%s', got '%s'", quds_type_name(*recv_t.elem), quds_type_name(at));
                        }
                        e->as.call.builtin_method = BM_LIST_INDEX_OF; e->type = quds_type_primitive(TY_I64); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "reverse") && e->as.call.arg_count == 0) {
                        require_mutable_receiver(s, recv, e->span, "reverse");
                        e->as.call.builtin_method = BM_LIST_REVERSE; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "clone") && e->as.call.arg_count == 0) {
                        check_noalloc_violation(s, e->span, "List.clone allocation");
                        e->as.call.builtin_method = BM_LIST_CLONE; e->type = recv_t; return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "extend") && e->as.call.arg_count == 1) {
                        check_noalloc_violation(s, e->span, "List.extend allocation");
                        require_mutable_receiver(s, recv, e->span, "extend");
                        QudsType at = check_expr(s, e->as.call.args[0].value, recv_t);
                        if (!check_assignable(s, e->as.call.args[0].value, recv_t)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214",
                                             "List.extend expects '%s', got '%s'", quds_type_name(recv_t), quds_type_name(at));
                        }
                        e->as.call.builtin_method = BM_LIST_EXTEND; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "first") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_LIST_FIRST;
                        e->type = quds_type_optional(s->arena, *recv_t.elem);
                        register_mono_opt(s, e->type);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "last") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_LIST_LAST;
                        e->type = quds_type_optional(s->arena, *recv_t.elem);
                        register_mono_opt(s, e->type);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "sort") && e->as.call.arg_count == 0) {
                        require_mutable_receiver(s, recv, e->span, "sort");
                        if (!quds_type_is_numeric(*recv_t.elem) && recv_t.elem->kind != TY_BOOL && recv_t.elem->kind != TY_STRING) {
                            quds_diag_errorf(s->diags, e->span, "E214",
                                             "List.sort() requires numeric, bool, or String elements; use sortBy(cmp) for '%s'",
                                             quds_type_name(*recv_t.elem));
                        }
                        e->as.call.builtin_method = BM_LIST_SORT; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "sortBy") && e->as.call.arg_count == 1) {
                        require_mutable_receiver(s, recv, e->span, "sortBy");
                        QudsType params2[2] = { *recv_t.elem, *recv_t.elem };
                        QudsType cmp_hint = quds_type_func(s->arena, params2, 2, quds_type_primitive(TY_I64));
                        QudsType ct = check_expr(s, e->as.call.args[0].value, cmp_hint);
                        if (ct.kind != TY_ERROR &&
                            (ct.kind != TY_FUNC || !ct.fn_type || ct.fn_type->param_count != 2 ||
                             !quds_type_eq(ct.fn_type->param_types[0], *recv_t.elem) ||
                             !quds_type_eq(ct.fn_type->param_types[1], *recv_t.elem) ||
                             ct.fn_type->ret_type->kind != TY_I64)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214",
                                             "List.sortBy expects comparator '(%s, %s) -> int'",
                                             quds_type_name(*recv_t.elem), quds_type_name(*recv_t.elem));
                        }
                        e->as.call.builtin_method = BM_LIST_SORT_BY; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "resize") && e->as.call.arg_count == 2) {
                        check_noalloc_violation(s, e->span, "List.resize allocation");
                        require_mutable_receiver(s, recv, e->span, "resize");
                        QudsType nt = check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        if (nt.kind != TY_ERROR && !quds_type_is_int(nt)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E230", "List.resize length must be integer");
                        }
                        QudsType ft = check_expr(s, e->as.call.args[1].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[1].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[1].span, "E214",
                                             "List.resize fill expects '%s', got '%s'", quds_type_name(*recv_t.elem), quds_type_name(ft));
                        }
                        e->as.call.builtin_method = BM_LIST_RESIZE; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "reserve") && e->as.call.arg_count == 1) {
                        check_noalloc_violation(s, e->span, "List.reserve allocation");
                        require_mutable_receiver(s, recv, e->span, "reserve");
                        QudsType ct = check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        if (ct.kind != TY_ERROR && !quds_type_is_int(ct)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E230", "List.reserve capacity must be integer");
                        }
                        e->as.call.builtin_method = BM_LIST_RESERVE; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if ((quds_sv_eq_cstr(mname, "asSlice") || quds_sv_eq_cstr(mname, "as_slice")) && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_LIST_AS_SLICE;
                        e->type = quds_type_slice(s->arena, *recv_t.elem);
                        register_mono_slice(s, e->type);
                        return e->type;
                    }
                    if ((quds_sv_eq_cstr(mname, "asPtr") || quds_sv_eq_cstr(mname, "as_ptr")) && e->as.call.arg_count == 0) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "List.asPtr() requires an 'unsafe:' block");
                        }
                        e->as.call.builtin_method = BM_LIST_AS_PTR;
                        e->type = quds_type_ptr(s->arena, *recv_t.elem);
                        return e->type;
                    }
                } else if (recv_t.kind == TY_MAP && recv_t.key && recv_t.val) {
                    if (quds_sv_eq_cstr(mname, "set") && e->as.call.arg_count == 2) {
                        check_noalloc_violation(s, e->span, "Map.set allocation");
                        require_mutable_receiver(s, recv, e->span, "set");
                        check_expr(s, e->as.call.args[0].value, *recv_t.key);
                        check_expr(s, e->as.call.args[1].value, *recv_t.val);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.key) ||
                            !check_assignable(s, e->as.call.args[1].value, *recv_t.val)) {
                            quds_diag_errorf(s->diags, e->span, "E214", "Map.set key/value type mismatch");
                        }
                        e->as.call.builtin_method = BM_MAP_SET; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "contains") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, *recv_t.key);
                        e->as.call.builtin_method = BM_MAP_CONTAINS; e->type = quds_type_primitive(TY_BOOL); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "remove") && e->as.call.arg_count == 1) {
                        require_mutable_receiver(s, recv, e->span, "remove");
                        check_expr(s, e->as.call.args[0].value, *recv_t.key);
                        e->as.call.builtin_method = BM_MAP_REMOVE; e->type = quds_type_primitive(TY_BOOL); return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "getOr") && e->as.call.arg_count == 2) {
                        check_expr(s, e->as.call.args[0].value, *recv_t.key);
                        check_expr(s, e->as.call.args[1].value, *recv_t.val);
                        e->as.call.builtin_method = BM_MAP_GET_OR; e->type = *recv_t.val; return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "keys") && e->as.call.arg_count == 0) {
                        check_noalloc_violation(s, e->span, "Map.keys allocation");
                        e->as.call.builtin_method = BM_MAP_KEYS;
                        e->type = quds_type_list(s->arena, *recv_t.key);
                        register_mono_list(s, e->type);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "values") && e->as.call.arg_count == 0) {
                        check_noalloc_violation(s, e->span, "Map.values allocation");
                        e->as.call.builtin_method = BM_MAP_VALUES;
                        e->type = quds_type_list(s->arena, *recv_t.val);
                        register_mono_list(s, e->type);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "clear") && e->as.call.arg_count == 0) {
                        require_mutable_receiver(s, recv, e->span, "clear");
                        e->as.call.builtin_method = BM_MAP_CLEAR; e->type = quds_type_primitive(TY_VOID); return e->type;
                    }
                } else if (recv_t.kind == TY_RESULT && recv_t.ok && recv_t.err) {
                    if (quds_sv_eq_cstr(mname, "unwrapOr") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, *recv_t.ok);
                        check_assignable(s, e->as.call.args[0].value, *recv_t.ok);
                        e->as.call.builtin_method = BM_RES_UNWRAP_OR; e->type = *recv_t.ok; return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "unwrap") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_RES_UNWRAP; e->type = *recv_t.ok; return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "expect") && e->as.call.arg_count == 1) {
                        QudsType mt = check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        if (mt.kind != TY_ERROR && mt.kind != TY_STRING) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214", "Result.expect message must be String");
                        }
                        e->as.call.builtin_method = BM_RES_EXPECT; e->type = *recv_t.ok; return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "unwrapErr") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_RES_UNWRAP_ERR; e->type = *recv_t.err; return e->type;
                    }
                } else if (recv_t.kind == TY_OPTIONAL && recv_t.elem) {
                    if (quds_sv_eq_cstr(mname, "unwrapOr") && e->as.call.arg_count == 1) {
                        check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        check_assignable(s, e->as.call.args[0].value, *recv_t.elem);
                        e->as.call.builtin_method = BM_OPT_UNWRAP_OR; e->type = *recv_t.elem; return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "unwrap") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_OPT_UNWRAP; e->type = *recv_t.elem; return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "expect") && e->as.call.arg_count == 1) {
                        QudsType mt = check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                        if (mt.kind != TY_ERROR && mt.kind != TY_STRING) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214", "Optional.expect message must be String");
                        }
                        e->as.call.builtin_method = BM_OPT_EXPECT; e->type = *recv_t.elem; return e->type;
                    }
                } else if (recv_t.kind == TY_VALUE_CLASS) {
                    QudsFuncDecl *m = find_vclass_method(recv_t.vclass, mname);
                    if (m) {
                        if (!m->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc method");
                        e->as.call.resolved_func = m;
                        check_call_args_against_params(s, e, m->name.data, m->params, m->param_count, NULL, 0);
                        e->type = m->resolved_return_type;
                        return e->type;
                    }
                } else if (recv_t.kind == TY_CLASS) {
                    QudsFuncDecl *m = find_class_method(recv_t.cls, mname);
                    if (m) {
                        e->as.call.resolved_func = m;
                        check_call_args_against_params(s, e, m->name.data, m->params, m->param_count, NULL, 0);
                        e->type = m->resolved_return_type;
                        return e->type;
                    }
                } else if (recv_t.kind == TY_INTERFACE) {
                    for (size_t mi = 0; mi < recv_t.iface->method_count; mi++) {
                        QudsFuncDecl *m = recv_t.iface->methods[mi];
                        if (quds_sv_eq(m->name, mname)) {
                            e->as.call.resolved_iface = recv_t.iface;
                            e->as.call.resolved_iface_method_idx = (int)mi;
                            e->as.call.resolved_func = m;
                            check_call_args_against_params(s, e, m->name.data, m->params, m->param_count, NULL, 0);
                            e->type = m->resolved_return_type;
                            return e->type;
                        }
                    }
                } else if (recv_t.kind == TY_PTR && recv_t.elem) {
                    if (quds_sv_eq_cstr(mname, "is_null") && e->as.call.arg_count == 0) {
                        e->as.call.builtin_method = BM_PTR_IS_NULL;
                        e->type = quds_type_primitive(TY_BOOL);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "read") && e->as.call.arg_count == 0) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "Ptr.read() requires an 'unsafe:' block");
                        }
                        if (recv_t.elem->kind == TY_VOID) {
                            quds_diag_errorf(s->diags, e->span, "E209", "cannot dereference Ptr<void>");
                        }
                        e->as.call.builtin_method = BM_PTR_READ;
                        e->type = *recv_t.elem;
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "write") && e->as.call.arg_count == 1) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "Ptr.write() requires an 'unsafe:' block");
                        }
                        if (recv_t.elem->kind == TY_VOID) {
                            quds_diag_errorf(s->diags, e->span, "E209", "cannot write through Ptr<void>");
                        }
                        QudsType vt = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].value->span, "E221",
                                             "Ptr.write type mismatch: expected '%s', got '%s'",
                                             quds_type_name(*recv_t.elem), quds_type_name(vt));
                        }
                        e->as.call.builtin_method = BM_PTR_WRITE;
                        e->type = quds_type_primitive(TY_VOID);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "volatile_read") && e->as.call.arg_count == 0) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "Ptr.volatile_read() requires an 'unsafe:' block");
                        }
                        if (recv_t.elem->kind == TY_VOID) {
                            quds_diag_errorf(s->diags, e->span, "E209", "cannot dereference Ptr<void>");
                        }
                        e->as.call.builtin_method = BM_PTR_VOLATILE_READ;
                        e->type = *recv_t.elem;
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "volatile_write") && e->as.call.arg_count == 1) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "Ptr.volatile_write() requires an 'unsafe:' block");
                        }
                        if (recv_t.elem->kind == TY_VOID) {
                            quds_diag_errorf(s->diags, e->span, "E209", "cannot write through Ptr<void>");
                        }
                        QudsType vt = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].value->span, "E221",
                                             "Ptr.volatile_write type mismatch: expected '%s', got '%s'",
                                             quds_type_name(*recv_t.elem), quds_type_name(vt));
                        }
                        e->as.call.builtin_method = BM_PTR_VOLATILE_WRITE;
                        e->type = quds_type_primitive(TY_VOID);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "offset") && e->as.call.arg_count == 1) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "Ptr.offset() requires an 'unsafe:' block");
                        }
                        QudsType nt = check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                        if (!quds_type_is_int(nt)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].value->span, "E206",
                                             "Ptr.offset() requires an integer offset");
                        }
                        e->as.call.builtin_method = BM_PTR_OFFSET;
                        e->type = recv_t;
                        return e->type;
                    }
                    bool elem_is_atomic_int = quds_type_is_int(*recv_t.elem);
                    bool elem_is_atomic_scalar = elem_is_atomic_int || recv_t.elem->kind == TY_BOOL;
                    if ((quds_sv_eq_cstr(mname, "atomic_load") ||
                         quds_sv_eq_cstr(mname, "atomic_load_acquire") ||
                         quds_sv_eq_cstr(mname, "atomic_load_relaxed")) &&
                        e->as.call.arg_count == 0) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261",
                                             "Ptr.%.*s() requires an 'unsafe:' block",
                                             (int)mname.len, mname.data);
                        }
                        if (!elem_is_atomic_scalar) {
                            quds_diag_errorf(s->diags, e->span, "E209",
                                             "atomic load requires Ptr to an integer or bool type, got '%s'",
                                             quds_type_name(*recv_t.elem));
                        }
                        if (quds_sv_eq_cstr(mname, "atomic_load_acquire"))
                            e->as.call.builtin_method = BM_PTR_ATOMIC_LOAD_ACQ;
                        else if (quds_sv_eq_cstr(mname, "atomic_load_relaxed"))
                            e->as.call.builtin_method = BM_PTR_ATOMIC_LOAD_RELAXED;
                        else
                            e->as.call.builtin_method = BM_PTR_ATOMIC_LOAD;
                        e->type = *recv_t.elem;
                        return e->type;
                    }
                    if ((quds_sv_eq_cstr(mname, "atomic_store") ||
                         quds_sv_eq_cstr(mname, "atomic_store_release") ||
                         quds_sv_eq_cstr(mname, "atomic_store_relaxed")) &&
                        e->as.call.arg_count == 1) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261",
                                             "Ptr.%.*s() requires an 'unsafe:' block",
                                             (int)mname.len, mname.data);
                        }
                        if (!elem_is_atomic_scalar) {
                            quds_diag_errorf(s->diags, e->span, "E209",
                                             "atomic store requires Ptr to an integer or bool type, got '%s'",
                                             quds_type_name(*recv_t.elem));
                        }
                        QudsType vt = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].value->span, "E221",
                                             "Ptr.%.*s type mismatch: expected '%s', got '%s'",
                                             (int)mname.len, mname.data,
                                             quds_type_name(*recv_t.elem), quds_type_name(vt));
                        }
                        if (quds_sv_eq_cstr(mname, "atomic_store_release"))
                            e->as.call.builtin_method = BM_PTR_ATOMIC_STORE_REL;
                        else if (quds_sv_eq_cstr(mname, "atomic_store_relaxed"))
                            e->as.call.builtin_method = BM_PTR_ATOMIC_STORE_RELAXED;
                        else
                            e->as.call.builtin_method = BM_PTR_ATOMIC_STORE;
                        e->type = quds_type_primitive(TY_VOID);
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "atomic_swap") && e->as.call.arg_count == 1) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "Ptr.atomic_swap() requires an 'unsafe:' block");
                        }
                        if (!elem_is_atomic_scalar) {
                            quds_diag_errorf(s->diags, e->span, "E209",
                                             "atomic_swap requires Ptr to an integer or bool type, got '%s'",
                                             quds_type_name(*recv_t.elem));
                        }
                        QudsType vt = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].value->span, "E221",
                                             "Ptr.atomic_swap type mismatch: expected '%s', got '%s'",
                                             quds_type_name(*recv_t.elem), quds_type_name(vt));
                        }
                        e->as.call.builtin_method = BM_PTR_ATOMIC_SWAP;
                        e->type = *recv_t.elem;
                        return e->type;
                    }
                    if ((quds_sv_eq_cstr(mname, "atomic_fetch_add") ||
                         quds_sv_eq_cstr(mname, "atomic_fetch_sub") ||
                         quds_sv_eq_cstr(mname, "atomic_fetch_and") ||
                         quds_sv_eq_cstr(mname, "atomic_fetch_or") ||
                         quds_sv_eq_cstr(mname, "atomic_fetch_xor")) &&
                        e->as.call.arg_count == 1) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261",
                                             "Ptr.%.*s() requires an 'unsafe:' block",
                                             (int)mname.len, mname.data);
                        }
                        if (!elem_is_atomic_int) {
                            quds_diag_errorf(s->diags, e->span, "E209",
                                             "Ptr.%.*s() requires Ptr to an integer type, got '%s'",
                                             (int)mname.len, mname.data, quds_type_name(*recv_t.elem));
                        }
                        QudsType vt = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].value->span, "E221",
                                             "Ptr.%.*s type mismatch: expected '%s', got '%s'",
                                             (int)mname.len, mname.data,
                                             quds_type_name(*recv_t.elem), quds_type_name(vt));
                        }
                        if (quds_sv_eq_cstr(mname, "atomic_fetch_add"))
                            e->as.call.builtin_method = BM_PTR_ATOMIC_FETCH_ADD;
                        else if (quds_sv_eq_cstr(mname, "atomic_fetch_sub"))
                            e->as.call.builtin_method = BM_PTR_ATOMIC_FETCH_SUB;
                        else if (quds_sv_eq_cstr(mname, "atomic_fetch_and"))
                            e->as.call.builtin_method = BM_PTR_ATOMIC_FETCH_AND;
                        else if (quds_sv_eq_cstr(mname, "atomic_fetch_or"))
                            e->as.call.builtin_method = BM_PTR_ATOMIC_FETCH_OR;
                        else
                            e->as.call.builtin_method = BM_PTR_ATOMIC_FETCH_XOR;
                        e->type = *recv_t.elem;
                        return e->type;
                    }
                    if (quds_sv_eq_cstr(mname, "atomic_cas") && e->as.call.arg_count == 2) {
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261", "Ptr.atomic_cas() requires an 'unsafe:' block");
                        }
                        if (!elem_is_atomic_scalar) {
                            quds_diag_errorf(s->diags, e->span, "E209",
                                             "atomic_cas requires Ptr to an integer or bool type, got '%s'",
                                             quds_type_name(*recv_t.elem));
                        }
                        QudsType et = check_expr(s, e->as.call.args[0].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[0].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[0].value->span, "E221",
                                             "Ptr.atomic_cas expected value mismatch: expected '%s', got '%s'",
                                             quds_type_name(*recv_t.elem), quds_type_name(et));
                        }
                        QudsType dt = check_expr(s, e->as.call.args[1].value, *recv_t.elem);
                        if (!check_assignable(s, e->as.call.args[1].value, *recv_t.elem)) {
                            quds_diag_errorf(s->diags, e->as.call.args[1].value->span, "E221",
                                             "Ptr.atomic_cas desired value mismatch: expected '%s', got '%s'",
                                             quds_type_name(*recv_t.elem), quds_type_name(dt));
                        }
                        e->as.call.builtin_method = BM_PTR_ATOMIC_CAS;
                        e->type = quds_type_primitive(TY_BOOL);
                        return e->type;
                    }
                }

                if (recv_t.kind == TY_VALUE_CLASS && recv_t.vclass) {
                    int fidx = find_vclass_field_index(recv_t.vclass, mname);
                    if (fidx >= 0 && recv_t.vclass->fields[fidx].type_ref.resolved.kind == TY_CFN) {
                        QudsType ft_wrap = recv_t.vclass->fields[fidx].type_ref.resolved;
                        if (s->unsafe_depth == 0) {
                            quds_diag_errorf(s->diags, e->span, "E261",
                                             "calling raw C function pointer field '%.*s' requires an 'unsafe:' block",
                                             (int)mname.len, mname.data);
                        }
                        callee->as.field.field_index = fidx;
                        callee->type = ft_wrap;
                        QudsFuncType *ft = ft_wrap.fn_type;
                        if (e->as.call.arg_count != ft->param_count) {
                            quds_diag_errorf(s->diags, e->span, "E212",
                                             "CFn '%.*s' expects %zu arguments, got %zu",
                                             (int)mname.len, mname.data, ft->param_count, e->as.call.arg_count);
                        } else {
                            for (size_t i = 0; i < e->as.call.arg_count; i++) {
                                check_expr(s, e->as.call.args[i].value, ft->param_types[i]);
                                if (!check_assignable(s, e->as.call.args[i].value, ft->param_types[i])) {
                                    quds_diag_errorf(s->diags, e->as.call.args[i].span, "E214",
                                                     "CFn argument type mismatch");
                                }
                            }
                        }
                        e->as.call.is_cfn_call = true;
                        e->type = *ft->ret_type;
                        return e->type;
                    }
                }

                /* Extension methods declared via `extend Type:` / `augment Type:` */
                QudsFuncDecl *ext_m = find_ext_method(s, recv_t, mname);
                if (ext_m) {
                    if (!ext_m->is_noalloc) check_noalloc_violation(s, e->span, "calling non-@noalloc extension method");
                    e->as.call.resolved_func = ext_m;
                    e->as.call.is_method_call = true;
                    e->as.call.method_receiver = recv;
                    check_call_args_against_params(s, e, ext_m->name.data, ext_m->params, ext_m->param_count, NULL, 0);
                    e->type = ext_m->resolved_return_type;
                    return e->type;
                }

                quds_diag_errorf(s->diags, callee->span, "E209",
                                 "type '%s' has no matching method '%.*s'",
                                 quds_type_name(recv_t), (int)mname.len, mname.data);
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }

            if (callee->kind == EXPR_IDENT) {
                /* Systems / Bare-Metal builtins: addr_of(x), size_of<T>(), align_of<T>(), fences, cpu_relax */
                if ((quds_sv_eq_cstr(callee->as.ident.name, "fence_acquire") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "__fence_acquire")) &&
                    e->as.call.arg_count == 0) {
                    e->as.call.builtin_method = BM_FENCE_ACQUIRE;
                    e->type = quds_type_primitive(TY_VOID);
                    return e->type;
                }
                if ((quds_sv_eq_cstr(callee->as.ident.name, "fence_release") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "__fence_release")) &&
                    e->as.call.arg_count == 0) {
                    e->as.call.builtin_method = BM_FENCE_RELEASE;
                    e->type = quds_type_primitive(TY_VOID);
                    return e->type;
                }
                if ((quds_sv_eq_cstr(callee->as.ident.name, "fence_acq_rel") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "__fence_acq_rel")) &&
                    e->as.call.arg_count == 0) {
                    e->as.call.builtin_method = BM_FENCE_ACQ_REL;
                    e->type = quds_type_primitive(TY_VOID);
                    return e->type;
                }
                if ((quds_sv_eq_cstr(callee->as.ident.name, "fence_seq_cst") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "__fence_seq_cst")) &&
                    e->as.call.arg_count == 0) {
                    e->as.call.builtin_method = BM_FENCE_SEQ_CST;
                    e->type = quds_type_primitive(TY_VOID);
                    return e->type;
                }
                if ((quds_sv_eq_cstr(callee->as.ident.name, "compiler_fence") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "__compiler_fence")) &&
                    e->as.call.arg_count == 0) {
                    e->as.call.builtin_method = BM_COMPILER_FENCE;
                    e->type = quds_type_primitive(TY_VOID);
                    return e->type;
                }
                if ((quds_sv_eq_cstr(callee->as.ident.name, "cpu_relax") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "__cpu_relax")) &&
                    e->as.call.arg_count == 0) {
                    e->as.call.builtin_method = BM_CPU_RELAX;
                    e->type = quds_type_primitive(TY_VOID);
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "addr_of") && e->as.call.arg_count == 1) {
                    if (s->unsafe_depth == 0) {
                        quds_diag_errorf(s->diags, e->span, "E261", "addr_of() requires an 'unsafe:' block");
                    }
                    QudsExpr *arg = e->as.call.args[0].value;
                    QudsType at = check_expr(s, arg, quds_type_primitive(TY_UNKNOWN));
                    if (arg->kind != EXPR_IDENT && arg->kind != EXPR_FIELD && arg->kind != EXPR_INDEX) {
                        quds_diag_errorf(s->diags, arg->span, "E261", "addr_of() requires an addressable variable, field, or element");
                    }
                    e->as.call.builtin_method = BM_ADDR_OF;
                    e->type = quds_type_ptr(s->arena, at);
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "fn_ptr") && e->as.call.arg_count == 1) {
                    if (s->unsafe_depth == 0) {
                        quds_diag_errorf(s->diags, e->span, "E261", "fn_ptr() requires an 'unsafe:' block");
                    }
                    QudsExpr *arg = e->as.call.args[0].value;
                    QudsFuncDecl *tfn = NULL;
                    if (arg->kind == EXPR_IDENT) {
                        tfn = find_top_func_scoped(s, arg->as.ident.name);
                    } else if (arg->kind == EXPR_FIELD && arg->as.field.object->kind == EXPR_IDENT) {
                        uint32_t target_mod = 0;
                        if (find_mod_alias(s->prog, sema_cur_mod(s), arg->as.field.object->as.ident.name, &target_mod)) {
                            tfn = find_top_func_in_mod(s->prog, target_mod, arg->as.field.field_name);
                        }
                    }
                    if (!tfn) {
                        quds_diag_errorf(s->diags, arg->span, "E209",
                                         "fn_ptr() requires a top-level or extern function name");
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    if (tfn->type_param_count > 0 || tfn->is_async) {
                        quds_diag_errorf(s->diags, arg->span, "E209",
                                         "fn_ptr() cannot take a generic or async function");
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    check_decl_visibility(s, tfn->mod_id, tfn->is_pub, tfn->is_private, tfn->name, arg->span);
                    QudsType *pts = tfn->param_count ? QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, tfn->param_count) : NULL;
                    for (size_t i = 0; i < tfn->param_count; i++) pts[i] = tfn->params[i].type_ref.resolved;
                    QudsType ft = quds_type_cfn(s->arena, pts, tfn->param_count, tfn->resolved_return_type, tfn->callconv);
                    register_mono_cfn_type(s, ft);
                    e->as.call.builtin_method = BM_FN_PTR;
                    e->as.call.resolved_func = tfn;
                    e->type = ft;
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "cstr_to_string") && e->as.call.arg_count == 1) {
                    if (s->unsafe_depth == 0) {
                        quds_diag_errorf(s->diags, e->span, "E261", "cstr_to_string() requires an 'unsafe:' block");
                    }
                    QudsType pt = check_expr(s, e->as.call.args[0].value, quds_type_ptr(s->arena, quds_type_primitive(TY_U8)));
                    if (pt.kind != TY_ERROR && pt.kind != TY_PTR) {
                        quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214",
                                         "cstr_to_string() expects Ptr<u8>, got '%s'", quds_type_name(pt));
                    }
                    e->as.call.builtin_method = BM_CSTR_TO_STRING;
                    e->type = quds_type_primitive(TY_STRING);
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "utf16_to_string") && e->as.call.arg_count == 2) {
                    if (s->unsafe_depth == 0) {
                        quds_diag_errorf(s->diags, e->span, "E261", "utf16_to_string() requires an 'unsafe:' block");
                    }
                    QudsType pt = check_expr(s, e->as.call.args[0].value, quds_type_ptr(s->arena, quds_type_primitive(TY_U16)));
                    if (pt.kind != TY_ERROR && pt.kind != TY_PTR) {
                        quds_diag_errorf(s->diags, e->as.call.args[0].span, "E214",
                                         "utf16_to_string() expects Ptr<u16>, got '%s'", quds_type_name(pt));
                    }
                    QudsType lt = check_expr(s, e->as.call.args[1].value, quds_type_primitive(TY_I64));
                    if (lt.kind != TY_ERROR && !quds_type_is_int(lt)) {
                        quds_diag_errorf(s->diags, e->as.call.args[1].span, "E214",
                                         "utf16_to_string() length must be integer");
                    }
                    e->as.call.builtin_method = BM_UTF16_TO_STRING;
                    e->type = quds_type_primitive(TY_STRING);
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "static_assert") && !find_top_func_scoped(s, callee->as.ident.name)) {
                    e->type = quds_type_primitive(TY_VOID);
                    e->as.call.builtin_method = BM_STATIC_ASSERT;
                    if (e->as.call.arg_count < 1 || e->as.call.arg_count > 2 ||
                        (e->as.call.arg_count == 2 && e->as.call.args[1].value->kind != EXPR_STRING)) {
                        quds_diag_errorf(s->diags, e->span, "E283", "static_assert expects (condition) or (condition, \"message\")");
                        return e->type;
                    }
                    QudsExpr *cond = e->as.call.args[0].value;
                    QudsStrView msg = quds_sv_from_cstr("static assertion failed");
                    if (e->as.call.arg_count == 2) msg = quds_sv_from_parts(e->as.call.args[1].value->as.str_val.data, e->as.call.args[1].value->as.str_val.len);
                    Ctfe cx;
                    CtfeVal cv;
                    if (ctfe_eval_root(s, cond, &cx, &cv)) {
                        if (cv.k != CV_BOOL) {
                            quds_diag_errorf(s->diags, cond->span, "E283", "static_assert condition must be bool");
                        } else if (!cv.b) {
                            quds_diag_errorf(s->diags, cond->span, "E283", "static_assert failed: %.*s", (int)msg.len, msg.data);
                        }
                        e->as.call.arg_count = 0; /* fully verified: nothing left for codegen */
                        return e->type;
                    }
                    if (cx.needs_c) {
                        QudsType ct = check_expr(s, cond, quds_type_primitive(TY_BOOL));
                        if (ct.kind != TY_BOOL && ct.kind != TY_ERROR) {
                            quds_diag_errorf(s->diags, cond->span, "E283", "static_assert condition must be bool");
                        }
                        ctfe_fold_for_c(s, cond);
                        e->as.call.builtin_method = BM_STATIC_ASSERT_C;
                        return e->type;
                    }
                    quds_diag_errorf(s->diags, cx.err_span, cx.limit_hit ? "E281" : "E280",
                                     "static_assert condition is not a compile-time constant: %s", cx.err);
                    return e->type;
                }
                if ((quds_sv_eq_cstr(callee->as.ident.name, "type_name") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "field_count")) &&
                    !find_top_func_scoped(s, callee->as.ident.name)) {
                    Ctfe cx;
                    CtfeVal cv;
                    if (!ctfe_eval_root(s, e, &cx, &cv)) {
                        quds_diag_errorf(s->diags, cx.err_span, "E282", "%s", cx.err);
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    QudsType lt = quds_type_primitive(cv.k == CV_STR ? TY_STRING : TY_I64);
                    char merr[128];
                    QudsExpr *lit = ctfe_materialize(s, &cv, lt, e->span, merr, sizeof(merr));
                    if (lit) *e = *lit;
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "fields_of") && !find_top_func_scoped(s, callee->as.ident.name)) {
                    quds_diag_errorf(s->diags, e->span, "E282", "fields_of<T>() can only be used as 'for f in fields_of<T>():'");
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
                if ((quds_sv_eq_cstr(callee->as.ident.name, "size_of") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "sizeof")) &&
                    e->as.call.arg_count == 0 && e->as.call.type_arg_count == 1) {
                    e->as.call.resolved_sizeof_type = resolve_type_ref(s, &e->as.call.type_args[0]);
                    e->as.call.builtin_method = BM_SIZE_OF;
                    e->type = quds_type_primitive(TY_USIZE);
                    return e->type;
                }
                if ((quds_sv_eq_cstr(callee->as.ident.name, "align_of") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "alignof")) &&
                    e->as.call.arg_count == 0 && e->as.call.type_arg_count == 1) {
                    e->as.call.resolved_sizeof_type = resolve_type_ref(s, &e->as.call.type_args[0]);
                    e->as.call.builtin_method = BM_ALIGN_OF;
                    e->type = quds_type_primitive(TY_USIZE);
                    return e->type;
                }
                /* Built-in orcCollect() / orc_collect() */
                if ((quds_sv_eq_cstr(callee->as.ident.name, "orcCollect") ||
                     quds_sv_eq_cstr(callee->as.ident.name, "orc_collect")) &&
                    e->as.call.arg_count == 0) {
                    e->as.call.builtin_method = BM_ORC_COLLECT;
                    e->type = quds_type_primitive(TY_VOID);
                    return e->type;
                }
                /* Phase 4 global builtins: Mutex, Channel, async_yield, sleep_ms, chr, cli_*, fs_* */
                if (quds_sv_eq_cstr(callee->as.ident.name, "Mutex") && e->as.call.arg_count == 1) {
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                    e->as.call.builtin_method = BM_MUTEX_NEW; e->type = quds_type_primitive(TY_MUTEX); return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "Channel") && e->as.call.arg_count == 1) {
                    check_noalloc_violation(s, e->span, "Channel allocation");
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                    e->as.call.builtin_method = BM_CHAN_NEW;
                    if (e->as.call.type_arg_count == 0) {
                        if (quds_type_is_generic_channel(expected_hint)) {
                            e->type = expected_hint;
                            register_mono_channel(s, e->type);
                        } else {
                            e->type = quds_type_primitive(TY_CHANNEL);
                        }
                    } else if (e->as.call.type_arg_count == 1) {
                        QudsType elem = resolve_type_ref(s, &e->as.call.type_args[0]);
                        if (elem.kind == TY_I64) {
                            e->type = quds_type_primitive(TY_CHANNEL);
                        } else {
                            e->type = quds_type_channel(s->arena, elem);
                            register_mono_channel(s, e->type);
                        }
                    } else {
                        quds_diag_errorf(s->diags, e->span, "E200", "Channel<T>(cap) takes at most 1 type argument");
                        e->type = quds_type_primitive(TY_ERROR);
                    }
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "Map") && e->as.call.arg_count == 0) {
                    check_noalloc_violation(s, e->span, "Map allocation");
                    e->as.call.builtin_method = BM_MAP_NEW;
                    if (e->as.call.type_arg_count == 2) {
                        QudsType kt = resolve_type_ref(s, &e->as.call.type_args[0]);
                        QudsType vt = resolve_type_ref(s, &e->as.call.type_args[1]);
                        e->type = quds_type_map(s->arena, kt, vt);
                        register_mono_map(s, e->type);
                    } else if (e->as.call.type_arg_count == 0 && expected_hint.kind == TY_MAP) {
                        e->type = expected_hint;
                        register_mono_map(s, e->type);
                    } else {
                        quds_diag_errorf(s->diags, e->span, "E200",
                                         "Map<K, V>() requires 2 type arguments or an explicit Map<K, V> type annotation");
                        e->type = quds_type_primitive(TY_ERROR);
                    }
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "async_yield") && e->as.call.arg_count == 0) {
                    e->as.call.builtin_method = BM_ASYNC_YIELD;
                    e->type = quds_type_future(s->arena, quds_type_primitive(TY_I64));
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "sleep_ms") && e->as.call.arg_count == 1) {
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                    e->as.call.builtin_method = BM_SLEEP_MS; e->type = quds_type_primitive(TY_VOID); return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "chr") && e->as.call.arg_count == 1) {
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                    e->as.call.builtin_method = BM_CHR; e->type = quds_type_primitive(TY_STRING); return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "utf8_chr") && e->as.call.arg_count == 1) {
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                    e->as.call.builtin_method = BM_UTF8_CHR; e->type = quds_type_primitive(TY_STRING); return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "embed_bytes") && e->as.call.arg_count == 1) {
                    QudsExpr *arg = e->as.call.args[0].value;
                    if (arg->kind != EXPR_STRING) {
                        quds_diag_errorf(s->diags, arg->span, "E262",
                                         "embed_bytes() requires a compile-time string literal path");
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    uint8_t *data = NULL;
                    size_t len = 0;
                    if (!sema_load_embed_asset(s, e->span, "embed_bytes",
                                               arg->as.str_val.data, arg->as.str_val.len, false, &data, &len)) {
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    QudsType arr_t = quds_type_array(s->arena, quds_type_primitive(TY_U8), (int64_t)len);
                    register_mono_array(s, arr_t);
                    e->kind = EXPR_EMBED_BYTES;
                    e->as.embed_bytes.data = data;
                    e->as.embed_bytes.len = len;
                    e->type = arr_t;
                    return arr_t;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "embed_text") && e->as.call.arg_count == 1) {
                    QudsExpr *arg = e->as.call.args[0].value;
                    if (arg->kind != EXPR_STRING) {
                        quds_diag_errorf(s->diags, arg->span, "E262",
                                         "embed_text() requires a compile-time string literal path");
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    uint8_t *data = NULL;
                    size_t len = 0;
                    if (!sema_load_embed_asset(s, e->span, "embed_text",
                                               arg->as.str_val.data, arg->as.str_val.len, true, &data, &len)) {
                        e->type = quds_type_primitive(TY_ERROR);
                        return e->type;
                    }
                    e->kind = EXPR_STRING;
                    e->as.str_val.data = (const char *)data;
                    e->as.str_val.len = len;
                    e->type = quds_type_primitive(TY_STRING);
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "cli_argc") && e->as.call.arg_count == 0) {
                    e->as.call.builtin_method = BM_CLI_ARGC; e->type = quds_type_primitive(TY_I64); return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "cli_arg") && e->as.call.arg_count == 1) {
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_I64));
                    e->as.call.builtin_method = BM_CLI_ARG; e->type = quds_type_primitive(TY_STRING); return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "fs_read") && e->as.call.arg_count == 1) {
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                    e->as.call.builtin_method = BM_FS_READ;
                    e->type = quds_type_result(s->arena, quds_type_primitive(TY_STRING), quds_type_primitive(TY_STRING));
                    register_mono_res(s, e->type);
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "fs_write") && e->as.call.arg_count == 2) {
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                    check_expr(s, e->as.call.args[1].value, quds_type_primitive(TY_STRING));
                    e->as.call.builtin_method = BM_FS_WRITE;
                    e->type = quds_type_result(s->arena, quds_type_primitive(TY_BOOL), quds_type_primitive(TY_STRING));
                    register_mono_res(s, e->type);
                    return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "fs_exists") && e->as.call.arg_count == 1) {
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                    e->as.call.builtin_method = BM_FS_EXISTS; e->type = quds_type_primitive(TY_BOOL); return e->type;
                }
                if (quds_sv_eq_cstr(callee->as.ident.name, "fs_remove") && e->as.call.arg_count == 1) {
                    check_expr(s, e->as.call.args[0].value, quds_type_primitive(TY_STRING));
                    e->as.call.builtin_method = BM_FS_REMOVE; e->type = quds_type_primitive(TY_BOOL); return e->type;
                }
                /* Closure / function-value / CFn call */
                Symbol *vsym = scope_find_any(s->scope, callee->as.ident.name);
                if (vsym && (vsym->type.kind == TY_FUNC || vsym->type.kind == TY_CFN)) {
                    check_expr(s, callee, quds_type_primitive(TY_UNKNOWN));
                    if (vsym->type.kind == TY_CFN && s->unsafe_depth == 0) {
                        quds_diag_errorf(s->diags, e->span, "E261",
                                         "calling raw C function pointer '%.*s' requires an 'unsafe:' block",
                                         (int)vsym->name.len, vsym->name.data);
                    }
                    QudsFuncType *ft = vsym->type.fn_type;
                    if (e->as.call.arg_count != ft->param_count) {
                        quds_diag_errorf(s->diags, e->span, "E212",
                                         "%s '%.*s' expects %zu arguments, got %zu",
                                         vsym->type.kind == TY_CFN ? "CFn" : "closure",
                                         (int)vsym->name.len, vsym->name.data, ft->param_count, e->as.call.arg_count);
                    } else {
                        for (size_t i = 0; i < e->as.call.arg_count; i++) {
                            check_expr(s, e->as.call.args[i].value, ft->param_types[i]);
                            if (!check_assignable(s, e->as.call.args[i].value, ft->param_types[i])) {
                                quds_diag_errorf(s->diags, e->as.call.args[i].span, "E214",
                                                 "function pointer argument type mismatch");
                            }
                        }
                    }
                    if (vsym->type.kind == TY_CFN) e->as.call.is_cfn_call = true;
                    else e->as.call.is_closure_call = true;
                    e->type = *ft->ret_type;
                    return e->type;
                }
                QudsConstDecl *cd_cfn = find_const_in_mod(s->prog, sema_cur_mod(s), callee->as.ident.name);
                if (cd_cfn && cd_cfn->resolved_type.kind == TY_CFN && cd_cfn->resolved_type.fn_type) {
                    check_decl_visibility(s, cd_cfn->mod_id, cd_cfn->is_pub, cd_cfn->is_private, cd_cfn->name, e->span);
                    if (s->unsafe_depth == 0) {
                        quds_diag_errorf(s->diags, e->span, "E261",
                                         "calling raw C function pointer '%.*s' requires an 'unsafe:' block",
                                         (int)cd_cfn->name.len, cd_cfn->name.data);
                    }
                    callee->as.ident.is_top_const = true;
                    callee->as.ident.resolved_const = cd_cfn;
                    callee->as.ident.sym_id = cd_cfn->sym_id;
                    callee->type = cd_cfn->resolved_type;
                    QudsFuncType *ft = cd_cfn->resolved_type.fn_type;
                    if (e->as.call.arg_count != ft->param_count) {
                        quds_diag_errorf(s->diags, e->span, "E212",
                                         "CFn '%.*s' expects %zu arguments, got %zu",
                                         (int)cd_cfn->name.len, cd_cfn->name.data, ft->param_count, e->as.call.arg_count);
                    } else {
                        for (size_t i = 0; i < e->as.call.arg_count; i++) {
                            check_expr(s, e->as.call.args[i].value, ft->param_types[i]);
                            if (!check_assignable(s, e->as.call.args[i].value, ft->param_types[i])) {
                                quds_diag_errorf(s->diags, e->as.call.args[i].span, "E214",
                                                 "function pointer argument type mismatch");
                            }
                        }
                    }
                    e->as.call.is_cfn_call = true;
                    e->type = *ft->ret_type;
                    return e->type;
                }

                if (s->cur_func && s->cur_func->owner_vclass) {
                    QudsFuncDecl *m = find_vclass_method(s->cur_func->owner_vclass, callee->as.ident.name);
                    if (m) {
                        e->as.call.is_method_call = true;
                        e->as.call.method_receiver = NULL;
                        e->as.call.resolved_func = m;
                        check_call_args_against_params(s, e, m->name.data, m->params, m->param_count, NULL, 0);
                        e->type = m->resolved_return_type;
                        return e->type;
                    }
                }
                if (s->cur_func && s->cur_func->owner_class) {
                    QudsFuncDecl *m = find_class_method(s->cur_func->owner_class, callee->as.ident.name);
                    if (m) {
                        e->as.call.is_method_call = true;
                        e->as.call.method_receiver = NULL;
                        e->as.call.resolved_func = m;
                        check_call_args_against_params(s, e, m->name.data, m->params, m->param_count, NULL, 0);
                        e->type = m->resolved_return_type;
                        return e->type;
                    }
                }
                QudsFuncDecl *fn = find_top_func_scoped(s, callee->as.ident.name);
                if (fn) {
                    check_decl_visibility(s, fn->mod_id, fn->is_pub, fn->is_private, fn->name, e->span);
                    if (fn->is_extern && s->unsafe_depth == 0) {
                        quds_diag_errorf(s->diags, e->span, "E261",
                                         "call to extern \"C\" function '%.*s' requires an 'unsafe:' block",
                                         (int)fn->name.len, fn->name.data);
                    }
                    if (fn->type_param_count > 0) {
                        QudsType *targs = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, fn->type_param_count);
                        if (e->as.call.type_arg_count > 0) {
                            for (size_t i = 0; i < e->as.call.type_arg_count && i < fn->type_param_count; i++) {
                                targs[i] = resolve_type_ref(s, &e->as.call.type_args[i]);
                            }
                            fn = instantiate_func(s, fn, targs, e->as.call.type_arg_count, e->span);
                        } else {
                            for (size_t i = 0; i < fn->type_param_count; i++) targs[i] = quds_type_primitive(TY_UNKNOWN);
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
                        if (!fn) { e->type = quds_type_primitive(TY_ERROR); return e->type; }
                    }
                    if (!fn->is_noalloc && !fn->is_extern) check_noalloc_violation(s, e->span, "calling non-@noalloc function");
                    e->as.call.resolved_func = fn;
                    check_call_args_against_params(s, e, fn->name.data, fn->params, fn->param_count, NULL, 0);
                    e->type = fn->is_async ? quds_type_future(s->arena, fn->resolved_return_type)
                                           : fn->resolved_return_type;
                    return e->type;
                }
                QudsValueClassDecl *vc = find_vclass_in_mod(s->prog, sema_cur_mod(s), callee->as.ident.name);
                QudsClassDecl *cls_alias = NULL;
                if (!vc) {
                    QudsTypeAliasDecl *ta = find_type_alias(s->prog, callee->as.ident.name);
                    if (ta) {
                        QudsType tt = resolve_type_ref(s, &ta->target);
                        if (tt.kind == TY_VALUE_CLASS) vc = tt.vclass;
                        else if (tt.kind == TY_CLASS) cls_alias = tt.cls;
                    }
                }
                if (vc) {
                    check_decl_visibility(s, vc->mod_id, vc->is_pub, vc->is_private, vc->name, e->span);
                    if (vc->type_param_count > 0) {
                        QudsType *targs = QUDS_ARENA_NEW_ARRAY(s->arena, QudsType, vc->type_param_count);
                        if (e->as.call.type_arg_count > 0) {
                            for (size_t i = 0; i < e->as.call.type_arg_count && i < vc->type_param_count; i++) {
                                targs[i] = resolve_type_ref(s, &e->as.call.type_args[i]);
                            }
                            vc = instantiate_vclass(s, vc, targs, e->as.call.type_arg_count, e->span);
                        } else {
                            for (size_t i = 0; i < vc->type_param_count; i++) targs[i] = quds_type_primitive(TY_UNKNOWN);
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
                        if (!vc) { e->type = quds_type_primitive(TY_ERROR); return e->type; }
                    }
                    e->as.call.resolved_ctor = vc;
                    check_call_args_against_params(s, e, vc->name.data, NULL, 0, vc->fields, vc->field_count);
                    e->type = quds_type_vclass(vc);
                    return e->type;
                }
                QudsClassDecl *cls = cls_alias ? cls_alias : find_class_in_mod(s->prog, sema_cur_mod(s), callee->as.ident.name);
                if (cls) {
                    check_decl_visibility(s, cls->mod_id, cls->is_pub, cls->is_private, cls->name, e->span);
                    check_noalloc_violation(s, e->span, "heap class allocation");
                    cls = specialize_class(s, cls, e->as.call.type_args, e->as.call.type_arg_count, e->span);
                    if (!cls) return e->type = quds_type_primitive(TY_ERROR);
                    e->as.call.resolved_class_ctor = cls;
                    check_call_args_against_params(s, e, cls->name.data, NULL, 0, cls->fields, cls->field_count);
                    e->type = quds_type_class(cls);
                    return e->type;
                }
                int vidx = -1;
                QudsSealedDecl *sd = find_sealed_variant_in_mod(s->prog, sema_cur_mod(s), callee->as.ident.name, &vidx);
                if (sd) {
                    check_decl_visibility(s, sd->mod_id, sd->is_pub, sd->is_private, sd->name, e->span);
                    e->as.call.resolved_sealed = sd;
                    e->as.call.resolved_variant_idx = vidx;
                    check_call_args_against_params(s, e, sd->variants[vidx].name.data, NULL, 0,
                                                   sd->variants[vidx].fields, sd->variants[vidx].field_count);
                    e->type = quds_type_sealed(sd);
                    return e->type;
                }
                quds_diag_errorf(s->diags, callee->span, "E209",
                                 "undefined function or type '%.*s'",
                                 (int)callee->as.ident.name.len, callee->as.ident.name.data);
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            QudsType ct = check_expr(s, callee, quds_type_primitive(TY_UNKNOWN));
            if (ct.kind == TY_CFN && ct.fn_type) {
                if (s->unsafe_depth == 0) {
                    quds_diag_errorf(s->diags, e->span, "E261",
                                     "calling raw C function pointer requires an 'unsafe:' block");
                }
                QudsFuncType *ft = ct.fn_type;
                if (e->as.call.arg_count != ft->param_count) {
                    quds_diag_errorf(s->diags, e->span, "E212",
                                     "CFn expects %zu arguments, got %zu", ft->param_count, e->as.call.arg_count);
                } else {
                    for (size_t i = 0; i < e->as.call.arg_count; i++) {
                        check_expr(s, e->as.call.args[i].value, ft->param_types[i]);
                        if (!check_assignable(s, e->as.call.args[i].value, ft->param_types[i])) {
                            quds_diag_errorf(s->diags, e->as.call.args[i].span, "E214",
                                             "CFn argument type mismatch");
                        }
                    }
                }
                e->as.call.is_cfn_call = true;
                e->type = *ft->ret_type;
                return e->type;
            }
            quds_diag_errorf(s->diags, callee->span, "E209", "expression is not callable");
            e->type = quds_type_primitive(TY_ERROR);
            return e->type;
        }
        case EXPR_AWAIT: {
            QudsType ft = check_expr(s, e->as.await_expr.inner, quds_type_primitive(TY_UNKNOWN));
            if (ft.kind == TY_ERROR) { e->type = ft; return ft; }
            if (ft.kind != TY_FUTURE || !ft.elem) {
                quds_diag_errorf(s->diags, e->span, "E273", "'await' requires a Future<T>, got '%s'", quds_type_name(ft));
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->type = *ft.elem;
            return e->type;
        }
        case EXPR_SPAWN: {
            QudsType ct = check_expr(s, e->as.spawn_expr.closure, quds_type_primitive(TY_UNKNOWN));
            if (ct.kind != TY_ERROR &&
                (ct.kind != TY_FUNC || !ct.fn_type || ct.fn_type->param_count != 0 ||
                 ct.fn_type->ret_type->kind != TY_I64)) {
                quds_diag_errorf(s->diags, e->span, "E272", "'spawn' requires a zero-arg closure '() -> int'");
            }
            e->type = quds_type_primitive(TY_TASK);
            return e->type;
        }
        case EXPR_IF: {
            QudsType ct = check_expr(s, e->as.if_expr.cond, quds_type_primitive(TY_BOOL));
            if (ct.kind != TY_BOOL && ct.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, e->as.if_expr.cond->span, "E217", "if-expression condition must be 'bool'");
            }
            QudsType tt = check_expr(s, e->as.if_expr.then_expr, expected_hint);
            QudsType et = check_expr(s, e->as.if_expr.else_expr, tt.kind != TY_UNKNOWN ? tt : expected_hint);
            if (tt.kind == TY_ERROR || et.kind == TY_ERROR) { e->type = quds_type_primitive(TY_ERROR); return e->type; }
            if (!quds_type_eq(tt, et)) {
                if (check_assignable(s, e->as.if_expr.else_expr, tt)) et = e->as.if_expr.else_expr->type;
                else if (check_assignable(s, e->as.if_expr.then_expr, et)) tt = e->as.if_expr.then_expr->type;
            }
            if (!quds_type_eq(tt, et)) {
                quds_diag_errorf(s->diags, e->span, "E218", "if-expression branches must have the same type");
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->type = tt;
            return e->type;
        }
    }
    return quds_type_primitive(TY_ERROR);
}

/* `for f in fields_of<T>():` is unrolled at compile time: one scoped copy of the body
 * per field of T, each checked with `f` bound to that field's descriptor. The loop
 * becomes `when true:` holding `if true:` blocks, so codegen emits straight-line code. */
static bool check_fields_of_unroll(Sema *s, QudsStmt *st) {
    QudsExpr *itx = st->as.for_in.iterable;
    Ctfe cx;
    ctfe_init(&cx, s, itx->span);
    QudsType t;
    bool ok = ctfe_resolve_type_arg(&cx, itx, &t);
    ctfe_free(&cx);
    if (!ok) {
        quds_diag_errorf(s->diags, itx->span, "E282", "fields_of expects a type: fields_of<T>()");
        return false;
    }
    const QudsFieldDecl *fields = NULL;
    size_t n = reflect_field_count(t, &fields);
    if (n == (size_t)-1) {
        quds_diag_errorf(s->diags, itx->span, "E282", "fields_of<T>() requires a class or value class, got '%s'", quds_type_name(t));
        return false;
    }
    if (s->reflect_count >= SEMA_MAX_REFLECT) {
        quds_diag_errorf(s->diags, itx->span, "E282", "fields_of loops nested too deeply");
        return false;
    }
    QudsBlock body = st->as.for_in.body;
    QudsStmt **copies = QUDS_ARENA_NEW_ARRAY(s->arena, QudsStmt *, n ? n : 1);
    int saved_loop_depth = s->loop_depth;
    s->loop_depth = 0; /* break/continue cannot target the unrolled loop */
    for (size_t i = 0; i < n; i++) {
        QudsStmt *blk = QUDS_ARENA_NEW(s->arena, QudsStmt);
        memset(blk, 0, sizeof(*blk));
        blk->kind = STMT_IF;
        blk->span = st->span;
        QudsIfBranch *br = QUDS_ARENA_NEW(s->arena, QudsIfBranch);
        memset(br, 0, sizeof(*br));
        QudsExpr *tru = QUDS_ARENA_NEW(s->arena, QudsExpr);
        memset(tru, 0, sizeof(*tru));
        tru->kind = EXPR_BOOL;
        tru->as.bool_val = true;
        tru->type = quds_type_primitive(TY_BOOL);
        tru->span = st->span;
        br->cond = tru;
        br->body = clone_block(s->arena, body);
        br->span = st->span;
        blk->as.if_stmt.branches = br;
        blk->as.if_stmt.branch_count = 1;
        s->reflect[s->reflect_count].var = st->as.for_in.var_name;
        s->reflect[s->reflect_count].field = &fields[i];
        s->reflect[s->reflect_count].index = (int)i;
        s->reflect_count++;
        push_scope(s);
        check_block(s, &br->body);
        pop_scope(s);
        s->reflect_count--;
        copies[i] = blk;
    }
    s->loop_depth = saved_loop_depth;
    QudsExpr *tru = QUDS_ARENA_NEW(s->arena, QudsExpr);
    memset(tru, 0, sizeof(*tru));
    tru->kind = EXPR_BOOL;
    tru->as.bool_val = true;
    tru->type = quds_type_primitive(TY_BOOL);
    tru->span = st->span;
    st->kind = STMT_WHEN;
    memset(&st->as.when_stmt, 0, sizeof(st->as.when_stmt));
    st->as.when_stmt.cond = tru;
    st->as.when_stmt.then_body.stmts = copies;
    st->as.when_stmt.then_body.count = n;
    st->as.when_stmt.then_body.span = body.span;
    st->as.when_stmt.resolved_branch = 1;
    return false;
}

static bool check_stmt(Sema *s, QudsStmt *st) {
    switch (st->kind) {
        case STMT_BINDING: {
            QudsType hint = quds_type_primitive(TY_UNKNOWN);
            if (st->as.binding.has_type) hint = resolve_type_ref(s, &st->as.binding.type_ref);
            Symbol *existing_local = scope_find_local(s->scope, st->as.binding.name);
            Symbol *existing_any = scope_find_any(s->scope, st->as.binding.name);
            QudsConstDecl *existing_static = NULL;
            int existing_cls_field = -1;
            int existing_vc_field = -1;
            if (st->as.binding.is_bare && existing_any == NULL) {
                if (s->cur_func && s->cur_func->owner_class) {
                    existing_cls_field = find_class_field_index(s->cur_func->owner_class, st->as.binding.name);
                } else if (s->cur_func && s->cur_func->owner_vclass && s->cur_func->is_prop_setter) {
                    existing_vc_field = find_vclass_field_index(s->cur_func->owner_vclass, st->as.binding.name);
                }
                if (existing_cls_field < 0 && existing_vc_field < 0) {
                    QudsConstDecl *cd = find_const_in_mod(s->prog, sema_cur_mod(s), st->as.binding.name);
                    if (cd && cd->is_static_var) existing_static = cd;
                }
            }
            if (st->as.binding.is_bare && existing_any != NULL && existing_any->is_mutable) hint = existing_any->type;
            else if (existing_cls_field >= 0) hint = s->cur_func->owner_class->fields[existing_cls_field].type_ref.resolved;
            else if (existing_vc_field >= 0) hint = s->cur_func->owner_vclass->fields[existing_vc_field].type_ref.resolved;
            else if (existing_static != NULL) hint = existing_static->resolved_type;

            QudsType init_t = check_expr(s, st->as.binding.init, hint);
            if (st->as.binding.is_const && !is_const_expr(st->as.binding.init) && init_t.kind != TY_ERROR) {
                Ctfe cx;
                CtfeVal cv;
                QudsExpr *lit = NULL;
                char merr[512];
                merr[0] = '\0';
                QudsType lt = st->as.binding.has_type ? hint : init_t;
                if (ctfe_eval_root(s, st->as.binding.init, &cx, &cv)) {
                    lit = ctfe_materialize(s, &cv, lt, st->as.binding.init->span, merr, sizeof(merr));
                } else {
                    snprintf(merr, sizeof(merr), "%s", cx.err);
                }
                if (lit) {
                    st->as.binding.init = lit;
                } else {
                    quds_diag_errorf(s->diags, st->as.binding.init->span, cx.limit_hit ? "E281" : "E220",
                                     "'const' requires a compile-time constant initializer: %s", merr);
                }
            }
            if (st->as.binding.has_type) {
                if (!check_assignable(s, st->as.binding.init, hint)) {
                    quds_diag_errorf(s->diags, st->span, "E221",
                                     "type mismatch for '%.*s': declared '%s', initialized with '%s'",
                                     (int)st->as.binding.name.len, st->as.binding.name.data,
                                     quds_type_name(hint), quds_type_name(init_t));
                }
                init_t = hint;
            }

            if (st->as.binding.is_bare && (existing_cls_field >= 0 || existing_vc_field >= 0)) {
                QudsFieldDecl *fd = (existing_cls_field >= 0)
                    ? &s->cur_func->owner_class->fields[existing_cls_field]
                    : &s->cur_func->owner_vclass->fields[existing_vc_field];
                if (existing_cls_field >= 0 && !fd->is_var) {
                    quds_diag_errorf(s->diags, st->span, "E223",
                                     "cannot reassign immutable field '%.*s' (declare with 'var' to mutate)",
                                     (int)st->as.binding.name.len, st->as.binding.name.data);
                } else if (!check_assignable(s, st->as.binding.init, fd->type_ref.resolved)) {
                    quds_diag_errorf(s->diags, st->span, "E222", "assignment type mismatch");
                }
                st->as.binding.resolved_as_assign = true;
                st->as.binding.sym_id = 0;
                st->as.binding.target_is_mut_param = false;
                st->as.binding.target_is_class_field = true;
                st->as.binding.resolved_type = fd->type_ref.resolved;
                st->as.binding.mem_tier = quds_type_needs_drop(fd->type_ref.resolved) ? MEM_OWNED : MEM_STACK;
                return false;
            }

            if (st->as.binding.is_bare && existing_static != NULL) {
                check_decl_visibility(s, existing_static->mod_id, existing_static->is_pub,
                                      existing_static->is_private, existing_static->name, st->span);
                if (!check_assignable(s, st->as.binding.init, existing_static->resolved_type)) {
                    quds_diag_errorf(s->diags, st->span, "E222", "assignment type mismatch");
                }
                st->as.binding.resolved_as_assign = true;
                st->as.binding.sym_id = existing_static->sym_id;
                st->as.binding.target_is_mut_param = false;
                st->as.binding.resolved_type = existing_static->resolved_type;
                st->as.binding.mem_tier = MEM_STACK;
                return false;
            }

            if (st->as.binding.is_bare && existing_any != NULL) {
                if (existing_any->is_mutable) {
                    if (!check_assignable(s, st->as.binding.init, existing_any->type)) {
                        quds_diag_errorf(s->diags, st->span, "E222", "assignment type mismatch");
                    }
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
                                 "cannot reassign immutable binding '%.*s'",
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
                                 "binding '%.*s' shadows an outer binding; use 'shadow' (QUDS-090)",
                                 (int)st->as.binding.name.len, st->as.binding.name.data);
                return false;
            }
            if (init_t.kind == TY_VOID) {
                quds_diag_errorf(s->diags, st->span, "E226", "cannot bind 'void' expression");
            }

            QudsMemTier tier = quds_type_needs_drop(init_t) ? MEM_OWNED : MEM_STACK;
            if (init_t.kind == TY_CLASS || init_t.kind == TY_INTERFACE) tier = MEM_RC;
            if (init_t.kind == TY_ARENA) tier = MEM_ARENA;
            Symbol *sym = scope_add(s, st->as.binding.name, init_t, st->as.binding.is_var, false, false,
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
            bool is_imm = false;
            if (!is_mutable_lvalue(s, target, &is_imm)) {
                if (is_imm) {
                    quds_diag_errorf(s->diags, target->span, "E223", "cannot mutate immutable binding, constant, or field");
                } else {
                    quds_diag_errorf(s->diags, target->span, "E227", "invalid assignment target");
                }
            } else if (target->kind == EXPR_FIELD && target->as.field.resolved_prop_setter) {
                QudsFuncDecl *ps = target->as.field.resolved_prop_setter;
                if (!ps->is_noalloc) check_noalloc_violation(s, st->span, "calling non-@noalloc property setter");
                if (st->as.assign.op != ASSIGN_EQ && !target->as.field.resolved_prop_getter) {
                    quds_diag_errorf(s->diags, st->span, "E228", "compound assignment on property requires a 'get' accessor");
                }
                tt = ps->params[0].type_ref.resolved;
            } else if (target->kind == EXPR_IDENT && !target->as.ident.is_class_field_of_self && !target->as.ident.resolved_const) {
                Symbol *sym = scope_find_any(s->scope, target->as.ident.name);
                if (sym && st->as.assign.op == ASSIGN_ADD && tt.kind == TY_STRING && vt.kind == TY_STRING) {
                    check_noalloc_violation(s, st->span, "String += concatenation");
                    st->as.assign.is_perceus_string_reuse = true;
                    sym->mem_tier = MEM_REUSED;
                }
            }
            if (st->as.assign.op != ASSIGN_EQ && !st->as.assign.is_perceus_string_reuse) {
                bool is_prop_str_add = (target->kind == EXPR_FIELD && target->as.field.resolved_prop_setter &&
                                        st->as.assign.op == ASSIGN_ADD && tt.kind == TY_STRING && vt.kind == TY_STRING);
                if (is_prop_str_add) {
                    check_noalloc_violation(s, st->span, "String += concatenation");
                } else if (tt.kind != TY_ERROR && !quds_type_is_numeric(tt)) {
                    quds_diag_errorf(s->diags, st->span, "E228", "compound assignment requires numeric type");
                }
                if (st->as.assign.op == ASSIGN_MOD && tt.kind != TY_ERROR && !quds_type_is_int(tt)) {
                    quds_diag_errorf(s->diags, st->span, "E228", "'%%=' requires integer type");
                }
            }
            if (!check_assignable(s, st->as.assign.value, tt)) {
                quds_diag_errorf(s->diags, st->span, "E222", "cannot assign '%s' to '%s'",
                                 quds_type_name(vt), quds_type_name(tt));
            }
            return false;
        }
        case STMT_WHEN: {
            bool taken = false;
            if (!eval_when_cond(s, st->as.when_stmt.cond, &taken)) {
                quds_diag_errorf(s->diags, st->as.when_stmt.cond ? st->as.when_stmt.cond->span : st->span, "E220",
                                 "compile-time 'when' condition must use os, arch, freestanding, debug, release, or bool constants");
                st->as.when_stmt.resolved_branch = 0;
                return false;
            }
            if (taken) {
                st->as.when_stmt.resolved_branch = 1;
                return check_block(s, &st->as.when_stmt.then_body);
            } else if (st->as.when_stmt.has_else) {
                st->as.when_stmt.resolved_branch = 2;
                return check_block(s, &st->as.when_stmt.else_body);
            }
            st->as.when_stmt.resolved_branch = 0;
            return false;
        }
        case STMT_IF: {
            bool has_else = false, all_return = true;
            for (size_t i = 0; i < st->as.if_stmt.branch_count; i++) {
                QudsIfBranch *br = &st->as.if_stmt.branches[i];
                if (br->cond) {
                    QudsType ct = check_expr(s, br->cond, quds_type_primitive(TY_BOOL));
                    if (ct.kind != TY_BOOL && ct.kind != TY_ERROR) quds_diag_errorf(s->diags, br->cond->span, "E217", "if condition must be 'bool'");
                } else has_else = true;
                push_scope(s);
                if (!check_block(s, &br->body)) all_return = false;
                pop_scope(s);
            }
            return has_else && all_return;
        }
        case STMT_IF_LET: {
            QudsType ot = check_expr(s, st->as.if_let.opt_expr, quds_type_primitive(TY_UNKNOWN));
            QudsType inner = quds_type_primitive(TY_ERROR);
            if (ot.kind == TY_OPTIONAL && ot.elem) inner = *ot.elem;
            else if (ot.kind != TY_ERROR) quds_diag_errorf(s->diags, st->as.if_let.opt_expr->span, "E217", "'if let' requires Optional<T>");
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
        case STMT_MATCH: {
            bool all_ret = false;
            check_match_arms(s, st->as.match_stmt.subject, st->as.match_stmt.arms,
                             st->as.match_stmt.arm_count, false, quds_type_primitive(TY_VOID), st->span, &all_ret);
            return all_ret;
        }
        case STMT_WHILE: {
            QudsType ct = check_expr(s, st->as.while_stmt.cond, quds_type_primitive(TY_BOOL));
            if (ct.kind != TY_BOOL && ct.kind != TY_ERROR) quds_diag_errorf(s->diags, st->as.while_stmt.cond->span, "E217", "while condition must be 'bool'");
            s->loop_depth++; push_scope(s);
            check_block(s, &st->as.while_stmt.body);
            pop_scope(s); s->loop_depth--;
            return false;
        }
        case STMT_FOR_RANGE: {
            QudsType st_t = check_expr(s, st->as.for_range.start, quds_type_primitive(TY_I64));
            QudsType en_t = check_expr(s, st->as.for_range.end, quds_type_primitive(TY_I64));
            if (st_t.kind != TY_ERROR && !quds_type_is_int(st_t)) quds_diag_errorf(s->diags, st->as.for_range.start->span, "E230", "range start must be integer");
            if (en_t.kind != TY_ERROR && !quds_type_is_int(en_t)) quds_diag_errorf(s->diags, st->as.for_range.end->span, "E230", "range end must be integer");
            if (st->as.for_range.step) {
                QudsType step_t = check_expr(s, st->as.for_range.step, quds_type_primitive(TY_I64));
                if (step_t.kind != TY_ERROR && !quds_type_is_int(step_t)) quds_diag_errorf(s->diags, st->as.for_range.step->span, "E230", "range step must be integer");
                int64_t step_val = 0;
                if (eval_const_int(st->as.for_range.step, &step_val) && step_val == 0) {
                    quds_diag_errorf(s->diags, st->as.for_range.step->span, "E231", "range step cannot be 0 (QUDS-006)");
                }
            }
            s->loop_depth++; push_scope(s);
            Symbol *ivar = scope_add(s, st->as.for_range.var_name, quds_type_primitive(TY_I64),
                                     false, false, false, false, false, MEM_STACK, st->span);
            st->as.for_range.sym_id = ivar->sym_id;
            check_block(s, &st->as.for_range.body);
            pop_scope(s); s->loop_depth--;
            return false;
        }
        case STMT_FOR_IN: {
            QudsExpr *itx = st->as.for_in.iterable;
            if (itx->kind == EXPR_CALL && itx->as.call.callee->kind == EXPR_IDENT &&
                quds_sv_eq_cstr(itx->as.call.callee->as.ident.name, "fields_of") &&
                !find_top_func_scoped(s, itx->as.call.callee->as.ident.name)) {
                return check_fields_of_unroll(s, st);
            }
            QudsType it = check_expr(s, st->as.for_in.iterable, quds_type_primitive(TY_UNKNOWN));
            QudsType elem = quds_type_primitive(TY_ERROR);
            if ((it.kind == TY_LIST || it.kind == TY_ARRAY || it.kind == TY_SLICE) && it.elem) elem = *it.elem;
            else if (it.kind != TY_ERROR) quds_diag_errorf(s->diags, st->as.for_in.iterable->span, "E230", "'for ... in' expects List<T>, [T; N], or Slice<T>");
            s->loop_depth++; push_scope(s);
            Symbol *v = scope_add(s, st->as.for_in.var_name, elem, false, false, false, false, false,
                                  quds_type_needs_drop(elem) ? MEM_BORROWED : MEM_STACK, st->span);
            st->as.for_in.sym_id = v->sym_id;
            st->as.for_in.elem_type = elem;
            check_block(s, &st->as.for_in.body);
            pop_scope(s); s->loop_depth--;
            return false;
        }
        case STMT_REPEAT: {
            QudsType ct = check_expr(s, st->as.repeat_stmt.count, quds_type_primitive(TY_I64));
            if (ct.kind != TY_ERROR && !quds_type_is_int(ct)) quds_diag_errorf(s->diags, st->as.repeat_stmt.count->span, "E230", "repeat count must be integer");
            s->loop_depth++; push_scope(s);
            check_block(s, &st->as.repeat_stmt.body);
            pop_scope(s); s->loop_depth--;
            return false;
        }
        case STMT_DEFER:
            push_scope(s);
            check_block(s, &st->as.defer_stmt.body);
            pop_scope(s);
            return false;
        case STMT_UNSAFE: {
            s->unsafe_depth++;
            push_scope(s);
            bool ret = check_block(s, &st->as.unsafe_stmt.body);
            pop_scope(s);
            s->unsafe_depth--;
            return ret;
        }
        case STMT_ASM: {
            if (s->unsafe_depth == 0) {
                quds_diag_errorf(s->diags, st->span, "E261",
                                 "inline asm(...) requires an 'unsafe:' block");
            }
            for (size_t i = 0; i < st->as.asm_stmt.output_count; i++) {
                QudsAsmOperand *op = &st->as.asm_stmt.outputs[i];
                QudsType ot = check_expr(s, op->expr, quds_type_primitive(TY_UNKNOWN));
                bool is_imm = false;
                if (!is_mutable_lvalue(s, op->expr, &is_imm)) {
                    if (is_imm) {
                        quds_diag_errorf(s->diags, op->expr->span, "E223",
                                         "cannot write asm output to immutable binding");
                    } else {
                        quds_diag_errorf(s->diags, op->expr->span, "E261",
                                         "asm out(...) operand requires a mutable variable or storage location");
                    }
                }
                if (ot.kind != TY_ERROR && !quds_type_is_numeric(ot) &&
                    ot.kind != TY_BOOL && ot.kind != TY_PTR) {
                    quds_diag_errorf(s->diags, op->expr->span, "E206",
                                     "asm out(...) operand must be a scalar or Ptr<T>, got '%s'",
                                     quds_type_name(ot));
                }
            }
            for (size_t i = 0; i < st->as.asm_stmt.input_count; i++) {
                QudsAsmOperand *op = &st->as.asm_stmt.inputs[i];
                QudsType it = check_expr(s, op->expr, quds_type_primitive(TY_UNKNOWN));
                if (it.kind != TY_ERROR && !quds_type_is_numeric(it) &&
                    it.kind != TY_BOOL && it.kind != TY_PTR) {
                    quds_diag_errorf(s->diags, op->expr->span, "E206",
                                     "asm in(...) operand must be a scalar or Ptr<T>, got '%s'",
                                     quds_type_name(it));
                }
            }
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
        case STMT_TASK_GROUP: {
            push_scope(s);
            Symbol *sym = scope_add(s, st->as.task_group.var_name, quds_type_primitive(TY_TASK_GROUP),
                                    false, false, false, false, false, MEM_OWNED, st->span);
            st->as.task_group.sym_id = sym->sym_id;
            bool ret = check_block(s, &st->as.task_group.body);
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
            if (inferred_err.kind == TY_UNKNOWN) inferred_err = quds_type_primitive(TY_STRING);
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
                    quds_diag_errorf(s->diags, st->span, "E232", "missing return value");
                }
            } else {
                QudsType got = check_expr(s, st->as.ret.value, expected);
                if (expected.kind == TY_VOID) quds_diag_errorf(s->diags, st->span, "E232", "void function cannot return a value");
                else if (!check_assignable(s, st->as.ret.value, expected)) {
                    quds_diag_errorf(s->diags, st->span, "E232", "return type mismatch: expected '%s', got '%s'",
                                     quds_type_name(expected), quds_type_name(got));
                }
            }
            return true;
        }
        case STMT_BREAK:
        case STMT_CONTINUE:
            if (s->loop_depth == 0) quds_diag_errorf(s->diags, st->span, "E233", "break/continue only allowed inside a loop");
            return false;
        case STMT_PRINT: {
            QudsType vt = check_expr(s, st->as.print_stmt.value, quds_type_primitive(TY_UNKNOWN));
            if (vt.kind == TY_VOID) quds_diag_errorf(s->diags, st->span, "E234", "cannot print 'void' expression");
            return false;
        }
        case STMT_PANIC: {
            QudsType vt = check_expr(s, st->as.panic_stmt.value, quds_type_primitive(TY_STRING));
            if (vt.kind != TY_STRING && vt.kind != TY_ERROR) quds_diag_errorf(s->diags, st->span, "E235", "panic message must be 'String'");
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

static void check_func_param_defaults(Sema *s, QudsFuncDecl *fn) {
    if (!fn) return;
    uint32_t saved_mod = s->cur_mod_id;
    QudsFuncDecl *saved_fn = s->cur_func;
    Scope *saved_scope = s->scope;
    Scope *root = s->scope;
    while (root && root->parent) root = root->parent;
    s->cur_mod_id = fn->mod_id;
    s->cur_func = NULL;
    s->scope = root;
    for (size_t p = 0; p < fn->param_count; p++) {
        if (!fn->params[p].default_expr) continue;
        if (fn->params[p].is_mut) {
            quds_diag_errorf(s->diags, fn->params[p].span, "E215",
                             "'mut' parameter '%.*s' cannot have a default value",
                             (int)fn->params[p].name.len, fn->params[p].name.data);
        }
        QudsType expected = fn->params[p].type_ref.resolved;
        QudsType got = check_expr(s, fn->params[p].default_expr, expected);
        if (!check_assignable(s, fn->params[p].default_expr, expected)) {
            quds_diag_errorf(s->diags, fn->params[p].default_expr->span, "E214",
                             "default value type mismatch for parameter '%.*s': expected '%s', got '%s'",
                             (int)fn->params[p].name.len, fn->params[p].name.data,
                             quds_type_name(expected), quds_type_name(got));
        }
    }
    s->scope = saved_scope;
    s->cur_func = saved_fn;
    s->cur_mod_id = saved_mod;
}

static void check_func_body(Sema *s, QudsFuncDecl *fn) {
    if (fn->is_checked || fn->is_signature_only) return;
    fn->is_checked = true;
    s->cur_func = fn;
    s->loop_depth = 0;
    s->unsafe_depth = 0;
    push_scope(s);

    if (fn->owner_class) {
        QudsType st = quds_type_class(fn->owner_class);
        Symbol *self_sym = scope_add(s, quds_sv_from_cstr("self"), st, false, false, false, false, false, MEM_BORROWED, fn->span);
        fn->self_sym_id = self_sym->sym_id;
    } else if (fn->owner_vclass) {
        QudsType st = quds_type_vclass(fn->owner_vclass);
        bool mut_self = fn->is_prop_setter;
        Symbol *self_sym = scope_add(s, quds_sv_from_cstr("self"), st, mut_self, mut_self, false, false, false,
                                     (mut_self || quds_type_needs_drop(st)) ? MEM_BORROWED : MEM_STACK, fn->span);
        fn->self_sym_id = self_sym->sym_id;
    } else if (fn->is_extension) {
        QudsType st = fn->ext_receiver_type;
        Symbol *self_sym = scope_add(s, quds_sv_from_cstr("self"), st, false, false, false, false, false,
                                     quds_type_needs_drop(st) ? MEM_BORROWED : MEM_STACK, fn->span);
        fn->self_sym_id = self_sym->sym_id;
    }

    fn->param_sym_ids = QUDS_ARENA_NEW_ARRAY(s->arena, uint32_t, fn->param_count ? fn->param_count : 1);
    for (size_t i = 0; i < fn->param_count; i++) {
        if (scope_find_local(s->scope, fn->params[i].name)) {
            quds_diag_errorf(s->diags, fn->params[i].span, "E224", "duplicate parameter");
            continue;
        }
        QudsType pt = fn->params[i].type_ref.resolved;
        QudsMemTier tier = MEM_STACK;
        if (fn->params[i].is_take) tier = quds_type_needs_drop(pt) ? MEM_OWNED : MEM_STACK;
        else if (fn->params[i].is_mut || quds_type_needs_drop(pt)) tier = MEM_BORROWED;
        fn->params[i].mem_tier = tier;
        Symbol *sym = scope_add(s, fn->params[i].name, pt, fn->params[i].is_mut, fn->params[i].is_mut,
                                fn->params[i].is_take, false, false, tier, fn->params[i].span);
        fn->param_sym_ids[i] = sym->sym_id;
    }

    if (fn->is_naked && fn->is_async) {
        quds_diag_errorf(s->diags, fn->span, "E261", "@naked function cannot be async");
    }

    if (fn->is_expr_body) {
        QudsType hint = fn->has_return_type ? fn->resolved_return_type : quds_type_primitive(TY_UNKNOWN);
        QudsType body_t = check_expr(s, fn->expr_body, hint);
        if (fn->has_return_type) {
            if (!check_assignable(s, fn->expr_body, fn->resolved_return_type)) {
                quds_diag_errorf(s->diags, fn->expr_body->span, "E232",
                                 "expression body type '%s' does not match '%s'",
                                 quds_type_name(body_t), quds_type_name(fn->resolved_return_type));
            }
        } else fn->resolved_return_type = body_t;
    } else {
        bool all_paths_return = check_block(s, &fn->block_body);
        if (!fn->is_naked && fn->resolved_return_type.kind != TY_VOID &&
            fn->resolved_return_type.kind != TY_ERROR && !all_paths_return) {
            quds_diag_errorf(s->diags, fn->span, "E236",
                             "function '%.*s' must explicitly return '%s' on all code paths (QUDS-032)",
                             (int)fn->name.len, fn->name.data, quds_type_name(fn->resolved_return_type));
        }
    }

    pop_scope(s);
    s->cur_func = NULL;
}

static void validate_operator_arity(Sema *s, QudsFuncDecl *fn) {
    if (!fn->is_operator) return;
    if (fn->is_op_unary) {
        if (fn->param_count != 0) {
            quds_diag_errorf(s->diags, fn->span, "E206", "unary operator takes 0 parameters");
        }
    } else {
        if (fn->param_count != 1) {
            quds_diag_errorf(s->diags, fn->span, "E206",
                             fn->is_op_index ? "operator [] requires exactly 1 index parameter"
                                             : "binary operator requires exactly 1 right-hand parameter");
        }
    }
}

static bool eval_enum_val_expr(const QudsSealedDecl *sd, size_t up_to, const QudsExpr *e, int64_t *out, int depth) {
    if (!e || depth > 32) return false;
    switch (e->kind) {
        case EXPR_INT:
            *out = e->as.int_val;
            return true;
        case EXPR_IDENT:
            for (size_t i = 0; i < up_to; i++) {
                if (quds_sv_eq(sd->variants[i].name, e->as.ident.name)) {
                    *out = sd->variants[i].int_value;
                    return true;
                }
            }
            return false;
        case EXPR_FIELD:
            if (e->as.field.object && e->as.field.object->kind == EXPR_IDENT &&
                quds_sv_eq(e->as.field.object->as.ident.name, sd->name)) {
                for (size_t i = 0; i < up_to; i++) {
                    if (quds_sv_eq(sd->variants[i].name, e->as.field.field_name)) {
                        *out = sd->variants[i].int_value;
                        return true;
                    }
                }
            }
            return false;
        case EXPR_UNARY: {
            int64_t v = 0;
            if (!eval_enum_val_expr(sd, up_to, e->as.unary.operand, &v, depth + 1)) return false;
            if (e->as.unary.op == UNOP_NEG) { *out = -v; return true; }
            if (e->as.unary.op == UNOP_BITNOT) { *out = ~v; return true; }
            return false;
        }
        case EXPR_BINARY: {
            int64_t l = 0, r = 0;
            if (!eval_enum_val_expr(sd, up_to, e->as.binary.left, &l, depth + 1)) return false;
            if (!eval_enum_val_expr(sd, up_to, e->as.binary.right, &r, depth + 1)) return false;
            switch (e->as.binary.op) {
                case BINOP_ADD: *out = l + r; return true;
                case BINOP_SUB: *out = l - r; return true;
                case BINOP_MUL: *out = l * r; return true;
                case BINOP_BITOR: *out = l | r; return true;
                case BINOP_BITAND: *out = l & r; return true;
                case BINOP_BITXOR: *out = l ^ r; return true;
                case BINOP_SHL: *out = (r >= 0 && r < 63) ? (int64_t)((uint64_t)l << (uint64_t)r) : 0; return true;
                case BINOP_SHR: *out = (r >= 0 && r < 63) ? (l >> r) : 0; return true;
                default: return false;
            }
        }
        default:
            return false;
    }
}

static void resolve_enum_values(QudsSealedDecl *sd, QudsDiagList *diags) {
    if (!sd || !sd->is_enum) return;
    int64_t next_val = sd->is_flags ? 1 : 0;
    for (size_t v = 0; v < sd->variant_count; v++) {
        QudsVariantDecl *vd = &sd->variants[v];
        if (vd->has_value && vd->value_expr) {
            int64_t ev = 0;
            if (!eval_enum_val_expr(sd, v, vd->value_expr, &ev, 0)) {
                quds_diag_errorf(diags, vd->value_expr->span, "E241",
                                 "enum variant '%.*s.%.*s' value must be an integer constant expression",
                                 (int)sd->name.len, sd->name.data, (int)vd->name.len, vd->name.data);
                vd->int_value = next_val;
            } else {
                vd->int_value = ev;
            }
        } else {
            vd->int_value = next_val;
        }
        if (sd->is_flags) {
            int64_t cur_v = vd->int_value;
            if (cur_v <= 0) next_val = 1;
            else if ((cur_v & (cur_v - 1)) == 0) next_val = (int64_t)((uint64_t)cur_v << 1);
            else next_val = cur_v + 1;
        } else {
            next_val = vd->int_value + 1;
        }
    }
}

bool quds_sema_check(QudsProgram *prog, QudsArena *arena, QudsDiagList *diags) {
    Sema s;
    memset(&s, 0, sizeof(s));
    s.prog = prog;
    for (size_t i = 0; i < prog->class_count; i++) {
        QudsClassDecl *c = prog->classes[i];
        if (!c->type_param_count) continue;
        if (c->base_name.len || c->implements_count || c->cast_count || c->static_method_count)
            quds_diag_errorf(diags, c->span, "E200", "generic classes support fields and instance methods only");
        for (size_t f = 0; f < c->field_count; f++)
            if (c->fields[f].is_weak) quds_diag_errorf(diags, c->span, "E200", "weak generic fields unsupported");
    }
    s.arena = arena;
    s.diags = diags;
    push_scope(&s);

    /* Pass 0: Flatten compile-time top-level `when` blocks */
    flatten_top_whens(&s, prog);

    /* Pass 1: Interfaces, Sealed types, Value classes, Heap classes (signatures & fields) */
    for (size_t i = 0; i < prog->iface_count; i++) {
        QudsInterfaceDecl *ifc = prog->interfaces[i];
        s.cur_mod_id = ifc->mod_id;
        for (size_t m = 0; m < ifc->method_count; m++) {
            QudsFuncDecl *fn = ifc->methods[m];
            for (size_t p = 0; p < fn->param_count; p++) resolve_type_ref(&s, &fn->params[p].type_ref);
            fn->resolved_return_type = fn->has_return_type ? resolve_type_ref(&s, &fn->return_type_ref) : quds_type_primitive(TY_VOID);
        }
    }
    s.cur_mod_id = 0;

    for (size_t i = 0; i < prog->sealed_count; i++) {
        QudsSealedDecl *sd = prog->sealeds[i];
        s.cur_mod_id = sd->mod_id;
        if (sd->is_enum) resolve_enum_values(sd, diags);
        for (size_t v = 0; v < sd->variant_count; v++) {
            for (size_t f = 0; f < sd->variants[v].field_count; f++) {
                resolve_type_ref(&s, &sd->variants[v].fields[f].type_ref);
            }
        }
    }
    s.cur_mod_id = 0;

    for (size_t i = 0; i < prog->vclass_count; i++) {
        QudsValueClassDecl *vc = prog->vclasses[i];
        s.cur_mod_id = vc->mod_id;
        for (size_t j = 0; j < i; j++) {
            if (quds_sv_eq(prog->vclasses[j]->name, vc->name)) {
                quds_diag_errorf(diags, vc->span, "E240", "duplicate value class '%.*s'", (int)vc->name.len, vc->name.data);
            }
        }
        if (vc->type_param_count > 0) continue;
        for (size_t f = 0; f < vc->field_count; f++) resolve_type_ref(&s, &vc->fields[f].type_ref);
        for (size_t m = 0; m < vc->method_count; m++) {
            QudsFuncDecl *fn = vc->methods[m];
            for (size_t p = 0; p < fn->param_count; p++) resolve_type_ref(&s, &fn->params[p].type_ref);
            if (fn->has_return_type) fn->resolved_return_type = resolve_type_ref(&s, &fn->return_type_ref);
            else if (!fn->is_expr_body) fn->resolved_return_type = quds_type_primitive(TY_VOID);
            validate_operator_arity(&s, fn);
        }
        for (size_t smi = 0; smi < vc->static_method_count; smi++) {
            QudsFuncDecl *sm = vc->static_methods[smi];
            sm->mod_id = vc->mod_id;
            char mbuf[256];
            int mn = snprintf(mbuf, sizeof(mbuf), "st_vc_m%u_%.*s_%.*s", vc->mod_id,
                              (int)vc->name.len, vc->name.data, (int)sm->name.len, sm->name.data);
            if (mn > 0) sm->mangled_name = quds_sv_from_cstr(quds_arena_strdup(arena, mbuf, (size_t)mn));
            for (size_t p = 0; p < sm->param_count; p++) resolve_type_ref(&s, &sm->params[p].type_ref);
            if (sm->has_return_type) sm->resolved_return_type = resolve_type_ref(&s, &sm->return_type_ref);
            else if (sm->is_factory_init) { sm->resolved_return_type = quds_type_vclass(vc); sm->has_return_type = true; }
            else if (!sm->is_expr_body) sm->resolved_return_type = quds_type_primitive(TY_VOID);
        }
        resolve_and_validate_casts(&s, quds_type_vclass(vc), "cast_vc", vc->name, vc->mod_id,
                                   vc->casts, vc->cast_count);
    }
    for (size_t i = 0; i < prog->vclass_count; i++) {
        QudsValueClassDecl *vc = prog->vclasses[i];
        if (!vc->is_union || vc->type_param_count > 0) continue;
        for (size_t f = 0; f < vc->field_count; f++) {
            QudsType ft = vc->fields[f].type_ref.resolved;
            if (quds_type_needs_drop(ft)) {
                quds_diag_errorf(diags, vc->fields[f].span, "E222",
                                 "untagged union '%.*s' field '%.*s' cannot have managed/heap type '%s'",
                                 (int)vc->name.len, vc->name.data,
                                 (int)vc->fields[f].name.len, vc->fields[f].name.data,
                                 quds_type_name(ft));
            }
        }
    }
    s.cur_mod_id = 0;

    /* Resolve heap class base/implements/fields/methods */
    for (size_t i = 0; i < prog->class_count; i++) {
        QudsClassDecl *cls = prog->classes[i];
        if (cls->type_param_count) continue;
        s.cur_mod_id = cls->mod_id;
        if (cls->base_name.len > 0) {
            if (cls->base_mod_alias.len > 0) {
                uint32_t tmod = 0;
                if (find_mod_alias(prog, cls->mod_id, cls->base_mod_alias, &tmod)) {
                    cls->base_class = find_class_in_mod(prog, tmod, cls->base_name);
                }
            } else {
                cls->base_class = find_class(prog, cls->base_name);
            }
            if (cls->base_class && cls->base_class->type_param_count) cls->base_class = NULL;
            if (!cls->base_class) {
                quds_diag_errorf(diags, cls->span, "E200", "unknown base class '%.*s'", (int)cls->base_name.len, cls->base_name.data);
            }
        }
        if (cls->implements_count > 0) {
            cls->implements_ifaces = QUDS_ARENA_NEW_ARRAY(arena, QudsInterfaceDecl *, cls->implements_count);
            for (size_t k = 0; k < cls->implements_count; k++) {
                QudsInterfaceDecl *found_ifc = NULL;
                if (cls->implements_mod_aliases && cls->implements_mod_aliases[k].len > 0) {
                    uint32_t tmod = 0;
                    if (find_mod_alias(prog, cls->mod_id, cls->implements_mod_aliases[k], &tmod)) {
                        for (size_t j = 0; j < prog->iface_count; j++) {
                            if (prog->interfaces[j]->mod_id == tmod && quds_sv_eq(prog->interfaces[j]->name, cls->implements_names[k])) {
                                found_ifc = prog->interfaces[j];
                                break;
                            }
                        }
                    }
                } else {
                    found_ifc = find_interface(prog, cls->implements_names[k]);
                }
                cls->implements_ifaces[k] = found_ifc;
                if (!cls->implements_ifaces[k]) {
                    quds_diag_errorf(diags, cls->span, "E200", "unknown interface '%.*s'",
                                     (int)cls->implements_names[k].len, cls->implements_names[k].data);
                }
            }
        }
        for (size_t f = 0; f < cls->field_count; f++) {
            cls->fields[f].mod_id = cls->mod_id;
            QudsType ft = resolve_type_ref(&s, &cls->fields[f].type_ref);
            if (cls->fields[f].is_weak) {
                if (ft.kind == TY_OPTIONAL && ft.elem && ft.elem->kind == TY_CLASS) {
                    cls->fields[f].type_ref.resolved = quds_type_weak(ft.elem->cls);
                    register_mono_opt(&s, ft);
                } else if (ft.kind == TY_CLASS) {
                    cls->fields[f].type_ref.resolved = quds_type_weak(ft.cls);
                    register_mono_opt(&s, quds_type_optional(arena, ft));
                } else if (ft.kind != TY_WEAK && ft.kind != TY_ERROR) {
                    quds_diag_errorf(diags, cls->fields[f].span, "E200", "'weak' field must reference a heap class");
                }
            }
        }
        for (size_t m = 0; m < cls->method_count; m++) {
            QudsFuncDecl *fn = cls->methods[m];
            for (size_t p = 0; p < fn->param_count; p++) resolve_type_ref(&s, &fn->params[p].type_ref);
            if (fn->has_return_type) fn->resolved_return_type = resolve_type_ref(&s, &fn->return_type_ref);
            else if (!fn->is_expr_body) fn->resolved_return_type = quds_type_primitive(TY_VOID);
            validate_operator_arity(&s, fn);
        }
        for (size_t smi = 0; smi < cls->static_method_count; smi++) {
            QudsFuncDecl *sm = cls->static_methods[smi];
            sm->mod_id = cls->mod_id;
            char mbuf[256];
            int mn = snprintf(mbuf, sizeof(mbuf), "st_cls_m%u_%.*s_%.*s", cls->mod_id,
                              (int)cls->name.len, cls->name.data, (int)sm->name.len, sm->name.data);
            if (mn > 0) sm->mangled_name = quds_sv_from_cstr(quds_arena_strdup(arena, mbuf, (size_t)mn));
            for (size_t p = 0; p < sm->param_count; p++) resolve_type_ref(&s, &sm->params[p].type_ref);
            if (sm->has_return_type) sm->resolved_return_type = resolve_type_ref(&s, &sm->return_type_ref);
            else if (sm->is_factory_init) { sm->resolved_return_type = quds_type_class(cls); sm->has_return_type = true; }
            else if (!sm->is_expr_body) sm->resolved_return_type = quds_type_primitive(TY_VOID);
        }
        resolve_and_validate_casts(&s, quds_type_class(cls), "cast_cls", cls->name, cls->mod_id,
                                   cls->casts, cls->cast_count);
    }

    /* Resolve extend / augment blocks (methods, properties, operators, external casts) */
    for (size_t i = 0; i < prog->extend_count; i++) {
        QudsExtendDecl *ex = prog->extends[i];
        s.cur_mod_id = ex->mod_id;
        QudsType target_t = resolve_type_ref(&s, &ex->target_type);
        for (size_t m = 0; m < ex->method_count; m++) {
            QudsFuncDecl *fn = ex->methods[m];
            fn->mod_id = ex->mod_id;
            fn->is_extension = true;
            fn->ext_receiver_type = target_t;
            char mbuf[256];
            int mn = snprintf(mbuf, sizeof(mbuf), "ext_m%u_%zu_%zu_%.*s", ex->mod_id, i, m,
                              (int)fn->name.len, fn->name.data);
            if (mn > 0) fn->mangled_name = quds_sv_from_cstr(quds_arena_strdup(arena, mbuf, (size_t)mn));
            for (size_t p = 0; p < fn->param_count; p++) resolve_type_ref(&s, &fn->params[p].type_ref);
            if (fn->has_return_type) fn->resolved_return_type = resolve_type_ref(&s, &fn->return_type_ref);
            else if (!fn->is_expr_body) fn->resolved_return_type = quds_type_primitive(TY_VOID);
            validate_operator_arity(&s, fn);
        }
        if (ex->cast_count > 0) {
            char eprefix[64];
            snprintf(eprefix, sizeof(eprefix), "cast_ext_%zu", i);
            resolve_and_validate_casts(&s, target_t, eprefix, ex->target_type.name, ex->mod_id,
                                       ex->casts, ex->cast_count);
        }
    }
    s.cur_mod_id = 0;

    /* Flatten inherited fields from base classes onto subclasses (order-independent) */
    if (prog->class_count > 0) {
        QudsFieldDecl **own_fields = QUDS_ARENA_NEW_ARRAY(arena, QudsFieldDecl *, prog->class_count);
        size_t *own_counts = QUDS_ARENA_NEW_ARRAY(arena, size_t, prog->class_count);
        for (size_t i = 0; i < prog->class_count; i++) {
            own_fields[i] = prog->classes[i]->fields;
            own_counts[i] = prog->classes[i]->field_count;
        }
        for (size_t i = 0; i < prog->class_count; i++) {
            QudsClassDecl *cls = prog->classes[i];
            if (cls->type_param_count) continue;
            if (!cls->base_class) continue;
            size_t chain_idx[32];
            size_t depth = 0;
            for (QudsClassDecl *b = cls->base_class; b != NULL && depth < 32; b = b->base_class) {
                if (b == cls) {
                    quds_diag_errorf(diags, cls->span, "E200", "cyclic class inheritance for '%.*s'",
                                     (int)cls->name.len, cls->name.data);
                    depth = 0;
                    break;
                }
                size_t bi = 0;
                for (size_t k = 0; k < prog->class_count; k++) {
                    if (prog->classes[k] == b) { bi = k; break; }
                }
                chain_idx[depth++] = bi;
            }
            if (depth == 0) continue;
            size_t inherited = 0;
            for (size_t d = 0; d < depth; d++) inherited += own_counts[chain_idx[d]];
            if (inherited == 0) continue;
            size_t total = inherited + own_counts[i];
            QudsFieldDecl *merged = QUDS_ARENA_NEW_ARRAY(arena, QudsFieldDecl, total);
            size_t idx = 0;
            for (size_t d = depth; d > 0; d--) {
                size_t bi = chain_idx[d - 1];
                for (size_t f = 0; f < own_counts[bi]; f++) merged[idx++] = own_fields[bi][f];
            }
            for (size_t f = 0; f < own_counts[i]; f++) merged[idx++] = own_fields[i][f];
            cls->fields = merged;
            cls->field_count = total;
        }
    }

    /* Verify interface conformance */
    for (size_t i = 0; i < prog->class_count; i++) {
        QudsClassDecl *cls = prog->classes[i];
        if (cls->type_param_count) continue;
        for (size_t k = 0; k < cls->implements_count; k++) {
            QudsInterfaceDecl *ifc = cls->implements_ifaces[k];
            if (!ifc) continue;
            for (size_t m = 0; m < ifc->method_count; m++) {
                QudsFuncDecl *req = ifc->methods[m];
                QudsFuncDecl *impl = find_class_method(cls, req->name);
                if (!impl) {
                    quds_diag_errorf(diags, cls->span, "E262",
                                     "class '%.*s' does not implement required method '%.*s' of interface '%.*s'",
                                     (int)cls->name.len, cls->name.data,
                                     (int)req->name.len, req->name.data,
                                     (int)ifc->name.len, ifc->name.data);
                }
            }
        }
    }


    /* Extern "C" function signatures */
    for (size_t e = 0; e < prog->extern_count; e++) {
        s.cur_mod_id = prog->externs[e]->mod_id;
        for (size_t f = 0; f < prog->externs[e]->func_count; f++) {
            QudsFuncDecl *fn = prog->externs[e]->funcs[f];
            for (size_t p = 0; p < fn->param_count; p++) resolve_type_ref(&s, &fn->params[p].type_ref);
            fn->resolved_return_type = fn->has_return_type ? resolve_type_ref(&s, &fn->return_type_ref) : quds_type_primitive(TY_VOID);
        }
    }
    s.cur_mod_id = 0;

    /* Top-level consts and static vars (module-scoped, unique sym_id per declaration) */
    for (size_t i = 0; i < prog->const_count; i++) {
        QudsConstDecl *cd = prog->consts[i];
        s.cur_mod_id = cd->mod_id;
        for (size_t j = 0; j < i; j++) {
            if (!cd->is_static_assert && prog->consts[j]->mod_id == cd->mod_id && quds_sv_eq(prog->consts[j]->name, cd->name)) {
                quds_diag_errorf(diags, cd->span, "E242",
                                 cd->is_static_var ? "duplicate static var '%.*s'" : "duplicate constant '%.*s'",
                                 (int)cd->name.len, cd->name.data);
            }
        }
        QudsType hint = cd->has_type ? resolve_type_ref(&s, &cd->type_ref) : quds_type_primitive(TY_UNKNOWN);
        if (cd->is_static_assert || expr_has_call(prog, cd->mod_id, cd->init, 0)) {
            /* Needs function signatures (and possibly CTFE): checked after them, below. */
            cd->ctfe_deferred = true;
            cd->resolved_type = cd->is_static_assert ? quds_type_primitive(TY_VOID) : hint;
            cd->sym_id = ++s.next_sym_id;
            continue;
        }
        QudsType init_t = check_expr(&s, cd->init, hint);
        if (cd->has_type) {
            if (!check_assignable(&s, cd->init, hint)) {
                quds_diag_errorf(diags, cd->span, "E221",
                                 cd->is_static_var ? "static var type mismatch" : "const type mismatch");
            }
            init_t = hint;
        }
        if (cd->is_static_var) {
            bool is_opt_missing = (init_t.kind == TY_OPTIONAL && cd->init->kind == EXPR_NULL);
            if (!is_opt_missing && init_t.kind != TY_ERROR && quds_type_needs_drop(init_t)) {
                quds_diag_errorf(diags, cd->span, "E222",
                                 "static var '%.*s' cannot hold heap-managed type '%s' (use '%s?' initialized to 'missing' or a fixed-size type)",
                                 (int)cd->name.len, cd->name.data, quds_type_name(init_t), quds_type_name(init_t));
            } else if (!is_opt_missing && !is_static_init_expr(cd->init)) {
                quds_diag_errorf(diags, cd->init->span, "E220",
                                 "top-level 'static var' requires a compile-time constant initializer");
            }
        } else {
            if (!is_const_expr(cd->init)) {
                quds_diag_errorf(diags, cd->init->span, "E220", "top-level 'const' requires constant expression");
            }
        }
        cd->resolved_type = init_t;
        cd->sym_id = ++s.next_sym_id;
    }
    s.cur_mod_id = 0;

    /* Non-generic top-level function signatures (duplicate check scoped per module) */
    for (size_t i = 0; i < prog->func_count; i++) {
        QudsFuncDecl *fn = prog->funcs[i];
        s.cur_mod_id = fn->mod_id;
        for (size_t j = 0; j < i; j++) {
            if (prog->funcs[j]->mod_id == fn->mod_id && quds_sv_eq(prog->funcs[j]->name, fn->name)) {
                quds_diag_errorf(diags, fn->span, "E242", "duplicate function '%.*s'", (int)fn->name.len, fn->name.data);
            }
        }
        if (fn->type_param_count > 0) continue;
        for (size_t p = 0; p < fn->param_count; p++) resolve_type_ref(&s, &fn->params[p].type_ref);
        if (fn->has_return_type) fn->resolved_return_type = resolve_type_ref(&s, &fn->return_type_ref);
        else if (!fn->is_expr_body) fn->resolved_return_type = quds_type_primitive(TY_VOID);
    }
    s.cur_mod_id = 0;

    /* Deferred top-level consts: type-check, evaluate at compile time (CTFE), and
     * replace the initializer with literal data. Also runs top-level static_assert. */
    for (size_t i = 0; i < prog->const_count; i++) {
        QudsConstDecl *cd = prog->consts[i];
        if (!cd->ctfe_deferred) continue;
        s.cur_mod_id = cd->mod_id;
        if (cd->is_static_assert) {
            check_expr(&s, cd->init, quds_type_primitive(TY_VOID));
            continue;
        }
        QudsType hint = cd->has_type ? cd->type_ref.resolved : quds_type_primitive(TY_UNKNOWN);
        QudsType init_t = check_expr(&s, cd->init, hint);
        if (cd->has_type) {
            if (!check_assignable(&s, cd->init, hint)) {
                quds_diag_errorf(diags, cd->span, "E221", cd->is_static_var ? "static var type mismatch" : "const type mismatch");
            }
            init_t = hint;
        }
        cd->resolved_type = init_t;
        if (init_t.kind == TY_ERROR) continue;
        Ctfe cx;
        CtfeVal cv;
        if (!ctfe_eval_root(&s, cd->init, &cx, &cv)) {
            quds_diag_errorf(diags, cx.err_span, cx.limit_hit ? "E281" : "E280",
                             "cannot evaluate %s '%.*s' at compile time: %s",
                             cd->is_static_var ? "static var" : "const", (int)cd->name.len, cd->name.data, cx.err);
            continue;
        }
        char merr[256];
        QudsExpr *lit = ctfe_materialize(&s, &cv, init_t, cd->init->span, merr, sizeof(merr));
        if (!lit) {
            quds_diag_errorf(diags, cd->init->span, "E280", "cannot store compile-time value of '%.*s': %s",
                             (int)cd->name.len, cd->name.data, merr);
            continue;
        }
        cd->init = lit;
    }
    s.cur_mod_id = 0;

    /* Check parameter defaults on all interfaces, value classes, classes, extends, and non-generic functions */
    for (size_t i = 0; i < prog->iface_count; i++) {
        QudsInterfaceDecl *ifc = prog->interfaces[i];
        for (size_t m = 0; m < ifc->method_count; m++) check_func_param_defaults(&s, ifc->methods[m]);
    }
    for (size_t i = 0; i < prog->vclass_count; i++) {
        QudsValueClassDecl *vc = prog->vclasses[i];
        if (vc->type_param_count > 0) continue;
        for (size_t m = 0; m < vc->method_count; m++) check_func_param_defaults(&s, vc->methods[m]);
        for (size_t smi = 0; smi < vc->static_method_count; smi++) check_func_param_defaults(&s, vc->static_methods[smi]);
    }
    for (size_t i = 0; i < prog->class_count; i++) {
        QudsClassDecl *cls = prog->classes[i];
        if (cls->type_param_count) continue;
        for (size_t m = 0; m < cls->method_count; m++) check_func_param_defaults(&s, cls->methods[m]);
        for (size_t smi = 0; smi < cls->static_method_count; smi++) check_func_param_defaults(&s, cls->static_methods[smi]);
    }
    for (size_t i = 0; i < prog->extend_count; i++) {
        QudsExtendDecl *ex = prog->extends[i];
        for (size_t m = 0; m < ex->method_count; m++) check_func_param_defaults(&s, ex->methods[m]);
    }
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->type_param_count == 0) check_func_param_defaults(&s, prog->funcs[i]);
    }

    /* Check defaults, cast bodies, static methods, and method bodies on value classes, classes, and extends */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        QudsValueClassDecl *vc = prog->vclasses[i];
        if (vc->type_param_count > 0) continue;
        s.cur_mod_id = vc->mod_id;
        for (size_t f = 0; f < vc->field_count; f++) {
            if (vc->fields[f].default_expr) {
                check_expr(&s, vc->fields[f].default_expr, vc->fields[f].type_ref.resolved);
                check_assignable(&s, vc->fields[f].default_expr, vc->fields[f].type_ref.resolved);
            }
        }
        s.cur_mod_id = 0;
        for (size_t c = 0; c < vc->cast_count; c++) check_func_body(&s, vc->casts[c]);
        for (size_t m = 0; m < vc->method_count; m++) check_func_body(&s, vc->methods[m]);
        for (size_t smi = 0; smi < vc->static_method_count; smi++) check_func_body(&s, vc->static_methods[smi]);
    }
    for (size_t i = 0; i < prog->class_count; i++) {
        QudsClassDecl *cls = prog->classes[i];
        if (cls->type_param_count) continue;
        for (size_t f = 0; f < cls->field_count; f++) {
            if (cls->fields[f].default_expr) {
                s.cur_mod_id = cls->fields[f].mod_id;
                check_expr(&s, cls->fields[f].default_expr, cls->fields[f].type_ref.resolved);
                check_assignable(&s, cls->fields[f].default_expr, cls->fields[f].type_ref.resolved);
            }
        }
        s.cur_mod_id = 0;
        for (size_t c = 0; c < cls->cast_count; c++) check_func_body(&s, cls->casts[c]);
        for (size_t m = 0; m < cls->method_count; m++) check_func_body(&s, cls->methods[m]);
        for (size_t smi = 0; smi < cls->static_method_count; smi++) check_func_body(&s, cls->static_methods[smi]);
    }
    for (size_t i = 0; i < prog->extend_count; i++) {
        QudsExtendDecl *ex = prog->extends[i];
        for (size_t c = 0; c < ex->cast_count; c++) check_func_body(&s, ex->casts[c]);
        for (size_t m = 0; m < ex->method_count; m++) check_func_body(&s, ex->methods[m]);
    }

    /* Check top-level functions */
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->type_param_count == 0 && prog->funcs[i]->is_expr_body) check_func_body(&s, prog->funcs[i]);
    }
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->type_param_count == 0 && !prog->funcs[i]->is_expr_body) check_func_body(&s, prog->funcs[i]);
    }

    for (ClassInstance *it = s.instances; it; it = it->next) {
        QudsClassDecl *c = it->decl;
        s.type_env = it->env;
        s.cur_mod_id = c->mod_id;
        for (size_t i = 0; i < c->field_count; i++) {
            QudsFieldDecl *field = &c->fields[i];
            if (!field->default_expr) continue;
            check_expr(&s, field->default_expr, field->type_ref.resolved);
            check_assignable(&s, field->default_expr, field->type_ref.resolved);
        }
        for (size_t i = 0; i < c->method_count; i++) {
            check_func_param_defaults(&s, c->methods[i]);
            check_func_body(&s, c->methods[i]);
        }
    }
    QudsClassDecl **classes = QUDS_ARENA_NEW_ARRAY(arena, QudsClassDecl *, prog->class_count + s.instance_count + 1);
    size_t count = 0;
    for (size_t i = 0; i < prog->class_count; i++)
        if (!prog->classes[i]->type_param_count) classes[count++] = prog->classes[i];
    for (ClassInstance *it = s.instances; it; it = it->next) classes[count++] = it->decl;
    prog->classes = classes;
    prog->class_count = count;
    compute_class_acyclicity(prog);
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
                    tb.data ? tb.data : "?", quds_mem_tier_name(st->as.binding.mem_tier));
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
            for (size_t j = 0; j < st->as.if_stmt.branch_count; j++) print_block_mem_report(&st->as.if_stmt.branches[j].body, out);
        } else if (st->kind == STMT_WHILE) print_block_mem_report(&st->as.while_stmt.body, out);
        else if (st->kind == STMT_FOR_RANGE) print_block_mem_report(&st->as.for_range.body, out);
        else if (st->kind == STMT_FOR_IN) print_block_mem_report(&st->as.for_in.body, out);
        else if (st->kind == STMT_UNSAFE) print_block_mem_report(&st->as.unsafe_stmt.body, out);
        else if (st->kind == STMT_TRY_CATCH) {
            print_block_mem_report(&st->as.try_catch.try_body, out);
            print_block_mem_report(&st->as.try_catch.catch_body, out);
        }
    }
}

static void print_func_mem_report(const QudsFuncDecl *fn, FILE *out) {
    QudsStrView name = fn->mangled_name.len ? fn->mangled_name : fn->name;
    fprintf(out, "  fn %.*s%s:\n", (int)name.len, name.data, fn->is_noalloc ? " [@noalloc]" : "");
    for (size_t p = 0; p < fn->param_count; p++) {
        QudsBuf tb;
        quds_buf_init(&tb);
        quds_type_format(fn->params[p].type_ref.resolved, &tb);
        fprintf(out, "    param %s%.*s: %s -> [%s]\n",
                fn->params[p].is_take ? "take " : (fn->params[p].is_mut ? "mut " : ""),
                (int)fn->params[p].name.len, fn->params[p].name.data,
                tb.data ? tb.data : "?", quds_mem_tier_name(fn->params[p].mem_tier));
        quds_buf_free(&tb);
    }
    if (!fn->is_expr_body) print_block_mem_report(&fn->block_body, out);
}

void quds_sema_print_memory_report(const QudsProgram *prog, FILE *out) {
    fprintf(out, "=== Quds Memory Tier Report ===\n");
    for (size_t i = 0; i < prog->class_count; i++) {
        fprintf(out, "  class %.*s -> [%s]\n",
                (int)prog->classes[i]->name.len, prog->classes[i]->name.data,
                prog->classes[i]->is_cyclic ? "cyclic (ORC)" : "acyclic (zero cycle cost)");
    }
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->type_param_count == 0) print_func_mem_report(prog->funcs[i], out);
    }
    for (size_t i = 0; i < prog->mono_func_count; i++) print_func_mem_report(prog->mono_funcs[i], out);
    fprintf(out, "Monomorphized: %zu Lists, %zu Maps, %zu Optionals, %zu Results, %zu generic value classes, %zu generic funcs, %zu closures\n",
            prog->mono_list_count, prog->mono_map_count, prog->mono_opt_count,
            prog->mono_res_count, prog->mono_vclass_count, prog->mono_func_count, prog->lambda_count);
}
