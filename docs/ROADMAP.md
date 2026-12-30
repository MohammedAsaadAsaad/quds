# Native Quds — Phased Implementation Roadmap

Every phase ships with **automated unit tests, conformance `.quds` tests, negative diagnostic tests, and AddressSanitizer/UBSan verification** before advancing.

---

## Phase 0 — Formal Specifications *(Completed)*
- [x] `docs/ARCHITECTURE.md` — Compiler pipeline, arena design, C11 UB rules, debugging & profiling.
- [x] `docs/MEMORY_MODEL.md` — Progressive-disclosure ownership, elided RC, Perceus reuse, cycles, concurrency.
- [x] `docs/NATIVE_SPEC_DELTA.md` — Exact delta from Quds 1.2 to Native Quds.
- [x] `docs/ROADMAP.md` — Phased milestones and exit gates.

## Phase 1 — Pure C11 Vertical Slice (`qudsc` v0.1) *(Completed)*
- [x] **Core Infrastructure:** `QudsArena`, `QudsSource`, `QudsDiag` (multi-error reporting in `.quds` line/column coordinates).
- [x] **Lexer:** Full indentation stack (`INDENT`/`DEDENT`/`NEWLINE`), blank/comment handling (`#`, nested `/* */`), keywords, operators (`..`, `..<`, `->`, `~/`, `|>`, `==`, `!=`, `<=`, `>=`, `+=`, `-=`, `*=`, `/=`, `%=`), integer/float/UTF-8 string literals, exact source spans.
- [x] **AST & Parser:** Top-level functions (block & expression bodies), `value class` declarations with typed fields/defaults/methods, `const` bindings, local immutable/mutable bindings (`x = ...`, `var x = ...`, `shadow`), `mut` parameters, assignment & compound assignment, `if`/`else if`/`else` (statements & expressions), `while`, `for i in a..b` / `a..<b` (with optional `step`), `repeat`, `break`/`continue`, `return`, `print`, `panic`, function/constructor calls (parenthesized, named & juxtaposition), `|>` pipelines, field access, explicit `to Type` conversions, unary/binary expressions.
- [x] **Semantic Analyzer:** Lexical scoping (QUDS-090 + `shadow`), static type checking for `int`/`double`/`bool`/`String`/sized numerics/`value class`/`void`, immutable reassignment rejection, `mut` mutability checks, explicit `return` enforcement in multiline functions (QUDS-032), `const` & `step 0` validation.
- [x] **C11 Code Generator & Runtime:** Warning-free portable C11 emission with `#line` directives, tiny `runtime/quds_rt.h`/`.c`, pluggable C compiler driver (`clang`/`gcc`/`cc`), CLI commands (`quds build`, `quds run`, `quds emit-c`, `quds check`).
- [x] **Verification Gate:** 8/8 C11 unit tests (normal + ASan/UBSan), 26/26 E2E conformance/negative/GDB/benchmark tests on both `gcc` and `clang`, plus CMake/CTest build verification.

## Phase 2 — Ownership Engine, Generics, Collections & `Result` *(Completed)*
- [x] UTF-8 `String` with 22-byte Small-String Optimization (SSO), trailing `\0`, `StringView`, `.byteLength`/`.charLength`/`.graphemeLength` (Arabic diacritics & ZWJ emoji safe), `.isSso`, interpolation `"Hello {name}"`, and Perceus in-place reuse (`quds_str_concat_owned`).
- [x] Ownership, borrow, `take`/`move` transfer (use-after-move `E250`), deterministic scope drops, LIFO `defer`, scoped `using x = Arena():`, `@noalloc` enforcement (`E251`), runtime leak detector (`--leak-check`), and `--memory-report`.
- [x] Monomorphized generics (`List<T>`, `Map<K, V>`, `Optional<T>`/`T?`, `Result<T, E>`, user generic `value class` & generic functions).
- [x] Value-based `Result<T, E>`, ISO C11 `?` propagation (`E252`), `try ... else`, `try: ... catch e:`, `??`, and `if let`.
- [x] **Verification Gate:** 10/10 C11 unit tests (normal + ASan/UBSan), 41/41 E2E tests (gcc+ASan/UBSan+leak-check & clang+leak-check), 10 negative diagnostic tests, `--memory-report`, GDB `#line` check, and CMake/CTest.

## Phase 3 — Classes, Interfaces, `sealed`/`match`, C FFI & Multi-Platform *(Completed)*
- [x] Heap `class` with elided non-atomic RC, static acyclicity analysis (`[acyclic (zero cycle cost)]` vs `[cyclic (ORC)]`), `weak` references + `.upgrade()`, and optional localized Bacon-Rajan/Nim-ORC cycle breaker (`--cycle-check=off`).
- [x] `interface` vtable fat pointers, single `class` inheritance (`extends`), `sealed` tagged unions, exhaustive `match` expressions & statements (`E260`), closures + explicit `capture(...)` snapshots, and function types `(T) -> R`.
- [x] Explicit `extern "C" header "..."` + `unsafe:` blocks (`E261`) + `quds bindgen` C header parser + automatic `-lm` / `--link <lib>`.
- [x] Content-hashed incremental `.quds_cache/` `.o` compilation cache (`--no-cache`).
- [x] Cross-platform portable C11 `--target <triple>`, GDB & LLDB pretty-printers (`tools/quds_gdb.py`, `tools/quds_lldb.py`), and `--profile` runtime profiling instrumentation.
- [x] **Verification Gate:** 12/12 C11 unit tests (normal + ASan/UBSan), 61/61 E2E tests (17 conformance + 2 examples on gcc+ASan/UBSan+leak-check & clang+leak-check, 13 negative diagnostics, `quds bindgen`, `--profile`, `--cycle-check=off`, incremental `.quds_cache`, `--target`, live GDB `#line` + `tools/quds_gdb.py` pretty-printer, `fib(38)` benchmark), plus CMake/CTest.

## Phase 4 — Concurrency, Stdlib, Tooling & Self-Hosting *(Completed)*
- [x] Stackless `async`/`await` C11 state machines (`quds_sm_<fn>`, `switch (sm->base.state)` suspension/resume via `QUDS_POLL_PENDING` / `QUDS_POLL_READY`, `async_yield()`, `quds_block_on()`).
- [x] OS threads (`spawn`, `Task.join()`), structured concurrency (`task_group g:`), thread-safe RC `Mutex` (`.get()`, `.set()`, `.add()`), bounded thread-safe `Channel` (`.send()`, `.recv()`, `.close()`), and thread-safe runtime allocator stats (`-pthread`).
- [x] Recursive `use` module loader (`src/module.c`) and native Standard Library: `std/math`, `std/fs`, `std/json` (ADT serializer & parser), and `std/testing`.
- [x] Developer tooling: `quds test` (`@test` / `test_*()` discovery & runner), `quds fmt` deterministic formatter, `quds init` & `quds.toml` project manifest builds, and `quds lsp` JSON-RPC 2.0 Language Server (`initialize`, live `textDocument/publishDiagnostics`, `hover`, `shutdown`/`exit`).
- [x] Self-hosting bootstrap compiler (`selfhost/quds_mini.quds`) written in Native Quds itself, verified Stage-1 → Stage-2 under ASan/UBSan + `--leak-check` compiling `selfhost/sample_input.quds` into warning-free ISO C11.
- [x] **Verification Gate:** 14/14 C11 unit tests (normal + ASan/UBSan), 76/76 E2E tests (20 conformance + 2 examples on gcc+ASan/UBSan+leak-check & clang+leak-check, 16 negative diagnostics, `quds bindgen`, `--profile`, `--cycle-check=off`, incremental `.quds_cache`, `--target`, `quds test`, `quds fmt`, `quds init`/`quds.toml`, `quds lsp` JSON-RPC 2.0, Stage-1→Stage-2 self-hosting bootstrap, GDB `#line` + pretty-printer, `fib(38)` benchmark), plus CMake/CTest.
