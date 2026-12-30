# Native Quds — Specification Delta from Quds 1.2

Native Quds preserves the core syntax, readability, and static soundness of **Quds 1.2** (indentation blocks, immutable-by-default bindings, `var`, `const`, `shadow`, `value class`, unified calls, `to Type` / `to? Type`, `Optional<T>`, `readonly`, `sealed`, `match`, `Result<T, E>`, `?`, `|>`), while replacing Dart-specific runtime assumptions with native C-speed semantics.

## 1. Preserved Core Syntax & Semantics

- **QUDS-001:** Indentation blocks with `:`, `INDENT`/`DEDENT`/`NEWLINE`, no required braces or semicolons.
- **QUDS-002:** `name = expr` (immutable binding), `var name = expr` (mutable), `const name = expr` (compile-time constant), optional `: Type`.
- **QUDS-004:** Operators including `and`, `or`, `not`, `~/`, null-aware operators, chained comparisons, left-to-right evaluation.
- **QUDS-005 & QUDS-006:** `if`/`else if`/`else` statements and expressions; `for x in a..b` (inclusive), `a..<b` (exclusive), `step`, `while`, `repeat`, `break`, `continue`.
- **QUDS-007 & QUDS-032:** Typed functions `fn(a: int) -> int:` (explicit `return` in multiline bodies) and expression bodies `square(x: int) = x * x`.
- **QUDS-009 & QUDS-081:** Unified call syntax (parentheses-optional positional juxtaposition `print "Hi"`, named arguments, configuration blocks).
- **QUDS-050:** `value class` with value semantics, structural equality, and `copyWith`.
- **QUDS-082:** Explicit conversions `to Type` and safe `to? Type` (no unsafe implicit numeric narrowing).
- **QUDS-090:** Lexical scoping with outer mutable assignment and explicit `shadow` keyword for intentional shadowing.
- **QUDS-111:** Strict left-to-right, exactly-once evaluation order.

## 2. Native Refinements (Removing Dart Dependencies)

| Area | Dart-Targeted Quds 1.2 | Native Quds (C11 Backend) |
|---|---|---|
| **Value vs. Reference** | Dart heap objects | `value class` = inline stack C `struct`; `class` = heap reference type |
| **Numerics** | `int` (64-bit), `double` (64-bit) | `int` (`i64`) & `double` (`f64`) defaults + `i8..i64`, `u8..u64`, `f32`, `f64`, `usize`, `isize` |
| **Strings** | UTF-16 Dart `String` | UTF-8 with Small-String Optimization (SSO), trailing `\0` for zero-copy C FFI, `StringView`, `.bytes`/`.chars`/`.graphemes` |
| **Memory Management** | Dart tracing GC | Ownership + elided RC + Perceus reuse + `mut`/`take`/`weak`/`Arena` |
| **Error Handling** | Dart exceptions + `Result<T, E>` | Value-based `Result<T, E>` + `?` + lightweight `try`/`catch` sugar lowered to C return values + `panic` |
| **Generics** | Reified Dart generics | Zero-cost compile-time monomorphization |
| **Dynamic Features** | `dynamic`, `noSuchMethod` | Removed from core; explicit tagged `Any` / union types when needed |
| **Concurrency** | Dart Isolates + Event Loop | Stackless `async`/`await` C state machines + OS threads + ownership thread-safety |
| **FFI & Packages** | `pub.dev`, `dart:ffi`, Flutter | `extern "C"`, `unsafe:` blocks, `quds bindgen`, native `quds.toml` packages |
| **Build & Debug** | `.quds` → `.dart` | `.quds` → per-module C11 (`.c`/`.h`) + `#line` DWARF/PDB + native profilers |
