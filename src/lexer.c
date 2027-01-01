#include "lexer.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Lexer {
    const QudsSource *src;
    QudsArena *arena;
    QudsDiagList *diags;
    QudsTokenList *out;
    size_t pos;
    uint32_t line;
    uint32_t col;
    uint32_t indent_stack[256];
    size_t indent_top;
    int paren_depth;
    int interp_depth;
    int interp_brace_stack[64];
    bool at_line_start;
    bool last_was_newline;
} Lexer;

static void push_token(Lexer *lx, QudsToken tok) {
    if (lx->out->count >= lx->out->cap) {
        size_t next_cap = lx->out->cap ? lx->out->cap * 2 : 128;
        QudsToken *next = (QudsToken *)realloc(lx->out->items, sizeof(QudsToken) * next_cap);
        if (!next) {
            fprintf(stderr, "qudsc: out of memory growing token list\n");
            abort();
        }
        lx->out->items = next;
        lx->out->cap = next_cap;
    }
    lx->out->items[lx->out->count++] = tok;
    lx->last_was_newline = (tok.kind == TOK_NEWLINE || tok.kind == TOK_INDENT || tok.kind == TOK_DEDENT);
}

static QudsToken make_tok(QudsTokenKind kind, const char *start, size_t len, QudsSpan span) {
    QudsToken t;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    t.lexeme = quds_sv_from_parts(start, len);
    t.span = span;
    return t;
}

static char peek_at(const Lexer *lx, size_t delta) {
    if (lx->pos + delta >= lx->src->length) {
        return '\0';
    }
    return lx->src->text[lx->pos + delta];
}

static char advance(Lexer *lx) {
    if (lx->pos >= lx->src->length) {
        return '\0';
    }
    char c = lx->src->text[lx->pos++];
    if (c == '\n') {
        lx->line++;
        lx->col = 1;
    } else {
        lx->col++;
    }
    return c;
}

static bool is_ident_start(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}

static bool is_ident_cont(unsigned char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

static void skip_block_comment(Lexer *lx) {
    uint32_t start_off = (uint32_t)lx->pos;
    uint32_t start_line = lx->line;
    uint32_t start_col = lx->col;
    advance(lx);
    advance(lx);
    int depth = 1;
    while (lx->pos < lx->src->length && depth > 0) {
        if (peek_at(lx, 0) == '/' && peek_at(lx, 1) == '*') {
            advance(lx);
            advance(lx);
            depth++;
        } else if (peek_at(lx, 0) == '*' && peek_at(lx, 1) == '/') {
            advance(lx);
            advance(lx);
            depth--;
        } else {
            advance(lx);
        }
    }
    if (depth > 0) {
        quds_diag_errorf(lx->diags,
                         quds_span_make(start_off, 2, start_line, start_col),
                         "E003", "unterminated block comment");
    }
}

static void skip_line_comment(Lexer *lx) {
    while (lx->pos < lx->src->length && peek_at(lx, 0) != '\n') {
        advance(lx);
    }
}

static void handle_line_start(Lexer *lx) {
    while (lx->pos < lx->src->length) {
        size_t line_begin = lx->pos;
        uint32_t line_num = lx->line;
        uint32_t spaces = 0;
        bool has_tab = false;

        while (lx->pos < lx->src->length) {
            char c = peek_at(lx, 0);
            if (c == ' ') {
                spaces++;
                advance(lx);
            } else if (c == '\t') {
                has_tab = true;
                spaces += 4;
                advance(lx);
            } else {
                break;
            }
        }

        char next = peek_at(lx, 0);
        if (next == '\r') {
            advance(lx);
            if (peek_at(lx, 0) == '\n') advance(lx);
            continue;
        }
        if (next == '\n') {
            advance(lx);
            continue;
        }
        if (next == '#') {
            skip_line_comment(lx);
            if (peek_at(lx, 0) == '\n') advance(lx);
            continue;
        }
        if (next == '/' && peek_at(lx, 1) == '*') {
            skip_block_comment(lx);
            while (peek_at(lx, 0) == ' ' || peek_at(lx, 0) == '\t') advance(lx);
            if (peek_at(lx, 0) == '\r') advance(lx);
            if (peek_at(lx, 0) == '\n') {
                advance(lx);
                continue;
            }
            if (peek_at(lx, 0) == '\0') break;
        }
        if (next == '\0') break;

        if (has_tab) {
            quds_diag_errorf(lx->diags,
                             quds_span_make((uint32_t)line_begin, (uint32_t)(lx->pos - line_begin), line_num, 1),
                             "E001", "tabs are not allowed in indentation; use spaces");
        }

        if (lx->paren_depth > 0 || lx->interp_depth > 0) {
            lx->at_line_start = false;
            return;
        }

        uint32_t cur_indent = lx->indent_stack[lx->indent_top];
        QudsSpan sp = quds_span_make((uint32_t)line_begin, spaces, line_num, 1);

        if (spaces > cur_indent) {
            if (lx->indent_top + 1 >= 256) {
                quds_diag_errorf(lx->diags, sp, "E002", "indentation nesting limit exceeded");
                lx->at_line_start = false;
                return;
            }
            lx->indent_stack[++lx->indent_top] = spaces;
            push_token(lx, make_tok(TOK_INDENT, lx->src->text + line_begin, spaces, sp));
        } else if (spaces < cur_indent) {
            while (lx->indent_top > 0 && spaces < lx->indent_stack[lx->indent_top]) {
                lx->indent_top--;
                push_token(lx, make_tok(TOK_DEDENT, lx->src->text + line_begin, 0, sp));
            }
            if (spaces != lx->indent_stack[lx->indent_top]) {
                quds_diag_errorf(lx->diags, sp, "E002",
                                 "inconsistent dedent level (%u spaces does not match any outer block)",
                                 spaces);
            }
        }

        lx->at_line_start = false;
        return;
    }
    lx->at_line_start = false;
}

static QudsTokenKind classify_keyword(QudsStrView sv) {
    if (quds_sv_eq_cstr(sv, "var")) return TOK_KW_VAR;
    if (quds_sv_eq_cstr(sv, "const")) return TOK_KW_CONST;
    if (quds_sv_eq_cstr(sv, "shadow")) return TOK_KW_SHADOW;
    if (quds_sv_eq_cstr(sv, "value")) return TOK_KW_VALUE;
    if (quds_sv_eq_cstr(sv, "class")) return TOK_KW_CLASS;
    if (quds_sv_eq_cstr(sv, "interface")) return TOK_KW_INTERFACE;
    if (quds_sv_eq_cstr(sv, "implements")) return TOK_KW_IMPLEMENTS;
    if (quds_sv_eq_cstr(sv, "extends")) return TOK_KW_EXTENDS;
    if (quds_sv_eq_cstr(sv, "sealed")) return TOK_KW_SEALED;
    if (quds_sv_eq_cstr(sv, "match")) return TOK_KW_MATCH;
    if (quds_sv_eq_cstr(sv, "capture")) return TOK_KW_CAPTURE;
    if (quds_sv_eq_cstr(sv, "extern")) return TOK_KW_EXTERN;
    if (quds_sv_eq_cstr(sv, "unsafe")) return TOK_KW_UNSAFE;
    if (quds_sv_eq_cstr(sv, "header")) return TOK_KW_HEADER;
    if (quds_sv_eq_cstr(sv, "use")) return TOK_KW_USE;
    if (quds_sv_eq_cstr(sv, "async")) return TOK_KW_ASYNC;
    if (quds_sv_eq_cstr(sv, "await")) return TOK_KW_AWAIT;
    if (quds_sv_eq_cstr(sv, "spawn")) return TOK_KW_SPAWN;
    if (quds_sv_eq_cstr(sv, "task_group")) return TOK_KW_TASK_GROUP;
    if (quds_sv_eq_cstr(sv, "mut")) return TOK_KW_MUT;
    if (quds_sv_eq_cstr(sv, "take")) return TOK_KW_TAKE;
    if (quds_sv_eq_cstr(sv, "move")) return TOK_KW_MOVE;
    if (quds_sv_eq_cstr(sv, "weak")) return TOK_KW_WEAK;
    if (quds_sv_eq_cstr(sv, "readonly")) return TOK_KW_READONLY;
    if (quds_sv_eq_cstr(sv, "if")) return TOK_KW_IF;
    if (quds_sv_eq_cstr(sv, "else")) return TOK_KW_ELSE;
    if (quds_sv_eq_cstr(sv, "let")) return TOK_KW_LET;
    if (quds_sv_eq_cstr(sv, "for")) return TOK_KW_FOR;
    if (quds_sv_eq_cstr(sv, "in")) return TOK_KW_IN;
    if (quds_sv_eq_cstr(sv, "step")) return TOK_KW_STEP;
    if (quds_sv_eq_cstr(sv, "while")) return TOK_KW_WHILE;
    if (quds_sv_eq_cstr(sv, "repeat")) return TOK_KW_REPEAT;
    if (quds_sv_eq_cstr(sv, "break")) return TOK_KW_BREAK;
    if (quds_sv_eq_cstr(sv, "continue")) return TOK_KW_CONTINUE;
    if (quds_sv_eq_cstr(sv, "return")) return TOK_KW_RETURN;
    if (quds_sv_eq_cstr(sv, "defer")) return TOK_KW_DEFER;
    if (quds_sv_eq_cstr(sv, "using")) return TOK_KW_USING;
    if (quds_sv_eq_cstr(sv, "try")) return TOK_KW_TRY;
    if (quds_sv_eq_cstr(sv, "catch")) return TOK_KW_CATCH;
    if (quds_sv_eq_cstr(sv, "map")) return TOK_KW_MAP;
    if (quds_sv_eq_cstr(sv, "missing")) return TOK_KW_MISSING;
    if (quds_sv_eq_cstr(sv, "and")) return TOK_KW_AND;
    if (quds_sv_eq_cstr(sv, "or")) return TOK_KW_OR;
    if (quds_sv_eq_cstr(sv, "not")) return TOK_KW_NOT;
    if (quds_sv_eq_cstr(sv, "true")) return TOK_KW_TRUE;
    if (quds_sv_eq_cstr(sv, "false")) return TOK_KW_FALSE;
    if (quds_sv_eq_cstr(sv, "null")) return TOK_KW_NULL;
    if (quds_sv_eq_cstr(sv, "to")) return TOK_KW_TO;
    if (quds_sv_eq_cstr(sv, "print")) return TOK_KW_PRINT;
    if (quds_sv_eq_cstr(sv, "panic")) return TOK_KW_PANIC;
    if (quds_sv_eq_cstr(sv, "void")) return TOK_KW_VOID;
    return TOK_IDENT;
}

static void lex_number(Lexer *lx) {
    size_t start = lx->pos;
    uint32_t line = lx->line;
    uint32_t col = lx->col;
    bool is_float = false;
    int base = 10;

    if (peek_at(lx, 0) == '0' && (peek_at(lx, 1) == 'x' || peek_at(lx, 1) == 'X')) {
        base = 16;
        advance(lx);
        advance(lx);
        while (isxdigit((unsigned char)peek_at(lx, 0)) || peek_at(lx, 0) == '_') advance(lx);
    } else if (peek_at(lx, 0) == '0' && (peek_at(lx, 1) == 'b' || peek_at(lx, 1) == 'B')) {
        base = 2;
        advance(lx);
        advance(lx);
        while (peek_at(lx, 0) == '0' || peek_at(lx, 0) == '1' || peek_at(lx, 0) == '_') advance(lx);
    } else {
        while (isdigit((unsigned char)peek_at(lx, 0)) || peek_at(lx, 0) == '_') advance(lx);
        if (peek_at(lx, 0) == '.' && isdigit((unsigned char)peek_at(lx, 1))) {
            is_float = true;
            advance(lx);
            while (isdigit((unsigned char)peek_at(lx, 0)) || peek_at(lx, 0) == '_') advance(lx);
        }
        if (peek_at(lx, 0) == 'e' || peek_at(lx, 0) == 'E') {
            is_float = true;
            advance(lx);
            if (peek_at(lx, 0) == '+' || peek_at(lx, 0) == '-') advance(lx);
            while (isdigit((unsigned char)peek_at(lx, 0)) || peek_at(lx, 0) == '_') advance(lx);
        }
    }

    size_t len = lx->pos - start;
    QudsSpan sp = quds_span_make((uint32_t)start, (uint32_t)len, line, col);
    char clean[128];
    size_t ci = 0;
    size_t parse_start = (base == 16 || base == 2) ? start + 2 : start;
    for (size_t i = parse_start; i < lx->pos && ci + 1 < sizeof(clean); i++) {
        if (lx->src->text[i] != '_') clean[ci++] = lx->src->text[i];
    }
    clean[ci] = '\0';

    if (is_float) {
        QudsToken tok = make_tok(TOK_FLOAT_LIT, lx->src->text + start, len, sp);
        errno = 0;
        tok.float_val = strtod(clean, NULL);
        if (errno == ERANGE) quds_diag_errorf(lx->diags, sp, "E004", "float literal out of range");
        push_token(lx, tok);
    } else {
        QudsToken tok = make_tok(TOK_INT_LIT, lx->src->text + start, len, sp);
        errno = 0;
        if (ci == 0) {
            quds_diag_errorf(lx->diags, sp, "E004", "invalid integer literal");
            tok.int_val = 0;
        } else {
            tok.int_val = (int64_t)strtoull(clean, NULL, base);
            if (errno == ERANGE) quds_diag_errorf(lx->diags, sp, "E004", "integer literal out of range");
        }
        push_token(lx, tok);
    }
}

static void lex_string_chunk(Lexer *lx, bool continuing_interp) {
    size_t start = lx->pos;
    uint32_t line = lx->line;
    uint32_t col = lx->col;
    advance(lx); /* opening '"' or closing '}' of previous interpolation */

    QudsBuf buf;
    quds_buf_init(&buf);
    bool closed = false;
    bool hit_interp = false;

    while (lx->pos < lx->src->length) {
        char c = advance(lx);
        if (c == '"') {
            closed = true;
            break;
        }
        if (c == '{') {
            hit_interp = true;
            break;
        }
        if (c == '\n') {
            quds_diag_errorf(lx->diags,
                             quds_span_make((uint32_t)start, (uint32_t)(lx->pos - start), line, col),
                             "E005", "unterminated string literal");
            break;
        }
        if (c == '\\') {
            if (lx->pos >= lx->src->length) break;
            char esc = advance(lx);
            switch (esc) {
                case 'n': quds_buf_push_char(&buf, '\n'); break;
                case 'r': quds_buf_push_char(&buf, '\r'); break;
                case 't': quds_buf_push_char(&buf, '\t'); break;
                case '\\': quds_buf_push_char(&buf, '\\'); break;
                case '"': quds_buf_push_char(&buf, '"'); break;
                case '0': quds_buf_push_char(&buf, '\0'); break;
                case '{': quds_buf_push_char(&buf, '{'); break;
                case '}': quds_buf_push_char(&buf, '}'); break;
                default:
                    quds_diag_errorf(lx->diags,
                                     quds_span_make((uint32_t)(lx->pos - 2), 2, lx->line, lx->col >= 2 ? lx->col - 2 : 1),
                                     "E006", "unknown escape sequence '\\%c'", esc);
                    quds_buf_push_char(&buf, esc);
                    break;
            }
        } else {
            quds_buf_push_char(&buf, c);
        }
    }

    size_t len = lx->pos - start;
    QudsSpan sp = quds_span_make((uint32_t)start, (uint32_t)len, line, col);
    if (!closed && !hit_interp && lx->pos >= lx->src->length) {
        quds_diag_errorf(lx->diags, sp, "E005", "unterminated string literal");
    }

    QudsTokenKind kind = TOK_STRING_LIT;
    if (hit_interp) {
        kind = continuing_interp ? TOK_STR_INTERP_MID : TOK_STR_INTERP_START;
        if (lx->interp_depth < 64) {
            lx->interp_brace_stack[lx->interp_depth++] = 0;
        }
    } else if (continuing_interp) {
        kind = TOK_STR_INTERP_END;
    }

    QudsToken tok = make_tok(kind, lx->src->text + start, len, sp);
    tok.str_val = quds_arena_strdup(lx->arena, buf.data ? buf.data : "", buf.len);
    tok.str_len = buf.len;
    quds_buf_free(&buf);
    push_token(lx, tok);
}

bool quds_lex(const QudsSource *src, QudsArena *arena, QudsDiagList *diags, QudsTokenList *out) {
    memset(out, 0, sizeof(*out));
    Lexer lx;
    memset(&lx, 0, sizeof(lx));
    lx.src = src;
    lx.arena = arena;
    lx.diags = diags;
    lx.out = out;
    lx.line = 1;
    lx.col = 1;
    lx.indent_stack[0] = 0;
    lx.indent_top = 0;
    lx.at_line_start = true;
    lx.last_was_newline = true;

    while (lx.pos < src->length) {
        if (lx.at_line_start) {
            handle_line_start(&lx);
            if (lx.pos >= src->length) break;
        }

        char c = peek_at(&lx, 0);
        if (c == ' ' || c == '\t' || c == '\r') {
            advance(&lx);
            continue;
        }
        if (c == '#') {
            skip_line_comment(&lx);
            continue;
        }
        if (c == '/' && peek_at(&lx, 1) == '*') {
            skip_block_comment(&lx);
            continue;
        }
        if (c == '\n') {
            size_t start = lx.pos;
            uint32_t line = lx.line;
            uint32_t col = lx.col;
            advance(&lx);
            if (lx.paren_depth == 0 && lx.interp_depth == 0 && !lx.last_was_newline) {
                push_token(&lx, make_tok(TOK_NEWLINE, src->text + start, 1,
                                         quds_span_make((uint32_t)start, 1, line, col)));
            }
            lx.at_line_start = true;
            continue;
        }

        if (c == '}' && lx.interp_depth > 0) {
            if (lx.interp_brace_stack[lx.interp_depth - 1] == 0) {
                lx.interp_depth--;
                lex_string_chunk(&lx, true);
                continue;
            }
            lx.interp_brace_stack[lx.interp_depth - 1]--;
            advance(&lx);
            continue;
        }
        if (c == '{' && lx.interp_depth > 0) {
            lx.interp_brace_stack[lx.interp_depth - 1]++;
            advance(&lx);
            continue;
        }

        if (isdigit((unsigned char)c)) {
            lex_number(&lx);
            continue;
        }
        if (c == '"') {
            lex_string_chunk(&lx, false);
            continue;
        }
        if (is_ident_start((unsigned char)c)) {
            size_t start = lx.pos;
            uint32_t line = lx.line;
            uint32_t col = lx.col;
            while (is_ident_cont((unsigned char)peek_at(&lx, 0))) advance(&lx);
            size_t len = lx.pos - start;
            QudsStrView sv = quds_sv_from_parts(src->text + start, len);
            QudsTokenKind kind = classify_keyword(sv);
            push_token(&lx, make_tok(kind, src->text + start, len,
                                     quds_span_make((uint32_t)start, (uint32_t)len, line, col)));
            continue;
        }

        size_t start = lx.pos;
        uint32_t line = lx.line;
        uint32_t col = lx.col;
        char c1 = peek_at(&lx, 1);
        char c2 = peek_at(&lx, 2);

        if (c == '.' && c1 == '.' && c2 == '<') {
            advance(&lx); advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_DOT_DOT_LT, src->text + start, 3,
                                     quds_span_make((uint32_t)start, 3, line, col)));
            continue;
        }
        if (c == '.' && c1 == '.' && c2 == '.') {
            advance(&lx); advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_ELLIPSIS, src->text + start, 3,
                                     quds_span_make((uint32_t)start, 3, line, col)));
            continue;
        }
        if (c == '.' && c1 == '.') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_DOT_DOT, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '-' && c1 == '>') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_ARROW, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '~' && c1 == '/') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_TILDE_SLASH, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '|' && c1 == '>') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_PIPELINE, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '?' && c1 == '?') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_QQ, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '=' && c1 == '>') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_FAT_ARROW, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '=' && c1 == '=') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_EQ, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '!' && c1 == '=') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_NEQ, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '<' && c1 == '=') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_LTE, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '>' && c1 == '=') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_GTE, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '<' && c1 == '<') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_LSHIFT, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '>' && c1 == '>') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_RSHIFT, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '+' && c1 == '=') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_PLUS_ASSIGN, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '-' && c1 == '=') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_MINUS_ASSIGN, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '*' && c1 == '=') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_STAR_ASSIGN, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '/' && c1 == '=') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_SLASH_ASSIGN, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }
        if (c == '%' && c1 == '=') {
            advance(&lx); advance(&lx);
            push_token(&lx, make_tok(TOK_PERCENT_ASSIGN, src->text + start, 2,
                                     quds_span_make((uint32_t)start, 2, line, col)));
            continue;
        }

        advance(&lx);
        QudsSpan sp = quds_span_make((uint32_t)start, 1, line, col);
        QudsTokenKind single = TOK_EOF;
        switch (c) {
            case '(': single = TOK_LPAREN; lx.paren_depth++; break;
            case ')': single = TOK_RPAREN; if (lx.paren_depth > 0) lx.paren_depth--; break;
            case '[': single = TOK_LBRACKET; lx.paren_depth++; break;
            case ']': single = TOK_RBRACKET; if (lx.paren_depth > 0) lx.paren_depth--; break;
            case ',': single = TOK_COMMA; break;
            case ':': single = TOK_COLON; break;
            case ';': single = TOK_SEMICOLON; break;
            case '.': single = TOK_DOT; break;
            case '=': single = TOK_ASSIGN; break;
            case '<': single = TOK_LT; break;
            case '>': single = TOK_GT; break;
            case '+': single = TOK_PLUS; break;
            case '-': single = TOK_MINUS; break;
            case '*': single = TOK_STAR; break;
            case '/': single = TOK_SLASH; break;
            case '%': single = TOK_PERCENT; break;
            case '!': single = TOK_BANG; break;
            case '?': single = TOK_QUESTION; break;
            case '@': single = TOK_AT; break;
            case '&': single = TOK_AMP; break;
            case '|': single = TOK_PIPE; break;
            case '^': single = TOK_CARET; break;
            case '~': single = TOK_TILDE; break;
            default:
                quds_diag_errorf(diags, sp, "E007", "unexpected character '%c' (0x%02x)",
                                 isprint((unsigned char)c) ? c : '?', (unsigned char)c);
                continue;
        }
        push_token(&lx, make_tok(single, src->text + start, 1, sp));
    }

    QudsSpan eof_sp = quds_span_make((uint32_t)lx.pos, 0, lx.line, lx.col);
    if (!lx.last_was_newline) {
        push_token(&lx, make_tok(TOK_NEWLINE, src->text + lx.pos, 0, eof_sp));
    }
    while (lx.indent_top > 0) {
        lx.indent_top--;
        push_token(&lx, make_tok(TOK_DEDENT, src->text + lx.pos, 0, eof_sp));
    }
    push_token(&lx, make_tok(TOK_EOF, src->text + lx.pos, 0, eof_sp));

    return !quds_diag_has_errors(diags);
}

void quds_token_list_free(QudsTokenList *list) {
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

const char *quds_token_kind_name(QudsTokenKind kind) {
    switch (kind) {
        case TOK_EOF: return "EOF";
        case TOK_NEWLINE: return "NEWLINE";
        case TOK_INDENT: return "INDENT";
        case TOK_DEDENT: return "DEDENT";
        case TOK_IDENT: return "IDENT";
        case TOK_INT_LIT: return "INT_LIT";
        case TOK_FLOAT_LIT: return "FLOAT_LIT";
        case TOK_STRING_LIT: return "STRING_LIT";
        case TOK_STR_INTERP_START: return "STR_INTERP_START";
        case TOK_STR_INTERP_MID: return "STR_INTERP_MID";
        case TOK_STR_INTERP_END: return "STR_INTERP_END";
        case TOK_KW_VAR: return "var";
        case TOK_KW_CONST: return "const";
        case TOK_KW_SHADOW: return "shadow";
        case TOK_KW_VALUE: return "value";
        case TOK_KW_CLASS: return "class";
        case TOK_KW_INTERFACE: return "interface";
        case TOK_KW_IMPLEMENTS: return "implements";
        case TOK_KW_EXTENDS: return "extends";
        case TOK_KW_SEALED: return "sealed";
        case TOK_KW_MATCH: return "match";
        case TOK_KW_CAPTURE: return "capture";
        case TOK_KW_EXTERN: return "extern";
        case TOK_KW_UNSAFE: return "unsafe";
        case TOK_KW_HEADER: return "header";
        case TOK_KW_USE: return "use";
        case TOK_KW_ASYNC: return "async";
        case TOK_KW_AWAIT: return "await";
        case TOK_KW_SPAWN: return "spawn";
        case TOK_KW_TASK_GROUP: return "task_group";
        case TOK_KW_MUT: return "mut";
        case TOK_KW_TAKE: return "take";
        case TOK_KW_MOVE: return "move";
        case TOK_KW_WEAK: return "weak";
        case TOK_KW_READONLY: return "readonly";
        case TOK_KW_IF: return "if";
        case TOK_KW_ELSE: return "else";
        case TOK_KW_LET: return "let";
        case TOK_KW_FOR: return "for";
        case TOK_KW_IN: return "in";
        case TOK_KW_STEP: return "step";
        case TOK_KW_WHILE: return "while";
        case TOK_KW_REPEAT: return "repeat";
        case TOK_KW_BREAK: return "break";
        case TOK_KW_CONTINUE: return "continue";
        case TOK_KW_RETURN: return "return";
        case TOK_KW_DEFER: return "defer";
        case TOK_KW_USING: return "using";
        case TOK_KW_TRY: return "try";
        case TOK_KW_CATCH: return "catch";
        case TOK_KW_MAP: return "map";
        case TOK_KW_MISSING: return "missing";
        case TOK_KW_AND: return "and";
        case TOK_KW_OR: return "or";
        case TOK_KW_NOT: return "not";
        case TOK_KW_TRUE: return "true";
        case TOK_KW_FALSE: return "false";
        case TOK_KW_NULL: return "null";
        case TOK_KW_TO: return "to";
        case TOK_KW_PRINT: return "print";
        case TOK_KW_PANIC: return "panic";
        case TOK_KW_VOID: return "void";
        case TOK_LPAREN: return "(";
        case TOK_RPAREN: return ")";
        case TOK_LBRACKET: return "[";
        case TOK_RBRACKET: return "]";
        case TOK_COMMA: return ",";
        case TOK_COLON: return ":";
        case TOK_SEMICOLON: return ";";
        case TOK_DOT: return ".";
        case TOK_DOT_DOT: return "..";
        case TOK_DOT_DOT_LT: return "..<";
        case TOK_ELLIPSIS: return "...";
        case TOK_ARROW: return "->";
        case TOK_FAT_ARROW: return "=>";
        case TOK_ASSIGN: return "=";
        case TOK_PLUS_ASSIGN: return "+=";
        case TOK_MINUS_ASSIGN: return "-=";
        case TOK_STAR_ASSIGN: return "*=";
        case TOK_SLASH_ASSIGN: return "/=";
        case TOK_PERCENT_ASSIGN: return "%=";
        case TOK_EQ: return "==";
        case TOK_NEQ: return "!=";
        case TOK_LT: return "<";
        case TOK_LTE: return "<=";
        case TOK_GT: return ">";
        case TOK_GTE: return ">=";
        case TOK_PLUS: return "+";
        case TOK_MINUS: return "-";
        case TOK_STAR: return "*";
        case TOK_SLASH: return "/";
        case TOK_TILDE_SLASH: return "~/";
        case TOK_PERCENT: return "%";
        case TOK_BANG: return "!";
        case TOK_QUESTION: return "?";
        case TOK_QQ: return "??";
        case TOK_AT: return "@";
        case TOK_AMP: return "&";
        case TOK_PIPE: return "|";
        case TOK_CARET: return "^";
        case TOK_TILDE: return "~";
        case TOK_LSHIFT: return "<<";
        case TOK_RSHIFT: return ">>";
        case TOK_PIPELINE: return "|>";
    }
    return "?";
}
