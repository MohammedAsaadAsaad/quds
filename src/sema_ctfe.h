/* sema_ctfe.h — Compile-Time Function Evaluation (CTFE) for Quds.
 *
 * PRIVATE to sema.c: included exactly once, after the symbol lookup helpers.
 *
 * A small tree-walking interpreter over the (possibly not yet type-checked) AST.
 * It evaluates `const` initializers, calls to `const name(...)` functions, fixed
 * array lengths, `static_assert(...)` conditions and compile-time reflection
 * properties (`f.name`, `f.type_name`, ...). Values are dynamically typed but
 * integers carry their concrete kind (u8/u32/i64/...) so wrap-around, unsigned
 * division and logical shifts match the generated C exactly.
 *
 * Supported: int/float/bool/String values and fixed arrays `[T; N]`; literals,
 * string interpolation, arithmetic/bitwise/logical/comparison operators, casts,
 * if-expressions, indexing, `.length`, top-level consts (cached), module consts,
 * `Enum.count`, locals (`x = ..`, `var x = ..`), assignment incl. `a[i] op= v`,
 * if/while/for-range/for-in/repeat/when/return/break/continue/panic, and calls to
 * `const` functions (positional, named and default arguments).
 *
 * Results are materialized back into literal AST (see ctfe_materialize) so the
 * existing codegen emits plain static data: zero runtime cost. */


#include <stdarg.h>

#define CTFE_MAX_STEPS 20000000ULL
#define CTFE_MAX_DEPTH 200

typedef enum { CV_VOID = 0, CV_INT, CV_FLOAT, CV_BOOL, CV_STR, CV_ARRAY } CtfeKind;

typedef struct CtfeArr CtfeArr;

typedef struct CtfeVal {
    CtfeKind k;
    QudsTypeKind ity; /* CV_INT: concrete integer kind; CV_FLOAT: TY_F64 / TY_F32 */
    bool lit;         /* untyped literal: adopts the other operand's integer kind */
    int64_t i;
    double f;
    bool b;
    const char *s;
    size_t slen;
    CtfeArr *arr;
} CtfeVal;

struct CtfeArr {
    CtfeVal *items;
    size_t len;
};

typedef struct CtfeVar {
    QudsStrView name;
    CtfeVal v;
} CtfeVar;

typedef struct CtfeCacheEntry {
    const QudsConstDecl *cd;
    CtfeVal v;
} CtfeCacheEntry;

typedef enum { CF_NORMAL = 0, CF_BREAK, CF_CONTINUE, CF_RETURN, CF_ERROR } CtfeFlow;

typedef struct Ctfe {
    Sema *s;
    CtfeVar *vars;
    size_t nvars, cap;
    size_t frame_base;
    uint32_t mod_id;
    uint64_t steps;
    int depth;
    bool failed;
    bool needs_c; /* hit size_of/align_of: only the C compiler knows the layout */
    bool limit_hit;
    QudsSpan err_span;
    char err[384];
    CtfeVal ret;
} Ctfe;

static bool ctfe_eval(Ctfe *c, const QudsExpr *e, CtfeVal *out);
static CtfeFlow ctfe_exec_block(Ctfe *c, const QudsBlock *b);

/* ------------------------------------------------------------------------- */

static bool ctfe_fail(Ctfe *c, QudsSpan sp, const char *fmt, ...) {
    if (!c->failed) {
        c->failed = true;
        c->err_span = sp;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(c->err, sizeof(c->err), fmt, ap);
        va_end(ap);
    }
    return false;
}

static bool ctfe_tick(Ctfe *c, QudsSpan sp) {
    if (c->failed) return false;
    if (++c->steps > CTFE_MAX_STEPS) {
        c->limit_hit = true;
        return ctfe_fail(c, sp, "compile-time evaluation exceeded %llu steps (infinite loop?)",
                         (unsigned long long)CTFE_MAX_STEPS);
    }
    return true;
}

static bool ctfe_kind_is_int(QudsTypeKind k) {
    switch (k) {
        case TY_I8: case TY_I16: case TY_I32: case TY_I64: case TY_U8: case TY_U16: case TY_U32: case TY_U64:
        case TY_ISIZE: case TY_USIZE: case TY_C_INT: case TY_C_UINT: case TY_C_LONG: case TY_C_ULONG:
            return true;
        default: return false;
    }
}

static bool ctfe_kind_is_unsigned(QudsTypeKind k) {
    return k == TY_U8 || k == TY_U16 || k == TY_U32 || k == TY_U64 || k == TY_USIZE ||
           k == TY_C_UINT || k == TY_C_ULONG;
}

static int64_t ctfe_wrap(QudsTypeKind k, int64_t v) {
    switch (k) {
        case TY_I8: return (int8_t)v;
        case TY_I16: return (int16_t)v;
        case TY_I32: case TY_C_INT: return (int32_t)v;
        case TY_U8: return (uint8_t)v;
        case TY_U16: return (uint16_t)v;
        case TY_U32: case TY_C_UINT: return (int64_t)(uint32_t)v;
        default: return v;
    }
}

static CtfeVal cv_int(int64_t v, QudsTypeKind k, bool lit) {
    CtfeVal r;
    memset(&r, 0, sizeof(r));
    r.k = CV_INT;
    r.ity = ctfe_kind_is_int(k) ? k : TY_I64;
    r.lit = lit;
    r.i = ctfe_wrap(r.ity, v);
    return r;
}

static CtfeVal cv_float(double v, QudsTypeKind k) {
    CtfeVal r;
    memset(&r, 0, sizeof(r));
    r.k = CV_FLOAT;
    r.ity = (k == TY_F32) ? TY_F32 : TY_F64;
    r.f = (r.ity == TY_F32) ? (double)(float)v : v;
    return r;
}

static CtfeVal cv_bool(bool b) {
    CtfeVal r;
    memset(&r, 0, sizeof(r));
    r.k = CV_BOOL;
    r.ity = TY_BOOL;
    r.b = b;
    return r;
}

static CtfeVal cv_str(Ctfe *c, const char *data, size_t len) {
    CtfeVal r;
    memset(&r, 0, sizeof(r));
    r.k = CV_STR;
    r.ity = TY_STRING;
    char *buf = (char *)quds_arena_alloc(c->s->arena, len + 1, 1);
    if (len) memcpy(buf, data, len);
    buf[len] = '\0';
    r.s = buf;
    r.slen = len;
    return r;
}

static CtfeVal cv_array(Ctfe *c, size_t len) {
    CtfeVal r;
    memset(&r, 0, sizeof(r));
    r.k = CV_ARRAY;
    r.arr = QUDS_ARENA_NEW(c->s->arena, CtfeArr);
    r.arr->len = len;
    r.arr->items = QUDS_ARENA_NEW_ARRAY(c->s->arena, CtfeVal, len ? len : 1);
    return r;
}

/* Arrays are value types in Quds: every store gets its own copy. */
static CtfeVal cv_copy(Ctfe *c, CtfeVal v) {
    if (v.k != CV_ARRAY || !v.arr) return v;
    CtfeVal r = cv_array(c, v.arr->len);
    for (size_t i = 0; i < v.arr->len; i++) r.arr->items[i] = cv_copy(c, v.arr->items[i]);
    return r;
}

static const char *cv_kind_name(const CtfeVal *v) {
    switch (v->k) {
        case CV_VOID: return "void";
        case CV_INT: return "integer";
        case CV_FLOAT: return "float";
        case CV_BOOL: return "bool";
        case CV_STR: return "String";
        case CV_ARRAY: return "array";
    }
    return "?";
}

/* --- types --------------------------------------------------------------- */

static QudsTypeKind ctfe_prim_kind_name(Ctfe *c, QudsStrView n, int depth) {
    if (quds_sv_eq_cstr(n, "int") || quds_sv_eq_cstr(n, "i64")) return TY_I64;
    if (quds_sv_eq_cstr(n, "i8") || quds_sv_eq_cstr(n, "c_char")) return TY_I8;
    if (quds_sv_eq_cstr(n, "i16") || quds_sv_eq_cstr(n, "c_short")) return TY_I16;
    if (quds_sv_eq_cstr(n, "i32")) return TY_I32;
    if (quds_sv_eq_cstr(n, "u8") || quds_sv_eq_cstr(n, "c_uchar")) return TY_U8;
    if (quds_sv_eq_cstr(n, "u16") || quds_sv_eq_cstr(n, "c_ushort")) return TY_U16;
    if (quds_sv_eq_cstr(n, "u32")) return TY_U32;
    if (quds_sv_eq_cstr(n, "u64")) return TY_U64;
    if (quds_sv_eq_cstr(n, "isize")) return TY_ISIZE;
    if (quds_sv_eq_cstr(n, "usize")) return TY_USIZE;
    if (quds_sv_eq_cstr(n, "c_int")) return TY_C_INT;
    if (quds_sv_eq_cstr(n, "c_uint")) return TY_C_UINT;
    if (quds_sv_eq_cstr(n, "c_long")) return TY_C_LONG;
    if (quds_sv_eq_cstr(n, "c_ulong")) return TY_C_ULONG;
    if (quds_sv_eq_cstr(n, "f32")) return TY_F32;
    if (quds_sv_eq_cstr(n, "double") || quds_sv_eq_cstr(n, "float") || quds_sv_eq_cstr(n, "f64")) return TY_F64;
    if (quds_sv_eq_cstr(n, "bool")) return TY_BOOL;
    if (quds_sv_eq_cstr(n, "String")) return TY_STRING;
    if (depth < 8) {
        QudsTypeAliasDecl *ta = find_type_alias_in_mod(c->s->prog, c->mod_id, n);
        if (ta && !ta->target.is_array_type && !ta->target.is_func_type) {
            return ctfe_prim_kind_name(c, ta->target.name, depth + 1);
        }
    }
    return TY_UNKNOWN;
}

static QudsTypeKind ctfe_prim_kind(Ctfe *c, const QudsTypeRef *tr) {
    if (!tr || tr->is_array_type || tr->is_func_type || tr->is_optional_suffix) return TY_UNKNOWN;
    if (tr->module_alias.len == 0) {
        for (size_t i = 0; i < c->s->type_env.count; i++) {
            if (quds_sv_eq(c->s->type_env.bindings[i].name, tr->name)) return c->s->type_env.bindings[i].type.kind;
        }
    }
    return ctfe_prim_kind_name(c, tr->name, 0);
}

static void ctfe_convert_kind(CtfeVal *v, QudsTypeKind k) {
    if (ctfe_kind_is_int(k)) {
        if (v->k == CV_INT) { *v = cv_int(v->i, k, false); }
        else if (v->k == CV_FLOAT) { *v = cv_int((int64_t)v->f, k, false); }
    } else if (k == TY_F32 || k == TY_F64) {
        if (v->k == CV_INT) {
            double d = ctfe_kind_is_unsigned(v->ity) ? (double)(uint64_t)v->i : (double)v->i;
            *v = cv_float(d, k);
        } else if (v->k == CV_FLOAT) {
            *v = cv_float(v->f, k);
        }
    }
}

/* Apply a declared type (binding/param/return annotation) to a value. */
static void ctfe_convert_tr(Ctfe *c, CtfeVal *v, const QudsTypeRef *tr) {
    if (!tr) return;
    if (tr->is_array_type) {
        if (v->k == CV_ARRAY && v->arr && tr->array_elem) {
            for (size_t i = 0; i < v->arr->len; i++) ctfe_convert_tr(c, &v->arr->items[i], tr->array_elem);
        }
        return;
    }
    QudsTypeKind k = ctfe_prim_kind(c, tr);
    if (k != TY_UNKNOWN) ctfe_convert_kind(v, k);
}

/* Store `v` into an existing slot, keeping the slot's numeric kind. */
static void ctfe_store(Ctfe *c, CtfeVal *slot, CtfeVal v) {
    if (slot->k == CV_INT && (v.k == CV_INT || v.k == CV_FLOAT)) {
        QudsTypeKind k = slot->ity;
        *slot = v;
        ctfe_convert_kind(slot, k);
        return;
    }
    if (slot->k == CV_FLOAT && (v.k == CV_INT || v.k == CV_FLOAT)) {
        QudsTypeKind k = slot->ity;
        *slot = v;
        ctfe_convert_kind(slot, k);
        return;
    }
    *slot = cv_copy(c, v);
}

/* --- environment --------------------------------------------------------- */

static CtfeVar *ctfe_find_var(Ctfe *c, QudsStrView name) {
    for (size_t i = c->nvars; i > c->frame_base; i--) {
        if (quds_sv_eq(c->vars[i - 1].name, name)) return &c->vars[i - 1];
    }
    return NULL;
}

static void ctfe_define(Ctfe *c, QudsStrView name, CtfeVal v) {
    if (c->nvars >= c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 32;
        CtfeVar *next = (CtfeVar *)realloc(c->vars, nc * sizeof(CtfeVar));
        if (!next) { ctfe_fail(c, c->err_span, "out of memory during compile-time evaluation"); return; }
        c->vars = next;
        c->cap = nc;
    }
    c->vars[c->nvars].name = name;
    c->vars[c->nvars].v = v;
    c->nvars++;
}

/* --- reflection ---------------------------------------------------------- */

static const ReflectBinding *ctfe_find_reflect(const Sema *s, QudsStrView name) {
    for (int i = s->reflect_count; i > 0; i--) {
        if (quds_sv_eq(s->reflect[i - 1].var, name)) return &s->reflect[i - 1];
    }
    return NULL;
}

static bool reflect_type_is_string(QudsType t) { return t.kind == TY_STRING; }

/* Evaluate `f.<prop>` for a field descriptor bound by `for f in fields_of<T>()`. */
static bool reflect_prop_value(Ctfe *c, const ReflectBinding *rb, QudsStrView prop, QudsSpan sp, CtfeVal *out) {
    QudsType ft = rb->field->type_ref.resolved;
    if (quds_sv_eq_cstr(prop, "name")) { *out = cv_str(c, rb->field->name.data, rb->field->name.len); return true; }
    if (quds_sv_eq_cstr(prop, "index")) { *out = cv_int(rb->index, TY_I64, false); return true; }
    if (quds_sv_eq_cstr(prop, "type_name")) {
        QudsBuf tb;
        quds_buf_init(&tb);
        quds_type_format(ft, &tb);
        *out = cv_str(c, tb.data ? tb.data : "", tb.len);
        quds_buf_free(&tb);
        return true;
    }
    if (quds_sv_eq_cstr(prop, "is_mutable")) { *out = cv_bool(rb->field->is_var); return true; }
    if (quds_sv_eq_cstr(prop, "is_string")) { *out = cv_bool(reflect_type_is_string(ft)); return true; }
    if (quds_sv_eq_cstr(prop, "is_bool")) { *out = cv_bool(ft.kind == TY_BOOL); return true; }
    if (quds_sv_eq_cstr(prop, "is_int")) { *out = cv_bool(quds_type_is_int(ft)); return true; }
    if (quds_sv_eq_cstr(prop, "is_float")) { *out = cv_bool(quds_type_is_float(ft)); return true; }
    if (quds_sv_eq_cstr(prop, "is_numeric")) { *out = cv_bool(quds_type_is_numeric(ft)); return true; }
    if (quds_sv_eq_cstr(prop, "is_list")) { *out = cv_bool(ft.kind == TY_LIST); return true; }
    if (quds_sv_eq_cstr(prop, "is_optional")) { *out = cv_bool(ft.kind == TY_OPTIONAL); return true; }
    if (quds_sv_eq_cstr(prop, "is_object")) {
        *out = cv_bool(ft.kind == TY_VALUE_CLASS || ft.kind == TY_CLASS);
        return true;
    }
    return ctfe_fail(c, sp, "unknown compile-time field property '%.*s' (expected name, index, type_name, "
                     "is_mutable, is_string, is_bool, is_int, is_float, is_numeric, is_list, is_optional, is_object)",
                     (int)prop.len, prop.data);
}

/* --- value helpers ------------------------------------------------------- */

static bool ctfe_to_text(Ctfe *c, const CtfeVal *v, QudsBuf *out, QudsSpan sp) {
    char buf[64];
    switch (v->k) {
        case CV_STR: quds_buf_append_n(out, v->s, v->slen); return true;
        case CV_INT:
            if (ctfe_kind_is_unsigned(v->ity)) snprintf(buf, sizeof(buf), "%llu", (unsigned long long)(uint64_t)v->i);
            else snprintf(buf, sizeof(buf), "%lld", (long long)v->i);
            quds_buf_append(out, buf);
            return true;
        case CV_FLOAT: snprintf(buf, sizeof(buf), "%.15g", v->f); quds_buf_append(out, buf); return true;
        case CV_BOOL: quds_buf_append(out, v->b ? "true" : "false"); return true;
        default: return ctfe_fail(c, sp, "cannot convert %s to String at compile time", cv_kind_name(v));
    }
}

static bool ctfe_values_equal(const CtfeVal *a, const CtfeVal *b) {
    if (a->k == CV_ARRAY && b->k == CV_ARRAY) {
        if (a->arr->len != b->arr->len) return false;
        for (size_t i = 0; i < a->arr->len; i++) {
            if (!ctfe_values_equal(&a->arr->items[i], &b->arr->items[i])) return false;
        }
        return true;
    }
    if (a->k == CV_STR && b->k == CV_STR) return a->slen == b->slen && memcmp(a->s, b->s, a->slen) == 0;
    if (a->k == CV_BOOL && b->k == CV_BOOL) return a->b == b->b;
    if (a->k == CV_INT && b->k == CV_INT) return a->i == b->i;
    if ((a->k == CV_INT || a->k == CV_FLOAT) && (b->k == CV_INT || b->k == CV_FLOAT)) {
        double x = a->k == CV_FLOAT ? a->f : (double)a->i;
        double y = b->k == CV_FLOAT ? b->f : (double)b->i;
        return x == y;
    }
    return false;
}

static bool ctfe_cmp_result(QudsBinOp op, int c3) {
    switch (op) {
        case BINOP_EQ: return c3 == 0;
        case BINOP_NEQ: return c3 != 0;
        case BINOP_LT: return c3 < 0;
        case BINOP_LTE: return c3 <= 0;
        case BINOP_GT: return c3 > 0;
        case BINOP_GTE: return c3 >= 0;
        default: return false;
    }
}

static bool ctfe_is_cmp(QudsBinOp op) {
    return op == BINOP_EQ || op == BINOP_NEQ || op == BINOP_LT || op == BINOP_LTE || op == BINOP_GT || op == BINOP_GTE;
}

static bool ctfe_binop(Ctfe *c, QudsBinOp op, const CtfeVal *l, const CtfeVal *r, QudsSpan sp, CtfeVal *out) {
    if ((op == BINOP_EQ || op == BINOP_NEQ) && (l->k == CV_ARRAY || r->k == CV_ARRAY || l->k == CV_BOOL || r->k == CV_BOOL)) {
        bool eq = ctfe_values_equal(l, r);
        *out = cv_bool(op == BINOP_EQ ? eq : !eq);
        return true;
    }
    if (l->k == CV_BOOL && r->k == CV_BOOL) {
        switch (op) {
            case BINOP_BITAND: *out = cv_bool(l->b && r->b); return true;
            case BINOP_BITOR: *out = cv_bool(l->b || r->b); return true;
            case BINOP_BITXOR: *out = cv_bool(l->b != r->b); return true;
            default: break;
        }
    }
    if (l->k == CV_STR && r->k == CV_STR) {
        if (op == BINOP_ADD) {
            size_t n = l->slen + r->slen;
            char *buf = (char *)quds_arena_alloc(c->s->arena, n + 1, 1);
            if (l->slen) memcpy(buf, l->s, l->slen);
            if (r->slen) memcpy(buf + l->slen, r->s, r->slen);
            buf[n] = '\0';
            CtfeVal v;
            memset(&v, 0, sizeof(v));
            v.k = CV_STR; v.ity = TY_STRING; v.s = buf; v.slen = n;
            *out = v;
            return true;
        }
        if (ctfe_is_cmp(op)) {
            size_t m = l->slen < r->slen ? l->slen : r->slen;
            int c3 = m ? memcmp(l->s, r->s, m) : 0;
            if (c3 == 0) c3 = (l->slen < r->slen) ? -1 : (l->slen > r->slen ? 1 : 0);
            *out = cv_bool(ctfe_cmp_result(op, c3));
            return true;
        }
    }
    bool lnum = (l->k == CV_INT || l->k == CV_FLOAT), rnum = (r->k == CV_INT || r->k == CV_FLOAT);
    if (!lnum || !rnum) {
        return ctfe_fail(c, sp, "unsupported operands for compile-time operator (%s, %s)", cv_kind_name(l), cv_kind_name(r));
    }
    if (l->k == CV_FLOAT || r->k == CV_FLOAT) {
        QudsTypeKind fk = (l->k == CV_FLOAT) ? l->ity : r->ity;
        double x = l->k == CV_FLOAT ? l->f : (ctfe_kind_is_unsigned(l->ity) ? (double)(uint64_t)l->i : (double)l->i);
        double y = r->k == CV_FLOAT ? r->f : (ctfe_kind_is_unsigned(r->ity) ? (double)(uint64_t)r->i : (double)r->i);
        if (ctfe_is_cmp(op)) { *out = cv_bool(ctfe_cmp_result(op, x < y ? -1 : (x > y ? 1 : 0))); return true; }
        switch (op) {
            case BINOP_ADD: *out = cv_float(x + y, fk); return true;
            case BINOP_SUB: *out = cv_float(x - y, fk); return true;
            case BINOP_MUL: *out = cv_float(x * y, fk); return true;
            case BINOP_DIV: *out = cv_float(x / y, fk); return true;
            case BINOP_IDIV:
                if (y == 0.0) return ctfe_fail(c, sp, "division by zero at compile time");
                *out = cv_int((int64_t)(x / y), TY_I64, false);
                return true;
            case BINOP_MOD: {
                double q = x / y;
                if (!(q > -9007199254740992.0 && q < 9007199254740992.0))
                    return ctfe_fail(c, sp, "float '%%' operands out of compile-time range");
                *out = cv_float(x - (double)(long long)q * y, fk);
                return true;
            }
            default: return ctfe_fail(c, sp, "unsupported float operator at compile time");
        }
    }
    QudsTypeKind k = (l->lit && !r->lit) ? r->ity : l->ity;
    bool lit = l->lit && r->lit;
    bool uns = ctfe_kind_is_unsigned(k);
    int64_t a = l->i, b = r->i;
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    if (ctfe_is_cmp(op)) {
        int c3;
        if (uns) c3 = ua < ub ? -1 : (ua > ub ? 1 : 0);
        else c3 = a < b ? -1 : (a > b ? 1 : 0);
        *out = cv_bool(ctfe_cmp_result(op, c3));
        return true;
    }
    int64_t res = 0;
    switch (op) {
        case BINOP_ADD: res = (int64_t)(ua + ub); break;
        case BINOP_SUB: res = (int64_t)(ua - ub); break;
        case BINOP_MUL: res = (int64_t)(ua * ub); break;
        case BINOP_DIV:
        case BINOP_IDIV:
        case BINOP_MOD:
            if (b == 0) return ctfe_fail(c, sp, "division by zero at compile time");
            if (uns) res = (int64_t)(op == BINOP_MOD ? ua % ub : ua / ub);
            else {
                if (a == INT64_MIN && b == -1) return ctfe_fail(c, sp, "integer overflow in compile-time division");
                res = (op == BINOP_MOD) ? a % b : a / b;
            }
            break;
        case BINOP_BITAND: res = a & b; break;
        case BINOP_BITOR: res = a | b; break;
        case BINOP_BITXOR: res = a ^ b; break;
        case BINOP_SHL:
            if (b < 0 || b >= 64) return ctfe_fail(c, sp, "shift amount %lld out of range at compile time", (long long)b);
            res = (int64_t)(ua << b);
            break;
        case BINOP_SHR:
            if (b < 0 || b >= 64) return ctfe_fail(c, sp, "shift amount %lld out of range at compile time", (long long)b);
            res = uns ? (int64_t)(ua >> b) : (a >> b);
            break;
        default: return ctfe_fail(c, sp, "unsupported integer operator at compile time");
    }
    *out = cv_int(res, k, lit);
    return true;
}

/* --- constants ----------------------------------------------------------- */

static bool ctfe_const_value(Ctfe *c, const QudsConstDecl *cd, QudsSpan sp, CtfeVal *out) {
    Sema *s = c->s;
    CtfeCacheEntry *cache = (CtfeCacheEntry *)s->ctfe_cache;
    for (size_t i = 0; i < s->ctfe_cache_count; i++) {
        if (cache[i].cd == cd) { *out = cache[i].v; return true; }
    }
    if (cd->is_static_var) {
        return ctfe_fail(c, sp, "'static var %.*s' is mutable and cannot be read at compile time", (int)cd->name.len, cd->name.data);
    }
    if (!cd->init || cd->is_static_assert) return ctfe_fail(c, sp, "invalid constant reference");
    if (c->depth >= CTFE_MAX_DEPTH) return ctfe_fail(c, sp, "compile-time evaluation nested too deeply (cyclic constant '%.*s'?)", (int)cd->name.len, cd->name.data);
    size_t saved_base = c->frame_base, saved_n = c->nvars;
    uint32_t saved_mod = c->mod_id;
    c->frame_base = c->nvars;
    c->mod_id = cd->mod_id;
    c->depth++;
    bool ok = ctfe_eval(c, cd->init, out);
    if (ok && cd->has_type) ctfe_convert_tr(c, out, &cd->type_ref);
    c->depth--;
    c->nvars = saved_n;
    c->frame_base = saved_base;
    c->mod_id = saved_mod;
    if (!ok) return false;
    if (s->ctfe_cache_count >= s->ctfe_cache_cap) {
        size_t nc = s->ctfe_cache_cap ? s->ctfe_cache_cap * 2 : 16;
        CtfeCacheEntry *next = QUDS_ARENA_NEW_ARRAY(s->arena, CtfeCacheEntry, nc);
        if (s->ctfe_cache_count) memcpy(next, cache, sizeof(CtfeCacheEntry) * s->ctfe_cache_count);
        s->ctfe_cache = next;
        s->ctfe_cache_cap = nc;
        cache = next;
    }
    cache[s->ctfe_cache_count].cd = cd;
    cache[s->ctfe_cache_count].v = *out;
    s->ctfe_cache_count++;
    return true;
}

/* --- calls --------------------------------------------------------------- */

static bool ctfe_resolve_type_arg(Ctfe *c, const QudsExpr *call, QudsType *out) {
    if (call->as.call.type_arg_count == 1) {
        uint32_t saved = c->s->cur_mod_id;
        c->s->cur_mod_id = c->mod_id;
        *out = resolve_type_ref(c->s, &call->as.call.type_args[0]);
        c->s->cur_mod_id = saved;
        return out->kind != TY_ERROR;
    }
    if (call->as.call.arg_count == 1 && call->as.call.args[0].value->kind == EXPR_IDENT) {
        QudsTypeRef tr;
        memset(&tr, 0, sizeof(tr));
        tr.name = call->as.call.args[0].value->as.ident.name;
        tr.span = call->as.call.args[0].value->span;
        uint32_t saved = c->s->cur_mod_id;
        c->s->cur_mod_id = c->mod_id;
        *out = resolve_type_ref(c->s, &tr);
        c->s->cur_mod_id = saved;
        return out->kind != TY_ERROR;
    }
    return false;
}

static size_t reflect_field_count(QudsType t, const QudsFieldDecl **out_fields) {
    if (t.kind == TY_VALUE_CLASS && t.vclass) { *out_fields = t.vclass->fields; return t.vclass->field_count; }
    if (t.kind == TY_CLASS && t.cls) { *out_fields = t.cls->fields; return t.cls->field_count; }
    *out_fields = NULL;
    return (size_t)-1;
}

static bool ctfe_call(Ctfe *c, const QudsExpr *e, CtfeVal *out) {
    const QudsExpr *callee = e->as.call.callee;
    QudsFuncDecl *fn = NULL;
    if (callee->kind == EXPR_IDENT) {
        QudsStrView n = callee->as.ident.name;
        if (quds_sv_eq_cstr(n, "size_of") || quds_sv_eq_cstr(n, "sizeof") ||
            quds_sv_eq_cstr(n, "align_of") || quds_sv_eq_cstr(n, "alignof")) {
            c->needs_c = true;
            return ctfe_fail(c, e->span, "'%.*s' depends on the C memory layout and is only known to the C compiler", (int)n.len, n.data);
        }
        if (quds_sv_eq_cstr(n, "type_name") || quds_sv_eq_cstr(n, "field_count")) {
            QudsType t;
            if (!ctfe_resolve_type_arg(c, e, &t)) return ctfe_fail(c, e->span, "%.*s expects a type: %.*s<T>()", (int)n.len, n.data, (int)n.len, n.data);
            if (quds_sv_eq_cstr(n, "type_name")) {
                QudsBuf tb;
                quds_buf_init(&tb);
                quds_type_format(t, &tb);
                *out = cv_str(c, tb.data ? tb.data : "", tb.len);
                quds_buf_free(&tb);
                return true;
            }
            const QudsFieldDecl *fs = NULL;
            size_t cnt = reflect_field_count(t, &fs);
            if (cnt == (size_t)-1) return ctfe_fail(c, e->span, "field_count<T>() requires a class or value class, got '%s'", quds_type_name(t));
            *out = cv_int((int64_t)cnt, TY_I64, false);
            return true;
        }
        fn = find_top_func_in_mod(c->s->prog, c->mod_id, n);
        if (!fn) {
            return ctfe_fail(c, callee->span, "'%.*s' is not a function that can run at compile time", (int)n.len, n.data);
        }
    } else if (callee->kind == EXPR_FIELD && callee->as.field.object && callee->as.field.object->kind == EXPR_IDENT &&
               !ctfe_find_var(c, callee->as.field.object->as.ident.name)) {
        uint32_t target = 0;
        if (find_mod_alias(c->s->prog, c->mod_id, callee->as.field.object->as.ident.name, &target)) {
            fn = find_top_func_in_mod(c->s->prog, target, callee->as.field.field_name);
        }
        if (!fn) return ctfe_fail(c, callee->span, "method calls are not supported at compile time");
    } else {
        return ctfe_fail(c, callee->span, "only calls to 'const' functions are supported at compile time");
    }
    if (!fn->is_const_fn || fn->is_extern) {
        return ctfe_fail(c, callee->span, "cannot call non-const function '%.*s' at compile time (declare it as 'const %.*s(...)')",
                         (int)fn->name.len, fn->name.data, (int)fn->name.len, fn->name.data);
    }
    if (fn->type_param_count > 0) {
        return ctfe_fail(c, callee->span, "generic function '%.*s' cannot run at compile time yet", (int)fn->name.len, fn->name.data);
    }
    if (c->depth >= CTFE_MAX_DEPTH) {
        return ctfe_fail(c, e->span, "compile-time recursion limit (%d) exceeded in '%.*s'", CTFE_MAX_DEPTH, (int)fn->name.len, fn->name.data);
    }
    size_t np = fn->param_count;
    CtfeVal *vals = np ? QUDS_ARENA_NEW_ARRAY(c->s->arena, CtfeVal, np) : NULL;
    bool *have = np ? QUDS_ARENA_NEW_ARRAY(c->s->arena, bool, np) : NULL;
    if (have) memset(have, 0, sizeof(bool) * np);
    size_t pos = 0;
    for (size_t i = 0; i < e->as.call.arg_count; i++) {
        const QudsArg *a = &e->as.call.args[i];
        size_t idx = np;
        if (a->is_named) {
            for (size_t p = 0; p < np; p++) if (quds_sv_eq(fn->params[p].name, a->name)) { idx = p; break; }
            if (idx == np) return ctfe_fail(c, a->span, "unknown parameter '%.*s'", (int)a->name.len, a->name.data);
        } else {
            idx = pos++;
            if (idx >= np) return ctfe_fail(c, a->span, "too many arguments for '%.*s'", (int)fn->name.len, fn->name.data);
        }
        if (fn->params[idx].is_variadic || fn->params[idx].is_mut || a->is_spread) {
            return ctfe_fail(c, a->span, "variadic and 'mut' parameters are not supported at compile time");
        }
        if (!ctfe_eval(c, a->value, &vals[idx])) return false;
        have[idx] = true;
    }
    size_t saved_base = c->frame_base, saved_n = c->nvars;
    uint32_t saved_mod = c->mod_id;
    c->frame_base = c->nvars;
    c->mod_id = fn->mod_id;
    c->depth++;
    bool ok = true;
    for (size_t p = 0; p < np && ok; p++) {
        CtfeVal v;
        if (have[p]) v = vals[p];
        else if (fn->params[p].default_expr) ok = ctfe_eval(c, fn->params[p].default_expr, &v);
        else ok = ctfe_fail(c, e->span, "missing argument '%.*s' for '%.*s'", (int)fn->params[p].name.len,
                            fn->params[p].name.data, (int)fn->name.len, fn->name.data);
        if (!ok) break;
        v = cv_copy(c, v);
        ctfe_convert_tr(c, &v, &fn->params[p].type_ref);
        ctfe_define(c, fn->params[p].name, v);
    }
    CtfeVal result;
    memset(&result, 0, sizeof(result));
    if (ok) {
        if (fn->is_expr_body) {
            ok = ctfe_eval(c, fn->expr_body, &result);
        } else {
            CtfeFlow fl = ctfe_exec_block(c, &fn->block_body);
            if (fl == CF_ERROR) ok = false;
            else if (fl == CF_RETURN) result = c->ret;
            else if (fl == CF_BREAK || fl == CF_CONTINUE) ok = ctfe_fail(c, e->span, "'break'/'continue' outside of a loop");
        }
    }
    if (ok && fn->has_return_type) ctfe_convert_tr(c, &result, &fn->return_type_ref);
    c->depth--;
    c->nvars = saved_n;
    c->frame_base = saved_base;
    c->mod_id = saved_mod;
    if (!ok) return false;
    *out = result;
    return true;
}

/* --- expressions --------------------------------------------------------- */

static bool ctfe_eval(Ctfe *c, const QudsExpr *e, CtfeVal *out) {
    if (!e) return ctfe_fail(c, c->err_span, "missing expression");
    if (!ctfe_tick(c, e->span)) return false;
    switch (e->kind) {
        case EXPR_INT: {
            bool typed = ctfe_kind_is_int(e->type.kind);
            *out = cv_int(e->as.int_val, typed ? e->type.kind : TY_I64, !typed);
            return true;
        }
        case EXPR_FLOAT: *out = cv_float(e->as.float_val, e->type.kind == TY_F32 ? TY_F32 : TY_F64); return true;
        case EXPR_BOOL: *out = cv_bool(e->as.bool_val); return true;
        case EXPR_STRING: *out = cv_str(c, e->as.str_val.data, e->as.str_val.len); return true;
        case EXPR_INTERP: {
            QudsBuf b;
            quds_buf_init(&b);
            for (size_t i = 0; i < e->as.interp.count; i++) {
                CtfeVal pv;
                if (!ctfe_eval(c, e->as.interp.parts[i], &pv) || !ctfe_to_text(c, &pv, &b, e->as.interp.parts[i]->span)) {
                    quds_buf_free(&b);
                    return false;
                }
            }
            *out = cv_str(c, b.data ? b.data : "", b.len);
            quds_buf_free(&b);
            return true;
        }
        case EXPR_LIST_LIT: {
            if (e->as.list_lit.has_control_elems) return ctfe_fail(c, e->span, "list comprehensions are not supported at compile time");
            CtfeVal a = cv_array(c, e->as.list_lit.count);
            for (size_t i = 0; i < e->as.list_lit.count; i++) {
                if (!ctfe_eval(c, e->as.list_lit.items[i], &a.arr->items[i])) return false;
                a.arr->items[i] = cv_copy(c, a.arr->items[i]);
            }
            *out = a;
            return true;
        }
        case EXPR_ARRAY_REPEAT: {
            CtfeVal v, n;
            if (!ctfe_eval(c, e->as.array_repeat.value, &v) || !ctfe_eval(c, e->as.array_repeat.count_expr, &n)) return false;
            if (n.k != CV_INT || n.i < 0 || n.i > 16 * 1024 * 1024) return ctfe_fail(c, e->span, "invalid compile-time array length");
            CtfeVal a = cv_array(c, (size_t)n.i);
            for (int64_t i = 0; i < n.i; i++) a.arr->items[i] = cv_copy(c, v);
            *out = a;
            return true;
        }
        case EXPR_IDENT: {
            CtfeVar *v = ctfe_find_var(c, e->as.ident.name);
            if (v) { *out = v->v; return true; }
            QudsConstDecl *cd = find_const_in_mod(c->s->prog, c->mod_id, e->as.ident.name);
            if (cd && !cd->is_static_assert) return ctfe_const_value(c, cd, e->span, out);
            if (ctfe_find_reflect(c->s, e->as.ident.name)) {
                return ctfe_fail(c, e->span, "compile-time field '%.*s' is not a value; use '%.*s.name', '%.*s.type_name', or 'obj.(%.*s)'",
                                 (int)e->as.ident.name.len, e->as.ident.name.data, (int)e->as.ident.name.len, e->as.ident.name.data,
                                 (int)e->as.ident.name.len, e->as.ident.name.data, (int)e->as.ident.name.len, e->as.ident.name.data);
            }
            return ctfe_fail(c, e->span, "'%.*s' is not a compile-time value", (int)e->as.ident.name.len, e->as.ident.name.data);
        }
        case EXPR_UNARY: {
            CtfeVal v;
            if (!ctfe_eval(c, e->as.unary.operand, &v)) return false;
            switch (e->as.unary.op) {
                case UNOP_NEG:
                    if (v.k == CV_INT) { *out = cv_int((int64_t)(0ULL - (uint64_t)v.i), v.ity, v.lit); return true; }
                    if (v.k == CV_FLOAT) { *out = cv_float(-v.f, v.ity); return true; }
                    break;
                case UNOP_NOT:
                    if (v.k == CV_BOOL) { *out = cv_bool(!v.b); return true; }
                    break;
                case UNOP_BITNOT:
                    if (v.k == CV_INT) { *out = cv_int(~v.i, v.ity, v.lit); return true; }
                    break;
            }
            return ctfe_fail(c, e->span, "unsupported unary operand (%s) at compile time", cv_kind_name(&v));
        }
        case EXPR_BINARY: {
            QudsBinOp op = e->as.binary.op;
            CtfeVal l, r;
            if (!ctfe_eval(c, e->as.binary.left, &l)) return false;
            if (op == BINOP_AND || op == BINOP_OR) {
                if (l.k != CV_BOOL) return ctfe_fail(c, e->as.binary.left->span, "'and'/'or' operands must be bool");
                if ((op == BINOP_AND && !l.b) || (op == BINOP_OR && l.b)) { *out = l; return true; }
                if (!ctfe_eval(c, e->as.binary.right, &r)) return false;
                if (r.k != CV_BOOL) return ctfe_fail(c, e->as.binary.right->span, "'and'/'or' operands must be bool");
                *out = r;
                return true;
            }
            if (!ctfe_eval(c, e->as.binary.right, &r)) return false;
            return ctfe_binop(c, op, &l, &r, e->span, out);
        }
        case EXPR_CAST: {
            CtfeVal v;
            if (!ctfe_eval(c, e->as.cast.expr, &v)) return false;
            QudsTypeKind k = ctfe_prim_kind(c, &e->as.cast.target);
            if (k == TY_UNKNOWN) return ctfe_fail(c, e->span, "unsupported cast target at compile time");
            if (k == TY_BOOL || k == TY_STRING) {
                if ((k == TY_BOOL && v.k == CV_BOOL) || (k == TY_STRING && v.k == CV_STR)) { *out = v; return true; }
                return ctfe_fail(c, e->span, "unsupported cast at compile time");
            }
            if (v.k == CV_BOOL && ctfe_kind_is_int(k)) { *out = cv_int(v.b ? 1 : 0, k, false); return true; }
            ctfe_convert_kind(&v, k);
            if (v.k != CV_INT && v.k != CV_FLOAT) return ctfe_fail(c, e->span, "unsupported cast of %s at compile time", cv_kind_name(&v));
            *out = v;
            return true;
        }
        case EXPR_IF: {
            CtfeVal cv;
            if (!ctfe_eval(c, e->as.if_expr.cond, &cv)) return false;
            if (cv.k != CV_BOOL) return ctfe_fail(c, e->as.if_expr.cond->span, "if-expression condition must be bool");
            return ctfe_eval(c, cv.b ? e->as.if_expr.then_expr : e->as.if_expr.else_expr, out);
        }
        case EXPR_INDEX: {
            CtfeVal obj, idx;
            if (!ctfe_eval(c, e->as.index_expr.object, &obj) || !ctfe_eval(c, e->as.index_expr.index, &idx)) return false;
            if (idx.k != CV_INT) return ctfe_fail(c, e->as.index_expr.index->span, "index must be an integer");
            if (obj.k == CV_ARRAY) {
                if (idx.i < 0 || (uint64_t)idx.i >= obj.arr->len) {
                    return ctfe_fail(c, e->span, "index %lld out of bounds (length %zu) at compile time", (long long)idx.i, obj.arr->len);
                }
                *out = obj.arr->items[idx.i];
                return true;
            }
            return ctfe_fail(c, e->span, "indexing %s is not supported at compile time", cv_kind_name(&obj));
        }
        case EXPR_FIELD: {
            const QudsExpr *obj = e->as.field.object;
            QudsStrView fname = e->as.field.field_name;
            if (e->as.field.reflect_var.len > 0) {
                return ctfe_fail(c, e->span, "'obj.(%.*s)' reads a runtime field and cannot run at compile time",
                                 (int)e->as.field.reflect_var.len, e->as.field.reflect_var.data);
            }
            if (obj && obj->kind == EXPR_IDENT && !ctfe_find_var(c, obj->as.ident.name)) {
                const ReflectBinding *rb = ctfe_find_reflect(c->s, obj->as.ident.name);
                if (rb) return reflect_prop_value(c, rb, fname, e->span, out);
                uint32_t target = 0;
                if (find_mod_alias(c->s->prog, c->mod_id, obj->as.ident.name, &target)) {
                    QudsConstDecl *cd = find_const_in_mod(c->s->prog, target, fname);
                    if (cd && !cd->is_static_assert) return ctfe_const_value(c, cd, e->span, out);
                    return ctfe_fail(c, e->span, "'%.*s.%.*s' is not a compile-time constant", (int)obj->as.ident.name.len,
                                     obj->as.ident.name.data, (int)fname.len, fname.data);
                }
                QudsSealedDecl *esd = find_sealed_in_mod(c->s->prog, c->mod_id, obj->as.ident.name);
                if (esd && esd->is_enum && quds_sv_eq_cstr(fname, "count")) {
                    *out = cv_int((int64_t)esd->variant_count, TY_I64, false);
                    return true;
                }
                if (!find_const_in_mod(c->s->prog, c->mod_id, obj->as.ident.name)) {
                    return ctfe_fail(c, e->span, "'%.*s.%.*s' is not a compile-time value", (int)obj->as.ident.name.len,
                                     obj->as.ident.name.data, (int)fname.len, fname.data);
                }
            }
            CtfeVal v;
            if (!ctfe_eval(c, obj, &v)) return false;
            if (v.k == CV_ARRAY && (quds_sv_eq_cstr(fname, "length") || quds_sv_eq_cstr(fname, "len"))) {
                *out = cv_int((int64_t)v.arr->len, TY_I64, false);
                return true;
            }
            if (v.k == CV_STR) {
                if (quds_sv_eq_cstr(fname, "byteLength")) { *out = cv_int((int64_t)v.slen, TY_I64, false); return true; }
                if (quds_sv_eq_cstr(fname, "isEmpty")) { *out = cv_bool(v.slen == 0); return true; }
                if (quds_sv_eq_cstr(fname, "charLength")) {
                    int64_t n = 0;
                    for (size_t i = 0; i < v.slen; i++) if (((unsigned char)v.s[i] & 0xC0) != 0x80) n++;
                    *out = cv_int(n, TY_I64, false);
                    return true;
                }
            }
            return ctfe_fail(c, e->span, "property '%.*s' of %s is not available at compile time", (int)fname.len, fname.data, cv_kind_name(&v));
        }
        case EXPR_CALL: return ctfe_call(c, e, out);
        default:
            return ctfe_fail(c, e->span, "this expression cannot be evaluated at compile time");
    }
}

/* --- statements ---------------------------------------------------------- */

static CtfeVal *ctfe_lvalue(Ctfe *c, const QudsExpr *e) {
    if (e->kind == EXPR_IDENT) {
        CtfeVar *v = ctfe_find_var(c, e->as.ident.name);
        if (v) return &v->v;
        ctfe_fail(c, e->span, "cannot assign to '%.*s' at compile time", (int)e->as.ident.name.len, e->as.ident.name.data);
        return NULL;
    }
    if (e->kind == EXPR_INDEX) {
        CtfeVal idx;
        if (!ctfe_eval(c, e->as.index_expr.index, &idx)) return NULL;
        if (idx.k != CV_INT) { ctfe_fail(c, e->as.index_expr.index->span, "index must be an integer"); return NULL; }
        CtfeVal *base = ctfe_lvalue(c, e->as.index_expr.object);
        if (!base) return NULL;
        if (base->k != CV_ARRAY) { ctfe_fail(c, e->span, "only fixed arrays can be indexed at compile time"); return NULL; }
        if (idx.i < 0 || (uint64_t)idx.i >= base->arr->len) {
            ctfe_fail(c, e->span, "index %lld out of bounds (length %zu) at compile time", (long long)idx.i, base->arr->len);
            return NULL;
        }
        return &base->arr->items[idx.i];
    }
    ctfe_fail(c, e->span, "unsupported assignment target at compile time");
    return NULL;
}

static CtfeFlow ctfe_loop_body(Ctfe *c, const QudsBlock *b, bool *stop) {
    CtfeFlow f = ctfe_exec_block(c, b);
    *stop = false;
    if (f == CF_BREAK) { *stop = true; return CF_NORMAL; }
    if (f == CF_CONTINUE) return CF_NORMAL;
    if (f == CF_RETURN || f == CF_ERROR) { *stop = true; return f; }
    return CF_NORMAL;
}

static CtfeFlow ctfe_exec(Ctfe *c, const QudsStmt *st) {
    if (!ctfe_tick(c, st->span)) return CF_ERROR;
    switch (st->kind) {
        case STMT_BINDING: {
            CtfeVal v;
            if (!ctfe_eval(c, st->as.binding.init, &v)) return CF_ERROR;
            v = cv_copy(c, v);
            if (st->as.binding.has_type) ctfe_convert_tr(c, &v, &st->as.binding.type_ref);
            if (st->as.binding.is_bare) {
                CtfeVar *ex = ctfe_find_var(c, st->as.binding.name);
                if (ex) { ctfe_store(c, &ex->v, v); return CF_NORMAL; }
                QudsConstDecl *cd = find_const_in_mod(c->s->prog, c->mod_id, st->as.binding.name);
                if (cd && cd->is_static_var) {
                    ctfe_fail(c, st->span, "cannot modify 'static var %.*s' at compile time", (int)cd->name.len, cd->name.data);
                    return CF_ERROR;
                }
            }
            ctfe_define(c, st->as.binding.name, v);
            return c->failed ? CF_ERROR : CF_NORMAL;
        }
        case STMT_ASSIGN: {
            CtfeVal v;
            if (!ctfe_eval(c, st->as.assign.value, &v)) return CF_ERROR;
            CtfeVal *slot = ctfe_lvalue(c, st->as.assign.target);
            if (!slot) return CF_ERROR;
            if (st->as.assign.op != ASSIGN_EQ) {
                QudsBinOp op = BINOP_ADD;
                switch (st->as.assign.op) {
                    case ASSIGN_ADD: op = BINOP_ADD; break;
                    case ASSIGN_SUB: op = BINOP_SUB; break;
                    case ASSIGN_MUL: op = BINOP_MUL; break;
                    case ASSIGN_DIV: op = BINOP_DIV; break;
                    case ASSIGN_MOD: op = BINOP_MOD; break;
                    default: break;
                }
                CtfeVal old = *slot, res;
                if (!ctfe_binop(c, op, &old, &v, st->span, &res)) return CF_ERROR;
                v = res;
            }
            ctfe_store(c, slot, v);
            return CF_NORMAL;
        }
        case STMT_IF: {
            for (size_t i = 0; i < st->as.if_stmt.branch_count; i++) {
                const QudsIfBranch *br = &st->as.if_stmt.branches[i];
                bool take = true;
                if (br->cond) {
                    CtfeVal cv;
                    if (!ctfe_eval(c, br->cond, &cv)) return CF_ERROR;
                    if (cv.k != CV_BOOL) { ctfe_fail(c, br->cond->span, "if condition must be bool"); return CF_ERROR; }
                    take = cv.b;
                }
                if (take) return ctfe_exec_block(c, &br->body);
            }
            return CF_NORMAL;
        }
        case STMT_WHEN: {
            bool taken = false;
            if (!eval_when_cond(c->s, st->as.when_stmt.cond, &taken)) {
                ctfe_fail(c, st->span, "unsupported 'when' condition at compile time");
                return CF_ERROR;
            }
            if (taken) return ctfe_exec_block(c, &st->as.when_stmt.then_body);
            if (st->as.when_stmt.has_else) return ctfe_exec_block(c, &st->as.when_stmt.else_body);
            return CF_NORMAL;
        }
        case STMT_WHILE: {
            for (;;) {
                CtfeVal cv;
                if (!ctfe_eval(c, st->as.while_stmt.cond, &cv)) return CF_ERROR;
                if (cv.k != CV_BOOL) { ctfe_fail(c, st->as.while_stmt.cond->span, "while condition must be bool"); return CF_ERROR; }
                if (!cv.b) break;
                bool stop = false;
                CtfeFlow f = ctfe_loop_body(c, &st->as.while_stmt.body, &stop);
                if (stop) return f;
            }
            return CF_NORMAL;
        }
        case STMT_FOR_RANGE: {
            CtfeVal sv, ev, stv;
            if (!ctfe_eval(c, st->as.for_range.start, &sv) || !ctfe_eval(c, st->as.for_range.end, &ev)) return CF_ERROR;
            int64_t step = 1;
            if (st->as.for_range.step) {
                if (!ctfe_eval(c, st->as.for_range.step, &stv)) return CF_ERROR;
                if (stv.k != CV_INT) { ctfe_fail(c, st->span, "range step must be an integer"); return CF_ERROR; }
                step = stv.i;
            }
            if (sv.k != CV_INT || ev.k != CV_INT) { ctfe_fail(c, st->span, "range bounds must be integers"); return CF_ERROR; }
            if (step == 0) { ctfe_fail(c, st->span, "range step cannot be 0"); return CF_ERROR; }
            for (int64_t i = sv.i;; i += step) {
                if (step > 0 && (st->as.for_range.inclusive ? i > ev.i : i >= ev.i)) break;
                if (step < 0 && (st->as.for_range.inclusive ? i < ev.i : i <= ev.i)) break;
                size_t mark = c->nvars;
                ctfe_define(c, st->as.for_range.var_name, cv_int(i, TY_I64, false));
                bool stop = false;
                CtfeFlow f = ctfe_loop_body(c, &st->as.for_range.body, &stop);
                c->nvars = mark;
                if (stop) return f;
                if (c->failed) return CF_ERROR;
            }
            return CF_NORMAL;
        }
        case STMT_FOR_IN: {
            CtfeVal it;
            if (!ctfe_eval(c, st->as.for_in.iterable, &it)) return CF_ERROR;
            if (it.k != CV_ARRAY) { ctfe_fail(c, st->as.for_in.iterable->span, "'for ... in' at compile time expects a fixed array"); return CF_ERROR; }
            for (size_t i = 0; i < it.arr->len; i++) {
                size_t mark = c->nvars;
                ctfe_define(c, st->as.for_in.var_name, cv_copy(c, it.arr->items[i]));
                bool stop = false;
                CtfeFlow f = ctfe_loop_body(c, &st->as.for_in.body, &stop);
                c->nvars = mark;
                if (stop) return f;
                if (c->failed) return CF_ERROR;
            }
            return CF_NORMAL;
        }
        case STMT_REPEAT: {
            CtfeVal n;
            if (!ctfe_eval(c, st->as.repeat_stmt.count, &n)) return CF_ERROR;
            if (n.k != CV_INT) { ctfe_fail(c, st->span, "repeat count must be an integer"); return CF_ERROR; }
            for (int64_t i = 0; i < n.i; i++) {
                bool stop = false;
                CtfeFlow f = ctfe_loop_body(c, &st->as.repeat_stmt.body, &stop);
                if (stop) return f;
            }
            return CF_NORMAL;
        }
        case STMT_RETURN: {
            memset(&c->ret, 0, sizeof(c->ret));
            if (st->as.ret.value) {
                CtfeVal v;
                if (!ctfe_eval(c, st->as.ret.value, &v)) return CF_ERROR;
                c->ret = v;
            }
            return CF_RETURN;
        }
        case STMT_BREAK: return CF_BREAK;
        case STMT_CONTINUE: return CF_CONTINUE;
        case STMT_EXPR: {
            CtfeVal v;
            return ctfe_eval(c, st->as.expr_stmt.expr, &v) ? CF_NORMAL : CF_ERROR;
        }
        case STMT_PANIC: {
            CtfeVal v;
            QudsBuf b;
            quds_buf_init(&b);
            if (st->as.panic_stmt.value && ctfe_eval(c, st->as.panic_stmt.value, &v)) ctfe_to_text(c, &v, &b, st->span);
            c->failed = false;
            ctfe_fail(c, st->span, "panic during compile-time evaluation: %.*s", (int)b.len, b.data ? b.data : "");
            quds_buf_free(&b);
            return CF_ERROR;
        }
        case STMT_PRINT:
            ctfe_fail(c, st->span, "'print' is not allowed during compile-time evaluation");
            return CF_ERROR;
        default:
            ctfe_fail(c, st->span, "this statement cannot run at compile time");
            return CF_ERROR;
    }
}

static CtfeFlow ctfe_exec_block(Ctfe *c, const QudsBlock *b) {
    size_t mark = c->nvars;
    for (size_t i = 0; i < b->count; i++) {
        CtfeFlow f = ctfe_exec(c, b->stmts[i]);
        if (f != CF_NORMAL) { c->nvars = mark; return f; }
    }
    c->nvars = mark;
    return CF_NORMAL;
}

/* --- entry points -------------------------------------------------------- */

static void ctfe_init(Ctfe *c, Sema *s, QudsSpan sp) {
    memset(c, 0, sizeof(*c));
    c->s = s;
    c->mod_id = sema_cur_mod(s);
    c->err_span = sp;
}

static void ctfe_free(Ctfe *c) {
    free(c->vars);
    c->vars = NULL;
    c->nvars = c->cap = 0;
}

/* Evaluate `e` in the current module. On failure, `c->err` / `c->err_span` explain why. */
static bool ctfe_eval_root(Sema *s, const QudsExpr *e, Ctfe *c, CtfeVal *out) {
    ctfe_init(c, s, e ? e->span : (QudsSpan){0});
    bool ok = ctfe_eval(c, e, out);
    ctfe_free(c);
    return ok && !c->failed;
}

/* Convert a compile-time value back into literal AST of type `t`. */
static QudsExpr *ctfe_materialize(Sema *s, const CtfeVal *v, QudsType t, QudsSpan sp, char *err, size_t errsz) {
    QudsExpr *e = QUDS_ARENA_NEW(s->arena, QudsExpr);
    memset(e, 0, sizeof(*e));
    e->span = sp;
    e->type = t;
    if (ctfe_kind_is_int(t.kind)) {
        if (v->k != CV_INT) goto mismatch;
        e->kind = EXPR_INT;
        e->as.int_val = ctfe_wrap(t.kind, v->i);
        return e;
    }
    if (t.kind == TY_F32 || t.kind == TY_F64) {
        if (v->k == CV_FLOAT) { e->kind = EXPR_FLOAT; e->as.float_val = v->f; return e; }
        if (v->k == CV_INT) { e->kind = EXPR_FLOAT; e->as.float_val = (double)v->i; return e; }
        goto mismatch;
    }
    if (t.kind == TY_BOOL) {
        if (v->k != CV_BOOL) goto mismatch;
        e->kind = EXPR_BOOL;
        e->as.bool_val = v->b;
        return e;
    }
    if (t.kind == TY_STRING) {
        if (v->k != CV_STR) goto mismatch;
        e->kind = EXPR_STRING;
        char *buf = (char *)quds_arena_alloc(s->arena, v->slen + 1, 1);
        if (v->slen) memcpy(buf, v->s, v->slen);
        buf[v->slen] = '\0';
        e->as.str_val.data = buf;
        e->as.str_val.len = v->slen;
        return e;
    }
    if (t.kind == TY_ARRAY && t.elem) {
        if (v->k != CV_ARRAY) goto mismatch;
        if ((int64_t)v->arr->len != t.array_len) {
            snprintf(err, errsz, "compile-time array has %zu elements but type '%s' expects %lld",
                     v->arr->len, quds_type_name(t), (long long)t.array_len);
            return NULL;
        }
        e->kind = EXPR_LIST_LIT;
        size_t n = v->arr->len;
        e->as.list_lit.items = QUDS_ARENA_NEW_ARRAY(s->arena, QudsExpr *, n ? n : 1);
        e->as.list_lit.elems = QUDS_ARENA_NEW_ARRAY(s->arena, QudsListElem *, n ? n : 1);
        e->as.list_lit.count = n;
        e->as.list_lit.elem_count = n;
        for (size_t i = 0; i < n; i++) {
            QudsExpr *it = ctfe_materialize(s, &v->arr->items[i], *t.elem, sp, err, errsz);
            if (!it) return NULL;
            e->as.list_lit.items[i] = it;
            QudsListElem *le = QUDS_ARENA_NEW(s->arena, QudsListElem);
            memset(le, 0, sizeof(*le));
            le->kind = LELEM_EXPR;
            le->span = sp;
            le->expr = it;
            e->as.list_lit.elems[i] = le;
        }
        return e;
    }
    snprintf(err, errsz, "a compile-time value of type '%s' cannot be stored in a constant (supported: integers, floats, bool, String, fixed arrays)",
             quds_type_name(t));
    return NULL;
mismatch:
    snprintf(err, errsz, "compile-time result is %s but '%s' was expected", cv_kind_name(v), quds_type_name(t));
    return NULL;
}

static bool expr_mentions_layout(const QudsExpr *e) {
    if (!e) return false;
    switch (e->kind) {
        case EXPR_CALL:
            if (e->as.call.callee && e->as.call.callee->kind == EXPR_IDENT) {
                QudsStrView n = e->as.call.callee->as.ident.name;
                if (quds_sv_eq_cstr(n, "size_of") || quds_sv_eq_cstr(n, "sizeof") ||
                    quds_sv_eq_cstr(n, "align_of") || quds_sv_eq_cstr(n, "alignof")) return true;
            }
            for (size_t i = 0; i < e->as.call.arg_count; i++) if (expr_mentions_layout(e->as.call.args[i].value)) return true;
            return false;
        case EXPR_UNARY: return expr_mentions_layout(e->as.unary.operand);
        case EXPR_BINARY: return expr_mentions_layout(e->as.binary.left) || expr_mentions_layout(e->as.binary.right);
        case EXPR_CAST: return expr_mentions_layout(e->as.cast.expr);
        case EXPR_IF:
            return expr_mentions_layout(e->as.if_expr.cond) || expr_mentions_layout(e->as.if_expr.then_expr) ||
                   expr_mentions_layout(e->as.if_expr.else_expr);
        default: return false;
    }
}

/* For `static_assert` conditions that the C compiler must finish (size_of/align_of):
 * replace every layout-independent, already type-checked sub-expression with its
 * literal value so `_Static_assert` only sees C integer constant expressions. */
static void ctfe_fold_for_c(Sema *s, QudsExpr *e) {
    if (!e) return;
    if (!expr_mentions_layout(e)) {
        if (e->kind == EXPR_INT || e->kind == EXPR_BOOL || e->kind == EXPR_FLOAT) return;
        Ctfe c;
        CtfeVal v;
        if (ctfe_eval_root(s, e, &c, &v)) {
            char err[160];
            QudsExpr *lit = ctfe_materialize(s, &v, e->type, e->span, err, sizeof(err));
            if (lit) *e = *lit;
        }
        return;
    }
    switch (e->kind) {
        case EXPR_UNARY: ctfe_fold_for_c(s, e->as.unary.operand); break;
        case EXPR_BINARY: ctfe_fold_for_c(s, e->as.binary.left); ctfe_fold_for_c(s, e->as.binary.right); break;
        case EXPR_CAST: ctfe_fold_for_c(s, e->as.cast.expr); break;
        case EXPR_IF:
            ctfe_fold_for_c(s, e->as.if_expr.cond);
            ctfe_fold_for_c(s, e->as.if_expr.then_expr);
            ctfe_fold_for_c(s, e->as.if_expr.else_expr);
            break;
        default: break;
    }
}

static bool expr_has_call(const QudsProgram *prog, uint32_t mod, const QudsExpr *e, int depth) {
    if (!e || depth > 64) return false;
    switch (e->kind) {
        case EXPR_CALL: {
            const QudsExpr *callee = e->as.call.callee;
            const QudsFuncDecl *fn = NULL;
            if (!callee) return false;
            if (callee->kind == EXPR_IDENT) {
                QudsStrView n = callee->as.ident.name;
                fn = find_top_func_in_mod(prog, mod, n);
                if (!fn && (quds_sv_eq_cstr(n, "type_name") || quds_sv_eq_cstr(n, "field_count"))) return true;
            } else if (callee->kind == EXPR_FIELD && callee->as.field.object && callee->as.field.object->kind == EXPR_IDENT) {
                uint32_t target = 0;
                if (find_mod_alias(prog, mod, callee->as.field.object->as.ident.name, &target))
                    fn = find_top_func_in_mod(prog, target, callee->as.field.field_name);
            }
            return fn && fn->is_const_fn;
        }
        case EXPR_IDENT: {
            QudsConstDecl *cd = find_const_in_mod(prog, mod, e->as.ident.name);
            return cd && cd->ctfe_deferred;
        }
        case EXPR_FIELD: return expr_has_call(prog, mod, e->as.field.object, depth + 1);
        case EXPR_UNARY: return expr_has_call(prog, mod, e->as.unary.operand, depth + 1);
        case EXPR_BINARY: return expr_has_call(prog, mod, e->as.binary.left, depth + 1) || expr_has_call(prog, mod, e->as.binary.right, depth + 1);
        case EXPR_CAST: return expr_has_call(prog, mod, e->as.cast.expr, depth + 1);
        case EXPR_INDEX: return expr_has_call(prog, mod, e->as.index_expr.object, depth + 1) || expr_has_call(prog, mod, e->as.index_expr.index, depth + 1);
        case EXPR_IF:
            return expr_has_call(prog, mod, e->as.if_expr.cond, depth + 1) || expr_has_call(prog, mod, e->as.if_expr.then_expr, depth + 1) ||
                   expr_has_call(prog, mod, e->as.if_expr.else_expr, depth + 1);
        case EXPR_INTERP:
            for (size_t i = 0; i < e->as.interp.count; i++) if (expr_has_call(prog, mod, e->as.interp.parts[i], depth + 1)) return true;
            return false;
        case EXPR_LIST_LIT:
            for (size_t i = 0; i < e->as.list_lit.count; i++) if (expr_has_call(prog, mod, e->as.list_lit.items[i], depth + 1)) return true;
            return false;
        case EXPR_ARRAY_REPEAT:
            return expr_has_call(prog, mod, e->as.array_repeat.value, depth + 1) || expr_has_call(prog, mod, e->as.array_repeat.count_expr, depth + 1);
        default: return false;
    }
}

static bool ctfe_eval_int(Sema *s, const QudsExpr *e, int64_t *out) {
    Ctfe c;
    CtfeVal v;
    if (!ctfe_eval_root(s, e, &c, &v) || v.k != CV_INT) return false;
    *out = v.i;
    return true;
}

static bool ctfe_eval_bool(Sema *s, const QudsExpr *e, bool *out) {
    Ctfe c;
    CtfeVal v;
    if (!ctfe_eval_root(s, e, &c, &v) || v.k != CV_BOOL) return false;
    *out = v.b;
    return true;
}
