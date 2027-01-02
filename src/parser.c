#include "parser.h"

#include <stdlib.h>
#include <string.h>

typedef struct Parser {
    const QudsToken *tokens;
    size_t count;
    size_t pos;
    bool pending_gt;
    QudsArena *arena;
    QudsDiagList *diags;
} Parser;

static const QudsToken *peek(const Parser *p, size_t delta) {
    if (p->pos + delta >= p->count) return &p->tokens[p->count - 1];
    return &p->tokens[p->pos + delta];
}

static const QudsToken *cur(const Parser *p) { return peek(p, 0); }

static const QudsToken *advance(Parser *p) {
    const QudsToken *t = cur(p);
    if (p->pos + 1 < p->count) p->pos++;
    return t;
}

static bool check(const Parser *p, QudsTokenKind kind) { return cur(p)->kind == kind; }

static bool match(Parser *p, QudsTokenKind kind) {
    if (check(p, kind)) { advance(p); return true; }
    return false;
}

static bool expect(Parser *p, QudsTokenKind kind, const char *msg) {
    if (check(p, kind)) { advance(p); return true; }
    quds_diag_errorf(p->diags, cur(p)->span, "E100",
                     "%s (found '%s')", msg, quds_token_kind_name(cur(p)->kind));
    return false;
}

static void skip_newlines(Parser *p) {
    while (check(p, TOK_NEWLINE)) advance(p);
}

static void sync_to_newline(Parser *p) {
    p->pending_gt = false;
    while (!check(p, TOK_EOF) && !check(p, TOK_NEWLINE) && !check(p, TOK_DEDENT)) advance(p);
    if (check(p, TOK_NEWLINE)) advance(p);
}

static QudsExpr *parse_expr(Parser *p);
static QudsStmt *parse_stmt(Parser *p);
static QudsBlock parse_suite(Parser *p);

static bool match_gt_in_type(Parser *p) {
    if (p->pending_gt) {
        p->pending_gt = false;
        if (check(p, TOK_RSHIFT)) advance(p);
        return true;
    }
    if (check(p, TOK_GT)) { advance(p); return true; }
    if (check(p, TOK_RSHIFT)) { p->pending_gt = true; return true; }
    return false;
}

static bool parse_callconv_sv(QudsStrView sv, QudsCallConv *out) {
    if (quds_sv_eq_cstr(sv, "c") || quds_sv_eq_cstr(sv, "cdecl")) { *out = CC_C; return true; }
    if (quds_sv_eq_cstr(sv, "stdcall")) { *out = CC_STDCALL; return true; }
    if (quds_sv_eq_cstr(sv, "win64")) { *out = CC_WIN64; return true; }
    if (quds_sv_eq_cstr(sv, "sysv64")) { *out = CC_SYSV64; return true; }
    return false;
}

static QudsTypeRef parse_type_ref(Parser *p) {
    QudsTypeRef tr;
    memset(&tr, 0, sizeof(tr));

    /* Function type: (T1, T2) -> R */
    if (check(p, TOK_LPAREN)) {
        QudsSpan start = cur(p)->span;
        advance(p);
        QudsTypeRef *pts = NULL;
        size_t pcount = 0, pcap = 0;
        if (!check(p, TOK_RPAREN)) {
            for (;;) {
                QudsTypeRef pt = parse_type_ref(p);
                if (pcount >= pcap) {
                    size_t nc = pcap ? pcap * 2 : 4;
                    QudsTypeRef *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsTypeRef, nc);
                    if (pcount > 0) memcpy(next, pts, sizeof(QudsTypeRef) * pcount);
                    pts = next;
                    pcap = nc;
                }
                pts[pcount++] = pt;
                if (!match(p, TOK_COMMA)) break;
            }
        }
        const QudsToken *rp = cur(p);
        expect(p, TOK_RPAREN, "expected ')' in function type");
        if (pcount == 1 && !check(p, TOK_ARROW)) {
            tr = pts[0];
            tr.span = quds_span_merge(start, rp->span);
            if (match(p, TOK_QUESTION)) {
                tr.is_optional_suffix = true;
            }
            return tr;
        }
        expect(p, TOK_ARROW, "expected '->' in function type");
        QudsTypeRef *ret = QUDS_ARENA_NEW(p->arena, QudsTypeRef);
        *ret = parse_type_ref(p);
        tr.is_func_type = true;
        tr.fn_params = pts;
        tr.fn_param_count = pcount;
        tr.fn_ret = ret;
        tr.span = quds_span_merge(start, ret->span);
        return tr;
    }

    /* Fixed-size array type: [T; N] */
    if (check(p, TOK_LBRACKET)) {
        QudsSpan start = cur(p)->span;
        advance(p);
        QudsTypeRef *elem = QUDS_ARENA_NEW(p->arena, QudsTypeRef);
        *elem = parse_type_ref(p);
        expect(p, TOK_SEMICOLON, "expected ';' in fixed-size array type '[T; N]'");
        QudsExpr *len_expr = parse_expr(p);
        const QudsToken *rb = cur(p);
        expect(p, TOK_RBRACKET, "expected ']' closing fixed-size array type");
        tr.is_array_type = true;
        tr.array_elem = elem;
        tr.array_len_expr = len_expr;
        tr.span = quds_span_merge(start, rb->span);
        if (match(p, TOK_QUESTION)) {
            tr.is_optional_suffix = true;
        }
        return tr;
    }

    if (check(p, TOK_IDENT) || check(p, TOK_KW_VOID)) {
        const QudsToken *tok = advance(p);
        tr.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, tok->lexeme.data, tok->lexeme.len));
        tr.span = tok->span;
        if (tok->kind == TOK_IDENT && match(p, TOK_DOT)) {
            const QudsToken *t2 = cur(p);
            if (expect(p, TOK_IDENT, "expected type name after '.'")) {
                tr.module_alias = tr.name;
                tr.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, t2->lexeme.data, t2->lexeme.len));
                tr.span = quds_span_merge(tr.span, t2->span);
            }
        }
        if (match(p, TOK_LT)) {
            if (quds_sv_eq_cstr(tr.name, "CFn") && tr.module_alias.len == 0 &&
                check(p, TOK_IDENT) && peek(p, 1)->kind == TOK_LPAREN) {
                QudsCallConv cc = CC_C;
                if (parse_callconv_sv(cur(p)->lexeme, &cc)) {
                    tr.cfn_callconv = cc;
                    advance(p);
                }
            }
            QudsTypeRef *args = NULL;
            size_t count = 0, cap = 0;
            for (;;) {
                QudsTypeRef arg = parse_type_ref(p);
                if (count >= cap) {
                    size_t next_cap = cap ? cap * 2 : 4;
                    QudsTypeRef *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsTypeRef, next_cap);
                    if (count > 0) memcpy(next, args, sizeof(QudsTypeRef) * count);
                    args = next;
                    cap = next_cap;
                }
                args[count++] = arg;
                if (!match(p, TOK_COMMA)) break;
            }
            if (!match_gt_in_type(p)) {
                quds_diag_errorf(p->diags, cur(p)->span, "E101", "expected '>' closing generic type arguments");
            }
            tr.type_args = args;
            tr.type_arg_count = count;
        }
        if (match(p, TOK_QUESTION)) {
            tr.is_optional_suffix = true;
        }
    } else {
        quds_diag_errorf(p->diags, cur(p)->span, "E101",
                         "expected type name (found '%s')", quds_token_kind_name(cur(p)->kind));
        tr.name = quds_sv_from_cstr("");
        tr.span = cur(p)->span;
    }
    return tr;
}

static bool looks_like_generic_call_args(const Parser *p) {
    if (!check(p, TOK_LT)) return false;
    size_t i = p->pos + 1;
    int depth = 1;
    int bdepth = 0;
    while (i < p->count && depth > 0) {
        QudsTokenKind k = p->tokens[i].kind;
        if (k == TOK_LBRACKET) bdepth++;
        else if (k == TOK_RBRACKET) {
            if (bdepth == 0) return false;
            bdepth--;
        } else if (bdepth > 0) {
            if (k == TOK_IDENT || k == TOK_DOT || k == TOK_SEMICOLON || k == TOK_INT_LIT ||
                k == TOK_PLUS || k == TOK_MINUS || k == TOK_STAR || k == TOK_SLASH ||
                k == TOK_LPAREN || k == TOK_RPAREN || k == TOK_LT || k == TOK_GT ||
                k == TOK_RSHIFT || k == TOK_COMMA || k == TOK_QUESTION || k == TOK_KW_VOID) {}
            else return false;
        } else if (k == TOK_LT) depth++;
        else if (k == TOK_GT) depth--;
        else if (k == TOK_RSHIFT) depth -= 2;
        else if (k == TOK_IDENT || k == TOK_DOT || k == TOK_COMMA || k == TOK_QUESTION || k == TOK_KW_VOID) {}
        else return false;
        i++;
    }
    if (depth != 0 || bdepth != 0 || i >= p->count) return false;
    return p->tokens[i].kind == TOK_LPAREN;
}

/* Speculative check for `(a: int, b: int) -> int => ...` or `() => ...` */
static bool looks_like_lambda(const Parser *p) {
    if (!check(p, TOK_LPAREN)) return false;
    size_t i = p->pos + 1;
    int depth = 1;
    while (i < p->count && depth > 0) {
        if (p->tokens[i].kind == TOK_LPAREN) depth++;
        else if (p->tokens[i].kind == TOK_RPAREN) depth--;
        i++;
    }
    if (depth != 0 || i >= p->count) return false;
    return p->tokens[i].kind == TOK_ARROW || p->tokens[i].kind == TOK_FAT_ARROW;
}

static bool can_start_juxtaposed_arg(QudsTokenKind k) {
    switch (k) {
        case TOK_INT_LIT:
        case TOK_FLOAT_LIT:
        case TOK_STRING_LIT:
        case TOK_STR_INTERP_START:
        case TOK_KW_TRUE:
        case TOK_KW_FALSE:
        case TOK_KW_NULL:
        case TOK_KW_MISSING:
        case TOK_IDENT:
        case TOK_KW_VALUE:
        case TOK_KW_NOT:
        case TOK_BANG:
        case TOK_TILDE:
        case TOK_KW_IF:
        case TOK_KW_MATCH:
        case TOK_KW_CAPTURE:
        case TOK_KW_TRY:
        case TOK_KW_MOVE:
        case TOK_KW_AWAIT:
        case TOK_KW_SPAWN:
        case TOK_LBRACKET:
            return true;
        default:
            return false;
    }
}

static QudsExpr *make_expr(Parser *p, QudsExprKind kind, QudsSpan span) {
    QudsExpr *e = QUDS_ARENA_NEW(p->arena, QudsExpr);
    e->kind = kind;
    e->span = span;
    e->type = quds_type_primitive(TY_UNKNOWN);
    return e;
}

static QudsStmt *make_stmt(Parser *p, QudsStmtKind kind, QudsSpan span) {
    QudsStmt *s = QUDS_ARENA_NEW(p->arena, QudsStmt);
    s->kind = kind;
    s->span = span;
    return s;
}

static QudsExpr *parse_string_interp(Parser *p) {
    const QudsToken *first = advance(p);
    QudsSpan span = first->span;
    QudsExpr **parts = NULL;
    size_t count = 0, cap = 0;

    if (first->str_len > 0) {
        QudsExpr *lit = make_expr(p, EXPR_STRING, first->span);
        lit->as.str_val.data = first->str_val;
        lit->as.str_val.len = first->str_len;
        parts = QUDS_ARENA_NEW_ARRAY(p->arena, QudsExpr *, 8);
        cap = 8;
        parts[count++] = lit;
    }

    for (;;) {
        QudsExpr *sub = parse_expr(p);
        if (count >= cap) {
            size_t nc = cap ? cap * 2 : 8;
            QudsExpr **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsExpr *, nc);
            if (count > 0) memcpy(next, parts, sizeof(QudsExpr *) * count);
            parts = next;
            cap = nc;
        }
        parts[count++] = sub;

        if (check(p, TOK_STR_INTERP_MID)) {
            const QudsToken *mid = advance(p);
            span = quds_span_merge(span, mid->span);
            if (mid->str_len > 0) {
                QudsExpr *lit = make_expr(p, EXPR_STRING, mid->span);
                lit->as.str_val.data = mid->str_val;
                lit->as.str_val.len = mid->str_len;
                if (count >= cap) {
                    size_t nc = cap ? cap * 2 : 8;
                    QudsExpr **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsExpr *, nc);
                    if (count > 0) memcpy(next, parts, sizeof(QudsExpr *) * count);
                    parts = next;
                    cap = nc;
                }
                parts[count++] = lit;
            }
            continue;
        }
        if (check(p, TOK_STR_INTERP_END)) {
            const QudsToken *end = advance(p);
            span = quds_span_merge(span, end->span);
            if (end->str_len > 0) {
                QudsExpr *lit = make_expr(p, EXPR_STRING, end->span);
                lit->as.str_val.data = end->str_val;
                lit->as.str_val.len = end->str_len;
                if (count >= cap) {
                    size_t nc = cap ? cap * 2 : 8;
                    QudsExpr **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsExpr *, nc);
                    if (count > 0) memcpy(next, parts, sizeof(QudsExpr *) * count);
                    parts = next;
                    cap = nc;
                }
                parts[count++] = lit;
            }
            break;
        }
        quds_diag_errorf(p->diags, cur(p)->span, "E102", "expected '}' closing string interpolation");
        break;
    }

    QudsExpr *e = make_expr(p, EXPR_INTERP, span);
    e->as.interp.parts = parts;
    e->as.interp.count = count;
    return e;
}

static QudsExpr *parse_map_literal(Parser *p) {
    QudsSpan start = cur(p)->span;
    advance(p);
    expect(p, TOK_COLON, "expected ':' after 'map' literal keyword");
    QudsMapEntry *entries = NULL;
    size_t count = 0, cap = 0;

    if (check(p, TOK_NEWLINE) && peek(p, 1)->kind == TOK_INDENT) {
        advance(p);
        advance(p);
        while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
            skip_newlines(p);
            if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
            QudsExpr *k = parse_expr(p);
            expect(p, TOK_COLON, "expected ':' between map key and value");
            QudsExpr *v = parse_expr(p);
            if (check(p, TOK_NEWLINE)) advance(p);
            if (count >= cap) {
                size_t nc = cap ? cap * 2 : 4;
                QudsMapEntry *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsMapEntry, nc);
                if (count > 0) memcpy(next, entries, sizeof(QudsMapEntry) * count);
                entries = next;
                cap = nc;
            }
            entries[count].key = k;
            entries[count].value = v;
            entries[count].span = quds_span_merge(k->span, v->span);
            count++;
        }
        expect(p, TOK_DEDENT, "expected dedent after map literal");
    }

    QudsExpr *e = make_expr(p, EXPR_MAP_LIT, start);
    e->as.map_lit.entries = entries;
    e->as.map_lit.count = count;
    return e;
}

static QudsMatchArm *parse_match_arms(Parser *p, bool is_expr, size_t *out_count) {
    skip_newlines(p);
    if (!expect(p, TOK_INDENT, "expected indented match arms after ':'")) {
        *out_count = 0;
        return NULL;
    }

    QudsMatchArm *arms = NULL;
    size_t count = 0, cap = 0;

    while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;

        QudsMatchArm arm;
        memset(&arm, 0, sizeof(arm));
        arm.variant_index = -1;
        arm.span = cur(p)->span;

        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "_")) {
            advance(p);
            arm.is_wildcard = true;
        } else if (check(p, TOK_INT_LIT) || check(p, TOK_STRING_LIT) ||
                   check(p, TOK_KW_TRUE) || check(p, TOK_KW_FALSE) || check(p, TOK_MINUS)) {
            arm.lit_expr = parse_expr(p);
        } else if (check(p, TOK_IDENT)) {
            const QudsToken *vtok = advance(p);
            while (match(p, TOK_DOT) && check(p, TOK_IDENT)) {
                vtok = advance(p);
            }
            arm.is_variant = true;
            arm.variant_name = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
            if (match(p, TOK_LPAREN)) {
                QudsStrView *binds = NULL;
                size_t bcount = 0, bcap = 0;
                if (!check(p, TOK_RPAREN)) {
                    for (;;) {
                        if (!check(p, TOK_IDENT)) {
                            quds_diag_errorf(p->diags, cur(p)->span, "E104", "expected pattern binding name");
                            break;
                        }
                        const QudsToken *bt = advance(p);
                        if (bcount >= bcap) {
                            size_t nc = bcap ? bcap * 2 : 4;
                            QudsStrView *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStrView, nc);
                            if (bcount > 0) memcpy(next, binds, sizeof(QudsStrView) * bcount);
                            binds = next;
                            bcap = nc;
                        }
                        binds[bcount++] = quds_sv_from_cstr(quds_arena_strdup(p->arena, bt->lexeme.data, bt->lexeme.len));
                        if (!match(p, TOK_COMMA)) break;
                    }
                }
                expect(p, TOK_RPAREN, "expected ')' after variant pattern bindings");
                arm.bindings = binds;
                arm.binding_count = bcount;
            }
        } else {
            quds_diag_errorf(p->diags, cur(p)->span, "E115", "invalid match arm pattern");
            sync_to_newline(p);
            continue;
        }

        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "when")) {
            advance(p);
            arm.guard_expr = parse_expr(p);
        }

        if (!match(p, TOK_FAT_ARROW)) {
            expect(p, TOK_COLON, "expected '=>' or ':' after match pattern");
        }
        arm.is_expr_body = is_expr;
        if (is_expr) {
            arm.body_expr = parse_expr(p);
            arm.span = quds_span_merge(arm.span, arm.body_expr->span);
            if (check(p, TOK_NEWLINE)) advance(p);
        } else {
            arm.body_block = parse_suite(p);
            arm.span = quds_span_merge(arm.span, arm.body_block.span);
        }

        if (count >= cap) {
            size_t nc = cap ? cap * 2 : 4;
            QudsMatchArm *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsMatchArm, nc);
            if (count > 0) memcpy(next, arms, sizeof(QudsMatchArm) * count);
            arms = next;
            cap = nc;
        }
        arms[count++] = arm;
    }

    expect(p, TOK_DEDENT, "expected dedent after match block");
    *out_count = count;
    return arms;
}

static QudsExpr *parse_lambda(Parser *p) {
    QudsSpan start = cur(p)->span;
    QudsCapture *caps = NULL;
    size_t ccount = 0, ccap = 0;

    if (match(p, TOK_KW_CAPTURE)) {
        expect(p, TOK_LPAREN, "expected '(' after 'capture'");
        if (!check(p, TOK_RPAREN)) {
            for (;;) {
                if (!check(p, TOK_IDENT)) {
                    quds_diag_errorf(p->diags, cur(p)->span, "E104", "expected captured variable name");
                    break;
                }
                const QudsToken *ct = advance(p);
                if (ccount >= ccap) {
                    size_t nc = ccap ? ccap * 2 : 4;
                    QudsCapture *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsCapture, nc);
                    if (ccount > 0) memcpy(next, caps, sizeof(QudsCapture) * ccount);
                    caps = next;
                    ccap = nc;
                }
                memset(&caps[ccount], 0, sizeof(QudsCapture));
                caps[ccount].name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ct->lexeme.data, ct->lexeme.len));
                caps[ccount].span = ct->span;
                ccount++;
                if (!match(p, TOK_COMMA)) break;
            }
        }
        expect(p, TOK_RPAREN, "expected ')' after capture list");
    }

    expect(p, TOK_LPAREN, "expected '(' for lambda parameters");
    QudsParam *params = NULL;
    size_t pcount = 0, pcap = 0;
    if (!check(p, TOK_RPAREN)) {
        for (;;) {
            QudsParam param;
            memset(&param, 0, sizeof(param));
            if (!check(p, TOK_IDENT)) {
                quds_diag_errorf(p->diags, cur(p)->span, "E107", "expected lambda parameter name");
                break;
            }
            const QudsToken *pt = advance(p);
            param.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, pt->lexeme.data, pt->lexeme.len));
            expect(p, TOK_COLON, "expected ':' after lambda parameter name");
            param.type_ref = parse_type_ref(p);
            param.span = quds_span_merge(pt->span, param.type_ref.span);
            if (pcount >= pcap) {
                size_t nc = pcap ? pcap * 2 : 4;
                QudsParam *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsParam, nc);
                if (pcount > 0) memcpy(next, params, sizeof(QudsParam) * pcount);
                params = next;
                pcap = nc;
            }
            params[pcount++] = param;
            if (!match(p, TOK_COMMA)) break;
        }
    }
    expect(p, TOK_RPAREN, "expected ')' after lambda parameters");

    bool has_ret = false;
    QudsTypeRef ret_ref;
    memset(&ret_ref, 0, sizeof(ret_ref));
    if (match(p, TOK_ARROW)) {
        has_ret = true;
        ret_ref = parse_type_ref(p);
    }
    expect(p, TOK_FAT_ARROW, "expected '=>' before lambda body expression");
    QudsExpr *body = parse_expr(p);

    QudsExpr *lam = make_expr(p, EXPR_LAMBDA, quds_span_merge(start, body->span));
    lam->as.lambda.captures = caps;
    lam->as.lambda.capture_count = ccount;
    lam->as.lambda.params = params;
    lam->as.lambda.param_count = pcount;
    lam->as.lambda.has_return_type = has_ret;
    lam->as.lambda.return_type_ref = ret_ref;
    lam->as.lambda.body_expr = body;
    return lam;
}

static QudsListElem *parse_list_elem(Parser *p) {
    QudsSpan start = cur(p)->span;
    if (check(p, TOK_KW_IF)) {
        advance(p);
        QudsExpr *cond = parse_expr(p);
        expect(p, TOK_COLON, "expected ':' after 'if' condition in list literal");
        QudsListElem *then_el = parse_list_elem(p);
        QudsListElem *else_el = NULL;
        if (match(p, TOK_KW_ELSE)) {
            expect(p, TOK_COLON, "expected ':' after 'else' in list literal");
            else_el = parse_list_elem(p);
        }
        QudsListElem *el = QUDS_ARENA_NEW(p->arena, QudsListElem);
        el->kind = LELEM_IF;
        el->span = quds_span_merge(start, else_el ? else_el->span : then_el->span);
        el->cond = cond;
        el->then_elem = then_el;
        el->else_elem = else_el;
        return el;
    }
    if (check(p, TOK_KW_FOR)) {
        advance(p);
        if (!check(p, TOK_IDENT)) {
            quds_diag_errorf(p->diags, cur(p)->span, "E104", "expected loop variable name in list comprehension");
            QudsListElem *el = QUDS_ARENA_NEW(p->arena, QudsListElem);
            el->kind = LELEM_EXPR;
            el->span = start;
            el->expr = make_expr(p, EXPR_INT, start);
            return el;
        }
        const QudsToken *vtok = advance(p);
        QudsStrView vname = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
        expect(p, TOK_KW_IN, "expected 'in' in list comprehension 'for'");
        QudsExpr *first = parse_expr(p);
        if (check(p, TOK_DOT_DOT) || check(p, TOK_DOT_DOT_LT)) {
            bool inclusive = check(p, TOK_DOT_DOT);
            advance(p);
            QudsExpr *end_e = parse_expr(p);
            QudsExpr *step_e = NULL;
            if (match(p, TOK_KW_STEP)) step_e = parse_expr(p);
            expect(p, TOK_COLON, "expected ':' after range in list comprehension");
            QudsListElem *body = parse_list_elem(p);
            QudsListElem *el = QUDS_ARENA_NEW(p->arena, QudsListElem);
            el->kind = LELEM_FOR_RANGE;
            el->span = quds_span_merge(start, body->span);
            el->iter_var = vname;
            el->start_expr = first;
            el->end_expr = end_e;
            el->step_expr = step_e;
            el->inclusive = inclusive;
            el->body_elem = body;
            return el;
        }
        expect(p, TOK_COLON, "expected ':' after iterable in list comprehension");
        QudsListElem *body = parse_list_elem(p);
        QudsListElem *el = QUDS_ARENA_NEW(p->arena, QudsListElem);
        el->kind = LELEM_FOR_IN;
        el->span = quds_span_merge(start, body->span);
        el->iter_var = vname;
        el->iterable = first;
        el->body_elem = body;
        return el;
    }
    QudsExpr *ex = parse_expr(p);
    QudsListElem *el = QUDS_ARENA_NEW(p->arena, QudsListElem);
    el->kind = LELEM_EXPR;
    el->span = ex ? ex->span : start;
    el->expr = ex;
    return el;
}

static QudsExpr *parse_list_or_repeat(Parser *p, QudsSpan start) {
    QudsListElem **elems = NULL;
    size_t count = 0, cap = 0;
    bool has_ctrl = false;
    if (!check(p, TOK_RBRACKET)) {
        if (!check(p, TOK_KW_IF) && !check(p, TOK_KW_FOR)) {
            QudsExpr *first = parse_expr(p);
            if (match(p, TOK_SEMICOLON)) {
                QudsExpr *cnt = parse_expr(p);
                const QudsToken *rb = cur(p);
                expect(p, TOK_RBRACKET, "expected ']' closing array repeat literal");
                QudsExpr *e = make_expr(p, EXPR_ARRAY_REPEAT, quds_span_merge(start, rb->span));
                e->as.array_repeat.value = first;
                e->as.array_repeat.count_expr = cnt;
                return e;
            }
            QudsListElem *el0 = QUDS_ARENA_NEW(p->arena, QudsListElem);
            el0->kind = LELEM_EXPR;
            el0->span = first->span;
            el0->expr = first;
            elems = QUDS_ARENA_NEW_ARRAY(p->arena, QudsListElem *, 4);
            cap = 4;
            elems[count++] = el0;
        } else {
            QudsListElem *el0 = parse_list_elem(p);
            has_ctrl = true;
            elems = QUDS_ARENA_NEW_ARRAY(p->arena, QudsListElem *, 4);
            cap = 4;
            elems[count++] = el0;
        }
        while (match(p, TOK_COMMA)) {
            if (check(p, TOK_RBRACKET)) break;
            QudsListElem *el = parse_list_elem(p);
            if (el->kind != LELEM_EXPR) has_ctrl = true;
            if (count >= cap) {
                size_t nc = cap ? cap * 2 : 4;
                QudsListElem **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsListElem *, nc);
                if (count > 0) memcpy(next, elems, sizeof(QudsListElem *) * count);
                elems = next;
                cap = nc;
            }
            elems[count++] = el;
        }
    }
    const QudsToken *rb = cur(p);
    expect(p, TOK_RBRACKET, "expected ']' closing list literal");
    QudsExpr *e = make_expr(p, EXPR_LIST_LIT, quds_span_merge(start, rb->span));
    if (has_ctrl) {
        e->as.list_lit.has_control_elems = true;
        e->as.list_lit.elems = elems;
        e->as.list_lit.elem_count = count;
    } else if (count > 0) {
        QudsExpr **items = QUDS_ARENA_NEW_ARRAY(p->arena, QudsExpr *, count);
        for (size_t i = 0; i < count; i++) items[i] = elems[i]->expr;
        e->as.list_lit.items = items;
        e->as.list_lit.count = count;
    }
    return e;
}

static QudsExpr *parse_primary(Parser *p) {
    const QudsToken *tok = cur(p);

    if (tok->kind == TOK_INT_LIT) {
        advance(p);
        QudsExpr *e = make_expr(p, EXPR_INT, tok->span);
        e->as.int_val = tok->int_val;
        return e;
    }
    if (tok->kind == TOK_FLOAT_LIT) {
        advance(p);
        QudsExpr *e = make_expr(p, EXPR_FLOAT, tok->span);
        e->as.float_val = tok->float_val;
        return e;
    }
    if (tok->kind == TOK_KW_TRUE || tok->kind == TOK_KW_FALSE) {
        advance(p);
        QudsExpr *e = make_expr(p, EXPR_BOOL, tok->span);
        e->as.bool_val = (tok->kind == TOK_KW_TRUE);
        return e;
    }
    if (tok->kind == TOK_KW_NULL || tok->kind == TOK_KW_MISSING) {
        advance(p);
        return make_expr(p, EXPR_NULL, tok->span);
    }
    if (tok->kind == TOK_STRING_LIT) {
        advance(p);
        QudsExpr *e = make_expr(p, EXPR_STRING, tok->span);
        e->as.str_val.data = tok->str_val;
        e->as.str_val.len = tok->str_len;
        return e;
    }
    if (tok->kind == TOK_STR_INTERP_START) return parse_string_interp(p);
    if (tok->kind == TOK_KW_CAPTURE || (tok->kind == TOK_LPAREN && looks_like_lambda(p))) {
        return parse_lambda(p);
    }
    if (tok->kind == TOK_KW_MATCH) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *subj = parse_expr(p);
        expect(p, TOK_COLON, "expected ':' after match subject");
        size_t acount = 0;
        QudsMatchArm *arms = parse_match_arms(p, true, &acount);
        QudsExpr *e = make_expr(p, EXPR_MATCH, start);
        e->as.match_expr.subject = subj;
        e->as.match_expr.arms = arms;
        e->as.match_expr.arm_count = acount;
        return e;
    }
    if (tok->kind == TOK_LBRACKET) {
        QudsSpan start = tok->span;
        advance(p);
        return parse_list_or_repeat(p, start);
    }
    if (tok->kind == TOK_KW_MAP && peek(p, 1)->kind == TOK_COLON) return parse_map_literal(p);
    if (tok->kind == TOK_KW_MOVE) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *inner = parse_expr(p);
        QudsExpr *e = make_expr(p, EXPR_MOVE, quds_span_merge(start, inner->span));
        e->as.move_expr.inner = inner;
        return e;
    }
    if (tok->kind == TOK_KW_TRY) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *inner = parse_expr(p);
        expect(p, TOK_KW_ELSE, "expected 'else' in 'try <expr> else <fallback>' expression");
        QudsExpr *fb = parse_expr(p);
        QudsExpr *e = make_expr(p, EXPR_TRY_ELSE, quds_span_merge(start, fb->span));
        e->as.try_else.inner = inner;
        e->as.try_else.fallback = fb;
        return e;
    }
    if (tok->kind == TOK_IDENT || tok->kind == TOK_KW_VALUE) {
        if (quds_sv_eq_cstr(tok->lexeme, "Ok") && peek(p, 1)->kind == TOK_LPAREN) {
            QudsSpan start = tok->span;
            advance(p); advance(p);
            QudsExpr *val = parse_expr(p);
            const QudsToken *rp = cur(p);
            expect(p, TOK_RPAREN, "expected ')' after Ok(...) value");
            QudsExpr *e = make_expr(p, EXPR_OK, quds_span_merge(start, rp->span));
            e->as.wrap.value = val;
            return e;
        }
        if ((quds_sv_eq_cstr(tok->lexeme, "Error") || quds_sv_eq_cstr(tok->lexeme, "Err")) &&
            peek(p, 1)->kind == TOK_LPAREN) {
            QudsSpan start = tok->span;
            advance(p); advance(p);
            QudsExpr *val = parse_expr(p);
            const QudsToken *rp = cur(p);
            expect(p, TOK_RPAREN, "expected ')' after Error(...) value");
            QudsExpr *e = make_expr(p, EXPR_ERR, quds_span_merge(start, rp->span));
            e->as.wrap.value = val;
            return e;
        }
        if (quds_sv_eq_cstr(tok->lexeme, "Arena") && peek(p, 1)->kind == TOK_LPAREN) {
            QudsSpan start = tok->span;
            advance(p); advance(p);
            const QudsToken *rp = cur(p);
            expect(p, TOK_RPAREN, "expected ')' after Arena(");
            return make_expr(p, EXPR_ARENA_NEW, quds_span_merge(start, rp->span));
        }
        advance(p);
        QudsExpr *e = make_expr(p, EXPR_IDENT, tok->span);
        e->as.ident.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, tok->lexeme.data, tok->lexeme.len));
        return e;
    }
    if (tok->kind == TOK_LPAREN) {
        advance(p);
        QudsExpr *inner = parse_expr(p);
        expect(p, TOK_RPAREN, "expected ')' after expression");
        return inner;
    }
    if (tok->kind == TOK_KW_IF) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *cond = parse_expr(p);
        expect(p, TOK_COLON, "expected ':' after if-expression condition");
        QudsExpr *then_e = parse_expr(p);
        expect(p, TOK_KW_ELSE, "if-expression requires 'else' branch");
        expect(p, TOK_COLON, "expected ':' after 'else' in if-expression");
        QudsExpr *else_e = parse_expr(p);
        QudsExpr *e = make_expr(p, EXPR_IF, quds_span_merge(start, else_e->span));
        e->as.if_expr.cond = cond;
        e->as.if_expr.then_expr = then_e;
        e->as.if_expr.else_expr = else_e;
        return e;
    }

    quds_diag_errorf(p->diags, tok->span, "E102",
                     "expected expression (found '%s')", quds_token_kind_name(tok->kind));
    QudsExpr *err = make_expr(p, EXPR_INT, tok->span);
    err->type = quds_type_primitive(TY_ERROR);
    if (!check(p, TOK_EOF) && !check(p, TOK_NEWLINE) && !check(p, TOK_DEDENT)) advance(p);
    return err;
}

static bool is_member_name_tok(QudsTokenKind k) {
    return k == TOK_IDENT || k == TOK_KW_SPAWN || k == TOK_KW_REPEAT || k == TOK_KW_VALUE;
}

static QudsExpr *parse_call_args(Parser *p, QudsExpr *callee, QudsTypeRef *type_args, size_t type_arg_count) {
    QudsSpan start = callee->span;
    advance(p);
    QudsArg *args = NULL;
    size_t count = 0, cap = 0;

    if (!check(p, TOK_RPAREN)) {
        for (;;) {
            QudsArg arg;
            memset(&arg, 0, sizeof(arg));
            if (is_member_name_tok(cur(p)->kind) && peek(p, 1)->kind == TOK_COLON) {
                const QudsToken *ntok = advance(p);
                advance(p);
                arg.is_named = true;
                arg.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
                arg.value = parse_expr(p);
                arg.span = quds_span_merge(ntok->span, arg.value->span);
            } else {
                arg.is_named = false;
                QudsSpan sp0 = cur(p)->span;
                arg.is_spread = match(p, TOK_ELLIPSIS);
                arg.value = parse_expr(p);
                arg.span = arg.is_spread ? quds_span_merge(sp0, arg.value->span) : arg.value->span;
            }
            if (count >= cap) {
                size_t nc = cap ? cap * 2 : 4;
                QudsArg *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsArg, nc);
                if (count > 0) memcpy(next, args, sizeof(QudsArg) * count);
                args = next;
                cap = nc;
            }
            args[count++] = arg;
            if (!match(p, TOK_COMMA)) break;
            if (check(p, TOK_RPAREN)) break;
        }
    }

    const QudsToken *rp = cur(p);
    expect(p, TOK_RPAREN, "expected ')' after argument list");
    QudsExpr *call = make_expr(p, EXPR_CALL, quds_span_merge(start, rp->span));
    call->as.call.callee = callee;
    call->as.call.type_args = type_args;
    call->as.call.type_arg_count = type_arg_count;
    call->as.call.args = args;
    call->as.call.arg_count = count;
    call->as.call.resolved_variant_idx = -1;
    call->as.call.resolved_iface_method_idx = -1;
    return call;
}

static QudsExpr *parse_postfix(Parser *p) {
    QudsExpr *expr = parse_primary(p);
    for (;;) {
        if (check(p, TOK_LT) && looks_like_generic_call_args(p)) {
            advance(p);
            QudsTypeRef *targs = NULL;
            size_t tcount = 0, tcap = 0;
            for (;;) {
                QudsTypeRef tr = parse_type_ref(p);
                if (tcount >= tcap) {
                    size_t nc = tcap ? tcap * 2 : 4;
                    QudsTypeRef *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsTypeRef, nc);
                    if (tcount > 0) memcpy(next, targs, sizeof(QudsTypeRef) * tcount);
                    targs = next;
                    tcap = nc;
                }
                targs[tcount++] = tr;
                if (!match(p, TOK_COMMA)) break;
            }
            match_gt_in_type(p);
            expr = parse_call_args(p, expr, targs, tcount);
        } else if (check(p, TOK_LPAREN)) {
            expr = parse_call_args(p, expr, NULL, 0);
        } else if (match(p, TOK_DOT)) {
            if (check(p, TOK_LPAREN) && peek(p, 1)->kind == TOK_IDENT && peek(p, 2)->kind == TOK_RPAREN) {
                advance(p);
                const QudsToken *vtok = advance(p);
                const QudsToken *rp = advance(p);
                QudsExpr *f = make_expr(p, EXPR_FIELD, quds_span_merge(expr->span, rp->span));
                f->as.field.object = expr;
                f->as.field.reflect_var = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
                f->as.field.field_name = f->as.field.reflect_var;
                f->as.field.field_index = -1;
                expr = f;
                continue;
            }
            if (!is_member_name_tok(cur(p)->kind)) {
                quds_diag_errorf(p->diags, cur(p)->span, "E103", "expected field or method name after '.'");
                break;
            }
            const QudsToken *ftok = advance(p);
            QudsExpr *f = make_expr(p, EXPR_FIELD, quds_span_merge(expr->span, ftok->span));
            f->as.field.object = expr;
            f->as.field.field_name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ftok->lexeme.data, ftok->lexeme.len));
            f->as.field.field_index = -1;
            expr = f;
        } else if (match(p, TOK_LBRACKET)) {
            QudsExpr *idx = parse_expr(p);
            const QudsToken *rb = cur(p);
            expect(p, TOK_RBRACKET, "expected ']' after index");
            QudsExpr *ix = make_expr(p, EXPR_INDEX, quds_span_merge(expr->span, rb->span));
            ix->as.index_expr.object = expr;
            ix->as.index_expr.index = idx;
            expr = ix;
        } else if (match(p, TOK_QUESTION)) {
            const QudsToken *qt = peek(p, 0);
            QudsExpr *tp = make_expr(p, EXPR_TRY_PROP, quds_span_merge(expr->span, qt->span));
            tp->as.try_prop.inner = expr;
            expr = tp;
        } else {
            break;
        }
    }
    return expr;
}

static QudsExpr *parse_unary(Parser *p) {
    const QudsToken *tok = cur(p);
    if (tok->kind == TOK_KW_AWAIT) {
        advance(p);
        QudsExpr *op = parse_unary(p);
        QudsExpr *e = make_expr(p, EXPR_AWAIT, quds_span_merge(tok->span, op->span));
        e->as.await_expr.inner = op;
        return e;
    }
    if (tok->kind == TOK_KW_SPAWN) {
        advance(p);
        QudsExpr *op = parse_unary(p);
        QudsExpr *e = make_expr(p, EXPR_SPAWN, quds_span_merge(tok->span, op->span));
        e->as.spawn_expr.closure = op;
        return e;
    }
    if (tok->kind == TOK_MINUS) {
        advance(p);
        QudsExpr *op = parse_unary(p);
        QudsExpr *e = make_expr(p, EXPR_UNARY, quds_span_merge(tok->span, op->span));
        e->as.unary.op = UNOP_NEG;
        e->as.unary.operand = op;
        return e;
    }
    if (tok->kind == TOK_KW_NOT || tok->kind == TOK_BANG) {
        advance(p);
        QudsExpr *op = parse_unary(p);
        QudsExpr *e = make_expr(p, EXPR_UNARY, quds_span_merge(tok->span, op->span));
        e->as.unary.op = UNOP_NOT;
        e->as.unary.operand = op;
        return e;
    }
    if (tok->kind == TOK_TILDE) {
        advance(p);
        QudsExpr *op = parse_unary(p);
        QudsExpr *e = make_expr(p, EXPR_UNARY, quds_span_merge(tok->span, op->span));
        e->as.unary.op = UNOP_BITNOT;
        e->as.unary.operand = op;
        return e;
    }
    return parse_postfix(p);
}

static QudsExpr *parse_cast(Parser *p) {
    QudsExpr *expr = parse_unary(p);
    while (match(p, TOK_KW_TO)) {
        QudsTypeRef tr = parse_type_ref(p);
        QudsExpr *c = make_expr(p, EXPR_CAST, quds_span_merge(expr->span, tr.span));
        c->as.cast.expr = expr;
        c->as.cast.target = tr;
        expr = c;
    }
    return expr;
}

static int binop_precedence(QudsTokenKind kind, QudsBinOp *out_op) {
    switch (kind) {
        case TOK_KW_OR: *out_op = BINOP_OR; return 1;
        case TOK_KW_AND: *out_op = BINOP_AND; return 2;
        case TOK_EQ: *out_op = BINOP_EQ; return 3;
        case TOK_NEQ: *out_op = BINOP_NEQ; return 3;
        case TOK_LT: *out_op = BINOP_LT; return 4;
        case TOK_LTE: *out_op = BINOP_LTE; return 4;
        case TOK_GT: *out_op = BINOP_GT; return 4;
        case TOK_GTE: *out_op = BINOP_GTE; return 4;
        case TOK_PIPE: *out_op = BINOP_BITOR; return 5;
        case TOK_CARET: *out_op = BINOP_BITXOR; return 6;
        case TOK_AMP: *out_op = BINOP_BITAND; return 7;
        case TOK_LSHIFT: *out_op = BINOP_SHL; return 8;
        case TOK_RSHIFT: *out_op = BINOP_SHR; return 8;
        case TOK_PLUS: *out_op = BINOP_ADD; return 9;
        case TOK_MINUS: *out_op = BINOP_SUB; return 9;
        case TOK_STAR: *out_op = BINOP_MUL; return 10;
        case TOK_SLASH: *out_op = BINOP_DIV; return 10;
        case TOK_TILDE_SLASH: *out_op = BINOP_IDIV; return 10;
        case TOK_PERCENT: *out_op = BINOP_MOD; return 10;
        default: return 0;
    }
}

static QudsExpr *parse_binary(Parser *p, int min_prec) {
    QudsExpr *lhs = parse_cast(p);
    for (;;) {
        QudsBinOp op;
        int prec = binop_precedence(cur(p)->kind, &op);
        if (prec < min_prec || prec == 0) break;
        advance(p);
        QudsExpr *rhs = parse_binary(p, prec + 1);
        QudsExpr *bin = make_expr(p, EXPR_BINARY, quds_span_merge(lhs->span, rhs->span));
        bin->as.binary.op = op;
        bin->as.binary.left = lhs;
        bin->as.binary.right = rhs;
        lhs = bin;
    }
    return lhs;
}

static QudsExpr *parse_coalesce(Parser *p) {
    QudsExpr *lhs = parse_binary(p, 1);
    while (match(p, TOK_QQ)) {
        QudsExpr *rhs = parse_binary(p, 1);
        QudsExpr *c = make_expr(p, EXPR_COALESCE, quds_span_merge(lhs->span, rhs->span));
        c->as.coalesce.left = lhs;
        c->as.coalesce.right = rhs;
        lhs = c;
    }
    return lhs;
}

static QudsExpr *parse_expr(Parser *p) {
    QudsExpr *lhs = parse_coalesce(p);
    while (match(p, TOK_PIPELINE)) {
        QudsExpr *rhs = parse_coalesce(p);
        if (rhs->kind == EXPR_CALL) {
            size_t nc = rhs->as.call.arg_count + 1;
            QudsArg *new_args = QUDS_ARENA_NEW_ARRAY(p->arena, QudsArg, nc);
            new_args[0].is_named = false;
            new_args[0].name = quds_sv_from_cstr("");
            new_args[0].value = lhs;
            new_args[0].span = lhs->span;
            for (size_t i = 0; i < rhs->as.call.arg_count; i++) new_args[i + 1] = rhs->as.call.args[i];
            rhs->as.call.args = new_args;
            rhs->as.call.arg_count = nc;
            rhs->span = quds_span_merge(lhs->span, rhs->span);
            lhs = rhs;
        } else {
            QudsExpr *call = make_expr(p, EXPR_CALL, quds_span_merge(lhs->span, rhs->span));
            call->as.call.callee = rhs;
            call->as.call.args = QUDS_ARENA_NEW_ARRAY(p->arena, QudsArg, 1);
            call->as.call.args[0].is_named = false;
            call->as.call.args[0].name = quds_sv_from_cstr("");
            call->as.call.args[0].value = lhs;
            call->as.call.args[0].span = lhs->span;
            call->as.call.arg_count = 1;
            call->as.call.resolved_variant_idx = -1;
            call->as.call.resolved_iface_method_idx = -1;
            lhs = call;
        }
    }
    return lhs;
}

static QudsBlock parse_suite(Parser *p) {
    QudsBlock block;
    memset(&block, 0, sizeof(block));
    block.span = cur(p)->span;

    if (!check(p, TOK_NEWLINE)) {
        QudsStmt *single = parse_stmt(p);
        block.stmts = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStmt *, 1);
        block.stmts[0] = single;
        block.count = 1;
        block.span = single->span;
        return block;
    }

    skip_newlines(p);
    if (!expect(p, TOK_INDENT, "expected indented block after ':'")) return block;

    QudsStmt **list = NULL;
    size_t count = 0, cap = 0;

    while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
        QudsStmt *st = parse_stmt(p);
        if (count >= cap) {
            size_t nc = cap ? cap * 2 : 8;
            QudsStmt **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStmt *, nc);
            if (count > 0) memcpy(next, list, sizeof(QudsStmt *) * count);
            list = next;
            cap = nc;
        }
        list[count++] = st;
    }

    expect(p, TOK_DEDENT, "expected dedent at end of block");
    block.stmts = list;
    block.count = count;
    if (count > 0) block.span = quds_span_merge(list[0]->span, list[count - 1]->span);
    return block;
}

static bool is_compound_assign(QudsTokenKind k, QudsAssignOp *out_op) {
    switch (k) {
        case TOK_PLUS_ASSIGN: *out_op = ASSIGN_ADD; return true;
        case TOK_MINUS_ASSIGN: *out_op = ASSIGN_SUB; return true;
        case TOK_STAR_ASSIGN: *out_op = ASSIGN_MUL; return true;
        case TOK_SLASH_ASSIGN: *out_op = ASSIGN_DIV; return true;
        case TOK_PERCENT_ASSIGN: *out_op = ASSIGN_MOD; return true;
        default: return false;
    }
}

static QudsStmt *parse_binding_stmt(Parser *p, bool is_shadow, bool is_var, bool is_const, QudsSpan start) {
    if (!check(p, TOK_IDENT)) {
        quds_diag_errorf(p->diags, cur(p)->span, "E104", "expected variable name in declaration");
        sync_to_newline(p);
        return make_stmt(p, STMT_BREAK, start);
    }
    const QudsToken *ntok = advance(p);
    QudsStrView name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
    bool has_type = false;
    QudsTypeRef tr;
    memset(&tr, 0, sizeof(tr));
    if (match(p, TOK_COLON)) {
        has_type = true;
        tr = parse_type_ref(p);
    }
    expect(p, TOK_ASSIGN, "expected '=' in binding declaration");
    QudsExpr *init = parse_expr(p);
    if (check(p, TOK_NEWLINE)) advance(p);
    QudsStmt *st = make_stmt(p, STMT_BINDING, quds_span_merge(start, init->span));
    st->as.binding.name = name;
    st->as.binding.is_var = is_var;
    st->as.binding.is_const = is_const;
    st->as.binding.is_shadow = is_shadow;
    st->as.binding.is_bare = (!is_var && !is_const && !is_shadow && !has_type);
    st->as.binding.has_type = has_type;
    st->as.binding.type_ref = tr;
    st->as.binding.init = init;
    return st;
}

static QudsStmt *parse_if_stmt(Parser *p) {
    QudsSpan start = cur(p)->span;
    advance(p);

    if (match(p, TOK_KW_LET)) {
        if (!check(p, TOK_IDENT)) {
            quds_diag_errorf(p->diags, cur(p)->span, "E104", "expected variable name after 'if let'");
            sync_to_newline(p);
            return make_stmt(p, STMT_BREAK, start);
        }
        const QudsToken *vtok = advance(p);
        QudsStrView vname = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
        expect(p, TOK_ASSIGN, "expected '=' in 'if let' binding");
        QudsExpr *opt_e = parse_expr(p);
        expect(p, TOK_COLON, "expected ':' after 'if let' expression");
        QudsBlock then_b = parse_suite(p);
        QudsStmt *st = make_stmt(p, STMT_IF_LET, quds_span_merge(start, then_b.span));
        st->as.if_let.var_name = vname;
        st->as.if_let.opt_expr = opt_e;
        st->as.if_let.then_body = then_b;
        skip_newlines(p);
        if (match(p, TOK_KW_ELSE)) {
            expect(p, TOK_COLON, "expected ':' after 'else'");
            st->as.if_let.has_else = true;
            st->as.if_let.else_body = parse_suite(p);
            st->span = quds_span_merge(start, st->as.if_let.else_body.span);
        }
        return st;
    }

    QudsIfBranch *branches = NULL;
    size_t count = 0, cap = 0;

    for (;;) {
        QudsIfBranch br;
        memset(&br, 0, sizeof(br));
        br.span = cur(p)->span;
        br.cond = parse_expr(p);
        expect(p, TOK_COLON, "expected ':' after if condition");
        br.body = parse_suite(p);
        br.span = quds_span_merge(br.cond->span, br.body.span);

        if (count >= cap) {
            size_t nc = cap ? cap * 2 : 4;
            QudsIfBranch *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsIfBranch, nc);
            if (count > 0) memcpy(next, branches, sizeof(QudsIfBranch) * count);
            branches = next;
            cap = nc;
        }
        branches[count++] = br;

        skip_newlines(p);
        if (!check(p, TOK_KW_ELSE)) break;
        advance(p);
        if (match(p, TOK_KW_IF)) continue;
        QudsIfBranch else_br;
        memset(&else_br, 0, sizeof(else_br));
        expect(p, TOK_COLON, "expected ':' after 'else'");
        else_br.body = parse_suite(p);
        else_br.span = else_br.body.span;
        if (count >= cap) {
            size_t nc = cap ? cap * 2 : 4;
            QudsIfBranch *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsIfBranch, nc);
            if (count > 0) memcpy(next, branches, sizeof(QudsIfBranch) * count);
            branches = next;
            cap = nc;
        }
        branches[count++] = else_br;
        break;
    }

    QudsStmt *st = make_stmt(p, STMT_IF, quds_span_merge(start, branches[count - 1].span));
    st->as.if_stmt.branches = branches;
    st->as.if_stmt.branch_count = count;
    return st;
}

static QudsStmt *parse_when_stmt(Parser *p) {
    QudsSpan start = cur(p)->span;
    advance(p); /* 'when' */
    QudsExpr *cond = parse_expr(p);
    expect(p, TOK_COLON, "expected ':' after when condition");
    QudsBlock then_b = parse_suite(p);
    QudsStmt *st = make_stmt(p, STMT_WHEN, quds_span_merge(start, then_b.span));
    st->as.when_stmt.cond = cond;
    st->as.when_stmt.then_body = then_b;
    skip_newlines(p);
    if (check(p, TOK_KW_ELSE)) {
        advance(p);
        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "when")) {
            QudsStmt *nested = parse_when_stmt(p);
            st->as.when_stmt.has_else = true;
            st->as.when_stmt.else_body.stmts = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStmt *, 1);
            st->as.when_stmt.else_body.stmts[0] = nested;
            st->as.when_stmt.else_body.count = 1;
            st->as.when_stmt.else_body.span = nested->span;
            st->span = quds_span_merge(start, nested->span);
        } else {
            expect(p, TOK_COLON, "expected ':' after 'else'");
            st->as.when_stmt.has_else = true;
            st->as.when_stmt.else_body = parse_suite(p);
            st->span = quds_span_merge(start, st->as.when_stmt.else_body.span);
        }
    }
    return st;
}

static QudsStmt *parse_stmt(Parser *p) {
    const QudsToken *tok = cur(p);

    if (tok->kind == TOK_KW_SHADOW) {
        QudsSpan start = tok->span;
        advance(p);
        bool is_var = match(p, TOK_KW_VAR);
        bool is_const = !is_var && match(p, TOK_KW_CONST);
        return parse_binding_stmt(p, true, is_var, is_const, start);
    }
    if (tok->kind == TOK_KW_VAR) {
        QudsSpan start = tok->span;
        advance(p);
        return parse_binding_stmt(p, false, true, false, start);
    }
    if (tok->kind == TOK_KW_CONST) {
        QudsSpan start = tok->span;
        advance(p);
        return parse_binding_stmt(p, false, false, true, start);
    }
    if (tok->kind == TOK_KW_DEFER) {
        QudsSpan start = tok->span;
        advance(p);
        QudsBlock body;
        if (match(p, TOK_COLON)) {
            body = parse_suite(p);
        } else {
            QudsStmt *single = parse_stmt(p);
            body.stmts = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStmt *, 1);
            body.stmts[0] = single;
            body.count = 1;
            body.span = single->span;
        }
        QudsStmt *st = make_stmt(p, STMT_DEFER, quds_span_merge(start, body.span));
        st->as.defer_stmt.body = body;
        return st;
    }
    if (tok->kind == TOK_KW_UNSAFE) {
        QudsSpan start = tok->span;
        advance(p);
        expect(p, TOK_COLON, "expected ':' after 'unsafe'");
        QudsBlock body = parse_suite(p);
        QudsStmt *st = make_stmt(p, STMT_UNSAFE, quds_span_merge(start, body.span));
        st->as.unsafe_stmt.body = body;
        return st;
    }
    if (tok->kind == TOK_IDENT && quds_sv_eq_cstr(tok->lexeme, "asm") &&
        peek(p, 1)->kind == TOK_LPAREN) {
        QudsSpan start = tok->span;
        advance(p); /* consume 'asm' */
        advance(p); /* consume '(' */
        QudsStrView tmpl = {NULL, 0};
        if (check(p, TOK_STRING_LIT)) {
            tmpl = quds_sv_from_parts(cur(p)->str_val, cur(p)->str_len);
            advance(p);
        } else {
            quds_diag_errorf(p->diags, cur(p)->span, "E115",
                             "asm(...) requires a string literal assembly template as its first argument");
        }
        QudsAsmOperand *outputs = NULL;
        size_t out_count = 0, out_cap = 0;
        QudsAsmOperand *inputs = NULL;
        size_t in_count = 0, in_cap = 0;
        QudsStrView *clobbers = NULL;
        size_t clob_count = 0, clob_cap = 0;

        while (match(p, TOK_COMMA)) {
            if (check(p, TOK_RPAREN)) break;
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "out")) {
                QudsSpan osp = cur(p)->span;
                advance(p);
                expect(p, TOK_LPAREN, "expected '(' after 'out'");
                QudsStrView cstr = {NULL, 0};
                if (check(p, TOK_STRING_LIT)) {
                    cstr = quds_sv_from_parts(cur(p)->str_val, cur(p)->str_len);
                    advance(p);
                } else {
                    quds_diag_errorf(p->diags, cur(p)->span, "E115",
                                     "expected output constraint string in out(\"=r\", var)");
                }
                expect(p, TOK_COMMA, "expected ',' between constraint and target in out(...)");
                QudsExpr *target = parse_expr(p);
                expect(p, TOK_RPAREN, "expected ')' after out(...) operand");
                if (out_count >= out_cap) {
                    size_t nc = out_cap ? out_cap * 2 : 4;
                    QudsAsmOperand *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsAsmOperand, nc);
                    if (out_count > 0) memcpy(next, outputs, sizeof(QudsAsmOperand) * out_count);
                    outputs = next;
                    out_cap = nc;
                }
                outputs[out_count].constraint = cstr;
                outputs[out_count].expr = target;
                outputs[out_count].span = quds_span_merge(osp, target->span);
                out_count++;
            } else if (check(p, TOK_KW_IN)) {
                QudsSpan isp = cur(p)->span;
                advance(p);
                expect(p, TOK_LPAREN, "expected '(' after 'in'");
                QudsStrView cstr = {NULL, 0};
                if (check(p, TOK_STRING_LIT)) {
                    cstr = quds_sv_from_parts(cur(p)->str_val, cur(p)->str_len);
                    advance(p);
                } else {
                    quds_diag_errorf(p->diags, cur(p)->span, "E115",
                                     "expected input constraint string in in(\"r\", expr)");
                }
                expect(p, TOK_COMMA, "expected ',' between constraint and value in in(...)");
                QudsExpr *val = parse_expr(p);
                expect(p, TOK_RPAREN, "expected ')' after in(...) operand");
                if (in_count >= in_cap) {
                    size_t nc = in_cap ? in_cap * 2 : 4;
                    QudsAsmOperand *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsAsmOperand, nc);
                    if (in_count > 0) memcpy(next, inputs, sizeof(QudsAsmOperand) * in_count);
                    inputs = next;
                    in_cap = nc;
                }
                inputs[in_count].constraint = cstr;
                inputs[in_count].expr = val;
                inputs[in_count].span = quds_span_merge(isp, val->span);
                in_count++;
            } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "clobber")) {
                advance(p);
                expect(p, TOK_LPAREN, "expected '(' after 'clobber'");
                if (check(p, TOK_STRING_LIT)) {
                    QudsStrView cl = quds_sv_from_parts(cur(p)->str_val, cur(p)->str_len);
                    advance(p);
                    if (clob_count >= clob_cap) {
                        size_t nc = clob_cap ? clob_cap * 2 : 4;
                        QudsStrView *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStrView, nc);
                        if (clob_count > 0) memcpy(next, clobbers, sizeof(QudsStrView) * clob_count);
                        clobbers = next;
                        clob_cap = nc;
                    }
                    clobbers[clob_count++] = cl;
                } else {
                    quds_diag_errorf(p->diags, cur(p)->span, "E115",
                                     "expected clobber string literal in clobber(\"cc\")");
                }
                expect(p, TOK_RPAREN, "expected ')' after clobber(...)");
            } else {
                quds_diag_errorf(p->diags, cur(p)->span, "E115",
                                 "expected out(...), in(...), or clobber(...) in asm(...)");
                while (!check(p, TOK_COMMA) && !check(p, TOK_RPAREN) &&
                       !check(p, TOK_NEWLINE) && !check(p, TOK_EOF)) {
                    advance(p);
                }
            }
        }
        QudsSpan end = cur(p)->span;
        expect(p, TOK_RPAREN, "expected ')' after asm(...)");
        if (check(p, TOK_NEWLINE)) advance(p);
        QudsStmt *st = make_stmt(p, STMT_ASM, quds_span_merge(start, end));
        st->as.asm_stmt.tmpl = tmpl;
        st->as.asm_stmt.outputs = outputs;
        st->as.asm_stmt.output_count = out_count;
        st->as.asm_stmt.inputs = inputs;
        st->as.asm_stmt.input_count = in_count;
        st->as.asm_stmt.clobbers = clobbers;
        st->as.asm_stmt.clobber_count = clob_count;
        return st;
    }
    if (tok->kind == TOK_KW_TASK_GROUP) {
        QudsSpan start = tok->span;
        advance(p);
        if (!check(p, TOK_IDENT)) {
            quds_diag_errorf(p->diags, cur(p)->span, "E104", "expected group name after 'task_group'");
            sync_to_newline(p);
            return make_stmt(p, STMT_BREAK, start);
        }
        const QudsToken *ntok = advance(p);
        expect(p, TOK_COLON, "expected ':' after task_group name");
        QudsBlock body = parse_suite(p);
        QudsStmt *st = make_stmt(p, STMT_TASK_GROUP, quds_span_merge(start, body.span));
        st->as.task_group.var_name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
        st->as.task_group.body = body;
        return st;
    }
    if (tok->kind == TOK_KW_MATCH) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *subj = parse_expr(p);
        expect(p, TOK_COLON, "expected ':' after match subject");
        size_t acount = 0;
        QudsMatchArm *arms = parse_match_arms(p, false, &acount);
        QudsStmt *st = make_stmt(p, STMT_MATCH, start);
        st->as.match_stmt.subject = subj;
        st->as.match_stmt.arms = arms;
        st->as.match_stmt.arm_count = acount;
        return st;
    }
    if (tok->kind == TOK_KW_USING) {
        QudsSpan start = tok->span;
        advance(p);
        if (!check(p, TOK_IDENT)) {
            quds_diag_errorf(p->diags, cur(p)->span, "E104", "expected arena variable name after 'using'");
            sync_to_newline(p);
            return make_stmt(p, STMT_BREAK, start);
        }
        const QudsToken *vtok = advance(p);
        QudsStrView vname = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
        expect(p, TOK_ASSIGN, "expected '=' in 'using <name> = Arena():'");
        QudsExpr *init = parse_expr(p);
        if (init->kind != EXPR_ARENA_NEW) {
            quds_diag_errorf(p->diags, init->span, "E113", "'using' expects 'Arena()' resource");
        }
        expect(p, TOK_COLON, "expected ':' after 'using ... = Arena()'");
        QudsBlock body = parse_suite(p);
        QudsStmt *st = make_stmt(p, STMT_USING_ARENA, quds_span_merge(start, body.span));
        st->as.using_arena.var_name = vname;
        st->as.using_arena.body = body;
        return st;
    }
    if (tok->kind == TOK_KW_TRY && peek(p, 1)->kind == TOK_COLON) {
        QudsSpan start = tok->span;
        advance(p); advance(p);
        QudsBlock try_b = parse_suite(p);
        skip_newlines(p);
        expect(p, TOK_KW_CATCH, "expected 'catch' after 'try:' block");
        if (!check(p, TOK_IDENT)) {
            quds_diag_errorf(p->diags, cur(p)->span, "E104", "expected error variable name after 'catch'");
            sync_to_newline(p);
            return make_stmt(p, STMT_BREAK, start);
        }
        const QudsToken *etok = advance(p);
        QudsStrView ename = quds_sv_from_cstr(quds_arena_strdup(p->arena, etok->lexeme.data, etok->lexeme.len));
        expect(p, TOK_COLON, "expected ':' after 'catch <err>'");
        QudsBlock catch_b = parse_suite(p);
        QudsStmt *st = make_stmt(p, STMT_TRY_CATCH, quds_span_merge(start, catch_b.span));
        st->as.try_catch.try_body = try_b;
        st->as.try_catch.err_name = ename;
        st->as.try_catch.catch_body = catch_b;
        return st;
    }
    if (tok->kind == TOK_KW_IF) return parse_if_stmt(p);
    if (tok->kind == TOK_IDENT && quds_sv_eq_cstr(tok->lexeme, "when") &&
        peek(p, 1)->kind != TOK_COLON && peek(p, 1)->kind != TOK_ASSIGN &&
        peek(p, 1)->kind != TOK_LPAREN && peek(p, 1)->kind != TOK_DOT &&
        peek(p, 1)->kind != TOK_LBRACKET) {
        return parse_when_stmt(p);
    }
    if (tok->kind == TOK_KW_WHILE) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *cond = parse_expr(p);
        expect(p, TOK_COLON, "expected ':' after while condition");
        QudsBlock body = parse_suite(p);
        QudsStmt *st = make_stmt(p, STMT_WHILE, quds_span_merge(start, body.span));
        st->as.while_stmt.cond = cond;
        st->as.while_stmt.body = body;
        return st;
    }
    if (tok->kind == TOK_KW_FOR) {
        QudsSpan start = tok->span;
        advance(p);
        if (!check(p, TOK_IDENT)) {
            quds_diag_errorf(p->diags, cur(p)->span, "E105", "expected loop variable name after 'for'");
            sync_to_newline(p);
            return make_stmt(p, STMT_BREAK, start);
        }
        const QudsToken *vtok = advance(p);
        QudsStrView vname = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
        expect(p, TOK_KW_IN, "expected 'in' after loop variable");
        QudsExpr *first_expr = parse_expr(p);

        if (check(p, TOK_DOT_DOT) || check(p, TOK_DOT_DOT_LT)) {
            bool inclusive = match(p, TOK_DOT_DOT);
            if (!inclusive) advance(p);
            QudsExpr *range_end = parse_expr(p);
            QudsExpr *step_expr = NULL;
            if (match(p, TOK_KW_STEP)) step_expr = parse_expr(p);
            expect(p, TOK_COLON, "expected ':' after for-loop header");
            QudsBlock body = parse_suite(p);
            QudsStmt *st = make_stmt(p, STMT_FOR_RANGE, quds_span_merge(start, body.span));
            st->as.for_range.var_name = vname;
            st->as.for_range.start = first_expr;
            st->as.for_range.end = range_end;
            st->as.for_range.step = step_expr;
            st->as.for_range.inclusive = inclusive;
            st->as.for_range.body = body;
            return st;
        }
        expect(p, TOK_COLON, "expected ':' after for-in iterable");
        QudsBlock body = parse_suite(p);
        QudsStmt *st = make_stmt(p, STMT_FOR_IN, quds_span_merge(start, body.span));
        st->as.for_in.var_name = vname;
        st->as.for_in.iterable = first_expr;
        st->as.for_in.body = body;
        return st;
    }
    if (tok->kind == TOK_KW_REPEAT) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *count = parse_expr(p);
        expect(p, TOK_COLON, "expected ':' after repeat count");
        QudsBlock body = parse_suite(p);
        QudsStmt *st = make_stmt(p, STMT_REPEAT, quds_span_merge(start, body.span));
        st->as.repeat_stmt.count = count;
        st->as.repeat_stmt.body = body;
        return st;
    }
    if (tok->kind == TOK_KW_RETURN) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *val = NULL;
        if (!check(p, TOK_NEWLINE) && !check(p, TOK_EOF) && !check(p, TOK_DEDENT)) val = parse_expr(p);
        if (check(p, TOK_NEWLINE)) advance(p);
        QudsStmt *st = make_stmt(p, STMT_RETURN, val ? quds_span_merge(start, val->span) : start);
        st->as.ret.value = val;
        return st;
    }
    if (tok->kind == TOK_KW_BREAK) {
        QudsSpan start = tok->span;
        advance(p);
        if (check(p, TOK_NEWLINE)) advance(p);
        return make_stmt(p, STMT_BREAK, start);
    }
    if (tok->kind == TOK_KW_CONTINUE) {
        QudsSpan start = tok->span;
        advance(p);
        if (check(p, TOK_NEWLINE)) advance(p);
        return make_stmt(p, STMT_CONTINUE, start);
    }
    if (tok->kind == TOK_KW_PRINT) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *val = NULL;
        if (match(p, TOK_LPAREN)) {
            val = parse_expr(p);
            expect(p, TOK_RPAREN, "expected ')' after print argument");
        } else {
            val = parse_expr(p);
        }
        if (check(p, TOK_NEWLINE)) advance(p);
        QudsStmt *st = make_stmt(p, STMT_PRINT, quds_span_merge(start, val->span));
        st->as.print_stmt.value = val;
        return st;
    }
    if (tok->kind == TOK_KW_PANIC) {
        QudsSpan start = tok->span;
        advance(p);
        QudsExpr *val = NULL;
        if (match(p, TOK_LPAREN)) {
            val = parse_expr(p);
            expect(p, TOK_RPAREN, "expected ')' after panic argument");
        } else {
            val = parse_expr(p);
        }
        if (check(p, TOK_NEWLINE)) advance(p);
        QudsStmt *st = make_stmt(p, STMT_PANIC, quds_span_merge(start, val->span));
        st->as.panic_stmt.value = val;
        return st;
    }

    if (tok->kind == TOK_IDENT && (peek(p, 1)->kind == TOK_COLON || peek(p, 1)->kind == TOK_ASSIGN)) {
        return parse_binding_stmt(p, false, false, false, tok->span);
    }

    QudsExpr *lhs = parse_expr(p);

    if (lhs->kind == EXPR_IDENT && can_start_juxtaposed_arg(cur(p)->kind)) {
        QudsExpr *arg_expr = parse_expr(p);
        QudsExpr *call = make_expr(p, EXPR_CALL, quds_span_merge(lhs->span, arg_expr->span));
        call->as.call.callee = lhs;
        call->as.call.args = QUDS_ARENA_NEW_ARRAY(p->arena, QudsArg, 1);
        call->as.call.args[0].is_named = false;
        call->as.call.args[0].name = quds_sv_from_cstr("");
        call->as.call.args[0].value = arg_expr;
        call->as.call.args[0].span = arg_expr->span;
        call->as.call.arg_count = 1;
        call->as.call.resolved_variant_idx = -1;
        call->as.call.resolved_iface_method_idx = -1;
        lhs = call;
    }

    QudsAssignOp aop = ASSIGN_EQ;
    if (match(p, TOK_ASSIGN)) {
        QudsExpr *rhs = parse_expr(p);
        if (check(p, TOK_NEWLINE)) advance(p);
        QudsStmt *st = make_stmt(p, STMT_ASSIGN, quds_span_merge(lhs->span, rhs->span));
        st->as.assign.target = lhs;
        st->as.assign.op = ASSIGN_EQ;
        st->as.assign.value = rhs;
        return st;
    }
    if (is_compound_assign(cur(p)->kind, &aop)) {
        advance(p);
        QudsExpr *rhs = parse_expr(p);
        if (check(p, TOK_NEWLINE)) advance(p);
        QudsStmt *st = make_stmt(p, STMT_ASSIGN, quds_span_merge(lhs->span, rhs->span));
        st->as.assign.target = lhs;
        st->as.assign.op = aop;
        st->as.assign.value = rhs;
        return st;
    }

    if (check(p, TOK_NEWLINE)) advance(p);
    QudsStmt *st = make_stmt(p, STMT_EXPR, lhs->span);
    st->as.expr_stmt.expr = lhs;
    return st;
}

static void parse_type_param_list(Parser *p, QudsStrView **out_params, size_t *out_count,
                                  QudsTypeParamBounds **out_bounds) {
    *out_params = NULL;
    *out_count = 0;
    *out_bounds = NULL;
    if (!match(p, TOK_LT)) return;
    QudsStrView *list = NULL;
    QudsTypeParamBounds *bounds = NULL;
    bool any_bound = false;
    size_t count = 0, cap = 0;
    for (;;) {
        if (!check(p, TOK_IDENT)) {
            quds_diag_errorf(p->diags, cur(p)->span, "E101", "expected generic type parameter name");
            break;
        }
        const QudsToken *tok = advance(p);
        if (count >= cap) {
            size_t nc = cap ? cap * 2 : 4;
            QudsStrView *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStrView, nc);
            if (count > 0) memcpy(next, list, sizeof(QudsStrView) * count);
            QudsTypeParamBounds *nb = QUDS_ARENA_NEW_ARRAY(p->arena, QudsTypeParamBounds, nc);
            memset(nb, 0, sizeof(QudsTypeParamBounds) * nc);
            if (count > 0) memcpy(nb, bounds, sizeof(QudsTypeParamBounds) * count);
            list = next;
            bounds = nb;
            cap = nc;
        }
        list[count] = quds_sv_from_cstr(quds_arena_strdup(p->arena, tok->lexeme.data, tok->lexeme.len));
        if (match(p, TOK_COLON)) {
            /* Constraint list: `T: Iface` or `T: A + B` */
            QudsTypeRef *refs = NULL;
            size_t rc = 0, rcap = 0;
            do {
                QudsTypeRef r = parse_type_ref(p);
                if (rc >= rcap) {
                    size_t nc = rcap ? rcap * 2 : 2;
                    QudsTypeRef *nr = QUDS_ARENA_NEW_ARRAY(p->arena, QudsTypeRef, nc);
                    if (rc > 0) memcpy(nr, refs, sizeof(QudsTypeRef) * rc);
                    refs = nr; rcap = nc;
                }
                refs[rc++] = r;
            } while (match(p, TOK_PLUS));
            bounds[count].refs = refs;
            bounds[count].count = rc;
            any_bound = true;
        }
        count++;
        if (!match(p, TOK_COMMA)) break;
    }
    expect(p, TOK_GT, "expected '>' after generic type parameters");
    *out_params = list;
    *out_count = count;
    if (any_bound) *out_bounds = bounds;
}

static QudsFuncDecl *parse_func_after_name(Parser *p, QudsStrView name, QudsSpan start_span,
                                           QudsValueClassDecl *owner_vc,
                                           QudsClassDecl *owner_cls, bool is_noalloc,
                                           bool signature_only, bool is_extern) {
    QudsFuncDecl *fn = QUDS_ARENA_NEW(p->arena, QudsFuncDecl);
    fn->name = name;
    fn->owner_vclass = owner_vc;
    fn->owner_class = owner_cls;
    fn->is_noalloc = is_noalloc;
    fn->is_extern = is_extern;
    fn->is_signature_only = signature_only;
    fn->span = start_span;
    fn->resolved_return_type = quds_type_primitive(TY_UNKNOWN);

    if (!signature_only) parse_type_param_list(p, &fn->type_params, &fn->type_param_count, &fn->type_param_bounds);

    expect(p, TOK_LPAREN, "expected '(' after function name");
    QudsParam *params = NULL;
    size_t pcount = 0, pcap = 0;
    if (!check(p, TOK_RPAREN)) {
        for (;;) {
            QudsParam param;
            memset(&param, 0, sizeof(param));
            QudsSpan pstart = cur(p)->span;
            param.is_mut = match(p, TOK_KW_MUT);
            if (!param.is_mut) param.is_take = match(p, TOK_KW_TAKE);
            if (!check(p, TOK_IDENT)) {
                quds_diag_errorf(p->diags, cur(p)->span, "E107", "expected parameter name");
                break;
            }
            const QudsToken *ptok = advance(p);
            param.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ptok->lexeme.data, ptok->lexeme.len));
            expect(p, TOK_COLON, "expected ':' after parameter name");
            param.type_ref = parse_type_ref(p);
            param.span = quds_span_merge(pstart, param.type_ref.span);
            if (check(p, TOK_ELLIPSIS)) {
                /* Variadic: `xs: T...` is received as a zero-copy Slice<T>. */
                const QudsToken *et = advance(p);
                QudsTypeRef *elem = QUDS_ARENA_NEW(p->arena, QudsTypeRef);
                *elem = param.type_ref;
                QudsTypeRef sl;
                memset(&sl, 0, sizeof(sl));
                sl.name = quds_sv_from_cstr("Slice");
                sl.type_args = elem;
                sl.type_arg_count = 1;
                sl.span = quds_span_merge(param.type_ref.span, et->span);
                param.type_ref = sl;
                param.is_variadic = true;
                param.span = quds_span_merge(pstart, et->span);
                if (param.is_mut || param.is_take) {
                    quds_diag_errorf(p->diags, param.span, "E107", "variadic parameter cannot be 'mut' or 'take'");
                }
                if (!check(p, TOK_RPAREN)) {
                    quds_diag_errorf(p->diags, cur(p)->span, "E107", "variadic parameter must be the last parameter");
                }
            }
            if (match(p, TOK_ASSIGN)) {
                param.default_expr = parse_expr(p);
                if (param.default_expr) {
                    param.span = quds_span_merge(pstart, param.default_expr->span);
                }
            }

            if (pcount >= pcap) {
                size_t nc = pcap ? pcap * 2 : 4;
                QudsParam *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsParam, nc);
                if (pcount > 0) memcpy(next, params, sizeof(QudsParam) * pcount);
                params = next;
                pcap = nc;
            }
            params[pcount++] = param;
            if (!match(p, TOK_COMMA)) break;
            if (check(p, TOK_RPAREN)) break;
        }
    }
    expect(p, TOK_RPAREN, "expected ')' after parameter list");
    fn->params = params;
    fn->param_count = pcount;

    if (match(p, TOK_ARROW)) {
        fn->has_return_type = true;
        fn->return_type_ref = parse_type_ref(p);
    }

    if (signature_only) {
        if (check(p, TOK_NEWLINE)) advance(p);
        return fn;
    }

    if (match(p, TOK_ASSIGN)) {
        fn->is_expr_body = true;
        fn->expr_body = parse_expr(p);
        fn->span = quds_span_merge(fn->span, fn->expr_body->span);
        if (check(p, TOK_NEWLINE)) advance(p);
    } else if (match(p, TOK_COLON)) {
        fn->is_expr_body = false;
        fn->block_body = parse_suite(p);
        fn->span = quds_span_merge(fn->span, fn->block_body.span);
    } else {
        quds_diag_errorf(p->diags, cur(p)->span, "E108", "expected ':' or '=' to start function body");
        sync_to_newline(p);
    }
    return fn;
}

static QudsFuncDecl *parse_func_decl(Parser *p, QudsValueClassDecl *owner_vc,
                                     QudsClassDecl *owner_cls, bool is_noalloc,
                                     bool signature_only, bool is_extern) {
    const QudsToken *ntok = advance(p);
    QudsStrView name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
    return parse_func_after_name(p, name, ntok->span, owner_vc, owner_cls, is_noalloc, signature_only, is_extern);
}

static bool is_overloadable_op_tok(QudsTokenKind k) {
    switch (k) {
        case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH:
        case TOK_TILDE_SLASH: case TOK_PERCENT:
        case TOK_EQ: case TOK_NEQ: case TOK_LT: case TOK_LTE: case TOK_GT: case TOK_GTE:
        case TOK_LBRACKET:
            return true;
        default:
            return false;
    }
}

static QudsFuncDecl *parse_operator_decl(Parser *p, QudsValueClassDecl *owner_vc,
                                         QudsClassDecl *owner_cls, bool is_noalloc) {
    QudsSpan start = cur(p)->span;
    advance(p); /* 'operator' */
    QudsTokenKind ok = cur(p)->kind;
    QudsBinOp bop = BINOP_ADD;
    bool is_index = false;
    const char *syn_name = "__op_add";
    switch (ok) {
        case TOK_PLUS:        bop = BINOP_ADD;  syn_name = "__op_add"; advance(p); break;
        case TOK_MINUS:       bop = BINOP_SUB;  syn_name = "__op_sub"; advance(p); break;
        case TOK_STAR:        bop = BINOP_MUL;  syn_name = "__op_mul"; advance(p); break;
        case TOK_SLASH:       bop = BINOP_DIV;  syn_name = "__op_div"; advance(p); break;
        case TOK_TILDE_SLASH: bop = BINOP_IDIV; syn_name = "__op_idiv"; advance(p); break;
        case TOK_PERCENT:     bop = BINOP_MOD;  syn_name = "__op_mod"; advance(p); break;
        case TOK_EQ:          bop = BINOP_EQ;   syn_name = "__op_eq"; advance(p); break;
        case TOK_NEQ:         bop = BINOP_NEQ;  syn_name = "__op_neq"; advance(p); break;
        case TOK_LT:          bop = BINOP_LT;   syn_name = "__op_lt"; advance(p); break;
        case TOK_LTE:         bop = BINOP_LTE;  syn_name = "__op_lte"; advance(p); break;
        case TOK_GT:          bop = BINOP_GT;   syn_name = "__op_gt"; advance(p); break;
        case TOK_GTE:         bop = BINOP_GTE;  syn_name = "__op_gte"; advance(p); break;
        case TOK_LBRACKET:
            is_index = true;
            syn_name = "__op_index";
            advance(p);
            expect(p, TOK_RBRACKET, "expected ']' after '[' in operator []");
            break;
        default:
            quds_diag_errorf(p->diags, cur(p)->span, "E110", "unsupported operator symbol in operator declaration");
            advance(p);
            break;
    }
    QudsFuncDecl *fn = parse_func_after_name(p, quds_sv_from_cstr(syn_name), start,
                                             owner_vc, owner_cls, is_noalloc, false, false);
    fn->is_operator = true;
    fn->is_op_index = is_index;
    if (ok == TOK_MINUS && fn->param_count == 0) {
        fn->is_op_unary = true;
        fn->op_un = UNOP_NEG;
        fn->name = quds_sv_from_cstr("__op_neg");
    } else {
        fn->op_bin = bop;
    }
    return fn;
}

static void parse_property_decls(Parser *p, QudsValueClassDecl *owner_vc,
                                 QudsClassDecl *owner_cls, bool is_noalloc,
                                 bool is_pub, bool is_priv, bool is_ext,
                                 QudsFuncDecl ***methods, size_t *mcount, size_t *mcap) {
    QudsSpan start = cur(p)->span;
    advance(p); /* 'property' */
    if (!is_member_name_tok(cur(p)->kind)) {
        quds_diag_errorf(p->diags, cur(p)->span, "E110", "expected property name after 'property'");
        sync_to_newline(p);
        return;
    }
    const QudsToken *ptok = advance(p);
    QudsStrView pname = quds_sv_from_cstr(quds_arena_strdup(p->arena, ptok->lexeme.data, ptok->lexeme.len));
    expect(p, TOK_COLON, "expected ':' after property name");
    QudsTypeRef prop_tr = parse_type_ref(p);

    if (match(p, TOK_ASSIGN)) {
        /* Concise getter-only property: `property area: f64 = self.w * self.h` */
        QudsExpr *expr = parse_expr(p);
        if (check(p, TOK_NEWLINE)) advance(p);
        QudsFuncDecl *g = QUDS_ARENA_NEW(p->arena, QudsFuncDecl);
        char gname[128];
        int gn = snprintf(gname, sizeof(gname), "__get_%.*s", (int)pname.len, pname.data);
        g->name = quds_sv_from_cstr(quds_arena_strdup(p->arena, gname, (size_t)(gn > 0 ? gn : 6)));
        g->prop_name = pname;
        g->is_prop_getter = true;
        g->is_extension = is_ext;
        g->owner_vclass = owner_vc;
        g->owner_class = owner_cls;
        g->is_noalloc = is_noalloc;
        g->is_pub = is_pub;
        g->is_private = is_priv;
        g->has_return_type = true;
        g->return_type_ref = prop_tr;
        g->resolved_return_type = quds_type_primitive(TY_UNKNOWN);
        g->is_expr_body = true;
        g->expr_body = expr;
        g->span = quds_span_merge(start, expr->span);
        if (*mcount >= *mcap) {
            size_t nc = *mcap ? (*mcap) * 2 : 4;
            QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
            if (*mcount > 0) memcpy(next, *methods, sizeof(QudsFuncDecl *) * (*mcount));
            *methods = next; *mcap = nc;
        }
        (*methods)[(*mcount)++] = g;
        return;
    }

    expect(p, TOK_COLON, "expected ':' or '=' after property type");
    skip_newlines(p);
    if (!expect(p, TOK_INDENT, "expected indented get/set block for property")) return;

    while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "get")) {
            QudsSpan gstart = cur(p)->span;
            advance(p);
            if (match(p, TOK_LPAREN)) expect(p, TOK_RPAREN, "expected ')' after 'get('");
            QudsFuncDecl *g = QUDS_ARENA_NEW(p->arena, QudsFuncDecl);
            char gname[128];
            int gn = snprintf(gname, sizeof(gname), "__get_%.*s", (int)pname.len, pname.data);
            g->name = quds_sv_from_cstr(quds_arena_strdup(p->arena, gname, (size_t)(gn > 0 ? gn : 6)));
            g->prop_name = pname;
            g->is_prop_getter = true;
            g->is_extension = is_ext;
            g->owner_vclass = owner_vc;
            g->owner_class = owner_cls;
            g->is_noalloc = is_noalloc;
            g->is_pub = is_pub;
            g->is_private = is_priv;
            g->has_return_type = true;
            g->return_type_ref = prop_tr;
            g->resolved_return_type = quds_type_primitive(TY_UNKNOWN);
            if (match(p, TOK_ASSIGN)) {
                g->is_expr_body = true;
                g->expr_body = parse_expr(p);
                g->span = quds_span_merge(gstart, g->expr_body->span);
                if (check(p, TOK_NEWLINE)) advance(p);
            } else if (match(p, TOK_COLON)) {
                g->is_expr_body = false;
                g->block_body = parse_suite(p);
                g->span = quds_span_merge(gstart, g->block_body.span);
            } else {
                quds_diag_errorf(p->diags, cur(p)->span, "E108", "expected ':' or '=' after 'get'");
                sync_to_newline(p);
            }
            if (*mcount >= *mcap) {
                size_t nc = *mcap ? (*mcap) * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (*mcount > 0) memcpy(next, *methods, sizeof(QudsFuncDecl *) * (*mcount));
                *methods = next; *mcap = nc;
            }
            (*methods)[(*mcount)++] = g;
        } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "set")) {
            QudsSpan sstart = cur(p)->span;
            advance(p);
            expect(p, TOK_LPAREN, "expected '(' after 'set'");
            QudsParam sparam;
            memset(&sparam, 0, sizeof(sparam));
            if (check(p, TOK_IDENT)) {
                const QudsToken *vtok = advance(p);
                sparam.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
                sparam.span = vtok->span;
            } else {
                quds_diag_errorf(p->diags, cur(p)->span, "E107", "expected parameter name in property setter");
                sparam.name = quds_sv_from_cstr("value");
                sparam.span = cur(p)->span;
            }
            if (match(p, TOK_COLON)) {
                sparam.type_ref = parse_type_ref(p);
            } else {
                sparam.type_ref = prop_tr;
            }
            expect(p, TOK_RPAREN, "expected ')' after setter parameter");
            QudsFuncDecl *sf = QUDS_ARENA_NEW(p->arena, QudsFuncDecl);
            char sname[128];
            int sn = snprintf(sname, sizeof(sname), "__set_%.*s", (int)pname.len, pname.data);
            sf->name = quds_sv_from_cstr(quds_arena_strdup(p->arena, sname, (size_t)(sn > 0 ? sn : 6)));
            sf->prop_name = pname;
            sf->is_prop_setter = true;
            sf->is_extension = is_ext;
            sf->owner_vclass = owner_vc;
            sf->owner_class = owner_cls;
            sf->is_noalloc = is_noalloc;
            sf->is_pub = is_pub;
            sf->is_private = is_priv;
            sf->params = QUDS_ARENA_NEW_ARRAY(p->arena, QudsParam, 1);
            sf->params[0] = sparam;
            sf->param_count = 1;
            sf->has_return_type = false;
            sf->resolved_return_type = quds_type_primitive(TY_VOID);
            if (match(p, TOK_ASSIGN)) {
                QudsExpr *se = parse_expr(p);
                QudsStmt *es = make_stmt(p, STMT_EXPR, se->span);
                es->as.expr_stmt.expr = se;
                sf->is_expr_body = false;
                sf->block_body.stmts = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStmt *, 1);
                sf->block_body.stmts[0] = es;
                sf->block_body.count = 1;
                sf->block_body.span = se->span;
                sf->span = quds_span_merge(sstart, se->span);
                if (check(p, TOK_NEWLINE)) advance(p);
            } else if (match(p, TOK_COLON)) {
                sf->is_expr_body = false;
                sf->block_body = parse_suite(p);
                sf->span = quds_span_merge(sstart, sf->block_body.span);
            } else {
                quds_diag_errorf(p->diags, cur(p)->span, "E108", "expected ':' or '=' after 'set(...)'");
                sync_to_newline(p);
            }
            if (*mcount >= *mcap) {
                size_t nc = *mcap ? (*mcap) * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (*mcount > 0) memcpy(next, *methods, sizeof(QudsFuncDecl *) * (*mcount));
                *methods = next; *mcap = nc;
            }
            (*methods)[(*mcount)++] = sf;
        } else {
            quds_diag_errorf(p->diags, cur(p)->span, "E110", "expected 'get' or 'set' inside property '%s'", pname.data);
            sync_to_newline(p);
        }
    }
    expect(p, TOK_DEDENT, "expected dedent after property body");
}

static QudsValueClassDecl *parse_value_class(Parser *p, bool is_union) {
    QudsSpan start = cur(p)->span;
    advance(p);
    if (!is_union) {
        expect(p, TOK_KW_CLASS, "expected 'class' after 'value'");
    }
    if (!check(p, TOK_IDENT)) {
        quds_diag_errorf(p->diags, cur(p)->span, "E109",
                         is_union ? "expected union name" : "expected value class name");
        sync_to_newline(p);
        return NULL;
    }
    const QudsToken *ntok = advance(p);
    QudsValueClassDecl *vc = QUDS_ARENA_NEW(p->arena, QudsValueClassDecl);
    vc->name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
    vc->is_union = is_union;
    vc->span = quds_span_merge(start, ntok->span);

    parse_type_param_list(p, &vc->type_params, &vc->type_param_count, &vc->type_param_bounds);

    expect(p, TOK_COLON, "expected ':' after value class name");
    skip_newlines(p);
    if (!expect(p, TOK_INDENT, "expected indented body for value class")) return vc;

    QudsFieldDecl *fields = NULL;
    size_t fcount = 0, fcap = 0;
    QudsFuncDecl **methods = NULL;
    size_t mcount = 0, mcap = 0;
    QudsFuncDecl **static_methods = NULL;
    size_t smcount = 0, smcap = 0;
    QudsFuncDecl **casts = NULL;
    size_t ccount = 0, ccap = 0;

    while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
        bool m_noalloc = false;
        bool m_pub = false;
        bool m_priv = false;
        for (;;) {
            if (match(p, TOK_AT)) {
                if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "noalloc")) {
                    advance(p);
                    m_noalloc = true;
                } else {
                    quds_diag_errorf(p->diags, cur(p)->span, "E114", "unknown annotation");
                    if (check(p, TOK_IDENT)) advance(p);
                }
                skip_newlines(p);
                continue;
            }
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "public") &&
                peek(p, 1)->kind != TOK_COLON && peek(p, 1)->kind != TOK_LPAREN) {
                advance(p); m_pub = true; continue;
            }
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "private") &&
                peek(p, 1)->kind != TOK_COLON && peek(p, 1)->kind != TOK_LPAREN) {
                advance(p); m_priv = true; continue;
            }
            break;
        }
        bool is_imp_cast = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "implicit") &&
                           peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "cast") &&
                           peek(p, 2)->kind == TOK_LPAREN;
        bool is_exp_cast = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "explicit") &&
                           peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "cast") &&
                           peek(p, 2)->kind == TOK_LPAREN;
        bool is_static_fn = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "static") &&
                            is_member_name_tok(peek(p, 1)->kind) &&
                            (peek(p, 2)->kind == TOK_LPAREN || peek(p, 2)->kind == TOK_LT ||
                             (quds_sv_eq_cstr(peek(p, 1)->lexeme, "init") && is_member_name_tok(peek(p, 2)->kind)));
        bool is_factory_init = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "factory") &&
                               peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "init") &&
                               is_member_name_tok(peek(p, 2)->kind) && peek(p, 3)->kind == TOK_LPAREN;
        bool is_named_init = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "init") &&
                             is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_LPAREN;
        bool is_prop = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "property") &&
                       is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_COLON;
        bool is_op = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "operator") &&
                     is_overloadable_op_tok(peek(p, 1)->kind);

        if (is_imp_cast || is_exp_cast) {
            advance(p); /* consume 'implicit' / 'explicit' */
            QudsFuncDecl *cf = parse_func_decl(p, NULL, NULL, m_noalloc, false, false);
            cf->is_pub = m_pub;
            cf->is_private = m_priv;
            cf->is_cast = true;
            cf->is_implicit_cast = is_imp_cast;
            cf->cast_owner_vclass = vc;
            if (ccount >= ccap) {
                size_t nc = ccap ? ccap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (ccount > 0) memcpy(next, casts, sizeof(QudsFuncDecl *) * ccount);
                casts = next;
                ccap = nc;
            }
            casts[ccount++] = cf;
        } else if (is_static_fn || is_factory_init || is_named_init) {
            bool is_finit = is_factory_init || is_named_init;
            if (is_factory_init) {
                advance(p); /* 'factory' */
                advance(p); /* 'init' */
            } else if (is_named_init) {
                advance(p); /* 'init' */
            } else {
                advance(p); /* 'static' */
                if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "init") &&
                    is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_LPAREN) {
                    advance(p);
                    is_finit = true;
                }
            }
            QudsFuncDecl *sm = parse_func_decl(p, NULL, NULL, m_noalloc, false, false);
            sm->is_pub = m_pub;
            sm->is_private = m_priv;
            sm->is_static = true;
            sm->is_factory_init = is_finit;
            sm->cast_owner_vclass = vc;
            if (smcount >= smcap) {
                size_t nc = smcap ? smcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (smcount > 0) memcpy(next, static_methods, sizeof(QudsFuncDecl *) * smcount);
                static_methods = next;
                smcap = nc;
            }
            static_methods[smcount++] = sm;
        } else if (is_prop) {
            parse_property_decls(p, vc, NULL, m_noalloc, m_pub, m_priv, false,
                                 &methods, &mcount, &mcap);
        } else if (is_op) {
            QudsFuncDecl *opfn = parse_operator_decl(p, vc, NULL, m_noalloc);
            opfn->is_pub = m_pub;
            opfn->is_private = m_priv;
            if (mcount >= mcap) {
                size_t nc = mcap ? mcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (mcount > 0) memcpy(next, methods, sizeof(QudsFuncDecl *) * mcount);
                methods = next;
                mcap = nc;
            }
            methods[mcount++] = opfn;
        } else if (is_member_name_tok(cur(p)->kind) && (peek(p, 1)->kind == TOK_LPAREN || peek(p, 1)->kind == TOK_LT)) {
            QudsFuncDecl *m = parse_func_decl(p, vc, NULL, m_noalloc, false, false);
            m->is_pub = m_pub;
            m->is_private = m_priv;
            if (mcount >= mcap) {
                size_t nc = mcap ? mcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (mcount > 0) memcpy(next, methods, sizeof(QudsFuncDecl *) * mcount);
                methods = next;
                mcap = nc;
            }
            methods[mcount++] = m;
        } else if (is_member_name_tok(cur(p)->kind) && peek(p, 1)->kind == TOK_COLON) {
            const QudsToken *ftok = advance(p);
            advance(p);
            QudsFieldDecl fd;
            memset(&fd, 0, sizeof(fd));
            fd.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ftok->lexeme.data, ftok->lexeme.len));
            fd.type_ref = parse_type_ref(p);
            fd.span = quds_span_merge(ftok->span, fd.type_ref.span);
            if (match(p, TOK_ASSIGN)) {
                fd.default_expr = parse_expr(p);
                fd.span = quds_span_merge(fd.span, fd.default_expr->span);
            }
            if (check(p, TOK_NEWLINE)) advance(p);
            if (fcount >= fcap) {
                size_t nc = fcap ? fcap * 2 : 4;
                QudsFieldDecl *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFieldDecl, nc);
                if (fcount > 0) memcpy(next, fields, sizeof(QudsFieldDecl) * fcount);
                fields = next;
                fcap = nc;
            }
            fields[fcount++] = fd;
        } else {
            quds_diag_errorf(p->diags, cur(p)->span, "E110",
                             "expected field, method, static, property, operator, or cast declaration inside value class '%s'", vc->name.data);
            sync_to_newline(p);
        }
    }

    expect(p, TOK_DEDENT, "expected dedent after value class body");
    vc->fields = fields;
    vc->field_count = fcount;
    vc->methods = methods;
    vc->method_count = mcount;
    vc->static_methods = static_methods;
    vc->static_method_count = smcount;
    vc->casts = casts;
    vc->cast_count = ccount;
    return vc;
}

static QudsInterfaceDecl *parse_interface(Parser *p) {
    QudsSpan start = cur(p)->span;
    advance(p); /* 'interface' */
    if (!check(p, TOK_IDENT)) {
        quds_diag_errorf(p->diags, cur(p)->span, "E109", "expected interface name");
        sync_to_newline(p);
        return NULL;
    }
    const QudsToken *ntok = advance(p);
    QudsInterfaceDecl *ifc = QUDS_ARENA_NEW(p->arena, QudsInterfaceDecl);
    ifc->name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
    ifc->span = quds_span_merge(start, ntok->span);

    expect(p, TOK_COLON, "expected ':' after interface name");
    skip_newlines(p);
    if (!expect(p, TOK_INDENT, "expected indented body for interface")) return ifc;

    QudsFuncDecl **methods = NULL;
    size_t mcount = 0, mcap = 0;
    while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
        if (is_member_name_tok(cur(p)->kind) && peek(p, 1)->kind == TOK_LPAREN) {
            QudsFuncDecl *sig = parse_func_decl(p, NULL, NULL, false, true, false);
            if (mcount >= mcap) {
                size_t nc = mcap ? mcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (mcount > 0) memcpy(next, methods, sizeof(QudsFuncDecl *) * mcount);
                methods = next;
                mcap = nc;
            }
            methods[mcount++] = sig;
        } else {
            quds_diag_errorf(p->diags, cur(p)->span, "E110", "expected method signature inside interface");
            sync_to_newline(p);
        }
    }
    expect(p, TOK_DEDENT, "expected dedent after interface body");
    ifc->methods = methods;
    ifc->method_count = mcount;
    return ifc;
}

static QudsClassDecl *parse_heap_class(Parser *p) {
    QudsSpan start = cur(p)->span;
    advance(p); /* 'class' */
    if (!check(p, TOK_IDENT)) {
        quds_diag_errorf(p->diags, cur(p)->span, "E109", "expected class name");
        sync_to_newline(p);
        return NULL;
    }
    const QudsToken *ntok = advance(p);
    QudsClassDecl *cls = QUDS_ARENA_NEW(p->arena, QudsClassDecl);
    cls->name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
    cls->span = quds_span_merge(start, ntok->span);
    parse_type_param_list(p, &cls->type_params, &cls->type_param_count, &cls->type_param_bounds);

    if (match(p, TOK_KW_EXTENDS)) {
        if (check(p, TOK_IDENT)) {
            const QudsToken *bt = advance(p);
            QudsStrView first = quds_sv_from_cstr(quds_arena_strdup(p->arena, bt->lexeme.data, bt->lexeme.len));
            if (match(p, TOK_DOT) && check(p, TOK_IDENT)) {
                const QudsToken *bt2 = advance(p);
                cls->base_mod_alias = first;
                cls->base_name = quds_sv_from_cstr(quds_arena_strdup(p->arena, bt2->lexeme.data, bt2->lexeme.len));
            } else {
                cls->base_name = first;
            }
        }
    }
    if (match(p, TOK_KW_IMPLEMENTS)) {
        QudsStrView *aliases = NULL;
        QudsStrView *names = NULL;
        size_t count = 0, cap = 0;
        for (;;) {
            if (!check(p, TOK_IDENT)) break;
            const QudsToken *it = advance(p);
            QudsStrView first = quds_sv_from_cstr(quds_arena_strdup(p->arena, it->lexeme.data, it->lexeme.len));
            QudsStrView alias = { NULL, 0 };
            QudsStrView name = first;
            if (match(p, TOK_DOT) && check(p, TOK_IDENT)) {
                const QudsToken *it2 = advance(p);
                alias = first;
                name = quds_sv_from_cstr(quds_arena_strdup(p->arena, it2->lexeme.data, it2->lexeme.len));
            }
            if (count >= cap) {
                size_t nc = cap ? cap * 2 : 4;
                QudsStrView *next_a = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStrView, nc);
                QudsStrView *next_n = QUDS_ARENA_NEW_ARRAY(p->arena, QudsStrView, nc);
                if (count > 0) {
                    memcpy(next_a, aliases, sizeof(QudsStrView) * count);
                    memcpy(next_n, names, sizeof(QudsStrView) * count);
                }
                aliases = next_a;
                names = next_n;
                cap = nc;
            }
            aliases[count] = alias;
            names[count] = name;
            count++;
            if (!match(p, TOK_COMMA)) break;
        }
        cls->implements_mod_aliases = aliases;
        cls->implements_names = names;
        cls->implements_count = count;
    }

    expect(p, TOK_COLON, "expected ':' after class header");
    skip_newlines(p);
    if (!expect(p, TOK_INDENT, "expected indented body for class")) return cls;

    QudsFieldDecl *fields = NULL;
    size_t fcount = 0, fcap = 0;
    QudsFuncDecl **methods = NULL;
    size_t mcount = 0, mcap = 0;
    QudsFuncDecl **static_methods = NULL;
    size_t smcount = 0, smcap = 0;
    QudsFuncDecl **casts = NULL;
    size_t ccount = 0, ccap = 0;

    while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
        bool m_noalloc = false;
        bool m_pub = false;
        bool m_priv = false;
        for (;;) {
            if (match(p, TOK_AT)) {
                if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "noalloc")) {
                    advance(p);
                    m_noalloc = true;
                } else {
                    quds_diag_errorf(p->diags, cur(p)->span, "E114", "unknown annotation");
                    if (check(p, TOK_IDENT)) advance(p);
                }
                skip_newlines(p);
                continue;
            }
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "public") &&
                peek(p, 1)->kind != TOK_COLON && peek(p, 1)->kind != TOK_LPAREN) {
                advance(p); m_pub = true; continue;
            }
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "private") &&
                peek(p, 1)->kind != TOK_COLON && peek(p, 1)->kind != TOK_LPAREN) {
                advance(p); m_priv = true; continue;
            }
            break;
        }
        bool is_weak = match(p, TOK_KW_WEAK);
        bool is_var = match(p, TOK_KW_VAR);
        bool is_imp_cast = !is_weak && !is_var &&
                           check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "implicit") &&
                           peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "cast") &&
                           peek(p, 2)->kind == TOK_LPAREN;
        bool is_exp_cast = !is_weak && !is_var &&
                           check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "explicit") &&
                           peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "cast") &&
                           peek(p, 2)->kind == TOK_LPAREN;
        bool is_static_fn = !is_weak && !is_var &&
                            check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "static") &&
                            is_member_name_tok(peek(p, 1)->kind) &&
                            (peek(p, 2)->kind == TOK_LPAREN || peek(p, 2)->kind == TOK_LT ||
                             (quds_sv_eq_cstr(peek(p, 1)->lexeme, "init") && is_member_name_tok(peek(p, 2)->kind)));
        bool is_factory_init = !is_weak && !is_var &&
                               check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "factory") &&
                               peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "init") &&
                               is_member_name_tok(peek(p, 2)->kind) && peek(p, 3)->kind == TOK_LPAREN;
        bool is_named_init = !is_weak && !is_var &&
                             check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "init") &&
                             is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_LPAREN;
        bool is_prop = !is_weak && !is_var &&
                       check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "property") &&
                       is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_COLON;
        bool is_op = !is_weak && !is_var &&
                     check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "operator") &&
                     is_overloadable_op_tok(peek(p, 1)->kind);

        if (is_imp_cast || is_exp_cast) {
            advance(p); /* consume 'implicit' / 'explicit' */
            QudsFuncDecl *cf = parse_func_decl(p, NULL, NULL, m_noalloc, false, false);
            cf->is_pub = m_pub;
            cf->is_private = m_priv;
            cf->is_cast = true;
            cf->is_implicit_cast = is_imp_cast;
            cf->cast_owner_class = cls;
            if (ccount >= ccap) {
                size_t nc = ccap ? ccap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (ccount > 0) memcpy(next, casts, sizeof(QudsFuncDecl *) * ccount);
                casts = next;
                ccap = nc;
            }
            casts[ccount++] = cf;
        } else if (is_static_fn || is_factory_init || is_named_init) {
            bool is_finit = is_factory_init || is_named_init;
            if (is_factory_init) {
                advance(p);
                advance(p);
            } else if (is_named_init) {
                advance(p);
            } else {
                advance(p);
                if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "init") &&
                    is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_LPAREN) {
                    advance(p);
                    is_finit = true;
                }
            }
            QudsFuncDecl *sm = parse_func_decl(p, NULL, NULL, m_noalloc, false, false);
            sm->is_pub = m_pub;
            sm->is_private = m_priv;
            sm->is_static = true;
            sm->is_factory_init = is_finit;
            sm->cast_owner_class = cls;
            if (smcount >= smcap) {
                size_t nc = smcap ? smcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (smcount > 0) memcpy(next, static_methods, sizeof(QudsFuncDecl *) * smcount);
                static_methods = next;
                smcap = nc;
            }
            static_methods[smcount++] = sm;
        } else if (is_prop) {
            parse_property_decls(p, NULL, cls, m_noalloc, m_pub, m_priv, false,
                                 &methods, &mcount, &mcap);
        } else if (is_op) {
            QudsFuncDecl *opfn = parse_operator_decl(p, NULL, cls, m_noalloc);
            opfn->is_pub = m_pub;
            opfn->is_private = m_priv;
            if (mcount >= mcap) {
                size_t nc = mcap ? mcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (mcount > 0) memcpy(next, methods, sizeof(QudsFuncDecl *) * mcount);
                methods = next;
                mcap = nc;
            }
            methods[mcount++] = opfn;
        } else if (!is_weak && !is_var && is_member_name_tok(cur(p)->kind) && peek(p, 1)->kind == TOK_LPAREN) {
            QudsFuncDecl *m = parse_func_decl(p, NULL, cls, m_noalloc, false, false);
            m->is_pub = m_pub;
            m->is_private = m_priv;
            if (mcount >= mcap) {
                size_t nc = mcap ? mcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (mcount > 0) memcpy(next, methods, sizeof(QudsFuncDecl *) * mcount);
                methods = next;
                mcap = nc;
            }
            methods[mcount++] = m;
        } else if (is_member_name_tok(cur(p)->kind) && peek(p, 1)->kind == TOK_COLON) {
            const QudsToken *ftok = advance(p);
            advance(p);
            QudsFieldDecl fd;
            memset(&fd, 0, sizeof(fd));
            fd.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ftok->lexeme.data, ftok->lexeme.len));
            fd.is_var = is_var;
            fd.is_weak = is_weak;
            fd.type_ref = parse_type_ref(p);
            fd.span = quds_span_merge(ftok->span, fd.type_ref.span);
            if (match(p, TOK_ASSIGN)) {
                fd.default_expr = parse_expr(p);
                fd.span = quds_span_merge(fd.span, fd.default_expr->span);
            }
            if (check(p, TOK_NEWLINE)) advance(p);
            if (fcount >= fcap) {
                size_t nc = fcap ? fcap * 2 : 4;
                QudsFieldDecl *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFieldDecl, nc);
                if (fcount > 0) memcpy(next, fields, sizeof(QudsFieldDecl) * fcount);
                fields = next;
                fcap = nc;
            }
            fields[fcount++] = fd;
        } else {
            quds_diag_errorf(p->diags, cur(p)->span, "E110",
                             "expected field, method, static, property, operator, or cast inside class '%s'", cls->name.data);
            sync_to_newline(p);
        }
    }

    expect(p, TOK_DEDENT, "expected dedent after class body");
    cls->fields = fields;
    cls->field_count = fcount;
    cls->methods = methods;
    cls->method_count = mcount;
    cls->static_methods = static_methods;
    cls->static_method_count = smcount;
    cls->casts = casts;
    cls->cast_count = ccount;
    return cls;
}

static QudsSealedDecl *parse_sealed(Parser *p) {
    QudsSpan start = cur(p)->span;
    advance(p); /* 'sealed' */
    match(p, TOK_KW_CLASS); /* allow optional `sealed class` or `sealed` */
    if (!check(p, TOK_IDENT)) {
        quds_diag_errorf(p->diags, cur(p)->span, "E109", "expected sealed type name");
        sync_to_newline(p);
        return NULL;
    }
    const QudsToken *ntok = advance(p);
    QudsSealedDecl *sd = QUDS_ARENA_NEW(p->arena, QudsSealedDecl);
    sd->name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
    sd->span = quds_span_merge(start, ntok->span);

    expect(p, TOK_COLON, "expected ':' after sealed type name");
    skip_newlines(p);
    if (!expect(p, TOK_INDENT, "expected indented variant list for sealed type")) return sd;

    QudsVariantDecl *vars = NULL;
    size_t vcount = 0, vcap = 0;

    while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
        if (!check(p, TOK_IDENT)) {
            quds_diag_errorf(p->diags, cur(p)->span, "E110", "expected variant name inside sealed type");
            sync_to_newline(p);
            continue;
        }
        const QudsToken *vtok = advance(p);
        QudsVariantDecl vd;
        memset(&vd, 0, sizeof(vd));
        vd.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
        vd.span = vtok->span;
        if (match(p, TOK_LPAREN)) {
            QudsFieldDecl *fields = NULL;
            size_t fcount = 0, fcap = 0;
            if (!check(p, TOK_RPAREN)) {
                for (;;) {
                    if (!check(p, TOK_IDENT)) {
                        quds_diag_errorf(p->diags, cur(p)->span, "E104", "expected variant field name");
                        break;
                    }
                    const QudsToken *ft = advance(p);
                    expect(p, TOK_COLON, "expected ':' after variant field name");
                    QudsFieldDecl fd;
                    memset(&fd, 0, sizeof(fd));
                    fd.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ft->lexeme.data, ft->lexeme.len));
                    fd.type_ref = parse_type_ref(p);
                    fd.span = quds_span_merge(ft->span, fd.type_ref.span);
                    if (fcount >= fcap) {
                        size_t nc = fcap ? fcap * 2 : 4;
                        QudsFieldDecl *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFieldDecl, nc);
                        if (fcount > 0) memcpy(next, fields, sizeof(QudsFieldDecl) * fcount);
                        fields = next;
                        fcap = nc;
                    }
                    fields[fcount++] = fd;
                    if (!match(p, TOK_COMMA)) break;
                }
            }
            expect(p, TOK_RPAREN, "expected ')' after variant fields");
            vd.fields = fields;
            vd.field_count = fcount;
        }
        if (check(p, TOK_NEWLINE)) advance(p);
        if (vcount >= vcap) {
            size_t nc = vcap ? vcap * 2 : 4;
            QudsVariantDecl *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsVariantDecl, nc);
            if (vcount > 0) memcpy(next, vars, sizeof(QudsVariantDecl) * vcount);
            vars = next;
            vcap = nc;
        }
        vars[vcount++] = vd;
    }

    expect(p, TOK_DEDENT, "expected dedent after sealed type variants");
    sd->variants = vars;
    sd->variant_count = vcount;
    return sd;
}

static void parse_extend_body(Parser *p, QudsExtendDecl *ex);

/* True when the current token starts an enum/extension member (method, property,
 * operator, cast or annotation) rather than an enum variant name. */
static bool enum_member_starts(Parser *p) {
    if (check(p, TOK_AT)) return true;
    if (check(p, TOK_IDENT)) {
        QudsStrView lx = cur(p)->lexeme;
        if ((quds_sv_eq_cstr(lx, "public") || quds_sv_eq_cstr(lx, "private")) &&
            (peek(p, 1)->kind == TOK_IDENT || peek(p, 1)->kind == TOK_AT)) return true;
        if (quds_sv_eq_cstr(lx, "property") && is_member_name_tok(peek(p, 1)->kind) &&
            peek(p, 2)->kind == TOK_COLON) return true;
        if (quds_sv_eq_cstr(lx, "operator") && is_overloadable_op_tok(peek(p, 1)->kind)) return true;
        if ((quds_sv_eq_cstr(lx, "implicit") || quds_sv_eq_cstr(lx, "explicit")) &&
            peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "cast")) return true;
    }
    return is_member_name_tok(cur(p)->kind) &&
           (peek(p, 1)->kind == TOK_LPAREN || peek(p, 1)->kind == TOK_LT);
}

static QudsSealedDecl *parse_enum(Parser *p, QudsExtendDecl **out_ext) {
    *out_ext = NULL;
    QudsSpan start = cur(p)->span;
    advance(p); /* 'enum' */
    if (!check(p, TOK_IDENT)) {
        quds_diag_errorf(p->diags, cur(p)->span, "E109", "expected enum name");
        sync_to_newline(p);
        return NULL;
    }
    const QudsToken *ntok = advance(p);
    QudsSealedDecl *sd = QUDS_ARENA_NEW(p->arena, QudsSealedDecl);
    sd->name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
    sd->is_enum = true;
    sd->span = quds_span_merge(start, ntok->span);

    expect(p, TOK_COLON, "expected ':' after enum name");

    QudsVariantDecl *vars = NULL;
    size_t vcount = 0, vcap = 0;

    if (!check(p, TOK_NEWLINE)) {
        /* Inline form: `enum Color: red, green, blue` */
        while (!check(p, TOK_EOF) && !check(p, TOK_NEWLINE) && !check(p, TOK_DEDENT)) {
            if (!is_member_name_tok(cur(p)->kind)) {
                quds_diag_errorf(p->diags, cur(p)->span, "E110", "expected enum variant name");
                sync_to_newline(p);
                break;
            }
            const QudsToken *vtok = advance(p);
            QudsVariantDecl vd;
            memset(&vd, 0, sizeof(vd));
            vd.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
            vd.span = vtok->span;
            if (match(p, TOK_ASSIGN)) {
                vd.has_value = true;
                vd.value_expr = parse_expr(p);
            }
            if (vcount >= vcap) {
                size_t nc = vcap ? vcap * 2 : 4;
                QudsVariantDecl *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsVariantDecl, nc);
                if (vcount > 0) memcpy(next, vars, sizeof(QudsVariantDecl) * vcount);
                vars = next; vcap = nc;
            }
            vars[vcount++] = vd;
            if (!match(p, TOK_COMMA)) break;
        }
        if (check(p, TOK_NEWLINE)) advance(p);
    } else {
        skip_newlines(p);
        if (!expect(p, TOK_INDENT, "expected indented variant list for enum")) return sd;
        bool body_consumed = false;
        while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
            skip_newlines(p);
            if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
            if (vcount > 0 && enum_member_starts(p)) {
                /* Enum members: lowered to `extend <Enum>:` so they reuse the
                 * extension-method machinery (self = the enum value). */
                QudsExtendDecl *ex = QUDS_ARENA_NEW(p->arena, QudsExtendDecl);
                memset(&ex->target_type, 0, sizeof(ex->target_type));
                ex->target_type.name = sd->name;
                ex->target_type.span = sd->span;
                ex->span = sd->span;
                parse_extend_body(p, ex);
                *out_ext = ex;
                body_consumed = true;
                break;
            }
            if (!is_member_name_tok(cur(p)->kind)) {
                quds_diag_errorf(p->diags, cur(p)->span, "E110", "expected enum variant name");
                sync_to_newline(p);
                continue;
            }
            const QudsToken *vtok = advance(p);
            QudsVariantDecl vd;
            memset(&vd, 0, sizeof(vd));
            vd.name = quds_sv_from_cstr(quds_arena_strdup(p->arena, vtok->lexeme.data, vtok->lexeme.len));
            vd.span = vtok->span;
            if (match(p, TOK_ASSIGN)) {
                vd.has_value = true;
                vd.value_expr = parse_expr(p);
            }
            if (vcount >= vcap) {
                size_t nc = vcap ? vcap * 2 : 4;
                QudsVariantDecl *next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsVariantDecl, nc);
                if (vcount > 0) memcpy(next, vars, sizeof(QudsVariantDecl) * vcount);
                vars = next; vcap = nc;
            }
            vars[vcount++] = vd;
            match(p, TOK_COMMA);
            if (check(p, TOK_NEWLINE)) advance(p);
        }
        if (!body_consumed) expect(p, TOK_DEDENT, "expected dedent after enum variants");
    }

    sd->variants = vars;
    sd->variant_count = vcount;
    return sd;
}

static void parse_type_decl(Parser *p, QudsTypeAliasDecl **out_alias, QudsValueClassDecl **out_newtype) {
    *out_alias = NULL;
    *out_newtype = NULL;
    QudsSpan start = cur(p)->span;
    advance(p); /* 'type' */
    if (!check(p, TOK_IDENT)) {
        quds_diag_errorf(p->diags, cur(p)->span, "E109", "expected type name after 'type'");
        sync_to_newline(p);
        return;
    }
    const QudsToken *ntok = advance(p);
    QudsStrView name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));

    if (match(p, TOK_ASSIGN)) {
        QudsTypeRef target = parse_type_ref(p);
        if (check(p, TOK_NEWLINE)) advance(p);
        QudsTypeAliasDecl *ta = QUDS_ARENA_NEW(p->arena, QudsTypeAliasDecl);
        ta->name = name;
        ta->target = target;
        ta->span = quds_span_merge(start, target.span);
        *out_alias = ta;
        return;
    }

    if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "wraps")) {
        advance(p); /* 'wraps' */
        QudsTypeRef base_tr = parse_type_ref(p);
        QudsValueClassDecl *vc = QUDS_ARENA_NEW(p->arena, QudsValueClassDecl);
        vc->name = name;
        vc->is_newtype = true;
        vc->span = quds_span_merge(start, base_tr.span);
        vc->fields = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFieldDecl, 1);
        memset(&vc->fields[0], 0, sizeof(QudsFieldDecl));
        vc->fields[0].name = quds_sv_from_cstr("value");
        vc->fields[0].type_ref = base_tr;
        vc->fields[0].span = base_tr.span;
        vc->field_count = 1;

        if (match(p, TOK_COLON)) {
            skip_newlines(p);
            if (expect(p, TOK_INDENT, "expected indented body after ':' in newtype")) {
                QudsFuncDecl **methods = NULL; size_t mcount = 0, mcap = 0;
                QudsFuncDecl **static_methods = NULL; size_t smcount = 0, smcap = 0;
                QudsFuncDecl **casts = NULL; size_t ccount = 0, ccap = 0;
                while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
                    skip_newlines(p);
                    if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
                    bool m_noalloc = false, m_pub = false, m_priv = false;
                    for (;;) {
                        if (match(p, TOK_AT)) {
                            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "noalloc")) {
                                advance(p); m_noalloc = true;
                            } else {
                                quds_diag_errorf(p->diags, cur(p)->span, "E114", "unknown annotation");
                                if (check(p, TOK_IDENT)) advance(p);
                            }
                            skip_newlines(p);
                            continue;
                        }
                        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "public") &&
                            peek(p, 1)->kind != TOK_COLON && peek(p, 1)->kind != TOK_LPAREN) {
                            advance(p); m_pub = true; continue;
                        }
                        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "private") &&
                            peek(p, 1)->kind != TOK_COLON && peek(p, 1)->kind != TOK_LPAREN) {
                            advance(p); m_priv = true; continue;
                        }
                        break;
                    }
                    bool is_imp_cast = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "implicit") &&
                                       peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "cast") &&
                                       peek(p, 2)->kind == TOK_LPAREN;
                    bool is_exp_cast = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "explicit") &&
                                       peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "cast") &&
                                       peek(p, 2)->kind == TOK_LPAREN;
                    bool is_static_fn = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "static") &&
                                        is_member_name_tok(peek(p, 1)->kind) &&
                                        (peek(p, 2)->kind == TOK_LPAREN || peek(p, 2)->kind == TOK_LT ||
                                         (quds_sv_eq_cstr(peek(p, 1)->lexeme, "init") && is_member_name_tok(peek(p, 2)->kind)));
                    bool is_factory_init = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "factory") &&
                                           peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "init") &&
                                           is_member_name_tok(peek(p, 2)->kind) && peek(p, 3)->kind == TOK_LPAREN;
                    bool is_named_init = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "init") &&
                                         is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_LPAREN;
                    bool is_prop = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "property") &&
                                   is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_COLON;
                    bool is_op = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "operator") &&
                                 is_overloadable_op_tok(peek(p, 1)->kind);
                    if (is_imp_cast || is_exp_cast) {
                        advance(p);
                        QudsFuncDecl *cf = parse_func_decl(p, NULL, NULL, m_noalloc, false, false);
                        cf->is_pub = m_pub; cf->is_private = m_priv;
                        cf->is_cast = true; cf->is_implicit_cast = is_imp_cast;
                        cf->cast_owner_vclass = vc;
                        if (ccount >= ccap) {
                            size_t nc = ccap ? ccap * 2 : 4;
                            QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                            if (ccount > 0) memcpy(next, casts, sizeof(QudsFuncDecl *) * ccount);
                            casts = next; ccap = nc;
                        }
                        casts[ccount++] = cf;
                    } else if (is_static_fn || is_factory_init || is_named_init) {
                        bool is_finit = is_factory_init || is_named_init;
                        if (is_factory_init) { advance(p); advance(p); }
                        else if (is_named_init) { advance(p); }
                        else {
                            advance(p);
                            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "init") &&
                                is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_LPAREN) {
                                advance(p); is_finit = true;
                            }
                        }
                        QudsFuncDecl *sm = parse_func_decl(p, NULL, NULL, m_noalloc, false, false);
                        sm->is_pub = m_pub; sm->is_private = m_priv;
                        sm->is_static = true; sm->is_factory_init = is_finit;
                        sm->cast_owner_vclass = vc;
                        if (smcount >= smcap) {
                            size_t nc = smcap ? smcap * 2 : 4;
                            QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                            if (smcount > 0) memcpy(next, static_methods, sizeof(QudsFuncDecl *) * smcount);
                            static_methods = next; smcap = nc;
                        }
                        static_methods[smcount++] = sm;
                    } else if (is_prop) {
                        parse_property_decls(p, vc, NULL, m_noalloc, m_pub, m_priv, false,
                                             &methods, &mcount, &mcap);
                    } else if (is_op) {
                        QudsFuncDecl *opfn = parse_operator_decl(p, vc, NULL, m_noalloc);
                        opfn->is_pub = m_pub; opfn->is_private = m_priv;
                        if (mcount >= mcap) {
                            size_t nc = mcap ? mcap * 2 : 4;
                            QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                            if (mcount > 0) memcpy(next, methods, sizeof(QudsFuncDecl *) * mcount);
                            methods = next; mcap = nc;
                        }
                        methods[mcount++] = opfn;
                    } else if (is_member_name_tok(cur(p)->kind) && (peek(p, 1)->kind == TOK_LPAREN || peek(p, 1)->kind == TOK_LT)) {
                        QudsFuncDecl *m = parse_func_decl(p, vc, NULL, m_noalloc, false, false);
                        m->is_pub = m_pub; m->is_private = m_priv;
                        if (mcount >= mcap) {
                            size_t nc = mcap ? mcap * 2 : 4;
                            QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                            if (mcount > 0) memcpy(next, methods, sizeof(QudsFuncDecl *) * mcount);
                            methods = next; mcap = nc;
                        }
                        methods[mcount++] = m;
                    } else {
                        quds_diag_errorf(p->diags, cur(p)->span, "E110",
                                         "expected method, static, property, operator, or cast inside newtype '%s'", vc->name.data);
                        sync_to_newline(p);
                    }
                }
                expect(p, TOK_DEDENT, "expected dedent after newtype body");
                vc->methods = methods; vc->method_count = mcount;
                vc->static_methods = static_methods; vc->static_method_count = smcount;
                vc->casts = casts; vc->cast_count = ccount;
            }
        } else if (check(p, TOK_NEWLINE)) {
            advance(p);
        }
        *out_newtype = vc;
        return;
    }

    quds_diag_errorf(p->diags, cur(p)->span, "E110", "expected '=' or 'wraps' after type name '%s'", name.data);
    sync_to_newline(p);
}

static QudsExtendDecl *parse_extend_decl(Parser *p, bool is_augment) {
    QudsSpan start = cur(p)->span;
    advance(p); /* 'extend' or 'augment' */
    QudsTypeRef target = parse_type_ref(p);
    QudsExtendDecl *ex = QUDS_ARENA_NEW(p->arena, QudsExtendDecl);
    ex->target_type = target;
    ex->is_augment = is_augment;
    ex->span = quds_span_merge(start, target.span);

    expect(p, TOK_COLON, "expected ':' after extend/augment target type");
    skip_newlines(p);
    if (!expect(p, TOK_INDENT, "expected indented body for extend/augment block")) return ex;
    parse_extend_body(p, ex);
    return ex;
}

/* Parses extension members (methods, properties, operators, casts) until the
 * closing DEDENT of the current block, consuming it. Shared by `extend`/`augment`
 * blocks and by enum bodies (whose members are lowered to an extension). */
static void parse_extend_body(Parser *p, QudsExtendDecl *ex) {
    QudsFuncDecl **methods = NULL; size_t mcount = 0, mcap = 0;
    QudsFuncDecl **casts = NULL; size_t ccount = 0, ccap = 0;

    while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
        bool m_noalloc = false, m_pub = false, m_priv = false;
        for (;;) {
            if (match(p, TOK_AT)) {
                if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "noalloc")) {
                    advance(p); m_noalloc = true;
                } else {
                    quds_diag_errorf(p->diags, cur(p)->span, "E114", "unknown annotation");
                    if (check(p, TOK_IDENT)) advance(p);
                }
                skip_newlines(p);
                continue;
            }
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "public") &&
                peek(p, 1)->kind != TOK_COLON && peek(p, 1)->kind != TOK_LPAREN) {
                advance(p); m_pub = true; continue;
            }
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "private") &&
                peek(p, 1)->kind != TOK_COLON && peek(p, 1)->kind != TOK_LPAREN) {
                advance(p); m_priv = true; continue;
            }
            break;
        }
        bool is_imp_cast = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "implicit") &&
                           peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "cast") &&
                           peek(p, 2)->kind == TOK_LPAREN;
        bool is_exp_cast = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "explicit") &&
                           peek(p, 1)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 1)->lexeme, "cast") &&
                           peek(p, 2)->kind == TOK_LPAREN;
        bool is_prop = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "property") &&
                       is_member_name_tok(peek(p, 1)->kind) && peek(p, 2)->kind == TOK_COLON;
        bool is_op = check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "operator") &&
                     is_overloadable_op_tok(peek(p, 1)->kind);

        if (is_imp_cast || is_exp_cast) {
            advance(p);
            QudsFuncDecl *cf = parse_func_decl(p, NULL, NULL, m_noalloc, false, false);
            cf->is_pub = m_pub; cf->is_private = m_priv;
            cf->is_cast = true; cf->is_implicit_cast = is_imp_cast;
            if (ccount >= ccap) {
                size_t nc = ccap ? ccap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (ccount > 0) memcpy(next, casts, sizeof(QudsFuncDecl *) * ccount);
                casts = next; ccap = nc;
            }
            casts[ccount++] = cf;
        } else if (is_prop) {
            parse_property_decls(p, NULL, NULL, m_noalloc, m_pub, m_priv, true,
                                 &methods, &mcount, &mcap);
        } else if (is_op) {
            QudsFuncDecl *opfn = parse_operator_decl(p, NULL, NULL, m_noalloc);
            opfn->is_extension = true;
            opfn->is_pub = m_pub; opfn->is_private = m_priv;
            if (mcount >= mcap) {
                size_t nc = mcap ? mcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (mcount > 0) memcpy(next, methods, sizeof(QudsFuncDecl *) * mcount);
                methods = next; mcap = nc;
            }
            methods[mcount++] = opfn;
        } else if (is_member_name_tok(cur(p)->kind) && (peek(p, 1)->kind == TOK_LPAREN || peek(p, 1)->kind == TOK_LT)) {
            QudsFuncDecl *m = parse_func_decl(p, NULL, NULL, m_noalloc, false, false);
            m->is_extension = true;
            m->is_pub = m_pub; m->is_private = m_priv;
            if (mcount >= mcap) {
                size_t nc = mcap ? mcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (mcount > 0) memcpy(next, methods, sizeof(QudsFuncDecl *) * mcount);
                methods = next; mcap = nc;
            }
            methods[mcount++] = m;
        } else {
            quds_diag_errorf(p->diags, cur(p)->span, "E110",
                             "expected method, property, operator, or cast inside extend/augment block");
            sync_to_newline(p);
        }
    }
    expect(p, TOK_DEDENT, "expected dedent after extend/augment body");
    ex->methods = methods; ex->method_count = mcount;
    ex->casts = casts; ex->cast_count = ccount;
}

static QudsExternBlock *parse_extern_block(Parser *p) {
    QudsSpan start = cur(p)->span;
    advance(p); /* 'extern' */
    if (check(p, TOK_STRING_LIT)) advance(p); /* "C" */
    QudsExternBlock *eb = QUDS_ARENA_NEW(p->arena, QudsExternBlock);
    eb->span = start;
    for (;;) {
        if (match(p, TOK_KW_HEADER)) {
            if (check(p, TOK_STRING_LIT)) {
                const QudsToken *ht = advance(p);
                eb->header = quds_sv_from_parts(ht->str_val, ht->str_len);
            } else {
                quds_diag_errorf(p->diags, cur(p)->span, "E116", "expected header string after 'header'");
            }
            continue;
        }
        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "callconv")) {
            advance(p);
            if (check(p, TOK_STRING_LIT)) {
                const QudsToken *ct = advance(p);
                QudsStrView cv = quds_sv_from_parts(ct->str_val, ct->str_len);
                if (!parse_callconv_sv(cv, &eb->default_callconv)) {
                    quds_diag_errorf(p->diags, ct->span, "E115", "unknown calling convention '%.*s'", (int)cv.len, cv.data);
                }
            } else {
                quds_diag_errorf(p->diags, cur(p)->span, "E116", "expected calling convention string after 'callconv'");
            }
            continue;
        }
        break;
    }
    expect(p, TOK_COLON, "expected ':' after extern \"C\" header");
    skip_newlines(p);
    if (!expect(p, TOK_INDENT, "expected indented extern function signatures")) return eb;

    QudsFuncDecl **fns = NULL;
    size_t fcount = 0, fcap = 0;
    while (!check(p, TOK_EOF) && !check(p, TOK_DEDENT)) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || check(p, TOK_DEDENT)) break;
        QudsCallConv fn_cc = eb->default_callconv;
        QudsStrView fn_link = {NULL, 0};
        while (match(p, TOK_AT)) {
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "callconv")) {
                advance(p);
                if (match(p, TOK_LPAREN)) {
                    if (check(p, TOK_STRING_LIT)) {
                        QudsStrView cv = quds_sv_from_parts(cur(p)->str_val, cur(p)->str_len);
                        if (!parse_callconv_sv(cv, &fn_cc)) {
                            quds_diag_errorf(p->diags, cur(p)->span, "E115", "unknown calling convention '%.*s'", (int)cv.len, cv.data);
                        }
                        advance(p);
                    } else {
                        quds_diag_errorf(p->diags, cur(p)->span, "E115", "expected calling convention string in @callconv(...)");
                    }
                    expect(p, TOK_RPAREN, "expected ')' after @callconv argument");
                }
            } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "link_name")) {
                advance(p);
                if (match(p, TOK_LPAREN)) {
                    if (check(p, TOK_STRING_LIT) && cur(p)->str_len > 0) {
                        fn_link = quds_sv_from_parts(cur(p)->str_val, cur(p)->str_len);
                        advance(p);
                    } else {
                        quds_diag_errorf(p->diags, cur(p)->span, "E115", "expected non-empty string in @link_name(...)");
                    }
                    expect(p, TOK_RPAREN, "expected ')' after @link_name argument");
                }
            } else {
                quds_diag_errorf(p->diags, cur(p)->span, "E114", "unknown annotation in extern block");
                if (check(p, TOK_IDENT)) advance(p);
            }
            skip_newlines(p);
        }
        if (check(p, TOK_IDENT) && peek(p, 1)->kind == TOK_LPAREN) {
            QudsFuncDecl *fn = parse_func_decl(p, NULL, NULL, false, true, true);
            fn->is_headerless_extern = (eb->header.len == 0);
            fn->callconv = fn_cc;
            fn->link_name = fn_link;
            if (fcount >= fcap) {
                size_t nc = fcap ? fcap * 2 : 4;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(p->arena, QudsFuncDecl *, nc);
                if (fcount > 0) memcpy(next, fns, sizeof(QudsFuncDecl *) * fcount);
                fns = next;
                fcap = nc;
            }
            fns[fcount++] = fn;
        } else {
            quds_diag_errorf(p->diags, cur(p)->span, "E110", "expected C function signature inside extern block");
            sync_to_newline(p);
        }
    }
    expect(p, TOK_DEDENT, "expected dedent after extern block");
    eb->funcs = fns;
    eb->func_count = fcount;
    return eb;
}

static QudsConstDecl *parse_top_const(Parser *p, bool is_static_var) {
    QudsSpan start = cur(p)->span;
    advance(p);
    if (!check(p, TOK_IDENT)) {
        quds_diag_errorf(p->diags, cur(p)->span, "E111",
                         is_static_var ? "expected variable name after 'static var'"
                                       : "expected constant name after 'const'");
        sync_to_newline(p);
        return NULL;
    }
    const QudsToken *ntok = advance(p);
    QudsConstDecl *cd = QUDS_ARENA_NEW(p->arena, QudsConstDecl);
    cd->name = quds_sv_from_cstr(quds_arena_strdup(p->arena, ntok->lexeme.data, ntok->lexeme.len));
    cd->is_static_var = is_static_var;
    cd->resolved_type = quds_type_primitive(TY_UNKNOWN);
    if (match(p, TOK_COLON)) {
        cd->has_type = true;
        cd->type_ref = parse_type_ref(p);
    }
    expect(p, TOK_ASSIGN, is_static_var ? "expected '=' in static var declaration"
                                        : "expected '=' in const declaration");
    cd->init = parse_expr(p);
    cd->span = quds_span_merge(start, cd->init->span);
    if (check(p, TOK_NEWLINE)) advance(p);
    return cd;
}

static bool is_top_func_start(const Parser *p) {
    if (!check(p, TOK_IDENT)) return false;
    if (peek(p, 1)->kind == TOK_LPAREN) return true;
    if (peek(p, 1)->kind == TOK_LT) {
        /* `name<T, U: Iface + Other, V: Box<int>>(` */
        size_t i = p->pos + 2;
        int depth = 1;
        while (i < p->count) {
            QudsTokenKind k = p->tokens[i].kind;
            if (k == TOK_LT) depth++;
            else if (k == TOK_GT) { if (--depth == 0) break; }
            else if (k != TOK_IDENT && k != TOK_COMMA && k != TOK_COLON && k != TOK_PLUS && k != TOK_DOT) return false;
            i++;
        }
        return i + 1 < p->count && p->tokens[i].kind == TOK_GT && p->tokens[i + 1].kind == TOK_LPAREN;
    }
    return false;
}

static void parse_top_decls(Parser *p, bool stop_at_dedent, QudsProgram *out);

static QudsTopWhenDecl *parse_top_when(Parser *p) {
    QudsSpan start = cur(p)->span;
    advance(p); /* 'when' */
    QudsExpr *cond = parse_expr(p);
    expect(p, TOK_COLON, "expected ':' after top-level when condition");
    skip_newlines(p);
    QudsTopWhenDecl *tw = QUDS_ARENA_NEW(p->arena, QudsTopWhenDecl);
    tw->cond = cond;
    tw->span = start;
    tw->then_prog = QUDS_ARENA_NEW(p->arena, QudsProgram);
    if (expect(p, TOK_INDENT, "expected indented declarations after 'when ...:'")) {
        parse_top_decls(p, true, tw->then_prog);
        expect(p, TOK_DEDENT, "expected dedent after 'when' block");
    }
    skip_newlines(p);
    if (check(p, TOK_KW_ELSE)) {
        advance(p);
        tw->has_else = true;
        tw->else_prog = QUDS_ARENA_NEW(p->arena, QudsProgram);
        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "when")) {
            QudsTopWhenDecl *nested = parse_top_when(p);
            tw->else_prog->top_whens = QUDS_ARENA_NEW_ARRAY(p->arena, QudsTopWhenDecl *, 1);
            tw->else_prog->top_whens[0] = nested;
            tw->else_prog->top_when_count = 1;
        } else {
            expect(p, TOK_COLON, "expected ':' after 'else'");
            skip_newlines(p);
            if (expect(p, TOK_INDENT, "expected indented declarations after 'else:'")) {
                parse_top_decls(p, true, tw->else_prog);
                expect(p, TOK_DEDENT, "expected dedent after 'else' block");
            }
        }
    }
    return tw;
}

static void parse_top_decls(Parser *p, bool stop_at_dedent, QudsProgram *out) {
    QudsArena *arena = p->arena;
    QudsDiagList *diags = p->diags;

    QudsUseDecl *uses = NULL;             size_t ucount = 0, ucap = 0;
    QudsValueClassDecl **vclasses = NULL; size_t vcount = 0, vcap = 0;
    QudsInterfaceDecl **ifaces = NULL;    size_t icount = 0, icap = 0;
    QudsClassDecl **classes = NULL;       size_t clcount = 0, clcap = 0;
    QudsSealedDecl **sealeds = NULL;      size_t scount = 0, scap = 0;
    QudsTypeAliasDecl **aliases = NULL;   size_t tacount = 0, tacap = 0;
    QudsExtendDecl **extends = NULL;      size_t excount = 0, excap = 0;
    QudsTopWhenDecl **top_whens = NULL;   size_t twcount = 0, twcap = 0;
    QudsExternBlock **externs = NULL;     size_t ecount = 0, ecap = 0;
    QudsConstDecl **consts = NULL;        size_t ccount = 0, ccap = 0;
    QudsFuncDecl **funcs = NULL;          size_t fcount = 0, fcap = 0;

    while (!check(p, TOK_EOF) && !(stop_at_dedent && check(p, TOK_DEDENT))) {
        skip_newlines(p);
        if (check(p, TOK_EOF) || (stop_at_dedent && check(p, TOK_DEDENT))) break;

        bool use_is_pub = false;
        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "public") && peek(p, 1)->kind == TOK_KW_USE) {
            advance(p);
            use_is_pub = true;
        }
        if (check(p, TOK_KW_USE)) {
            QudsSpan ustart = cur(p)->span;
            advance(p);
            QudsStrView upath = quds_sv_from_parts("", 0);
            if (check(p, TOK_STRING_LIT)) {
                const QudsToken *st = advance(p);
                upath = quds_sv_from_parts(st->str_val, st->str_len);
            } else if (check(p, TOK_IDENT)) {
                QudsBuf pb;
                quds_buf_init(&pb);
                for (;;) {
                    if (!check(p, TOK_IDENT)) break;
                    const QudsToken *seg = advance(p);
                    quds_buf_append_n(&pb, seg->lexeme.data, seg->lexeme.len);
                    if (match(p, TOK_SLASH) || match(p, TOK_DOT)) {
                        quds_buf_push_char(&pb, '/');
                    } else {
                        break;
                    }
                }
                upath = quds_sv_from_cstr(quds_arena_strdup(arena, pb.data, pb.len));
                quds_buf_free(&pb);
            } else {
                quds_diag_errorf(diags, cur(p)->span, "E117", "expected module path after 'use'");
                sync_to_newline(p);
                continue;
            }
            QudsStrView ualias = quds_sv_from_parts("", 0);
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "as")) {
                advance(p);
                if (check(p, TOK_IDENT)) {
                    const QudsToken *at = advance(p);
                    ualias = quds_sv_from_cstr(quds_arena_strdup(arena, at->lexeme.data, at->lexeme.len));
                } else {
                    quds_diag_errorf(diags, cur(p)->span, "E117", "expected module alias identifier after 'as'");
                }
            }
            if (check(p, TOK_NEWLINE)) advance(p);
            if (ucount >= ucap) {
                size_t nc = ucap ? ucap * 2 : 4;
                QudsUseDecl *next = QUDS_ARENA_NEW_ARRAY(arena, QudsUseDecl, nc);
                if (ucount > 0) memcpy(next, uses, sizeof(QudsUseDecl) * ucount);
                uses = next; ucap = nc;
            }
            uses[ucount].path = upath;
            uses[ucount].alias = ualias;
            uses[ucount].target_mod_id = 0;
            uses[ucount].span = ustart;
            uses[ucount].is_pub = use_is_pub;
            ucount++;
            continue;
        }

        if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "when") &&
            peek(p, 1)->kind != TOK_LPAREN && peek(p, 1)->kind != TOK_LT) {
            QudsTopWhenDecl *tw = parse_top_when(p);
            if (tw) {
                if (twcount >= twcap) {
                    size_t nc = twcap ? twcap * 2 : 4;
                    QudsTopWhenDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsTopWhenDecl *, nc);
                    if (twcount > 0) memcpy(next, top_whens, sizeof(QudsTopWhenDecl *) * twcount);
                    top_whens = next; twcap = nc;
                }
                top_whens[twcount++] = tw;
            }
            continue;
        }

        bool is_noalloc = false;
        bool is_export = false;
        QudsStrView export_name = {NULL, 0};
        QudsStrView section_name = {NULL, 0};
        bool is_naked = false;
        bool is_used = false;
        bool is_noinline = false;
        bool is_packed = false;
        bool is_flags = false;
        uint32_t align_bytes = 0;
        QudsCallConv fn_callconv = CC_C;
        bool is_pub = false;
        bool is_private = false;
        for (;;) {
            if (match(p, TOK_AT)) {
                if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "noalloc")) {
                    advance(p);
                    is_noalloc = true;
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "test")) {
                    advance(p);
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "packed")) {
                    advance(p);
                    is_packed = true;
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "flags")) {
                    advance(p);
                    is_flags = true;
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "naked")) {
                    advance(p);
                    is_naked = true;
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "used")) {
                    advance(p);
                    is_used = true;
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "noinline")) {
                    advance(p);
                    is_noinline = true;
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "callconv")) {
                    advance(p);
                    if (match(p, TOK_LPAREN)) {
                        if (check(p, TOK_STRING_LIT)) {
                            QudsStrView cv = quds_sv_from_parts(cur(p)->str_val, cur(p)->str_len);
                            if (!parse_callconv_sv(cv, &fn_callconv)) {
                                quds_diag_errorf(diags, cur(p)->span, "E115",
                                                 "unknown calling convention '%.*s'", (int)cv.len, cv.data);
                            }
                            advance(p);
                        } else {
                            quds_diag_errorf(diags, cur(p)->span, "E115", "expected calling convention string in @callconv(...)");
                        }
                        expect(p, TOK_RPAREN, "expected ')' after @callconv argument");
                    } else {
                        quds_diag_errorf(diags, cur(p)->span, "E115", "expected '(' after @callconv");
                    }
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "section")) {
                    advance(p);
                    if (match(p, TOK_LPAREN)) {
                        if (check(p, TOK_STRING_LIT) && cur(p)->str_len > 0) {
                            section_name = quds_sv_from_parts(cur(p)->str_val, cur(p)->str_len);
                            advance(p);
                        } else {
                            quds_diag_errorf(diags, cur(p)->span, "E115",
                                             "expected non-empty string section name in @section(\"...\")");
                            if (check(p, TOK_STRING_LIT)) advance(p);
                        }
                        expect(p, TOK_RPAREN, "expected ')' after @section name");
                    } else {
                        quds_diag_errorf(diags, cur(p)->span, "E115", "expected '(' after @section");
                    }
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "align")) {
                    advance(p);
                    if (match(p, TOK_LPAREN)) {
                        if (check(p, TOK_INT_LIT)) {
                            int64_t av = cur(p)->int_val;
                            advance(p);
                            if (av > 0 && (av & (av - 1)) == 0 && av <= 65536) {
                                align_bytes = (uint32_t)av;
                            } else {
                                quds_diag_errorf(diags, cur(p)->span, "E115", "@align value must be a power of two (1..65536)");
                            }
                        } else {
                            quds_diag_errorf(diags, cur(p)->span, "E115", "expected integer alignment in @align(...)");
                        }
                        expect(p, TOK_RPAREN, "expected ')' after @align argument");
                    } else {
                        quds_diag_errorf(diags, cur(p)->span, "E115", "expected '(' after @align");
                    }
                } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "export")) {
                    advance(p);
                    is_export = true;
                    if (match(p, TOK_LPAREN)) {
                        if (check(p, TOK_STRING_LIT)) {
                            export_name = quds_sv_from_parts(cur(p)->str_val, cur(p)->str_len);
                            advance(p);
                        } else {
                            quds_diag_errorf(diags, cur(p)->span, "E115", "expected string symbol name in @export(...)");
                        }
                        expect(p, TOK_RPAREN, "expected ')' after @export name");
                    }
                } else {
                    quds_diag_errorf(diags, cur(p)->span, "E114", "unknown annotation");
                    if (check(p, TOK_IDENT)) advance(p);
                }
                skip_newlines(p);
                continue;
            }
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "public")) {
                QudsTokenKind nk = peek(p, 1)->kind;
                if (nk != TOK_LPAREN && nk != TOK_EQ && nk != TOK_COLON && nk != TOK_LT) {
                    advance(p);
                    is_pub = true;
                    continue;
                }
            }
            if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "private")) {
                QudsTokenKind nk = peek(p, 1)->kind;
                if (nk != TOK_LPAREN && nk != TOK_EQ && nk != TOK_COLON && nk != TOK_LT) {
                    advance(p);
                    is_private = true;
                    continue;
                }
            }
            break;
        }

        bool is_async = match(p, TOK_KW_ASYNC);

        if (check(p, TOK_KW_VALUE) ||
            (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "union") && peek(p, 1)->kind == TOK_IDENT)) {
            bool is_union = !check(p, TOK_KW_VALUE);
            QudsValueClassDecl *vc = parse_value_class(p, is_union);
            if (vc) {
                vc->is_packed = is_packed;
                vc->align_bytes = align_bytes;
                vc->is_pub = is_pub;
                vc->is_private = is_private;
                if (vcount >= vcap) {
                    size_t nc = vcap ? vcap * 2 : 4;
                    QudsValueClassDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsValueClassDecl *, nc);
                    if (vcount > 0) memcpy(next, vclasses, sizeof(QudsValueClassDecl *) * vcount);
                    vclasses = next; vcap = nc;
                }
                vclasses[vcount++] = vc;
            }
        } else if (check(p, TOK_KW_INTERFACE)) {
            QudsInterfaceDecl *ifc = parse_interface(p);
            if (ifc) {
                ifc->is_pub = is_pub;
                ifc->is_private = is_private;
                if (icount >= icap) {
                    size_t nc = icap ? icap * 2 : 4;
                    QudsInterfaceDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsInterfaceDecl *, nc);
                    if (icount > 0) memcpy(next, ifaces, sizeof(QudsInterfaceDecl *) * icount);
                    ifaces = next; icap = nc;
                }
                ifaces[icount++] = ifc;
            }
        } else if (check(p, TOK_KW_CLASS)) {
            QudsClassDecl *cls = parse_heap_class(p);
            if (cls) {
                cls->is_pub = is_pub;
                cls->is_private = is_private;
                if (clcount >= clcap) {
                    size_t nc = clcap ? clcap * 2 : 4;
                    QudsClassDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsClassDecl *, nc);
                    if (clcount > 0) memcpy(next, classes, sizeof(QudsClassDecl *) * clcount);
                    classes = next; clcap = nc;
                }
                classes[clcount++] = cls;
            }
        } else if (check(p, TOK_KW_SEALED)) {
            QudsSealedDecl *sd = parse_sealed(p);
            if (sd) {
                sd->is_pub = is_pub;
                sd->is_private = is_private;
                if (scount >= scap) {
                    size_t nc = scap ? scap * 2 : 4;
                    QudsSealedDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsSealedDecl *, nc);
                    if (scount > 0) memcpy(next, sealeds, sizeof(QudsSealedDecl *) * scount);
                    sealeds = next; scap = nc;
                }
                sealeds[scount++] = sd;
            }
        } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "enum") &&
                   peek(p, 1)->kind == TOK_IDENT && peek(p, 2)->kind == TOK_COLON) {
            QudsExtendDecl *enum_ext = NULL;
            QudsSealedDecl *sd = parse_enum(p, &enum_ext);
            if (enum_ext) {
                enum_ext->is_pub = is_pub;
                enum_ext->is_private = is_private;
                if (excount >= excap) {
                    size_t nc = excap ? excap * 2 : 4;
                    QudsExtendDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsExtendDecl *, nc);
                    if (excount > 0) memcpy(next, extends, sizeof(QudsExtendDecl *) * excount);
                    extends = next; excap = nc;
                }
                extends[excount++] = enum_ext;
            }
            if (sd) {
                sd->is_pub = is_pub;
                sd->is_private = is_private;
                sd->is_flags = is_flags;
                if (scount >= scap) {
                    size_t nc = scap ? scap * 2 : 4;
                    QudsSealedDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsSealedDecl *, nc);
                    if (scount > 0) memcpy(next, sealeds, sizeof(QudsSealedDecl *) * scount);
                    sealeds = next; scap = nc;
                }
                sealeds[scount++] = sd;
            }
        } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "type") &&
                   peek(p, 1)->kind == TOK_IDENT &&
                   (peek(p, 2)->kind == TOK_ASSIGN ||
                    (peek(p, 2)->kind == TOK_IDENT && quds_sv_eq_cstr(peek(p, 2)->lexeme, "wraps")))) {
            QudsTypeAliasDecl *ta = NULL;
            QudsValueClassDecl *nt = NULL;
            parse_type_decl(p, &ta, &nt);
            if (ta) {
                ta->is_pub = is_pub;
                ta->is_private = is_private;
                if (tacount >= tacap) {
                    size_t nc = tacap ? tacap * 2 : 4;
                    QudsTypeAliasDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsTypeAliasDecl *, nc);
                    if (tacount > 0) memcpy(next, aliases, sizeof(QudsTypeAliasDecl *) * tacount);
                    aliases = next; tacap = nc;
                }
                aliases[tacount++] = ta;
            } else if (nt) {
                nt->is_packed = is_packed;
                nt->align_bytes = align_bytes;
                nt->is_pub = is_pub;
                nt->is_private = is_private;
                if (vcount >= vcap) {
                    size_t nc = vcap ? vcap * 2 : 4;
                    QudsValueClassDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsValueClassDecl *, nc);
                    if (vcount > 0) memcpy(next, vclasses, sizeof(QudsValueClassDecl *) * vcount);
                    vclasses = next; vcap = nc;
                }
                vclasses[vcount++] = nt;
            }
        } else if (check(p, TOK_IDENT) &&
                   (quds_sv_eq_cstr(cur(p)->lexeme, "extend") || quds_sv_eq_cstr(cur(p)->lexeme, "augment")) &&
                   peek(p, 1)->kind != TOK_LPAREN && peek(p, 1)->kind != TOK_COLON &&
                   peek(p, 1)->kind != TOK_ASSIGN) {
            bool is_aug = quds_sv_eq_cstr(cur(p)->lexeme, "augment");
            QudsExtendDecl *ex = parse_extend_decl(p, is_aug);
            if (ex) {
                ex->is_pub = is_pub;
                ex->is_private = is_private;
                if (excount >= excap) {
                    size_t nc = excap ? excap * 2 : 4;
                    QudsExtendDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsExtendDecl *, nc);
                    if (excount > 0) memcpy(next, extends, sizeof(QudsExtendDecl *) * excount);
                    extends = next; excap = nc;
                }
                extends[excount++] = ex;
            }
        } else if (check(p, TOK_KW_EXTERN)) {
            QudsExternBlock *eb = parse_extern_block(p);
            if (eb) {
                if (ecount >= ecap) {
                    size_t nc = ecap ? ecap * 2 : 4;
                    QudsExternBlock **next = QUDS_ARENA_NEW_ARRAY(arena, QudsExternBlock *, nc);
                    if (ecount > 0) memcpy(next, externs, sizeof(QudsExternBlock *) * ecount);
                    externs = next; ecap = nc;
                }
                externs[ecount++] = eb;
            }
        } else if (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "static_assert") &&
                   peek(p, 1)->kind == TOK_LPAREN) {
            QudsSpan sa_start = cur(p)->span;
            QudsConstDecl *cd = QUDS_ARENA_NEW(arena, QudsConstDecl);
            cd->name = quds_sv_from_cstr("__static_assert");
            cd->is_static_assert = true;
            cd->resolved_type = quds_type_primitive(TY_VOID);
            cd->init = parse_expr(p);
            cd->span = quds_span_merge(sa_start, cd->init->span);
            if (check(p, TOK_NEWLINE)) advance(p);
            if (ccount >= ccap) {
                size_t nc = ccap ? ccap * 2 : 4;
                QudsConstDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsConstDecl *, nc);
                if (ccount > 0) memcpy(next, consts, sizeof(QudsConstDecl *) * ccount);
                consts = next; ccap = nc;
            }
            consts[ccount++] = cd;
        } else if (check(p, TOK_KW_CONST) && peek(p, 1)->kind == TOK_IDENT &&
                   (peek(p, 2)->kind == TOK_LPAREN || peek(p, 2)->kind == TOK_LT)) {
            advance(p); /* 'const' */
            if (!is_top_func_start(p)) {
                quds_diag_errorf(diags, cur(p)->span, "E111", "expected function declaration after 'const'");
                sync_to_newline(p);
                continue;
            }
            QudsFuncDecl *fn = parse_func_decl(p, NULL, NULL, is_noalloc, false, false);
            fn->is_const_fn = true;
            fn->is_pub = is_pub;
            fn->is_private = is_private;
            if (fcount >= fcap) {
                size_t nc = fcap ? fcap * 2 : 8;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsFuncDecl *, nc);
                if (fcount > 0) memcpy(next, funcs, sizeof(QudsFuncDecl *) * fcount);
                funcs = next; fcap = nc;
            }
            funcs[fcount++] = fn;
        } else if (check(p, TOK_KW_CONST) ||
                   (check(p, TOK_IDENT) && quds_sv_eq_cstr(cur(p)->lexeme, "static") &&
                    peek(p, 1)->kind == TOK_KW_VAR)) {
            bool is_static_var = false;
            QudsSpan sstart = cur(p)->span;
            if (!check(p, TOK_KW_CONST)) {
                is_static_var = true;
                advance(p);
            }
            QudsConstDecl *cd = parse_top_const(p, is_static_var);
            if (cd) {
                if (is_static_var) cd->span = quds_span_merge(sstart, cd->span);
                cd->align_bytes = align_bytes;
                cd->section_name = section_name;
                cd->is_used = is_used;
                cd->is_export = is_export;
                cd->export_name = export_name;
                cd->is_pub = is_pub;
                cd->is_private = is_private;
                if (ccount >= ccap) {
                    size_t nc = ccap ? ccap * 2 : 4;
                    QudsConstDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsConstDecl *, nc);
                    if (ccount > 0) memcpy(next, consts, sizeof(QudsConstDecl *) * ccount);
                    consts = next; ccap = nc;
                }
                consts[ccount++] = cd;
            }
        } else if (is_top_func_start(p)) {
            QudsFuncDecl *fn = parse_func_decl(p, NULL, NULL, is_noalloc, false, false);
            fn->is_async = is_async;
            fn->is_export = is_export;
            fn->export_name = export_name;
            fn->section_name = section_name;
            fn->callconv = fn_callconv;
            fn->is_naked = is_naked;
            fn->is_used = is_used;
            fn->is_noinline = is_noinline;
            fn->is_pub = is_pub;
            fn->is_private = is_private;
            if (fcount >= fcap) {
                size_t nc = fcap ? fcap * 2 : 8;
                QudsFuncDecl **next = QUDS_ARENA_NEW_ARRAY(arena, QudsFuncDecl *, nc);
                if (fcount > 0) memcpy(next, funcs, sizeof(QudsFuncDecl *) * fcount);
                funcs = next; fcap = nc;
            }
            funcs[fcount++] = fn;
        } else {
            size_t before_pos = p->pos;
            quds_diag_errorf(diags, cur(p)->span, "E112",
                             "unexpected token '%s' at top level", quds_token_kind_name(cur(p)->kind));
            sync_to_newline(p);
            if (p->pos == before_pos && !check(p, TOK_EOF) && !(stop_at_dedent && check(p, TOK_DEDENT))) advance(p);
        }
    }

    out->uses = uses; out->use_count = ucount;
    out->vclasses = vclasses; out->vclass_count = vcount;
    out->interfaces = ifaces; out->iface_count = icount;
    out->classes = classes; out->class_count = clcount;
    out->sealeds = sealeds; out->sealed_count = scount;
    out->type_aliases = aliases; out->type_alias_count = tacount;
    out->extends = extends; out->extend_count = excount;
    out->top_whens = top_whens; out->top_when_count = twcount;
    out->externs = externs; out->extern_count = ecount;
    out->consts = consts; out->const_count = ccount;
    out->funcs = funcs; out->func_count = fcount;
}

bool quds_parse(const QudsTokenList *tokens, QudsArena *arena, QudsDiagList *diags, QudsProgram *out) {
    memset(out, 0, sizeof(*out));
    Parser p;
    memset(&p, 0, sizeof(p));
    p.tokens = tokens->items;
    p.count = tokens->count;
    p.arena = arena;
    p.diags = diags;

    parse_top_decls(&p, false, out);
    return !quds_diag_has_errors(diags);
}
