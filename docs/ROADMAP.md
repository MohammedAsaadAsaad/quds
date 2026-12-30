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

## Phase 2 — Ownership Engine, Generics, Collections & `Result` *(Next)*
- UTF-8 `String` with Small-String Optimization (SSO), trailing `\0`, `StringView`, `.bytes`/`.chars`/`.graphemes`.
- Typed IR (MIR) with escape, borrow, last-use move, and Perceus in-place reuse analysis.
- Monomorphized generics (`List<T>`, `Map<K, V>`, `Optional<T>`, user generic functions/types).
- Value-based `Result<T, E>`, `?` propagation, lightweight `try`/`catch` lowering, `defer`/`using`, `mut`, `take`, `Arena`, `@noalloc`, and `--memory-report`.

## Phase 3 — Classes, Interfaces, `sealed`/`match`, C FFI & Multi-Platform
- Heap `class` with elided non-atomic RC, static acyclicity analysis, `weak` references, and optional localized ORC cycle breaker (`--cycle-check=off`).
- `interface`, `mixin`, `sealed` tagged unions, exhaustive `match` patterns, closures + `capture(...)`.
- `extern "C"` + `unsafe:` blocks (`Ptr<T>`) + `quds bindgen`.
- Per-module incremental `.c`/`.h` → `.o` compilation cache.
- Cross-platform builds & CI: Linux, macOS, Windows, Android NDK (`.so`), iOS (`.xcframework`), WebAssembly.
- LLDB/GDB pretty-printers & `--profile` instrumentation hooks.

## Phase 4 — Concurrency, Stdlib, Tooling & Self-Hosting
- Stackless `async`/`await` C state machines + `epoll`/`kqueue`/`IOCP` event loop.
- OS threads, structured concurrency (`task group`), `Mutex<T>`, channels.
- Standard library (FS, net/HTTP, JSON, crypto, Unicode, math, testing).
- Developer tools: `quds test`, `quds fmt`, `quds lsp`, package manager (`quds.toml`), and self-hosting `qudsc` in Quds.
