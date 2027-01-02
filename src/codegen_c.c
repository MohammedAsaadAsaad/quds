#include "codegen_c.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct OwnedVar {
    char c_name[128];
    uint32_t sym_id;
    QudsType type;
    bool moved_out;
} OwnedVar;

typedef struct EmitScope {
    OwnedVar *vars;
    size_t var_count;
    size_t var_cap;
    const QudsBlock *defers;
    size_t defer_count;
    size_t defer_cap;
    char arena_c_name[128];
    bool has_arena;
    bool is_loop;
    bool is_try_catch;
    uint32_t try_catch_id;
    QudsType try_catch_err_type;
} EmitScope;

typedef struct HoistedExpr {
    const QudsExpr *node;
    uint32_t tmp_id;
    bool is_match;
    bool is_async_aw;
    bool is_temp_str;
} HoistedExpr;

typedef struct Emitter {
    const QudsProgram *prog;
    const QudsSource *src;
    QudsCodegenOptions opts;
    QudsBuf *out;
    int indent;
    uint32_t tmp_counter;
    const QudsFuncDecl *cur_func;
    EmitScope *scopes;
    size_t scope_count;
    size_t scope_cap;
    HoistedExpr *hoisted;
    size_t hoisted_count;
    size_t hoisted_cap;
    bool in_async_sm;
    uint32_t async_state_counter;
    uint32_t sm_sym_ids[64];
    size_t sm_sym_count;
} Emitter;

static bool is_sm_var(const Emitter *em, uint32_t sym_id) {
    if (!em->in_async_sm) return false;
    for (size_t i = 0; i < em->sm_sym_count; i++) {
        if (em->sm_sym_ids[i] == sym_id) return true;
    }
    return false;
}

static void emit_indent(Emitter *em) {
    for (int i = 0; i < em->indent; i++) quds_buf_append(em->out, "    ");
}

static void emit_escaped_c_str(QudsBuf *out, const char *data, size_t len) {
    quds_buf_push_char(out, '"');
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)data[i];
        switch (c) {
            case '\\': quds_buf_append(out, "\\\\"); break;
            case '"': quds_buf_append(out, "\\\""); break;
            case '\n': quds_buf_append(out, "\\n"); break;
            case '\r': quds_buf_append(out, "\\r"); break;
            case '\t': quds_buf_append(out, "\\t"); break;
            case '\0': quds_buf_append(out, "\\0"); break;
            default:
                if (c < 0x20) quds_buf_appendf(out, "\\x%02x", c);
                else quds_buf_push_char(out, (char)c);
                break;
        }
    }
    quds_buf_push_char(out, '"');
}

static void emit_line_directive(Emitter *em, QudsSpan span) {
    if (!em->opts.emit_line_directives || span.line == 0) return;
    const char *fname = (em->src && em->src->filename) ? em->src->filename : "<quds>";
    quds_buf_appendf(em->out, "#line %u ", span.line);
    emit_escaped_c_str(em->out, fname, strlen(fname));
    quds_buf_push_char(em->out, '\n');
}

static const char *callconv_c_macro(QudsCallConv cc) {
    switch (cc) {
        case CC_STDCALL: return "QUDS_CALLCONV_STDCALL ";
        case CC_WIN64: return "QUDS_CALLCONV_WIN64 ";
        case CC_SYSV64: return "QUDS_CALLCONV_SYSV64 ";
        default: return "";
    }
}

static void format_c_type(QudsType t, QudsBuf *out) {
    switch (t.kind) {
        case TY_VOID: quds_buf_append(out, "void"); break;
        case TY_BOOL: quds_buf_append(out, "bool"); break;
        case TY_I8: quds_buf_append(out, "int8_t"); break;
        case TY_I16: quds_buf_append(out, "int16_t"); break;
        case TY_I32: quds_buf_append(out, "int32_t"); break;
        case TY_I64: quds_buf_append(out, "int64_t"); break;
        case TY_U8: quds_buf_append(out, "uint8_t"); break;
        case TY_U16: quds_buf_append(out, "uint16_t"); break;
        case TY_U32: quds_buf_append(out, "uint32_t"); break;
        case TY_U64: quds_buf_append(out, "uint64_t"); break;
        case TY_ISIZE: quds_buf_append(out, "ptrdiff_t"); break;
        case TY_USIZE: quds_buf_append(out, "size_t"); break;
        case TY_C_INT: quds_buf_append(out, "int"); break;
        case TY_C_UINT: quds_buf_append(out, "unsigned int"); break;
        case TY_C_LONG: quds_buf_append(out, "long"); break;
        case TY_C_ULONG: quds_buf_append(out, "unsigned long"); break;
        case TY_F32: quds_buf_append(out, "float"); break;
        case TY_F64: quds_buf_append(out, "double"); break;
        case TY_STRING: quds_buf_append(out, "QudsString"); break;
        case TY_ARENA: quds_buf_append(out, "QudsRtArena"); break;
        case TY_FUTURE: quds_buf_append(out, "QudsFuture"); break;
        case TY_MUTEX: quds_buf_append(out, "QudsMutex"); break;
        case TY_CHANNEL:
            if (quds_type_is_generic_channel(t)) {
                quds_buf_append(out, "quds_");
                quds_type_mangle(t, out);
            } else {
                quds_buf_append(out, "QudsChannel");
            }
            break;
        case TY_TASK: quds_buf_append(out, "QudsTask"); break;
        case TY_TASK_GROUP: quds_buf_append(out, "QudsTaskGroup"); break;
        case TY_PTR:
            if (t.elem) format_c_type(*t.elem, out);
            else quds_buf_append(out, "void");
            quds_buf_append(out, " *");
            break;
        case TY_VALUE_CLASS: {
            QudsStrView n = t.vclass->mangled_name.len ? t.vclass->mangled_name : t.vclass->name;
            quds_buf_appendf(out, "quds_t_%.*s", (int)n.len, n.data);
            break;
        }
        case TY_CLASS:
            quds_buf_appendf(out, "quds_cls_%.*s *", (int)t.cls->name.len, t.cls->name.data);
            break;
        case TY_WEAK:
            quds_buf_append(out, "QudsWeakRef");
            break;
        case TY_INTERFACE:
            quds_buf_appendf(out, "quds_if_%.*s", (int)t.iface->name.len, t.iface->name.data);
            break;
        case TY_SEALED:
            quds_buf_appendf(out, "quds_sd_%.*s", (int)t.sealed->name.len, t.sealed->name.data);
            break;
        case TY_FUNC:
        case TY_CFN:
        case TY_ARRAY:
        case TY_SLICE:
        case TY_LIST:
        case TY_MAP:
        case TY_OPTIONAL:
        case TY_RESULT:
            quds_buf_append(out, "quds_");
            quds_type_mangle(t, out);
            break;
        default:
            quds_buf_append(out, "int64_t");
            break;
    }
}

static void emit_c_type(Emitter *em, QudsType t) { format_c_type(t, em->out); }

static void emit_drop_call(QudsBuf *out, QudsType t, const char *val_expr) {
    if (!quds_type_needs_drop(t)) return;
    switch (t.kind) {
        case TY_STRING: quds_buf_appendf(out, "quds_str_release(%s)", val_expr); break;
        case TY_ARENA: quds_buf_appendf(out, "quds_rt_arena_destroy(&(%s))", val_expr); break;
        case TY_FUTURE: quds_buf_appendf(out, "quds_future_drop(%s)", val_expr); break;
        case TY_MUTEX: quds_buf_appendf(out, "quds_mutex_release(%s)", val_expr); break;
        case TY_CHANNEL:
            if (quds_type_is_generic_channel(t)) {
                QudsBuf m; quds_buf_init(&m); quds_type_mangle(t, &m);
                quds_buf_appendf(out, "quds_drop_%s(%s)", m.data, val_expr);
                quds_buf_free(&m);
            } else {
                quds_buf_appendf(out, "quds_chan_release(%s)", val_expr);
            }
            break;
        case TY_TASK: quds_buf_appendf(out, "quds_task_release(%s)", val_expr); break;
        case TY_TASK_GROUP: quds_buf_appendf(out, "quds_task_group_wait_all(&(%s))", val_expr); break;
        case TY_CLASS: quds_buf_appendf(out, "quds_rc_release((QudsRcHeader *)(%s))", val_expr); break;
        case TY_WEAK: quds_buf_appendf(out, "quds_weak_release(%s)", val_expr); break;
        case TY_INTERFACE: quds_buf_appendf(out, "quds_rc_release((%s).obj)", val_expr); break;
        case TY_SEALED:
            quds_buf_appendf(out, "quds_drop_sd_%.*s(%s)", (int)t.sealed->name.len, t.sealed->name.data, val_expr);
            break;
        case TY_FUNC: {
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(t, &m);
            quds_buf_appendf(out, "quds_drop_%s(%s)", m.data, val_expr);
            quds_buf_free(&m);
            break;
        }
        case TY_ARRAY:
        case TY_LIST:
        case TY_MAP:
        case TY_OPTIONAL:
        case TY_RESULT: {
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(t, &m);
            quds_buf_appendf(out, "quds_drop_%s(%s)", m.data, val_expr);
            quds_buf_free(&m);
            break;
        }
        case TY_VALUE_CLASS: {
            QudsStrView n = t.vclass->mangled_name.len ? t.vclass->mangled_name : t.vclass->name;
            quds_buf_appendf(out, "quds_drop_v_%.*s(%s)", (int)n.len, n.data, val_expr);
            break;
        }
        default: break;
    }
}

static void emit_retain_expr(QudsBuf *out, QudsType t, const char *val_expr) {
    if (!quds_type_needs_drop(t)) { quds_buf_append(out, val_expr); return; }
    switch (t.kind) {
        case TY_STRING: quds_buf_appendf(out, "quds_str_retain(%s)", val_expr); break;
        case TY_MUTEX: quds_buf_appendf(out, "quds_mutex_retain(%s)", val_expr); break;
        case TY_CHANNEL:
            if (quds_type_is_generic_channel(t)) {
                QudsBuf m; quds_buf_init(&m); quds_type_mangle(t, &m);
                quds_buf_appendf(out, "quds_retain_%s(%s)", m.data, val_expr);
                quds_buf_free(&m);
            } else {
                quds_buf_appendf(out, "quds_chan_retain(%s)", val_expr);
            }
            break;
        case TY_TASK: quds_buf_appendf(out, "quds_task_retain(%s)", val_expr); break;
        case TY_CLASS:
            quds_buf_appendf(out, "quds_retain_cls_%.*s(%s)", (int)t.cls->name.len, t.cls->name.data, val_expr);
            break;
        case TY_WEAK: quds_buf_appendf(out, "quds_weak_retain(%s)", val_expr); break;
        case TY_INTERFACE:
            quds_buf_appendf(out, "quds_retain_if_%.*s(%s)", (int)t.iface->name.len, t.iface->name.data, val_expr);
            break;
        case TY_SEALED:
            quds_buf_appendf(out, "quds_retain_sd_%.*s(%s)", (int)t.sealed->name.len, t.sealed->name.data, val_expr);
            break;
        case TY_FUNC:
        case TY_ARRAY:
        case TY_LIST:
        case TY_MAP:
        case TY_OPTIONAL:
        case TY_RESULT: {
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(t, &m);
            quds_buf_appendf(out, "quds_retain_%s(%s)", m.data, val_expr);
            quds_buf_free(&m);
            break;
        }
        case TY_VALUE_CLASS: {
            QudsStrView n = t.vclass->mangled_name.len ? t.vclass->mangled_name : t.vclass->name;
            quds_buf_appendf(out, "quds_retain_v_%.*s(%s)", (int)n.len, n.data, val_expr);
            break;
        }
        default: quds_buf_append(out, val_expr); break;
    }
}

static void emit_eq_expr(QudsBuf *out, QudsType t, const char *a, const char *b) {
    if (t.kind == TY_STRING) quds_buf_appendf(out, "quds_str_eq(%s, %s)", a, b);
    else if (t.kind == TY_VALUE_CLASS) {
        QudsStrView n = t.vclass->mangled_name.len ? t.vclass->mangled_name : t.vclass->name;
        quds_buf_appendf(out, "quds_eq_%.*s(%s, %s)", (int)n.len, n.data, a, b);
    } else if (t.kind == TY_SEALED) {
        quds_buf_appendf(out, "quds_eq_sd_%.*s(%s, %s)", (int)t.sealed->name.len, t.sealed->name.data, a, b);
    } else if (t.kind == TY_INTERFACE) {
        quds_buf_appendf(out, "((%s).obj == (%s).obj && (%s).vt == (%s).vt)", a, b, a, b);
    } else if (t.kind == TY_FUNC) {
        quds_buf_appendf(out, "((%s).invoke == (%s).invoke && (%s).env == (%s).env)", a, b, a, b);
    } else if (t.kind == TY_WEAK) {
        quds_buf_appendf(out, "((%s).hdr == (%s).hdr)", a, b);
    } else if (t.kind == TY_OPTIONAL || t.kind == TY_RESULT || t.kind == TY_LIST || t.kind == TY_ARRAY || t.kind == TY_SLICE) {
        QudsBuf m; quds_buf_init(&m); quds_type_mangle(t, &m);
        quds_buf_appendf(out, "quds_eq_%s(%s, %s)", m.data, a, b);
        quds_buf_free(&m);
    } else quds_buf_appendf(out, "(%s == %s)", a, b);
}

static void emit_hash_expr(QudsBuf *out, QudsType t, const char *k) {
    if (t.kind == TY_STRING) quds_buf_appendf(out, "quds_hash_str(%s)", k);
    else if (quds_type_is_int(t) || t.kind == TY_BOOL) quds_buf_appendf(out, "quds_hash_i64((int64_t)(%s))", k);
    else quds_buf_appendf(out, "quds_hash_bytes(&(%s), sizeof(%s))", k, k);
}

static void emit_write_call(QudsBuf *out, QudsType t, const char *val_expr) {
    if (quds_type_is_signed_int(t)) quds_buf_appendf(out, "quds_write_i64((int64_t)(%s))", val_expr);
    else if (quds_type_is_unsigned_int(t)) quds_buf_appendf(out, "quds_write_u64((uint64_t)(%s))", val_expr);
    else if (quds_type_is_float(t)) quds_buf_appendf(out, "quds_write_f64((double)(%s))", val_expr);
    else if (t.kind == TY_BOOL) quds_buf_appendf(out, "quds_write_bool(%s)", val_expr);
    else if (t.kind == TY_STRING) quds_buf_appendf(out, "quds_write_str(%s)", val_expr);
    else if (t.kind == TY_VALUE_CLASS) {
        QudsStrView n = t.vclass->mangled_name.len ? t.vclass->mangled_name : t.vclass->name;
        quds_buf_appendf(out, "quds_write_v_%.*s(%s)", (int)n.len, n.data, val_expr);
    } else if (t.kind == TY_CLASS) {
        quds_buf_appendf(out, "quds_write_ptr(\"%.*s\", (const void *)(%s))", (int)t.cls->name.len, t.cls->name.data, val_expr);
    } else if (t.kind == TY_PTR) {
        quds_buf_appendf(out, "quds_write_ptr(\"Ptr\", (const void *)(%s))", val_expr);
    } else if (t.kind == TY_SEALED) {
        quds_buf_appendf(out, "quds_write_sd_%.*s(%s)", (int)t.sealed->name.len, t.sealed->name.data, val_expr);
    } else if (t.kind == TY_ARRAY || t.kind == TY_SLICE || t.kind == TY_LIST || t.kind == TY_MAP || t.kind == TY_OPTIONAL || t.kind == TY_RESULT) {
        QudsBuf m; quds_buf_init(&m); quds_type_mangle(t, &m);
        quds_buf_appendf(out, "quds_write_%s(%s)", m.data, val_expr);
        quds_buf_free(&m);
    } else {
        quds_buf_append(out, "quds_write_cstr(\"<object>\")");
    }
}

/* =========================================================================
 * Scopes & Cleanup
 * ========================================================================= */
static EmitScope *push_emit_scope(Emitter *em, bool is_loop) {
    if (em->scope_count >= em->scope_cap) {
        size_t nc = em->scope_cap ? em->scope_cap * 2 : 16;
        em->scopes = (EmitScope *)realloc(em->scopes, sizeof(EmitScope) * nc);
        em->scope_cap = nc;
    }
    EmitScope *sc = &em->scopes[em->scope_count++];
    memset(sc, 0, sizeof(*sc));
    sc->is_loop = is_loop;
    return sc;
}

static void scope_track_var(Emitter *em, const char *c_name, uint32_t sym_id, QudsType type) {
    if (!quds_type_needs_drop(type) || em->scope_count == 0) return;
    EmitScope *sc = &em->scopes[em->scope_count - 1];
    if (sc->var_count >= sc->var_cap) {
        size_t nc = sc->var_cap ? sc->var_cap * 2 : 8;
        sc->vars = (OwnedVar *)realloc(sc->vars, sizeof(OwnedVar) * nc);
        sc->var_cap = nc;
    }
    OwnedVar *v = &sc->vars[sc->var_count++];
    snprintf(v->c_name, sizeof(v->c_name), "%s", c_name);
    v->sym_id = sym_id;
    v->type = type;
    v->moved_out = false;
}

static void scope_mark_moved(Emitter *em, uint32_t sym_id) {
    for (size_t i = em->scope_count; i > 0; i--) {
        EmitScope *sc = &em->scopes[i - 1];
        for (size_t j = 0; j < sc->var_count; j++) {
            if (sc->vars[j].sym_id == sym_id) { sc->vars[j].moved_out = true; return; }
        }
    }
}

static void scope_unmark_moved(Emitter *em, uint32_t sym_id) {
    for (size_t i = em->scope_count; i > 0; i--) {
        EmitScope *sc = &em->scopes[i - 1];
        for (size_t j = 0; j < sc->var_count; j++) {
            if (sc->vars[j].sym_id == sym_id) { sc->vars[j].moved_out = false; return; }
        }
    }
}

static void scope_add_defer(Emitter *em, const QudsBlock *b) {
    if (em->scope_count == 0) return;
    EmitScope *sc = &em->scopes[em->scope_count - 1];
    if (sc->defer_count >= sc->defer_cap) {
        size_t nc = sc->defer_cap ? sc->defer_cap * 2 : 4;
        sc->defers = (const QudsBlock *)realloc((void *)sc->defers, sizeof(QudsBlock) * nc);
        sc->defer_cap = nc;
    }
    ((QudsBlock *)sc->defers)[sc->defer_count++] = *b;
}

static void emit_block(Emitter *em, const QudsBlock *block);

static void emit_scope_cleanup(Emitter *em, const EmitScope *sc, uint32_t skip_sym_id) {
    for (size_t i = sc->defer_count; i > 0; i--) emit_block(em, &sc->defers[i - 1]);
    for (size_t i = sc->var_count; i > 0; i--) {
        const OwnedVar *v = &sc->vars[i - 1];
        if (v->moved_out || (skip_sym_id != 0 && v->sym_id == skip_sym_id)) continue;
        emit_indent(em);
        emit_drop_call(em->out, v->type, v->c_name);
        quds_buf_append(em->out, ";\n");
    }
    if (sc->has_arena) {
        emit_indent(em);
        quds_buf_appendf(em->out, "quds_rt_arena_destroy(&%s);\n", sc->arena_c_name);
    }
}

static void emit_cleanup_to_depth(Emitter *em, size_t stop_depth, uint32_t skip_sym_id) {
    for (size_t i = em->scope_count; i > stop_depth; i--) {
        emit_scope_cleanup(em, &em->scopes[i - 1], skip_sym_id);
    }
}

static void pop_emit_scope(Emitter *em, bool emit_cleanup) {
    if (em->scope_count == 0) return;
    EmitScope *sc = &em->scopes[em->scope_count - 1];
    if (emit_cleanup) emit_scope_cleanup(em, sc, 0);
    free(sc->vars);
    free((void *)sc->defers);
    em->scope_count--;
}

static void emit_prof_exit(Emitter *em) {
    if (!em->opts.profile || !em->cur_func) return;
    QudsStrView fn_name = em->cur_func->mangled_name.len ? em->cur_func->mangled_name : em->cur_func->name;
    emit_indent(em);
    quds_buf_appendf(em->out, "quds_prof_record(\"%.*s\", quds_prof_now_ns() - __q_prof_t0);\n",
                     (int)fn_name.len, fn_name.data);
}

/* =========================================================================
 * Hoisting (`?` propagation and `match` expressions — Strict ISO C11)
 * ========================================================================= */
static void emit_expr(Emitter *em, const QudsExpr *e);
static void emit_expr_as(Emitter *em, const QudsExpr *e, QudsType target);
static void emit_expr_owned(Emitter *em, const QudsExpr *e, QudsType target);

static uint32_t find_hoisted(const Emitter *em, const QudsExpr *node) {
    for (size_t i = 0; i < em->hoisted_count; i++) {
        if (em->hoisted[i].node == node) return em->hoisted[i].tmp_id;
    }
    return 0;
}

static uint32_t find_hoisted_temp_str(const Emitter *em, const QudsExpr *node) {
    for (size_t i = 0; i < em->hoisted_count; i++) {
        if (em->hoisted[i].node == node && em->hoisted[i].is_temp_str) return em->hoisted[i].tmp_id;
    }
    return 0;
}

static void record_hoisted(Emitter *em, const QudsExpr *node, uint32_t tid, bool is_match) {
    if (em->hoisted_count >= em->hoisted_cap) {
        size_t nc = em->hoisted_cap ? em->hoisted_cap * 2 : 8;
        em->hoisted = (HoistedExpr *)realloc(em->hoisted, sizeof(HoistedExpr) * nc);
        em->hoisted_cap = nc;
    }
    em->hoisted[em->hoisted_count].node = node;
    em->hoisted[em->hoisted_count].tmp_id = tid;
    em->hoisted[em->hoisted_count].is_match = is_match;
    em->hoisted[em->hoisted_count].is_async_aw = false;
    em->hoisted[em->hoisted_count].is_temp_str = false;
    em->hoisted_count++;
}

static bool is_owned_temp_expr(const QudsExpr *e) {
    if (!e || !quds_type_needs_drop(e->type)) return false;
    switch (e->kind) {
        case EXPR_INTERP:
        case EXPR_LIST_LIT:
        case EXPR_ARRAY_REPEAT:
        case EXPR_MAP_LIT:
        case EXPR_CALL:
        case EXPR_BINARY:
        case EXPR_OK:
        case EXPR_ERR:
        case EXPR_LAMBDA:
        case EXPR_SPAWN:
        case EXPR_IF:
        case EXPR_COALESCE:
        case EXPR_TRY_ELSE:
            return true;
        case EXPR_UNARY:
            return e->as.unary.resolved_op_fn != NULL;
        case EXPR_FIELD:
            return e->as.field.resolved_prop_getter != NULL;
        case EXPR_INDEX:
            return e->as.index_expr.resolved_op_fn != NULL;
        case EXPR_CAST:
            return e->as.cast.resolved_cast_fn != NULL ||
                   (e->type.kind == TY_STRING && e->as.cast.expr && e->as.cast.expr->type.kind != TY_STRING);
        default:
            return false;
    }
}

static bool expr_needs_hoist(const QudsExpr *e) {
    if (!e) return false;
    if (is_owned_temp_expr(e)) return true;
    switch (e->kind) {
        case EXPR_TRY_PROP:
        case EXPR_MATCH:
        case EXPR_AWAIT:
        case EXPR_SPAWN:
            return true;
        case EXPR_UNARY:
            return expr_needs_hoist(e->as.unary.operand);
        case EXPR_BINARY:
            return expr_needs_hoist(e->as.binary.left) || expr_needs_hoist(e->as.binary.right);
        case EXPR_CAST:
            return expr_needs_hoist(e->as.cast.expr);
        case EXPR_FIELD:
            return !e->as.field.resolved_const && !e->as.field.resolved_enum && expr_needs_hoist(e->as.field.object);
        case EXPR_INDEX:
            return expr_needs_hoist(e->as.index_expr.object) || expr_needs_hoist(e->as.index_expr.index);
        case EXPR_CALL:
            if (e->as.call.is_method_call && expr_needs_hoist(e->as.call.method_receiver)) return true;
            if (e->as.call.builtin_method == BM_TG_SPAWN) return true;
            for (size_t i = 0; i < e->as.call.arg_count; i++) {
                if (expr_needs_hoist(e->as.call.args[i].value)) return true;
            }
            if (e->as.call.resolved_func && e->as.call.arg_order) {
                const QudsFuncDecl *rf = e->as.call.resolved_func;
                for (size_t p = 0; p < rf->param_count; p++) {
                    if (e->as.call.arg_order[p] < 0 && rf->params[p].default_expr &&
                        expr_needs_hoist(rf->params[p].default_expr)) return true;
                }
            }
            return false;
        case EXPR_INTERP:
            for (size_t i = 0; i < e->as.interp.count; i++) {
                if (expr_needs_hoist(e->as.interp.parts[i])) return true;
            }
            return false;
        case EXPR_LIST_LIT:
            if (e->as.list_lit.has_control_elems) return true;
            for (size_t i = 0; i < e->as.list_lit.count; i++) {
                if (expr_needs_hoist(e->as.list_lit.items[i])) return true;
            }
            return false;
        case EXPR_ARRAY_REPEAT:
            return expr_needs_hoist(e->as.array_repeat.value);
        case EXPR_MAP_LIT:
            for (size_t i = 0; i < e->as.map_lit.count; i++) {
                if (expr_needs_hoist(e->as.map_lit.entries[i].key) ||
                    expr_needs_hoist(e->as.map_lit.entries[i].value)) return true;
            }
            return false;
        case EXPR_OK:
        case EXPR_ERR:
            return expr_needs_hoist(e->as.wrap.value);
        case EXPR_MOVE:
            return expr_needs_hoist(e->as.move_expr.inner);
        case EXPR_COALESCE:
            return expr_needs_hoist(e->as.coalesce.left) || expr_needs_hoist(e->as.coalesce.right);
        case EXPR_TRY_ELSE:
            return expr_needs_hoist(e->as.try_else.inner) || expr_needs_hoist(e->as.try_else.fallback);
        case EXPR_IF:
            return expr_needs_hoist(e->as.if_expr.cond) ||
                   expr_needs_hoist(e->as.if_expr.then_expr) ||
                   expr_needs_hoist(e->as.if_expr.else_expr);
        default:
            return false;
    }
}

static bool is_owned_temp_str(const QudsExpr *e) {
    return e && e->type.kind == TY_STRING && is_owned_temp_expr(e);
}

static void hoist_temp_owned(Emitter *em, const QudsExpr *e) {
    if (!is_owned_temp_expr(e) || find_hoisted_temp_str(em, e) != 0 || em->in_async_sm || em->scope_count == 0) return;
    uint32_t tid = ++em->tmp_counter;
    char tname[64];
    snprintf(tname, sizeof(tname), "__q_tstr_%u", tid);
    emit_indent(em);
    emit_c_type(em, e->type);
    quds_buf_appendf(em->out, " %s = ", tname);
    emit_expr(em, e);
    quds_buf_append(em->out, ";\n");
    scope_track_var(em, tname, 0, e->type);
    record_hoisted(em, e, tid, false);
    em->hoisted[em->hoisted_count - 1].is_temp_str = true;
}

static void hoist_exprs(Emitter *em, const QudsExpr *e);

static void emit_match_dispatch(Emitter *em, const QudsExpr *subj, const QudsMatchArm *arms,
                                size_t arm_count, bool is_expr, QudsType res_type, uint32_t res_tid) {
    uint32_t sid = ++em->tmp_counter;
    emit_indent(em);
    emit_c_type(em, subj->type);
    quds_buf_appendf(em->out, " __q_ms_%u = ", sid);
    emit_expr(em, subj);
    quds_buf_append(em->out, ";\n");

    bool has_guards = false;
    for (size_t i = 0; i < arm_count; i++) {
        if (arms[i].guard_expr != NULL) { has_guards = true; break; }
    }

    if (has_guards) {
        emit_indent(em);
        quds_buf_appendf(em->out, "bool __q_matched_%u = false;\n", sid);
        for (size_t i = 0; i < arm_count; i++) {
            const QudsMatchArm *arm = &arms[i];
            emit_indent(em);
            quds_buf_appendf(em->out, "if (!__q_matched_%u) {\n", sid);
            em->indent++;
            if (subj->type.kind == TY_SEALED && !arm->is_wildcard) {
                emit_indent(em);
                int64_t tag_v = (subj->type.sealed && subj->type.sealed->is_enum)
                                    ? subj->type.sealed->variants[arm->variant_index].int_value
                                    : (int64_t)arm->variant_index;
                quds_buf_appendf(em->out, "if (__q_ms_%u.tag == INT64_C(%" PRId64 ")) {\n", sid, tag_v);
                em->indent++;
            } else if (subj->type.kind != TY_SEALED && !arm->is_wildcard && arm->lit_expr) {
                emit_indent(em);
                quds_buf_append(em->out, "if ((bool)(");
                char sname[64];
                snprintf(sname, sizeof(sname), "__q_ms_%u", sid);
                QudsBuf lb; quds_buf_init(&lb);
                QudsBuf *saved = em->out;
                em->out = &lb; emit_expr(em, arm->lit_expr);
                em->out = saved;
                emit_eq_expr(em->out, subj->type, sname, lb.data);
                quds_buf_free(&lb);
                quds_buf_append(em->out, ")) {\n");
                em->indent++;
            }
            push_emit_scope(em, false);
            if (subj->type.kind == TY_SEALED && arm->is_variant && arm->variant_index >= 0) {
                const QudsVariantDecl *vd = &subj->type.sealed->variants[arm->variant_index];
                for (size_t b = 0; b < arm->binding_count; b++) {
                    emit_indent(em);
                    emit_c_type(em, arm->binding_types[b]);
                    quds_buf_appendf(em->out, " quds_v_%.*s_%u = __q_ms_%u.u.v%d.qf_%.*s;\n",
                                     (int)arm->bindings[b].len, arm->bindings[b].data,
                                     arm->binding_sym_ids[b], sid, arm->variant_index,
                                     (int)vd->fields[b].name.len, vd->fields[b].name.data);
                    emit_indent(em);
                    quds_buf_appendf(em->out, "(void)quds_v_%.*s_%u;\n",
                                     (int)arm->bindings[b].len, arm->bindings[b].data, arm->binding_sym_ids[b]);
                }
            }
            if (arm->guard_expr) {
                hoist_exprs(em, arm->guard_expr);
                emit_indent(em);
                quds_buf_append(em->out, "if ((bool)(");
                emit_expr(em, arm->guard_expr);
                quds_buf_append(em->out, ")) {\n");
                em->indent++;
            }
            emit_indent(em);
            quds_buf_appendf(em->out, "__q_matched_%u = true;\n", sid);
            if (is_expr) {
                hoist_exprs(em, arm->body_expr);
                emit_indent(em);
                quds_buf_appendf(em->out, "__q_mres_%u = ", res_tid);
                emit_expr_owned(em, arm->body_expr, res_type);
                quds_buf_append(em->out, ";\n");
            } else {
                emit_block(em, &arm->body_block);
            }
            if (arm->guard_expr) {
                em->indent--;
                emit_indent(em);
                quds_buf_append(em->out, "}\n");
            }
            pop_emit_scope(em, true);
            if ((subj->type.kind == TY_SEALED && !arm->is_wildcard) ||
                (subj->type.kind != TY_SEALED && !arm->is_wildcard && arm->lit_expr)) {
                em->indent--;
                emit_indent(em);
                quds_buf_append(em->out, "}\n");
            }
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
        }
        emit_indent(em);
        quds_buf_appendf(em->out, "(void)__q_matched_%u;\n", sid);
        return;
    }

    if (subj->type.kind == TY_SEALED) {
        emit_indent(em);
        quds_buf_appendf(em->out, "switch (__q_ms_%u.tag) {\n", sid);
        for (size_t i = 0; i < arm_count; i++) {
            const QudsMatchArm *arm = &arms[i];
            emit_indent(em);
            if (arm->is_wildcard) quds_buf_append(em->out, "default: {\n");
            else {
                int64_t tag_v = (subj->type.sealed && subj->type.sealed->is_enum)
                                    ? subj->type.sealed->variants[arm->variant_index].int_value
                                    : (int64_t)arm->variant_index;
                quds_buf_appendf(em->out, "case INT64_C(%" PRId64 "): {\n", tag_v);
            }
            em->indent++;
            push_emit_scope(em, false);
            if (arm->is_variant && arm->variant_index >= 0) {
                const QudsVariantDecl *vd = &subj->type.sealed->variants[arm->variant_index];
                for (size_t b = 0; b < arm->binding_count; b++) {
                    emit_indent(em);
                    emit_c_type(em, arm->binding_types[b]);
                    quds_buf_appendf(em->out, " quds_v_%.*s_%u = __q_ms_%u.u.v%d.qf_%.*s;\n",
                                     (int)arm->bindings[b].len, arm->bindings[b].data,
                                     arm->binding_sym_ids[b], sid, arm->variant_index,
                                     (int)vd->fields[b].name.len, vd->fields[b].name.data);
                    emit_indent(em);
                    quds_buf_appendf(em->out, "(void)quds_v_%.*s_%u;\n",
                                     (int)arm->bindings[b].len, arm->bindings[b].data, arm->binding_sym_ids[b]);
                }
            }
            if (is_expr) {
                emit_indent(em);
                quds_buf_appendf(em->out, "__q_mres_%u = ", res_tid);
                emit_expr_owned(em, arm->body_expr, res_type);
                quds_buf_append(em->out, ";\n");
            } else {
                emit_block(em, &arm->body_block);
            }
            pop_emit_scope(em, true);
            emit_indent(em);
            quds_buf_append(em->out, "break;\n");
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
        }
        emit_indent(em);
        quds_buf_append(em->out, "}\n");
    } else {
        for (size_t i = 0; i < arm_count; i++) {
            const QudsMatchArm *arm = &arms[i];
            emit_indent(em);
            if (arm->is_wildcard) {
                quds_buf_append(em->out, i == 0 ? "{\n" : "else {\n");
            } else {
                quds_buf_append(em->out, i == 0 ? "if ((bool)(" : "else if ((bool)(");
                char sname[64];
                snprintf(sname, sizeof(sname), "__q_ms_%u", sid);
                QudsBuf lb;
                quds_buf_init(&lb);
                QudsBuf *saved = em->out;
                em->out = &lb; emit_expr(em, arm->lit_expr);
                em->out = saved;
                emit_eq_expr(em->out, subj->type, sname, lb.data);
                quds_buf_free(&lb);
                quds_buf_append(em->out, ")) {\n");
            }
            em->indent++;
            push_emit_scope(em, false);
            if (is_expr) {
                emit_indent(em);
                quds_buf_appendf(em->out, "__q_mres_%u = ", res_tid);
                emit_expr_owned(em, arm->body_expr, res_type);
                quds_buf_append(em->out, ";\n");
            } else {
                emit_block(em, &arm->body_block);
            }
            pop_emit_scope(em, true);
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
        }
    }
}

static void emit_list_elem_push(Emitter *em, const QudsListElem *le,
                                const char *list_var, const char *list_mangle, QudsType elem_t) {
    if (!le) return;
    switch (le->kind) {
        case LELEM_EXPR: {
            push_emit_scope(em, false);
            hoist_exprs(em, le->expr);
            emit_indent(em);
            quds_buf_appendf(em->out, "quds_add_%s(%s, ", list_mangle, list_var);
            emit_expr_owned(em, le->expr, elem_t);
            quds_buf_append(em->out, ");\n");
            pop_emit_scope(em, true);
            break;
        }
        case LELEM_IF: {
            push_emit_scope(em, false);
            hoist_exprs(em, le->cond);
            hoist_temp_owned(em, le->cond);
            emit_indent(em);
            quds_buf_append(em->out, "if ((bool)(");
            emit_expr(em, le->cond);
            quds_buf_append(em->out, ")) {\n");
            em->indent++;
            emit_list_elem_push(em, le->then_elem, list_var, list_mangle, elem_t);
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
            if (le->else_elem) {
                emit_indent(em);
                quds_buf_append(em->out, "else {\n");
                em->indent++;
                emit_list_elem_push(em, le->else_elem, list_var, list_mangle, elem_t);
                em->indent--;
                emit_indent(em);
                quds_buf_append(em->out, "}\n");
            }
            pop_emit_scope(em, true);
            break;
        }
        case LELEM_FOR_RANGE: {
            uint32_t id = ++em->tmp_counter;
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            push_emit_scope(em, false);
            hoist_exprs(em, le->start_expr);
            hoist_exprs(em, le->end_expr);
            if (le->step_expr) hoist_exprs(em, le->step_expr);
            emit_indent(em); quds_buf_appendf(em->out, "const int64_t __qs_%u = (int64_t)(", id); emit_expr(em, le->start_expr); quds_buf_append(em->out, ");\n");
            emit_indent(em); quds_buf_appendf(em->out, "const int64_t __qe_%u = (int64_t)(", id); emit_expr(em, le->end_expr); quds_buf_append(em->out, ");\n");
            emit_indent(em);
            if (le->step_expr) {
                quds_buf_appendf(em->out, "const int64_t __qst_%u = (int64_t)(", id); emit_expr(em, le->step_expr); quds_buf_append(em->out, ");\n");
            } else {
                quds_buf_appendf(em->out, "const int64_t __qst_%u = (__qs_%u <= __qe_%u) ? 1 : -1;\n", id, id, id);
            }
            emit_indent(em);
            if (le->inclusive) {
                quds_buf_appendf(em->out, "for (int64_t __qi_%u = __qs_%u; (__qst_%u > 0) ? (__qi_%u <= __qe_%u) : (__qi_%u >= __qe_%u); __qi_%u += __qst_%u) {\n",
                                 id, id, id, id, id, id, id, id, id);
            } else {
                quds_buf_appendf(em->out, "for (int64_t __qi_%u = __qs_%u; (__qst_%u > 0) ? (__qi_%u < __qe_%u) : (__qi_%u > __qe_%u); __qi_%u += __qst_%u) {\n",
                                 id, id, id, id, id, id, id, id, id);
            }
            em->indent++;
            emit_indent(em);
            quds_buf_appendf(em->out, "const int64_t quds_v_%.*s_%u = __qi_%u; (void)quds_v_%.*s_%u;\n",
                             (int)le->iter_var.len, le->iter_var.data, le->iter_sym_id, id,
                             (int)le->iter_var.len, le->iter_var.data, le->iter_sym_id);
            emit_list_elem_push(em, le->body_elem, list_var, list_mangle, elem_t);
            em->indent--;
            emit_indent(em); quds_buf_append(em->out, "}\n");
            pop_emit_scope(em, true);
            em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
        case LELEM_FOR_IN: {
            uint32_t id = ++em->tmp_counter;
            QudsType it_t = le->iterable->type;
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            push_emit_scope(em, false);
            hoist_exprs(em, le->iterable);
            hoist_temp_owned(em, le->iterable);
            if (it_t.kind == TY_ARRAY) {
                emit_indent(em);
                quds_buf_appendf(em->out, "for (int64_t __q_idx_%u = 0; __q_idx_%u < INT64_C(%" PRId64 "); __q_idx_%u++) {\n",
                                 id, id, it_t.array_len, id);
                em->indent++;
                emit_indent(em); emit_c_type(em, le->iter_type);
                quds_buf_appendf(em->out, " quds_v_%.*s_%u = (", (int)le->iter_var.len, le->iter_var.data, le->iter_sym_id);
                emit_expr(em, le->iterable);
                quds_buf_appendf(em->out, ").data[__q_idx_%u]; (void)quds_v_%.*s_%u;\n",
                                 id, (int)le->iter_var.len, le->iter_var.data, le->iter_sym_id);
            } else if (it_t.kind == TY_SLICE) {
                emit_indent(em); emit_c_type(em, it_t);
                quds_buf_appendf(em->out, " __q_iter_%u = ", id); emit_expr(em, le->iterable); quds_buf_append(em->out, ";\n");
                emit_indent(em);
                quds_buf_appendf(em->out, "for (int64_t __q_idx_%u = 0; __q_idx_%u < __q_iter_%u.len; __q_idx_%u++) {\n",
                                 id, id, id, id);
                em->indent++;
                emit_indent(em); emit_c_type(em, le->iter_type);
                quds_buf_appendf(em->out, " quds_v_%.*s_%u = __q_iter_%u.data[__q_idx_%u]; (void)quds_v_%.*s_%u;\n",
                                 (int)le->iter_var.len, le->iter_var.data, le->iter_sym_id, id, id,
                                 (int)le->iter_var.len, le->iter_var.data, le->iter_sym_id);
            } else {
                emit_indent(em); emit_c_type(em, it_t);
                quds_buf_appendf(em->out, " __q_iter_%u = ", id); emit_expr(em, le->iterable); quds_buf_append(em->out, ";\n");
                emit_indent(em);
                quds_buf_appendf(em->out, "for (int64_t __q_idx_%u = 0; __q_idx_%u < __q_iter_%u.ptr->len; __q_idx_%u++) {\n",
                                 id, id, id, id);
                em->indent++;
                emit_indent(em); emit_c_type(em, le->iter_type);
                quds_buf_appendf(em->out, " quds_v_%.*s_%u = __q_iter_%u.ptr->data[__q_idx_%u]; (void)quds_v_%.*s_%u;\n",
                                 (int)le->iter_var.len, le->iter_var.data, le->iter_sym_id, id, id,
                                 (int)le->iter_var.len, le->iter_var.data, le->iter_sym_id);
            }
            emit_list_elem_push(em, le->body_elem, list_var, list_mangle, elem_t);
            em->indent--;
            emit_indent(em); quds_buf_append(em->out, "}\n");
            pop_emit_scope(em, true);
            em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
    }
}

static void hoist_exprs(Emitter *em, const QudsExpr *e) {
    if (!e) return;
    switch (e->kind) {
        case EXPR_TRY_PROP: {
            hoist_exprs(em, e->as.try_prop.inner);
            uint32_t tid = ++em->tmp_counter;
            emit_indent(em);
            emit_c_type(em, e->as.try_prop.inner->type);
            quds_buf_appendf(em->out, " __q_try_%u = ", tid);
            emit_expr(em, e->as.try_prop.inner);
            quds_buf_append(em->out, ";\n");
            emit_indent(em);
            quds_buf_appendf(em->out, "if (!__q_try_%u.is_ok) {\n", tid);
            em->indent++;
            if (e->as.try_prop.inside_try_catch) {
                size_t tc_idx = em->scope_count;
                while (tc_idx > 0 && !em->scopes[tc_idx - 1].is_try_catch) tc_idx--;
                uint32_t tc_id = tc_idx > 0 ? em->scopes[tc_idx - 1].try_catch_id : 0;
                emit_indent(em);
                quds_buf_appendf(em->out, "__q_tc_err_%u = __q_try_%u.u.err;\n", tc_id, tid);
                emit_cleanup_to_depth(em, tc_idx > 0 ? tc_idx - 1 : 0, 0);
                emit_indent(em);
                quds_buf_appendf(em->out, "goto __quds_catch_%u;\n", tc_id);
            } else {
                emit_indent(em);
                emit_c_type(em, em->cur_func->resolved_return_type);
                quds_buf_appendf(em->out, " __q_err_ret_%u = { .is_ok = false, .u.err = __q_try_%u.u.err };\n", tid, tid);
                emit_cleanup_to_depth(em, 0, 0);
                emit_prof_exit(em);
                emit_indent(em);
                quds_buf_appendf(em->out, "return __q_err_ret_%u;\n", tid);
            }
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
            record_hoisted(em, e, tid, false);
            break;
        }
        case EXPR_MATCH: {
            hoist_exprs(em, e->as.match_expr.subject);
            uint32_t tid = ++em->tmp_counter;
            emit_indent(em);
            emit_c_type(em, e->type);
            quds_buf_appendf(em->out, " __q_mres_%u; memset(&__q_mres_%u, 0, sizeof(__q_mres_%u));\n", tid, tid, tid);
            emit_match_dispatch(em, e->as.match_expr.subject, e->as.match_expr.arms,
                                e->as.match_expr.arm_count, true, e->type, tid);
            record_hoisted(em, e, tid, true);
            break;
        }
        case EXPR_AWAIT: {
            hoist_exprs(em, e->as.await_expr.inner);
            if (em->in_async_sm) {
                uint32_t sid = ++em->async_state_counter;
                emit_indent(em);
                quds_buf_append(em->out, "sm->__sub = ");
                emit_expr(em, e->as.await_expr.inner);
                quds_buf_append(em->out, ";\n");
                emit_indent(em);
                quds_buf_appendf(em->out, "sm->base.state = %u;\n", sid);
                emit_indent(em);
                quds_buf_append(em->out, "break;\n");
                em->indent--;
                emit_indent(em);
                quds_buf_appendf(em->out, "case %u:\n", sid);
                em->indent++;
                emit_indent(em);
                if (e->type.kind == TY_VOID) {
                    quds_buf_append(em->out, "if (sm->__sub.frame->poll(sm->__sub.frame, NULL) == QUDS_POLL_PENDING) return QUDS_POLL_PENDING;\n");
                } else {
                    quds_buf_appendf(em->out, "if (sm->__sub.frame->poll(sm->__sub.frame, &sm->__aw_%u) == QUDS_POLL_PENDING) return QUDS_POLL_PENDING;\n", sid);
                }
                emit_indent(em);
                quds_buf_append(em->out, "if (sm->__sub.frame->destroy) sm->__sub.frame->destroy(sm->__sub.frame);\n");
                emit_indent(em);
                quds_buf_append(em->out, "sm->__sub.frame = NULL;\n");
                record_hoisted(em, e, sid, false);
                em->hoisted[em->hoisted_count - 1].is_async_aw = true;
            } else {
                uint32_t tid = ++em->tmp_counter;
                if (e->type.kind == TY_VOID) {
                    emit_indent(em);
                    quds_buf_append(em->out, "quds_block_on(");
                    emit_expr(em, e->as.await_expr.inner);
                    quds_buf_append(em->out, ", NULL);\n");
                } else {
                    emit_indent(em);
                    emit_c_type(em, e->type);
                    quds_buf_appendf(em->out, " __q_aw_%u;\n", tid);
                    emit_indent(em);
                    quds_buf_append(em->out, "quds_block_on(");
                    emit_expr(em, e->as.await_expr.inner);
                    quds_buf_appendf(em->out, ", &__q_aw_%u);\n", tid);
                }
                record_hoisted(em, e, tid, false);
            }
            break;
        }
        case EXPR_SPAWN: {
            hoist_exprs(em, e->as.spawn_expr.closure);
            uint32_t tid = ++em->tmp_counter;
            emit_indent(em);
            emit_c_type(em, e->as.spawn_expr.closure->type);
            quds_buf_appendf(em->out, " __q_spfn_%u = ", tid);
            emit_expr_owned(em, e->as.spawn_expr.closure, e->as.spawn_expr.closure->type);
            quds_buf_append(em->out, ";\n");
            emit_indent(em);
            quds_buf_appendf(em->out, "QudsTask __q_spt_%u = quds_task_spawn(__q_spfn_%u.invoke, __q_spfn_%u.env, __q_spfn_%u.drop_env);\n",
                             tid, tid, tid, tid);
            record_hoisted(em, e, tid, false);
            break;
        }
        case EXPR_UNARY:
            hoist_exprs(em, e->as.unary.operand);
            if (e->as.unary.resolved_op_fn) hoist_temp_owned(em, e->as.unary.operand);
            break;
        case EXPR_BINARY:
            hoist_exprs(em, e->as.binary.left);
            if (e->as.binary.op != BINOP_AND && e->as.binary.op != BINOP_OR) {
                hoist_exprs(em, e->as.binary.right);
                if (!e->is_perceus_reuse) {
                    hoist_temp_owned(em, e->as.binary.left);
                    hoist_temp_owned(em, e->as.binary.right);
                }
            } else if (!em->in_async_sm && expr_needs_hoist(e->as.binary.right)) {
                uint32_t tid = ++em->tmp_counter;
                emit_indent(em);
                quds_buf_appendf(em->out, "bool __q_sc_%u = (", tid);
                emit_expr(em, e->as.binary.left);
                quds_buf_append(em->out, ");\n");
                emit_indent(em);
                quds_buf_appendf(em->out, e->as.binary.op == BINOP_AND ? "if (__q_sc_%u) {\n" : "if (!__q_sc_%u) {\n", tid);
                em->indent++;
                push_emit_scope(em, false);
                hoist_exprs(em, e->as.binary.right);
                emit_indent(em);
                quds_buf_appendf(em->out, "__q_sc_%u = (", tid);
                emit_expr(em, e->as.binary.right);
                quds_buf_append(em->out, ");\n");
                pop_emit_scope(em, true);
                em->indent--;
                emit_indent(em);
                quds_buf_append(em->out, "}\n");
                record_hoisted(em, e, tid, false);
            }
            break;
        case EXPR_CAST:
            hoist_exprs(em, e->as.cast.expr);
            if (e->as.cast.resolved_cast_fn && e->as.cast.resolved_cast_fn->param_count == 1 &&
                !e->as.cast.resolved_cast_fn->params[0].is_take) {
                hoist_temp_owned(em, e->as.cast.expr);
            }
            break;
        case EXPR_FIELD:
            if (!e->as.field.resolved_const && !e->as.field.resolved_enum) {
                hoist_exprs(em, e->as.field.object);
                hoist_temp_owned(em, e->as.field.object);
            }
            break;
        case EXPR_INDEX:
            hoist_exprs(em, e->as.index_expr.object);
            hoist_temp_owned(em, e->as.index_expr.object);
            hoist_exprs(em, e->as.index_expr.index);
            hoist_temp_owned(em, e->as.index_expr.index);
            break;
        case EXPR_CALL:
            if (e->as.call.is_method_call) {
                hoist_exprs(em, e->as.call.method_receiver);
                hoist_temp_owned(em, e->as.call.method_receiver);
            }
            for (size_t i = 0; i < e->as.call.arg_count; i++) {
                const QudsExpr *arg = e->as.call.args[i].value;
                hoist_exprs(em, arg);
                bool consumes = (e->as.call.builtin_method == BM_LIST_ADD ||
                                 (e->as.call.builtin_method == BM_LIST_INSERT && i == 1) ||
                                 e->as.call.builtin_method == BM_MAP_SET ||
                                 (e->as.call.builtin_method == BM_CHAN_SEND && e->as.call.method_receiver &&
                                  quds_type_is_generic_channel(e->as.call.method_receiver->type)) ||
                                 e->as.call.builtin_method == BM_TG_SPAWN ||
                                 e->as.call.resolved_ctor != NULL ||
                                 e->as.call.resolved_class_ctor != NULL ||
                                 e->as.call.resolved_sealed != NULL);
                if (!consumes && e->as.call.resolved_func) {
                    const QudsFuncDecl *rf = e->as.call.resolved_func;
                    for (size_t p = 0; p < rf->param_count; p++) {
                        int aidx = e->as.call.arg_order ? e->as.call.arg_order[p] : (int)p;
                        if (aidx == (int)i && rf->params[p].is_take) {
                            consumes = true;
                            break;
                        }
                    }
                }
                if (!consumes) hoist_temp_owned(em, arg);
            }
            if (e->as.call.resolved_func && e->as.call.arg_order) {
                const QudsFuncDecl *rf = e->as.call.resolved_func;
                for (size_t p = 0; p < rf->param_count; p++) {
                    if (e->as.call.arg_order[p] < 0 && rf->params[p].default_expr) {
                        hoist_exprs(em, rf->params[p].default_expr);
                        if (!rf->params[p].is_take) hoist_temp_owned(em, rf->params[p].default_expr);
                    }
                }
            }
            if (e->as.call.builtin_method == BM_TG_SPAWN) {
                uint32_t tid = ++em->tmp_counter;
                const QudsExpr *cl = e->as.call.args[0].value;
                emit_indent(em);
                emit_c_type(em, cl->type);
                quds_buf_appendf(em->out, " __q_tgfn_%u = ", tid);
                emit_expr_owned(em, cl, cl->type);
                quds_buf_append(em->out, ";\n");
                record_hoisted(em, e, tid, false);
            }
            break;
        case EXPR_INTERP:
            for (size_t i = 0; i < e->as.interp.count; i++) {
                hoist_exprs(em, e->as.interp.parts[i]);
                hoist_temp_owned(em, e->as.interp.parts[i]);
            }
            break;
        case EXPR_LIST_LIT:
            if (e->as.list_lit.has_control_elems) {
                uint32_t tid = ++em->tmp_counter;
                QudsBuf m; quds_buf_init(&m); quds_type_mangle(e->type, &m);
                char lvar[64];
                snprintf(lvar, sizeof(lvar), "__q_lc_%u", tid);
                emit_indent(em);
                emit_c_type(em, e->type);
                quds_buf_appendf(em->out, " %s = quds_new_%s(0, NULL);\n", lvar, m.data);
                for (size_t i = 0; i < e->as.list_lit.elem_count; i++) {
                    emit_list_elem_push(em, e->as.list_lit.elems[i], lvar, m.data, *e->type.elem);
                }
                quds_buf_free(&m);
                record_hoisted(em, e, tid, false);
                break;
            }
            for (size_t i = 0; i < e->as.list_lit.count; i++) hoist_exprs(em, e->as.list_lit.items[i]);
            break;
        case EXPR_ARRAY_REPEAT:
            hoist_exprs(em, e->as.array_repeat.value);
            hoist_temp_owned(em, e->as.array_repeat.value);
            break;
        case EXPR_MAP_LIT:
            for (size_t i = 0; i < e->as.map_lit.count; i++) {
                hoist_exprs(em, e->as.map_lit.entries[i].key);
                hoist_exprs(em, e->as.map_lit.entries[i].value);
            }
            break;
        case EXPR_OK:
        case EXPR_ERR: hoist_exprs(em, e->as.wrap.value); break;
        case EXPR_MOVE: hoist_exprs(em, e->as.move_expr.inner); break;
        case EXPR_COALESCE:
            hoist_exprs(em, e->as.coalesce.left);
            hoist_temp_owned(em, e->as.coalesce.left);
            hoist_exprs(em, e->as.coalesce.right);
            hoist_temp_owned(em, e->as.coalesce.right);
            break;
        case EXPR_TRY_ELSE:
            hoist_exprs(em, e->as.try_else.inner);
            hoist_temp_owned(em, e->as.try_else.inner);
            hoist_exprs(em, e->as.try_else.fallback);
            hoist_temp_owned(em, e->as.try_else.fallback);
            break;
        case EXPR_IF: {
            hoist_exprs(em, e->as.if_expr.cond);
            hoist_temp_owned(em, e->as.if_expr.cond);
            if (!em->in_async_sm && (quds_type_needs_drop(e->type) ||
                                     expr_needs_hoist(e->as.if_expr.then_expr) ||
                                     expr_needs_hoist(e->as.if_expr.else_expr))) {
                uint32_t tid = ++em->tmp_counter;
                emit_indent(em);
                emit_c_type(em, e->type);
                quds_buf_appendf(em->out, " __q_ifres_%u; memset(&__q_ifres_%u, 0, sizeof(__q_ifres_%u));\n", tid, tid, tid);
                emit_indent(em);
                quds_buf_append(em->out, "if ((bool)(");
                emit_expr(em, e->as.if_expr.cond);
                quds_buf_append(em->out, ")) {\n");
                em->indent++;
                push_emit_scope(em, false);
                hoist_exprs(em, e->as.if_expr.then_expr);
                emit_indent(em);
                quds_buf_appendf(em->out, "__q_ifres_%u = ", tid);
                emit_expr_owned(em, e->as.if_expr.then_expr, e->type);
                quds_buf_append(em->out, ";\n");
                pop_emit_scope(em, true);
                em->indent--;
                emit_indent(em);
                quds_buf_append(em->out, "} else {\n");
                em->indent++;
                push_emit_scope(em, false);
                hoist_exprs(em, e->as.if_expr.else_expr);
                emit_indent(em);
                quds_buf_appendf(em->out, "__q_ifres_%u = ", tid);
                emit_expr_owned(em, e->as.if_expr.else_expr, e->type);
                quds_buf_append(em->out, ";\n");
                pop_emit_scope(em, true);
                em->indent--;
                emit_indent(em);
                quds_buf_append(em->out, "}\n");
                record_hoisted(em, e, tid, false);
            }
            break;
        }
        default: break;
    }
}

static bool is_zero_const_expr(const QudsExpr *e) {
    if (!e) return true;
    switch (e->kind) {
        case EXPR_INT: return e->as.int_val == 0;
        case EXPR_FLOAT: return e->as.float_val == 0.0;
        case EXPR_BOOL: return !e->as.bool_val;
        case EXPR_UNARY:
            if (e->as.unary.op == UNOP_NEG) return is_zero_const_expr(e->as.unary.operand);
            return false;
        case EXPR_CAST: return is_zero_const_expr(e->as.cast.expr);
        case EXPR_ARRAY_REPEAT: return is_zero_const_expr(e->as.array_repeat.value);
        case EXPR_LIST_LIT:
            if (e->type.kind != TY_ARRAY) return false;
            for (size_t i = 0; i < e->as.list_lit.count; i++) {
                if (!is_zero_const_expr(e->as.list_lit.items[i])) return false;
            }
            return true;
        case EXPR_CALL:
            if (e->as.call.resolved_ctor != NULL) {
                const QudsValueClassDecl *vc = e->as.call.resolved_ctor;
                for (size_t f = 0; f < vc->field_count; f++) {
                    int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[f] : -1;
                    const QudsExpr *v = (arg_idx >= 0) ? e->as.call.args[arg_idx].value : vc->fields[f].default_expr;
                    if (!is_zero_const_expr(v)) return false;
                }
                return true;
            }
            return false;
        default:
            return false;
    }
}

static void emit_embed_bytes_init(Emitter *em, const uint8_t *data, size_t len) {
    quds_buf_append(em->out, "{ .data = {\n");
    for (size_t i = 0; i < len; i++) {
        if ((i & 15U) == 0) quds_buf_append(em->out, "  ");
        quds_buf_appendf(em->out, "0x%02xU", (unsigned)data[i]);
        if (i + 1 < len) quds_buf_append(em->out, ", ");
        if ((i & 15U) == 15U || i + 1 == len) quds_buf_push_char(em->out, '\n');
    }
    quds_buf_append(em->out, "} }");
}

static void emit_c_str_data(Emitter *em, const char *data, size_t len) {
    if (len <= 2048) {
        emit_escaped_c_str(em->out, data, len);
        return;
    }
    /* Emit large embedded UTF-8 text as a C11 compound byte array to avoid -Woverlength-strings */
    quds_buf_append(em->out, "(const char *)(const unsigned char[]){\n");
    for (size_t i = 0; i < len; i++) {
        if ((i & 15U) == 0) quds_buf_append(em->out, "  ");
        quds_buf_appendf(em->out, "0x%02xU, ", (unsigned)(unsigned char)data[i]);
        if ((i & 15U) == 15U) quds_buf_push_char(em->out, '\n');
    }
    quds_buf_append(em->out, "0x00U\n}");
}

static void emit_expr(Emitter *em, const QudsExpr *e);

/* `static_assert` whose condition needs the C layout (size_of/align_of). */
static void emit_static_assert_c(Emitter *em, const QudsExpr *e) {
    quds_buf_append(em->out, "_Static_assert(");
    emit_expr(em, e->as.call.args[0].value);
    quds_buf_append(em->out, ", ");
    if (e->as.call.arg_count == 2) {
        emit_escaped_c_str(em->out, e->as.call.args[1].value->as.str_val.data, e->as.call.args[1].value->as.str_val.len);
    } else {
        quds_buf_append(em->out, "\"static assertion failed\"");
    }
    quds_buf_push_char(em->out, ')');
}

static void emit_static_init_expr(Emitter *em, const QudsExpr *e) {
    if (!e) {
        quds_buf_append(em->out, "0");
        return;
    }
    if (e->kind == EXPR_STRING) {
        quds_buf_append(em->out, "{ .tag = 0, .inline_len = 0, .u = { .lit = { .data = ");
        emit_c_str_data(em, e->as.str_val.data, e->as.str_val.len);
        quds_buf_appendf(em->out, ", .byte_len = %" PRId64 " } } }", (int64_t)e->as.str_val.len);
        return;
    }
    if (e->kind == EXPR_EMBED_BYTES) {
        emit_embed_bytes_init(em, e->as.embed_bytes.data, e->as.embed_bytes.len);
        return;
    }
    if (is_zero_const_expr(e)) {
        if (e->type.kind == TY_ARRAY || e->type.kind == TY_VALUE_CLASS || e->type.kind == TY_SEALED) {
            quds_buf_append(em->out, "{0}");
        } else {
            emit_expr(em, e);
        }
        return;
    }
    if (e->kind == EXPR_ARRAY_REPEAT) {
        quds_buf_append(em->out, "{ .data = { ");
        for (int64_t i = 0; i < e->as.array_repeat.resolved_count; i++) {
            if (i > 0) quds_buf_append(em->out, ", ");
            emit_static_init_expr(em, e->as.array_repeat.value);
        }
        quds_buf_append(em->out, " } }");
        return;
    }
    if (e->kind == EXPR_LIST_LIT && e->type.kind == TY_ARRAY) {
        quds_buf_append(em->out, "{ .data = { ");
        for (size_t i = 0; i < e->as.list_lit.count; i++) {
            if (i > 0) quds_buf_append(em->out, ", ");
            emit_static_init_expr(em, e->as.list_lit.items[i]);
        }
        quds_buf_append(em->out, " } }");
        return;
    }
    if (e->kind == EXPR_CALL && e->as.call.resolved_ctor != NULL) {
        const QudsValueClassDecl *vc = e->as.call.resolved_ctor;
        quds_buf_append(em->out, "{ ");
        for (size_t i = 0; i < vc->field_count; i++) {
            if (i > 0) quds_buf_append(em->out, ", ");
            quds_buf_appendf(em->out, ".qf_%.*s = ", (int)vc->fields[i].name.len, vc->fields[i].name.data);
            int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[i] : -1;
            const QudsExpr *v = (arg_idx >= 0) ? e->as.call.args[arg_idx].value : vc->fields[i].default_expr;
            if (v) emit_static_init_expr(em, v);
            else quds_buf_append(em->out, "0");
        }
        quds_buf_append(em->out, " }");
        return;
    }
    if (e->kind == EXPR_IDENT && e->as.ident.is_unit_variant) {
        int64_t tv = (e->as.ident.unit_sealed && e->as.ident.unit_sealed->is_enum)
                         ? e->as.ident.unit_sealed->variants[e->as.ident.unit_variant_idx].int_value
                         : (int64_t)e->as.ident.unit_variant_idx;
        quds_buf_appendf(em->out, "{ .tag = INT64_C(%" PRId64 ") }", tv);
        return;
    }
    if (e->kind == EXPR_FIELD && e->as.field.resolved_enum != NULL) {
        int64_t tv = e->as.field.resolved_enum->variants[e->as.field.resolved_enum_idx].int_value;
        quds_buf_appendf(em->out, "{ .tag = INT64_C(%" PRId64 ") }", tv);
        return;
    }
    emit_expr(em, e);
}

static void emit_expr_as(Emitter *em, const QudsExpr *e, QudsType target) {
    if (target.kind == TY_SLICE && e->type.kind == TY_ARRAY) {
        quds_buf_push_char(em->out, '(');
        emit_c_type(em, target);
        quds_buf_append(em->out, "){ .data = (");
        emit_expr(em, e);
        quds_buf_appendf(em->out, ").data, .len = INT64_C(%" PRId64 ") }", e->type.array_len);
        return;
    }
    if (target.kind == TY_INTERFACE && e->type.kind == TY_CLASS) {
        quds_buf_appendf(em->out, "quds_box_%.*s_to_%.*s(",
                         (int)e->type.cls->name.len, e->type.cls->name.data,
                         (int)target.iface->name.len, target.iface->name.data);
        emit_expr(em, e);
        quds_buf_push_char(em->out, ')');
        return;
    }
    if (target.kind == TY_WEAK && e->type.kind == TY_CLASS) {
        quds_buf_append(em->out, "quds_weak_create(&(");
        emit_expr(em, e);
        quds_buf_append(em->out, ")->hdr)");
        return;
    }
    if (target.kind == TY_OPTIONAL && e->type.kind != TY_OPTIONAL) {
        quds_buf_push_char(em->out, '(');
        emit_c_type(em, target);
        quds_buf_append(em->out, "){ .has_value = true, .value = ");
        emit_expr_as(em, e, *target.elem);
        quds_buf_append(em->out, " }");
        return;
    }
    emit_expr(em, e);
}

static void emit_expr_owned(Emitter *em, const QudsExpr *e, QudsType target) {
    if (target.kind == TY_SLICE && e->type.kind == TY_ARRAY) {
        quds_buf_push_char(em->out, '(');
        emit_c_type(em, target);
        quds_buf_append(em->out, "){ .data = (");
        emit_expr(em, e);
        quds_buf_appendf(em->out, ").data, .len = INT64_C(%" PRId64 ") }", e->type.array_len);
        return;
    }
    if (target.kind == TY_INTERFACE && e->type.kind == TY_CLASS) {
        quds_buf_appendf(em->out, "quds_box_%.*s_to_%.*s(",
                         (int)e->type.cls->name.len, e->type.cls->name.data,
                         (int)target.iface->name.len, target.iface->name.data);
        emit_expr_owned(em, e, e->type);
        quds_buf_push_char(em->out, ')');
        return;
    }
    if (target.kind == TY_WEAK && e->type.kind == TY_CLASS) {
        quds_buf_append(em->out, "quds_weak_create(&(");
        emit_expr(em, e);
        quds_buf_append(em->out, ")->hdr)");
        return;
    }
    if (target.kind == TY_OPTIONAL && e->type.kind != TY_OPTIONAL) {
        quds_buf_push_char(em->out, '(');
        emit_c_type(em, target);
        quds_buf_append(em->out, "){ .has_value = true, .value = ");
        emit_expr_owned(em, e, *target.elem);
        quds_buf_append(em->out, " }");
        return;
    }
    if (!quds_type_needs_drop(e->type) || e->kind == EXPR_MOVE || e->kind == EXPR_STRING ||
        e->kind == EXPR_LIST_LIT || e->kind == EXPR_ARRAY_REPEAT || e->kind == EXPR_MAP_LIT || e->kind == EXPR_INTERP ||
        e->kind == EXPR_CALL || e->kind == EXPR_OK || e->kind == EXPR_ERR ||
        e->kind == EXPR_ARENA_NEW || e->kind == EXPR_NULL || e->kind == EXPR_BINARY ||
        e->kind == EXPR_CAST || e->kind == EXPR_TRY_PROP || e->kind == EXPR_MATCH ||
        e->kind == EXPR_LAMBDA || e->kind == EXPR_AWAIT || e->kind == EXPR_SPAWN ||
        e->kind == EXPR_IF || e->kind == EXPR_COALESCE || e->kind == EXPR_TRY_ELSE ||
        (e->kind == EXPR_UNARY && e->as.unary.resolved_op_fn != NULL) ||
        (e->kind == EXPR_FIELD && e->as.field.resolved_prop_getter != NULL) ||
        (e->kind == EXPR_INDEX && e->as.index_expr.resolved_op_fn != NULL)) {
        emit_expr(em, e);
        return;
    }
    QudsBuf tmp;
    quds_buf_init(&tmp);
    QudsBuf *saved = em->out;
    em->out = &tmp;
    emit_expr(em, e);
    em->out = saved;
    emit_retain_expr(em->out, e->type, tmp.data);
    quds_buf_free(&tmp);
}

static void emit_to_string_expr(Emitter *em, const QudsExpr *e) {
    QudsType t = e->type;
    /* Hoisted temporaries already have a scope cleanup. */
    if (t.kind == TY_STRING && find_hoisted_temp_str(em, e)) {
        quds_buf_append(em->out, "quds_str_retain(");
        emit_expr(em, e);
        quds_buf_push_char(em->out, ')');
    } else if (t.kind == TY_STRING) emit_expr_owned(em, e, t);
    else if (quds_type_is_signed_int(t)) { quds_buf_append(em->out, "quds_i64_to_str((int64_t)("); emit_expr(em, e); quds_buf_append(em->out, "))"); }
    else if (quds_type_is_unsigned_int(t)) { quds_buf_append(em->out, "quds_u64_to_str((uint64_t)("); emit_expr(em, e); quds_buf_append(em->out, "))"); }
    else if (quds_type_is_float(t)) { quds_buf_append(em->out, "quds_f64_to_str((double)("); emit_expr(em, e); quds_buf_append(em->out, "))"); }
    else if (t.kind == TY_BOOL) { quds_buf_append(em->out, "quds_bool_to_str("); emit_expr(em, e); quds_buf_push_char(em->out, ')'); }
    else quds_buf_append(em->out, "quds_str_lit(\"<value>\", 7)");
}

static void emit_member_call_head(Emitter *em, const QudsFuncDecl *fn, const QudsExpr *recv, bool addr_of_vc) {
    if (fn->owner_class) {
        quds_buf_appendf(em->out, "quds_cm_%.*s_%.*s((quds_cls_%.*s *)(",
                         (int)fn->owner_class->name.len, fn->owner_class->name.data,
                         (int)fn->name.len, fn->name.data,
                         (int)fn->owner_class->name.len, fn->owner_class->name.data);
        if (recv) emit_expr(em, recv);
        else quds_buf_append(em->out, "quds_self");
        quds_buf_push_char(em->out, ')');
    } else if (fn->owner_vclass) {
        QudsStrView vn = fn->owner_vclass->mangled_name.len ? fn->owner_vclass->mangled_name : fn->owner_vclass->name;
        bool cur_is_vc_ptr = (em->cur_func && em->cur_func->owner_vclass && em->cur_func->is_prop_setter);
        quds_buf_appendf(em->out, "quds_m_%.*s_%.*s(", (int)vn.len, vn.data, (int)fn->name.len, fn->name.data);
        if (addr_of_vc) {
            if (recv) {
                quds_buf_append(em->out, "&(");
                emit_expr(em, recv);
                quds_buf_push_char(em->out, ')');
            } else if (cur_is_vc_ptr) {
                quds_buf_append(em->out, "quds_self");
            } else {
                quds_buf_append(em->out, "&quds_self");
            }
        } else {
            if (recv) emit_expr(em, recv);
            else if (cur_is_vc_ptr) quds_buf_append(em->out, "(*quds_self)");
            else quds_buf_append(em->out, "quds_self");
        }
    } else {
        QudsStrView fn_name = fn->mangled_name.len ? fn->mangled_name : fn->name;
        quds_buf_appendf(em->out, "quds_fn_%.*s(", (int)fn_name.len, fn_name.data);
        if (recv) emit_expr_as(em, recv, fn->ext_receiver_type);
        else quds_buf_append(em->out, "quds_self");
    }
}

static void emit_expr(Emitter *em, const QudsExpr *e) {
    uint32_t tstr_id = find_hoisted_temp_str(em, e);
    if (tstr_id != 0) {
        quds_buf_appendf(em->out, "__q_tstr_%u", tstr_id);
        return;
    }
    switch (e->kind) {
        case EXPR_INT:
            if (e->type.kind == TY_U64 || e->type.kind == TY_USIZE) quds_buf_appendf(em->out, "UINT64_C(%" PRIu64 ")", (uint64_t)e->as.int_val);
            else if (e->type.kind == TY_I64 || e->type.kind == TY_ISIZE) {
                if (e->as.int_val == INT64_MIN) quds_buf_append(em->out, "INT64_MIN");
                else quds_buf_appendf(em->out, "INT64_C(%" PRId64 ")", e->as.int_val);
            } else {
                quds_buf_append(em->out, "(("); emit_c_type(em, e->type); quds_buf_appendf(em->out, ")%" PRId64 "LL)", e->as.int_val);
            }
            break;
        case EXPR_FLOAT: {
            char fbuf[64];
            snprintf(fbuf, sizeof(fbuf), "%.17g", e->as.float_val);
            if (!strchr(fbuf, '.') && !strchr(fbuf, 'e') && !strchr(fbuf, 'E')) {
                size_t flen = strlen(fbuf);
                if (flen + 2 < sizeof(fbuf)) {
                    fbuf[flen] = '.';
                    fbuf[flen + 1] = '0';
                    fbuf[flen + 2] = '\0';
                }
            }
            if (e->type.kind == TY_F32) quds_buf_appendf(em->out, "((float)%s)", fbuf);
            else quds_buf_append(em->out, fbuf);
            break;
        }
        case EXPR_BOOL: quds_buf_append(em->out, e->as.bool_val ? "true" : "false"); break;
        case EXPR_STRING:
            quds_buf_append(em->out, "quds_str_lit(");
            emit_c_str_data(em, e->as.str_val.data, e->as.str_val.len);
            quds_buf_appendf(em->out, ", %" PRId64 ")", (int64_t)e->as.str_val.len);
            break;
        case EXPR_EMBED_BYTES:
            quds_buf_append(em->out, "((");
            emit_c_type(em, e->type);
            quds_buf_push_char(em->out, ')');
            emit_embed_bytes_init(em, e->as.embed_bytes.data, e->as.embed_bytes.len);
            quds_buf_push_char(em->out, ')');
            break;
        case EXPR_NULL:
            if (e->type.kind == TY_WEAK) quds_buf_append(em->out, "(QudsWeakRef){ NULL }");
            else if (e->type.kind == TY_PTR || e->type.kind == TY_CFN) {
                quds_buf_append(em->out, "(("); emit_c_type(em, e->type); quds_buf_append(em->out, ")0)");
            } else { quds_buf_push_char(em->out, '('); emit_c_type(em, e->type); quds_buf_append(em->out, "){ .has_value = false }"); }
            break;
        case EXPR_ARENA_NEW: quds_buf_append(em->out, "quds_rt_arena_new(16384)"); break;
        case EXPR_MATCH: {
            uint32_t tid = find_hoisted(em, e);
            quds_buf_appendf(em->out, "__q_mres_%u", tid);
            break;
        }
        case EXPR_AWAIT: {
            uint32_t tid = find_hoisted(em, e);
            if (e->type.kind == TY_VOID) {
                quds_buf_append(em->out, "((void)0)");
            } else if (em->in_async_sm) {
                quds_buf_appendf(em->out, "sm->__aw_%u", tid);
            } else {
                quds_buf_appendf(em->out, "__q_aw_%u", tid);
            }
            break;
        }
        case EXPR_SPAWN: {
            uint32_t tid = find_hoisted(em, e);
            quds_buf_appendf(em->out, "__q_spt_%u", tid);
            break;
        }
        case EXPR_LAMBDA: {
            quds_buf_appendf(em->out, "quds_make_lam_%u(", e->as.lambda.lambda_id);
            for (size_t i = 0; i < e->as.lambda.capture_count; i++) {
                if (i > 0) quds_buf_append(em->out, ", ");
                char cname[128];
                snprintf(cname, sizeof(cname), "quds_v_%.*s_%u",
                         (int)e->as.lambda.captures[i].name.len, e->as.lambda.captures[i].name.data,
                         e->as.lambda.captures[i].src_sym_id);
                emit_retain_expr(em->out, e->as.lambda.captures[i].type, cname);
            }
            quds_buf_push_char(em->out, ')');
            break;
        }
        case EXPR_INTERP:
            if (e->as.interp.count == 0) quds_buf_append(em->out, "quds_str_lit(\"\", 0)");
            else {
                for (size_t i = 1; i < e->as.interp.count; i++) quds_buf_append(em->out, "quds_str_join_owned(");
                emit_to_string_expr(em, e->as.interp.parts[0]);
                for (size_t i = 1; i < e->as.interp.count; i++) {
                    quds_buf_append(em->out, ", ");
                    emit_to_string_expr(em, e->as.interp.parts[i]);
                    quds_buf_push_char(em->out, ')');
                }
            }
            break;
        case EXPR_LIST_LIT: {
            if (e->as.list_lit.has_control_elems) {
                uint32_t tid = find_hoisted(em, e);
                quds_buf_appendf(em->out, "__q_lc_%u", tid);
                break;
            }
            if (e->type.kind == TY_SLICE) {
                /* Empty variadic argument: zero-length view. */
                quds_buf_append(em->out, "((");
                emit_c_type(em, e->type);
                quds_buf_append(em->out, "){ .data = NULL, .len = 0 })");
                break;
            }
            if (e->type.kind == TY_ARRAY) {
                quds_buf_append(em->out, "((");
                emit_c_type(em, e->type);
                quds_buf_append(em->out, "){ .data = { ");
                for (size_t i = 0; i < e->as.list_lit.count; i++) {
                    if (i > 0) quds_buf_append(em->out, ", ");
                    emit_expr_owned(em, e->as.list_lit.items[i], *e->type.elem);
                }
                quds_buf_append(em->out, " } })");
                break;
            }
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(e->type, &m);
            if (e->as.list_lit.count == 0) quds_buf_appendf(em->out, "quds_new_%s(0, NULL)", m.data);
            else {
                quds_buf_appendf(em->out, "quds_new_%s(%zu, (", m.data, e->as.list_lit.count);
                emit_c_type(em, *e->type.elem);
                quds_buf_append(em->out, "[]){");
                for (size_t i = 0; i < e->as.list_lit.count; i++) {
                    if (i > 0) quds_buf_append(em->out, ", ");
                    emit_expr_owned(em, e->as.list_lit.items[i], *e->type.elem);
                }
                quds_buf_append(em->out, "})");
            }
            quds_buf_free(&m);
            break;
        }
        case EXPR_ARRAY_REPEAT: {
            if (is_zero_const_expr(e->as.array_repeat.value)) {
                quds_buf_append(em->out, "((");
                emit_c_type(em, e->type);
                bool agg_elem = e->type.elem &&
                    (e->type.elem->kind == TY_ARRAY || e->type.elem->kind == TY_VALUE_CLASS ||
                     e->type.elem->kind == TY_SEALED);
                quds_buf_append(em->out, agg_elem ? "){.data = {{0}}})" : "){.data = {0}})");
            } else {
                QudsBuf m; quds_buf_init(&m); quds_type_mangle(e->type, &m);
                quds_buf_appendf(em->out, "quds_arr_rep_%s(", m.data);
                emit_expr(em, e->as.array_repeat.value);
                quds_buf_push_char(em->out, ')');
                quds_buf_free(&m);
            }
            break;
        }
        case EXPR_MAP_LIT: {
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(e->type, &m);
            if (e->as.map_lit.count == 0) quds_buf_appendf(em->out, "quds_new_%s(0, NULL, NULL)", m.data);
            else {
                quds_buf_appendf(em->out, "quds_new_%s(%zu, (", m.data, e->as.map_lit.count);
                emit_c_type(em, *e->type.key);
                quds_buf_append(em->out, "[]){");
                for (size_t i = 0; i < e->as.map_lit.count; i++) {
                    if (i > 0) quds_buf_append(em->out, ", ");
                    emit_expr_owned(em, e->as.map_lit.entries[i].key, *e->type.key);
                }
                quds_buf_append(em->out, "}, (");
                emit_c_type(em, *e->type.val);
                quds_buf_append(em->out, "[]){");
                for (size_t i = 0; i < e->as.map_lit.count; i++) {
                    if (i > 0) quds_buf_append(em->out, ", ");
                    emit_expr_owned(em, e->as.map_lit.entries[i].value, *e->type.val);
                }
                quds_buf_append(em->out, "})");
            }
            quds_buf_free(&m);
            break;
        }
        case EXPR_OK:
            quds_buf_push_char(em->out, '('); emit_c_type(em, e->type);
            quds_buf_append(em->out, "){ .is_ok = true, .u.ok = ");
            emit_expr_owned(em, e->as.wrap.value, *e->type.ok);
            quds_buf_append(em->out, " }");
            break;
        case EXPR_ERR:
            quds_buf_push_char(em->out, '('); emit_c_type(em, e->type);
            quds_buf_append(em->out, "){ .is_ok = false, .u.err = ");
            emit_expr_owned(em, e->as.wrap.value, *e->type.err);
            quds_buf_append(em->out, " }");
            break;
        case EXPR_MOVE:
            if (e->as.move_expr.inner->kind == EXPR_IDENT) scope_mark_moved(em, e->as.move_expr.inner->as.ident.sym_id);
            emit_expr(em, e->as.move_expr.inner);
            break;
        case EXPR_TRY_PROP: {
            uint32_t tid = find_hoisted(em, e);
            quds_buf_appendf(em->out, "__q_try_%u.u.ok", tid);
            break;
        }
        case EXPR_TRY_ELSE: {
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(e->as.try_else.inner->type, &m);
            quds_buf_appendf(em->out, "quds_unwrap_or_%s(", m.data);
            emit_expr(em, e->as.try_else.inner); quds_buf_append(em->out, ", ");
            emit_expr(em, e->as.try_else.fallback); quds_buf_push_char(em->out, ')');
            quds_buf_free(&m);
            break;
        }
        case EXPR_COALESCE: {
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(e->as.coalesce.left->type, &m);
            quds_buf_appendf(em->out, "quds_unwrap_or_%s(", m.data);
            emit_expr(em, e->as.coalesce.left); quds_buf_append(em->out, ", ");
            emit_expr(em, e->as.coalesce.right); quds_buf_push_char(em->out, ')');
            quds_buf_free(&m);
            break;
        }
        case EXPR_IDENT:
            if (e->as.ident.is_unit_variant) {
                int64_t tv = e->as.ident.unit_sealed->is_enum
                                 ? e->as.ident.unit_sealed->variants[e->as.ident.unit_variant_idx].int_value
                                 : (int64_t)e->as.ident.unit_variant_idx;
                quds_buf_appendf(em->out, "(quds_sd_%.*s){ .tag = INT64_C(%" PRId64 ") }",
                                 (int)e->as.ident.unit_sealed->name.len, e->as.ident.unit_sealed->name.data, tv);
            } else if (e->as.ident.is_class_field_of_self) {
                quds_buf_appendf(em->out, "quds_self->qf_%.*s",
                                 (int)e->as.ident.name.len, e->as.ident.name.data);
            } else if (e->as.ident.is_field_of_self) {
                bool cur_is_vc_ptr = (em->cur_func && em->cur_func->owner_vclass && em->cur_func->is_prop_setter);
                quds_buf_appendf(em->out, "quds_self%sqf_%.*s", cur_is_vc_ptr ? "->" : ".",
                                 (int)e->as.ident.name.len, e->as.ident.name.data);
            } else if (e->as.ident.is_mut_param) {
                quds_buf_appendf(em->out, "(*quds_v_%.*s_%u)",
                                 (int)e->as.ident.name.len, e->as.ident.name.data, e->as.ident.sym_id);
            } else if (is_sm_var(em, e->as.ident.sym_id)) {
                quds_buf_appendf(em->out, "sm->quds_v_%.*s_%u",
                                 (int)e->as.ident.name.len, e->as.ident.name.data, e->as.ident.sym_id);
            } else if (e->as.ident.resolved_const && e->as.ident.resolved_const->is_export) {
                const QudsConstDecl *cd = e->as.ident.resolved_const;
                QudsStrView ename = cd->export_name.len ? cd->export_name : cd->name;
                quds_buf_appendf(em->out, "%.*s", (int)ename.len, ename.data);
            } else {
                quds_buf_appendf(em->out, "quds_v_%.*s_%u",
                                 (int)e->as.ident.name.len, e->as.ident.name.data, e->as.ident.sym_id);
            }
            break;
        case EXPR_UNARY:
            if (e->as.unary.resolved_op_fn) {
                emit_member_call_head(em, e->as.unary.resolved_op_fn, e->as.unary.operand, false);
                quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.unary.op == UNOP_NEG && e->as.unary.operand && e->as.unary.operand->kind == EXPR_INT) {
                uint64_t uv = (uint64_t)e->as.unary.operand->as.int_val;
                if (e->type.kind == TY_I64 || e->type.kind == TY_ISIZE) {
                    if (uv == 9223372036854775808ULL) quds_buf_append(em->out, "INT64_MIN");
                    else quds_buf_appendf(em->out, "INT64_C(-%" PRIu64 ")", uv);
                } else {
                    quds_buf_append(em->out, "(("); emit_c_type(em, e->type);
                    quds_buf_appendf(em->out, ")(-INT64_C(%" PRIu64 ")))", uv);
                }
                break;
            }
            if (e->as.unary.op == UNOP_BITNOT && e->type.kind == TY_SEALED && e->type.sealed && e->type.sealed->is_flags) {
                quds_buf_append(em->out, "(("); emit_c_type(em, e->type); quds_buf_append(em->out, "){ .tag = ~((");
                emit_expr(em, e->as.unary.operand); quds_buf_append(em->out, ").tag) })");
                break;
            }
            quds_buf_push_char(em->out, '(');
            switch (e->as.unary.op) {
                case UNOP_NEG: quds_buf_push_char(em->out, '-'); break;
                case UNOP_NOT: quds_buf_push_char(em->out, '!'); break;
                case UNOP_BITNOT: quds_buf_push_char(em->out, '~'); break;
            }
            emit_expr(em, e->as.unary.operand);
            quds_buf_push_char(em->out, ')');
            break;
        case EXPR_BINARY: {
            uint32_t sc_tid = find_hoisted(em, e);
            if (sc_tid != 0) {
                quds_buf_appendf(em->out, "__q_sc_%u", sc_tid);
                break;
            }
            QudsBinOp op = e->as.binary.op;
            if (e->as.binary.resolved_op_fn) {
                const QudsFuncDecl *opfn = e->as.binary.resolved_op_fn;
                bool negate_eq = (op == BINOP_NEQ && opfn->op_bin == BINOP_EQ);
                if (negate_eq) quds_buf_append(em->out, "(!(");
                emit_member_call_head(em, opfn, e->as.binary.left, false);
                quds_buf_append(em->out, ", ");
                if (opfn->param_count > 0 && opfn->params[0].is_take) {
                    emit_expr_owned(em, e->as.binary.right, opfn->params[0].type_ref.resolved);
                } else if (opfn->param_count > 0) {
                    emit_expr_as(em, e->as.binary.right, opfn->params[0].type_ref.resolved);
                } else {
                    emit_expr(em, e->as.binary.right);
                }
                quds_buf_push_char(em->out, ')');
                if (negate_eq) quds_buf_append(em->out, "))");
                break;
            }
            QudsType lt = e->as.binary.left->type;
            if ((op == BINOP_BITOR || op == BINOP_BITAND || op == BINOP_BITXOR) &&
                lt.kind == TY_SEALED && lt.sealed && lt.sealed->is_flags) {
                const char *bop = (op == BINOP_BITOR) ? "|" : (op == BINOP_BITAND) ? "&" : "^";
                quds_buf_append(em->out, "(("); emit_c_type(em, e->type); quds_buf_append(em->out, "){ .tag = ((");
                emit_expr(em, e->as.binary.left); quds_buf_appendf(em->out, ").tag %s (", bop);
                emit_expr(em, e->as.binary.right); quds_buf_append(em->out, ").tag) })");
                break;
            }
            if (op == BINOP_ADD && lt.kind == TY_STRING) {
                quds_buf_append(em->out, "quds_str_concat(");
                emit_expr(em, e->as.binary.left); quds_buf_append(em->out, ", ");
                emit_expr(em, e->as.binary.right); quds_buf_push_char(em->out, ')');
                break;
            }
            if ((op == BINOP_EQ || op == BINOP_NEQ) &&
                (lt.kind == TY_STRING || lt.kind == TY_VALUE_CLASS || lt.kind == TY_SEALED ||
                 lt.kind == TY_OPTIONAL || lt.kind == TY_RESULT || lt.kind == TY_LIST ||
                 lt.kind == TY_ARRAY || lt.kind == TY_SLICE ||
                 lt.kind == TY_INTERFACE || lt.kind == TY_FUNC || lt.kind == TY_WEAK)) {
                QudsBuf la, rb; quds_buf_init(&la); quds_buf_init(&rb);
                QudsBuf *saved = em->out;
                em->out = &la; emit_expr(em, e->as.binary.left);
                em->out = &rb; emit_expr(em, e->as.binary.right);
                em->out = saved;
                if (op == BINOP_NEQ) quds_buf_push_char(em->out, '!');
                emit_eq_expr(em->out, lt, la.data, rb.data);
                quds_buf_free(&la); quds_buf_free(&rb);
                break;
            }
            if ((op == BINOP_LT || op == BINOP_LTE || op == BINOP_GT || op == BINOP_GTE) && lt.kind == TY_STRING) {
                quds_buf_append(em->out, "(quds_str_cmp(");
                emit_expr(em, e->as.binary.left); quds_buf_append(em->out, ", ");
                emit_expr(em, e->as.binary.right);
                quds_buf_append(em->out, (op == BINOP_LT) ? ") < 0)" : (op == BINOP_LTE) ? ") <= 0)" : (op == BINOP_GT) ? ") > 0)" : ") >= 0)");
                break;
            }
            if (op == BINOP_IDIV && quds_type_is_signed_int(lt)) {
                quds_buf_append(em->out, "(("); emit_c_type(em, e->type);
                quds_buf_appendf(em->out, ")quds_idiv_i64(__FILE__, %u, (int64_t)(", e->span.line);
                emit_expr(em, e->as.binary.left); quds_buf_append(em->out, "), (int64_t)(");
                emit_expr(em, e->as.binary.right); quds_buf_append(em->out, ")))");
                break;
            }
            if (op == BINOP_MOD && quds_type_is_signed_int(lt)) {
                quds_buf_append(em->out, "(("); emit_c_type(em, e->type);
                quds_buf_appendf(em->out, ")quds_mod_i64(__FILE__, %u, (int64_t)(", e->span.line);
                emit_expr(em, e->as.binary.left); quds_buf_append(em->out, "), (int64_t)(");
                emit_expr(em, e->as.binary.right); quds_buf_append(em->out, ")))");
                break;
            }
            const char *cop = "+";
            switch (op) {
                case BINOP_ADD: cop = "+"; break; case BINOP_SUB: cop = "-"; break;
                case BINOP_MUL: cop = "*"; break; case BINOP_DIV: cop = "/"; break;
                case BINOP_IDIV: cop = "/"; break; case BINOP_MOD: cop = "%"; break;
                case BINOP_EQ: cop = "=="; break; case BINOP_NEQ: cop = "!="; break;
                case BINOP_LT: cop = "<"; break; case BINOP_LTE: cop = "<="; break;
                case BINOP_GT: cop = ">"; break; case BINOP_GTE: cop = ">="; break;
                case BINOP_AND: cop = "&&"; break; case BINOP_OR: cop = "||"; break;
                case BINOP_BITAND: cop = "&"; break; case BINOP_BITOR: cop = "|"; break;
                case BINOP_BITXOR: cop = "^"; break; case BINOP_SHL: cop = "<<"; break;
                case BINOP_SHR: cop = ">>"; break;
            }
            quds_buf_push_char(em->out, '(');
            emit_expr(em, e->as.binary.left);
            quds_buf_appendf(em->out, " %s ", cop);
            emit_expr(em, e->as.binary.right);
            quds_buf_push_char(em->out, ')');
            break;
        }
        case EXPR_CAST:
            if (e->as.cast.resolved_cast_fn) {
                const QudsFuncDecl *cf = e->as.cast.resolved_cast_fn;
                QudsStrView fn_name = cf->mangled_name.len ? cf->mangled_name : cf->name;
                quds_buf_appendf(em->out, "quds_fn_%.*s(", (int)fn_name.len, fn_name.data);
                if (cf->params[0].is_take) {
                    emit_expr_owned(em, e->as.cast.expr, cf->params[0].type_ref.resolved);
                } else {
                    emit_expr_as(em, e->as.cast.expr, cf->params[0].type_ref.resolved);
                }
                quds_buf_push_char(em->out, ')');
            } else if (e->as.cast.expr->type.kind == TY_SEALED && e->as.cast.expr->type.sealed &&
                       e->as.cast.expr->type.sealed->is_enum && quds_type_is_int(e->type)) {
                QudsExpr *inner = e->as.cast.expr;
                bool is_const_enum = false;
                int64_t cv_val = 0;
                if (inner->kind == EXPR_FIELD && inner->as.field.resolved_enum != NULL) {
                    is_const_enum = true;
                    cv_val = inner->as.field.resolved_enum->variants[inner->as.field.resolved_enum_idx].int_value;
                } else if (inner->kind == EXPR_IDENT && inner->as.ident.is_unit_variant && inner->as.ident.unit_sealed) {
                    is_const_enum = true;
                    cv_val = inner->as.ident.unit_sealed->variants[inner->as.ident.unit_variant_idx].int_value;
                }
                if (is_const_enum) {
                    quds_buf_append(em->out, "(("); emit_c_type(em, e->type);
                    quds_buf_appendf(em->out, ")INT64_C(%" PRId64 "))", cv_val);
                } else {
                    quds_buf_append(em->out, "(("); emit_c_type(em, e->type); quds_buf_append(em->out, ")((");
                    emit_expr(em, inner); quds_buf_append(em->out, ").tag))");
                }
            } else if (quds_type_is_int(e->as.cast.expr->type) && e->type.kind == TY_SEALED &&
                       e->type.sealed && e->type.sealed->is_enum) {
                if (e->type.sealed->is_flags) {
                    quds_buf_append(em->out, "(("); emit_c_type(em, e->type);
                    quds_buf_append(em->out, "){ .tag = (int64_t)(");
                    emit_expr(em, e->as.cast.expr);
                    quds_buf_append(em->out, ") })");
                } else {
                    quds_buf_appendf(em->out, "quds_enum_cast_%.*s((int64_t)(",
                                     (int)e->type.sealed->name.len, e->type.sealed->name.data);
                    emit_expr(em, e->as.cast.expr);
                    quds_buf_append(em->out, "))");
                }
            } else if (e->type.kind == TY_STRING) emit_to_string_expr(em, e->as.cast.expr);
            else if (e->type.kind == TY_CFN || e->as.cast.expr->type.kind == TY_CFN ||
                     (e->type.kind == TY_PTR && quds_type_is_int(e->as.cast.expr->type)) ||
                     (quds_type_is_int(e->type) && e->as.cast.expr->type.kind == TY_PTR)) {
                quds_buf_append(em->out, "(("); emit_c_type(em, e->type); quds_buf_append(em->out, ")(uintptr_t)(");
                emit_expr(em, e->as.cast.expr); quds_buf_append(em->out, "))");
            } else {
                quds_buf_append(em->out, "(("); emit_c_type(em, e->type); quds_buf_append(em->out, ")(");
                emit_expr(em, e->as.cast.expr); quds_buf_append(em->out, "))");
            }
            break;
        case EXPR_INDEX: {
            if (e->as.index_expr.resolved_op_fn) {
                const QudsFuncDecl *opfn = e->as.index_expr.resolved_op_fn;
                emit_member_call_head(em, opfn, e->as.index_expr.object, false);
                quds_buf_append(em->out, ", ");
                if (opfn->param_count > 0 && opfn->params[0].is_take) {
                    emit_expr_owned(em, e->as.index_expr.index, opfn->params[0].type_ref.resolved);
                } else if (opfn->param_count > 0) {
                    emit_expr_as(em, e->as.index_expr.index, opfn->params[0].type_ref.resolved);
                } else {
                    emit_expr(em, e->as.index_expr.index);
                }
                quds_buf_push_char(em->out, ')');
                break;
            }
            QudsType obj_t = e->as.index_expr.object->type;
            if (obj_t.kind == TY_ARRAY) {
                quds_buf_append(em->out, "((");
                emit_expr(em, e->as.index_expr.object);
                quds_buf_appendf(em->out, ").data[quds_arr_idx(__FILE__, %u, (int64_t)(", e->span.line);
                emit_expr(em, e->as.index_expr.index);
                quds_buf_appendf(em->out, "), INT64_C(%" PRId64 "))])", obj_t.array_len);
                break;
            }
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(obj_t, &m);
            if (obj_t.kind == TY_SLICE) {
                quds_buf_appendf(em->out, "quds_slice_at_%s(__FILE__, %u, ", m.data, e->span.line);
                emit_expr(em, e->as.index_expr.object);
                quds_buf_append(em->out, ", (int64_t)(");
                emit_expr(em, e->as.index_expr.index);
                quds_buf_append(em->out, "))");
            } else if (obj_t.kind == TY_LIST) {
                quds_buf_appendf(em->out, "(*quds_at_%s(__FILE__, %u, ", m.data, e->span.line);
                emit_expr(em, e->as.index_expr.object);
                quds_buf_append(em->out, ", (int64_t)(");
                emit_expr(em, e->as.index_expr.index);
                quds_buf_append(em->out, ")))");
            } else if (obj_t.kind == TY_MAP) {
                quds_buf_appendf(em->out, "quds_get_%s(", m.data);
                emit_expr(em, e->as.index_expr.object); quds_buf_append(em->out, ", ");
                emit_expr(em, e->as.index_expr.index); quds_buf_push_char(em->out, ')');
            }
            quds_buf_free(&m);
            break;
        }
        case EXPR_FIELD:
            if (e->as.field.resolved_enum) {
                int64_t tv = e->as.field.resolved_enum->variants[e->as.field.resolved_enum_idx].int_value;
                quds_buf_appendf(em->out, "(quds_sd_%.*s){ .tag = INT64_C(%" PRId64 ") }",
                                 (int)e->as.field.resolved_enum->name.len, e->as.field.resolved_enum->name.data, tv);
                break;
            }
            if (e->as.field.resolved_prop_getter) {
                emit_member_call_head(em, e->as.field.resolved_prop_getter, e->as.field.object, false);
                quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.field.resolved_const) {
                const QudsConstDecl *cd = e->as.field.resolved_const;
                if (cd->is_export) {
                    QudsStrView ename = cd->export_name.len ? cd->export_name : cd->name;
                    quds_buf_appendf(em->out, "%.*s", (int)ename.len, ename.data);
                } else {
                    quds_buf_appendf(em->out, "quds_v_%.*s_%u", (int)cd->name.len, cd->name.data, cd->sym_id);
                }
                break;
            }
            switch (e->as.field.builtin_prop) {
                case BP_STR_BYTE_LEN: quds_buf_append(em->out, "quds_str_len("); emit_expr(em, e->as.field.object); quds_buf_push_char(em->out, ')'); break;
                case BP_STR_CHAR_LEN: quds_buf_append(em->out, "quds_str_char_count("); emit_expr(em, e->as.field.object); quds_buf_push_char(em->out, ')'); break;
                case BP_STR_GRAPHEME_LEN: quds_buf_append(em->out, "quds_str_grapheme_count("); emit_expr(em, e->as.field.object); quds_buf_push_char(em->out, ')'); break;
                case BP_STR_IS_SSO: quds_buf_append(em->out, "quds_str_is_sso("); emit_expr(em, e->as.field.object); quds_buf_push_char(em->out, ')'); break;
                case BP_STR_IS_EMPTY: quds_buf_append(em->out, "(quds_str_len("); emit_expr(em, e->as.field.object); quds_buf_append(em->out, ") == 0)"); break;
                case BP_ARR_LEN:
                    quds_buf_appendf(em->out, "INT64_C(%" PRId64 ")", e->as.field.object->type.array_len);
                    break;
                case BP_SLICE_LEN:
                    quds_buf_push_char(em->out, '(');
                    emit_expr(em, e->as.field.object);
                    quds_buf_append(em->out, ").len");
                    break;
                case BP_LIST_LEN:
                case BP_MAP_LEN: quds_buf_push_char(em->out, '('); emit_expr(em, e->as.field.object); quds_buf_append(em->out, ").ptr->len"); break;
                case BP_LIST_IS_EMPTY:
                case BP_MAP_IS_EMPTY: quds_buf_append(em->out, "(("); emit_expr(em, e->as.field.object); quds_buf_append(em->out, ").ptr->len == 0)"); break;
                case BP_RES_IS_OK: quds_buf_push_char(em->out, '('); emit_expr(em, e->as.field.object); quds_buf_append(em->out, ").is_ok"); break;
                case BP_RES_IS_ERR: quds_buf_append(em->out, "(!("); emit_expr(em, e->as.field.object); quds_buf_append(em->out, ").is_ok)"); break;
                case BP_OPT_IS_PRESENT: quds_buf_push_char(em->out, '('); emit_expr(em, e->as.field.object); quds_buf_append(em->out, ").has_value"); break;
                case BP_OPT_IS_MISSING: quds_buf_append(em->out, "(!("); emit_expr(em, e->as.field.object); quds_buf_append(em->out, ").has_value)"); break;
                case BP_ARENA_USED: quds_buf_append(em->out, "((int64_t)("); emit_expr(em, e->as.field.object); quds_buf_append(em->out, ").total_bytes)"); break;
                case BP_ENUM_NAME:
                    quds_buf_appendf(em->out, "quds_enum_name_%.*s(", (int)e->as.field.object->type.sealed->name.len,
                                     e->as.field.object->type.sealed->name.data);
                    emit_expr(em, e->as.field.object);
                    quds_buf_push_char(em->out, ')');
                    break;
                case BP_ENUM_INDEX:
                    quds_buf_append(em->out, "((int64_t)("); emit_expr(em, e->as.field.object); quds_buf_append(em->out, ").tag)");
                    break;
                case BP_ENUM_COUNT:
                    quds_buf_appendf(em->out, "INT64_C(%d)", e->as.field.resolved_enum_idx);
                    break;
                case BP_ENUM_VALUES: {
                    const QudsSealedDecl *esd = (e->type.elem && e->type.elem->kind == TY_SEALED) ? e->type.elem->sealed : NULL;
                    quds_buf_append(em->out, "((");
                    emit_c_type(em, e->type);
                    quds_buf_append(em->out, "){ {");
                    for (int64_t vi = 0; vi < e->type.array_len; vi++) {
                        int64_t tv = (esd && esd->is_enum) ? esd->variants[vi].int_value : vi;
                        quds_buf_appendf(em->out, "%s{ .tag = INT64_C(%" PRId64 ") }", vi ? ", " : " ", tv);
                    }
                    quds_buf_append(em->out, " } })");
                    break;
                }
                case BP_NONE:
                    quds_buf_push_char(em->out, '(');
                    emit_expr(em, e->as.field.object);
                    quds_buf_appendf(em->out, ")%sqf_%.*s",
                                     e->as.field.is_class_field ? "->" : ".",
                                     (int)e->as.field.field_name.len, e->as.field.field_name.data);
                    break;
            }
            break;
        case EXPR_CALL:
            if (e->as.call.builtin_method == BM_ARR_AS_PTR) {
                quds_buf_append(em->out, "(&((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ").data[0]))");
                break;
            }
            if (e->as.call.builtin_method == BM_ARR_AS_SLICE) {
                quds_buf_push_char(em->out, '(');
                emit_c_type(em, e->type);
                quds_buf_append(em->out, "){ .data = (&((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_appendf(em->out, ").data[0])), .len = INT64_C(%" PRId64 ") }",
                                 e->as.call.method_receiver->type.array_len);
                break;
            }
            if (e->as.call.builtin_method == BM_LIST_AS_SLICE) {
                quds_buf_push_char(em->out, '(');
                emit_c_type(em, e->type);
                quds_buf_append(em->out, "){ .data = (");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ").ptr->data, .len = (");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ").ptr->len }");
                break;
            }
            if (e->as.call.builtin_method == BM_LIST_AS_PTR) {
                quds_buf_append(em->out, "((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ").ptr->data)");
                break;
            }
            if (e->as.call.builtin_method == BM_SLICE_AS_PTR) {
                quds_buf_append(em->out, "((");
                emit_c_type(em, *e->as.call.method_receiver->type.elem);
                quds_buf_append(em->out, " *)(uintptr_t)((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ").data))");
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_IS_NULL) {
                quds_buf_append(em->out, "((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ") == NULL)");
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_READ) {
                quds_buf_append(em->out, "(*(");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_WRITE) {
                quds_buf_append(em->out, "(*(");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ") = (");
                emit_expr_as(em, e->as.call.args[0].value, *e->as.call.method_receiver->type.elem);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_VOLATILE_READ) {
                quds_buf_append(em->out, "(*(volatile ");
                emit_c_type(em, *e->as.call.method_receiver->type.elem);
                quds_buf_append(em->out, " *)(");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_VOLATILE_WRITE) {
                quds_buf_append(em->out, "(*(volatile ");
                emit_c_type(em, *e->as.call.method_receiver->type.elem);
                quds_buf_append(em->out, " *)(");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ") = (");
                emit_expr_as(em, e->as.call.args[0].value, *e->as.call.method_receiver->type.elem);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_OFFSET) {
                quds_buf_append(em->out, "((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ") + (ptrdiff_t)(");
                emit_expr(em, e->as.call.args[0].value);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_ATOMIC_LOAD ||
                e->as.call.builtin_method == BM_PTR_ATOMIC_LOAD_ACQ ||
                e->as.call.builtin_method == BM_PTR_ATOMIC_LOAD_RELAXED) {
                const char *ord = "__ATOMIC_SEQ_CST";
                if (e->as.call.builtin_method == BM_PTR_ATOMIC_LOAD_ACQ) ord = "__ATOMIC_ACQUIRE";
                else if (e->as.call.builtin_method == BM_PTR_ATOMIC_LOAD_RELAXED) ord = "__ATOMIC_RELAXED";
                quds_buf_append(em->out, "__atomic_load_n((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_appendf(em->out, "), %s)", ord);
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_ATOMIC_STORE ||
                e->as.call.builtin_method == BM_PTR_ATOMIC_STORE_REL ||
                e->as.call.builtin_method == BM_PTR_ATOMIC_STORE_RELAXED) {
                const char *ord = "__ATOMIC_SEQ_CST";
                if (e->as.call.builtin_method == BM_PTR_ATOMIC_STORE_REL) ord = "__ATOMIC_RELEASE";
                else if (e->as.call.builtin_method == BM_PTR_ATOMIC_STORE_RELAXED) ord = "__ATOMIC_RELAXED";
                quds_buf_append(em->out, "__atomic_store_n((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, "), (");
                emit_expr_as(em, e->as.call.args[0].value, *e->as.call.method_receiver->type.elem);
                quds_buf_appendf(em->out, "), %s)", ord);
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_ATOMIC_SWAP) {
                quds_buf_append(em->out, "__atomic_exchange_n((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, "), (");
                emit_expr_as(em, e->as.call.args[0].value, *e->as.call.method_receiver->type.elem);
                quds_buf_append(em->out, "), __ATOMIC_SEQ_CST)");
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_ATOMIC_FETCH_ADD ||
                e->as.call.builtin_method == BM_PTR_ATOMIC_FETCH_SUB ||
                e->as.call.builtin_method == BM_PTR_ATOMIC_FETCH_AND ||
                e->as.call.builtin_method == BM_PTR_ATOMIC_FETCH_OR ||
                e->as.call.builtin_method == BM_PTR_ATOMIC_FETCH_XOR) {
                const char *op = "__atomic_fetch_add";
                if (e->as.call.builtin_method == BM_PTR_ATOMIC_FETCH_SUB) op = "__atomic_fetch_sub";
                else if (e->as.call.builtin_method == BM_PTR_ATOMIC_FETCH_AND) op = "__atomic_fetch_and";
                else if (e->as.call.builtin_method == BM_PTR_ATOMIC_FETCH_OR) op = "__atomic_fetch_or";
                else if (e->as.call.builtin_method == BM_PTR_ATOMIC_FETCH_XOR) op = "__atomic_fetch_xor";
                quds_buf_appendf(em->out, "%s((", op);
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, "), (");
                emit_expr_as(em, e->as.call.args[0].value, *e->as.call.method_receiver->type.elem);
                quds_buf_append(em->out, "), __ATOMIC_SEQ_CST)");
                break;
            }
            if (e->as.call.builtin_method == BM_PTR_ATOMIC_CAS) {
                const char *sfx = "u64";
                switch (e->as.call.method_receiver->type.elem->kind) {
                    case TY_BOOL: sfx = "bool"; break;
                    case TY_I8: sfx = "i8"; break;
                    case TY_I16: sfx = "i16"; break;
                    case TY_I32: sfx = "i32"; break;
                    case TY_I64: sfx = "i64"; break;
                    case TY_U8: sfx = "u8"; break;
                    case TY_U16: sfx = "u16"; break;
                    case TY_U32: sfx = "u32"; break;
                    case TY_U64: sfx = "u64"; break;
                    case TY_ISIZE: sfx = "isize"; break;
                    case TY_USIZE: sfx = "usize"; break;
                    default: break;
                }
                quds_buf_appendf(em->out, "quds_atomic_cas_%s((", sfx);
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, "), (");
                emit_expr_as(em, e->as.call.args[0].value, *e->as.call.method_receiver->type.elem);
                quds_buf_append(em->out, "), (");
                emit_expr_as(em, e->as.call.args[1].value, *e->as.call.method_receiver->type.elem);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_FENCE_ACQUIRE) {
                quds_buf_append(em->out, "__atomic_thread_fence(__ATOMIC_ACQUIRE)");
                break;
            }
            if (e->as.call.builtin_method == BM_FENCE_RELEASE) {
                quds_buf_append(em->out, "__atomic_thread_fence(__ATOMIC_RELEASE)");
                break;
            }
            if (e->as.call.builtin_method == BM_FENCE_ACQ_REL) {
                quds_buf_append(em->out, "__atomic_thread_fence(__ATOMIC_ACQ_REL)");
                break;
            }
            if (e->as.call.builtin_method == BM_FENCE_SEQ_CST) {
                quds_buf_append(em->out, "__atomic_thread_fence(__ATOMIC_SEQ_CST)");
                break;
            }
            if (e->as.call.builtin_method == BM_COMPILER_FENCE) {
                quds_buf_append(em->out, "__atomic_signal_fence(__ATOMIC_SEQ_CST)");
                break;
            }
            if (e->as.call.builtin_method == BM_CPU_RELAX) {
                quds_buf_append(em->out, "quds_cpu_relax()");
                break;
            }
            if (e->as.call.builtin_method == BM_ENUM_FROM_INDEX || e->as.call.builtin_method == BM_ENUM_FROM_NAME) {
                const QudsSealedDecl *esd = e->type.elem->sealed;
                bool by_name = e->as.call.builtin_method == BM_ENUM_FROM_NAME;
                quds_buf_appendf(em->out, "quds_enum_from_%s_%.*s(", by_name ? "name" : "index",
                                 (int)esd->name.len, esd->name.data);
                if (by_name) emit_expr(em, e->as.call.args[0].value);
                else { quds_buf_append(em->out, "(int64_t)("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); }
                quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_ENUM_HAS || e->as.call.builtin_method == BM_ENUM_HAS_ANY) {
                bool is_any = e->as.call.builtin_method == BM_ENUM_HAS_ANY;
                quds_buf_append(em->out, "(((");
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ").tag & (");
                emit_expr(em, e->as.call.args[0].value);
                if (is_any) {
                    quds_buf_append(em->out, ").tag) != 0)");
                } else {
                    quds_buf_append(em->out, ").tag) == (");
                    emit_expr(em, e->as.call.args[0].value);
                    quds_buf_append(em->out, ").tag)");
                }
                break;
            }
            if (e->as.call.builtin_method == BM_ADDR_OF) {
                quds_buf_append(em->out, "(&(");
                emit_expr(em, e->as.call.args[0].value);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_FN_PTR) {
                const QudsFuncDecl *tfn = e->as.call.resolved_func;
                if (tfn->is_extern) {
                    if (tfn->is_headerless_extern) {
                        quds_buf_appendf(em->out, "quds_ext_m%u_%.*s", tfn->mod_id, (int)tfn->name.len, tfn->name.data);
                    } else {
                        QudsStrView lname = tfn->link_name.len ? tfn->link_name : tfn->name;
                        quds_buf_appendf(em->out, "%.*s", (int)lname.len, lname.data);
                    }
                } else if (tfn->is_export) {
                    QudsStrView ename = tfn->export_name.len ? tfn->export_name : tfn->name;
                    quds_buf_appendf(em->out, "%.*s", (int)ename.len, ename.data);
                } else {
                    QudsStrView fn_name = tfn->mangled_name.len ? tfn->mangled_name : tfn->name;
                    quds_buf_appendf(em->out, "quds_fn_%.*s", (int)fn_name.len, fn_name.data);
                }
                break;
            }
            if (e->as.call.builtin_method == BM_CSTR_TO_STRING) {
                quds_buf_append(em->out, "quds_str_from_cstr((const uint8_t *)(");
                emit_expr(em, e->as.call.args[0].value);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_UTF16_TO_STRING) {
                quds_buf_append(em->out, "quds_str_from_utf16((const uint16_t *)(");
                emit_expr(em, e->as.call.args[0].value);
                quds_buf_append(em->out, "), (int64_t)(");
                emit_expr(em, e->as.call.args[1].value);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_STATIC_ASSERT) {
                quds_buf_append(em->out, "((void)0)");
                break;
            }
            if (e->as.call.builtin_method == BM_STATIC_ASSERT_C) {
                emit_static_assert_c(em, e);
                break;
            }
            if (e->as.call.builtin_method == BM_SIZE_OF) {
                quds_buf_append(em->out, "((size_t)sizeof(");
                emit_c_type(em, e->as.call.resolved_sizeof_type);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_ALIGN_OF) {
                quds_buf_append(em->out, "((size_t)_Alignof(");
                emit_c_type(em, e->as.call.resolved_sizeof_type);
                quds_buf_append(em->out, "))");
                break;
            }
            if (e->as.call.builtin_method == BM_ORC_COLLECT) {
                quds_buf_append(em->out, "quds_orc_collect()");
                break;
            }
            if (e->as.call.builtin_method == BM_ASYNC_YIELD) {
                quds_buf_append(em->out, "quds_async_yield_new()");
                break;
            }
            if (e->as.call.builtin_method == BM_SLEEP_MS) {
                quds_buf_append(em->out, "quds_sleep_ms("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_MUTEX_NEW) {
                quds_buf_append(em->out, "quds_mutex_new("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_CHAN_NEW) {
                if (quds_type_is_generic_channel(e->type)) {
                    QudsBuf cm; quds_buf_init(&cm); quds_type_mangle(e->type, &cm);
                    quds_buf_appendf(em->out, "quds_new_%s(", cm.data);
                    emit_expr(em, e->as.call.args[0].value);
                    quds_buf_push_char(em->out, ')');
                    quds_buf_free(&cm);
                } else {
                    quds_buf_append(em->out, "quds_chan_new("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                }
                break;
            }
            if (e->as.call.builtin_method == BM_MAP_NEW) {
                QudsBuf mm; quds_buf_init(&mm); quds_type_mangle(e->type, &mm);
                quds_buf_appendf(em->out, "quds_new_%s(0, NULL, NULL)", mm.data);
                quds_buf_free(&mm);
                break;
            }
            if (e->as.call.builtin_method == BM_CHR) {
                quds_buf_append(em->out, "quds_str_from_byte("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_UTF8_CHR) {
                quds_buf_append(em->out, "quds_str_from_codepoint("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_CLI_ARGC) {
                quds_buf_append(em->out, "quds_cli_argc()");
                break;
            }
            if (e->as.call.builtin_method == BM_CLI_ARG) {
                quds_buf_append(em->out, "quds_cli_arg("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_FS_READ) {
                quds_buf_append(em->out, "quds_fs_read_res("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_FS_WRITE) {
                quds_buf_append(em->out, "quds_fs_write_res("); emit_expr(em, e->as.call.args[0].value);
                quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[1].value); quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_FS_EXISTS) {
                quds_buf_append(em->out, "quds_fs_exists("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_FS_REMOVE) {
                quds_buf_append(em->out, "quds_fs_remove("); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.builtin_method == BM_WEAK_UPGRADE) {
                QudsBuf m; quds_buf_init(&m); quds_type_mangle(e->type, &m);
                quds_buf_appendf(em->out, "quds_upgrade_%s(", m.data);
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_push_char(em->out, ')');
                quds_buf_free(&m);
                break;
            }
            if (e->as.call.builtin_method != BM_NONE) {
                QudsExpr *recv = e->as.call.method_receiver;
                QudsBuf m; quds_buf_init(&m); quds_type_mangle(recv->type, &m);
                switch (e->as.call.builtin_method) {
                    case BM_STR_CONTAINS: quds_buf_append(em->out, "quds_str_contains("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_STARTS_WITH: quds_buf_append(em->out, "quds_str_starts_with("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_ENDS_WITH: quds_buf_append(em->out, "quds_str_ends_with("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_SLICE: quds_buf_append(em->out, "quds_str_slice_copy("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[1].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_CHAR_SLICE: quds_buf_append(em->out, "quds_str_char_slice("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[1].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_BYTE_AT: quds_buf_appendf(em->out, "quds_str_byte_at(__FILE__, %u, ", e->span.line); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_CODEPOINT_AT: quds_buf_append(em->out, "quds_str_codepoint_at("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_INDEX_OF:
                        quds_buf_append(em->out, "quds_str_index_of("); emit_expr(em, recv); quds_buf_append(em->out, ", ");
                        emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, ", ");
                        if (e->as.call.arg_count == 2) emit_expr(em, e->as.call.args[1].value);
                        else quds_buf_append(em->out, "INT64_C(0)");
                        quds_buf_push_char(em->out, ')');
                        break;
                    case BM_STR_LAST_INDEX_OF: quds_buf_append(em->out, "quds_str_last_index_of("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_REPLACE: quds_buf_append(em->out, "quds_str_replace("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[1].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_TRIM: quds_buf_append(em->out, "quds_str_trim("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_TRIM_START: quds_buf_append(em->out, "quds_str_trim_start("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_TRIM_END: quds_buf_append(em->out, "quds_str_trim_end("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_REPEAT: quds_buf_append(em->out, "quds_str_repeat("); emit_expr(em, recv); quds_buf_append(em->out, ", (int64_t)("); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, "))"); break;
                    case BM_STR_TO_LOWER: quds_buf_append(em->out, "quds_str_to_lower("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_TO_UPPER: quds_buf_append(em->out, "quds_str_to_upper("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_TO_INT: quds_buf_append(em->out, "quds_str_to_opt_i64("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_TO_FLOAT: quds_buf_append(em->out, "quds_str_to_opt_f64("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_SPLIT: quds_buf_append(em->out, "quds_str_split("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_STR_AS_CSTR:
                        if (recv->kind == EXPR_STRING) {
                            quds_buf_append(em->out, "((uint8_t *)");
                            emit_c_str_data(em, recv->as.str_val.data, recv->as.str_val.len);
                            quds_buf_push_char(em->out, ')');
                        } else {
                            quds_buf_append(em->out, "((uint8_t *)quds_str_cstr(&(");
                            emit_expr(em, recv);
                            quds_buf_append(em->out, ")))");
                        }
                        break;
                    case BM_STR_TO_UTF16:
                        quds_buf_append(em->out, "quds_str_to_utf16_list(");
                        emit_expr(em, recv);
                        quds_buf_push_char(em->out, ')');
                        break;
                    case BM_SLICE_SUB: quds_buf_appendf(em->out, "quds_slice_sub_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[1].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_MUTEX_GET: quds_buf_append(em->out, "quds_mutex_get("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_MUTEX_SET: quds_buf_append(em->out, "quds_mutex_set("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_MUTEX_ADD: quds_buf_append(em->out, "quds_mutex_add("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_MUTEX_LOCK: quds_buf_append(em->out, "quds_mutex_lock("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_MUTEX_UNLOCK: quds_buf_append(em->out, "quds_mutex_unlock("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_CHAN_SEND:
                        if (quds_type_is_generic_channel(recv->type)) {
                            quds_buf_appendf(em->out, "quds_send_%s(", m.data); emit_expr(em, recv);
                            quds_buf_append(em->out, ", "); emit_expr_owned(em, e->as.call.args[0].value, *recv->type.elem);
                            quds_buf_push_char(em->out, ')');
                        } else {
                            quds_buf_append(em->out, "quds_chan_send("); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')');
                        }
                        break;
                    case BM_CHAN_RECV:
                        if (quds_type_is_generic_channel(recv->type)) {
                            quds_buf_appendf(em->out, "quds_recv_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')');
                        } else {
                            quds_buf_append(em->out, "quds_chan_recv_opt("); emit_expr(em, recv); quds_buf_push_char(em->out, ')');
                        }
                        break;
                    case BM_CHAN_CLOSE:
                        if (quds_type_is_generic_channel(recv->type)) {
                            quds_buf_appendf(em->out, "quds_close_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')');
                        } else {
                            quds_buf_append(em->out, "quds_chan_close("); emit_expr(em, recv); quds_buf_push_char(em->out, ')');
                        }
                        break;
                    case BM_TASK_JOIN: quds_buf_append(em->out, "quds_task_join("); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_TG_SPAWN: {
                        uint32_t tid = find_hoisted(em, e);
                        quds_buf_append(em->out, "quds_task_group_spawn(&("); emit_expr(em, recv);
                        quds_buf_appendf(em->out, "), __q_tgfn_%u.invoke, __q_tgfn_%u.env, __q_tgfn_%u.drop_env)", tid, tid, tid);
                        break;
                    }
                    case BM_LIST_ADD: quds_buf_appendf(em->out, "quds_add_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr_owned(em, e->as.call.args[0].value, *recv->type.elem); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_INSERT: quds_buf_appendf(em->out, "quds_insert_%s(__FILE__, %u, ", m.data, e->span.line); emit_expr(em, recv); quds_buf_append(em->out, ", (int64_t)("); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, "), "); emit_expr_owned(em, e->as.call.args[1].value, *recv->type.elem); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_REMOVE_AT: quds_buf_appendf(em->out, "quds_remove_at_%s(__FILE__, %u, ", m.data, e->span.line); emit_expr(em, recv); quds_buf_append(em->out, ", (int64_t)("); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, "))"); break;
                    case BM_LIST_POP: quds_buf_appendf(em->out, "quds_pop_%s(__FILE__, %u, ", m.data, e->span.line); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_CLEAR: quds_buf_appendf(em->out, "quds_clear_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_CONTAINS: quds_buf_appendf(em->out, "quds_contains_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr_as(em, e->as.call.args[0].value, *recv->type.elem); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_INDEX_OF: quds_buf_appendf(em->out, "quds_index_of_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr_as(em, e->as.call.args[0].value, *recv->type.elem); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_REVERSE: quds_buf_appendf(em->out, "quds_reverse_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_CLONE: quds_buf_appendf(em->out, "quds_clone_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_EXTEND: quds_buf_appendf(em->out, "quds_extend_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_FIRST: quds_buf_appendf(em->out, "quds_first_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_LAST: quds_buf_appendf(em->out, "quds_last_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_SORT: quds_buf_appendf(em->out, "quds_sort_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_SORT_BY:
                        quds_buf_appendf(em->out, "quds_sort_by_%s(", m.data); emit_expr(em, recv);
                        quds_buf_append(em->out, ", ("); emit_expr(em, e->as.call.args[0].value);
                        quds_buf_append(em->out, ").env, ("); emit_expr(em, e->as.call.args[0].value);
                        quds_buf_append(em->out, ").invoke)");
                        break;
                    case BM_LIST_RESIZE: quds_buf_appendf(em->out, "quds_resize_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", (int64_t)("); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, "), "); emit_expr_as(em, e->as.call.args[1].value, *recv->type.elem); quds_buf_push_char(em->out, ')'); break;
                    case BM_LIST_RESERVE: quds_buf_appendf(em->out, "quds_reserve_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", (int64_t)("); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, "))"); break;
                    case BM_MAP_SET: quds_buf_appendf(em->out, "quds_set_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr_owned(em, e->as.call.args[0].value, *recv->type.key); quds_buf_append(em->out, ", "); emit_expr_owned(em, e->as.call.args[1].value, *recv->type.val); quds_buf_push_char(em->out, ')'); break;
                    case BM_MAP_CONTAINS: quds_buf_appendf(em->out, "quds_contains_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_MAP_REMOVE: quds_buf_appendf(em->out, "quds_remove_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_MAP_GET_OR: quds_buf_appendf(em->out, "quds_get_or_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[1].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_MAP_KEYS: quds_buf_appendf(em->out, "quds_keys_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_MAP_VALUES: quds_buf_appendf(em->out, "quds_values_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_MAP_CLEAR: quds_buf_appendf(em->out, "quds_clear_%s(", m.data); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_RES_UNWRAP_OR:
                    case BM_OPT_UNWRAP_OR: quds_buf_appendf(em->out, "quds_unwrap_or_%s(", m.data); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_RES_UNWRAP:
                    case BM_OPT_UNWRAP: quds_buf_appendf(em->out, "quds_unwrap_%s(__FILE__, %u, ", m.data, e->span.line); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    case BM_RES_EXPECT:
                    case BM_OPT_EXPECT: quds_buf_appendf(em->out, "quds_expect_%s(__FILE__, %u, ", m.data, e->span.line); emit_expr(em, recv); quds_buf_append(em->out, ", "); emit_expr(em, e->as.call.args[0].value); quds_buf_push_char(em->out, ')'); break;
                    case BM_RES_UNWRAP_ERR: quds_buf_appendf(em->out, "quds_unwrap_err_%s(__FILE__, %u, ", m.data, e->span.line); emit_expr(em, recv); quds_buf_push_char(em->out, ')'); break;
                    default: break;
                }
                quds_buf_free(&m);
                break;
            }
            if (e->as.call.is_cfn_call) {
                quds_buf_push_char(em->out, '(');
                emit_expr(em, e->as.call.callee);
                quds_buf_append(em->out, ")(");
                for (size_t i = 0; i < e->as.call.arg_count; i++) {
                    if (i > 0) quds_buf_append(em->out, ", ");
                    if (e->as.call.callee->type.fn_type && i < e->as.call.callee->type.fn_type->param_count) {
                        emit_expr_as(em, e->as.call.args[i].value, e->as.call.callee->type.fn_type->param_types[i]);
                    } else {
                        emit_expr(em, e->as.call.args[i].value);
                    }
                }
                quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.is_closure_call) {
                emit_expr(em, e->as.call.callee);
                quds_buf_append(em->out, ".invoke(");
                emit_expr(em, e->as.call.callee);
                quds_buf_append(em->out, ".env");
                for (size_t i = 0; i < e->as.call.arg_count; i++) {
                    quds_buf_append(em->out, ", ");
                    emit_expr(em, e->as.call.args[i].value);
                }
                quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.resolved_iface != NULL) {
                QudsFuncDecl *m = e->as.call.resolved_func;
                quds_buf_push_char(em->out, '(');
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_appendf(em->out, ").vt->m_%.*s((", (int)m->name.len, m->name.data);
                emit_expr(em, e->as.call.method_receiver);
                quds_buf_append(em->out, ").obj");
                for (size_t i = 0; i < m->param_count; i++) {
                    quds_buf_append(em->out, ", ");
                    int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[i] : (int)i;
                    const QudsExpr *arg_val = (arg_idx >= 0) ? e->as.call.args[arg_idx].value : m->params[i].default_expr;
                    emit_expr_as(em, arg_val, m->params[i].type_ref.resolved);
                }
                quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.resolved_sealed != NULL) {
                QudsSealedDecl *sd = e->as.call.resolved_sealed;
                int vi = e->as.call.resolved_variant_idx;
                const QudsVariantDecl *vd = &sd->variants[vi];
                quds_buf_appendf(em->out, "(quds_sd_%.*s){ .tag = %d", (int)sd->name.len, sd->name.data, vi);
                if (vd->field_count > 0) {
                    quds_buf_appendf(em->out, ", .u.v%d = { ", vi);
                    for (size_t i = 0; i < vd->field_count; i++) {
                        if (i > 0) quds_buf_append(em->out, ", ");
                        quds_buf_appendf(em->out, ".qf_%.*s = ", (int)vd->fields[i].name.len, vd->fields[i].name.data);
                        int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[i] : (int)i;
                        emit_expr_owned(em, e->as.call.args[arg_idx].value, vd->fields[i].type_ref.resolved);
                    }
                    quds_buf_append(em->out, " }");
                }
                quds_buf_append(em->out, " }");
                break;
            }
            if (e->as.call.resolved_class_ctor != NULL) {
                QudsClassDecl *cls = e->as.call.resolved_class_ctor;
                quds_buf_appendf(em->out, "quds_new_cls_%.*s(", (int)cls->name.len, cls->name.data);
                for (size_t i = 0; i < cls->field_count; i++) {
                    if (i > 0) quds_buf_append(em->out, ", ");
                    int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[i] : -1;
                    if (arg_idx >= 0) emit_expr_owned(em, e->as.call.args[arg_idx].value, cls->fields[i].type_ref.resolved);
                    else if (cls->fields[i].default_expr) emit_expr_owned(em, cls->fields[i].default_expr, cls->fields[i].type_ref.resolved);
                    else quds_buf_append(em->out, "0");
                }
                quds_buf_push_char(em->out, ')');
                break;
            }
            if (e->as.call.resolved_ctor != NULL) {
                QudsValueClassDecl *vc = e->as.call.resolved_ctor;
                QudsStrView vn = vc->mangled_name.len ? vc->mangled_name : vc->name;
                quds_buf_appendf(em->out, "(quds_t_%.*s){", (int)vn.len, vn.data);
                if (vc->is_union) {
                    bool any = false;
                    for (size_t i = 0; i < vc->field_count; i++) {
                        int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[i] : -1;
                        if (arg_idx >= 0) {
                            quds_buf_appendf(em->out, ".qf_%.*s = ", (int)vc->fields[i].name.len, vc->fields[i].name.data);
                            emit_expr_owned(em, e->as.call.args[arg_idx].value, vc->fields[i].type_ref.resolved);
                            any = true;
                            break;
                        }
                    }
                    if (!any) quds_buf_append(em->out, "0");
                } else {
                    for (size_t i = 0; i < vc->field_count; i++) {
                        if (i > 0) quds_buf_append(em->out, ", ");
                        quds_buf_appendf(em->out, ".qf_%.*s = ", (int)vc->fields[i].name.len, vc->fields[i].name.data);
                        int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[i] : -1;
                        if (arg_idx >= 0) emit_expr_owned(em, e->as.call.args[arg_idx].value, vc->fields[i].type_ref.resolved);
                        else if (vc->fields[i].default_expr) emit_expr_owned(em, vc->fields[i].default_expr, vc->fields[i].type_ref.resolved);
                        else quds_buf_append(em->out, "0");
                    }
                }
                quds_buf_push_char(em->out, '}');
            } else if (e->as.call.resolved_func != NULL) {
                QudsFuncDecl *fn = e->as.call.resolved_func;
                bool first = true;
                if (e->as.call.is_method_call && fn->owner_class) {
                    quds_buf_appendf(em->out, "quds_cm_%.*s_%.*s((quds_cls_%.*s *)(",
                                     (int)fn->owner_class->name.len, fn->owner_class->name.data,
                                     (int)fn->name.len, fn->name.data,
                                     (int)fn->owner_class->name.len, fn->owner_class->name.data);
                    if (e->as.call.method_receiver) emit_expr(em, e->as.call.method_receiver);
                    else quds_buf_append(em->out, "quds_self");
                    quds_buf_push_char(em->out, ')');
                    first = false;
                } else if (e->as.call.is_method_call && fn->owner_vclass) {
                    QudsStrView vn = fn->owner_vclass->mangled_name.len ? fn->owner_vclass->mangled_name : fn->owner_vclass->name;
                    bool cur_is_vc_ptr = (em->cur_func && em->cur_func->owner_vclass && em->cur_func->is_prop_setter);
                    quds_buf_appendf(em->out, "quds_m_%.*s_%.*s(", (int)vn.len, vn.data, (int)fn->name.len, fn->name.data);
                    if (e->as.call.method_receiver) emit_expr(em, e->as.call.method_receiver);
                    else if (cur_is_vc_ptr) quds_buf_append(em->out, "(*quds_self)");
                    else quds_buf_append(em->out, "quds_self");
                    first = false;
                } else if (e->as.call.is_method_call && fn->is_extension) {
                    QudsStrView fn_name = fn->mangled_name.len ? fn->mangled_name : fn->name;
                    quds_buf_appendf(em->out, "quds_fn_%.*s(", (int)fn_name.len, fn_name.data);
                    if (e->as.call.method_receiver) emit_expr_as(em, e->as.call.method_receiver, fn->ext_receiver_type);
                    else quds_buf_append(em->out, "quds_self");
                    first = false;
                } else if (fn->is_extern) {
                    if (fn->is_headerless_extern) {
                        quds_buf_appendf(em->out, "quds_ext_m%u_%.*s(", fn->mod_id, (int)fn->name.len, fn->name.data);
                    } else {
                        QudsStrView lname = fn->link_name.len ? fn->link_name : fn->name;
                        quds_buf_appendf(em->out, "%.*s(", (int)lname.len, lname.data);
                    }
                } else if (fn->is_export) {
                    QudsStrView ename = fn->export_name.len ? fn->export_name : fn->name;
                    quds_buf_appendf(em->out, "%.*s(", (int)ename.len, ename.data);
                } else {
                    QudsStrView fn_name = fn->mangled_name.len ? fn->mangled_name : fn->name;
                    quds_buf_appendf(em->out, "quds_fn_%.*s(", (int)fn_name.len, fn_name.data);
                }
                for (size_t i = 0; i < fn->param_count; i++) {
                    if (!first) quds_buf_append(em->out, ", ");
                    first = false;
                    int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[i] : (int)i;
                    const QudsExpr *arg_val = (arg_idx >= 0) ? e->as.call.args[arg_idx].value : fn->params[i].default_expr;
                    if (fn->params[i].is_mut) {
                        if (arg_val->kind == EXPR_IDENT && arg_val->as.ident.is_mut_param) {
                            quds_buf_appendf(em->out, "quds_v_%.*s_%u",
                                             (int)arg_val->as.ident.name.len, arg_val->as.ident.name.data, arg_val->as.ident.sym_id);
                        } else {
                            quds_buf_append(em->out, "&("); emit_expr(em, arg_val); quds_buf_push_char(em->out, ')');
                        }
                    } else if (fn->params[i].is_take) {
                        if (arg_val->kind == EXPR_IDENT) {
                            scope_mark_moved(em, arg_val->as.ident.sym_id);
                            emit_expr(em, arg_val);
                        } else emit_expr_owned(em, arg_val, fn->params[i].type_ref.resolved);
                    } else {
                        emit_expr_as(em, arg_val, fn->params[i].type_ref.resolved);
                    }
                }
                quds_buf_push_char(em->out, ')');
            }
            break;
        case EXPR_IF: {
            uint32_t tid = find_hoisted(em, e);
            if (tid != 0) {
                quds_buf_appendf(em->out, "__q_ifres_%u", tid);
                break;
            }
            quds_buf_push_char(em->out, '(');
            emit_expr(em, e->as.if_expr.cond);
            quds_buf_append(em->out, " ? ");
            emit_expr_as(em, e->as.if_expr.then_expr, e->type);
            quds_buf_append(em->out, " : ");
            emit_expr_as(em, e->as.if_expr.else_expr, e->type);
            quds_buf_push_char(em->out, ')');
            break;
        }
    }
}

static void emit_stmt(Emitter *em, const QudsStmt *st) {
    emit_line_directive(em, st->span);
    em->hoisted_count = 0;

    switch (st->kind) {
        case STMT_BINDING: {
            hoist_exprs(em, st->as.binding.init);
            emit_indent(em);
            if (st->as.binding.resolved_as_assign) {
                char lhs_name[128];
                if (st->as.binding.target_is_class_field) {
                    snprintf(lhs_name, sizeof(lhs_name), "quds_self->qf_%.*s",
                             (int)st->as.binding.name.len, st->as.binding.name.data);
                } else if (st->as.binding.target_is_mut_param) {
                    snprintf(lhs_name, sizeof(lhs_name), "(*quds_v_%.*s_%u)",
                             (int)st->as.binding.name.len, st->as.binding.name.data, st->as.binding.sym_id);
                } else if (is_sm_var(em, st->as.binding.sym_id)) {
                    snprintf(lhs_name, sizeof(lhs_name), "sm->quds_v_%.*s_%u",
                             (int)st->as.binding.name.len, st->as.binding.name.data, st->as.binding.sym_id);
                } else {
                    const QudsConstDecl *ecd = NULL;
                    for (size_t ci = 0; ci < em->prog->const_count; ci++) {
                        if (em->prog->consts[ci]->sym_id == st->as.binding.sym_id &&
                            em->prog->consts[ci]->is_export) {
                            ecd = em->prog->consts[ci];
                            break;
                        }
                    }
                    if (ecd) {
                        QudsStrView ename = ecd->export_name.len ? ecd->export_name : ecd->name;
                        snprintf(lhs_name, sizeof(lhs_name), "%.*s", (int)ename.len, ename.data);
                    } else {
                        snprintf(lhs_name, sizeof(lhs_name), "quds_v_%.*s_%u",
                                 (int)st->as.binding.name.len, st->as.binding.name.data, st->as.binding.sym_id);
                    }
                }
                if (st->as.binding.is_perceus_string_reuse) {
                    const QudsExpr *rhs = st->as.binding.init->as.binary.right;
                    if (is_owned_temp_str(rhs) && find_hoisted_temp_str(em, rhs) == 0) {
                        uint32_t tid = ++em->tmp_counter;
                        quds_buf_appendf(em->out, "{ QudsString __q_rhs_%u = ", tid);
                        emit_expr(em, rhs);
                        quds_buf_appendf(em->out, "; %s = quds_str_concat_owned(%s, __q_rhs_%u); quds_str_release(__q_rhs_%u); }\n",
                                         lhs_name, lhs_name, tid, tid);
                    } else {
                        quds_buf_appendf(em->out, "%s = quds_str_concat_owned(%s, ", lhs_name, lhs_name);
                        emit_expr(em, rhs);
                        quds_buf_append(em->out, ");\n");
                    }
                } else if (quds_type_needs_drop(st->as.binding.resolved_type)) {
                    uint32_t tid = ++em->tmp_counter;
                    emit_c_type(em, st->as.binding.resolved_type);
                    quds_buf_appendf(em->out, " __q_new_%u = ", tid);
                    emit_expr_owned(em, st->as.binding.init, st->as.binding.resolved_type);
                    quds_buf_append(em->out, ";\n");
                    emit_indent(em);
                    emit_drop_call(em->out, st->as.binding.resolved_type, lhs_name);
                    quds_buf_append(em->out, ";\n");
                    emit_indent(em);
                    quds_buf_appendf(em->out, "%s = __q_new_%u;\n", lhs_name, tid);
                } else {
                    quds_buf_appendf(em->out, "%s = ", lhs_name);
                    emit_expr_as(em, st->as.binding.init, st->as.binding.resolved_type);
                    quds_buf_append(em->out, ";\n");
                }
                scope_unmark_moved(em, st->as.binding.sym_id);
            } else if (is_sm_var(em, st->as.binding.sym_id)) {
                char vname[128];
                snprintf(vname, sizeof(vname), "sm->quds_v_%.*s_%u",
                         (int)st->as.binding.name.len, st->as.binding.name.data, st->as.binding.sym_id);
                quds_buf_appendf(em->out, "%s = ", vname);
                emit_expr_owned(em, st->as.binding.init, st->as.binding.resolved_type);
                quds_buf_append(em->out, ";\n");
            } else {
                char vname[128];
                snprintf(vname, sizeof(vname), "quds_v_%.*s_%u",
                         (int)st->as.binding.name.len, st->as.binding.name.data, st->as.binding.sym_id);
                if (!st->as.binding.is_var && !quds_type_needs_drop(st->as.binding.resolved_type) &&
                    st->as.binding.resolved_type.kind != TY_PTR) {
                    quds_buf_append(em->out, "const ");
                }
                emit_c_type(em, st->as.binding.resolved_type);
                if (!st->as.binding.is_var && st->as.binding.resolved_type.kind == TY_PTR) {
                    quds_buf_append(em->out, "const");
                }
                quds_buf_appendf(em->out, " %s = ", vname);
                emit_expr_owned(em, st->as.binding.init, st->as.binding.resolved_type);
                quds_buf_append(em->out, ";\n");
                emit_indent(em);
                quds_buf_appendf(em->out, "(void)%s;\n", vname);
                scope_track_var(em, vname, st->as.binding.sym_id, st->as.binding.resolved_type);
            }
            break;
        }
        case STMT_ASSIGN: {
            if (st->as.assign.target->kind == EXPR_FIELD &&
                st->as.assign.target->as.field.resolved_prop_setter != NULL) {
                const QudsFuncDecl *setter = st->as.assign.target->as.field.resolved_prop_setter;
                const QudsFuncDecl *getter = st->as.assign.target->as.field.resolved_prop_getter;
                const QudsExpr *obj = st->as.assign.target->as.field.object;
                const QudsExpr *val = st->as.assign.value;
                bool is_vc = (setter->owner_vclass != NULL);
                bool take_val = (setter->param_count > 0 && setter->params[0].is_take);
                QudsType ptype = (setter->param_count > 0) ? setter->params[0].type_ref.resolved : val->type;
                hoist_exprs(em, obj);
                if (!is_vc) hoist_temp_owned(em, obj);
                hoist_exprs(em, val);
                if (!take_val || st->as.assign.op != ASSIGN_EQ) hoist_temp_owned(em, val);
                if (st->as.assign.op == ASSIGN_EQ) {
                    emit_indent(em);
                    emit_member_call_head(em, setter, obj, is_vc);
                    quds_buf_append(em->out, ", ");
                    if (take_val) emit_expr_owned(em, val, ptype);
                    else emit_expr_as(em, val, ptype);
                    quds_buf_append(em->out, ");\n");
                } else if (getter != NULL) {
                    if (st->as.assign.op == ASSIGN_ADD && getter->resolved_return_type.kind == TY_STRING) {
                        uint32_t gtid = ++em->tmp_counter;
                        uint32_t ctid = ++em->tmp_counter;
                        emit_indent(em);
                        quds_buf_appendf(em->out, "{ QudsString __q_pg_%u = ", gtid);
                        emit_member_call_head(em, getter, obj, false);
                        quds_buf_appendf(em->out, "); QudsString __q_pc_%u = quds_str_concat(__q_pg_%u, ", ctid, gtid);
                        emit_expr(em, val);
                        quds_buf_appendf(em->out, "); quds_str_release(__q_pg_%u); ", gtid);
                        emit_member_call_head(em, setter, obj, is_vc);
                        quds_buf_appendf(em->out, ", __q_pc_%u); ", ctid);
                        if (!take_val) quds_buf_appendf(em->out, "quds_str_release(__q_pc_%u); ", ctid);
                        quds_buf_append(em->out, "}\n");
                    } else {
                        const char *bop = "+";
                        switch (st->as.assign.op) {
                            case ASSIGN_ADD: bop = "+"; break; case ASSIGN_SUB: bop = "-"; break;
                            case ASSIGN_MUL: bop = "*"; break; case ASSIGN_DIV: bop = "/"; break;
                            case ASSIGN_MOD: bop = "%"; break; default: break;
                        }
                        emit_indent(em);
                        emit_member_call_head(em, setter, obj, is_vc);
                        quds_buf_append(em->out, ", ((");
                        emit_member_call_head(em, getter, obj, false);
                        quds_buf_appendf(em->out, ")) %s (", bop);
                        emit_expr(em, val);
                        quds_buf_append(em->out, ")));\n");
                    }
                }
                break;
            }
            hoist_exprs(em, st->as.assign.target);
            hoist_exprs(em, st->as.assign.value);
            emit_indent(em);
            if (st->as.assign.is_perceus_string_reuse) {
                const QudsExpr *rhs = st->as.assign.value;
                if (is_owned_temp_str(rhs) && find_hoisted_temp_str(em, rhs) == 0) {
                    uint32_t tid = ++em->tmp_counter;
                    quds_buf_appendf(em->out, "{ QudsString __q_rhs_%u = ", tid);
                    emit_expr(em, rhs);
                    quds_buf_append(em->out, "; ");
                    emit_expr(em, st->as.assign.target);
                    quds_buf_append(em->out, " = quds_str_concat_owned(");
                    emit_expr(em, st->as.assign.target);
                    quds_buf_appendf(em->out, ", __q_rhs_%u); quds_str_release(__q_rhs_%u); }\n", tid, tid);
                } else {
                    emit_expr(em, st->as.assign.target);
                    quds_buf_append(em->out, " = quds_str_concat_owned(");
                    emit_expr(em, st->as.assign.target); quds_buf_append(em->out, ", ");
                    emit_expr(em, rhs); quds_buf_append(em->out, ");\n");
                }
                break;
            }
            if (st->as.assign.op == ASSIGN_EQ && quds_type_needs_drop(st->as.assign.target->type)) {
                QudsBuf lhs_b; quds_buf_init(&lhs_b);
                QudsBuf *saved = em->out;
                em->out = &lhs_b; emit_expr(em, st->as.assign.target);
                em->out = saved;
                uint32_t tid = ++em->tmp_counter;
                emit_c_type(em, st->as.assign.target->type);
                quds_buf_appendf(em->out, " __q_new_%u = ", tid);
                emit_expr_owned(em, st->as.assign.value, st->as.assign.target->type);
                quds_buf_append(em->out, ";\n");
                emit_indent(em);
                emit_drop_call(em->out, st->as.assign.target->type, lhs_b.data);
                quds_buf_append(em->out, ";\n");
                emit_indent(em);
                quds_buf_appendf(em->out, "%s = __q_new_%u;\n", lhs_b.data, tid);
                quds_buf_free(&lhs_b);
                break;
            }
            emit_expr(em, st->as.assign.target);
            const char *op = "=";
            switch (st->as.assign.op) {
                case ASSIGN_EQ: op = "="; break; case ASSIGN_ADD: op = "+="; break;
                case ASSIGN_SUB: op = "-="; break; case ASSIGN_MUL: op = "*="; break;
                case ASSIGN_DIV: op = "/="; break; case ASSIGN_MOD: op = "%="; break;
            }
            quds_buf_appendf(em->out, " %s ", op);
            emit_expr_as(em, st->as.assign.value, st->as.assign.target->type);
            quds_buf_append(em->out, ";\n");
            break;
        }
        case STMT_IF: {
            size_t open_elses = 0;
            for (size_t i = 0; i < st->as.if_stmt.branch_count; i++) {
                const QudsIfBranch *br = &st->as.if_stmt.branches[i];
                if (i == 0) {
                    hoist_exprs(em, br->cond);
                    emit_indent(em);
                    quds_buf_append(em->out, "if ((bool)("); emit_expr(em, br->cond); quds_buf_append(em->out, ")) {\n");
                    em->indent++; push_emit_scope(em, false);
                    emit_block(em, &br->body);
                    pop_emit_scope(em, true); em->indent--;
                    emit_indent(em); quds_buf_append(em->out, "}\n");
                } else if (br->cond != NULL) {
                    emit_indent(em); quds_buf_append(em->out, "else {\n");
                    em->indent++; push_emit_scope(em, false);
                    open_elses++;
                    hoist_exprs(em, br->cond);
                    emit_indent(em);
                    quds_buf_append(em->out, "if ((bool)("); emit_expr(em, br->cond); quds_buf_append(em->out, ")) {\n");
                    em->indent++; push_emit_scope(em, false);
                    emit_block(em, &br->body);
                    pop_emit_scope(em, true); em->indent--;
                    emit_indent(em); quds_buf_append(em->out, "}\n");
                } else {
                    emit_indent(em); quds_buf_append(em->out, "else {\n");
                    em->indent++; push_emit_scope(em, false);
                    emit_block(em, &br->body);
                    pop_emit_scope(em, true); em->indent--;
                    emit_indent(em); quds_buf_append(em->out, "}\n");
                }
            }
            while (open_elses > 0) {
                pop_emit_scope(em, true); em->indent--;
                emit_indent(em); quds_buf_append(em->out, "}\n");
                open_elses--;
            }
            break;
        }
        case STMT_IF_LET: {
            hoist_exprs(em, st->as.if_let.opt_expr);
            uint32_t tid = ++em->tmp_counter;
            bool temp_opt_drop = quds_type_needs_drop(st->as.if_let.opt_expr->type) &&
                                 st->as.if_let.opt_expr->kind != EXPR_IDENT &&
                                 !(st->as.if_let.opt_expr->kind == EXPR_FIELD && !st->as.if_let.opt_expr->as.field.resolved_prop_getter) &&
                                 !(st->as.if_let.opt_expr->kind == EXPR_INDEX && !st->as.if_let.opt_expr->as.index_expr.resolved_op_fn);
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            emit_indent(em); emit_c_type(em, st->as.if_let.opt_expr->type);
            quds_buf_appendf(em->out, " __q_opt_%u = ", tid);
            emit_expr(em, st->as.if_let.opt_expr);
            quds_buf_append(em->out, ";\n");
            /* The payload borrows the optional until either branch exits.
             * Register the owner so return, break and continue also release it. */
            push_emit_scope(em, false);
            if (temp_opt_drop) {
                char oname[64];
                snprintf(oname, sizeof(oname), "__q_opt_%u", tid);
                scope_track_var(em, oname, 0, st->as.if_let.opt_expr->type);
            }
            emit_indent(em); quds_buf_appendf(em->out, "if (__q_opt_%u.has_value) {\n", tid);
            em->indent++; push_emit_scope(em, false);
            emit_indent(em); quds_buf_append(em->out, "QUDS_UNUSED "); emit_c_type(em, st->as.if_let.bound_type);
            quds_buf_appendf(em->out, " quds_v_%.*s_%u = __q_opt_%u.value;\n",
                             (int)st->as.if_let.var_name.len, st->as.if_let.var_name.data, st->as.if_let.sym_id, tid);
            emit_block(em, &st->as.if_let.then_body);
            pop_emit_scope(em, true); em->indent--;
            emit_indent(em); quds_buf_append(em->out, "}\n");
            if (st->as.if_let.has_else) {
                emit_indent(em); quds_buf_append(em->out, "else {\n");
                em->indent++; push_emit_scope(em, false);
                emit_block(em, &st->as.if_let.else_body);
                pop_emit_scope(em, true); em->indent--;
                emit_indent(em); quds_buf_append(em->out, "}\n");
            }
            pop_emit_scope(em, true);
            em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_MATCH:
            hoist_exprs(em, st->as.match_stmt.subject);
            emit_match_dispatch(em, st->as.match_stmt.subject, st->as.match_stmt.arms,
                                st->as.match_stmt.arm_count, false, quds_type_primitive(TY_VOID), 0);
            break;
        case STMT_WHILE:
            emit_indent(em); quds_buf_append(em->out, "while ((bool)("); emit_expr(em, st->as.while_stmt.cond); quds_buf_append(em->out, ")) {\n");
            em->indent++; push_emit_scope(em, true); emit_block(em, &st->as.while_stmt.body); pop_emit_scope(em, true); em->indent--;
            emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        case STMT_FOR_RANGE: {
            uint32_t id = ++em->tmp_counter;
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            emit_indent(em); quds_buf_appendf(em->out, "const int64_t __qs_%u = (int64_t)(", id); emit_expr(em, st->as.for_range.start); quds_buf_append(em->out, ");\n");
            emit_indent(em); quds_buf_appendf(em->out, "const int64_t __qe_%u = (int64_t)(", id); emit_expr(em, st->as.for_range.end); quds_buf_append(em->out, ");\n");
            emit_indent(em);
            if (st->as.for_range.step) {
                quds_buf_appendf(em->out, "const int64_t __qst_%u = (int64_t)(", id); emit_expr(em, st->as.for_range.step); quds_buf_append(em->out, ");\n");
                emit_indent(em); quds_buf_appendf(em->out, "quds_check_step(__FILE__, %u, __qst_%u);\n", st->as.for_range.step->span.line, id);
            } else {
                quds_buf_appendf(em->out, "const int64_t __qst_%u = (__qs_%u <= __qe_%u) ? 1 : -1;\n", id, id, id);
            }
            emit_indent(em);
            const char *pc = st->as.for_range.inclusive ? "<=" : "<";
            const char *nc = st->as.for_range.inclusive ? ">=" : ">";
            quds_buf_appendf(em->out, "for (int64_t __qi_%u = __qs_%u; (__qst_%u > 0) ? (__qi_%u %s __qe_%u) : (__qi_%u %s __qe_%u); __qi_%u += __qst_%u) {\n",
                             id, id, id, id, pc, id, id, nc, id, id, id);
            em->indent++; push_emit_scope(em, true);
            emit_indent(em); quds_buf_appendf(em->out, "const int64_t quds_v_%.*s_%u = __qi_%u;\n", (int)st->as.for_range.var_name.len, st->as.for_range.var_name.data, st->as.for_range.sym_id, id);
            emit_indent(em); quds_buf_appendf(em->out, "(void)quds_v_%.*s_%u;\n", (int)st->as.for_range.var_name.len, st->as.for_range.var_name.data, st->as.for_range.sym_id);
            emit_block(em, &st->as.for_range.body);
            pop_emit_scope(em, true); em->indent--;
            emit_indent(em); quds_buf_append(em->out, "}\n");
            em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_FOR_IN: {
            uint32_t id = ++em->tmp_counter;
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            push_emit_scope(em, false);
            hoist_exprs(em, st->as.for_in.iterable);
            hoist_temp_owned(em, st->as.for_in.iterable);
            if (st->as.for_in.iterable->type.kind == TY_ARRAY) {
                bool is_addr = (st->as.for_in.iterable->kind == EXPR_IDENT ||
                                (st->as.for_in.iterable->kind == EXPR_FIELD && !st->as.for_in.iterable->as.field.resolved_prop_getter) ||
                                (st->as.for_in.iterable->kind == EXPR_INDEX && !st->as.for_in.iterable->as.index_expr.resolved_op_fn)) &&
                               find_hoisted_temp_str(em, st->as.for_in.iterable) == 0;
                if (is_addr) {
                    emit_indent(em); quds_buf_append(em->out, "const ");
                    emit_c_type(em, st->as.for_in.iterable->type);
                    quds_buf_appendf(em->out, " *__q_iter_%u = &(", id);
                    emit_expr(em, st->as.for_in.iterable);
                    quds_buf_append(em->out, ");\n");
                } else {
                    emit_indent(em); emit_c_type(em, st->as.for_in.iterable->type);
                    quds_buf_appendf(em->out, " __q_iter_%u = ", id);
                    emit_expr(em, st->as.for_in.iterable);
                    quds_buf_append(em->out, ";\n");
                }
                emit_indent(em);
                quds_buf_appendf(em->out, "for (int64_t __qi_%u = 0; __qi_%u < INT64_C(%" PRId64 "); __qi_%u++) {\n",
                                 id, id, st->as.for_in.iterable->type.array_len, id);
                em->indent++; push_emit_scope(em, true);
                emit_indent(em); emit_c_type(em, st->as.for_in.elem_type);
                quds_buf_appendf(em->out, " quds_v_%.*s_%u = __q_iter_%u%sdata[__qi_%u];\n",
                                 (int)st->as.for_in.var_name.len, st->as.for_in.var_name.data, st->as.for_in.sym_id,
                                 id, is_addr ? "->" : ".", id);
                emit_indent(em); quds_buf_appendf(em->out, "(void)quds_v_%.*s_%u;\n", (int)st->as.for_in.var_name.len, st->as.for_in.var_name.data, st->as.for_in.sym_id);
                emit_block(em, &st->as.for_in.body);
                pop_emit_scope(em, true); em->indent--;
                emit_indent(em); quds_buf_append(em->out, "}\n");
            } else if (st->as.for_in.iterable->type.kind == TY_SLICE) {
                emit_indent(em); emit_c_type(em, st->as.for_in.iterable->type);
                quds_buf_appendf(em->out, " __q_iter_%u = ", id);
                emit_expr(em, st->as.for_in.iterable);
                quds_buf_append(em->out, ";\n");
                emit_indent(em);
                quds_buf_appendf(em->out, "for (int64_t __qi_%u = 0; __qi_%u < __q_iter_%u.len; __qi_%u++) {\n",
                                 id, id, id, id);
                em->indent++; push_emit_scope(em, true);
                emit_indent(em); emit_c_type(em, st->as.for_in.elem_type);
                quds_buf_appendf(em->out, " quds_v_%.*s_%u = __q_iter_%u.data[__qi_%u];\n",
                                 (int)st->as.for_in.var_name.len, st->as.for_in.var_name.data,
                                 st->as.for_in.sym_id, id, id);
                emit_indent(em); quds_buf_appendf(em->out, "(void)quds_v_%.*s_%u;\n",
                                                  (int)st->as.for_in.var_name.len, st->as.for_in.var_name.data,
                                                  st->as.for_in.sym_id);
                emit_block(em, &st->as.for_in.body);
                pop_emit_scope(em, true); em->indent--;
                emit_indent(em); quds_buf_append(em->out, "}\n");
            } else {
                emit_indent(em); emit_c_type(em, st->as.for_in.iterable->type); quds_buf_appendf(em->out, " __q_iter_%u = ", id); emit_expr(em, st->as.for_in.iterable); quds_buf_append(em->out, ";\n");
                emit_indent(em); quds_buf_appendf(em->out, "for (int64_t __qi_%u = 0; __qi_%u < __q_iter_%u.ptr->len; __qi_%u++) {\n", id, id, id, id);
                em->indent++; push_emit_scope(em, true);
                emit_indent(em); emit_c_type(em, st->as.for_in.elem_type);
                quds_buf_appendf(em->out, " quds_v_%.*s_%u = __q_iter_%u.ptr->data[__qi_%u];\n",
                                 (int)st->as.for_in.var_name.len, st->as.for_in.var_name.data, st->as.for_in.sym_id, id, id);
                emit_indent(em); quds_buf_appendf(em->out, "(void)quds_v_%.*s_%u;\n", (int)st->as.for_in.var_name.len, st->as.for_in.var_name.data, st->as.for_in.sym_id);
                emit_block(em, &st->as.for_in.body);
                pop_emit_scope(em, true); em->indent--;
                emit_indent(em); quds_buf_append(em->out, "}\n");
            }
            pop_emit_scope(em, true);
            em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_WHEN: {
            if (st->as.when_stmt.resolved_branch == 1) {
                emit_block(em, &st->as.when_stmt.then_body);
            } else if (st->as.when_stmt.resolved_branch == 2 && st->as.when_stmt.has_else) {
                emit_block(em, &st->as.when_stmt.else_body);
            }
            break;
        }
        case STMT_REPEAT: {
            uint32_t id = ++em->tmp_counter;
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            emit_indent(em); quds_buf_appendf(em->out, "const int64_t __qn_%u = (int64_t)(", id); emit_expr(em, st->as.repeat_stmt.count); quds_buf_append(em->out, ");\n");
            emit_indent(em); quds_buf_appendf(em->out, "quds_check_repeat(__FILE__, %u, __qn_%u);\n", st->as.repeat_stmt.count->span.line, id);
            emit_indent(em); quds_buf_appendf(em->out, "for (int64_t __qr_%u = 0; __qr_%u < __qn_%u; __qr_%u++) {\n", id, id, id, id);
            em->indent++; push_emit_scope(em, true); emit_block(em, &st->as.repeat_stmt.body); pop_emit_scope(em, true); em->indent--;
            emit_indent(em); quds_buf_append(em->out, "}\n");
            em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_DEFER: scope_add_defer(em, &st->as.defer_stmt.body); break;
        case STMT_UNSAFE:
            if (em->cur_func && em->cur_func->is_naked) {
                emit_block(em, &st->as.unsafe_stmt.body);
            } else {
                emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
                push_emit_scope(em, false); emit_block(em, &st->as.unsafe_stmt.body); pop_emit_scope(em, true);
                em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            }
            break;
        case STMT_ASM: {
            bool is_naked = (em->cur_func && em->cur_func->is_naked);
            for (size_t i = 0; i < st->as.asm_stmt.input_count; i++) {
                hoist_exprs(em, st->as.asm_stmt.inputs[i].expr);
            }
            emit_indent(em);
            quds_buf_append(em->out, "__asm__ volatile(");
            emit_escaped_c_str(em->out, st->as.asm_stmt.tmpl.data, st->as.asm_stmt.tmpl.len);
            if (is_naked && st->as.asm_stmt.output_count == 0 &&
                st->as.asm_stmt.input_count == 0 && st->as.asm_stmt.clobber_count == 0) {
                quds_buf_append(em->out, ");\n");
                break;
            }
            quds_buf_append(em->out, " : ");
            for (size_t i = 0; i < st->as.asm_stmt.output_count; i++) {
                if (i > 0) quds_buf_append(em->out, ", ");
                emit_escaped_c_str(em->out, st->as.asm_stmt.outputs[i].constraint.data,
                                   st->as.asm_stmt.outputs[i].constraint.len);
                quds_buf_append(em->out, " (");
                emit_expr(em, st->as.asm_stmt.outputs[i].expr);
                quds_buf_push_char(em->out, ')');
            }
            quds_buf_append(em->out, " : ");
            for (size_t i = 0; i < st->as.asm_stmt.input_count; i++) {
                if (i > 0) quds_buf_append(em->out, ", ");
                emit_escaped_c_str(em->out, st->as.asm_stmt.inputs[i].constraint.data,
                                   st->as.asm_stmt.inputs[i].constraint.len);
                quds_buf_append(em->out, " (");
                emit_expr(em, st->as.asm_stmt.inputs[i].expr);
                quds_buf_push_char(em->out, ')');
            }
            quds_buf_append(em->out, " : ");
            bool has_memory_clobber = false;
            for (size_t i = 0; i < st->as.asm_stmt.clobber_count; i++) {
                if (i > 0) quds_buf_append(em->out, ", ");
                if (quds_sv_eq_cstr(st->as.asm_stmt.clobbers[i], "memory")) has_memory_clobber = true;
                emit_escaped_c_str(em->out, st->as.asm_stmt.clobbers[i].data,
                                   st->as.asm_stmt.clobbers[i].len);
            }
            if (!has_memory_clobber) {
                if (st->as.asm_stmt.clobber_count > 0) quds_buf_append(em->out, ", ");
                quds_buf_append(em->out, "\"memory\"");
            }
            quds_buf_append(em->out, ");\n");
            break;
        }
        case STMT_USING_ARENA: {
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            EmitScope *sc = push_emit_scope(em, false);
            snprintf(sc->arena_c_name, sizeof(sc->arena_c_name), "quds_v_%.*s_%u",
                     (int)st->as.using_arena.var_name.len, st->as.using_arena.var_name.data, st->as.using_arena.sym_id);
            sc->has_arena = true;
            emit_indent(em); quds_buf_appendf(em->out, "QudsRtArena %s = quds_rt_arena_new(16384);\n", sc->arena_c_name);
            emit_indent(em); quds_buf_appendf(em->out, "(void)%s;\n", sc->arena_c_name);
            emit_block(em, &st->as.using_arena.body);
            pop_emit_scope(em, true); em->indent--;
            emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_TASK_GROUP: {
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            push_emit_scope(em, false);
            char gname[128];
            snprintf(gname, sizeof(gname), "quds_v_%.*s_%u",
                     (int)st->as.task_group.var_name.len, st->as.task_group.var_name.data, st->as.task_group.sym_id);
            emit_indent(em); quds_buf_appendf(em->out, "QudsTaskGroup %s = quds_task_group_new();\n", gname);
            emit_indent(em); quds_buf_appendf(em->out, "(void)%s;\n", gname);
            scope_track_var(em, gname, st->as.task_group.sym_id, quds_type_primitive(TY_TASK_GROUP));
            emit_block(em, &st->as.task_group.body);
            pop_emit_scope(em, true); em->indent--;
            emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_TRY_CATCH: {
            uint32_t tc_id = ++em->tmp_counter;
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            emit_indent(em); emit_c_type(em, st->as.try_catch.err_type); quds_buf_appendf(em->out, " __q_tc_err_%u;\n", tc_id);
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            EmitScope *sc = push_emit_scope(em, false);
            sc->is_try_catch = true; sc->try_catch_id = tc_id; sc->try_catch_err_type = st->as.try_catch.err_type;
            emit_block(em, &st->as.try_catch.try_body);
            pop_emit_scope(em, true);
            emit_indent(em); quds_buf_appendf(em->out, "goto __quds_try_done_%u;\n", tc_id);
            em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            emit_indent(em); quds_buf_appendf(em->out, "__quds_catch_%u:\n", tc_id);
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            push_emit_scope(em, false);
            char ename[128];
            snprintf(ename, sizeof(ename), "quds_v_%.*s_%u", (int)st->as.try_catch.err_name.len, st->as.try_catch.err_name.data, st->as.try_catch.err_sym_id);
            emit_indent(em); emit_c_type(em, st->as.try_catch.err_type); quds_buf_appendf(em->out, " %s = __q_tc_err_%u;\n", ename, tc_id);
            emit_indent(em); quds_buf_appendf(em->out, "(void)%s;\n", ename);
            scope_track_var(em, ename, st->as.try_catch.err_sym_id, st->as.try_catch.err_type);
            emit_block(em, &st->as.try_catch.catch_body);
            pop_emit_scope(em, true); em->indent--;
            emit_indent(em); quds_buf_append(em->out, "}\n");
            emit_indent(em); quds_buf_appendf(em->out, "__quds_try_done_%u: ;\n", tc_id);
            em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_RETURN: {
            if (em->in_async_sm) {
                if (st->as.ret.value) {
                    hoist_exprs(em, st->as.ret.value);
                    emit_indent(em);
                    quds_buf_append(em->out, "if (__out) *(");
                    emit_c_type(em, em->cur_func->resolved_return_type);
                    quds_buf_append(em->out, " *)__out = ");
                    emit_expr_owned(em, st->as.ret.value, em->cur_func->resolved_return_type);
                    quds_buf_append(em->out, ";\n");
                }
                emit_indent(em);
                quds_buf_append(em->out, "sm->base.state = -1;\n");
                emit_indent(em);
                quds_buf_append(em->out, "return QUDS_POLL_READY;\n");
                break;
            }
            if (st->as.ret.value) {
                hoist_exprs(em, st->as.ret.value);
                uint32_t tid = ++em->tmp_counter;
                uint32_t skip_id = 0;
                if (st->as.ret.value->kind == EXPR_IDENT && !st->as.ret.value->as.ident.is_mut_param &&
                    !st->as.ret.value->as.ident.is_field_of_self && !st->as.ret.value->as.ident.is_class_field_of_self &&
                    quds_type_needs_drop(st->as.ret.value->type)) {
                    uint32_t cand = st->as.ret.value->as.ident.sym_id;
                    for (size_t si = 0; si < em->scope_count && skip_id == 0; si++) {
                        const EmitScope *sc = &em->scopes[si];
                        for (size_t vi = 0; vi < sc->var_count; vi++) {
                            if (sc->vars[vi].sym_id == cand && !sc->vars[vi].moved_out) {
                                skip_id = cand;
                                break;
                            }
                        }
                    }
                }
                emit_indent(em);
                emit_c_type(em, em->cur_func->resolved_return_type);
                quds_buf_appendf(em->out, " __q_ret_%u = ", tid);
                if (skip_id != 0) emit_expr_as(em, st->as.ret.value, em->cur_func->resolved_return_type);
                else emit_expr_owned(em, st->as.ret.value, em->cur_func->resolved_return_type);
                quds_buf_append(em->out, ";\n");
                emit_cleanup_to_depth(em, 0, skip_id);
                emit_prof_exit(em);
                emit_indent(em);
                quds_buf_appendf(em->out, "return __q_ret_%u;\n", tid);
            } else {
                emit_cleanup_to_depth(em, 0, 0);
                emit_prof_exit(em);
                emit_indent(em);
                quds_buf_append(em->out, "return;\n");
            }
            break;
        }
        case STMT_BREAK:
        case STMT_CONTINUE: {
            size_t loop_idx = em->scope_count;
            while (loop_idx > 0 && !em->scopes[loop_idx - 1].is_loop) loop_idx--;
            emit_cleanup_to_depth(em, loop_idx > 0 ? loop_idx - 1 : 0, 0);
            emit_indent(em);
            quds_buf_append(em->out, st->kind == STMT_BREAK ? "break;\n" : "continue;\n");
            break;
        }
        case STMT_PRINT: {
            hoist_exprs(em, st->as.print_stmt.value);
            QudsType vt = st->as.print_stmt.value->type;
            uint32_t tid = ++em->tmp_counter;
            bool temp_drop = quds_type_needs_drop(vt) && st->as.print_stmt.value->kind != EXPR_IDENT &&
                             !(st->as.print_stmt.value->kind == EXPR_FIELD && !st->as.print_stmt.value->as.field.resolved_prop_getter) &&
                             !(st->as.print_stmt.value->kind == EXPR_INDEX && !st->as.print_stmt.value->as.index_expr.resolved_op_fn);
            emit_indent(em); quds_buf_append(em->out, "{\n"); em->indent++;
            emit_indent(em); emit_c_type(em, vt); quds_buf_appendf(em->out, " __q_p_%u = ", tid);
            emit_expr(em, st->as.print_stmt.value); quds_buf_append(em->out, ";\n");
            char pname[64]; snprintf(pname, sizeof(pname), "__q_p_%u", tid);
            emit_indent(em); emit_write_call(em->out, vt, pname); quds_buf_append(em->out, ";\n");
            emit_indent(em); quds_buf_append(em->out, "quds_write_ch('\\n');\n");
            if (temp_drop) { emit_indent(em); emit_drop_call(em->out, vt, pname); quds_buf_append(em->out, ";\n"); }
            em->indent--; emit_indent(em); quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_PANIC:
            hoist_exprs(em, st->as.panic_stmt.value);
            emit_indent(em); quds_buf_appendf(em->out, "quds_panic(__FILE__, %u, ", st->span.line);
            emit_expr(em, st->as.panic_stmt.value); quds_buf_append(em->out, ");\n");
            break;
        case STMT_EXPR: {
            hoist_exprs(em, st->as.expr_stmt.expr);
            QudsType et = st->as.expr_stmt.expr->type;
            if (quds_type_needs_drop(et) && st->as.expr_stmt.expr->kind != EXPR_IDENT) {
                uint32_t tid = ++em->tmp_counter;
                emit_indent(em); emit_c_type(em, et); quds_buf_appendf(em->out, " __q_tmp_%u = ", tid);
                emit_expr(em, st->as.expr_stmt.expr); quds_buf_append(em->out, ";\n");
                char tname[64]; snprintf(tname, sizeof(tname), "__q_tmp_%u", tid);
                emit_indent(em); emit_drop_call(em->out, et, tname); quds_buf_append(em->out, ";\n");
            } else if (et.kind != TY_VOID) {
                emit_indent(em); quds_buf_append(em->out, "(void)("); emit_expr(em, st->as.expr_stmt.expr); quds_buf_append(em->out, ");\n");
            } else {
                emit_indent(em); emit_expr(em, st->as.expr_stmt.expr); quds_buf_append(em->out, ";\n");
            }
            break;
        }
    }
}

static void emit_block(Emitter *em, const QudsBlock *block) {
    for (size_t i = 0; i < block->count; i++) emit_stmt(em, block->stmts[i]);
}

/* =========================================================================
 * Type Definitions Emission (Arrays, Containers, Classes, Interfaces, Sealed, Closures)
 * ========================================================================= */
static bool array_leaf_needs_user_defs(QudsType t) {
    while (t.kind == TY_ARRAY && t.elem) t = *t.elem;
    return t.kind == TY_VALUE_CLASS || t.kind == TY_SEALED || t.kind == TY_OPTIONAL ||
           t.kind == TY_RESULT || t.kind == TY_INTERFACE || t.kind == TY_FUNC;
}

static void emit_mono_array_struct(QudsBuf *out, QudsType arr_t) {
    QudsBuf m, et; quds_buf_init(&m); quds_buf_init(&et);
    quds_type_mangle(arr_t, &m); format_c_type(*arr_t.elem, &et);
    quds_buf_appendf(out, "typedef struct quds_%s { %s data[%" PRId64 "]; } quds_%s;\n",
                     m.data, et.data, arr_t.array_len, m.data);
    quds_buf_free(&m); quds_buf_free(&et);
}

static void emit_mono_array_fwd(QudsBuf *out, QudsType arr_t) {
    QudsBuf m, et; quds_buf_init(&m); quds_buf_init(&et);
    quds_type_mangle(arr_t, &m); format_c_type(*arr_t.elem, &et);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_arr_rep_%s(%s v);\n", m.data, m.data, et.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s v);\n", m.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s v);\n", m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_eq_%s(quds_%s a, quds_%s b);\n", m.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v);\n", m.data, m.data);
    quds_buf_free(&m); quds_buf_free(&et);
}

static void emit_mono_array_helpers(QudsBuf *out, QudsType arr_t) {
    QudsBuf m, et; quds_buf_init(&m); quds_buf_init(&et);
    quds_type_mangle(arr_t, &m); format_c_type(*arr_t.elem, &et);
    int64_t n = arr_t.array_len;

    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_arr_rep_%s(%s v) {\n"
                          "    quds_%s a;\n"
                          "    for (int64_t i = 0; i < INT64_C(%" PRId64 "); i++) a.data[i] = ",
                     m.data, m.data, et.data, m.data, n);
    emit_retain_expr(out, *arr_t.elem, "v");
    quds_buf_append(out, ";\n    return a;\n}\n");

    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s v) {\n", m.data, m.data, m.data);
    if (quds_type_needs_drop(*arr_t.elem)) {
        quds_buf_appendf(out, "    for (int64_t i = 0; i < INT64_C(%" PRId64 "); i++) v.data[i] = ", n);
        emit_retain_expr(out, *arr_t.elem, "v.data[i]");
        quds_buf_append(out, ";\n");
    }
    quds_buf_append(out, "    return v;\n}\n");

    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s v) {\n", m.data, m.data);
    if (quds_type_needs_drop(*arr_t.elem)) {
        quds_buf_appendf(out, "    for (int64_t i = 0; i < INT64_C(%" PRId64 "); i++) ", n);
        emit_drop_call(out, *arr_t.elem, "v.data[i]");
        quds_buf_append(out, ";\n");
    } else {
        quds_buf_append(out, "    (void)v;\n");
    }
    quds_buf_append(out, "}\n");

    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_eq_%s(quds_%s a, quds_%s b) {\n"
                          "    for (int64_t i = 0; i < INT64_C(%" PRId64 "); i++) if (!(",
                     m.data, m.data, m.data, n);
    emit_eq_expr(out, *arr_t.elem, "a.data[i]", "b.data[i]");
    quds_buf_append(out, ")) return false;\n    return true;\n}\n");

    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v) {\n"
                          "    (void)v;\n"
                          "    quds_write_ch('[');\n"
                          "    for (int64_t i = 0; i < INT64_C(%" PRId64 "); i++) {\n"
                          "        if (i > 0) quds_write_cstr(\", \");\n"
                          "        ",
                     m.data, m.data, n);
    emit_write_call(out, *arr_t.elem, "v.data[i]");
    quds_buf_append(out, ";\n    }\n    quds_write_ch(']');\n}\n\n");

    quds_buf_free(&m); quds_buf_free(&et);
}

static void emit_mono_slice_struct(QudsBuf *out, QudsType slice_t) {
    QudsBuf m, et; quds_buf_init(&m); quds_buf_init(&et);
    quds_type_mangle(slice_t, &m); format_c_type(*slice_t.elem, &et);
    quds_buf_appendf(out, "typedef struct quds_%s { const %s *data; int64_t len; } quds_%s;\n",
                     m.data, et.data, m.data);
    quds_buf_free(&m); quds_buf_free(&et);
}

static void emit_mono_slice_fwd(QudsBuf *out, QudsType slice_t) {
    QudsBuf m, et; quds_buf_init(&m); quds_buf_init(&et);
    quds_type_mangle(slice_t, &m); format_c_type(*slice_t.elem, &et);
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_slice_at_%s(const char *file, uint32_t line, quds_%s s, int64_t idx);\n",
                     et.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_slice_sub_%s(quds_%s s, int64_t start, int64_t end);\n",
                     m.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_eq_%s(quds_%s a, quds_%s b);\n",
                     m.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v);\n",
                     m.data, m.data);
    quds_buf_free(&m); quds_buf_free(&et);
}

static void emit_mono_slice_helpers(QudsBuf *out, QudsType slice_t) {
    QudsBuf m, et; quds_buf_init(&m); quds_buf_init(&et);
    quds_type_mangle(slice_t, &m); format_c_type(*slice_t.elem, &et);

    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_slice_at_%s(const char *file, uint32_t line, quds_%s s, int64_t idx) {\n"
                          "    return s.data[quds_arr_idx(file, line, idx, s.len)];\n}\n",
                     et.data, m.data, m.data);

    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_slice_sub_%s(quds_%s s, int64_t start, int64_t end) {\n"
                          "    if (start < 0) start = 0;\n"
                          "    if (start > s.len) start = s.len;\n"
                          "    if (end < start) end = start;\n"
                          "    if (end > s.len) end = s.len;\n"
                          "    quds_%s out = { s.data ? s.data + start : NULL, end - start };\n"
                          "    return out;\n}\n",
                     m.data, m.data, m.data, m.data);

    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_eq_%s(quds_%s a, quds_%s b) {\n"
                          "    if (a.len != b.len) return false;\n"
                          "    for (int64_t i = 0; i < a.len; i++) if (!(",
                     m.data, m.data, m.data);
    emit_eq_expr(out, *slice_t.elem, "a.data[i]", "b.data[i]");
    quds_buf_append(out, ")) return false;\n    return true;\n}\n");

    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v) {\n"
                          "    quds_write_ch('[');\n"
                          "    for (int64_t i = 0; i < v.len; i++) {\n"
                          "        if (i > 0) quds_write_cstr(\", \");\n"
                          "        ",
                     m.data, m.data);
    emit_write_call(out, *slice_t.elem, "v.data[i]");
    quds_buf_append(out, ";\n    }\n    quds_write_ch(']');\n}\n\n");

    quds_buf_free(&m); quds_buf_free(&et);
}

static bool has_mono_opt(const QudsProgram *prog, QudsType elem) {
    if (!prog) return false;
    for (size_t i = 0; i < prog->mono_opt_count; i++) {
        if (prog->mono_optionals[i].elem && quds_type_eq(*prog->mono_optionals[i].elem, elem)) return true;
    }
    return false;
}

static bool has_mono_list(const QudsProgram *prog, QudsType elem) {
    if (!prog) return false;
    for (size_t i = 0; i < prog->mono_list_count; i++) {
        if (prog->mono_lists[i].elem && quds_type_eq(*prog->mono_lists[i].elem, elem)) return true;
    }
    return false;
}

static void emit_mono_optional_def(QudsBuf *out, QudsType opt_t) {
    QudsBuf m, et; quds_buf_init(&m); quds_buf_init(&et);
    quds_type_mangle(opt_t, &m); format_c_type(*opt_t.elem, &et);

    quds_buf_appendf(out, "typedef struct quds_%s {\n    bool has_value;\n    %s value;\n} quds_%s;\n", m.data, et.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s v) {\n", m.data, m.data, m.data);
    if (quds_type_needs_drop(*opt_t.elem)) {
        quds_buf_append(out, "    if (v.has_value) v.value = "); emit_retain_expr(out, *opt_t.elem, "v.value"); quds_buf_append(out, ";\n");
    }
    quds_buf_append(out, "    return v;\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s v) {\n", m.data, m.data);
    if (quds_type_needs_drop(*opt_t.elem)) {
        quds_buf_append(out, "    if (v.has_value) "); emit_drop_call(out, *opt_t.elem, "v.value"); quds_buf_append(out, ";\n");
    } else quds_buf_append(out, "    (void)v;\n");
    quds_buf_append(out, "}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_unwrap_or_%s(quds_%s v, %s fb) { if (v.has_value) return ", et.data, m.data, m.data, et.data);
    emit_retain_expr(out, *opt_t.elem, "v.value");
    quds_buf_append(out, "; return ");
    emit_retain_expr(out, *opt_t.elem, "fb");
    quds_buf_append(out, "; }\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_unwrap_%s(const char *file, uint32_t line, quds_%s v) {\n"
                          "    if (!v.has_value) quds_panic(file, line, quds_str_lit(\"called unwrap() on missing Optional\", 35));\n"
                          "    return ", et.data, m.data, m.data);
    emit_retain_expr(out, *opt_t.elem, "v.value");
    quds_buf_append(out, ";\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_expect_%s(const char *file, uint32_t line, quds_%s v, QudsString msg) {\n"
                          "    if (!v.has_value) quds_panic(file, line, msg);\n"
                          "    return ", et.data, m.data, m.data);
    emit_retain_expr(out, *opt_t.elem, "v.value");
    quds_buf_append(out, ";\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_eq_%s(quds_%s a, quds_%s b) {\n    if (a.has_value != b.has_value) return false;\n    if (!a.has_value) return true;\n    return ", m.data, m.data, m.data);
    emit_eq_expr(out, *opt_t.elem, "a.value", "b.value"); quds_buf_append(out, ";\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v) {\n    if (!v.has_value) { quds_write_cstr(\"missing\"); return; }\n    ", m.data, m.data);
    emit_write_call(out, *opt_t.elem, "v.value"); quds_buf_append(out, ";\n}\n");
    if (opt_t.elem->kind == TY_CLASS) {
        quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_upgrade_%s(QudsWeakRef w) {\n"
                              "    %s p = (%s)quds_weak_upgrade(w);\n"
                              "    return (quds_%s){ .has_value = (p != NULL), .value = p };\n}\n",
                         m.data, m.data, et.data, et.data, m.data);
    }
    if (opt_t.elem->kind == TY_I64) {
        quds_buf_append(out, "static inline QUDS_UNUSED quds_opt_i64 quds_str_to_opt_i64(QudsString s) {\n"
                             "    int64_t v = 0; bool ok = quds_str_parse_i64(s, &v);\n"
                             "    return (quds_opt_i64){ .has_value = ok, .value = v };\n}\n"
                             "#ifndef QUDS_FREESTANDING\n"
                             "static inline QUDS_UNUSED quds_opt_i64 quds_chan_recv_opt(QudsChannel ch) {\n"
                             "    int64_t v = 0; bool ok = quds_chan_recv(ch, &v);\n"
                             "    return (quds_opt_i64){ .has_value = ok, .value = v };\n}\n"
                             "#endif\n");
    }
    if (opt_t.elem->kind == TY_F64) {
        quds_buf_append(out, "static inline QUDS_UNUSED quds_opt_f64 quds_str_to_opt_f64(QudsString s) {\n"
                             "    double v = 0.0; bool ok = quds_str_parse_f64(s, &v);\n"
                             "    return (quds_opt_f64){ .has_value = ok, .value = v };\n}\n");
    }
    quds_buf_push_char(out, '\n');
    quds_buf_free(&m); quds_buf_free(&et);
}

static void emit_mono_result_def(QudsBuf *out, QudsType res_t) {
    QudsBuf m, ok_t, err_t; quds_buf_init(&m); quds_buf_init(&ok_t); quds_buf_init(&err_t);
    quds_type_mangle(res_t, &m); format_c_type(*res_t.ok, &ok_t); format_c_type(*res_t.err, &err_t);
    quds_buf_appendf(out, "typedef struct quds_%s {\n    bool is_ok;\n    union { %s ok; %s err; } u;\n} quds_%s;\n", m.data, ok_t.data, err_t.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s v) {\n", m.data, m.data, m.data);
    if (quds_type_needs_drop(*res_t.ok)) { quds_buf_append(out, "    if (v.is_ok) v.u.ok = "); emit_retain_expr(out, *res_t.ok, "v.u.ok"); quds_buf_append(out, ";\n"); }
    if (quds_type_needs_drop(*res_t.err)) { quds_buf_append(out, "    if (!v.is_ok) v.u.err = "); emit_retain_expr(out, *res_t.err, "v.u.err"); quds_buf_append(out, ";\n"); }
    quds_buf_append(out, "    return v;\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s v) {\n", m.data, m.data);
    if (quds_type_needs_drop(*res_t.ok)) { quds_buf_append(out, "    if (v.is_ok) "); emit_drop_call(out, *res_t.ok, "v.u.ok"); quds_buf_append(out, ";\n"); }
    if (quds_type_needs_drop(*res_t.err)) { quds_buf_append(out, "    if (!v.is_ok) "); emit_drop_call(out, *res_t.err, "v.u.err"); quds_buf_append(out, ";\n"); }
    if (!quds_type_needs_drop(*res_t.ok) && !quds_type_needs_drop(*res_t.err)) quds_buf_append(out, "    (void)v;\n");
    quds_buf_append(out, "}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_unwrap_or_%s(quds_%s v, %s fb) {\n    if (!v.is_ok) return ", ok_t.data, m.data, m.data, ok_t.data);
    emit_retain_expr(out, *res_t.ok, "fb");
    quds_buf_append(out, ";\n    return ");
    emit_retain_expr(out, *res_t.ok, "v.u.ok");
    quds_buf_append(out, ";\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_unwrap_%s(const char *file, uint32_t line, quds_%s v) {\n"
                          "    if (!v.is_ok) quds_panic(file, line, quds_str_lit(\"called unwrap() on Error Result\", 31));\n"
                          "    return ", ok_t.data, m.data, m.data);
    emit_retain_expr(out, *res_t.ok, "v.u.ok");
    quds_buf_append(out, ";\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_expect_%s(const char *file, uint32_t line, quds_%s v, QudsString msg) {\n"
                          "    if (!v.is_ok) quds_panic(file, line, msg);\n"
                          "    return ", ok_t.data, m.data, m.data);
    emit_retain_expr(out, *res_t.ok, "v.u.ok");
    quds_buf_append(out, ";\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_unwrap_err_%s(const char *file, uint32_t line, quds_%s v) {\n"
                          "    if (v.is_ok) quds_panic(file, line, quds_str_lit(\"called unwrapErr() on Ok Result\", 31));\n"
                          "    return ", err_t.data, m.data, m.data);
    emit_retain_expr(out, *res_t.err, "v.u.err");
    quds_buf_append(out, ";\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_eq_%s(quds_%s a, quds_%s b) {\n    if (a.is_ok != b.is_ok) return false;\n    if (a.is_ok) return ", m.data, m.data, m.data);
    emit_eq_expr(out, *res_t.ok, "a.u.ok", "b.u.ok"); quds_buf_append(out, ";\n    return ");
    emit_eq_expr(out, *res_t.err, "a.u.err", "b.u.err"); quds_buf_append(out, ";\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v) {\n    if (v.is_ok) { quds_write_cstr(\"Ok(\"); ", m.data, m.data);
    emit_write_call(out, *res_t.ok, "v.u.ok"); quds_buf_append(out, "; quds_write_ch(')'); }\n    else { quds_write_cstr(\"Error(\"); ");
    emit_write_call(out, *res_t.err, "v.u.err"); quds_buf_append(out, "; quds_write_ch(')'); }\n}\n");
    if (res_t.ok->kind == TY_STRING && res_t.err->kind == TY_STRING) {
        quds_buf_append(out, "#ifndef QUDS_FREESTANDING\n"
                             "static inline QUDS_UNUSED quds_res_str_err_str quds_fs_read_res(QudsString path) {\n"
                             "    bool ok = false; QudsString data = quds_fs_read_file(path, &ok);\n"
                             "    if (ok) return (quds_res_str_err_str){ .is_ok = true, .u.ok = data };\n"
                             "    return (quds_res_str_err_str){ .is_ok = false, .u.err = quds_str_lit(\"failed to read file\", 19) };\n}\n"
                             "#endif\n");
    }
    if (res_t.ok->kind == TY_BOOL && res_t.err->kind == TY_STRING) {
        quds_buf_append(out, "#ifndef QUDS_FREESTANDING\n"
                             "static inline QUDS_UNUSED quds_res_bool_err_str quds_fs_write_res(QudsString path, QudsString content) {\n"
                             "    if (quds_fs_write_file(path, content)) return (quds_res_bool_err_str){ .is_ok = true, .u.ok = true };\n"
                             "    return (quds_res_bool_err_str){ .is_ok = false, .u.err = quds_str_lit(\"failed to write file\", 20) };\n}\n"
                             "#endif\n");
    }
    quds_buf_push_char(out, '\n');
    quds_buf_free(&m); quds_buf_free(&ok_t); quds_buf_free(&err_t);
}

static void emit_mono_list_def(QudsBuf *out, const QudsProgram *prog, QudsType list_t) {
    QudsBuf m, et; quds_buf_init(&m); quds_buf_init(&et);
    quds_type_mangle(list_t, &m); format_c_type(*list_t.elem, &et);
    quds_buf_appendf(out, "struct quds_data_%s { uint32_t rc; int64_t len; int64_t cap; %s *data; };\n", m.data, et.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_new_%s(size_t count, %s const *items) {\n"
                          "    struct quds_data_%s *d = (struct quds_data_%s *)quds_rt_alloc(sizeof(struct quds_data_%s));\n"
                          "    d->rc = 1; d->len = (int64_t)count; d->cap = count > 4 ? (int64_t)count : 4;\n"
                          "    d->data = (%s *)quds_rt_alloc(sizeof(%s) * (size_t)d->cap);\n"
                          "    if (count > 0 && items) memcpy(d->data, items, sizeof(%s) * count);\n"
                          "    quds_%s out = { d }; return out;\n}\n",
                     m.data, m.data, et.data, m.data, m.data, m.data, et.data, et.data, et.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s v) { if (v.ptr) quds_rc_inc(&v.ptr->rc); return v; }\n", m.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s v) {\n    if (!v.ptr) return;\n    if (quds_rc_dec(&v.ptr->rc) == 0) {\n", m.data, m.data);
    if (quds_type_needs_drop(*list_t.elem)) {
        quds_buf_append(out, "        for (int64_t i = 0; i < v.ptr->len; i++) ");
        emit_drop_call(out, *list_t.elem, "v.ptr->data[i]");
        quds_buf_append(out, ";\n");
    }
    quds_buf_appendf(out, "        quds_rt_free(v.ptr->data, sizeof(%s) * (size_t)v.ptr->cap);\n"
                          "        quds_rt_free(v.ptr, sizeof(struct quds_data_%s));\n    }\n}\n", et.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_reserve_%s(quds_%s v, int64_t min_cap) {\n"
                          "    if (!v.ptr || min_cap <= v.ptr->cap) return;\n"
                          "    int64_t oc = v.ptr->cap; int64_t nc = oc ? oc : 4;\n"
                          "    while (nc < min_cap) nc *= 2;\n"
                          "    v.ptr->data = (%s *)quds_rt_realloc(v.ptr->data, sizeof(%s) * (size_t)oc, sizeof(%s) * (size_t)nc);\n"
                          "    v.ptr->cap = nc;\n}\n", m.data, m.data, et.data, et.data, et.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_resize_%s(quds_%s v, int64_t new_len, %s fill) {\n"
                          "    if (!v.ptr || new_len < 0) return;\n"
                          "    if (new_len < v.ptr->len) {\n", m.data, m.data, et.data);
    if (quds_type_needs_drop(*list_t.elem)) {
        quds_buf_append(out, "        for (int64_t i = new_len; i < v.ptr->len; i++) ");
        emit_drop_call(out, *list_t.elem, "v.ptr->data[i]");
        quds_buf_append(out, ";\n");
    }
    quds_buf_appendf(out, "        v.ptr->len = new_len; return;\n    }\n"
                          "    if (new_len > v.ptr->cap) quds_reserve_%s(v, new_len);\n"
                          "    for (int64_t i = v.ptr->len; i < new_len; i++) v.ptr->data[i] = ", m.data);
    emit_retain_expr(out, *list_t.elem, "fill");
    quds_buf_append(out, ";\n    v.ptr->len = new_len;\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_add_%s(quds_%s v, %s item) {\n"
                          "    if (v.ptr->len >= v.ptr->cap) { int64_t oc = v.ptr->cap; int64_t nc = oc ? oc * 2 : 4;\n"
                          "        v.ptr->data = (%s *)quds_rt_realloc(v.ptr->data, sizeof(%s) * (size_t)oc, sizeof(%s) * (size_t)nc); v.ptr->cap = nc; }\n"
                          "    v.ptr->data[v.ptr->len++] = item;\n}\n", m.data, m.data, et.data, et.data, et.data, et.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_insert_%s(const char *file, uint32_t line, quds_%s v, int64_t idx, %s item) {\n"
                          "    if (idx < 0 || idx > v.ptr->len) quds_panic(file, line, quds_str_lit(\"List.insert index out of bounds\", 31));\n"
                          "    if (v.ptr->len >= v.ptr->cap) { int64_t oc = v.ptr->cap; int64_t nc = oc ? oc * 2 : 4;\n"
                          "        v.ptr->data = (%s *)quds_rt_realloc(v.ptr->data, sizeof(%s) * (size_t)oc, sizeof(%s) * (size_t)nc); v.ptr->cap = nc; }\n"
                          "    if (idx < v.ptr->len) memmove(&v.ptr->data[idx + 1], &v.ptr->data[idx], sizeof(%s) * (size_t)(v.ptr->len - idx));\n"
                          "    v.ptr->data[idx] = item; v.ptr->len++;\n}\n", m.data, m.data, et.data, et.data, et.data, et.data, et.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_remove_at_%s(const char *file, uint32_t line, quds_%s v, int64_t idx) {\n"
                          "    quds_check_bounds(file, line, idx, v.ptr->len);\n"
                          "    %s out = v.ptr->data[idx];\n"
                          "    if (idx + 1 < v.ptr->len) memmove(&v.ptr->data[idx], &v.ptr->data[idx + 1], sizeof(%s) * (size_t)(v.ptr->len - idx - 1));\n"
                          "    v.ptr->len--; return out;\n}\n", et.data, m.data, m.data, et.data, et.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_pop_%s(const char *file, uint32_t line, quds_%s v) {\n"
                          "    if (v.ptr->len <= 0) quds_panic(file, line, quds_str_lit(\"pop from empty List\", 19));\n"
                          "    return v.ptr->data[--v.ptr->len];\n}\n", et.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_clear_%s(quds_%s v) {\n    if (!v.ptr) return;\n", m.data, m.data);
    if (quds_type_needs_drop(*list_t.elem)) {
        quds_buf_append(out, "    for (int64_t i = 0; i < v.ptr->len; i++) ");
        emit_drop_call(out, *list_t.elem, "v.ptr->data[i]");
        quds_buf_append(out, ";\n");
    }
    quds_buf_append(out, "    v.ptr->len = 0;\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED int64_t quds_index_of_%s(quds_%s v, %s item) {\n"
                          "    if (!v.ptr) return -1;\n"
                          "    for (int64_t i = 0; i < v.ptr->len; i++) { bool eq = ", m.data, m.data, et.data);
    emit_eq_expr(out, *list_t.elem, "v.ptr->data[i]", "item");
    quds_buf_append(out, "; if (eq) return i; }\n    return -1;\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_contains_%s(quds_%s v, %s item) { return quds_index_of_%s(v, item) >= 0; }\n",
                     m.data, m.data, et.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_reverse_%s(quds_%s v) {\n"
                          "    if (!v.ptr || v.ptr->len < 2) return;\n"
                          "    int64_t i = 0, j = v.ptr->len - 1;\n"
                          "    while (i < j) { %s tmp = v.ptr->data[i]; v.ptr->data[i] = v.ptr->data[j]; v.ptr->data[j] = tmp; i++; j--; }\n}\n",
                     m.data, m.data, et.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_clone_%s(quds_%s v) {\n"
                          "    quds_%s out = quds_new_%s(0, NULL);\n"
                          "    if (!v.ptr || v.ptr->len <= 0) return out;\n"
                          "    quds_reserve_%s(out, v.ptr->len);\n"
                          "    for (int64_t i = 0; i < v.ptr->len; i++) out.ptr->data[i] = ",
                     m.data, m.data, m.data, m.data, m.data, m.data);
    emit_retain_expr(out, *list_t.elem, "v.ptr->data[i]");
    quds_buf_append(out, ";\n    out.ptr->len = v.ptr->len;\n    return out;\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_extend_%s(quds_%s v, quds_%s other) {\n"
                          "    if (!v.ptr || !other.ptr || other.ptr->len <= 0) return;\n"
                          "    int64_t n = other.ptr->len;\n"
                          "    quds_reserve_%s(v, v.ptr->len + n);\n"
                          "    for (int64_t i = 0; i < n; i++) v.ptr->data[v.ptr->len + i] = ",
                     m.data, m.data, m.data, m.data);
    emit_retain_expr(out, *list_t.elem, "other.ptr->data[i]");
    quds_buf_append(out, ";\n    v.ptr->len += n;\n}\n");
    if (has_mono_opt(prog, *list_t.elem)) {
        QudsType opt_elem; memset(&opt_elem, 0, sizeof(opt_elem)); opt_elem.kind = TY_OPTIONAL; opt_elem.elem = list_t.elem;
        QudsBuf om; quds_buf_init(&om); quds_type_mangle(opt_elem, &om);
        quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_first_%s(quds_%s v) {\n"
                              "    if (!v.ptr || v.ptr->len <= 0) return (quds_%s){ .has_value = false };\n"
                              "    return (quds_%s){ .has_value = true, .value = ", om.data, m.data, m.data, om.data, om.data);
        emit_retain_expr(out, *list_t.elem, "v.ptr->data[0]");
        quds_buf_append(out, " };\n}\n");
        quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_last_%s(quds_%s v) {\n"
                              "    if (!v.ptr || v.ptr->len <= 0) return (quds_%s){ .has_value = false };\n"
                              "    return (quds_%s){ .has_value = true, .value = ", om.data, m.data, m.data, om.data, om.data);
        emit_retain_expr(out, *list_t.elem, "v.ptr->data[v.ptr->len - 1]");
        quds_buf_append(out, " };\n}\n");
        quds_buf_free(&om);
    }
    if (quds_type_is_numeric(*list_t.elem) || list_t.elem->kind == TY_BOOL || list_t.elem->kind == TY_STRING) {
        const char *gt_c1 = (list_t.elem->kind == TY_STRING) ? "quds_str_cmp(a[c + 1], a[c]) > 0" : "(a[c + 1] > a[c])";
        const char *gt_cr = (list_t.elem->kind == TY_STRING) ? "quds_str_cmp(a[c], a[r]) > 0" : "(a[c] > a[r])";
        quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_sort_%s(quds_%s v) {\n"
                              "    if (!v.ptr || v.ptr->len < 2) return;\n"
                              "    %s *a = v.ptr->data; int64_t n = v.ptr->len;\n"
                              "    for (int64_t st = (n - 2) / 2; st >= 0; st--) {\n"
                              "        int64_t r = st;\n"
                              "        for (;;) { int64_t c = r * 2 + 1; if (c >= n) break;\n"
                              "            if (c + 1 < n && %s) c++;\n"
                              "            if (%s) { %s t = a[r]; a[r] = a[c]; a[c] = t; r = c; } else break; }\n"
                              "    }\n"
                              "    for (int64_t end = n - 1; end > 0; end--) {\n"
                              "        %s t = a[end]; a[end] = a[0]; a[0] = t; int64_t r = 0;\n"
                              "        for (;;) { int64_t c = r * 2 + 1; if (c >= end) break;\n"
                              "            if (c + 1 < end && %s) c++;\n"
                              "            if (%s) { %s t2 = a[r]; a[r] = a[c]; a[c] = t2; r = c; } else break; }\n"
                              "    }\n}\n",
                         m.data, m.data, et.data, gt_c1, gt_cr, et.data, et.data, gt_c1, gt_cr, et.data);
    }
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_sort_by_%s(quds_%s v, void *env, int64_t (*cmp)(void *, %s, %s)) {\n"
                          "    if (!v.ptr || v.ptr->len < 2) return;\n"
                          "    %s *a = v.ptr->data; int64_t n = v.ptr->len;\n"
                          "    for (int64_t st = (n - 2) / 2; st >= 0; st--) {\n"
                          "        int64_t r = st;\n"
                          "        for (;;) { int64_t c = r * 2 + 1; if (c >= n) break;\n"
                          "            if (c + 1 < n && cmp(env, a[c + 1], a[c]) > 0) c++;\n"
                          "            if (cmp(env, a[c], a[r]) > 0) { %s t = a[r]; a[r] = a[c]; a[c] = t; r = c; } else break; }\n"
                          "    }\n"
                          "    for (int64_t end = n - 1; end > 0; end--) {\n"
                          "        %s t = a[end]; a[end] = a[0]; a[0] = t; int64_t r = 0;\n"
                          "        for (;;) { int64_t c = r * 2 + 1; if (c >= end) break;\n"
                          "            if (c + 1 < end && cmp(env, a[c + 1], a[c]) > 0) c++;\n"
                          "            if (cmp(env, a[c], a[r]) > 0) { %s t2 = a[r]; a[r] = a[c]; a[c] = t2; r = c; } else break; }\n"
                          "    }\n}\n",
                     m.data, m.data, et.data, et.data, et.data, et.data, et.data, et.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s *quds_at_%s(const char *file, uint32_t line, quds_%s v, int64_t idx) {\n"
                          "    quds_check_bounds(file, line, idx, v.ptr->len); return &v.ptr->data[idx];\n}\n", et.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_eq_%s(quds_%s a, quds_%s b) {\n"
                          "    if (a.ptr == b.ptr) return true;\n"
                          "    if (a.ptr->len != b.ptr->len) return false;\n"
                          "    for (int64_t i = 0; i < a.ptr->len; i++) if (!(", m.data, m.data, m.data);
    emit_eq_expr(out, *list_t.elem, "a.ptr->data[i]", "b.ptr->data[i]");
    quds_buf_append(out, ")) return false;\n    return true;\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v) {\n"
                          "    quds_write_ch('[');\n"
                          "    for (int64_t i = 0; i < v.ptr->len; i++) {\n"
                          "        if (i > 0) quds_write_cstr(\", \");\n"
                          "        ", m.data, m.data);
    emit_write_call(out, *list_t.elem, "v.ptr->data[i]");
    quds_buf_append(out, ";\n    }\n    quds_write_ch(']');\n}\n");
    if (list_t.elem->kind == TY_STRING) {
        quds_buf_append(out, "static inline QUDS_UNUSED quds_list_str quds_str_split(QudsString s, QudsString sep) {\n"
                             "    quds_list_str out = quds_new_list_str(0, NULL);\n"
                             "    int64_t slen = quds_str_len(s), seplen = quds_str_len(sep);\n"
                             "    const char *sd = quds_str_data(&s), *pd = quds_str_data(&sep);\n"
                             "    if (seplen == 0) {\n"
                             "        int64_t i = 0;\n"
                             "        while (i < slen) {\n"
                             "            unsigned char c = (unsigned char)sd[i];\n"
                             "            int64_t step = 1;\n"
                             "            if ((c & 0xE0) == 0xC0) step = 2;\n"
                             "            else if ((c & 0xF0) == 0xE0) step = 3;\n"
                             "            else if ((c & 0xF8) == 0xF0) step = 4;\n"
                             "            if (i + step > slen) step = slen - i;\n"
                             "            quds_add_list_str(out, quds_str_from_utf8(sd + i, step));\n"
                             "            i += step;\n"
                             "        }\n"
                             "        return out;\n"
                             "    }\n"
                             "    int64_t pos = 0;\n"
                             "    while (pos <= slen) {\n"
                             "        int64_t found = -1;\n"
                             "        for (int64_t i = pos; i + seplen <= slen; i++) {\n"
                             "            if (memcmp(sd + i, pd, (size_t)seplen) == 0) { found = i; break; }\n"
                             "        }\n"
                             "        if (found < 0) {\n"
                             "            quds_add_list_str(out, quds_str_from_utf8(sd + pos, slen - pos));\n"
                             "            break;\n"
                             "        }\n"
                             "        quds_add_list_str(out, quds_str_from_utf8(sd + pos, found - pos));\n"
                             "        pos = found + seplen;\n"
                             "    }\n"
                             "    return out;\n}\n");
    }
    if (list_t.elem->kind == TY_U16) {
        quds_buf_append(out, "static inline QUDS_UNUSED quds_list_u16 quds_str_to_utf16_list(QudsString s) {\n"
                             "    int64_t need = quds_str_utf16_len(s) + 1;\n"
                             "    quds_list_u16 out = quds_new_list_u16(0, NULL);\n"
                             "    quds_resize_list_u16(out, need, 0);\n"
                             "    quds_str_encode_utf16(s, out.ptr->data, need);\n"
                             "    return out;\n"
                             "}\n");
    }
    quds_buf_push_char(out, '\n');
    quds_buf_free(&m); quds_buf_free(&et);
}

static void emit_mono_map_def(QudsBuf *out, const QudsProgram *prog, QudsType map_t) {
    QudsBuf m, kt, vt, om; quds_buf_init(&m); quds_buf_init(&kt); quds_buf_init(&vt); quds_buf_init(&om);
    quds_type_mangle(map_t, &m); format_c_type(*map_t.key, &kt); format_c_type(*map_t.val, &vt);
    QudsType opt_val; memset(&opt_val, 0, sizeof(opt_val)); opt_val.kind = TY_OPTIONAL; opt_val.elem = map_t.val;
    quds_type_mangle(opt_val, &om);

    quds_buf_appendf(out, "struct quds_data_%s { uint32_t rc; int64_t len; int64_t cap; uint8_t *states; %s *keys; %s *vals; };\n", m.data, kt.data, vt.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_set_%s(quds_%s v, %s key, %s val);\n", m.data, m.data, kt.data, vt.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_new_%s(size_t count, const %s *ks, const %s *vs) {\n"
                          "    struct quds_data_%s *d = (struct quds_data_%s *)quds_rt_alloc(sizeof(struct quds_data_%s));\n"
                          "    d->rc = 1; d->len = 0; int64_t cap = 8; while ((size_t)cap < count * 2) cap *= 2; d->cap = cap;\n"
                          "    d->states = (uint8_t *)quds_rt_alloc((size_t)cap); memset(d->states, 0, (size_t)cap);\n"
                          "    d->keys = (%s *)quds_rt_alloc(sizeof(%s) * (size_t)cap); d->vals = (%s *)quds_rt_alloc(sizeof(%s) * (size_t)cap);\n"
                          "    quds_%s out = { d }; for (size_t i = 0; i < count; i++) quds_set_%s(out, ks[i], vs[i]); return out;\n}\n",
                     m.data, m.data, kt.data, vt.data, m.data, m.data, m.data, kt.data, kt.data, vt.data, vt.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_rehash_%s(struct quds_data_%s *d, int64_t nc) {\n"
                          "    uint8_t *os = d->states; %s *ok = d->keys; %s *ov = d->vals; int64_t oc = d->cap; d->cap = nc;\n"
                          "    d->states = (uint8_t *)quds_rt_alloc((size_t)nc); memset(d->states, 0, (size_t)nc);\n"
                          "    d->keys = (%s *)quds_rt_alloc(sizeof(%s) * (size_t)nc); d->vals = (%s *)quds_rt_alloc(sizeof(%s) * (size_t)nc);\n"
                          "    for (int64_t i = 0; i < oc; i++) if (os[i] == 1) { uint64_t h = ", m.data, m.data, kt.data, vt.data, kt.data, kt.data, vt.data, vt.data);
    emit_hash_expr(out, *map_t.key, "ok[i]");
    quds_buf_appendf(out, "; int64_t idx = (int64_t)(h & (uint64_t)(nc - 1)); while (d->states[idx] == 1) idx = (idx + 1) & (nc - 1);\n"
                          "        d->states[idx] = 1; d->keys[idx] = ok[i]; d->vals[idx] = ov[i]; }\n"
                          "    quds_rt_free(os, (size_t)oc); quds_rt_free(ok, sizeof(%s) * (size_t)oc); quds_rt_free(ov, sizeof(%s) * (size_t)oc);\n}\n", kt.data, vt.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_set_%s(quds_%s v, %s key, %s val) {\n"
                          "    struct quds_data_%s *d = v.ptr;\n"
                          "    if ((d->len + 1) * 10 >= d->cap * 7) quds_rehash_%s(d, d->cap * 2);\n"
                          "    uint64_t h = ", m.data, m.data, kt.data, vt.data, m.data, m.data);
    emit_hash_expr(out, *map_t.key, "key");
    quds_buf_append(out, ";\n    int64_t idx = (int64_t)(h & (uint64_t)(d->cap - 1)), ft = -1;\n"
                         "    for (;;) {\n"
                         "        if (d->states[idx] == 0) { int64_t s = ft >= 0 ? ft : idx; d->states[s] = 1; d->keys[s] = key; d->vals[s] = val; d->len++; return; }\n"
                         "        if (d->states[idx] == 2 && ft < 0) ft = idx;\n"
                         "        else if (d->states[idx] == 1 && ");
    emit_eq_expr(out, *map_t.key, "d->keys[idx]", "key");
    quds_buf_append(out, ") { ");
    if (quds_type_needs_drop(*map_t.key)) { emit_drop_call(out, *map_t.key, "key"); quds_buf_append(out, "; "); }
    if (quds_type_needs_drop(*map_t.val)) { emit_drop_call(out, *map_t.val, "d->vals[idx]"); quds_buf_append(out, "; "); }
    quds_buf_append(out, "d->vals[idx] = val; return; }\n        idx = (idx + 1) & (d->cap - 1);\n    }\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_get_%s(quds_%s v, %s key) {\n"
                          "    struct quds_data_%s *d = v.ptr; uint64_t h = ", om.data, m.data, m.data, kt.data, m.data);
    emit_hash_expr(out, *map_t.key, "key");
    quds_buf_appendf(out, ";\n    int64_t idx = (int64_t)(h & (uint64_t)(d->cap - 1));\n"
                          "    for (int64_t s = 0; s < d->cap; s++) {\n"
                          "        if (d->states[idx] == 0) break;\n"
                          "        if (d->states[idx] == 1 && ");
    emit_eq_expr(out, *map_t.key, "d->keys[idx]", "key");
    quds_buf_appendf(out, ") return (quds_%s){ .has_value = true, .value = d->vals[idx] };\n"
                          "        idx = (idx + 1) & (d->cap - 1);\n"
                          "    }\n"
                          "    return (quds_%s){ .has_value = false };\n}\n", om.data, om.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_contains_%s(quds_%s v, %s key) { return quds_get_%s(v, key).has_value; }\n", m.data, m.data, kt.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED %s quds_get_or_%s(quds_%s v, %s key, %s fb) { quds_%s r = quds_get_%s(v, key); if (r.has_value) return ", vt.data, m.data, m.data, kt.data, vt.data, om.data, m.data);
    emit_retain_expr(out, *map_t.val, "r.value");
    quds_buf_append(out, "; return ");
    emit_retain_expr(out, *map_t.val, "fb");
    quds_buf_append(out, "; }\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_remove_%s(quds_%s v, %s key) {\n"
                          "    struct quds_data_%s *d = v.ptr; uint64_t h = ", m.data, m.data, kt.data, m.data);
    emit_hash_expr(out, *map_t.key, "key");
    quds_buf_append(out, ";\n    int64_t idx = (int64_t)(h & (uint64_t)(d->cap - 1));\n"
                         "    for (int64_t s = 0; s < d->cap; s++) {\n"
                         "        if (d->states[idx] == 0) return false;\n"
                         "        if (d->states[idx] == 1 && ");
    emit_eq_expr(out, *map_t.key, "d->keys[idx]", "key");
    quds_buf_append(out, ") { ");
    if (quds_type_needs_drop(*map_t.key)) { emit_drop_call(out, *map_t.key, "d->keys[idx]"); quds_buf_append(out, "; "); }
    if (quds_type_needs_drop(*map_t.val)) { emit_drop_call(out, *map_t.val, "d->vals[idx]"); quds_buf_append(out, "; "); }
    quds_buf_append(out, "d->states[idx] = 2; d->len--; return true; }\n        idx = (idx + 1) & (d->cap - 1);\n    }\n    return false;\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_clear_%s(quds_%s v) {\n    if (!v.ptr) return;\n", m.data, m.data);
    if (quds_type_needs_drop(*map_t.key) || quds_type_needs_drop(*map_t.val)) {
        quds_buf_append(out, "    for (int64_t i = 0; i < v.ptr->cap; i++) if (v.ptr->states[i] == 1) { ");
        if (quds_type_needs_drop(*map_t.key)) { emit_drop_call(out, *map_t.key, "v.ptr->keys[i]"); quds_buf_append(out, "; "); }
        if (quds_type_needs_drop(*map_t.val)) { emit_drop_call(out, *map_t.val, "v.ptr->vals[i]"); quds_buf_append(out, "; "); }
        quds_buf_append(out, "}\n");
    }
    quds_buf_append(out, "    memset(v.ptr->states, 0, (size_t)v.ptr->cap);\n    v.ptr->len = 0;\n}\n");
    if (has_mono_list(prog, *map_t.key)) {
        QudsType lk; memset(&lk, 0, sizeof(lk)); lk.kind = TY_LIST; lk.elem = map_t.key;
        QudsBuf lkm; quds_buf_init(&lkm); quds_type_mangle(lk, &lkm);
        quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_keys_%s(quds_%s v) {\n"
                              "    quds_%s out = quds_new_%s(0, NULL);\n"
                              "    if (!v.ptr) return out;\n"
                              "    quds_reserve_%s(out, v.ptr->len);\n"
                              "    for (int64_t i = 0; i < v.ptr->cap; i++) if (v.ptr->states[i] == 1) quds_add_%s(out, ",
                         lkm.data, m.data, m.data, lkm.data, lkm.data, lkm.data, lkm.data);
        emit_retain_expr(out, *map_t.key, "v.ptr->keys[i]");
        quds_buf_append(out, ");\n    return out;\n}\n");
        quds_buf_free(&lkm);
    }
    if (has_mono_list(prog, *map_t.val)) {
        QudsType lv; memset(&lv, 0, sizeof(lv)); lv.kind = TY_LIST; lv.elem = map_t.val;
        QudsBuf lvm; quds_buf_init(&lvm); quds_type_mangle(lv, &lvm);
        quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_values_%s(quds_%s v) {\n"
                              "    quds_%s out = quds_new_%s(0, NULL);\n"
                              "    if (!v.ptr) return out;\n"
                              "    quds_reserve_%s(out, v.ptr->len);\n"
                              "    for (int64_t i = 0; i < v.ptr->cap; i++) if (v.ptr->states[i] == 1) quds_add_%s(out, ",
                         lvm.data, m.data, m.data, lvm.data, lvm.data, lvm.data, lvm.data);
        emit_retain_expr(out, *map_t.val, "v.ptr->vals[i]");
        quds_buf_append(out, ");\n    return out;\n}\n");
        quds_buf_free(&lvm);
    }
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s v) { if (v.ptr) quds_rc_inc(&v.ptr->rc); return v; }\n", m.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s v) {\n"
                          "    if (!v.ptr) return;\n"
                          "    if (quds_rc_dec(&v.ptr->rc) == 0) {\n", m.data, m.data);
    if (quds_type_needs_drop(*map_t.key) || quds_type_needs_drop(*map_t.val)) {
        quds_buf_append(out, "        for (int64_t i = 0; i < v.ptr->cap; i++) if (v.ptr->states[i] == 1) { ");
        if (quds_type_needs_drop(*map_t.key)) { emit_drop_call(out, *map_t.key, "v.ptr->keys[i]"); quds_buf_append(out, "; "); }
        if (quds_type_needs_drop(*map_t.val)) { emit_drop_call(out, *map_t.val, "v.ptr->vals[i]"); quds_buf_append(out, "; "); }
        quds_buf_append(out, "}\n");
    }
    quds_buf_appendf(out, "        quds_rt_free(v.ptr->states, (size_t)v.ptr->cap); quds_rt_free(v.ptr->keys, sizeof(%s) * (size_t)v.ptr->cap);\n"
                          "        quds_rt_free(v.ptr->vals, sizeof(%s) * (size_t)v.ptr->cap); quds_rt_free(v.ptr, sizeof(struct quds_data_%s));\n    }\n}\n", kt.data, vt.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v) {\n"
                          "    quds_write_cstr(\"map(\");\n"
                          "    bool f = true;\n"
                          "    for (int64_t i = 0; i < v.ptr->cap; i++) if (v.ptr->states[i] == 1) {\n"
                          "        if (!f) quds_write_cstr(\", \");\n"
                          "        f = false;\n        ", m.data, m.data);
    emit_write_call(out, *map_t.key, "v.ptr->keys[i]"); quds_buf_append(out, "; quds_write_cstr(\": \"); ");
    emit_write_call(out, *map_t.val, "v.ptr->vals[i]"); quds_buf_append(out, ";\n    }\n    quds_write_ch(')');\n}\n\n");
    quds_buf_free(&m); quds_buf_free(&kt); quds_buf_free(&vt); quds_buf_free(&om);
}

static void emit_mono_channel_def(QudsBuf *out, QudsType ch_t) {
    if (!quds_type_is_generic_channel(ch_t)) return;
    QudsBuf m, et, om; quds_buf_init(&m); quds_buf_init(&et); quds_buf_init(&om);
    quds_type_mangle(ch_t, &m); format_c_type(*ch_t.elem, &et);
    QudsType opt_elem; memset(&opt_elem, 0, sizeof(opt_elem)); opt_elem.kind = TY_OPTIONAL; opt_elem.elem = ch_t.elem;
    quds_type_mangle(opt_elem, &om);
    bool needs_drop = quds_type_needs_drop(*ch_t.elem);

    quds_buf_append(out, "#ifndef QUDS_FREESTANDING\n");
    if (needs_drop) {
        quds_buf_appendf(out, "static void quds_drop_elem_%s(void *p) {\n"
                              "    %s v; memcpy(&v, p, sizeof(%s));\n    ", m.data, et.data, et.data);
        emit_drop_call(out, *ch_t.elem, "v");
        quds_buf_append(out, ";\n}\n");
    }
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_new_%s(int64_t cap) {\n"
                          "    return (quds_%s){ .ch = quds_gchan_new(cap, sizeof(%s), %s%s) };\n}\n",
                     m.data, m.data, m.data, et.data,
                     needs_drop ? "quds_drop_elem_" : "NULL", needs_drop ? m.data : "");
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s c) { c.ch = quds_gchan_retain(c.ch); return c; }\n",
                     m.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s c) { quds_gchan_release(c.ch); }\n",
                     m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED bool quds_send_%s(quds_%s c, %s val) {\n"
                          "    bool ok = quds_gchan_send(c.ch, &val);\n", m.data, m.data, et.data);
    if (needs_drop) {
        quds_buf_append(out, "    if (!ok) "); emit_drop_call(out, *ch_t.elem, "val"); quds_buf_append(out, ";\n");
    }
    quds_buf_append(out, "    return ok;\n}\n");
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_recv_%s(quds_%s c) {\n"
                          "    %s val; memset(&val, 0, sizeof(val));\n"
                          "    bool ok = quds_gchan_recv(c.ch, &val);\n"
                          "    return (quds_%s){ .has_value = ok, .value = val };\n}\n",
                     om.data, m.data, m.data, et.data, om.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_close_%s(quds_%s c) { quds_gchan_close(c.ch); }\n"
                          "#endif\n\n", m.data, m.data);
    quds_buf_free(&m); quds_buf_free(&et); quds_buf_free(&om);
}

static void emit_func_type_def(QudsBuf *out, QudsType ft) {
    QudsBuf m, rt; quds_buf_init(&m); quds_buf_init(&rt);
    quds_type_mangle(ft, &m); format_c_type(*ft.fn_type->ret_type, &rt);
    quds_buf_appendf(out, "typedef struct quds_%s {\n    %s (*invoke)(void *env", m.data, rt.data);
    for (size_t i = 0; i < ft.fn_type->param_count; i++) {
        quds_buf_append(out, ", ");
        format_c_type(ft.fn_type->param_types[i], out);
    }
    quds_buf_appendf(out, ");\n    void (*drop_env)(void *env);\n    void *(*retain_env)(void *env);\n    void *env;\n} quds_%s;\n", m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s v) { if (v.env && v.retain_env) v.env = v.retain_env(v.env); return v; }\n", m.data, m.data, m.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s v) { if (v.env && v.drop_env) v.drop_env(v.env); }\n\n", m.data, m.data);
    quds_buf_free(&m); quds_buf_free(&rt);
}

static void emit_interface_fwd(QudsBuf *out, const QudsInterfaceDecl *ifc) {
    quds_buf_appendf(out, "typedef struct quds_vt_%.*s quds_vt_%.*s;\n", (int)ifc->name.len, ifc->name.data, (int)ifc->name.len, ifc->name.data);
    quds_buf_appendf(out, "typedef struct quds_if_%.*s { QudsRcHeader *obj; const quds_vt_%.*s *vt; } quds_if_%.*s;\n",
                     (int)ifc->name.len, ifc->name.data, (int)ifc->name.len, ifc->name.data, (int)ifc->name.len, ifc->name.data);
    quds_buf_appendf(out, "static inline QUDS_UNUSED quds_if_%.*s quds_retain_if_%.*s(quds_if_%.*s v) { quds_rc_retain(v.obj); return v; }\n",
                     (int)ifc->name.len, ifc->name.data, (int)ifc->name.len, ifc->name.data, (int)ifc->name.len, ifc->name.data);
}

static void emit_interface_vtable(QudsBuf *out, const QudsInterfaceDecl *ifc) {
    quds_buf_appendf(out, "struct quds_vt_%.*s {\n", (int)ifc->name.len, ifc->name.data);
    for (size_t m = 0; m < ifc->method_count; m++) {
        const QudsFuncDecl *fn = ifc->methods[m];
        quds_buf_append(out, "    ");
        format_c_type(fn->resolved_return_type, out);
        quds_buf_appendf(out, " (*m_%.*s)(void *self", (int)fn->name.len, fn->name.data);
        for (size_t p = 0; p < fn->param_count; p++) {
            quds_buf_append(out, ", ");
            format_c_type(fn->params[p].type_ref.resolved, out);
        }
        quds_buf_append(out, ");\n");
    }
    quds_buf_append(out, "};\n\n");
}

static bool enum_val_seen_before(const QudsSealedDecl *sd, size_t vi) {
    int64_t v = sd->variants[vi].int_value;
    for (size_t j = 0; j < vi; j++) {
        if (sd->variants[j].int_value == v) return true;
    }
    return false;
}

static void emit_sealed_def(Emitter *em, const QudsSealedDecl *sd) {
    quds_buf_appendf(em->out, "typedef struct quds_sd_%.*s {\n    %s tag;\n    union {\n        uint8_t _empty;\n",
                     (int)sd->name.len, sd->name.data, sd->is_enum ? "int64_t" : "uint32_t");
    for (size_t v = 0; v < sd->variant_count; v++) {
        if (sd->variants[v].field_count == 0) continue;
        quds_buf_append(em->out, "        struct { ");
        for (size_t f = 0; f < sd->variants[v].field_count; f++) {
            emit_c_type(em, sd->variants[v].fields[f].type_ref.resolved);
            quds_buf_appendf(em->out, " qf_%.*s; ", (int)sd->variants[v].fields[f].name.len, sd->variants[v].fields[f].name.data);
        }
        quds_buf_appendf(em->out, "} v%zu;\n", v);
    }
    quds_buf_appendf(em->out, "    } u;\n} quds_sd_%.*s;\n", (int)sd->name.len, sd->name.data);

    if (sd->is_enum) {
        QudsStrView n = sd->name;
        quds_buf_appendf(em->out,
                         "static inline QUDS_UNUSED quds_sd_%.*s quds_retain_sd_%.*s(quds_sd_%.*s v) { return v; }\n"
                         "static inline QUDS_UNUSED void quds_drop_sd_%.*s(quds_sd_%.*s v) { (void)v; }\n"
                         "static inline QUDS_UNUSED bool quds_eq_sd_%.*s(quds_sd_%.*s a, quds_sd_%.*s b) { return a.tag == b.tag; }\n",
                         (int)n.len, n.data, (int)n.len, n.data, (int)n.len, n.data,
                         (int)n.len, n.data, (int)n.len, n.data,
                         (int)n.len, n.data, (int)n.len, n.data, (int)n.len, n.data);

        int64_t def_v = sd->variant_count > 0 ? sd->variants[0].int_value : 0;
        quds_buf_appendf(em->out, "static inline QUDS_UNUSED quds_sd_%.*s quds_enum_cast_%.*s(int64_t v) {\n    switch (v) {\n",
                         (int)n.len, n.data, (int)n.len, n.data);
        for (size_t vi = 0; vi < sd->variant_count; vi++) {
            if (enum_val_seen_before(sd, vi)) continue;
            quds_buf_appendf(em->out, "        case INT64_C(%" PRId64 "): return (quds_sd_%.*s){ .tag = v };\n",
                             sd->variants[vi].int_value, (int)n.len, n.data);
        }
        quds_buf_appendf(em->out, "        default: return (quds_sd_%.*s){ .tag = INT64_C(%" PRId64 ") };\n    }\n}\n",
                         (int)n.len, n.data, def_v);

        if (sd->is_flags) {
            quds_buf_appendf(em->out, "static inline QUDS_UNUSED void quds_write_sd_%.*s(quds_sd_%.*s v) {\n",
                             (int)n.len, n.data, (int)n.len, n.data);
            for (size_t vi = 0; vi < sd->variant_count; vi++) {
                if (sd->variants[vi].int_value == 0) {
                    quds_buf_appendf(em->out, "    if (v.tag == 0) { quds_write_cstr(\"%.*s\"); return; }\n",
                                     (int)sd->variants[vi].name.len, sd->variants[vi].name.data);
                    break;
                }
            }
            quds_buf_append(em->out, "    bool __first = true; int64_t __rem = v.tag;\n");
            for (size_t vi = 0; vi < sd->variant_count; vi++) {
                int64_t fv = sd->variants[vi].int_value;
                if (fv > 0 && (fv & (fv - 1)) == 0) {
                    quds_buf_appendf(em->out,
                                     "    if ((__rem & INT64_C(%" PRId64 ")) == INT64_C(%" PRId64 ")) { if (!__first) quds_write_cstr(\" | \"); quds_write_cstr(\"%.*s\"); __first = false; __rem &= ~INT64_C(%" PRId64 "); }\n",
                                     fv, fv, (int)sd->variants[vi].name.len, sd->variants[vi].name.data, fv);
                }
            }
            quds_buf_append(em->out, "    if (__first) quds_write_i64(v.tag);\n}\n");
        } else {
            quds_buf_appendf(em->out, "static inline QUDS_UNUSED void quds_write_sd_%.*s(quds_sd_%.*s v) {\n    switch (v.tag) {\n",
                             (int)n.len, n.data, (int)n.len, n.data);
            for (size_t vi = 0; vi < sd->variant_count; vi++) {
                if (enum_val_seen_before(sd, vi)) continue;
                quds_buf_appendf(em->out, "        case INT64_C(%" PRId64 "): quds_write_cstr(\"%.*s\"); break;\n",
                                 sd->variants[vi].int_value, (int)sd->variants[vi].name.len, sd->variants[vi].name.data);
            }
            quds_buf_append(em->out, "        default: quds_write_i64(v.tag); break;\n    }\n}\n");
        }

        quds_buf_appendf(em->out, "static inline QUDS_UNUSED QudsString quds_enum_name_%.*s(quds_sd_%.*s v) {\n    switch (v.tag) {\n",
                         (int)n.len, n.data, (int)n.len, n.data);
        for (size_t vi = 0; vi < sd->variant_count; vi++) {
            if (enum_val_seen_before(sd, vi)) continue;
            quds_buf_appendf(em->out, "        case INT64_C(%" PRId64 "): return quds_str_lit(\"%.*s\", %zu);\n",
                             sd->variants[vi].int_value,
                             (int)sd->variants[vi].name.len, sd->variants[vi].name.data, sd->variants[vi].name.len);
        }
        quds_buf_append(em->out, "        default: return quds_str_lit(\"\", 0);\n    }\n}\n\n");
        return;
    }

    quds_buf_appendf(em->out, "static inline QUDS_UNUSED quds_sd_%.*s quds_retain_sd_%.*s(quds_sd_%.*s v) {\n    switch (v.tag) {\n",
                     (int)sd->name.len, sd->name.data, (int)sd->name.len, sd->name.data, (int)sd->name.len, sd->name.data);
    for (size_t vi = 0; vi < sd->variant_count; vi++) {
        quds_buf_appendf(em->out, "        case %zu: ", vi);
        for (size_t f = 0; f < sd->variants[vi].field_count; f++) {
            if (quds_type_needs_drop(sd->variants[vi].fields[f].type_ref.resolved)) {
                char fa[128];
                snprintf(fa, sizeof(fa), "v.u.v%zu.qf_%.*s", vi, (int)sd->variants[vi].fields[f].name.len, sd->variants[vi].fields[f].name.data);
                quds_buf_appendf(em->out, "%s = ", fa);
                emit_retain_expr(em->out, sd->variants[vi].fields[f].type_ref.resolved, fa);
                quds_buf_append(em->out, "; ");
            }
        }
        quds_buf_append(em->out, "break;\n");
    }
    quds_buf_append(em->out, "    }\n    return v;\n}\n");

    quds_buf_appendf(em->out, "static inline QUDS_UNUSED void quds_drop_sd_%.*s(quds_sd_%.*s v) {\n    (void)v;\n    switch (v.tag) {\n",
                     (int)sd->name.len, sd->name.data, (int)sd->name.len, sd->name.data);
    for (size_t vi = 0; vi < sd->variant_count; vi++) {
        quds_buf_appendf(em->out, "        case %zu: ", vi);
        for (size_t f = 0; f < sd->variants[vi].field_count; f++) {
            if (quds_type_needs_drop(sd->variants[vi].fields[f].type_ref.resolved)) {
                char fa[128];
                snprintf(fa, sizeof(fa), "v.u.v%zu.qf_%.*s", vi, (int)sd->variants[vi].fields[f].name.len, sd->variants[vi].fields[f].name.data);
                emit_drop_call(em->out, sd->variants[vi].fields[f].type_ref.resolved, fa);
                quds_buf_append(em->out, "; ");
            }
        }
        quds_buf_append(em->out, "break;\n");
    }
    quds_buf_append(em->out, "    }\n}\n");

    quds_buf_appendf(em->out, "static inline QUDS_UNUSED void quds_write_sd_%.*s(quds_sd_%.*s v) {\n    switch (v.tag) {\n",
                     (int)sd->name.len, sd->name.data, (int)sd->name.len, sd->name.data);
    for (size_t vi = 0; vi < sd->variant_count; vi++) {
        quds_buf_appendf(em->out, "        case %zu: quds_write_cstr(\"%.*s\"); ", vi, (int)sd->variants[vi].name.len, sd->variants[vi].name.data);
        if (sd->variants[vi].field_count > 0) {
            quds_buf_append(em->out, "quds_write_ch('('); ");
            for (size_t f = 0; f < sd->variants[vi].field_count; f++) {
                if (f > 0) quds_buf_append(em->out, "quds_write_cstr(\", \"); ");
                char fa[128];
                snprintf(fa, sizeof(fa), "v.u.v%zu.qf_%.*s", vi, (int)sd->variants[vi].fields[f].name.len, sd->variants[vi].fields[f].name.data);
                emit_write_call(em->out, sd->variants[vi].fields[f].type_ref.resolved, fa);
                quds_buf_append(em->out, "; ");
            }
            quds_buf_append(em->out, "quds_write_ch(')'); ");
        }
        quds_buf_append(em->out, "break;\n");
    }
    quds_buf_append(em->out, "    }\n}\n");

    quds_buf_appendf(em->out, "static inline QUDS_UNUSED bool quds_eq_sd_%.*s(quds_sd_%.*s a, quds_sd_%.*s b) {\n"
                              "    if (a.tag != b.tag) return false;\n"
                              "    switch (a.tag) {\n",
                     (int)sd->name.len, sd->name.data, (int)sd->name.len, sd->name.data, (int)sd->name.len, sd->name.data);
    for (size_t vi = 0; vi < sd->variant_count; vi++) {
        quds_buf_appendf(em->out, "        case %zu: return ", vi);
        if (sd->variants[vi].field_count == 0) {
            quds_buf_append(em->out, "true");
        } else {
            for (size_t f = 0; f < sd->variants[vi].field_count; f++) {
                if (f > 0) quds_buf_append(em->out, " && ");
                char fa[128], fb[128];
                snprintf(fa, sizeof(fa), "a.u.v%zu.qf_%.*s", vi, (int)sd->variants[vi].fields[f].name.len, sd->variants[vi].fields[f].name.data);
                snprintf(fb, sizeof(fb), "b.u.v%zu.qf_%.*s", vi, (int)sd->variants[vi].fields[f].name.len, sd->variants[vi].fields[f].name.data);
                emit_eq_expr(em->out, sd->variants[vi].fields[f].type_ref.resolved, fa, fb);
            }
        }
        quds_buf_append(em->out, ";\n");
    }
    quds_buf_append(em->out, "        default: return false;\n    }\n}\n\n");

    if (sd->is_enum) {
        QudsStrView n = sd->name;
        quds_buf_appendf(em->out, "static inline QUDS_UNUSED QudsString quds_enum_name_%.*s(quds_sd_%.*s v) {\n    switch (v.tag) {\n",
                         (int)n.len, n.data, (int)n.len, n.data);
        for (size_t vi = 0; vi < sd->variant_count; vi++) {
            quds_buf_appendf(em->out, "        case %zu: return quds_str_lit(\"%.*s\", %zu);\n", vi,
                             (int)sd->variants[vi].name.len, sd->variants[vi].name.data, sd->variants[vi].name.len);
        }
        quds_buf_append(em->out, "        default: return quds_str_lit(\"\", 0);\n    }\n}\n\n");
    }
}

/* Emits `E.from_index` / `E.from_name` for enums whose Optional<E> was instantiated.
 * Must run after the monomorphized Optional structs are defined. */
static void emit_enum_conversions(QudsBuf *out, const QudsProgram *prog) {
    for (size_t i = 0; i < prog->sealed_count; i++) {
        const QudsSealedDecl *sd = prog->sealeds[i];
        if (!sd->is_enum) continue;
        bool has_opt = false;
        QudsBuf m; quds_buf_init(&m);
        for (size_t o = 0; o < prog->mono_opt_count; o++) {
            QudsType ot = prog->mono_optionals[o];
            if (ot.elem && ot.elem->kind == TY_SEALED && ot.elem->sealed == sd) {
                quds_type_mangle(ot, &m);
                has_opt = true;
                break;
            }
        }
        if (!has_opt) { quds_buf_free(&m); continue; }
        QudsStrView n = sd->name;
        quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_enum_from_index_%.*s(int64_t i) {\n"
                              "    quds_%s r = { .has_value = false };\n",
                         m.data, (int)n.len, n.data, m.data);
        if (sd->is_flags) {
            quds_buf_append(out, "    r.has_value = true; r.value.tag = i;\n");
        } else {
            quds_buf_append(out, "    switch (i) {\n");
            for (size_t vi = 0; vi < sd->variant_count; vi++) {
                if (enum_val_seen_before(sd, vi)) continue;
                quds_buf_appendf(out, "        case INT64_C(%" PRId64 "): r.has_value = true; r.value.tag = i; break;\n",
                                 sd->variants[vi].int_value);
            }
            quds_buf_append(out, "        default: break;\n    }\n");
        }
        quds_buf_append(out, "    return r;\n}\n");
        quds_buf_appendf(out, "static inline QUDS_UNUSED quds_%s quds_enum_from_name_%.*s(QudsString s) {\n"
                              "    quds_%s r = { .has_value = false };\n",
                         m.data, (int)n.len, n.data, m.data);
        for (size_t vi = 0; vi < sd->variant_count; vi++) {
            quds_buf_appendf(out, "    if (quds_str_eq(s, quds_str_lit(\"%.*s\", %zu))) { r.has_value = true; r.value.tag = INT64_C(%" PRId64 "); return r; }\n",
                             (int)sd->variants[vi].name.len, sd->variants[vi].name.data, sd->variants[vi].name.len,
                             sd->variants[vi].int_value);
        }
        quds_buf_append(out, "    return r;\n}\n\n");
        quds_buf_free(&m);
    }
}

static void emit_class_def(Emitter *em, const QudsClassDecl *cls) {
    QudsStrView cn = cls->name;
    quds_buf_appendf(em->out, "struct quds_cls_%.*s {\n    QudsRcHeader hdr;\n", (int)cn.len, cn.data);
    for (size_t f = 0; f < cls->field_count; f++) {
        quds_buf_append(em->out, "    ");
        emit_c_type(em, cls->fields[f].type_ref.resolved);
        quds_buf_appendf(em->out, " qf_%.*s;\n", (int)cls->fields[f].name.len, cls->fields[f].name.data);
    }
    quds_buf_append(em->out, "};\n");

    /* ORC child tracer (only visits strong class/interface references; skips weak!) */
    quds_buf_appendf(em->out, "static void quds_trace_cls_%.*s(QudsRcHeader *hdr, QudsRcVisitFn visit, void *ctx) {\n"
                              "    quds_cls_%.*s *self = (quds_cls_%.*s *)hdr; (void)self; (void)visit; (void)ctx;\n",
                     (int)cn.len, cn.data, (int)cn.len, cn.data, (int)cn.len, cn.data);
    for (size_t f = 0; f < cls->field_count; f++) {
        if (cls->fields[f].is_weak) continue;
        QudsType ft = cls->fields[f].type_ref.resolved;
        QudsStrView fn = cls->fields[f].name;
        if (ft.kind == TY_CLASS) {
            quds_buf_appendf(em->out, "    if (self->qf_%.*s) visit((QudsRcHeader *)self->qf_%.*s, ctx);\n", (int)fn.len, fn.data, (int)fn.len, fn.data);
        } else if (ft.kind == TY_OPTIONAL && ft.elem && ft.elem->kind == TY_CLASS) {
            quds_buf_appendf(em->out, "    if (self->qf_%.*s.has_value && self->qf_%.*s.value) visit((QudsRcHeader *)self->qf_%.*s.value, ctx);\n",
                             (int)fn.len, fn.data, (int)fn.len, fn.data, (int)fn.len, fn.data);
        } else if (ft.kind == TY_INTERFACE) {
            quds_buf_appendf(em->out, "    if (self->qf_%.*s.obj) visit(self->qf_%.*s.obj, ctx);\n", (int)fn.len, fn.data, (int)fn.len, fn.data);
        }
    }
    quds_buf_append(em->out, "}\n");

    /* Field destructor */
    quds_buf_appendf(em->out, "static void quds_destroy_cls_%.*s(QudsRcHeader *hdr) {\n"
                              "    quds_cls_%.*s *self = (quds_cls_%.*s *)hdr; (void)self;\n",
                     (int)cn.len, cn.data, (int)cn.len, cn.data, (int)cn.len, cn.data);
    for (size_t f = 0; f < cls->field_count; f++) {
        if (quds_type_needs_drop(cls->fields[f].type_ref.resolved)) {
            char fa[128];
            snprintf(fa, sizeof(fa), "self->qf_%.*s", (int)cls->fields[f].name.len, cls->fields[f].name.data);
            quds_buf_append(em->out, "    ");
            emit_drop_call(em->out, cls->fields[f].type_ref.resolved, fa);
            quds_buf_append(em->out, ";\n");
        }
    }
    quds_buf_append(em->out, "}\n");

    quds_buf_appendf(em->out, "static const QudsTypeInfo quds_ti_%.*s = { \"%.*s\", sizeof(quds_cls_%.*s), %s, quds_trace_cls_%.*s, quds_destroy_cls_%.*s };\n",
                     (int)cn.len, cn.data, (int)cn.len, cn.data, (int)cn.len, cn.data,
                     cls->is_cyclic ? "true" : "false", (int)cn.len, cn.data, (int)cn.len, cn.data);

    quds_buf_appendf(em->out, "static inline QUDS_UNUSED quds_cls_%.*s *quds_retain_cls_%.*s(quds_cls_%.*s *p) { if (p) quds_rc_retain(&p->hdr); return p; }\n",
                     (int)cn.len, cn.data, (int)cn.len, cn.data, (int)cn.len, cn.data);

    quds_buf_appendf(em->out, "static inline QUDS_UNUSED quds_cls_%.*s *quds_new_cls_%.*s(", (int)cn.len, cn.data, (int)cn.len, cn.data);
    if (cls->field_count == 0) quds_buf_append(em->out, "void");
    else {
        for (size_t f = 0; f < cls->field_count; f++) {
            if (f > 0) quds_buf_append(em->out, ", ");
            emit_c_type(em, cls->fields[f].type_ref.resolved);
            quds_buf_appendf(em->out, " a_%.*s", (int)cls->fields[f].name.len, cls->fields[f].name.data);
        }
    }
    quds_buf_appendf(em->out, ") {\n    quds_cls_%.*s *o = (quds_cls_%.*s *)quds_rc_alloc(&quds_ti_%.*s);\n",
                     (int)cn.len, cn.data, (int)cn.len, cn.data, (int)cn.len, cn.data);
    for (size_t f = 0; f < cls->field_count; f++) {
        quds_buf_appendf(em->out, "    o->qf_%.*s = a_%.*s;\n",
                         (int)cls->fields[f].name.len, cls->fields[f].name.data,
                         (int)cls->fields[f].name.len, cls->fields[f].name.data);
    }
    quds_buf_append(em->out, "    return o;\n}\n\n");
}

static void emit_class_interface_vtables(Emitter *em, const QudsClassDecl *cls) {
    for (size_t k = 0; k < cls->implements_count; k++) {
        const QudsInterfaceDecl *ifc = cls->implements_ifaces[k];
        if (!ifc) continue;
        for (size_t m = 0; m < ifc->method_count; m++) {
            const QudsFuncDecl *req = ifc->methods[m];
            quds_buf_append(em->out, "static ");
            emit_c_type(em, req->resolved_return_type);
            quds_buf_appendf(em->out, " quds_thunk_%.*s_%.*s_%.*s(void *self",
                             (int)cls->name.len, cls->name.data, (int)ifc->name.len, ifc->name.data,
                             (int)req->name.len, req->name.data);
            for (size_t p = 0; p < req->param_count; p++) {
                quds_buf_append(em->out, ", ");
                emit_c_type(em, req->params[p].type_ref.resolved);
                quds_buf_appendf(em->out, " p%zu", p);
            }
            const QudsClassDecl *owner = cls;
            for (const QudsClassDecl *c = cls; c != NULL; c = c->base_class) {
                bool found_m = false;
                for (size_t cm = 0; cm < c->method_count; cm++) {
                    if (quds_sv_eq(c->methods[cm]->name, req->name)) {
                        owner = c;
                        found_m = true;
                        break;
                    }
                }
                if (found_m) break;
            }
            quds_buf_append(em->out, ") {\n    ");
            if (req->resolved_return_type.kind != TY_VOID) quds_buf_append(em->out, "return ");
            quds_buf_appendf(em->out, "quds_cm_%.*s_%.*s((quds_cls_%.*s *)self",
                             (int)owner->name.len, owner->name.data, (int)req->name.len, req->name.data,
                             (int)owner->name.len, owner->name.data);
            for (size_t p = 0; p < req->param_count; p++) quds_buf_appendf(em->out, ", p%zu", p);
            quds_buf_append(em->out, ");\n}\n");
        }
        quds_buf_appendf(em->out, "static const quds_vt_%.*s quds_vtable_%.*s_%.*s = {\n",
                         (int)ifc->name.len, ifc->name.data, (int)cls->name.len, cls->name.data, (int)ifc->name.len, ifc->name.data);
        for (size_t m = 0; m < ifc->method_count; m++) {
            const QudsFuncDecl *req = ifc->methods[m];
            quds_buf_appendf(em->out, "    .m_%.*s = quds_thunk_%.*s_%.*s_%.*s,\n",
                             (int)req->name.len, req->name.data,
                             (int)cls->name.len, cls->name.data, (int)ifc->name.len, ifc->name.data,
                             (int)req->name.len, req->name.data);
        }
        quds_buf_append(em->out, "};\n");
        quds_buf_appendf(em->out, "static inline QUDS_UNUSED quds_if_%.*s quds_box_%.*s_to_%.*s(quds_cls_%.*s *o) {\n"
                                  "    return (quds_if_%.*s){ .obj = o ? &o->hdr : NULL, .vt = &quds_vtable_%.*s_%.*s };\n}\n\n",
                         (int)ifc->name.len, ifc->name.data, (int)cls->name.len, cls->name.data,
                         (int)ifc->name.len, ifc->name.data, (int)cls->name.len, cls->name.data,
                         (int)ifc->name.len, ifc->name.data, (int)cls->name.len, cls->name.data, (int)ifc->name.len, ifc->name.data);
    }
}

static void emit_lambda_def(Emitter *em, const QudsExpr *lam) {
    uint32_t lid = lam->as.lambda.lambda_id;
    QudsBuf ftm; quds_buf_init(&ftm); quds_type_mangle(lam->type, &ftm);

    if (lam->as.lambda.capture_count > 0) {
        quds_buf_appendf(em->out, "typedef struct quds_env_%u {\n    uint32_t rc;\n", lid);
        for (size_t i = 0; i < lam->as.lambda.capture_count; i++) {
            quds_buf_append(em->out, "    ");
            emit_c_type(em, lam->as.lambda.captures[i].type);
            quds_buf_appendf(em->out, " c_%zu;\n", i);
        }
        quds_buf_appendf(em->out, "} quds_env_%u;\n", lid);

        quds_buf_appendf(em->out, "static void *quds_lam_retain_%u(void *p) { quds_env_%u *e = (quds_env_%u *)p; e->rc++; return p; }\n", lid, lid, lid);
        quds_buf_appendf(em->out, "static void quds_lam_drop_%u(void *p) {\n    quds_env_%u *e = (quds_env_%u *)p;\n    if (--e->rc == 0) {\n", lid, lid, lid);
        for (size_t i = 0; i < lam->as.lambda.capture_count; i++) {
            if (quds_type_needs_drop(lam->as.lambda.captures[i].type)) {
                char fn[64]; snprintf(fn, sizeof(fn), "e->c_%zu", i);
                quds_buf_append(em->out, "        ");
                emit_drop_call(em->out, lam->as.lambda.captures[i].type, fn);
                quds_buf_append(em->out, ";\n");
            }
        }
        quds_buf_appendf(em->out, "        quds_rt_free(e, sizeof(quds_env_%u));\n    }\n}\n", lid);
    }

    quds_buf_append(em->out, "static ");
    emit_c_type(em, lam->as.lambda.resolved_ret);
    quds_buf_appendf(em->out, " quds_lam_invoke_%u(void *__env", lid);
    for (size_t i = 0; i < lam->as.lambda.param_count; i++) {
        quds_buf_append(em->out, ", ");
        emit_c_type(em, lam->as.lambda.params[i].type_ref.resolved);
        quds_buf_appendf(em->out, " quds_v_%.*s_%u",
                         (int)lam->as.lambda.params[i].name.len, lam->as.lambda.params[i].name.data,
                         lam->as.lambda.param_sym_ids[i]);
    }
    quds_buf_append(em->out, ") {\n    (void)__env;\n");
    if (lam->as.lambda.capture_count > 0) {
        quds_buf_appendf(em->out, "    quds_env_%u *e = (quds_env_%u *)__env;\n", lid, lid);
        for (size_t i = 0; i < lam->as.lambda.capture_count; i++) {
            quds_buf_append(em->out, "    ");
            emit_c_type(em, lam->as.lambda.captures[i].type);
            quds_buf_appendf(em->out, " quds_v_%.*s_%u = e->c_%zu; (void)quds_v_%.*s_%u;\n",
                             (int)lam->as.lambda.captures[i].name.len, lam->as.lambda.captures[i].name.data,
                             lam->as.lambda.captures[i].cap_sym_id, i,
                             (int)lam->as.lambda.captures[i].name.len, lam->as.lambda.captures[i].name.data,
                             lam->as.lambda.captures[i].cap_sym_id);
        }
    }
    quds_buf_append(em->out, "    return ");
    emit_expr_owned(em, lam->as.lambda.body_expr, lam->as.lambda.resolved_ret);
    quds_buf_append(em->out, ";\n}\n");

    quds_buf_appendf(em->out, "static inline QUDS_UNUSED quds_%s quds_make_lam_%u(", ftm.data, lid);
    if (lam->as.lambda.capture_count == 0) quds_buf_append(em->out, "void");
    else {
        for (size_t i = 0; i < lam->as.lambda.capture_count; i++) {
            if (i > 0) quds_buf_append(em->out, ", ");
            emit_c_type(em, lam->as.lambda.captures[i].type);
            quds_buf_appendf(em->out, " c_%zu", i);
        }
    }
    quds_buf_append(em->out, ") {\n");
    if (lam->as.lambda.capture_count > 0) {
        quds_buf_appendf(em->out, "    quds_env_%u *e = (quds_env_%u *)quds_rt_alloc(sizeof(quds_env_%u));\n    e->rc = 1;\n", lid, lid, lid);
        for (size_t i = 0; i < lam->as.lambda.capture_count; i++) quds_buf_appendf(em->out, "    e->c_%zu = c_%zu;\n", i, i);
        quds_buf_appendf(em->out, "    return (quds_%s){ quds_lam_invoke_%u, quds_lam_drop_%u, quds_lam_retain_%u, e };\n}\n\n", ftm.data, lid, lid, lid);
    } else {
        quds_buf_appendf(em->out, "    return (quds_%s){ quds_lam_invoke_%u, NULL, NULL, NULL };\n}\n\n", ftm.data, lid);
    }
    quds_buf_free(&ftm);
}

static void emit_cfn_type_def(QudsBuf *out, QudsType t) {
    if (t.kind != TY_CFN || !t.fn_type) return;
    QudsBuf m; quds_buf_init(&m); quds_type_mangle(t, &m);
    quds_buf_append(out, "typedef ");
    format_c_type(*t.fn_type->ret_type, out);
    quds_buf_appendf(out, " (%s*quds_%s)(", callconv_c_macro(t.fn_type->callconv), m.data);
    if (t.fn_type->param_count == 0) quds_buf_append(out, "void");
    else {
        for (size_t i = 0; i < t.fn_type->param_count; i++) {
            if (i > 0) quds_buf_append(out, ", ");
            format_c_type(t.fn_type->param_types[i], out);
        }
    }
    quds_buf_append(out, ");\n");
    quds_buf_free(&m);
}

static void emit_vclass_struct(Emitter *em, const QudsValueClassDecl *vc) {
    QudsStrView vn = vc->mangled_name.len ? vc->mangled_name : vc->name;
    const char *kw = vc->is_union ? "union" : "struct";
    if (vc->is_packed && vc->align_bytes > 0) {
        quds_buf_appendf(em->out, "typedef %s __attribute__((packed, aligned(%u))) quds_t_%.*s {\n",
                         kw, vc->align_bytes, (int)vn.len, vn.data);
    } else if (vc->is_packed) {
        quds_buf_appendf(em->out, "typedef %s __attribute__((packed)) quds_t_%.*s {\n",
                         kw, (int)vn.len, vn.data);
    } else if (vc->align_bytes > 0) {
        quds_buf_appendf(em->out, "typedef %s __attribute__((aligned(%u))) quds_t_%.*s {\n",
                         kw, vc->align_bytes, (int)vn.len, vn.data);
    } else {
        quds_buf_appendf(em->out, "typedef %s quds_t_%.*s {\n", kw, (int)vn.len, vn.data);
    }
    if (vc->field_count == 0) quds_buf_append(em->out, "    uint8_t _empty;\n");
    else {
        for (size_t f = 0; f < vc->field_count; f++) {
            quds_buf_append(em->out, "    "); emit_c_type(em, vc->fields[f].type_ref.resolved);
            quds_buf_appendf(em->out, " qf_%.*s;\n", (int)vc->fields[f].name.len, vc->fields[f].name.data);
        }
    }
    quds_buf_appendf(em->out, "} quds_t_%.*s;\n\n", (int)vn.len, vn.data);
}

static void emit_vclass_helpers(Emitter *em, const QudsValueClassDecl *vc) {
    QudsStrView vn = vc->mangled_name.len ? vc->mangled_name : vc->name;
    quds_buf_appendf(em->out, "static inline QUDS_UNUSED quds_t_%.*s quds_retain_v_%.*s(quds_t_%.*s v) {\n", (int)vn.len, vn.data, (int)vn.len, vn.data, (int)vn.len, vn.data);
    if (!vc->is_union) {
        for (size_t f = 0; f < vc->field_count; f++) {
            if (quds_type_needs_drop(vc->fields[f].type_ref.resolved)) {
                char fa[128]; snprintf(fa, sizeof(fa), "v.qf_%.*s", (int)vc->fields[f].name.len, vc->fields[f].name.data);
                quds_buf_appendf(em->out, "    %s = ", fa); emit_retain_expr(em->out, vc->fields[f].type_ref.resolved, fa); quds_buf_append(em->out, ";\n");
            }
        }
    }
    quds_buf_append(em->out, "    return v;\n}\n");
    quds_buf_appendf(em->out, "static inline QUDS_UNUSED void quds_drop_v_%.*s(quds_t_%.*s v) {\n    (void)v;\n", (int)vn.len, vn.data, (int)vn.len, vn.data);
    if (!vc->is_union) {
        for (size_t f = 0; f < vc->field_count; f++) {
            if (quds_type_needs_drop(vc->fields[f].type_ref.resolved)) {
                char fa[128]; snprintf(fa, sizeof(fa), "v.qf_%.*s", (int)vc->fields[f].name.len, vc->fields[f].name.data);
                quds_buf_append(em->out, "    "); emit_drop_call(em->out, vc->fields[f].type_ref.resolved, fa); quds_buf_append(em->out, ";\n");
            }
        }
    }
    quds_buf_append(em->out, "}\n");
    quds_buf_appendf(em->out, "static inline QUDS_UNUSED bool quds_eq_%.*s(quds_t_%.*s a, quds_t_%.*s b) {\n    (void)a; (void)b;\n    return ", (int)vn.len, vn.data, (int)vn.len, vn.data, (int)vn.len, vn.data);
    if (vc->is_union) {
        quds_buf_append(em->out, "memcmp(&a, &b, sizeof(a)) == 0");
    } else if (vc->field_count == 0) {
        quds_buf_append(em->out, "true");
    } else {
        for (size_t f = 0; f < vc->field_count; f++) {
            if (f > 0) quds_buf_append(em->out, " && ");
            char fa[128], fb[128];
            snprintf(fa, sizeof(fa), "a.qf_%.*s", (int)vc->fields[f].name.len, vc->fields[f].name.data);
            snprintf(fb, sizeof(fb), "b.qf_%.*s", (int)vc->fields[f].name.len, vc->fields[f].name.data);
            emit_eq_expr(em->out, vc->fields[f].type_ref.resolved, fa, fb);
        }
    }
    quds_buf_append(em->out, ";\n}\n");
    if (vc->is_union) {
        quds_buf_appendf(em->out, "static inline QUDS_UNUSED void quds_write_v_%.*s(quds_t_%.*s v) {\n    (void)v;\n    quds_write_cstr(\"<union %.*s>\");\n}\n\n", (int)vn.len, vn.data, (int)vn.len, vn.data, (int)vc->name.len, vc->name.data);
    } else {
        quds_buf_appendf(em->out, "static inline QUDS_UNUSED void quds_write_v_%.*s(quds_t_%.*s v) {\n    (void)v;\n    quds_write_cstr(\"%.*s(\");\n", (int)vn.len, vn.data, (int)vn.len, vn.data, (int)vc->name.len, vc->name.data);
        for (size_t f = 0; f < vc->field_count; f++) {
            if (f > 0) quds_buf_append(em->out, "    quds_write_cstr(\", \");\n");
            QudsStrView fn = vc->fields[f].name;
            quds_buf_appendf(em->out, "    quds_write_cstr(\"%.*s: \");\n", (int)fn.len, fn.data);
            char fa[128]; snprintf(fa, sizeof(fa), "v.qf_%.*s", (int)fn.len, fn.data);
            quds_buf_append(em->out, "    "); emit_write_call(em->out, vc->fields[f].type_ref.resolved, fa); quds_buf_append(em->out, ";\n");
        }
        quds_buf_append(em->out, "    quds_write_ch(')');\n}\n\n");
    }
}

static void emit_func_signature(Emitter *em, const QudsFuncDecl *fn) {
    bool is_exported = (!fn->owner_class && !fn->owner_vclass && fn->is_export);
    if (!is_exported) quds_buf_append(em->out, "static QUDS_UNUSED ");
    else {
        QudsStrView ename = fn->export_name.len ? fn->export_name : fn->name;
        quds_buf_append(em->out, "QUDS_EXPORT(");
        emit_escaped_c_str(em->out, ename.data, ename.len);
        quds_buf_append(em->out, ") ");
    }
    if (fn->is_used) quds_buf_append(em->out, "QUDS_USED ");
    if (fn->is_noinline) quds_buf_append(em->out, "QUDS_NOINLINE ");
    if (fn->is_naked) quds_buf_append(em->out, "QUDS_NAKED ");
    if (fn->section_name.len > 0) {
        quds_buf_append(em->out, "QUDS_SECTION(");
        emit_escaped_c_str(em->out, fn->section_name.data, fn->section_name.len);
        quds_buf_append(em->out, ") ");
    }
    if (fn->is_async) quds_buf_append(em->out, "QudsFuture");
    else emit_c_type(em, fn->resolved_return_type);
    if (fn->owner_class) {
        quds_buf_appendf(em->out, " quds_cm_%.*s_%.*s(quds_cls_%.*s *quds_self",
                         (int)fn->owner_class->name.len, fn->owner_class->name.data,
                         (int)fn->name.len, fn->name.data,
                         (int)fn->owner_class->name.len, fn->owner_class->name.data);
        for (size_t i = 0; i < fn->param_count; i++) {
            quds_buf_append(em->out, ", ");
            emit_c_type(em, fn->params[i].type_ref.resolved);
            quds_buf_appendf(em->out, "%s quds_v_%.*s_%u", fn->params[i].is_mut ? " *" : "",
                             (int)fn->params[i].name.len, fn->params[i].name.data, fn->param_sym_ids[i]);
        }
        quds_buf_push_char(em->out, ')');
    } else if (fn->owner_vclass) {
        QudsStrView vn = fn->owner_vclass->mangled_name.len ? fn->owner_vclass->mangled_name : fn->owner_vclass->name;
        quds_buf_appendf(em->out, " quds_m_%.*s_%.*s(quds_t_%.*s%s quds_self",
                         (int)vn.len, vn.data, (int)fn->name.len, fn->name.data,
                         (int)vn.len, vn.data, fn->is_prop_setter ? " *" : "");
        for (size_t i = 0; i < fn->param_count; i++) {
            quds_buf_append(em->out, ", ");
            emit_c_type(em, fn->params[i].type_ref.resolved);
            quds_buf_appendf(em->out, "%s quds_v_%.*s_%u", fn->params[i].is_mut ? " *" : "",
                             (int)fn->params[i].name.len, fn->params[i].name.data, fn->param_sym_ids[i]);
        }
        quds_buf_push_char(em->out, ')');
    } else if (fn->is_extension) {
        QudsStrView fn_name = fn->mangled_name.len ? fn->mangled_name : fn->name;
        quds_buf_appendf(em->out, " quds_fn_%.*s(", (int)fn_name.len, fn_name.data);
        emit_c_type(em, fn->ext_receiver_type);
        quds_buf_append(em->out, " quds_self");
        for (size_t i = 0; i < fn->param_count; i++) {
            quds_buf_append(em->out, ", ");
            emit_c_type(em, fn->params[i].type_ref.resolved);
            quds_buf_appendf(em->out, "%s quds_v_%.*s_%u", fn->params[i].is_mut ? " *" : "",
                             (int)fn->params[i].name.len, fn->params[i].name.data, fn->param_sym_ids[i]);
        }
        quds_buf_push_char(em->out, ')');
    } else {
        if (is_exported) {
            QudsStrView ename = fn->export_name.len ? fn->export_name : fn->name;
            quds_buf_appendf(em->out, " %s%.*s(", callconv_c_macro(fn->callconv), (int)ename.len, ename.data);
        } else {
            QudsStrView fn_name = fn->mangled_name.len ? fn->mangled_name : fn->name;
            quds_buf_appendf(em->out, " %squds_fn_%.*s(", callconv_c_macro(fn->callconv), (int)fn_name.len, fn_name.data);
        }
        if (fn->param_count == 0) quds_buf_append(em->out, "void");
        else {
            for (size_t i = 0; i < fn->param_count; i++) {
                if (i > 0) quds_buf_append(em->out, ", ");
                if (fn->is_naked) quds_buf_append(em->out, "QUDS_UNUSED ");
                emit_c_type(em, fn->params[i].type_ref.resolved);
                quds_buf_appendf(em->out, "%s quds_v_%.*s_%u", fn->params[i].is_mut ? " *" : "",
                                 (int)fn->params[i].name.len, fn->params[i].name.data, fn->param_sym_ids[i]);
            }
        }
        quds_buf_push_char(em->out, ')');
    }
}

typedef struct AsyncSlotInfo {
    QudsType type;
    uint32_t id;
} AsyncSlotInfo;

static void collect_awaits_expr(const QudsExpr *e, AsyncSlotInfo *slots, size_t *count, size_t cap) {
    if (!e || *count >= cap) return;
    switch (e->kind) {
        case EXPR_AWAIT:
            collect_awaits_expr(e->as.await_expr.inner, slots, count, cap);
            if (*count < cap) {
                slots[*count].type = e->type;
                slots[*count].id = (uint32_t)(*count + 1);
                (*count)++;
            }
            break;
        case EXPR_UNARY: collect_awaits_expr(e->as.unary.operand, slots, count, cap); break;
        case EXPR_BINARY:
            collect_awaits_expr(e->as.binary.left, slots, count, cap);
            collect_awaits_expr(e->as.binary.right, slots, count, cap);
            break;
        case EXPR_CAST: collect_awaits_expr(e->as.cast.expr, slots, count, cap); break;
        case EXPR_FIELD: collect_awaits_expr(e->as.field.object, slots, count, cap); break;
        case EXPR_INDEX:
            collect_awaits_expr(e->as.index_expr.object, slots, count, cap);
            collect_awaits_expr(e->as.index_expr.index, slots, count, cap);
            break;
        case EXPR_CALL:
            if (e->as.call.is_method_call) collect_awaits_expr(e->as.call.method_receiver, slots, count, cap);
            for (size_t i = 0; i < e->as.call.arg_count; i++) collect_awaits_expr(e->as.call.args[i].value, slots, count, cap);
            break;
        case EXPR_INTERP:
            for (size_t i = 0; i < e->as.interp.count; i++) collect_awaits_expr(e->as.interp.parts[i], slots, count, cap);
            break;
        case EXPR_ARRAY_REPEAT:
            collect_awaits_expr(e->as.array_repeat.value, slots, count, cap);
            break;
        case EXPR_OK:
        case EXPR_ERR: collect_awaits_expr(e->as.wrap.value, slots, count, cap); break;
        default: break;
    }
}

static void collect_awaits_block(const QudsBlock *b, AsyncSlotInfo *slots, size_t *count, size_t cap) {
    for (size_t i = 0; i < b->count; i++) {
        const QudsStmt *st = b->stmts[i];
        switch (st->kind) {
            case STMT_BINDING: collect_awaits_expr(st->as.binding.init, slots, count, cap); break;
            case STMT_ASSIGN: collect_awaits_expr(st->as.assign.value, slots, count, cap); break;
            case STMT_RETURN: collect_awaits_expr(st->as.ret.value, slots, count, cap); break;
            case STMT_PRINT: collect_awaits_expr(st->as.print_stmt.value, slots, count, cap); break;
            case STMT_EXPR: collect_awaits_expr(st->as.expr_stmt.expr, slots, count, cap); break;
            default: break;
        }
    }
}

static void emit_async_func_def(Emitter *em, const QudsFuncDecl *fn) {
    QudsStrView fn_name = fn->mangled_name.len ? fn->mangled_name : fn->name;
    em->cur_func = fn;
    em->sm_sym_count = 0;

    /* Collect params and top-level bindings into stackless state-machine frame */
    const QudsStmt *sm_locals[64];
    size_t sm_local_count = 0;
    for (size_t i = 0; i < fn->param_count && em->sm_sym_count < 64; i++) {
        em->sm_sym_ids[em->sm_sym_count++] = fn->param_sym_ids[i];
    }
    if (!fn->is_expr_body) {
        for (size_t i = 0; i < fn->block_body.count; i++) {
            const QudsStmt *st = fn->block_body.stmts[i];
            if (st->kind == STMT_BINDING && !st->as.binding.resolved_as_assign &&
                sm_local_count < 64 && em->sm_sym_count < 64) {
                sm_locals[sm_local_count++] = st;
                em->sm_sym_ids[em->sm_sym_count++] = st->as.binding.sym_id;
            }
        }
    }

    AsyncSlotInfo aw_slots[64];
    size_t aw_count = 0;
    if (fn->is_expr_body) collect_awaits_expr(fn->expr_body, aw_slots, &aw_count, 64);
    else collect_awaits_block(&fn->block_body, aw_slots, &aw_count, 64);

    /* 1. State-machine frame struct */
    quds_buf_appendf(em->out, "typedef struct quds_sm_%.*s {\n    QudsAsyncFrame base;\n    QudsFuture __sub;\n",
                     (int)fn_name.len, fn_name.data);
    for (size_t i = 0; i < fn->param_count; i++) {
        quds_buf_append(em->out, "    ");
        emit_c_type(em, fn->params[i].type_ref.resolved);
        quds_buf_appendf(em->out, " quds_v_%.*s_%u;\n",
                         (int)fn->params[i].name.len, fn->params[i].name.data, fn->param_sym_ids[i]);
    }
    for (size_t i = 0; i < sm_local_count; i++) {
        const QudsStmt *st = sm_locals[i];
        quds_buf_append(em->out, "    ");
        emit_c_type(em, st->as.binding.resolved_type);
        quds_buf_appendf(em->out, " quds_v_%.*s_%u;\n",
                         (int)st->as.binding.name.len, st->as.binding.name.data, st->as.binding.sym_id);
    }
    for (size_t i = 0; i < aw_count; i++) {
        if (aw_slots[i].type.kind == TY_VOID) continue;
        quds_buf_append(em->out, "    ");
        emit_c_type(em, aw_slots[i].type);
        quds_buf_appendf(em->out, " __aw_%u;\n", aw_slots[i].id);
    }
    quds_buf_appendf(em->out, "} quds_sm_%.*s;\n", (int)fn_name.len, fn_name.data);

    /* 2. State-machine poll function */
    quds_buf_appendf(em->out, "static QudsPollStatus quds_poll_%.*s(QudsAsyncFrame *__base, void *__out) {\n"
                              "    quds_sm_%.*s *sm = (quds_sm_%.*s *)__base;\n"
                              "    (void)sm; (void)__out;\n"
                              "    for (;;) {\n"
                              "        switch (sm->base.state) {\n"
                              "        case 0:\n",
                     (int)fn_name.len, fn_name.data, (int)fn_name.len, fn_name.data, (int)fn_name.len, fn_name.data);
    em->in_async_sm = true;
    em->async_state_counter = 0;
    em->indent = 3;
    push_emit_scope(em, false);
    if (fn->is_expr_body) {
        em->hoisted_count = 0;
        hoist_exprs(em, fn->expr_body);
        if (fn->resolved_return_type.kind != TY_VOID) {
            emit_indent(em);
            quds_buf_append(em->out, "if (__out) *(");
            emit_c_type(em, fn->resolved_return_type);
            quds_buf_append(em->out, " *)__out = ");
            emit_expr_owned(em, fn->expr_body, fn->resolved_return_type);
            quds_buf_append(em->out, ";\n");
        } else {
            emit_indent(em); emit_expr(em, fn->expr_body); quds_buf_append(em->out, ";\n");
        }
        emit_indent(em); quds_buf_append(em->out, "sm->base.state = -1;\n");
        emit_indent(em); quds_buf_append(em->out, "return QUDS_POLL_READY;\n");
    } else {
        emit_block(em, &fn->block_body);
        bool ends_ret = fn->block_body.count > 0 &&
                        fn->block_body.stmts[fn->block_body.count - 1]->kind == STMT_RETURN;
        if (!ends_ret) {
            emit_indent(em); quds_buf_append(em->out, "sm->base.state = -1;\n");
            emit_indent(em); quds_buf_append(em->out, "return QUDS_POLL_READY;\n");
        }
    }
    pop_emit_scope(em, false);
    em->in_async_sm = false;
    em->sm_sym_count = 0;
    quds_buf_append(em->out, "        default:\n            return QUDS_POLL_READY;\n        }\n    }\n}\n");

    /* 3. State-machine destroy function */
    quds_buf_appendf(em->out, "static void quds_destroy_%.*s(QudsAsyncFrame *__base) {\n"
                              "    quds_sm_%.*s *sm = (quds_sm_%.*s *)__base;\n"
                              "    if (sm->__sub.frame && sm->__sub.frame->destroy) sm->__sub.frame->destroy(sm->__sub.frame);\n",
                     (int)fn_name.len, fn_name.data, (int)fn_name.len, fn_name.data, (int)fn_name.len, fn_name.data);
    for (size_t i = 0; i < fn->param_count; i++) {
        if (quds_type_needs_drop(fn->params[i].type_ref.resolved)) {
            char fname[128];
            snprintf(fname, sizeof(fname), "sm->quds_v_%.*s_%u",
                     (int)fn->params[i].name.len, fn->params[i].name.data, fn->param_sym_ids[i]);
            quds_buf_append(em->out, "    "); emit_drop_call(em->out, fn->params[i].type_ref.resolved, fname); quds_buf_append(em->out, ";\n");
        }
    }
    for (size_t i = 0; i < sm_local_count; i++) {
        const QudsStmt *st = sm_locals[i];
        if (quds_type_needs_drop(st->as.binding.resolved_type)) {
            char fname[128];
            snprintf(fname, sizeof(fname), "sm->quds_v_%.*s_%u",
                     (int)st->as.binding.name.len, st->as.binding.name.data, st->as.binding.sym_id);
            quds_buf_append(em->out, "    "); emit_drop_call(em->out, st->as.binding.resolved_type, fname); quds_buf_append(em->out, ";\n");
        }
    }
    for (size_t i = 0; i < aw_count; i++) {
        if (quds_type_needs_drop(aw_slots[i].type)) {
            char aname[64]; snprintf(aname, sizeof(aname), "sm->__aw_%u", aw_slots[i].id);
            quds_buf_append(em->out, "    "); emit_drop_call(em->out, aw_slots[i].type, aname); quds_buf_append(em->out, ";\n");
        }
    }
    quds_buf_appendf(em->out, "    quds_rt_free(sm, sizeof(quds_sm_%.*s));\n}\n", (int)fn_name.len, fn_name.data);

    /* 4. Async function constructor returning QudsFuture */
    emit_line_directive(em, fn->span);
    emit_func_signature(em, fn);
    quds_buf_appendf(em->out, " {\n    quds_sm_%.*s *sm = (quds_sm_%.*s *)quds_rt_alloc(sizeof(quds_sm_%.*s));\n"
                              "    memset(sm, 0, sizeof(quds_sm_%.*s));\n"
                              "    sm->base.state = 0;\n"
                              "    sm->base.poll = quds_poll_%.*s;\n"
                              "    sm->base.destroy = quds_destroy_%.*s;\n",
                     (int)fn_name.len, fn_name.data, (int)fn_name.len, fn_name.data,
                     (int)fn_name.len, fn_name.data, (int)fn_name.len, fn_name.data,
                     (int)fn_name.len, fn_name.data, (int)fn_name.len, fn_name.data);
    for (size_t i = 0; i < fn->param_count; i++) {
        char pname[128];
        snprintf(pname, sizeof(pname), "quds_v_%.*s_%u",
                 (int)fn->params[i].name.len, fn->params[i].name.data, fn->param_sym_ids[i]);
        quds_buf_appendf(em->out, "    sm->%s = ", pname);
        emit_retain_expr(em->out, fn->params[i].type_ref.resolved, pname);
        quds_buf_append(em->out, ";\n");
    }
    quds_buf_append(em->out, "    return (QudsFuture){ &sm->base };\n}\n\n");
    em->indent = 0;
    em->cur_func = NULL;
}

static void emit_func_def(Emitter *em, const QudsFuncDecl *fn) {
    if (fn->is_async) {
        emit_async_func_def(em, fn);
        return;
    }
    em->cur_func = fn;
    emit_line_directive(em, fn->span);
    emit_func_signature(em, fn);
    quds_buf_append(em->out, " {\n");
    em->indent = 1;
    if (fn->is_naked) {
        if (!fn->is_expr_body) emit_block(em, &fn->block_body);
        em->indent = 0;
        quds_buf_append(em->out, "}\n\n");
        em->cur_func = NULL;
        return;
    }
    push_emit_scope(em, false);

    if (em->opts.profile) {
        emit_indent(em);
        quds_buf_append(em->out, "uint64_t __q_prof_t0 = quds_prof_now_ns();\n");
    }
    if (fn->owner_class) {
        emit_indent(em);
        quds_buf_append(em->out, "(void)quds_self;\n");
        if (fn->self_sym_id != 0) {
            emit_indent(em);
            emit_c_type(em, quds_type_class(fn->owner_class));
            quds_buf_appendf(em->out, " quds_v_self_%u = quds_self; (void)quds_v_self_%u;\n",
                             fn->self_sym_id, fn->self_sym_id);
        }
    } else if (fn->owner_vclass) {
        emit_indent(em);
        quds_buf_append(em->out, "(void)quds_self;\n");
        if (fn->self_sym_id != 0) {
            emit_indent(em);
            emit_c_type(em, quds_type_vclass(fn->owner_vclass));
            quds_buf_appendf(em->out, "%s quds_v_self_%u = quds_self; (void)quds_v_self_%u;\n",
                             fn->is_prop_setter ? " *" : "", fn->self_sym_id, fn->self_sym_id);
        }
    } else if (fn->is_extension) {
        emit_indent(em);
        quds_buf_append(em->out, "(void)quds_self;\n");
        if (fn->self_sym_id != 0) {
            emit_indent(em);
            emit_c_type(em, fn->ext_receiver_type);
            quds_buf_appendf(em->out, " quds_v_self_%u = quds_self; (void)quds_v_self_%u;\n",
                             fn->self_sym_id, fn->self_sym_id);
        }
    }
    for (size_t i = 0; i < fn->param_count; i++) {
        char pname[128];
        snprintf(pname, sizeof(pname), "quds_v_%.*s_%u",
                 (int)fn->params[i].name.len, fn->params[i].name.data, fn->param_sym_ids[i]);
        emit_indent(em);
        quds_buf_appendf(em->out, "(void)%s;\n", pname);
        if (fn->params[i].is_take && quds_type_needs_drop(fn->params[i].type_ref.resolved)) {
            scope_track_var(em, pname, fn->param_sym_ids[i], fn->params[i].type_ref.resolved);
        }
    }

    if (fn->is_expr_body) {
        emit_line_directive(em, fn->expr_body->span);
        em->hoisted_count = 0;
        hoist_exprs(em, fn->expr_body);
        if (fn->resolved_return_type.kind == TY_VOID) {
            emit_indent(em); emit_expr(em, fn->expr_body); quds_buf_append(em->out, ";\n");
            pop_emit_scope(em, true);
            emit_prof_exit(em);
        } else {
            uint32_t tid = ++em->tmp_counter;
            uint32_t skip_id = 0;
            if (fn->expr_body->kind == EXPR_IDENT && !fn->expr_body->as.ident.is_mut_param &&
                !fn->expr_body->as.ident.is_field_of_self && !fn->expr_body->as.ident.is_class_field_of_self &&
                quds_type_needs_drop(fn->expr_body->type)) {
                uint32_t cand = fn->expr_body->as.ident.sym_id;
                for (size_t si = 0; si < em->scope_count && skip_id == 0; si++) {
                    const EmitScope *sc = &em->scopes[si];
                    for (size_t vi = 0; vi < sc->var_count; vi++) {
                        if (sc->vars[vi].sym_id == cand && !sc->vars[vi].moved_out) {
                            skip_id = cand;
                            break;
                        }
                    }
                }
            }
            emit_indent(em); emit_c_type(em, fn->resolved_return_type); quds_buf_appendf(em->out, " __q_ret_%u = ", tid);
            if (skip_id != 0) emit_expr_as(em, fn->expr_body, fn->resolved_return_type);
            else emit_expr_owned(em, fn->expr_body, fn->resolved_return_type);
            quds_buf_append(em->out, ";\n");
            emit_cleanup_to_depth(em, 0, skip_id);
            pop_emit_scope(em, false);
            emit_prof_exit(em);
            emit_indent(em); quds_buf_appendf(em->out, "return __q_ret_%u;\n", tid);
        }
    } else {
        emit_block(em, &fn->block_body);
        bool ends_with_term = fn->block_body.count > 0 &&
                              (fn->block_body.stmts[fn->block_body.count - 1]->kind == STMT_RETURN ||
                               fn->block_body.stmts[fn->block_body.count - 1]->kind == STMT_PANIC);
        pop_emit_scope(em, !ends_with_term);
        if (!ends_with_term) emit_prof_exit(em);
    }

    em->indent = 0;
    quds_buf_append(em->out, "}\n\n");
    em->cur_func = NULL;
}

/* =========================================================================
 * Compile-Time Tree Shaking (Reachability Analysis)
 * ========================================================================= */
typedef struct ReachSet {
    bool enabled;
    const QudsFuncDecl **funcs;
    size_t func_count;
    size_t func_cap;
    uint32_t *lambdas;
    size_t lambda_count;
    size_t lambda_cap;
} ReachSet;

static bool reach_has_func(const ReachSet *rs, const QudsFuncDecl *fn) {
    if (!rs->enabled) return true;
    for (size_t i = 0; i < rs->func_count; i++) {
        if (rs->funcs[i] == fn) return true;
    }
    return false;
}

static bool reach_has_lambda(const ReachSet *rs, uint32_t lid) {
    if (!rs->enabled) return true;
    for (size_t i = 0; i < rs->lambda_count; i++) {
        if (rs->lambdas[i] == lid) return true;
    }
    return false;
}

static void reach_mark_lambda(ReachSet *rs, uint32_t lid) {
    for (size_t i = 0; i < rs->lambda_count; i++) {
        if (rs->lambdas[i] == lid) return;
    }
    if (rs->lambda_count >= rs->lambda_cap) {
        size_t nc = rs->lambda_cap ? rs->lambda_cap * 2 : 16;
        rs->lambdas = (uint32_t *)realloc(rs->lambdas, sizeof(uint32_t) * nc);
        rs->lambda_cap = nc;
    }
    rs->lambdas[rs->lambda_count++] = lid;
}

static void reach_walk_expr(ReachSet *rs, const QudsExpr *e);
static void reach_walk_block(ReachSet *rs, const QudsBlock *blk);
static void reach_mark_func(ReachSet *rs, const QudsFuncDecl *fn);

static void reach_walk_list_elem(ReachSet *rs, const QudsListElem *el) {
    if (!el) return;
    switch (el->kind) {
        case LELEM_EXPR:
            reach_walk_expr(rs, el->expr);
            break;
        case LELEM_IF:
            reach_walk_expr(rs, el->cond);
            reach_walk_list_elem(rs, el->then_elem);
            if (el->else_elem) reach_walk_list_elem(rs, el->else_elem);
            break;
        case LELEM_FOR_RANGE:
            reach_walk_expr(rs, el->start_expr);
            reach_walk_expr(rs, el->end_expr);
            reach_walk_expr(rs, el->step_expr);
            reach_walk_list_elem(rs, el->body_elem);
            break;
        case LELEM_FOR_IN:
            reach_walk_expr(rs, el->iterable);
            reach_walk_list_elem(rs, el->body_elem);
            break;
    }
}

static void reach_walk_stmt(ReachSet *rs, const QudsStmt *s) {
    if (!s) return;
    switch (s->kind) {
        case STMT_BINDING:
            reach_walk_expr(rs, s->as.binding.init);
            break;
        case STMT_ASSIGN:
            if (s->as.assign.target && s->as.assign.target->kind == EXPR_FIELD &&
                s->as.assign.target->as.field.resolved_prop_setter) {
                reach_mark_func(rs, s->as.assign.target->as.field.resolved_prop_setter);
                if (s->as.assign.op != ASSIGN_EQ && s->as.assign.target->as.field.resolved_prop_getter) {
                    reach_mark_func(rs, s->as.assign.target->as.field.resolved_prop_getter);
                }
            }
            reach_walk_expr(rs, s->as.assign.target);
            reach_walk_expr(rs, s->as.assign.value);
            break;
        case STMT_IF:
            for (size_t i = 0; i < s->as.if_stmt.branch_count; i++) {
                reach_walk_expr(rs, s->as.if_stmt.branches[i].cond);
                reach_walk_block(rs, &s->as.if_stmt.branches[i].body);
            }
            break;
        case STMT_IF_LET:
            reach_walk_expr(rs, s->as.if_let.opt_expr);
            reach_walk_block(rs, &s->as.if_let.then_body);
            if (s->as.if_let.has_else) reach_walk_block(rs, &s->as.if_let.else_body);
            break;
        case STMT_WHEN:
            if (s->as.when_stmt.resolved_branch == 1) reach_walk_block(rs, &s->as.when_stmt.then_body);
            else if (s->as.when_stmt.resolved_branch == 2 && s->as.when_stmt.has_else) reach_walk_block(rs, &s->as.when_stmt.else_body);
            break;
        case STMT_MATCH:
            reach_walk_expr(rs, s->as.match_stmt.subject);
            for (size_t i = 0; i < s->as.match_stmt.arm_count; i++) {
                const QudsMatchArm *arm = &s->as.match_stmt.arms[i];
                reach_walk_expr(rs, arm->lit_expr);
                reach_walk_expr(rs, arm->guard_expr);
                if (arm->is_expr_body) reach_walk_expr(rs, arm->body_expr);
                else reach_walk_block(rs, &arm->body_block);
            }
            break;
        case STMT_WHILE:
            reach_walk_expr(rs, s->as.while_stmt.cond);
            reach_walk_block(rs, &s->as.while_stmt.body);
            break;
        case STMT_FOR_RANGE:
            reach_walk_expr(rs, s->as.for_range.start);
            reach_walk_expr(rs, s->as.for_range.end);
            reach_walk_expr(rs, s->as.for_range.step);
            reach_walk_block(rs, &s->as.for_range.body);
            break;
        case STMT_FOR_IN:
            reach_walk_expr(rs, s->as.for_in.iterable);
            reach_walk_block(rs, &s->as.for_in.body);
            break;
        case STMT_REPEAT:
            reach_walk_expr(rs, s->as.repeat_stmt.count);
            reach_walk_block(rs, &s->as.repeat_stmt.body);
            break;
        case STMT_RETURN:
            reach_walk_expr(rs, s->as.ret.value);
            break;
        case STMT_DEFER:
            reach_walk_block(rs, &s->as.defer_stmt.body);
            break;
        case STMT_USING_ARENA:
            reach_walk_block(rs, &s->as.using_arena.body);
            break;
        case STMT_TASK_GROUP:
            reach_walk_block(rs, &s->as.task_group.body);
            break;
        case STMT_UNSAFE:
            reach_walk_block(rs, &s->as.unsafe_stmt.body);
            break;
        case STMT_ASM:
            for (size_t i = 0; i < s->as.asm_stmt.output_count; i++) {
                reach_walk_expr(rs, s->as.asm_stmt.outputs[i].expr);
            }
            for (size_t i = 0; i < s->as.asm_stmt.input_count; i++) {
                reach_walk_expr(rs, s->as.asm_stmt.inputs[i].expr);
            }
            break;
        case STMT_TRY_CATCH:
            reach_walk_block(rs, &s->as.try_catch.try_body);
            reach_walk_block(rs, &s->as.try_catch.catch_body);
            break;
        case STMT_PRINT:
            reach_walk_expr(rs, s->as.print_stmt.value);
            break;
        case STMT_PANIC:
            reach_walk_expr(rs, s->as.panic_stmt.value);
            break;
        case STMT_EXPR:
            reach_walk_expr(rs, s->as.expr_stmt.expr);
            break;
        case STMT_BREAK:
        case STMT_CONTINUE:
            break;
    }
}

static void reach_walk_block(ReachSet *rs, const QudsBlock *blk) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) {
        reach_walk_stmt(rs, blk->stmts[i]);
    }
}

static void reach_walk_expr(ReachSet *rs, const QudsExpr *e) {
    if (!e) return;
    switch (e->kind) {
        case EXPR_INTERP:
            for (size_t i = 0; i < e->as.interp.count; i++) reach_walk_expr(rs, e->as.interp.parts[i]);
            break;
        case EXPR_LIST_LIT:
            if (e->as.list_lit.has_control_elems) {
                for (size_t i = 0; i < e->as.list_lit.elem_count; i++) reach_walk_list_elem(rs, e->as.list_lit.elems[i]);
            } else {
                for (size_t i = 0; i < e->as.list_lit.count; i++) reach_walk_expr(rs, e->as.list_lit.items[i]);
            }
            break;
        case EXPR_ARRAY_REPEAT:
            reach_walk_expr(rs, e->as.array_repeat.value);
            break;
        case EXPR_MAP_LIT:
            for (size_t i = 0; i < e->as.map_lit.count; i++) {
                reach_walk_expr(rs, e->as.map_lit.entries[i].key);
                reach_walk_expr(rs, e->as.map_lit.entries[i].value);
            }
            break;
        case EXPR_UNARY:
            reach_walk_expr(rs, e->as.unary.operand);
            if (e->as.unary.resolved_op_fn) reach_mark_func(rs, e->as.unary.resolved_op_fn);
            break;
        case EXPR_BINARY:
            reach_walk_expr(rs, e->as.binary.left);
            reach_walk_expr(rs, e->as.binary.right);
            if (e->as.binary.resolved_op_fn) reach_mark_func(rs, e->as.binary.resolved_op_fn);
            break;
        case EXPR_CAST:
            reach_walk_expr(rs, e->as.cast.expr);
            if (e->as.cast.resolved_cast_fn) reach_mark_func(rs, e->as.cast.resolved_cast_fn);
            break;
        case EXPR_CALL:
            reach_walk_expr(rs, e->as.call.callee);
            reach_walk_expr(rs, e->as.call.method_receiver);
            for (size_t i = 0; i < e->as.call.arg_count; i++) {
                reach_walk_expr(rs, e->as.call.args[i].value);
            }
            if (e->as.call.resolved_func) {
                const QudsFuncDecl *rf = e->as.call.resolved_func;
                reach_mark_func(rs, rf);
                if (e->as.call.arg_order) {
                    for (size_t p = 0; p < rf->param_count; p++) {
                        if (e->as.call.arg_order[p] < 0 && rf->params[p].default_expr) {
                            reach_walk_expr(rs, rf->params[p].default_expr);
                        }
                    }
                }
            }
            if (e->as.call.resolved_ctor) {
                const QudsValueClassDecl *vc = e->as.call.resolved_ctor;
                for (size_t f = 0; f < vc->field_count; f++) {
                    reach_walk_expr(rs, vc->fields[f].default_expr);
                }
            }
            if (e->as.call.resolved_class_ctor) {
                const QudsClassDecl *cls = e->as.call.resolved_class_ctor;
                for (const QudsClassDecl *c = cls; c != NULL; c = c->base_class) {
                    for (size_t f = 0; f < c->field_count; f++) {
                        reach_walk_expr(rs, c->fields[f].default_expr);
                    }
                }
            }
            break;
        case EXPR_FIELD:
            reach_walk_expr(rs, e->as.field.object);
            if (e->as.field.resolved_prop_getter) reach_mark_func(rs, e->as.field.resolved_prop_getter);
            break;
        case EXPR_INDEX:
            reach_walk_expr(rs, e->as.index_expr.object);
            reach_walk_expr(rs, e->as.index_expr.index);
            if (e->as.index_expr.resolved_op_fn) reach_mark_func(rs, e->as.index_expr.resolved_op_fn);
            break;
        case EXPR_IF:
            reach_walk_expr(rs, e->as.if_expr.cond);
            reach_walk_expr(rs, e->as.if_expr.then_expr);
            reach_walk_expr(rs, e->as.if_expr.else_expr);
            break;
        case EXPR_MATCH:
            reach_walk_expr(rs, e->as.match_expr.subject);
            for (size_t i = 0; i < e->as.match_expr.arm_count; i++) {
                const QudsMatchArm *arm = &e->as.match_expr.arms[i];
                reach_walk_expr(rs, arm->lit_expr);
                reach_walk_expr(rs, arm->guard_expr);
                if (arm->is_expr_body) reach_walk_expr(rs, arm->body_expr);
                else reach_walk_block(rs, &arm->body_block);
            }
            break;
        case EXPR_LAMBDA:
            reach_mark_lambda(rs, e->as.lambda.lambda_id);
            reach_walk_expr(rs, e->as.lambda.body_expr);
            break;
        case EXPR_COALESCE:
            reach_walk_expr(rs, e->as.coalesce.left);
            reach_walk_expr(rs, e->as.coalesce.right);
            break;
        case EXPR_TRY_PROP:
            reach_walk_expr(rs, e->as.try_prop.inner);
            break;
        case EXPR_TRY_ELSE:
            reach_walk_expr(rs, e->as.try_else.inner);
            reach_walk_expr(rs, e->as.try_else.fallback);
            break;
        case EXPR_OK:
        case EXPR_ERR:
            reach_walk_expr(rs, e->as.wrap.value);
            break;
        case EXPR_MOVE:
            reach_walk_expr(rs, e->as.move_expr.inner);
            break;
        case EXPR_AWAIT:
            reach_walk_expr(rs, e->as.await_expr.inner);
            break;
        case EXPR_SPAWN:
            reach_walk_expr(rs, e->as.spawn_expr.closure);
            break;
        default:
            break;
    }
}

static void reach_mark_func(ReachSet *rs, const QudsFuncDecl *fn) {
    if (!fn || fn->is_extern || fn->is_signature_only) return;
    for (size_t i = 0; i < rs->func_count; i++) {
        if (rs->funcs[i] == fn) return;
    }
    if (rs->func_count >= rs->func_cap) {
        size_t nc = rs->func_cap ? rs->func_cap * 2 : 32;
        rs->funcs = (const QudsFuncDecl **)realloc(rs->funcs, sizeof(const QudsFuncDecl *) * nc);
        rs->func_cap = nc;
    }
    rs->funcs[rs->func_count++] = fn;
    if (fn->is_expr_body) reach_walk_expr(rs, fn->expr_body);
    else reach_walk_block(rs, &fn->block_body);
}

static void compute_reachability(const QudsProgram *prog, ReachSet *rs) {
    memset(rs, 0, sizeof(*rs));
    bool has_root = false;
    for (size_t i = 0; i < prog->func_count; i++) {
        const QudsFuncDecl *fn = prog->funcs[i];
        if (fn->type_param_count != 0) continue;
        if (fn->is_export || fn->is_used || fn->section_name.len > 0 || quds_sv_eq_cstr(fn->name, "main")) {
            has_root = true;
            break;
        }
    }
    if (!has_root) {
        rs->enabled = false;
        return;
    }
    rs->enabled = true;
    /* Mark root functions (main, @export, @used, @section) */
    for (size_t i = 0; i < prog->func_count; i++) {
        const QudsFuncDecl *fn = prog->funcs[i];
        if (fn->type_param_count != 0) continue;
        if (fn->is_export || fn->is_used || fn->section_name.len > 0 || quds_sv_eq_cstr(fn->name, "main")) {
            reach_mark_func(rs, fn);
        }
    }
    /* Mark top-level constant initializers */
    for (size_t i = 0; i < prog->const_count; i++) {
        reach_walk_expr(rs, prog->consts[i]->init);
    }
    /* Mark class methods referenced by interface vtable thunks */
    for (size_t i = 0; i < prog->class_count; i++) {
        const QudsClassDecl *cls = prog->classes[i];
        for (size_t k = 0; k < cls->implements_count; k++) {
            const QudsInterfaceDecl *ifc = cls->implements_ifaces[k];
            if (!ifc) continue;
            for (size_t m = 0; m < ifc->method_count; m++) {
                const QudsFuncDecl *req = ifc->methods[m];
                for (const QudsClassDecl *c = cls; c != NULL; c = c->base_class) {
                    bool found = false;
                    for (size_t cm = 0; cm < c->method_count; cm++) {
                        if (quds_sv_eq(c->methods[cm]->name, req->name)) {
                            reach_mark_func(rs, c->methods[cm]);
                            found = true;
                            break;
                        }
                    }
                    if (found) break;
                }
            }
        }
    }
}

bool quds_codegen_c(const QudsProgram *prog, const QudsSource *src,
                    QudsCodegenOptions opts, QudsBuf *out_c) {
    Emitter em;
    memset(&em, 0, sizeof(em));
    em.prog = prog;
    em.src = src;
    em.opts = opts;
    em.out = out_c;

    ReachSet reach;
    compute_reachability(prog, &reach);

    quds_buf_append(out_c, "/* Generated by qudsc (Native Quds C11 backend) */\n");
    if (opts.freestanding) {
        quds_buf_append(out_c, "#ifndef QUDS_FREESTANDING\n#define QUDS_FREESTANDING 1\n#endif\n");
    }
    quds_buf_append(out_c, "#include \"quds_rt.h\"\n");
    quds_buf_append(out_c,
                    "#if defined(_WIN32)\n"
                    "#define QUDS_CALLCONV_STDCALL __stdcall\n"
                    "#else\n"
                    "#define QUDS_CALLCONV_STDCALL\n"
                    "#endif\n"
                    "#if (defined(__GNUC__) || defined(__clang__)) && !defined(__wasm__)\n"
                    "#define QUDS_CALLCONV_WIN64 __attribute__((ms_abi))\n"
                    "#define QUDS_CALLCONV_SYSV64 __attribute__((sysv_abi))\n"
                    "#else\n"
                    "#define QUDS_CALLCONV_WIN64\n"
                    "#define QUDS_CALLCONV_SYSV64\n"
                    "#endif\n"
                    "#if defined(__GNUC__) || defined(__clang__)\n"
                    "#define QUDS_ASM_STR2(x) #x\n"
                    "#define QUDS_ASM_STR(x) QUDS_ASM_STR2(x)\n"
                    "#define QUDS_ASM_SYM(name) __asm__(QUDS_ASM_STR(__USER_LABEL_PREFIX__) name)\n"
                    "#else\n"
                    "#define QUDS_ASM_SYM(name)\n"
                    "#endif\n");
    /* Extern "C" headers */
    for (size_t e = 0; e < prog->extern_count; e++) {
        if (prog->externs[e]->header.len > 0) {
            QudsStrView h = prog->externs[e]->header;
            if (quds_sv_eq_cstr(h, "quds_rt.h") || quds_sv_eq_cstr(h, "\"quds_rt.h\"")) continue;
            bool is_math_h = quds_sv_eq_cstr(h, "<math.h>") || quds_sv_eq_cstr(h, "math.h");
            if (is_math_h) quds_buf_append(out_c, "#ifndef QUDS_WASM\n");
            if (h.data[0] == '<' || h.data[0] == '"') quds_buf_appendf(out_c, "#include %.*s\n", (int)h.len, h.data);
            else quds_buf_appendf(out_c, "#include \"%.*s\"\n", (int)h.len, h.data);
            if (is_math_h) quds_buf_append(out_c, "#endif\n");
        }
    }
    quds_buf_push_char(out_c, '\n');

    /* 1. Forward typedefs for heap classes, value classes/unions, sealed ADTs, Optionals, Results, Lists, Maps & Channels */
    for (size_t i = 0; i < prog->class_count; i++) {
        QudsStrView cn = prog->classes[i]->name;
        quds_buf_appendf(out_c, "typedef struct quds_cls_%.*s quds_cls_%.*s;\n", (int)cn.len, cn.data, (int)cn.len, cn.data);
    }
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (prog->vclasses[i]->type_param_count != 0) continue;
        QudsStrView vn = prog->vclasses[i]->name;
        const char *kw = prog->vclasses[i]->is_union ? "union" : "struct";
        quds_buf_appendf(out_c, "typedef %s quds_t_%.*s quds_t_%.*s;\n", kw, (int)vn.len, vn.data, (int)vn.len, vn.data);
    }
    for (size_t i = 0; i < prog->mono_vclass_count; i++) {
        QudsStrView vn = prog->mono_vclasses[i]->mangled_name;
        const char *kw = prog->mono_vclasses[i]->is_union ? "union" : "struct";
        quds_buf_appendf(out_c, "typedef %s quds_t_%.*s quds_t_%.*s;\n", kw, (int)vn.len, vn.data, (int)vn.len, vn.data);
    }
    for (size_t i = 0; i < prog->sealed_count; i++) {
        QudsStrView sn = prog->sealeds[i]->name;
        quds_buf_appendf(out_c, "typedef struct quds_sd_%.*s quds_sd_%.*s;\n", (int)sn.len, sn.data, (int)sn.len, sn.data);
    }
    for (size_t i = 0; i < prog->mono_opt_count; i++) {
        QudsBuf m; quds_buf_init(&m); quds_type_mangle(prog->mono_optionals[i], &m);
        quds_buf_appendf(out_c, "typedef struct quds_%s quds_%s;\n", m.data, m.data);
        quds_buf_free(&m);
    }
    for (size_t i = 0; i < prog->mono_res_count; i++) {
        QudsBuf m; quds_buf_init(&m); quds_type_mangle(prog->mono_results[i], &m);
        quds_buf_appendf(out_c, "typedef struct quds_%s quds_%s;\n", m.data, m.data);
        quds_buf_free(&m);
    }
    for (size_t i = 0; i < prog->mono_list_count; i++) {
        QudsBuf m; quds_buf_init(&m); quds_type_mangle(prog->mono_lists[i], &m);
        quds_buf_appendf(out_c, "typedef struct quds_%s { struct quds_data_%s *ptr; } quds_%s;\n", m.data, m.data, m.data);
        quds_buf_free(&m);
    }
    for (size_t i = 0; i < prog->mono_map_count; i++) {
        QudsBuf m; quds_buf_init(&m); quds_type_mangle(prog->mono_maps[i], &m);
        quds_buf_appendf(out_c, "typedef struct quds_%s { struct quds_data_%s *ptr; } quds_%s;\n", m.data, m.data, m.data);
        quds_buf_free(&m);
    }
    if (prog->mono_chan_count > 0) {
        quds_buf_append(out_c, "#ifndef QUDS_FREESTANDING\n");
        for (size_t i = 0; i < prog->mono_chan_count; i++) {
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(prog->mono_channels[i], &m);
            quds_buf_appendf(out_c, "typedef struct quds_%s { QudsGenChan ch; } quds_%s;\n", m.data, m.data);
            quds_buf_free(&m);
        }
        quds_buf_append(out_c, "#endif\n");
    }
    quds_buf_push_char(out_c, '\n');

    /* 2. Interfaces (fat pointers first), Raw C Function Pointers, Closure function-type structs, then Interface vtables */
    for (size_t i = 0; i < prog->iface_count; i++) emit_interface_fwd(out_c, prog->interfaces[i]);
    for (size_t i = 0; i < prog->mono_cfn_type_count; i++) emit_cfn_type_def(out_c, prog->mono_cfn_types[i]);
    for (size_t i = 0; i < prog->mono_fn_type_count; i++) emit_func_type_def(out_c, prog->mono_func_types[i]);
    for (size_t i = 0; i < prog->iface_count; i++) emit_interface_vtable(out_c, prog->interfaces[i]);

    bool *arr_emitted = prog->mono_array_count ? (bool *)calloc(prog->mono_array_count, sizeof(bool)) : NULL;
    for (size_t i = 0; i < prog->mono_array_count; i++) {
        if (!array_leaf_needs_user_defs(prog->mono_arrays[i])) {
            emit_mono_array_struct(out_c, prog->mono_arrays[i]);
            emit_mono_array_fwd(out_c, prog->mono_arrays[i]);
            arr_emitted[i] = true;
        }
    }
    bool *slice_emitted = prog->mono_slice_count ? (bool *)calloc(prog->mono_slice_count, sizeof(bool)) : NULL;
    for (size_t i = 0; i < prog->mono_slice_count; i++) {
        if (!array_leaf_needs_user_defs(*prog->mono_slices[i].elem)) {
            emit_mono_slice_struct(out_c, prog->mono_slices[i]);
            emit_mono_slice_fwd(out_c, prog->mono_slices[i]);
            slice_emitted[i] = true;
        }
    }
    if (prog->mono_array_count > 0 || prog->mono_slice_count > 0) quds_buf_push_char(out_c, '\n');

    /* 2b. Plain & @flags Enums (tag-only, needed by value classes that hold enum fields) */
    for (size_t i = 0; i < prog->sealed_count; i++) {
        if (prog->sealeds[i]->is_enum) emit_sealed_def(&em, prog->sealeds[i]);
    }

    /* 3. Value classes & Unions (interleaving arrays of each value class once defined) */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (prog->vclasses[i]->type_param_count != 0) continue;
        emit_vclass_struct(&em, prog->vclasses[i]);
        bool progress = true;
        while (progress) {
            progress = false;
            for (size_t a = 0; a < prog->mono_array_count; a++) {
                if (arr_emitted[a]) continue;
                QudsType elem = *prog->mono_arrays[a].elem;
                bool ready = false;
                if (elem.kind == TY_VALUE_CLASS && elem.vclass == prog->vclasses[i]) {
                    ready = true;
                } else if (elem.kind == TY_ARRAY) {
                    for (size_t b = 0; b < prog->mono_array_count; b++) {
                        if (arr_emitted[b] && quds_type_eq(prog->mono_arrays[b], elem)) { ready = true; break; }
                    }
                }
                if (ready) {
                    emit_mono_array_struct(out_c, prog->mono_arrays[a]);
                    emit_mono_array_fwd(out_c, prog->mono_arrays[a]);
                    arr_emitted[a] = true;
                    progress = true;
                }
            }
        }
    }
    for (size_t i = 0; i < prog->mono_vclass_count; i++) {
        emit_vclass_struct(&em, prog->mono_vclasses[i]);
        bool progress = true;
        while (progress) {
            progress = false;
            for (size_t a = 0; a < prog->mono_array_count; a++) {
                if (arr_emitted[a]) continue;
                QudsType elem = *prog->mono_arrays[a].elem;
                bool ready = false;
                if (elem.kind == TY_VALUE_CLASS && elem.vclass == prog->mono_vclasses[i]) {
                    ready = true;
                } else if (elem.kind == TY_ARRAY) {
                    for (size_t b = 0; b < prog->mono_array_count; b++) {
                        if (arr_emitted[b] && quds_type_eq(prog->mono_arrays[b], elem)) { ready = true; break; }
                    }
                }
                if (ready) {
                    emit_mono_array_struct(out_c, prog->mono_arrays[a]);
                    emit_mono_array_fwd(out_c, prog->mono_arrays[a]);
                    arr_emitted[a] = true;
                    progress = true;
                }
            }
        }
    }

    /* Forward declarations for value class & class retain helpers */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (prog->vclasses[i]->type_param_count != 0) continue;
        QudsStrView vn = prog->vclasses[i]->name;
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED quds_t_%.*s quds_retain_v_%.*s(quds_t_%.*s v);\n", (int)vn.len, vn.data, (int)vn.len, vn.data, (int)vn.len, vn.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_drop_v_%.*s(quds_t_%.*s v);\n", (int)vn.len, vn.data, (int)vn.len, vn.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED bool quds_eq_%.*s(quds_t_%.*s a, quds_t_%.*s b);\n", (int)vn.len, vn.data, (int)vn.len, vn.data, (int)vn.len, vn.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_write_v_%.*s(quds_t_%.*s v);\n", (int)vn.len, vn.data, (int)vn.len, vn.data);
    }
    for (size_t i = 0; i < prog->mono_vclass_count; i++) {
        QudsStrView vn = prog->mono_vclasses[i]->mangled_name;
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED quds_t_%.*s quds_retain_v_%.*s(quds_t_%.*s v);\n", (int)vn.len, vn.data, (int)vn.len, vn.data, (int)vn.len, vn.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_drop_v_%.*s(quds_t_%.*s v);\n", (int)vn.len, vn.data, (int)vn.len, vn.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED bool quds_eq_%.*s(quds_t_%.*s a, quds_t_%.*s b);\n", (int)vn.len, vn.data, (int)vn.len, vn.data, (int)vn.len, vn.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_write_v_%.*s(quds_t_%.*s v);\n", (int)vn.len, vn.data, (int)vn.len, vn.data);
    }
    for (size_t i = 0; i < prog->class_count; i++) {
        QudsStrView cn = prog->classes[i]->name;
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED quds_cls_%.*s *quds_retain_cls_%.*s(quds_cls_%.*s *p);\n", (int)cn.len, cn.data, (int)cn.len, cn.data, (int)cn.len, cn.data);
    }
    for (size_t i = 0; i < prog->mono_list_count; i++) {
        QudsBuf m; quds_buf_init(&m); quds_type_mangle(prog->mono_lists[i], &m);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s v);\n", m.data, m.data, m.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s v);\n", m.data, m.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED bool quds_eq_%s(quds_%s a, quds_%s b);\n", m.data, m.data, m.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v);\n", m.data, m.data);
        quds_buf_free(&m);
    }
    for (size_t i = 0; i < prog->mono_map_count; i++) {
        QudsBuf m; quds_buf_init(&m); quds_type_mangle(prog->mono_maps[i], &m);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s v);\n", m.data, m.data, m.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s v);\n", m.data, m.data);
        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_write_%s(quds_%s v);\n", m.data, m.data);
        quds_buf_free(&m);
    }
    if (prog->mono_chan_count > 0) {
        quds_buf_append(out_c, "#ifndef QUDS_FREESTANDING\n");
        for (size_t i = 0; i < prog->mono_chan_count; i++) {
            QudsBuf m; quds_buf_init(&m); quds_type_mangle(prog->mono_channels[i], &m);
            quds_buf_appendf(out_c, "static inline QUDS_UNUSED quds_%s quds_retain_%s(quds_%s c);\n", m.data, m.data, m.data);
            quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_drop_%s(quds_%s c);\n", m.data, m.data);
            quds_buf_free(&m);
        }
        quds_buf_append(out_c, "#endif\n");
    }
    quds_buf_push_char(out_c, '\n');

    /* 4. Sealed ADTs & Monomorphized Optionals, Results, Lists, Maps, Channels & Remaining Arrays */
    for (size_t i = 0; i < prog->sealed_count; i++) {
        if (!prog->sealeds[i]->is_enum) emit_sealed_def(&em, prog->sealeds[i]);
    }
    for (size_t i = 0; i < prog->mono_opt_count; i++) emit_mono_optional_def(out_c, prog->mono_optionals[i]);
    emit_enum_conversions(out_c, prog);
    for (size_t i = 0; i < prog->mono_res_count; i++) emit_mono_result_def(out_c, prog->mono_results[i]);
    for (size_t i = 0; i < prog->mono_list_count; i++) emit_mono_list_def(out_c, prog, prog->mono_lists[i]);
    for (size_t i = 0; i < prog->mono_map_count; i++) emit_mono_map_def(out_c, prog, prog->mono_maps[i]);
    for (size_t i = 0; i < prog->mono_chan_count; i++) emit_mono_channel_def(out_c, prog->mono_channels[i]);
    for (size_t i = 0; i < prog->mono_array_count; i++) {
        if (!arr_emitted[i]) {
            emit_mono_array_struct(out_c, prog->mono_arrays[i]);
            emit_mono_array_fwd(out_c, prog->mono_arrays[i]);
            arr_emitted[i] = true;
        }
    }
    free(arr_emitted);
    for (size_t i = 0; i < prog->mono_slice_count; i++) {
        if (!slice_emitted[i]) {
            emit_mono_slice_struct(out_c, prog->mono_slices[i]);
            emit_mono_slice_fwd(out_c, prog->mono_slices[i]);
            slice_emitted[i] = true;
        }
    }
    free(slice_emitted);

    /* 4b. Headerless extern "C" direct C-ABI prototypes */
    {
        bool any_ext = false;
        for (size_t e = 0; e < prog->extern_count; e++) {
            if (prog->externs[e]->header.len > 0) continue;
            for (size_t f = 0; f < prog->externs[e]->func_count; f++) {
                const QudsFuncDecl *fn = prog->externs[e]->funcs[f];
                QudsStrView cname = fn->link_name.len ? fn->link_name : fn->name;
                any_ext = true;
                quds_buf_append(out_c, "__extension__ extern ");
                format_c_type(fn->resolved_return_type, out_c);
                quds_buf_appendf(out_c, " %squds_ext_m%u_%.*s(", callconv_c_macro(fn->callconv), fn->mod_id, (int)fn->name.len, fn->name.data);
                if (fn->param_count == 0) {
                    quds_buf_append(out_c, "void");
                } else {
                    for (size_t p = 0; p < fn->param_count; p++) {
                        if (p > 0) quds_buf_append(out_c, ", ");
                        format_c_type(fn->params[p].type_ref.resolved, out_c);
                        if (fn->params[p].is_mut) quds_buf_append(out_c, " *");
                    }
                }
                quds_buf_append(out_c, ") QUDS_ASM_SYM(");
                emit_escaped_c_str(out_c, cname.data, cname.len);
                quds_buf_append(out_c, ");\n");
            }
        }
        if (any_ext) quds_buf_push_char(out_c, '\n');
    }

    /* 5. Heap class structs, tracers, destructors, constructors */
    for (size_t i = 0; i < prog->class_count; i++) emit_class_def(&em, prog->classes[i]);

    /* 6. Value class, Fixed-size array & Slice helpers */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (prog->vclasses[i]->type_param_count == 0) emit_vclass_helpers(&em, prog->vclasses[i]);
    }
    for (size_t i = 0; i < prog->mono_vclass_count; i++) emit_vclass_helpers(&em, prog->mono_vclasses[i]);
    for (size_t i = 0; i < prog->mono_array_count; i++) emit_mono_array_helpers(out_c, prog->mono_arrays[i]);
    for (size_t i = 0; i < prog->mono_slice_count; i++) emit_mono_slice_helpers(out_c, prog->mono_slices[i]);

    /* 7. Top-level constants and static mutable storage */
    for (size_t i = 0; i < prog->const_count; i++) {
        const QudsConstDecl *cd = prog->consts[i];
        if (cd->is_static_assert) {
            if (cd->init && cd->init->kind == EXPR_CALL && cd->init->as.call.builtin_method == BM_STATIC_ASSERT_C) {
                emit_static_assert_c(&em, cd->init);
                quds_buf_append(out_c, ";\n");
            }
            continue;
        }
        if (!cd->is_export) quds_buf_append(out_c, "static QUDS_UNUSED ");
        if (cd->is_used) quds_buf_append(out_c, "QUDS_USED ");
        if (cd->section_name.len > 0) {
            quds_buf_append(out_c, "QUDS_SECTION(");
            emit_escaped_c_str(out_c, cd->section_name.data, cd->section_name.len);
            quds_buf_append(out_c, ") ");
        }
        if (cd->align_bytes > 0) {
            quds_buf_appendf(out_c, "_Alignas(%zu) ", cd->align_bytes);
        }
        if (!cd->is_static_var) {
            quds_buf_append(out_c, "const ");
        }
        emit_c_type(&em, cd->resolved_type);
        if (cd->is_export) {
            QudsStrView ename = cd->export_name.len ? cd->export_name : cd->name;
            quds_buf_appendf(out_c, " %.*s", (int)ename.len, ename.data);
        } else {
            quds_buf_appendf(out_c, " quds_v_%.*s_%u", (int)cd->name.len, cd->name.data, cd->sym_id);
        }
        if (cd->is_static_var && (is_zero_const_expr(cd->init) || cd->init->kind == EXPR_NULL) && cd->section_name.len == 0) {
            quds_buf_append(out_c, ";\n");
        } else {
            quds_buf_append(out_c, " = ");
            emit_static_init_expr(&em, cd->init);
            quds_buf_append(out_c, ";\n");
        }
    }
    if (prog->const_count > 0) quds_buf_push_char(out_c, '\n');

    /* 8. Forward declarations for reachable concrete methods, casts & functions */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (prog->vclasses[i]->type_param_count != 0) continue;
        for (size_t c = 0; c < prog->vclasses[i]->cast_count; c++) {
            if (!reach_has_func(&reach, prog->vclasses[i]->casts[c])) continue;
            emit_func_signature(&em, prog->vclasses[i]->casts[c]); quds_buf_append(out_c, ";\n");
        }
        for (size_t m = 0; m < prog->vclasses[i]->method_count; m++) {
            if (!reach_has_func(&reach, prog->vclasses[i]->methods[m])) continue;
            emit_func_signature(&em, prog->vclasses[i]->methods[m]); quds_buf_append(out_c, ";\n");
        }
        for (size_t s = 0; s < prog->vclasses[i]->static_method_count; s++) {
            if (!reach_has_func(&reach, prog->vclasses[i]->static_methods[s])) continue;
            emit_func_signature(&em, prog->vclasses[i]->static_methods[s]); quds_buf_append(out_c, ";\n");
        }
    }
    for (size_t i = 0; i < prog->mono_vclass_count; i++) {
        for (size_t c = 0; c < prog->mono_vclasses[i]->cast_count; c++) {
            if (!reach_has_func(&reach, prog->mono_vclasses[i]->casts[c])) continue;
            emit_func_signature(&em, prog->mono_vclasses[i]->casts[c]); quds_buf_append(out_c, ";\n");
        }
        for (size_t m = 0; m < prog->mono_vclasses[i]->method_count; m++) {
            if (!reach_has_func(&reach, prog->mono_vclasses[i]->methods[m])) continue;
            emit_func_signature(&em, prog->mono_vclasses[i]->methods[m]); quds_buf_append(out_c, ";\n");
        }
        for (size_t s = 0; s < prog->mono_vclasses[i]->static_method_count; s++) {
            if (!reach_has_func(&reach, prog->mono_vclasses[i]->static_methods[s])) continue;
            emit_func_signature(&em, prog->mono_vclasses[i]->static_methods[s]); quds_buf_append(out_c, ";\n");
        }
    }
    for (size_t i = 0; i < prog->class_count; i++) {
        for (size_t c = 0; c < prog->classes[i]->cast_count; c++) {
            if (!reach_has_func(&reach, prog->classes[i]->casts[c])) continue;
            emit_func_signature(&em, prog->classes[i]->casts[c]); quds_buf_append(out_c, ";\n");
        }
        for (size_t m = 0; m < prog->classes[i]->method_count; m++) {
            if (!reach_has_func(&reach, prog->classes[i]->methods[m])) continue;
            emit_func_signature(&em, prog->classes[i]->methods[m]); quds_buf_append(out_c, ";\n");
        }
        for (size_t s = 0; s < prog->classes[i]->static_method_count; s++) {
            if (!reach_has_func(&reach, prog->classes[i]->static_methods[s])) continue;
            emit_func_signature(&em, prog->classes[i]->static_methods[s]); quds_buf_append(out_c, ";\n");
        }
    }
    for (size_t i = 0; i < prog->extend_count; i++) {
        for (size_t c = 0; c < prog->extends[i]->cast_count; c++) {
            if (!reach_has_func(&reach, prog->extends[i]->casts[c])) continue;
            emit_func_signature(&em, prog->extends[i]->casts[c]); quds_buf_append(out_c, ";\n");
        }
        for (size_t m = 0; m < prog->extends[i]->method_count; m++) {
            if (!reach_has_func(&reach, prog->extends[i]->methods[m])) continue;
            emit_func_signature(&em, prog->extends[i]->methods[m]); quds_buf_append(out_c, ";\n");
        }
    }
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->type_param_count != 0) continue;
        if (!reach_has_func(&reach, prog->funcs[i])) continue;
        emit_func_signature(&em, prog->funcs[i]); quds_buf_append(out_c, ";\n");
    }
    for (size_t i = 0; i < prog->mono_func_count; i++) {
        if (!reach_has_func(&reach, prog->mono_funcs[i])) continue;
        emit_func_signature(&em, prog->mono_funcs[i]); quds_buf_append(out_c, ";\n");
    }
    quds_buf_push_char(out_c, '\n');

    /* 9. Interface vtable thunks & reachable lifted lambdas */
    for (size_t i = 0; i < prog->class_count; i++) emit_class_interface_vtables(&em, prog->classes[i]);
    for (size_t i = 0; i < prog->lambda_count; i++) {
        if (!reach_has_lambda(&reach, prog->lambdas[i]->as.lambda.lambda_id)) continue;
        emit_lambda_def(&em, prog->lambdas[i]);
    }

    /* 10. Reachable method, cast & function bodies (tree-shaken) */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        if (prog->vclasses[i]->type_param_count != 0) continue;
        for (size_t c = 0; c < prog->vclasses[i]->cast_count; c++) {
            if (!reach_has_func(&reach, prog->vclasses[i]->casts[c])) continue;
            emit_func_def(&em, prog->vclasses[i]->casts[c]);
        }
        for (size_t m = 0; m < prog->vclasses[i]->method_count; m++) {
            if (!reach_has_func(&reach, prog->vclasses[i]->methods[m])) continue;
            emit_func_def(&em, prog->vclasses[i]->methods[m]);
        }
        for (size_t s = 0; s < prog->vclasses[i]->static_method_count; s++) {
            if (!reach_has_func(&reach, prog->vclasses[i]->static_methods[s])) continue;
            emit_func_def(&em, prog->vclasses[i]->static_methods[s]);
        }
    }
    for (size_t i = 0; i < prog->mono_vclass_count; i++) {
        for (size_t c = 0; c < prog->mono_vclasses[i]->cast_count; c++) {
            if (!reach_has_func(&reach, prog->mono_vclasses[i]->casts[c])) continue;
            emit_func_def(&em, prog->mono_vclasses[i]->casts[c]);
        }
        for (size_t m = 0; m < prog->mono_vclasses[i]->method_count; m++) {
            if (!reach_has_func(&reach, prog->mono_vclasses[i]->methods[m])) continue;
            emit_func_def(&em, prog->mono_vclasses[i]->methods[m]);
        }
        for (size_t s = 0; s < prog->mono_vclasses[i]->static_method_count; s++) {
            if (!reach_has_func(&reach, prog->mono_vclasses[i]->static_methods[s])) continue;
            emit_func_def(&em, prog->mono_vclasses[i]->static_methods[s]);
        }
    }
    for (size_t i = 0; i < prog->class_count; i++) {
        for (size_t c = 0; c < prog->classes[i]->cast_count; c++) {
            if (!reach_has_func(&reach, prog->classes[i]->casts[c])) continue;
            emit_func_def(&em, prog->classes[i]->casts[c]);
        }
        for (size_t m = 0; m < prog->classes[i]->method_count; m++) {
            if (!reach_has_func(&reach, prog->classes[i]->methods[m])) continue;
            emit_func_def(&em, prog->classes[i]->methods[m]);
        }
        for (size_t s = 0; s < prog->classes[i]->static_method_count; s++) {
            if (!reach_has_func(&reach, prog->classes[i]->static_methods[s])) continue;
            emit_func_def(&em, prog->classes[i]->static_methods[s]);
        }
    }
    for (size_t i = 0; i < prog->extend_count; i++) {
        for (size_t c = 0; c < prog->extends[i]->cast_count; c++) {
            if (!reach_has_func(&reach, prog->extends[i]->casts[c])) continue;
            emit_func_def(&em, prog->extends[i]->casts[c]);
        }
        for (size_t m = 0; m < prog->extends[i]->method_count; m++) {
            if (!reach_has_func(&reach, prog->extends[i]->methods[m])) continue;
            emit_func_def(&em, prog->extends[i]->methods[m]);
        }
    }
    const QudsFuncDecl *main_fn = NULL;
    for (size_t i = 0; i < prog->func_count; i++) {
        if (prog->funcs[i]->type_param_count != 0) continue;
        if (!reach_has_func(&reach, prog->funcs[i])) continue;
        emit_func_def(&em, prog->funcs[i]);
        if (quds_sv_eq_cstr(prog->funcs[i]->name, "main")) main_fn = prog->funcs[i];
    }
    for (size_t i = 0; i < prog->mono_func_count; i++) {
        if (!reach_has_func(&reach, prog->mono_funcs[i])) continue;
        emit_func_def(&em, prog->mono_funcs[i]);
    }

    /* 11. C entry point */
    if (main_fn && !opts.freestanding && !opts.no_main) {
        quds_buf_append(out_c,
                        "#ifdef QUDS_WASM\n"
                        "QUDS_EXPORT(\"main\") int main(void) {\n"
                        "#else\n"
                        "int main(int argc, char **argv) {\n"
                        "    quds_rt_init_args(argc, argv);\n"
                        "#endif\n");
        if (opts.cycle_check_off) quds_buf_append(out_c, "    quds_orc_set_enabled(false);\n");
        if (quds_type_is_int(main_fn->resolved_return_type)) {
            quds_buf_append(out_c, "    int _rc = (int)quds_fn_main();\n");
            for (size_t i = 0; i < prog->const_count; i++) {
                const QudsConstDecl *cd = prog->consts[i];
                if (cd->is_static_var && quds_type_needs_drop(cd->resolved_type)) {
                    char vname[160];
                    if (cd->is_export) {
                        QudsStrView ename = cd->export_name.len ? cd->export_name : cd->name;
                        snprintf(vname, sizeof(vname), "%.*s", (int)ename.len, ename.data);
                    } else {
                        snprintf(vname, sizeof(vname), "quds_v_%.*s_%u", (int)cd->name.len, cd->name.data, cd->sym_id);
                    }
                    quds_buf_append(out_c, "    ");
                    emit_drop_call(out_c, cd->resolved_type, vname);
                    quds_buf_append(out_c, ";\n");
                }
            }
            if (!opts.cycle_check_off) quds_buf_append(out_c, "    quds_orc_collect();\n");
            if (opts.profile) quds_buf_append(out_c, "    quds_prof_dump();\n");
            if (opts.leak_check) quds_buf_append(out_c, "    quds_rt_assert_no_leaks();\n");
            quds_buf_append(out_c, "    return _rc;\n");
        } else {
            quds_buf_append(out_c, "    quds_fn_main();\n");
            for (size_t i = 0; i < prog->const_count; i++) {
                const QudsConstDecl *cd = prog->consts[i];
                if (cd->is_static_var && quds_type_needs_drop(cd->resolved_type)) {
                    char vname[160];
                    if (cd->is_export) {
                        QudsStrView ename = cd->export_name.len ? cd->export_name : cd->name;
                        snprintf(vname, sizeof(vname), "%.*s", (int)ename.len, ename.data);
                    } else {
                        snprintf(vname, sizeof(vname), "quds_v_%.*s_%u", (int)cd->name.len, cd->name.data, cd->sym_id);
                    }
                    quds_buf_append(out_c, "    ");
                    emit_drop_call(out_c, cd->resolved_type, vname);
                    quds_buf_append(out_c, ";\n");
                }
            }
            if (!opts.cycle_check_off) quds_buf_append(out_c, "    quds_orc_collect();\n");
            if (opts.profile) quds_buf_append(out_c, "    quds_prof_dump();\n");
            if (opts.leak_check) quds_buf_append(out_c, "    quds_rt_assert_no_leaks();\n");
            quds_buf_append(out_c, "    return 0;\n");
        }
        quds_buf_append(out_c, "}\n");
    } else if (main_fn && !opts.freestanding && opts.no_main) {
        quds_buf_append(out_c, "QUDS_EXPORT(\"quds_main\") void quds_main(void) {\n");
        if (opts.cycle_check_off) quds_buf_append(out_c, "    quds_orc_set_enabled(false);\n");
        quds_buf_append(out_c,
                        "    quds_fn_main();\n"
                        "}\n");
    }

    free(reach.funcs);
    free(reach.lambdas);
    free(em.scopes);
    free(em.hoisted);
    return true;
}
