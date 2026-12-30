#include "arena.h"
#include "ast.h"
#include "codegen_c.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"
#include "sema.h"
#include "source.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tests_run = 0;
static int tests_passed = 0;

#define ASSERT_TRUE(cond)                                                       \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "  FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 0;                                                           \
        }                                                                       \
    } while (0)

#define ASSERT_EQ_INT(a, b)                                                     \
    do {                                                                        \
        long long _a = (long long)(a);                                          \
        long long _b = (long long)(b);                                          \
        if (_a != _b) {                                                         \
            fprintf(stderr, "  FAIL at %s:%d: %lld != %lld (%s vs %s)\n",       \
                    __FILE__, __LINE__, _a, _b, #a, #b);                        \
            return 0;                                                           \
        }                                                                       \
    } while (0)

#define RUN_TEST(fn)                                    \
    do {                                                \
        tests_run++;                                    \
        if (fn()) {                                     \
            tests_passed++;                             \
            printf("  [PASS] %s\n", #fn);               \
        } else {                                        \
            fprintf(stderr, "  [FAIL] %s\n", #fn);      \
        }                                               \
    } while (0)

static bool compile_snippet(const char *code, QudsDiagList *diags, QudsBuf *out_c) {
    QudsSource src;
    if (!quds_source_from_string(&src, "test.quds", code, strlen(code))) {
        return false;
    }
    QudsArena arena;
    quds_arena_init(&arena, 4096);
    QudsTokenList tokens;
    bool ok = quds_lex(&src, &arena, diags, &tokens);
    QudsProgram prog;
    memset(&prog, 0, sizeof(prog));
    if (ok) {
        ok = quds_parse(&tokens, &arena, diags, &prog);
    }
    if (ok) {
        ok = quds_sema_check(&prog, &arena, diags);
    }
    if (ok && out_c) {
        QudsCodegenOptions opts;
        opts.emit_line_directives = true;
        quds_codegen_c(&prog, &src, opts, out_c);
    }
    quds_token_list_free(&tokens);
    quds_arena_free(&arena);
    quds_source_free(&src);
    return ok && !quds_diag_has_errors(diags);
}

static bool has_diag_code(const QudsDiagList *diags, const char *code) {
    for (size_t i = 0; i < diags->count; i++) {
        if (strcmp(diags->items[i].code, code) == 0) {
            return true;
        }
    }
    return false;
}

static int test_arena_alignment_and_growth(void) {
    QudsArena a;
    quds_arena_init(&a, 64);
    for (int i = 0; i < 100; i++) {
        int64_t *p = QUDS_ARENA_NEW(&a, int64_t);
        ASSERT_TRUE(((uintptr_t)p % _Alignof(int64_t)) == 0);
        ASSERT_EQ_INT(*p, 0);
        *p = i * 7;
    }
    char *s = quds_arena_strdup(&a, "quds_native", 11);
    ASSERT_TRUE(strcmp(s, "quds_native") == 0);
    ASSERT_TRUE(a.total_allocated > 800);
    quds_arena_free(&a);
    return 1;
}

static int test_source_lines_and_spans(void) {
    const char *text = "first\nsecond\nthird";
    QudsSource src;
    ASSERT_TRUE(quds_source_from_string(&src, "sample.quds", text, strlen(text)));
    ASSERT_EQ_INT(src.line_count, 3);
    ASSERT_TRUE(quds_sv_eq_cstr(quds_source_line(&src, 1), "first"));
    ASSERT_TRUE(quds_sv_eq_cstr(quds_source_line(&src, 2), "second"));
    ASSERT_TRUE(quds_sv_eq_cstr(quds_source_line(&src, 3), "third"));
    QudsSpan a = quds_span_make(0, 5, 1, 1);
    QudsSpan b = quds_span_make(6, 6, 2, 1);
    QudsSpan m = quds_span_merge(a, b);
    ASSERT_EQ_INT(m.offset, 0);
    ASSERT_EQ_INT(m.length, 12);
    quds_source_free(&src);
    return 1;
}

static int test_lexer_indent_dedent_and_ranges(void) {
    const char *code =
        "# header comment\n"
        "main():\n"
        "  /* nested /* block */ comment */\n"
        "  for i in 1..5:\n"
        "    if i < 3:\n"
        "      print i\n"
        "  print 1..<10\n";
    QudsSource src;
    QudsArena arena;
    QudsDiagList diags;
    QudsTokenList toks;
    quds_source_from_string(&src, "lex.quds", code, strlen(code));
    quds_arena_init(&arena, 4096);
    quds_diag_init(&diags);

    ASSERT_TRUE(quds_lex(&src, &arena, &diags, &toks));
    int indents = 0, dedents = 0, dotdots = 0, dotdotlts = 0;
    for (size_t i = 0; i < toks.count; i++) {
        if (toks.items[i].kind == TOK_INDENT) indents++;
        if (toks.items[i].kind == TOK_DEDENT) dedents++;
        if (toks.items[i].kind == TOK_DOT_DOT) dotdots++;
        if (toks.items[i].kind == TOK_DOT_DOT_LT) dotdotlts++;
    }
    ASSERT_EQ_INT(indents, 3);
    ASSERT_EQ_INT(dedents, 3);
    ASSERT_EQ_INT(dotdots, 1);
    ASSERT_EQ_INT(dotdotlts, 1);

    quds_token_list_free(&toks);
    quds_diag_free(&diags);
    quds_arena_free(&arena);
    quds_source_free(&src);
    return 1;
}

static int test_lexer_numbers_and_utf8_strings(void) {
    const char *code = "main():\n  a = 1_000_000\n  b = 0xFF\n  c = 0b1010\n  d = 3.14\n  s = \"القدس\\n\"\n";
    QudsSource src;
    QudsArena arena;
    QudsDiagList diags;
    QudsTokenList toks;
    quds_source_from_string(&src, "num.quds", code, strlen(code));
    quds_arena_init(&arena, 4096);
    quds_diag_init(&diags);

    ASSERT_TRUE(quds_lex(&src, &arena, &diags, &toks));
    int ints = 0, floats = 0, strs = 0;
    int64_t int_vals[4] = {0};
    for (size_t i = 0; i < toks.count; i++) {
        if (toks.items[i].kind == TOK_INT_LIT) int_vals[ints++] = toks.items[i].int_val;
        if (toks.items[i].kind == TOK_FLOAT_LIT) floats++;
        if (toks.items[i].kind == TOK_STRING_LIT) {
            strs++;
            ASSERT_EQ_INT(toks.items[i].str_len, 11); /* "القدس" (10 UTF-8 bytes) + '\n' */
        }
    }
    ASSERT_EQ_INT(ints, 3);
    ASSERT_EQ_INT(int_vals[0], 1000000);
    ASSERT_EQ_INT(int_vals[1], 255);
    ASSERT_EQ_INT(int_vals[2], 10);
    ASSERT_EQ_INT(floats, 1);
    ASSERT_EQ_INT(strs, 1);

    quds_token_list_free(&toks);
    quds_diag_free(&diags);
    quds_arena_free(&arena);
    quds_source_free(&src);
    return 1;
}

static int test_lexer_errors(void) {
    /* Inconsistent dedent */
    {
        const char *code = "main():\n    x = 1\n  y = 2\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E002"));
        quds_diag_free(&diags);
    }
    /* Tab in indentation */
    {
        const char *code = "main():\n\tx = 1\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E001"));
        quds_diag_free(&diags);
    }
    /* Unterminated string */
    {
        const char *code = "main():\n  s = \"oops\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E005"));
        quds_diag_free(&diags);
    }
    return 1;
}

static int test_sema_quds090_scope_and_shadow(void) {
    /* Reassigning outer immutable binding fails with E223 */
    {
        const char *code = "main():\n  x = 1\n  if true:\n    x = 2\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E223"));
        quds_diag_free(&diags);
    }
    /* Shadowing outer binding without `shadow` fails with E225 */
    {
        const char *code = "main():\n  var x = 1\n  if true:\n    var x = 2\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E225"));
        quds_diag_free(&diags);
    }
    /* Explicit `shadow` succeeds */
    {
        const char *code = "main():\n  var x = 1\n  if true:\n    shadow x = 2\n    print x\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(compile_snippet(code, &diags, NULL));
        quds_diag_free(&diags);
    }
    /* Outer mutable assignment succeeds */
    {
        const char *code = "main():\n  var x = 1\n  if true:\n    x = 2\n  print x\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(compile_snippet(code, &diags, NULL));
        quds_diag_free(&diags);
    }
    return 1;
}

static int test_sema_quds032_and_strict_types(void) {
    /* Missing return in multiline function (QUDS-032) */
    {
        const char *code = "foo(x: int) -> int:\n  if x > 0:\n    return 1\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E236"));
        quds_diag_free(&diags);
    }
    /* Mixing int and double without `to` fails */
    {
        const char *code = "main():\n  a: int = 1\n  b: double = 2.0\n  c = a + b\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E206"));
        quds_diag_free(&diags);
    }
    /* Explicit conversion with `to double` succeeds */
    {
        const char *code = "main():\n  a: int = 1\n  b: double = 2.0\n  c = (a to double) + b\n  print c\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(compile_snippet(code, &diags, NULL));
        quds_diag_free(&diags);
    }
    /* Constant step 0 fails with E231 */
    {
        const char *code = "main():\n  for i in 1..5 step 0:\n    print i\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E231"));
        quds_diag_free(&diags);
    }
    /* Immutable passed to `mut` param fails with E215 */
    {
        const char *code = "inc(mut x: int):\n  x += 1\nmain():\n  a = 5\n  inc(a)\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E215"));
        quds_diag_free(&diags);
    }
    return 1;
}

static int test_codegen_c11_golden_patterns(void) {
    const char *code =
        "value class Point:\n"
        "  x: i32\n"
        "  y: i32 = 0\n"
        "\n"
        "bump(mut p: Point):\n"
        "  p.x += 1\n"
        "\n"
        "main():\n"
        "  var p = Point(x: 10)\n"
        "  bump(p)\n"
        "  print p\n";
    QudsDiagList diags;
    QudsBuf c_out;
    quds_diag_init(&diags);
    quds_buf_init(&c_out);

    ASSERT_TRUE(compile_snippet(code, &diags, &c_out));
    ASSERT_TRUE(strstr(c_out.data, "typedef struct quds_t_Point") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "int32_t qf_x;") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "quds_t_Point * quds_v_p_") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "#line ") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "\"test.quds\"") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "int main(void)") != NULL);

    quds_buf_free(&c_out);
    quds_diag_free(&diags);
    return 1;
}

int main(void) {
    RUN_TEST(test_arena_alignment_and_growth);
    RUN_TEST(test_source_lines_and_spans);
    RUN_TEST(test_lexer_indent_dedent_and_ranges);
    RUN_TEST(test_lexer_numbers_and_utf8_strings);
    RUN_TEST(test_lexer_errors);
    RUN_TEST(test_sema_quds090_scope_and_shadow);
    RUN_TEST(test_sema_quds032_and_strict_types);
    RUN_TEST(test_codegen_c11_golden_patterns);

    printf("Unit tests: %d/%d passed.\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
