#include "arena.h"
#include "ast.h"
#include "codegen_c.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"
#include "quds_rt.h"
#include "sema.h"
#include "source.h"
#include "tools.h"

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
    if (ok) ok = quds_parse(&tokens, &arena, diags, &prog);
    if (ok) ok = quds_sema_check(&prog, &arena, diags);
    if (ok && out_c) {
        QudsCodegenOptions opts;
        memset(&opts, 0, sizeof(opts));
        opts.emit_line_directives = true;
        opts.leak_check = true;
        quds_codegen_c(&prog, &src, opts, out_c);
    }
    quds_token_list_free(&tokens);
    quds_arena_free(&arena);
    quds_source_free(&src);
    return ok && !quds_diag_has_errors(diags);
}

static bool has_diag_code(const QudsDiagList *diags, const char *code) {
    for (size_t i = 0; i < diags->count; i++) {
        if (strcmp(diags->items[i].code, code) == 0) return true;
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
            ASSERT_EQ_INT(toks.items[i].str_len, 11);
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
    {
        const char *code = "main():\n    x = 1\n  y = 2\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E002"));
        quds_diag_free(&diags);
    }
    {
        const char *code = "main():\n\tx = 1\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E001"));
        quds_diag_free(&diags);
    }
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
    {
        const char *code = "main():\n  x = 1\n  if true:\n    x = 2\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E223"));
        quds_diag_free(&diags);
    }
    {
        const char *code = "main():\n  var x = 1\n  if true:\n    var x = 2\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E225"));
        quds_diag_free(&diags);
    }
    {
        const char *code = "main():\n  var x = 1\n  if true:\n    shadow x = 2\n    print x\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(compile_snippet(code, &diags, NULL));
        quds_diag_free(&diags);
    }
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
    {
        const char *code = "foo(x: int) -> int:\n  if x > 0:\n    return 1\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E236"));
        quds_diag_free(&diags);
    }
    {
        const char *code = "main():\n  a: int = 1\n  b: double = 2.0\n  c = a + b\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E206"));
        quds_diag_free(&diags);
    }
    {
        const char *code = "main():\n  a: int = 1\n  b: double = 2.0\n  c = (a to double) + b\n  print c\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(compile_snippet(code, &diags, NULL));
        quds_diag_free(&diags);
    }
    {
        const char *code = "main():\n  for i in 1..5 step 0:\n    print i\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E231"));
        quds_diag_free(&diags);
    }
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
    ASSERT_TRUE(strstr(c_out.data, "int main(int argc, char **argv)") != NULL);

    quds_buf_free(&c_out);
    quds_diag_free(&diags);
    return 1;
}

static int test_phase2_runtime_sso_arabic_perceus_and_arena(void) {
    QudsMemStats before = quds_rt_mem_stats();

    /* 1. Short Arabic word "القدس" (10 UTF-8 bytes) fits inline SSO with ZERO heap allocation */
    QudsString city = quds_str_from_utf8("القدس", 10);
    ASSERT_TRUE(quds_str_is_sso(city));
    ASSERT_EQ_INT(quds_str_len(city), 10);
    ASSERT_EQ_INT(quds_str_char_count(city), 5);
    ASSERT_EQ_INT(quds_rt_mem_stats().live_allocs, before.live_allocs);

    /* 2. Arabic word with tashkeel diacritics: "قُدْس" = 5 code points, 3 visual graphemes! */
    const char *voweled = "\xD9\x82\xD9\x8F\xD8\xAF\xD9\x92\xD8\xB3";
    QudsString q = quds_str_from_utf8(voweled, (int64_t)strlen(voweled));
    ASSERT_TRUE(quds_str_is_sso(q));
    ASSERT_EQ_INT(quds_str_char_count(q), 5);
    ASSERT_EQ_INT(quds_str_grapheme_count(q), 3);

    /* 3. Heap string + Perceus in-place reuse when rc == 1 */
    QudsString s = quds_str_from_utf8("01234567890123456789012345", 26);
    ASSERT_TRUE(!quds_str_is_sso(s));
    uint64_t reuses_before = quds_rt_mem_stats().in_place_reuses;
    s = quds_str_concat_owned(s, quds_str_lit("_append", 7));
    s = quds_str_concat_owned(s, quds_str_lit("_again", 6));
    ASSERT_TRUE(quds_rt_mem_stats().in_place_reuses >= reuses_before + 2);
    ASSERT_EQ_INT(quds_str_len(s), 39);
    quds_str_release(s);

    /* 4. Linear Arena bulk allocate & destroy with zero leaks */
    QudsRtArena arena = quds_rt_arena_new(256);
    void *p1 = quds_rt_arena_alloc(&arena, 64, 8);
    void *p2 = quds_rt_arena_alloc(&arena, 128, 8);
    ASSERT_TRUE(p1 != NULL && p2 != NULL);
    ASSERT_EQ_INT(arena.total_bytes, 192);
    quds_rt_arena_destroy(&arena);

    ASSERT_EQ_INT(quds_rt_mem_stats().live_allocs, before.live_allocs);
    return 1;
}

static int test_phase2_ownership_move_noalloc_and_try_errors(void) {
    /* E250: use of moved value after passing to `take` param */
    {
        const char *code =
            "consume(take s: String):\n"
            "  print s\n"
            "main():\n"
            "  msg = \"hello world, longer than 22 bytes for heap test\"\n"
            "  consume(msg)\n"
            "  print msg\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E250"));
        quds_diag_free(&diags);
    }
    /* E251: allocation inside @noalloc function */
    {
        const char *code =
            "@noalloc\n"
            "bad() -> int:\n"
            "  xs = [1, 2, 3]\n"
            "  return xs.length\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E251"));
        quds_diag_free(&diags);
    }
    /* E252: `?` propagation in a function not returning Result */
    {
        const char *code =
            "parse() -> Result<int, String>:\n"
            "  return Ok(1)\n"
            "main():\n"
            "  x = parse()?\n"
            "  print x\n";
        QudsDiagList diags;
        quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E252"));
        quds_diag_free(&diags);
    }
    /* Monomorphized generic value class + generic function codegen */
    {
        const char *code =
            "value class Pair<A, B>:\n"
            "  first: A\n"
            "  second: B\n"
            "id<T>(x: T) -> T:\n"
            "  return x\n"
            "main():\n"
            "  p = Pair<int, String>(1, \"ok\")\n"
            "  print id(p.first)\n"
            "  print id(p.second)\n";
        QudsDiagList diags;
        QudsBuf c_out;
        quds_diag_init(&diags);
        quds_buf_init(&c_out);
        ASSERT_TRUE(compile_snippet(code, &diags, &c_out));
        ASSERT_TRUE(strstr(c_out.data, "quds_t_Pair__i64__str") != NULL);
        ASSERT_TRUE(strstr(c_out.data, "quds_fn_id__i64") != NULL);
        ASSERT_TRUE(strstr(c_out.data, "quds_fn_id__str") != NULL);
        quds_buf_free(&c_out);
        quds_diag_free(&diags);
    }
    return 1;
}

typedef struct TestOrcNode {
    QudsRcHeader hdr;
    int64_t id;
    struct TestOrcNode *next;
} TestOrcNode;

static void test_orc_node_trace(QudsRcHeader *obj, QudsRcVisitFn visit, void *ctx) {
    TestOrcNode *n = (TestOrcNode *)obj;
    if (n->next) visit(&n->next->hdr, ctx);
}

static void test_orc_node_destroy(QudsRcHeader *obj) {
    TestOrcNode *n = (TestOrcNode *)obj;
    if (n->next) {
        TestOrcNode *nx = n->next;
        n->next = NULL;
        quds_rc_release(&nx->hdr);
    }
}

static const QudsTypeInfo TEST_ORC_NODE_TI = {
    "TestOrcNode", sizeof(TestOrcNode), true, test_orc_node_trace, test_orc_node_destroy
};

static int test_phase3_rc_weak_and_orc_cycle_collector(void) {
    QudsMemStats before = quds_rt_mem_stats();

    /* 1. Weak reference upgrade succeeds while strong ref is alive, fails after strong drop */
    TestOrcNode *solo = (TestOrcNode *)quds_rc_alloc(&TEST_ORC_NODE_TI);
    solo->id = 42;
    solo->next = NULL;
    QudsWeakRef w = quds_weak_create(&solo->hdr);
    TestOrcNode *up1 = (TestOrcNode *)quds_weak_upgrade(w);
    ASSERT_TRUE(up1 == solo);
    quds_rc_release(&up1->hdr);
    quds_rc_release(&solo->hdr);
    TestOrcNode *up2 = (TestOrcNode *)quds_weak_upgrade(w);
    ASSERT_TRUE(up2 == NULL);
    quds_weak_release(w);

    /* 2. Two-node strong cycle is deterministically reclaimed by ORC */
    uint64_t freed_before = quds_orc_cycles_freed();
    TestOrcNode *a = (TestOrcNode *)quds_rc_alloc(&TEST_ORC_NODE_TI);
    TestOrcNode *b = (TestOrcNode *)quds_rc_alloc(&TEST_ORC_NODE_TI);
    a->id = 1;
    b->id = 2;
    a->next = b;
    quds_rc_retain(&b->hdr);
    b->next = a;
    quds_rc_retain(&a->hdr);
    /* Drop external references; both a and b still hold rc == 1 on each other */
    quds_rc_release(&a->hdr);
    quds_rc_release(&b->hdr);
    quds_orc_collect();
    ASSERT_TRUE(quds_orc_cycles_freed() >= freed_before + 2);
    ASSERT_EQ_INT(quds_rt_mem_stats().live_allocs, before.live_allocs);
    return 1;
}

static int test_phase3_sema_acyclicity_match_unsafe_and_interfaces(void) {
    /* 1. Static acyclicity: AcyclicBox is acyclic, CycleNode is cyclic */
    {
        const char *code =
            "class AcyclicBox:\n"
            "  val: int\n"
            "class CycleNode:\n"
            "  var next: CycleNode?\n"
            "main():\n"
            "  a = AcyclicBox(1)\n"
            "  c = CycleNode(missing)\n"
            "  print a.val\n";
        QudsSource src;
        ASSERT_TRUE(quds_source_from_string(&src, "test.quds", code, strlen(code)));
        QudsArena arena; quds_arena_init(&arena, 16384);
        QudsDiagList diags; quds_diag_init(&diags);
        QudsTokenList toks;
        ASSERT_TRUE(quds_lex(&src, &arena, &diags, &toks));
        QudsProgram prog; memset(&prog, 0, sizeof(prog));
        ASSERT_TRUE(quds_parse(&toks, &arena, &diags, &prog));
        ASSERT_TRUE(quds_sema_check(&prog, &arena, &diags));
        ASSERT_EQ_INT(prog.class_count, 2);
        ASSERT_TRUE(!prog.classes[0]->is_cyclic);
        ASSERT_TRUE(prog.classes[1]->is_cyclic);
        quds_token_list_free(&toks);
        quds_diag_free(&diags);
        quds_arena_free(&arena);
        quds_source_free(&src);
    }
    /* 2. E260: non-exhaustive match on sealed type */
    {
        const char *code =
            "sealed Color:\n"
            "  Red\n"
            "  Blue\n"
            "main():\n"
            "  c = Red\n"
            "  x = match c:\n"
            "    Red => 1\n"
            "  print x\n";
        QudsDiagList diags; quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E260"));
        quds_diag_free(&diags);
    }
    /* 3. E261: extern "C" call outside unsafe: */
    {
        const char *code =
            "extern \"C\" header \"<math.h>\":\n"
            "  sqrt(x: double) -> double\n"
            "main():\n"
            "  print sqrt(9.0)\n";
        QudsDiagList diags; quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E261"));
        quds_diag_free(&diags);
    }
    /* 4. E262: class missing interface method */
    {
        const char *code =
            "interface Named:\n"
            "  label() -> String\n"
            "class Bad implements Named:\n"
            "  id: int\n"
            "main():\n"
            "  b = Bad(1)\n"
            "  print b.id\n";
        QudsDiagList diags; quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E262"));
        quds_diag_free(&diags);
    }
    return 1;
}

typedef struct TestWorkerCtx {
    QudsMutex mtx;
    QudsChannel ch;
    int64_t val;
} TestWorkerCtx;

static int64_t test_mtx_worker(void *env) {
    TestWorkerCtx *ctx = (TestWorkerCtx *)env;
    for (int i = 0; i < 100; i++) {
        quds_mutex_add(ctx->mtx, 1);
    }
    return 1;
}

static void test_mtx_worker_drop(void *env) {
    TestWorkerCtx *ctx = (TestWorkerCtx *)env;
    quds_mutex_release(ctx->mtx);
    quds_rt_free(ctx, sizeof(TestWorkerCtx));
}

static int64_t test_chan_producer(void *env) {
    TestWorkerCtx *ctx = (TestWorkerCtx *)env;
    for (int64_t i = 1; i <= 5; i++) {
        quds_chan_send(ctx->ch, i * 10);
    }
    quds_chan_close(ctx->ch);
    return 5;
}

static void test_chan_producer_drop(void *env) {
    TestWorkerCtx *ctx = (TestWorkerCtx *)env;
    quds_chan_release(ctx->ch);
    quds_rt_free(ctx, sizeof(TestWorkerCtx));
}

static int test_phase4_runtime_concurrency_and_async(void) {
    QudsMemStats before = quds_rt_mem_stats();

    /* 1. Cooperative async yield suspends with QUDS_POLL_PENDING before READY */
    uint64_t polls_before = quds_async_polls_total();
    int64_t res = 0;
    quds_block_on(quds_async_yield_new(), &res);
    ASSERT_EQ_INT(res, 1);
    ASSERT_TRUE(quds_async_polls_total() >= polls_before + 2);

    /* 2. Structured TaskGroup + Mutex across 4 OS threads (4 * 100 == 400) */
    QudsMutex mtx = quds_mutex_new(0);
    QudsTaskGroup grp = quds_task_group_new();
    for (int i = 0; i < 4; i++) {
        TestWorkerCtx *ctx = (TestWorkerCtx *)quds_rt_alloc(sizeof(TestWorkerCtx));
        memset(ctx, 0, sizeof(*ctx));
        ctx->mtx = quds_mutex_retain(mtx);
        quds_task_group_spawn(&grp, test_mtx_worker, ctx, test_mtx_worker_drop);
    }
    quds_task_group_wait_all(&grp);
    ASSERT_EQ_INT(quds_mutex_get(mtx), 400);
    quds_mutex_release(mtx);

    /* 3. Bounded Channel(2) producer/consumer across OS threads */
    QudsChannel ch = quds_chan_new(2);
    TestWorkerCtx *pctx = (TestWorkerCtx *)quds_rt_alloc(sizeof(TestWorkerCtx));
    memset(pctx, 0, sizeof(*pctx));
    pctx->ch = quds_chan_retain(ch);
    QudsTask prod = quds_task_spawn(test_chan_producer, pctx, test_chan_producer_drop);
    int64_t sum = 0, v = 0;
    while (quds_chan_recv(ch, &v)) sum += v;
    ASSERT_EQ_INT(quds_task_join(prod), 5);
    ASSERT_EQ_INT(sum, 150);
    quds_task_release(prod);
    quds_chan_release(ch);

    ASSERT_EQ_INT(quds_rt_mem_stats().live_allocs, before.live_allocs);
    return 1;
}

static int test_phase4_sema_async_and_spawn_errors(void) {
    /* 1. Async function lowers to C11 state machine struct + switch(sm->base.state) */
    {
        const char *code =
            "async async_step(x: int) -> int:\n"
            "  y = await async_yield()\n"
            "  return x + y\n"
            "main():\n"
            "  print await async_step(41)\n";
        QudsDiagList diags; quds_diag_init(&diags);
        QudsBuf c_out; quds_buf_init(&c_out);
        ASSERT_TRUE(compile_snippet(code, &diags, &c_out));
        ASSERT_TRUE(strstr(c_out.data, "typedef struct quds_sm_async_step") != NULL);
        ASSERT_TRUE(strstr(c_out.data, "switch (sm->base.state)") != NULL);
        ASSERT_TRUE(strstr(c_out.data, "quds_block_on(") != NULL);
        quds_buf_free(&c_out);
        quds_diag_free(&diags);
    }
    /* 2. E273: await on non-Future */
    {
        const char *code = "main():\n  x = await 42\n  print x\n";
        QudsDiagList diags; quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E273"));
        quds_diag_free(&diags);
    }
    /* 3. E272: spawn on wrong closure signature */
    {
        const char *code = "main():\n  t = spawn ((x: int) -> int => x)\n  print t.join()\n";
        QudsDiagList diags; quds_diag_init(&diags);
        ASSERT_TRUE(!compile_snippet(code, &diags, NULL));
        ASSERT_TRUE(has_diag_code(&diags, "E272"));
        quds_diag_free(&diags);
    }
    return 1;
}

static int test_manifest_toml_parser(void) {
    const char *path = "/tmp/quds_test_manifest.toml";
    const char *toml =
        "# Sample Quds project manifest\n"
        "[package]\n"
        "name = \"demo_app\"\n"
        "version = \"0.2.5\"\n"
        "entry = \"src/main.quds\"\n"
        "\n"
        "[build]\n"
        "cc = \"clang\"\n"
        "opt = \"release\" # inline comment\n"
        "cycle_check = false\n"
        "freestanding = true\n"
        "linker_script = \"native/linker.ld\"\n"
        "links = [\"m\", \"sqlite3\"]\n"
        "include_dirs = [\"native\", \"vendor/inc\"]\n"
        "c_sources = [\"native/helper.c\", \"native/extra.c\"]\n"
        "asm_sources = [\"native/boot.S\"]\n"
        "cflags = [\"-fno-stack-protector\"]\n"
        "ldflags = [\"-no-pie\"]\n"
        "\n"
        "[dependencies]\n"
        "mylib = { path = \"../mylib\" }\n"
        "utils = \"../utils\"\n";

    FILE *fp = fopen(path, "wb");
    ASSERT_TRUE(fp != NULL);
    fwrite(toml, 1, strlen(toml), fp);
    fclose(fp);

    QudsManifest m;
    ASSERT_TRUE(quds_manifest_load(path, &m));
    remove(path);

    ASSERT_TRUE(strcmp(m.name, "demo_app") == 0);
    ASSERT_TRUE(strcmp(m.version, "0.2.5") == 0);
    ASSERT_TRUE(strcmp(m.entry, "src/main.quds") == 0);
    ASSERT_TRUE(strcmp(m.cc, "clang") == 0);
    ASSERT_TRUE(strcmp(m.opt, "release") == 0);
    ASSERT_TRUE(m.has_cycle_check);
    ASSERT_TRUE(!m.cycle_check);
    ASSERT_TRUE(m.has_freestanding);
    ASSERT_TRUE(m.freestanding);
    ASSERT_TRUE(strcmp(m.linker_script, "native/linker.ld") == 0);

    ASSERT_EQ_INT(m.link_count, 2);
    ASSERT_TRUE(strcmp(m.links[0], "m") == 0);
    ASSERT_TRUE(strcmp(m.links[1], "sqlite3") == 0);

    ASSERT_EQ_INT(m.include_dir_count, 2);
    ASSERT_TRUE(strcmp(m.include_dirs[0], "native") == 0);
    ASSERT_TRUE(strcmp(m.include_dirs[1], "vendor/inc") == 0);

    ASSERT_EQ_INT(m.c_source_count, 2);
    ASSERT_TRUE(strcmp(m.c_sources[0], "native/helper.c") == 0);
    ASSERT_TRUE(strcmp(m.c_sources[1], "native/extra.c") == 0);

    ASSERT_EQ_INT(m.asm_source_count, 1);
    ASSERT_TRUE(strcmp(m.asm_sources[0], "native/boot.S") == 0);
    ASSERT_EQ_INT(m.cflag_count, 1);
    ASSERT_TRUE(strcmp(m.cflags[0], "-fno-stack-protector") == 0);
    ASSERT_EQ_INT(m.ldflag_count, 1);
    ASSERT_TRUE(strcmp(m.ldflags[0], "-no-pie") == 0);

    ASSERT_EQ_INT(m.dep_count, 2);
    ASSERT_TRUE(strcmp(m.deps[0].name, "mylib") == 0);
    ASSERT_TRUE(strcmp(m.deps[0].path, "../mylib") == 0);
    ASSERT_TRUE(strcmp(m.deps[1].name, "utils") == 0);
    ASSERT_TRUE(strcmp(m.deps[1].path, "../utils") == 0);
    return 1;
}

static int test_phase5_systems_and_freestanding_codegen(void) {
    const char *code =
        "@packed\n"
        "value class IdtGate:\n"
        "  off_lo: u16\n"
        "  sel: u16\n"
        "  attr: u8\n"
        "\n"
        "@align(4096)\n"
        "value class Page:\n"
        "  paddr: u64\n"
        "\n"
        "@noalloc\n"
        "@export(\"kmain\")\n"
        "kmain() -> u64:\n"
        "  unsafe:\n"
        "    vga = (0xB8000 to u64) to Ptr<u16>\n"
        "    vga.volatile_write(0x0F41 to u16)\n"
        "  return (size_of<IdtGate>() to u64) + (align_of<Page>() to u64)\n";

    QudsSource src;
    quds_source_from_string(&src, "kernel.quds", code, strlen(code));
    QudsArena arena;
    quds_arena_init(&arena, 32768);
    QudsDiagList diags;
    quds_diag_init(&diags);
    QudsTokenList toks;
    ASSERT_TRUE(quds_lex(&src, &arena, &diags, &toks));
    QudsProgram prog;
    memset(&prog, 0, sizeof(prog));
    ASSERT_TRUE(quds_parse(&toks, &arena, &diags, &prog));
    ASSERT_TRUE(quds_sema_check(&prog, &arena, &diags));
    ASSERT_TRUE(!quds_diag_has_errors(&diags));

    QudsBuf c_out;
    quds_buf_init(&c_out);
    QudsCodegenOptions cg;
    memset(&cg, 0, sizeof(cg));
    cg.freestanding = true;
    quds_codegen_c(&prog, &src, cg, &c_out);

    ASSERT_TRUE(strstr(c_out.data, "#define QUDS_FREESTANDING 1") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "__attribute__((packed))") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "__attribute__((aligned(4096)))") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "uint64_t kmain(void)") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "volatile uint16_t *") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "int main(") == NULL);

    quds_buf_free(&c_out);
    quds_token_list_free(&toks);
    quds_diag_free(&diags);
    quds_arena_free(&arena);
    quds_source_free(&src);

    /* Reject raw pointer dereference outside unsafe: */
    {
        const char *bad =
            "main():\n"
            "  var x: u64 = 1 to u64\n"
            "  p = addr_of(x)\n"
            "  print p.read()\n";
        QudsDiagList d2;
        quds_diag_init(&d2);
        ASSERT_TRUE(!compile_snippet(bad, &d2, NULL));
        ASSERT_TRUE(has_diag_code(&d2, "E261"));
        quds_diag_free(&d2);
    }
    return 1;
}

static int test_tree_shaking_eliminates_dead_functions(void) {
    const char *code =
        "unused_dead_helper(x: int) -> int:\n"
        "  return x * 999\n"
        "\n"
        "live_helper(x: int) -> int:\n"
        "  return x + 1\n"
        "\n"
        "@export(\"kept_abi\")\n"
        "kept_export(x: int) -> int:\n"
        "  return live_helper(x)\n"
        "\n"
        "main():\n"
        "  print live_helper(41)\n";
    QudsDiagList diags;
    QudsBuf c_out;
    quds_diag_init(&diags);
    quds_buf_init(&c_out);

    ASSERT_TRUE(compile_snippet(code, &diags, &c_out));
    ASSERT_TRUE(strstr(c_out.data, "quds_fn_live_helper") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "kept_abi(") != NULL);
    ASSERT_TRUE(strstr(c_out.data, "unused_dead_helper") == NULL);

    quds_buf_free(&c_out);
    quds_diag_free(&diags);
    return 1;
}

static int test_target_manifest_and_utf8_runtime(void) {
    /* 1. Multi-target quds.toml parsing */
    const char *toml_path = "build/test_targets.toml";
    FILE *f = fopen(toml_path, "wb");
    ASSERT_TRUE(f != NULL);
    fputs("[package]\n"
          "name = \"cross_app\"\n"
          "entry = \"src/main.quds\"\n"
          "[build]\n"
          "include_dirs = [\"native\"]\n"
          "[target.linux]\n"
          "links = [\"X11\", \"freetype\"]\n"
          "c_sources = [\"native/linux.c\"]\n"
          "[target.windows]\n"
          "cc = \"x86_64-w64-mingw32-gcc\"\n"
          "links = [\"gdi32\", \"user32\"]\n"
          "ldflags = [\"-mwindows\"]\n", f);
    fclose(f);

    QudsManifest m;
    memset(&m, 0, sizeof(m));
    ASSERT_TRUE(quds_manifest_load(toml_path, &m));
    ASSERT_EQ_INT(m.target_linux.link_count, 2);
    ASSERT_TRUE(strcmp(m.target_linux.links[0], "X11") == 0);
    ASSERT_EQ_INT(m.target_linux.c_source_count, 1);
    ASSERT_TRUE(strcmp(m.target_linux.c_sources[0], "native/linux.c") == 0);
    ASSERT_TRUE(strcmp(m.target_windows.cc, "x86_64-w64-mingw32-gcc") == 0);
    ASSERT_EQ_INT(m.target_windows.link_count, 2);
    ASSERT_TRUE(strcmp(m.target_windows.links[0], "gdi32") == 0);
    ASSERT_EQ_INT(m.target_windows.ldflag_count, 1);
    ASSERT_TRUE(strcmp(m.target_windows.ldflags[0], "-mwindows") == 0);
    remove(toml_path);

    /* 2. UTF-8 runtime helpers (zero-leak SSO/heap) */
    QudsMemStats before = quds_rt_mem_stats();
    QudsString qaf = quds_str_from_codepoint(0x0642); /* ق */
    ASSERT_TRUE(quds_str_is_sso(qaf));
    ASSERT_EQ_INT(quds_str_len(qaf), 2);
    ASSERT_EQ_INT(quds_str_codepoint_at(qaf, 0), 0x0642);
    ASSERT_EQ_INT(quds_str_codepoint_at(qaf, 1), -1);
    quds_str_release(qaf);

    QudsString ar = quds_str_lit("\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7\xd9\x8b \xd9\x82\xd8\xaf\xd8\xb3", 19);
    QudsString sub = quds_str_char_slice(ar, 7, 10);
    ASSERT_EQ_INT(quds_str_char_count(sub), 3);
    ASSERT_EQ_INT(quds_str_codepoint_at(sub, 0), 0x0642);
    quds_str_release(sub);
    ASSERT_EQ_INT(quds_rt_mem_stats().live_allocs, before.live_allocs);

    /* 3. Slice<T> indexing mutation rejected */
    {
        const char *bad =
            "f(s: Slice<u8>):\n"
            "  s[0] = 1 to u8\n"
            "main():\n"
            "  arr: [u8; 2] = [1, 2]\n"
            "  f(arr)\n";
        QudsDiagList d;
        quds_diag_init(&d);
        ASSERT_TRUE(!compile_snippet(bad, &d, NULL));
        ASSERT_TRUE(has_diag_code(&d, "E223"));
        quds_diag_free(&d);
    }
    return 1;
}

static int parse_spec_snippet(const char *text, QudsManifest *out, QudsDiagList *diags) {
    QudsSource src;
    if (!quds_source_from_string(&src, "quds.spec", text, strlen(text))) return 0;
    bool ok = quds_spec_parse_source(&src, out, diags);
    quds_source_free(&src);
    return ok ? 1 : 0;
}

static int test_quds_spec_parser_and_formatter(void) {
    const char *spec_text =
        "# Sample app manifest\n"
        "\n"
        "package:\n"
        "  name: demo_spec_app\n"
        "  version: 1.2.3-beta.1\n"
        "  entry: src/main.quds\n"
        "  lib: src/lib.quds\n"
        "  description: \"A Quds app # with hash & \\\"quotes\\\"\"\n"
        "  license: MIT\n"
        "  authors:\n"
        "    - \"Alice Dev\"\n"
        "    - \"Bob Eng\"\n"
        "  quds: 0.5.0\n"
        "\n"
        "build:\n"
        "  opt: size\n"
        "  cc: clang\n"
        "  freestanding: false\n"
        "  shared: true\n"
        "  cycle_check: false\n"
        "  linker_script: native/link.ld\n"
        "  include_dirs: native third_party/inc\n"
        "  c_sources:\n"
        "    - native/a.c\n"
        "    - native/b.c\n"
        "  asm_sources:\n"
        "    - native/boot.S\n"
        "  links: m pthread # trailing comment\n"
        "  cflags: -O2 -fno-strict-aliasing\n"
        "  ldflags: -Wl,--as-needed\n"
        "\n"
        "dependencies:\n"
        "  local_lib:\n"
        "    path: ../local_lib\n"
        "  ui_alias:\n"
        "    package: buraq_ui\n"
        "    git: https://github.com/MohammedAsaadAsaad/buraq\n"
        "    tag: v0.4.0\n"
        "    subdir: packages/buraq_ui\n"
        "  rev_dep:\n"
        "    git: file:///tmp/repo\n"
        "    rev: 3f9c2e1a\n"
        "\n"
        "target linux:\n"
        "  links: X11 GL\n"
        "  cflags:\n"
        "    - -DQUDS_LINUX\n"
        "\n"
        "target android:\n"
        "  links: log android EGL GLESv3\n"
        "  dependencies:\n"
        "    plat:\n"
        "      package: buraq_platform_android\n"
        "      path: ../buraq_platform_android\n";

    QudsManifest m;
    QudsDiagList d;
    quds_diag_init(&d);
    ASSERT_TRUE(parse_spec_snippet(spec_text, &m, &d));
    ASSERT_EQ_INT(d.error_count, 0);
    ASSERT_TRUE(strcmp(m.name, "demo_spec_app") == 0);
    ASSERT_TRUE(strcmp(m.version, "1.2.3-beta.1") == 0);
    ASSERT_TRUE(strcmp(m.entry, "src/main.quds") == 0);
    ASSERT_TRUE(strcmp(m.lib, "src/lib.quds") == 0);
    ASSERT_TRUE(strcmp(m.description, "A Quds app # with hash & \"quotes\"") == 0);
    ASSERT_TRUE(strcmp(m.license, "MIT") == 0);
    ASSERT_EQ_INT(m.author_count, 2);
    ASSERT_TRUE(strcmp(m.authors[0], "Alice Dev") == 0);
    ASSERT_TRUE(strcmp(m.opt, "size") == 0);
    ASSERT_TRUE(m.has_shared && m.shared);
    ASSERT_TRUE(m.has_cycle_check && !m.cycle_check);
    ASSERT_EQ_INT(m.include_dir_count, 2);
    ASSERT_EQ_INT(m.c_source_count, 2);
    ASSERT_EQ_INT(m.asm_source_count, 1);
    ASSERT_EQ_INT(m.link_count, 2);
    ASSERT_EQ_INT(m.cflag_count, 2);
    ASSERT_TRUE(strcmp(m.cflags[0], "-O2") == 0);
    ASSERT_EQ_INT(m.dep_count, 3);
    ASSERT_EQ_INT(m.deps[0].source_kind, DEP_SRC_PATH);
    ASSERT_EQ_INT(m.deps[1].source_kind, DEP_SRC_GIT);
    ASSERT_TRUE(strcmp(m.deps[1].package_name, "buraq_ui") == 0);
    ASSERT_TRUE(strcmp(m.deps[1].git_tag, "v0.4.0") == 0);
    ASSERT_TRUE(strcmp(m.deps[1].subdir, "packages/buraq_ui") == 0);
    ASSERT_TRUE(strcmp(m.deps[2].git_rev, "3f9c2e1a") == 0);
    ASSERT_EQ_INT(m.target_linux.link_count, 2);
    ASSERT_EQ_INT(m.target_android.dep_count, 1);
    ASSERT_TRUE(strcmp(m.target_android.deps[0].package_name, "buraq_platform_android") == 0);

    /* Canonical formatting idempotency: fmt(parse(fmt(m))) == fmt(m) */
    QudsBuf f1, f2;
    quds_buf_init(&f1);
    quds_buf_init(&f2);
    quds_spec_format_buf(&m, "# Sample app manifest", &f1);

    QudsManifest m2;
    QudsDiagList d2;
    quds_diag_init(&d2);
    ASSERT_TRUE(parse_spec_snippet(f1.data, &m2, &d2));
    ASSERT_EQ_INT(d2.error_count, 0);
    quds_spec_format_buf(&m2, "# Sample app manifest", &f2);
    ASSERT_TRUE(strcmp(f1.data, f2.data) == 0);

    quds_buf_free(&f1);
    quds_buf_free(&f2);
    quds_diag_free(&d2);
    quds_diag_free(&d);
    return 1;
}

static int test_quds_spec_error_diagnostics(void) {
    struct Case {
        const char *code;
        const char *text;
    };
    const struct Case cases[] = {
        { "E301", "\xEF\xBB\xBFpackage:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\n" },
        { "E301", "package:\n\tname: a\n  version: 0.1.0\n  entry: src/main.quds\n" },
        { "E301", "package:\n   name: a\n  version: 0.1.0\n  entry: src/main.quds\n" },
        { "E302", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\nbuild:\ndependencies:\n  x:\n    path: ../x\n" },
        { "E303", "package:\n  name: a\n    sub: x\n  version: 0.1.0\n  entry: src/main.quds\n" },
        { "E304", "package:\n  name:\n    - bad\n  version: 0.1.0\n  entry: src/main.quds\n" },
        { "E305", "package:\n  name: a\n  name: b\n  version: 0.1.0\n  entry: src/main.quds\n" },
        { "E306", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\nbuild:\n  link: m\n" },
        { "E307", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\n  description: \"unterminated\n" },
        { "E308", "package:\n  name: a\n  version: 0.1.0\n" },
        { "E310", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\nbuild:\n  shared: yes\n" },
        { "E310", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\nbuild:\n  opt: turbo\n" },
        { "E310", "package:\n  name: BadName\n  version: 0.1.0\n  entry: src/main.quds\n" },
        { "E311", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\ntarget solaris:\n  links: m\n" },
        { "E312", "package:\n  name: a\n  version: 0.1.0\n  entry: /etc/passwd\n" },
        { "E312", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\nbuild:\n  c_sources: ../escape.c\n" },
        { "E314", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\ndependencies:\n  d:\n    path: ../d\n    git: https://example.com/d\n" },
        { "E315", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\ndependencies:\n  d:\n    path: ../d\n    tag: v1.0.0\n" },
        { "E316", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\ndependencies:\n  d:\n    version: 1.0.0\n" },
        { "E318", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\ndependencies:\n  d:\n    path: ../d\ntarget linux:\n  dependencies:\n    d:\n      path: ../d2\n" },
        { "E320", "package:\n  name: a\n  version: 0.1.0\n  entry: src/main.quds\n  quds: 99.0.0\n" }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        QudsManifest m;
        QudsDiagList d;
        quds_diag_init(&d);
        ASSERT_TRUE(!parse_spec_snippet(cases[i].text, &m, &d));
        ASSERT_TRUE(has_diag_code(&d, cases[i].code));
        if (strcmp(cases[i].code, "E306") == 0) {
            bool has_suggest = false;
            for (size_t k = 0; k < d.count; k++) {
                if (d.items[k].message && strstr(d.items[k].message, "links") != NULL) {
                    has_suggest = true;
                }
            }
            ASSERT_TRUE(has_suggest);
        }
        quds_diag_free(&d);
    }
    return 1;
}

static int test_sha256_and_lockfile_roundtrip(void) {
    char hex[65];
    ASSERT_TRUE(quds_sha256_bytes("", 0, hex));
    ASSERT_TRUE(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    ASSERT_TRUE(quds_sha256_bytes("abc", 3, hex));
    ASSERT_TRUE(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    QudsLockFile w;
    memset(&w, 0, sizeof(w));
    w.lock_version = 1;
    w.entry_count = 2;
    snprintf(w.entries[0].name, sizeof(w.entries[0].name), "zeta_pkg");
    snprintf(w.entries[0].version, sizeof(w.entries[0].version), "0.4.0");
    snprintf(w.entries[0].source, sizeof(w.entries[0].source), "git+https://example.com/repo?tag=v0.4.0#sub");
    snprintf(w.entries[0].commit, sizeof(w.entries[0].commit), "0123456789abcdef0123456789abcdef01234567");
    snprintf(w.entries[0].checksum, sizeof(w.entries[0].checksum), "sha256:%s", hex);
    snprintf(w.entries[0].deps[0], sizeof(w.entries[0].deps[0]), "alpha_pkg");
    w.entries[0].dep_count = 1;

    snprintf(w.entries[1].name, sizeof(w.entries[1].name), "alpha_pkg");
    snprintf(w.entries[1].version, sizeof(w.entries[1].version), "0.2.0");
    snprintf(w.entries[1].source, sizeof(w.entries[1].source), "path+../alpha_pkg");

    const char *lp = "build/test_roundtrip.lock";
    ASSERT_TRUE(quds_lock_write(lp, &w));

    QudsLockFile r;
    ASSERT_TRUE(quds_lock_load(lp, &r));
    ASSERT_EQ_INT(r.lock_version, 1);
    ASSERT_EQ_INT(r.entry_count, 2);
    /* Entries must be written sorted alphabetically */
    ASSERT_TRUE(strcmp(r.entries[0].name, "alpha_pkg") == 0);
    ASSERT_TRUE(strcmp(r.entries[1].name, "zeta_pkg") == 0);
    ASSERT_TRUE(strcmp(r.entries[1].commit, "0123456789abcdef0123456789abcdef01234567") == 0);
    ASSERT_EQ_INT(r.entries[1].dep_count, 1);
    ASSERT_TRUE(strcmp(r.entries[1].deps[0], "alpha_pkg") == 0);
    remove(lp);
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
    RUN_TEST(test_phase2_runtime_sso_arabic_perceus_and_arena);
    RUN_TEST(test_phase2_ownership_move_noalloc_and_try_errors);
    RUN_TEST(test_phase3_rc_weak_and_orc_cycle_collector);
    RUN_TEST(test_phase3_sema_acyclicity_match_unsafe_and_interfaces);
    RUN_TEST(test_phase4_runtime_concurrency_and_async);
    RUN_TEST(test_phase4_sema_async_and_spawn_errors);
    RUN_TEST(test_manifest_toml_parser);
    RUN_TEST(test_phase5_systems_and_freestanding_codegen);
    RUN_TEST(test_tree_shaking_eliminates_dead_functions);
    RUN_TEST(test_target_manifest_and_utf8_runtime);
    RUN_TEST(test_quds_spec_parser_and_formatter);
    RUN_TEST(test_quds_spec_error_diagnostics);
    RUN_TEST(test_sha256_and_lockfile_roundtrip);

    printf("Unit tests: %d/%d passed.\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
