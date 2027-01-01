#ifndef QUDS_LEXER_H
#define QUDS_LEXER_H

#include "arena.h"
#include "diag.h"
#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum QudsTokenKind {
    TOK_EOF = 0,
    TOK_NEWLINE,
    TOK_INDENT,
    TOK_DEDENT,

    /* Literals & identifiers */
    TOK_IDENT,
    TOK_INT_LIT,
    TOK_FLOAT_LIT,
    TOK_STRING_LIT,
    TOK_STR_INTERP_START, /* "prefix{ */
    TOK_STR_INTERP_MID,   /* }middle{ */
    TOK_STR_INTERP_END,   /* }suffix" */

    /* Keywords */
    TOK_KW_VAR,
    TOK_KW_CONST,
    TOK_KW_SHADOW,
    TOK_KW_VALUE,
    TOK_KW_CLASS,
    TOK_KW_INTERFACE,
    TOK_KW_IMPLEMENTS,
    TOK_KW_EXTENDS,
    TOK_KW_SEALED,
    TOK_KW_MATCH,
    TOK_KW_CAPTURE,
    TOK_KW_EXTERN,
    TOK_KW_UNSAFE,
    TOK_KW_HEADER,
    TOK_KW_USE,
    TOK_KW_ASYNC,
    TOK_KW_AWAIT,
    TOK_KW_SPAWN,
    TOK_KW_TASK_GROUP,
    TOK_KW_MUT,
    TOK_KW_TAKE,
    TOK_KW_MOVE,
    TOK_KW_WEAK,
    TOK_KW_READONLY,
    TOK_KW_IF,
    TOK_KW_ELSE,
    TOK_KW_LET,
    TOK_KW_FOR,
    TOK_KW_IN,
    TOK_KW_STEP,
    TOK_KW_WHILE,
    TOK_KW_REPEAT,
    TOK_KW_BREAK,
    TOK_KW_CONTINUE,
    TOK_KW_RETURN,
    TOK_KW_DEFER,
    TOK_KW_USING,
    TOK_KW_TRY,
    TOK_KW_CATCH,
    TOK_KW_MAP,
    TOK_KW_MISSING,
    TOK_KW_AND,
    TOK_KW_OR,
    TOK_KW_NOT,
    TOK_KW_TRUE,
    TOK_KW_FALSE,
    TOK_KW_NULL,
    TOK_KW_TO,
    TOK_KW_PRINT,
    TOK_KW_PANIC,
    TOK_KW_VOID,

    /* Punctuation & operators */
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_LBRACKET,
    TOK_RBRACKET,
    TOK_COMMA,
    TOK_COLON,
    TOK_SEMICOLON,
    TOK_DOT,
    TOK_DOT_DOT,
    TOK_DOT_DOT_LT,
    TOK_ELLIPSIS,
    TOK_ARROW,
    TOK_FAT_ARROW,
    TOK_ASSIGN,
    TOK_PLUS_ASSIGN,
    TOK_MINUS_ASSIGN,
    TOK_STAR_ASSIGN,
    TOK_SLASH_ASSIGN,
    TOK_PERCENT_ASSIGN,
    TOK_EQ,
    TOK_NEQ,
    TOK_LT,
    TOK_LTE,
    TOK_GT,
    TOK_GTE,
    TOK_PLUS,
    TOK_MINUS,
    TOK_STAR,
    TOK_SLASH,
    TOK_TILDE_SLASH,
    TOK_PERCENT,
    TOK_BANG,
    TOK_QUESTION,
    TOK_QQ,
    TOK_AT,
    TOK_AMP,
    TOK_PIPE,
    TOK_CARET,
    TOK_TILDE,
    TOK_LSHIFT,
    TOK_RSHIFT,
    TOK_PIPELINE
} QudsTokenKind;

typedef struct QudsToken {
    QudsTokenKind kind;
    QudsStrView lexeme;
    QudsSpan span;
    int64_t int_val;
    double float_val;
    char *str_val; /* Unescaped UTF-8 string value (arena allocated) */
    size_t str_len;
} QudsToken;

typedef struct QudsTokenList {
    QudsToken *items;
    size_t count;
    size_t cap;
} QudsTokenList;

bool quds_lex(const QudsSource *src, QudsArena *arena, QudsDiagList *diags, QudsTokenList *out);
void quds_token_list_free(QudsTokenList *list);
const char *quds_token_kind_name(QudsTokenKind kind);

#endif /* QUDS_LEXER_H */
