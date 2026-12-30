#include "sema.h"

#include <stdlib.h>
#include <string.h>

typedef struct Symbol {
    QudsStrView name;
    QudsType type;
    uint32_t sym_id;
    bool is_mutable;
    bool is_mut_param;
    bool is_const;
    bool is_top_const;
    QudsSpan decl_span;
} Symbol;

typedef struct Scope {
    struct Scope *parent;
    Symbol *syms;
    size_t count;
    size_t cap;
} Scope;

typedef struct Sema {
    QudsProgram *prog;
    QudsArena *arena;
    QudsDiagList *diags;
    Scope *scope;
    QudsFuncDecl *cur_func;
    int loop_depth;
    uint32_t next_sym_id;
} Sema;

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
        if (quds_sv_eq(sc->syms[i].name, name)) {
            return &sc->syms[i];
        }
    }
    return NULL;
}

static Symbol *scope_find_any(Scope *sc, QudsStrView name) {
    for (Scope *cur = sc; cur != NULL; cur = cur->parent) {
        Symbol *found = scope_find_local(cur, name);
        if (found) {
            return found;
        }
    }
    return NULL;
}

static Symbol *scope_add(Sema *s, QudsStrView name, QudsType type, bool is_mut,
                         bool is_mut_param, bool is_const, bool is_top_const, QudsSpan span) {
    Scope *sc = s->scope;
    if (sc->count >= sc->cap) {
        size_t next_cap = sc->cap ? sc->cap * 2 : 8;
        sc->syms = (Symbol *)realloc(sc->syms, sizeof(Symbol) * next_cap);
        sc->cap = next_cap;
    }
    Symbol *sym = &sc->syms[sc->count++];
    sym->name = name;
    sym->type = type;
    sym->sym_id = ++s->next_sym_id;
    sym->is_mutable = is_mut;
    sym->is_mut_param = is_mut_param;
    sym->is_const = is_const;
    sym->is_top_const = is_top_const;
    sym->decl_span = span;
    return sym;
}

static QudsValueClassDecl *find_vclass(const QudsProgram *prog, QudsStrView name) {
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (quds_sv_eq(prog->vclasses[i]->name, name)) {
            return prog->vclasses[i];
        }
    }
    return NULL;
}

static QudsFuncDecl *find_top_func(const QudsProgram *prog, QudsStrView name) {
    for (size_t i = 0; i < prog->func_count; i++) {
        if (quds_sv_eq(prog->funcs[i]->name, name)) {
            return prog->funcs[i];
        }
    }
    return NULL;
}

static QudsFuncDecl *find_method(const QudsValueClassDecl *vc, QudsStrView name) {
    for (size_t i = 0; i < vc->method_count; i++) {
        if (quds_sv_eq(vc->methods[i]->name, name)) {
            return vc->methods[i];
        }
    }
    return NULL;
}

static int find_field_index(const QudsValueClassDecl *vc, QudsStrView name) {
    for (size_t i = 0; i < vc->field_count; i++) {
        if (quds_sv_eq(vc->fields[i].name, name)) {
            return (int)i;
        }
    }
    return -1;
}

static QudsType resolve_type_ref(Sema *s, QudsTypeRef *tr) {
    QudsStrView n = tr->name;
    QudsType out = quds_type_primitive(TY_ERROR);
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
    else {
        QudsValueClassDecl *vc = find_vclass(s->prog, n);
        if (vc) {
            out = quds_type_vclass(vc);
        } else {
            quds_diag_errorf(s->diags, tr->span, "E200", "unknown type '%.*s'", (int)n.len, n.data);
        }
    }
    tr->resolved = out;
    return out;
}

static bool eval_const_int(const QudsExpr *e, int64_t *out) {
    if (!e) return false;
    switch (e->kind) {
        case EXPR_INT:
            *out = e->as.int_val;
            return true;
        case EXPR_UNARY:
            if (e->as.unary.op == UNOP_NEG && eval_const_int(e->as.unary.operand, out)) {
                *out = -(*out);
                return true;
            }
            return false;
        case EXPR_BINARY: {
            int64_t l = 0, r = 0;
            if (!eval_const_int(e->as.binary.left, &l) || !eval_const_int(e->as.binary.right, &r)) {
                return false;
            }
            switch (e->as.binary.op) {
                case BINOP_ADD: *out = l + r; return true;
                case BINOP_SUB: *out = l - r; return true;
                case BINOP_MUL: *out = l * r; return true;
                case BINOP_IDIV:
                    if (r == 0) return false;
                    *out = l / r;
                    return true;
                default: return false;
            }
        }
        default:
            return false;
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

/* Allow untyped integer literals to adapt to a target integer type (like Rust/Zig),
 * and float literals to adapt to f32/f64, without allowing implicit cross-type narrowing
 * of typed variables. */
static bool check_assignable(QudsExpr *expr, QudsType target) {
    if (expr->type.kind == TY_ERROR || target.kind == TY_ERROR) {
        return true;
    }
    if (quds_type_eq(expr->type, target)) {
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

static QudsType check_expr(Sema *s, QudsExpr *e);

static void check_call_args_against_params(Sema *s, QudsExpr *call,
                                           const char *callee_label,
                                           const QudsParam *params, size_t param_count,
                                           const QudsFieldDecl *fields, size_t field_count) {
    bool is_ctor = (fields != NULL);
    size_t target_count = is_ctor ? field_count : param_count;
    int *order = QUDS_ARENA_NEW_ARRAY(s->arena, int, target_count ? target_count : 1);
    for (size_t i = 0; i < target_count; i++) {
        order[i] = -1;
    }

    size_t next_pos = 0;
    bool seen_named = false;
    for (size_t i = 0; i < call->as.call.arg_count; i++) {
        QudsArg *arg = &call->as.call.args[i];
        check_expr(s, arg->value);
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
                quds_diag_errorf(s->diags, arg->span, "E210",
                                 "unknown named argument '%.*s' in call to '%s'",
                                 (int)arg->name.len, arg->name.data, callee_label);
                continue;
            }
        } else {
            if (seen_named) {
                quds_diag_errorf(s->diags, arg->span, "E211",
                                 "positional argument cannot follow named argument in call to '%s'",
                                 callee_label);
                continue;
            }
            if (next_pos >= target_count) {
                quds_diag_errorf(s->diags, arg->span, "E212",
                                 "too many arguments in call to '%s' (expected at most %zu)",
                                 callee_label, target_count);
                continue;
            }
            idx = (int)next_pos++;
        }

        if (order[idx] != -1) {
            QudsStrView pname = is_ctor ? fields[idx].name : params[idx].name;
            quds_diag_errorf(s->diags, arg->span, "E213",
                             "duplicate argument for parameter '%.*s' in call to '%s'",
                             (int)pname.len, pname.data, callee_label);
            continue;
        }

        QudsType expected = is_ctor ? fields[idx].type_ref.resolved : params[idx].type_ref.resolved;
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
        order[idx] = (int)i;
    }

    for (size_t j = 0; j < target_count; j++) {
        if (order[j] == -1) {
            if (is_ctor && fields[j].default_expr != NULL) {
                continue;
            }
            QudsStrView pname = is_ctor ? fields[j].name : params[j].name;
            quds_diag_errorf(s->diags, call->span, "E216",
                             "missing required argument '%.*s' in call to '%s'",
                             (int)pname.len, pname.data, callee_label);
        }
    }

    call->as.call.arg_order = order;
    call->as.call.param_count = target_count;
}

static QudsType check_expr(Sema *s, QudsExpr *e) {
    if (!e) {
        return quds_type_primitive(TY_ERROR);
    }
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
        case EXPR_IDENT: {
            Symbol *sym = scope_find_any(s->scope, e->as.ident.name);
            if (sym) {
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
            QudsType ot = check_expr(s, e->as.unary.operand);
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
            QudsType lt = check_expr(s, e->as.binary.left);
            QudsType rt = check_expr(s, e->as.binary.right);
            if (lt.kind == TY_ERROR || rt.kind == TY_ERROR) {
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            /* Adapt literal on one side to typed numeric on the other */
            if (!quds_type_eq(lt, rt)) {
                if (check_assignable(e->as.binary.right, lt)) {
                    rt = e->as.binary.right->type;
                } else if (check_assignable(e->as.binary.left, rt)) {
                    lt = e->as.binary.left->type;
                }
            }
            QudsBinOp op = e->as.binary.op;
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
                                     "cannot compare '%s' with '%s'",
                                     quds_type_name(lt), quds_type_name(rt));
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
            /* Arithmetic +, -, *, / */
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
            QudsType src_t = check_expr(s, e->as.cast.expr);
            QudsType dst_t = resolve_type_ref(s, &e->as.cast.target);
            if (src_t.kind == TY_ERROR || dst_t.kind == TY_ERROR) {
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            bool ok = quds_type_eq(src_t, dst_t) ||
                      (quds_type_is_numeric(src_t) && quds_type_is_numeric(dst_t)) ||
                      (src_t.kind == TY_BOOL && quds_type_is_int(dst_t));
            if (!ok) {
                quds_diag_errorf(s->diags, e->span, "E207",
                                 "cannot convert '%s' to '%s'",
                                 quds_type_name(src_t), quds_type_name(dst_t));
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->type = dst_t;
            return e->type;
        }
        case EXPR_FIELD: {
            QudsType obj_t = check_expr(s, e->as.field.object);
            if (obj_t.kind == TY_ERROR) {
                e->type = obj_t;
                return obj_t;
            }
            if (obj_t.kind == TY_STRING && quds_sv_eq_cstr(e->as.field.field_name, "byteLength")) {
                e->as.field.field_index = -2; /* built-in String.byteLength */
                e->type = quds_type_primitive(TY_I64);
                return e->type;
            }
            if (obj_t.kind != TY_VALUE_CLASS) {
                quds_diag_errorf(s->diags, e->span, "E208",
                                 "type '%s' has no field '%.*s'",
                                 quds_type_name(obj_t),
                                 (int)e->as.field.field_name.len, e->as.field.field_name.data);
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            int idx = find_field_index(obj_t.vclass, e->as.field.field_name);
            if (idx < 0) {
                quds_diag_errorf(s->diags, e->span, "E208",
                                 "value class '%.*s' has no field '%.*s'",
                                 (int)obj_t.vclass->name.len, obj_t.vclass->name.data,
                                 (int)e->as.field.field_name.len, e->as.field.field_name.data);
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            e->as.field.field_index = idx;
            e->type = obj_t.vclass->fields[idx].type_ref.resolved;
            return e->type;
        }
        case EXPR_CALL: {
            QudsExpr *callee = e->as.call.callee;
            /* Method call: obj.method(...) */
            if (callee->kind == EXPR_FIELD) {
                QudsType recv_t = check_expr(s, callee->as.field.object);
                if (recv_t.kind == TY_ERROR) {
                    e->type = recv_t;
                    return recv_t;
                }
                if (recv_t.kind != TY_VALUE_CLASS) {
                    quds_diag_errorf(s->diags, callee->span, "E209",
                                     "type '%s' has no method '%.*s'",
                                     quds_type_name(recv_t),
                                     (int)callee->as.field.field_name.len, callee->as.field.field_name.data);
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
                QudsFuncDecl *m = find_method(recv_t.vclass, callee->as.field.field_name);
                if (!m) {
                    quds_diag_errorf(s->diags, callee->span, "E209",
                                     "value class '%.*s' has no method '%.*s'",
                                     (int)recv_t.vclass->name.len, recv_t.vclass->name.data,
                                     (int)callee->as.field.field_name.len, callee->as.field.field_name.data);
                    e->type = quds_type_primitive(TY_ERROR);
                    return e->type;
                }
                e->as.call.is_method_call = true;
                e->as.call.method_receiver = callee->as.field.object;
                e->as.call.resolved_func = m;
                check_call_args_against_params(s, e, m->name.data, m->params, m->param_count, NULL, 0);
                e->type = m->resolved_return_type;
                return e->type;
            }
            if (callee->kind == EXPR_IDENT) {
                /* 1. Check method on current value class */
                if (s->cur_func && s->cur_func->owner_vclass) {
                    QudsFuncDecl *m = find_method(s->cur_func->owner_vclass, callee->as.ident.name);
                    if (m) {
                        e->as.call.is_method_call = true;
                        e->as.call.method_receiver = NULL; /* implicit self */
                        e->as.call.resolved_func = m;
                        check_call_args_against_params(s, e, m->name.data, m->params, m->param_count, NULL, 0);
                        e->type = m->resolved_return_type;
                        return e->type;
                    }
                }
                /* 2. Check top-level function */
                QudsFuncDecl *fn = find_top_func(s->prog, callee->as.ident.name);
                if (fn) {
                    e->as.call.resolved_func = fn;
                    check_call_args_against_params(s, e, fn->name.data, fn->params, fn->param_count, NULL, 0);
                    e->type = fn->resolved_return_type;
                    return e->type;
                }
                /* 3. Check value class constructor */
                QudsValueClassDecl *vc = find_vclass(s->prog, callee->as.ident.name);
                if (vc) {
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
            QudsType ct = check_expr(s, e->as.if_expr.cond);
            if (ct.kind != TY_BOOL && ct.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, e->as.if_expr.cond->span, "E217",
                                 "if-expression condition must be 'bool', got '%s'", quds_type_name(ct));
            }
            QudsType tt = check_expr(s, e->as.if_expr.then_expr);
            QudsType et = check_expr(s, e->as.if_expr.else_expr);
            if (tt.kind == TY_ERROR || et.kind == TY_ERROR) {
                e->type = quds_type_primitive(TY_ERROR);
                return e->type;
            }
            if (!quds_type_eq(tt, et)) {
                if (check_assignable(e->as.if_expr.else_expr, tt)) {
                    et = e->as.if_expr.else_expr->type;
                } else if (check_assignable(e->as.if_expr.then_expr, et)) {
                    tt = e->as.if_expr.then_expr->type;
                }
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
            QudsType init_t = check_expr(s, st->as.binding.init);
            if (st->as.binding.is_const && !is_const_expr(st->as.binding.init)) {
                quds_diag_errorf(s->diags, st->as.binding.init->span, "E220",
                                 "'const' binding requires a compile-time constant initializer");
            }
            if (st->as.binding.has_type) {
                QudsType declared = resolve_type_ref(s, &st->as.binding.type_ref);
                if (!check_assignable(st->as.binding.init, declared)) {
                    quds_diag_errorf(s->diags, st->span, "E221",
                                     "type mismatch for '%.*s': declared '%s', initialized with '%s'",
                                     (int)st->as.binding.name.len, st->as.binding.name.data,
                                     quds_type_name(declared), quds_type_name(init_t));
                }
                init_t = declared;
            }

            /* QUDS-090 lexical scope and explicit shadow rules */
            Symbol *existing_local = scope_find_local(s->scope, st->as.binding.name);
            Symbol *existing_any = scope_find_any(s->scope, st->as.binding.name);

            if (st->as.binding.is_bare && existing_any != NULL) {
                if (existing_any->is_mutable) {
                    if (!check_assignable(st->as.binding.init, existing_any->type)) {
                        quds_diag_errorf(s->diags, st->span, "E222",
                                         "cannot assign '%s' to mutable variable '%.*s' of type '%s'",
                                         quds_type_name(st->as.binding.init->type),
                                         (int)st->as.binding.name.len, st->as.binding.name.data,
                                         quds_type_name(existing_any->type));
                    }
                    st->as.binding.resolved_as_assign = true;
                    st->as.binding.sym_id = existing_any->sym_id;
                    st->as.binding.target_is_mut_param = existing_any->is_mut_param;
                    st->as.binding.resolved_type = existing_any->type;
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

            Symbol *sym = scope_add(s, st->as.binding.name, init_t,
                                    st->as.binding.is_var, false,
                                    st->as.binding.is_const, false, st->span);
            st->as.binding.sym_id = sym->sym_id;
            st->as.binding.resolved_type = init_t;
            return false;
        }
        case STMT_ASSIGN: {
            QudsExpr *target = st->as.assign.target;
            QudsType tt = check_expr(s, target);
            QudsType vt = check_expr(s, st->as.assign.value);
            if (target->kind == EXPR_IDENT) {
                Symbol *sym = scope_find_any(s->scope, target->as.ident.name);
                if (sym && !sym->is_mutable) {
                    quds_diag_errorf(s->diags, st->span, "E223",
                                     "cannot mutate immutable binding '%.*s'",
                                     (int)target->as.ident.name.len, target->as.ident.name.data);
                }
            } else if (target->kind == EXPR_FIELD) {
                /* Verify root object of field chain is mutable */
                QudsExpr *root = target->as.field.object;
                while (root->kind == EXPR_FIELD) {
                    root = root->as.field.object;
                }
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
            } else {
                quds_diag_errorf(s->diags, target->span, "E227", "invalid assignment target");
            }
            if (st->as.assign.op != ASSIGN_EQ) {
                if (tt.kind != TY_ERROR && !quds_type_is_numeric(tt)) {
                    quds_diag_errorf(s->diags, st->span, "E228",
                                     "compound assignment requires numeric type, got '%s'",
                                     quds_type_name(tt));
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
                    QudsType ct = check_expr(s, br->cond);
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
                if (!br_ret) {
                    all_return = false;
                }
            }
            return has_else && all_return;
        }
        case STMT_WHILE: {
            QudsType ct = check_expr(s, st->as.while_stmt.cond);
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
            QudsType st_t = check_expr(s, st->as.for_range.start);
            QudsType en_t = check_expr(s, st->as.for_range.end);
            if (st_t.kind != TY_ERROR && !quds_type_is_int(st_t)) {
                quds_diag_errorf(s->diags, st->as.for_range.start->span, "E230",
                                 "range start must be integer, got '%s'", quds_type_name(st_t));
            }
            if (en_t.kind != TY_ERROR && !quds_type_is_int(en_t)) {
                quds_diag_errorf(s->diags, st->as.for_range.end->span, "E230",
                                 "range end must be integer, got '%s'", quds_type_name(en_t));
            }
            if (st->as.for_range.step) {
                QudsType step_t = check_expr(s, st->as.for_range.step);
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
                                     false, false, false, false, st->span);
            st->as.for_range.sym_id = ivar->sym_id;
            check_block(s, &st->as.for_range.body);
            pop_scope(s);
            s->loop_depth--;
            return false;
        }
        case STMT_REPEAT: {
            QudsType ct = check_expr(s, st->as.repeat_stmt.count);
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
        case STMT_RETURN: {
            QudsType expected = s->cur_func ? s->cur_func->resolved_return_type : quds_type_primitive(TY_VOID);
            if (st->as.ret.value == NULL) {
                if (expected.kind != TY_VOID && expected.kind != TY_ERROR) {
                    quds_diag_errorf(s->diags, st->span, "E232",
                                     "missing return value; function expects '%s'",
                                     quds_type_name(expected));
                }
            } else {
                QudsType got = check_expr(s, st->as.ret.value);
                if (expected.kind == TY_VOID) {
                    quds_diag_errorf(s->diags, st->span, "E232",
                                     "void function cannot return a value of type '%s'",
                                     quds_type_name(got));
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
            QudsType vt = check_expr(s, st->as.print_stmt.value);
            if (vt.kind == TY_VOID) {
                quds_diag_errorf(s->diags, st->span, "E234", "cannot print 'void' expression");
            }
            return false;
        }
        case STMT_PANIC: {
            QudsType vt = check_expr(s, st->as.panic_stmt.value);
            if (vt.kind != TY_STRING && vt.kind != TY_ERROR) {
                quds_diag_errorf(s->diags, st->span, "E235",
                                 "panic message must be 'String', got '%s'", quds_type_name(vt));
            }
            return true; /* never returns */
        }
        case STMT_EXPR:
            check_expr(s, st->as.expr_stmt.expr);
            return false;
    }
    return false;
}

static bool check_block(Sema *s, QudsBlock *block) {
    bool returns = false;
    for (size_t i = 0; i < block->count; i++) {
        if (check_stmt(s, block->stmts[i])) {
            returns = true;
        }
    }
    return returns;
}

static void check_func_body(Sema *s, QudsFuncDecl *fn) {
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
        Symbol *sym = scope_add(s, fn->params[i].name, fn->params[i].type_ref.resolved,
                                fn->params[i].is_mut, fn->params[i].is_mut,
                                false, false, fn->params[i].span);
        fn->param_sym_ids[i] = sym->sym_id;
    }

    if (fn->is_expr_body) {
        QudsType body_t = check_expr(s, fn->expr_body);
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
    push_scope(&s); /* global scope */

    /* Pass 1: Duplicate check on value classes & resolve field types */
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
        QudsType init_t = check_expr(&s, cd->init);
        if (!is_const_expr(cd->init)) {
            quds_diag_errorf(diags, cd->init->span, "E220",
                             "top-level 'const' requires a compile-time constant expression");
        }
        if (cd->has_type) {
            QudsType declared = resolve_type_ref(&s, &cd->type_ref);
            if (!check_assignable(cd->init, declared)) {
                quds_diag_errorf(diags, cd->span, "E221",
                                 "const '%.*s' type mismatch: declared '%s', got '%s'",
                                 (int)cd->name.len, cd->name.data,
                                 quds_type_name(declared), quds_type_name(init_t));
            }
            init_t = declared;
        }
        cd->resolved_type = init_t;
        Symbol *sym = scope_add(&s, cd->name, init_t, false, false, true, true, cd->span);
        cd->sym_id = sym->sym_id;
    }

    /* Pass 3: Resolve top-level function signatures */
    for (size_t i = 0; i < prog->func_count; i++) {
        QudsFuncDecl *fn = prog->funcs[i];
        for (size_t j = 0; j < i; j++) {
            if (quds_sv_eq(prog->funcs[j]->name, fn->name)) {
                quds_diag_errorf(diags, fn->span, "E242",
                                 "duplicate function '%.*s'", (int)fn->name.len, fn->name.data);
            }
        }
        for (size_t p = 0; p < fn->param_count; p++) {
            resolve_type_ref(&s, &fn->params[p].type_ref);
        }
        if (fn->has_return_type) {
            fn->resolved_return_type = resolve_type_ref(&s, &fn->return_type_ref);
        } else if (!fn->is_expr_body) {
            fn->resolved_return_type = quds_type_primitive(TY_VOID);
        }
    }

    /* Pass 4: Check value class field defaults & method bodies */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        QudsValueClassDecl *vc = prog->vclasses[i];
        for (size_t f = 0; f < vc->field_count; f++) {
            if (vc->fields[f].default_expr) {
                QudsType dt = check_expr(&s, vc->fields[f].default_expr);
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

    /* Pass 5: Check top-level expression-bodied functions first (so inferred return types are available),
     * then block-bodied functions. */
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->is_expr_body) {
            check_func_body(&s, prog->funcs[i]);
        }
    }
    for (size_t i = 0; i < prog->func_count; i++) {
        if (!prog->funcs[i]->is_expr_body) {
            check_func_body(&s, prog->funcs[i]);
        }
    }

    pop_scope(&s);
    return !quds_diag_has_errors(diags);
}
