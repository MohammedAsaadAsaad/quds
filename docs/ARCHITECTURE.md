# Native Quds — Compiler Architecture

## 1. End-to-End Pipeline

```text
  .quds source
       │
       ▼
  [1. Source Manager]     UTF-8 buffers, line/column lookup, source spans
       │
       ▼
  [2. Lexer]              Indentation stack (INDENT / DEDENT / NEWLINE),
       │                  UTF-8 strings, numeric literals, comments, exact spans
       ▼
  [3. Recursive-Descent   Typed AST allocated in compiler Arena;
      + Pratt Parser]     every AST node carries original .quds Span
       │
       ▼
  [4. Semantic Analysis]  Lexical scopes (QUDS-090 + shadow), static typing,
       │                  return-path checks (QUDS-032), const checks,
       │                  ownership/borrow/move/acyclicity analysis (Phase 2+)
       ▼
  [5. Lowering & C11      Deterministic, readable C11 per module (.c / .h)
      Code Generator]     with #line directives mapping back to .quds
       │
       ▼
  [6. Toolchain Driver]   Invokes clang / gcc / msvc / Android NDK / Xcode /
                          cross-compilers with incremental .o caching + tree shaking + libquds_rt
       │
       ▼
  Native executable / static lib (.a) / shared lib (.so/.dylib/.dll/.xcframework)
```

## 2. Compiler Implementation Rules

- **Host language (v0):** Pure portable **C11** (`-std=c11 -Wall -Wextra -Werror`).
- **Memory management inside `qudsc`:** Bump-pointer **Arena allocators** (`QudsArena`) per compilation phase so AST nodes, symbol tables, and types allocate in O(1) and free cleanly in bulk with zero leaks (verified under AddressSanitizer).
- **Zero regex rewriting:** Real lexer, parser, typed AST, semantic analyzer, and C11 emitter.
- **Original source coordinates:** Every token, AST node, diagnostic, and emitted `#line` directive preserves `(file, byte_offset, length, line, column)` in `.quds` coordinates.

## 3. Target C11 & Undefined Behavior Discipline

Generated C11 must be strictly standard-conforming and UB-free:

- Use fixed-width types (`int8_t`..`int64_t`, `uint8_t`..`uint64_t`, `float`, `double`, `size_t`, `ptrdiff_t`, `bool`).
- All Quds identifiers are deterministically mangled (`quds_fn_<name>`, `quds_t_<Type>`, `quds_v_<var>`) so Quds names never collide with C keywords (`register`, `struct`, `default`, `static`, `int`, etc.) or POSIX headers.
- Left-to-right, exactly-once evaluation (QUDS-111): any subexpression with side effects or non-trivial ordering is hoisted into sequenced C temporary declarations before calls or compound expressions.
- Arithmetic overflow and division-by-zero checks are emitted in debug/safe modes and elidable in release mode.

## 4. Native Runtime (`runtime/quds_rt.h` & `runtime/quds_rt.c`)

`libquds_rt` is intentionally minimal and embeddable:

- **Phase 1:** I/O (`quds_print_*`), UTF-8 string view/SSO primitive helpers, panic with file/line/message, and deterministic range/step helpers.
- **Phase 2:** Heap allocator wrappers, RC header (`uint32_t rc; uint32_t flags`), Perceus reuse helpers, `String` (UTF-8 + SSO + trailing `\0`), `List<T>`, `Map<K, V>`, and `Arena`.
- **Phase 3:** Optional localized cycle-breaker (ORC) for cyclic mutable `class` types, debug leak/RC statistics, and profiling zone hooks (`--profile`).
- **Phase 4:** Stackless coroutine executor (`epoll`/`kqueue`/`IOCP`), OS thread wrappers, `Mutex<T>`, channels.

## 5. Debugging, Profiling & Cross-Platform Targets

- **Debugging:** `#line <line> "<file>.quds"` emitted before every generated function and statement so `gdb`, `lldb`, and Visual Studio / VS Code (`CodeLLDB`) step directly through `.quds` source lines using standard DWARF / PDB symbols.
- **Profiling:** Because output is standard native machine code with symbols, `perf`, Apple Instruments, Android Studio Profiler, Intel VTune, Tracy, ASan, UBSan, and TSan work natively.
- **Targets:**
  - Desktop: Linux (`x86_64`, `aarch64`), macOS (`arm64`, `x86_64`), Windows (`x86_64`, `arm64`)
  - Mobile: Android NDK (`.so` + JNI/C ABI), iOS (`.xcframework` via Xcode Clang)
  - Web: WebAssembly / WASI via Clang/Emscripten
