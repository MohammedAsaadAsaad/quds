#include "codegen_c.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

typedef struct Emitter {
    const QudsProgram *prog;
    const QudsSource *src;
    QudsCodegenOptions opts;
    QudsBuf *out;
    int indent;
    uint32_t tmp_counter;
} Emitter;

static void emit_indent(Emitter *em) {
    for (int i = 0; i < em->indent; i++) {
        quds_buf_append(em->out, "    ");
    }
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
                if (c < 0x20) {
                    quds_buf_appendf(out, "\\x%02x", c);
                } else {
                    quds_buf_push_char(out, (char)c);
                }
                break;
        }
    }
    quds_buf_push_char(out, '"');
}

static void emit_line_directive(Emitter *em, QudsSpan span) {
    if (!em->opts.emit_line_directives || span.line == 0) {
        return;
    }
    const char *fname = (em->src && em->src->filename) ? em->src->filename : "<quds>";
    quds_buf_appendf(em->out, "#line %u ", span.line);
    emit_escaped_c_str(em->out, fname, strlen(fname));
    quds_buf_push_char(em->out, '\n');
}

static void emit_c_type(Emitter *em, QudsType t) {
    switch (t.kind) {
        case TY_VOID: quds_buf_append(em->out, "void"); break;
        case TY_BOOL: quds_buf_append(em->out, "bool"); break;
        case TY_I8: quds_buf_append(em->out, "int8_t"); break;
        case TY_I16: quds_buf_append(em->out, "int16_t"); break;
        case TY_I32: quds_buf_append(em->out, "int32_t"); break;
        case TY_I64: quds_buf_append(em->out, "int64_t"); break;
        case TY_U8: quds_buf_append(em->out, "uint8_t"); break;
        case TY_U16: quds_buf_append(em->out, "uint16_t"); break;
        case TY_U32: quds_buf_append(em->out, "uint32_t"); break;
        case TY_U64: quds_buf_append(em->out, "uint64_t"); break;
        case TY_ISIZE: quds_buf_append(em->out, "ptrdiff_t"); break;
        case TY_USIZE: quds_buf_append(em->out, "size_t"); break;
        case TY_F32: quds_buf_append(em->out, "float"); break;
        case TY_F64: quds_buf_append(em->out, "double"); break;
        case TY_STRING: quds_buf_append(em->out, "QudsString"); break;
        case TY_VALUE_CLASS:
            quds_buf_appendf(em->out, "quds_t_%.*s",
                             (int)t.vclass->name.len, t.vclass->name.data);
            break;
        default:
            quds_buf_append(em->out, "int64_t");
            break;
    }
}

static void emit_expr(Emitter *em, const QudsExpr *e);

static void emit_write_call(Emitter *em, QudsType t, const char *val_expr) {
    if (quds_type_is_signed_int(t)) {
        quds_buf_appendf(em->out, "quds_write_i64((int64_t)(%s))", val_expr);
    } else if (quds_type_is_unsigned_int(t)) {
        quds_buf_appendf(em->out, "quds_write_u64((uint64_t)(%s))", val_expr);
    } else if (quds_type_is_float(t)) {
        quds_buf_appendf(em->out, "quds_write_f64((double)(%s))", val_expr);
    } else if (t.kind == TY_BOOL) {
        quds_buf_appendf(em->out, "quds_write_bool(%s)", val_expr);
    } else if (t.kind == TY_STRING) {
        quds_buf_appendf(em->out, "quds_write_str(%s)", val_expr);
    } else if (t.kind == TY_VALUE_CLASS) {
        quds_buf_appendf(em->out, "quds_write_v_%.*s(%s)",
                         (int)t.vclass->name.len, t.vclass->name.data, val_expr);
    }
}

static void emit_expr(Emitter *em, const QudsExpr *e) {
    switch (e->kind) {
        case EXPR_INT:
            if (e->type.kind == TY_U64 || e->type.kind == TY_USIZE) {
                quds_buf_appendf(em->out, "UINT64_C(%" PRIu64 ")", (uint64_t)e->as.int_val);
            } else if (e->type.kind == TY_I64 || e->type.kind == TY_ISIZE) {
                if (e->as.int_val == INT64_MIN) {
                    quds_buf_append(em->out, "INT64_MIN");
                } else {
                    quds_buf_appendf(em->out, "INT64_C(%" PRId64 ")", e->as.int_val);
                }
            } else {
                quds_buf_append(em->out, "((");
                emit_c_type(em, e->type);
                quds_buf_appendf(em->out, ")%" PRId64 "LL)", e->as.int_val);
            }
            break;
        case EXPR_FLOAT:
            if (e->type.kind == TY_F32) {
                quds_buf_appendf(em->out, "((float)%.17g)", e->as.float_val);
            } else {
                quds_buf_appendf(em->out, "%.17g", e->as.float_val);
            }
            break;
        case EXPR_BOOL:
            quds_buf_append(em->out, e->as.bool_val ? "true" : "false");
            break;
        case EXPR_STRING:
            quds_buf_append(em->out, "quds_str_lit(");
            emit_escaped_c_str(em->out, e->as.str_val.data, e->as.str_val.len);
            quds_buf_appendf(em->out, ", %" PRId64 ")", (int64_t)e->as.str_val.len);
            break;
        case EXPR_IDENT:
            if (e->as.ident.is_field_of_self) {
                quds_buf_appendf(em->out, "quds_self.qf_%.*s",
                                 (int)e->as.ident.name.len, e->as.ident.name.data);
            } else if (e->as.ident.is_mut_param) {
                quds_buf_appendf(em->out, "(*quds_v_%.*s_%u)",
                                 (int)e->as.ident.name.len, e->as.ident.name.data,
                                 e->as.ident.sym_id);
            } else {
                quds_buf_appendf(em->out, "quds_v_%.*s_%u",
                                 (int)e->as.ident.name.len, e->as.ident.name.data,
                                 e->as.ident.sym_id);
            }
            break;
        case EXPR_UNARY:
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
            QudsBinOp op = e->as.binary.op;
            QudsType lt = e->as.binary.left->type;
            if ((op == BINOP_EQ || op == BINOP_NEQ) && lt.kind == TY_STRING) {
                if (op == BINOP_NEQ) quds_buf_push_char(em->out, '!');
                quds_buf_append(em->out, "quds_str_eq(");
                emit_expr(em, e->as.binary.left);
                quds_buf_append(em->out, ", ");
                emit_expr(em, e->as.binary.right);
                quds_buf_push_char(em->out, ')');
                break;
            }
            if ((op == BINOP_LT || op == BINOP_LTE || op == BINOP_GT || op == BINOP_GTE) && lt.kind == TY_STRING) {
                quds_buf_append(em->out, "(quds_str_cmp(");
                emit_expr(em, e->as.binary.left);
                quds_buf_append(em->out, ", ");
                emit_expr(em, e->as.binary.right);
                const char *cmp_op = (op == BINOP_LT) ? ") < 0)" :
                                     (op == BINOP_LTE) ? ") <= 0)" :
                                     (op == BINOP_GT) ? ") > 0)" : ") >= 0)";
                quds_buf_append(em->out, cmp_op);
                break;
            }
            if ((op == BINOP_EQ || op == BINOP_NEQ) && lt.kind == TY_VALUE_CLASS) {
                if (op == BINOP_NEQ) quds_buf_push_char(em->out, '!');
                quds_buf_appendf(em->out, "quds_eq_%.*s(",
                                 (int)lt.vclass->name.len, lt.vclass->name.data);
                emit_expr(em, e->as.binary.left);
                quds_buf_append(em->out, ", ");
                emit_expr(em, e->as.binary.right);
                quds_buf_push_char(em->out, ')');
                break;
            }
            if (op == BINOP_IDIV && quds_type_is_signed_int(lt)) {
                quds_buf_append(em->out, "((");
                emit_c_type(em, e->type);
                quds_buf_appendf(em->out, ")quds_idiv_i64(__FILE__, %u, (int64_t)(", e->span.line);
                emit_expr(em, e->as.binary.left);
                quds_buf_append(em->out, "), (int64_t)(");
                emit_expr(em, e->as.binary.right);
                quds_buf_append(em->out, ")))");
                break;
            }
            if (op == BINOP_MOD && quds_type_is_signed_int(lt)) {
                quds_buf_append(em->out, "((");
                emit_c_type(em, e->type);
                quds_buf_appendf(em->out, ")quds_mod_i64(__FILE__, %u, (int64_t)(", e->span.line);
                emit_expr(em, e->as.binary.left);
                quds_buf_append(em->out, "), (int64_t)(");
                emit_expr(em, e->as.binary.right);
                quds_buf_append(em->out, ")))");
                break;
            }

            const char *cop = "+";
            switch (op) {
                case BINOP_ADD: cop = "+"; break;
                case BINOP_SUB: cop = "-"; break;
                case BINOP_MUL: cop = "*"; break;
                case BINOP_DIV: cop = "/"; break;
                case BINOP_IDIV: cop = "/"; break;
                case BINOP_MOD: cop = "%"; break;
                case BINOP_EQ: cop = "=="; break;
                case BINOP_NEQ: cop = "!="; break;
                case BINOP_LT: cop = "<"; break;
                case BINOP_LTE: cop = "<="; break;
                case BINOP_GT: cop = ">"; break;
                case BINOP_GTE: cop = ">="; break;
                case BINOP_AND: cop = "&&"; break;
                case BINOP_OR: cop = "||"; break;
                case BINOP_BITAND: cop = "&"; break;
                case BINOP_BITOR: cop = "|"; break;
                case BINOP_BITXOR: cop = "^"; break;
                case BINOP_SHL: cop = "<<"; break;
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
            quds_buf_append(em->out, "((");
            emit_c_type(em, e->type);
            quds_buf_append(em->out, ")(");
            emit_expr(em, e->as.cast.expr);
            quds_buf_append(em->out, "))");
            break;
        case EXPR_FIELD:
            if (e->as.field.field_index == -2) {
                quds_buf_push_char(em->out, '(');
                emit_expr(em, e->as.field.object);
                quds_buf_append(em->out, ").byte_len");
            } else {
                quds_buf_push_char(em->out, '(');
                emit_expr(em, e->as.field.object);
                quds_buf_appendf(em->out, ").qf_%.*s",
                                 (int)e->as.field.field_name.len, e->as.field.field_name.data);
            }
            break;
        case EXPR_CALL:
            if (e->as.call.resolved_ctor != NULL) {
                QudsValueClassDecl *vc = e->as.call.resolved_ctor;
                quds_buf_appendf(em->out, "(quds_t_%.*s){", (int)vc->name.len, vc->name.data);
                for (size_t i = 0; i < vc->field_count; i++) {
                    if (i > 0) quds_buf_append(em->out, ", ");
                    quds_buf_appendf(em->out, ".qf_%.*s = ",
                                     (int)vc->fields[i].name.len, vc->fields[i].name.data);
                    int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[i] : -1;
                    if (arg_idx >= 0) {
                        emit_expr(em, e->as.call.args[arg_idx].value);
                    } else if (vc->fields[i].default_expr) {
                        emit_expr(em, vc->fields[i].default_expr);
                    } else {
                        quds_buf_append(em->out, "0");
                    }
                }
                quds_buf_push_char(em->out, '}');
            } else if (e->as.call.resolved_func != NULL) {
                QudsFuncDecl *fn = e->as.call.resolved_func;
                bool first = true;
                if (e->as.call.is_method_call) {
                    quds_buf_appendf(em->out, "quds_m_%.*s_%.*s(",
                                     (int)fn->owner_vclass->name.len, fn->owner_vclass->name.data,
                                     (int)fn->name.len, fn->name.data);
                    if (e->as.call.method_receiver) {
                        emit_expr(em, e->as.call.method_receiver);
                    } else {
                        quds_buf_append(em->out, "quds_self");
                    }
                    first = false;
                } else {
                    quds_buf_appendf(em->out, "quds_fn_%.*s(", (int)fn->name.len, fn->name.data);
                }
                for (size_t i = 0; i < fn->param_count; i++) {
                    if (!first) quds_buf_append(em->out, ", ");
                    first = false;
                    int arg_idx = e->as.call.arg_order ? e->as.call.arg_order[i] : (int)i;
                    const QudsExpr *arg_val = e->as.call.args[arg_idx].value;
                    if (fn->params[i].is_mut) {
                        if (arg_val->kind == EXPR_IDENT && arg_val->as.ident.is_mut_param) {
                            quds_buf_appendf(em->out, "quds_v_%.*s_%u",
                                             (int)arg_val->as.ident.name.len, arg_val->as.ident.name.data,
                                             arg_val->as.ident.sym_id);
                        } else {
                            quds_buf_append(em->out, "&(");
                            emit_expr(em, arg_val);
                            quds_buf_push_char(em->out, ')');
                        }
                    } else {
                        emit_expr(em, arg_val);
                    }
                }
                quds_buf_push_char(em->out, ')');
            }
            break;
        case EXPR_IF:
            quds_buf_push_char(em->out, '(');
            emit_expr(em, e->as.if_expr.cond);
            quds_buf_append(em->out, " ? ");
            emit_expr(em, e->as.if_expr.then_expr);
            quds_buf_append(em->out, " : ");
            emit_expr(em, e->as.if_expr.else_expr);
            quds_buf_push_char(em->out, ')');
            break;
    }
}

static void emit_block(Emitter *em, const QudsBlock *block);

static void emit_stmt(Emitter *em, const QudsStmt *st) {
    emit_line_directive(em, st->span);
    switch (st->kind) {
        case STMT_BINDING:
            emit_indent(em);
            if (st->as.binding.resolved_as_assign) {
                if (st->as.binding.target_is_mut_param) {
                    quds_buf_appendf(em->out, "(*quds_v_%.*s_%u) = ",
                                     (int)st->as.binding.name.len, st->as.binding.name.data,
                                     st->as.binding.sym_id);
                } else {
                    quds_buf_appendf(em->out, "quds_v_%.*s_%u = ",
                                     (int)st->as.binding.name.len, st->as.binding.name.data,
                                     st->as.binding.sym_id);
                }
                emit_expr(em, st->as.binding.init);
                quds_buf_append(em->out, ";\n");
            } else {
                if (!st->as.binding.is_var) {
                    quds_buf_append(em->out, "const ");
                }
                emit_c_type(em, st->as.binding.resolved_type);
                quds_buf_appendf(em->out, " quds_v_%.*s_%u = ",
                                 (int)st->as.binding.name.len, st->as.binding.name.data,
                                 st->as.binding.sym_id);
                emit_expr(em, st->as.binding.init);
                quds_buf_append(em->out, ";\n");
            }
            break;
        case STMT_ASSIGN: {
            emit_indent(em);
            emit_expr(em, st->as.assign.target);
            const char *op = "=";
            switch (st->as.assign.op) {
                case ASSIGN_EQ: op = "="; break;
                case ASSIGN_ADD: op = "+="; break;
                case ASSIGN_SUB: op = "-="; break;
                case ASSIGN_MUL: op = "*="; break;
                case ASSIGN_DIV: op = "/="; break;
                case ASSIGN_MOD: op = "%="; break;
            }
            quds_buf_appendf(em->out, " %s ", op);
            emit_expr(em, st->as.assign.value);
            quds_buf_append(em->out, ";\n");
            break;
        }
        case STMT_IF:
            for (size_t i = 0; i < st->as.if_stmt.branch_count; i++) {
                const QudsIfBranch *br = &st->as.if_stmt.branches[i];
                emit_indent(em);
                if (i == 0) {
                    quds_buf_append(em->out, "if ((bool)(");
                    emit_expr(em, br->cond);
                    quds_buf_append(em->out, ")) {\n");
                } else if (br->cond != NULL) {
                    quds_buf_append(em->out, "else if ((bool)(");
                    emit_expr(em, br->cond);
                    quds_buf_append(em->out, ")) {\n");
                } else {
                    quds_buf_append(em->out, "else {\n");
                }
                em->indent++;
                emit_block(em, &br->body);
                em->indent--;
                emit_indent(em);
                quds_buf_append(em->out, "}\n");
            }
            break;
        case STMT_WHILE:
            emit_indent(em);
            quds_buf_append(em->out, "while ((bool)(");
            emit_expr(em, st->as.while_stmt.cond);
            quds_buf_append(em->out, ")) {\n");
            em->indent++;
            emit_block(em, &st->as.while_stmt.body);
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
            break;
        case STMT_FOR_RANGE: {
            uint32_t id = ++em->tmp_counter;
            emit_indent(em);
            quds_buf_append(em->out, "{\n");
            em->indent++;
            emit_indent(em);
            quds_buf_appendf(em->out, "const int64_t __qs_%u = (int64_t)(", id);
            emit_expr(em, st->as.for_range.start);
            quds_buf_append(em->out, ");\n");
            emit_indent(em);
            quds_buf_appendf(em->out, "const int64_t __qe_%u = (int64_t)(", id);
            emit_expr(em, st->as.for_range.end);
            quds_buf_append(em->out, ");\n");
            emit_indent(em);
            if (st->as.for_range.step) {
                quds_buf_appendf(em->out, "const int64_t __qst_%u = (int64_t)(", id);
                emit_expr(em, st->as.for_range.step);
                quds_buf_append(em->out, ");\n");
                emit_indent(em);
                quds_buf_appendf(em->out, "quds_check_step(__FILE__, %u, __qst_%u);\n",
                                 st->as.for_range.step->span.line, id);
            } else {
                quds_buf_appendf(em->out, "const int64_t __qst_%u = (__qs_%u <= __qe_%u) ? 1 : -1;\n",
                                 id, id, id);
            }
            emit_indent(em);
            const char *pos_cmp = st->as.for_range.inclusive ? "<=" : "<";
            const char *neg_cmp = st->as.for_range.inclusive ? ">=" : ">";
            quds_buf_appendf(em->out,
                             "for (int64_t __qi_%u = __qs_%u; (__qst_%u > 0) ? (__qi_%u %s __qe_%u) : (__qi_%u %s __qe_%u); __qi_%u += __qst_%u) {\n",
                             id, id, id, id, pos_cmp, id, id, neg_cmp, id, id, id);
            em->indent++;
            emit_indent(em);
            quds_buf_appendf(em->out, "const int64_t quds_v_%.*s_%u = __qi_%u;\n",
                             (int)st->as.for_range.var_name.len, st->as.for_range.var_name.data,
                             st->as.for_range.sym_id, id);
            emit_indent(em);
            quds_buf_appendf(em->out, "(void)quds_v_%.*s_%u;\n",
                             (int)st->as.for_range.var_name.len, st->as.for_range.var_name.data,
                             st->as.for_range.sym_id);
            emit_block(em, &st->as.for_range.body);
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_REPEAT: {
            uint32_t id = ++em->tmp_counter;
            emit_indent(em);
            quds_buf_append(em->out, "{\n");
            em->indent++;
            emit_indent(em);
            quds_buf_appendf(em->out, "const int64_t __qn_%u = (int64_t)(", id);
            emit_expr(em, st->as.repeat_stmt.count);
            quds_buf_append(em->out, ");\n");
            emit_indent(em);
            quds_buf_appendf(em->out, "quds_check_repeat(__FILE__, %u, __qn_%u);\n",
                             st->as.repeat_stmt.count->span.line, id);
            emit_indent(em);
            quds_buf_appendf(em->out, "for (int64_t __qr_%u = 0; __qr_%u < __qn_%u; __qr_%u++) {\n",
                             id, id, id, id);
            em->indent++;
            emit_block(em, &st->as.repeat_stmt.body);
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
            em->indent--;
            emit_indent(em);
            quds_buf_append(em->out, "}\n");
            break;
        }
        case STMT_RETURN:
            emit_indent(em);
            if (st->as.ret.value) {
                quds_buf_append(em->out, "return ");
                emit_expr(em, st->as.ret.value);
                quds_buf_append(em->out, ";\n");
            } else {
                quds_buf_append(em->out, "return;\n");
            }
            break;
        case STMT_BREAK:
            emit_indent(em);
            quds_buf_append(em->out, "break;\n");
            break;
        case STMT_CONTINUE:
            emit_indent(em);
            quds_buf_append(em->out, "continue;\n");
            break;
        case STMT_PRINT: {
            QudsType vt = st->as.print_stmt.value->type;
            emit_indent(em);
            if (quds_type_is_signed_int(vt)) {
                quds_buf_append(em->out, "quds_print_i64((int64_t)(");
                emit_expr(em, st->as.print_stmt.value);
                quds_buf_append(em->out, "));\n");
            } else if (quds_type_is_unsigned_int(vt)) {
                quds_buf_append(em->out, "quds_print_u64((uint64_t)(");
                emit_expr(em, st->as.print_stmt.value);
                quds_buf_append(em->out, "));\n");
            } else if (quds_type_is_float(vt)) {
                quds_buf_append(em->out, "quds_print_f64((double)(");
                emit_expr(em, st->as.print_stmt.value);
                quds_buf_append(em->out, "));\n");
            } else if (vt.kind == TY_BOOL) {
                quds_buf_append(em->out, "quds_print_bool(");
                emit_expr(em, st->as.print_stmt.value);
                quds_buf_append(em->out, ");\n");
            } else if (vt.kind == TY_STRING) {
                quds_buf_append(em->out, "quds_print_str(");
                emit_expr(em, st->as.print_stmt.value);
                quds_buf_append(em->out, ");\n");
            } else if (vt.kind == TY_VALUE_CLASS) {
                quds_buf_appendf(em->out, "quds_print_v_%.*s(",
                                 (int)vt.vclass->name.len, vt.vclass->name.data);
                emit_expr(em, st->as.print_stmt.value);
                quds_buf_append(em->out, ");\n");
            }
            break;
        }
        case STMT_PANIC:
            emit_indent(em);
            quds_buf_appendf(em->out, "quds_panic(__FILE__, %u, ", st->span.line);
            emit_expr(em, st->as.panic_stmt.value);
            quds_buf_append(em->out, ");\n");
            break;
        case STMT_EXPR:
            emit_indent(em);
            emit_expr(em, st->as.expr_stmt.expr);
            quds_buf_append(em->out, ";\n");
            break;
    }
}

static void emit_block(Emitter *em, const QudsBlock *block) {
    for (size_t i = 0; i < block->count; i++) {
        emit_stmt(em, block->stmts[i]);
    }
}

static void emit_func_signature(Emitter *em, const QudsFuncDecl *fn) {
    quds_buf_append(em->out, "static QUDS_UNUSED ");
    emit_c_type(em, fn->resolved_return_type);
    if (fn->owner_vclass) {
        quds_buf_appendf(em->out, " quds_m_%.*s_%.*s(quds_t_%.*s quds_self",
                         (int)fn->owner_vclass->name.len, fn->owner_vclass->name.data,
                         (int)fn->name.len, fn->name.data,
                         (int)fn->owner_vclass->name.len, fn->owner_vclass->name.data);
        for (size_t i = 0; i < fn->param_count; i++) {
            quds_buf_append(em->out, ", ");
            emit_c_type(em, fn->params[i].type_ref.resolved);
            quds_buf_appendf(em->out, "%s quds_v_%.*s_%u",
                             fn->params[i].is_mut ? " *" : "",
                             (int)fn->params[i].name.len, fn->params[i].name.data,
                             fn->param_sym_ids[i]);
        }
        quds_buf_push_char(em->out, ')');
    } else {
        quds_buf_appendf(em->out, " quds_fn_%.*s(", (int)fn->name.len, fn->name.data);
        if (fn->param_count == 0) {
            quds_buf_append(em->out, "void");
        } else {
            for (size_t i = 0; i < fn->param_count; i++) {
                if (i > 0) quds_buf_append(em->out, ", ");
                emit_c_type(em, fn->params[i].type_ref.resolved);
                quds_buf_appendf(em->out, "%s quds_v_%.*s_%u",
                                 fn->params[i].is_mut ? " *" : "",
                                 (int)fn->params[i].name.len, fn->params[i].name.data,
                                 fn->param_sym_ids[i]);
            }
        }
        quds_buf_push_char(em->out, ')');
    }
}

static void emit_func_def(Emitter *em, const QudsFuncDecl *fn) {
    emit_line_directive(em, fn->span);
    emit_func_signature(em, fn);
    quds_buf_append(em->out, " {\n");
    em->indent = 1;
    if (fn->owner_vclass) {
        emit_indent(em);
        quds_buf_append(em->out, "(void)quds_self;\n");
    }
    if (fn->is_expr_body) {
        emit_line_directive(em, fn->expr_body->span);
        emit_indent(em);
        if (fn->resolved_return_type.kind == TY_VOID) {
            emit_expr(em, fn->expr_body);
            quds_buf_append(em->out, ";\n");
        } else {
            quds_buf_append(em->out, "return ");
            emit_expr(em, fn->expr_body);
            quds_buf_append(em->out, ";\n");
        }
    } else {
        emit_block(em, &fn->block_body);
    }
    em->indent = 0;
    quds_buf_append(em->out, "}\n\n");
}

bool quds_codegen_c(const QudsProgram *prog, const QudsSource *src,
                    QudsCodegenOptions opts, QudsBuf *out_c) {
    Emitter em;
    memset(&em, 0, sizeof(em));
    em.prog = prog;
    em.src = src;
    em.opts = opts;
    em.out = out_c;

    quds_buf_append(out_c, "/* Generated by qudsc (Native Quds C11 backend) */\n");
    quds_buf_append(out_c, "#include \"quds_rt.h\"\n\n");

    /* 1. Value class struct definitions */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        const QudsValueClassDecl *vc = prog->vclasses[i];
        quds_buf_appendf(out_c, "typedef struct quds_t_%.*s {\n",
                         (int)vc->name.len, vc->name.data);
        if (vc->field_count == 0) {
            quds_buf_append(out_c, "    uint8_t _empty;\n");
        } else {
            for (size_t f = 0; f < vc->field_count; f++) {
                quds_buf_append(out_c, "    ");
                emit_c_type(&em, vc->fields[f].type_ref.resolved);
                quds_buf_appendf(out_c, " qf_%.*s;\n",
                                 (int)vc->fields[f].name.len, vc->fields[f].name.data);
            }
        }
        quds_buf_appendf(out_c, "} quds_t_%.*s;\n\n", (int)vc->name.len, vc->name.data);
    }

    /* 2. Value class structural equality & print helpers */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        const QudsValueClassDecl *vc = prog->vclasses[i];
        quds_buf_appendf(out_c,
                         "static inline QUDS_UNUSED bool quds_eq_%.*s(quds_t_%.*s a, quds_t_%.*s b) {\n",
                         (int)vc->name.len, vc->name.data,
                         (int)vc->name.len, vc->name.data,
                         (int)vc->name.len, vc->name.data);
        quds_buf_append(out_c, "    (void)a; (void)b;\n    return ");
        if (vc->field_count == 0) {
            quds_buf_append(out_c, "true");
        } else {
            for (size_t f = 0; f < vc->field_count; f++) {
                if (f > 0) quds_buf_append(out_c, " && ");
                QudsType ft = vc->fields[f].type_ref.resolved;
                QudsStrView fn = vc->fields[f].name;
                if (ft.kind == TY_STRING) {
                    quds_buf_appendf(out_c, "quds_str_eq(a.qf_%.*s, b.qf_%.*s)",
                                     (int)fn.len, fn.data, (int)fn.len, fn.data);
                } else if (ft.kind == TY_VALUE_CLASS) {
                    quds_buf_appendf(out_c, "quds_eq_%.*s(a.qf_%.*s, b.qf_%.*s)",
                                     (int)ft.vclass->name.len, ft.vclass->name.data,
                                     (int)fn.len, fn.data, (int)fn.len, fn.data);
                } else {
                    quds_buf_appendf(out_c, "(a.qf_%.*s == b.qf_%.*s)",
                                     (int)fn.len, fn.data, (int)fn.len, fn.data);
                }
            }
        }
        quds_buf_append(out_c, ";\n}\n\n");

        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_write_v_%.*s(quds_t_%.*s v) {\n",
                         (int)vc->name.len, vc->name.data,
                         (int)vc->name.len, vc->name.data);
        quds_buf_append(out_c, "    (void)v;\n");
        quds_buf_appendf(out_c, "    fputs(\"%.*s(\", stdout);\n", (int)vc->name.len, vc->name.data);
        for (size_t f = 0; f < vc->field_count; f++) {
            if (f > 0) quds_buf_append(out_c, "    fputs(\", \", stdout);\n");
            QudsStrView fn = vc->fields[f].name;
            quds_buf_appendf(out_c, "    fputs(\"%.*s: \", stdout);\n", (int)fn.len, fn.data);
            char field_access[128];
            snprintf(field_access, sizeof(field_access), "v.qf_%.*s", (int)fn.len, fn.data);
            quds_buf_append(out_c, "    ");
            emit_write_call(&em, vc->fields[f].type_ref.resolved, field_access);
            quds_buf_append(out_c, ";\n");
        }
        quds_buf_append(out_c, "    fputc(')', stdout);\n}\n\n");

        quds_buf_appendf(out_c, "static inline QUDS_UNUSED void quds_print_v_%.*s(quds_t_%.*s v) {\n",
                         (int)vc->name.len, vc->name.data,
                         (int)vc->name.len, vc->name.data);
        quds_buf_appendf(out_c, "    quds_write_v_%.*s(v);\n    fputc('\\n', stdout);\n}\n\n",
                         (int)vc->name.len, vc->name.data);
    }

    /* 3. Top-level constants */
    for (size_t i = 0; i < prog->const_count; i++) {
        const QudsConstDecl *cd = prog->consts[i];
        quds_buf_append(out_c, "static const ");
        emit_c_type(&em, cd->resolved_type);
        quds_buf_appendf(out_c, " quds_v_%.*s_%u = ",
                         (int)cd->name.len, cd->name.data, cd->sym_id);
        emit_expr(&em, cd->init);
        quds_buf_append(out_c, ";\n");
    }
    if (prog->const_count > 0) {
        quds_buf_push_char(out_c, '\n');
    }

    /* 4. Forward declarations for methods and functions */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        const QudsValueClassDecl *vc = prog->vclasses[i];
        for (size_t m = 0; m < vc->method_count; m++) {
            emit_func_signature(&em, vc->methods[m]);
            quds_buf_append(out_c, ";\n");
        }
    }
    for (size_t i = 0; i < prog->func_count; i++) {
        emit_func_signature(&em, prog->funcs[i]);
        quds_buf_append(out_c, ";\n");
    }
    quds_buf_push_char(out_c, '\n');

    /* 5. Method and function bodies */
    for (size_t i = 0; i < prog->vclass_count; i++) {
        const QudsValueClassDecl *vc = prog->vclasses[i];
        for (size_t m = 0; m < vc->method_count; m++) {
            emit_func_def(&em, vc->methods[m]);
        }
    }
    const QudsFuncDecl *main_fn = NULL;
    for (size_t i = 0; i < prog->func_count; i++) {
        emit_func_def(&em, prog->funcs[i]);
        if (quds_sv_eq_cstr(prog->funcs[i]->name, "main")) {
            main_fn = prog->funcs[i];
        }
    }

    /* 6. C entry point if main() is present */
    if (main_fn) {
        quds_buf_append(out_c, "int main(void) {\n");
        if (quds_type_is_int(main_fn->resolved_return_type)) {
            quds_buf_append(out_c, "    return (int)quds_fn_main();\n");
        } else {
            quds_buf_append(out_c, "    quds_fn_main();\n    return 0;\n");
        }
        quds_buf_append(out_c, "}\n");
    }

    return true;
}
