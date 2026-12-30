# Quds — Core Language & Native Semantics

Quds combines indentation-based clarity and static soundness with zero-overhead native execution compiled to portable C11.

## 1. Core Syntax & Semantics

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

## 2. Native Execution Model

| Area | Quds Native Specification (C11 Backend) |
|---|---|
| **Value vs. Reference** | `value class` = inline stack C `struct`; `class` = heap reference type |
| **Numerics** | `int` (`i64`) & `double` (`f64`) defaults + `i8..i64`, `u8..u64`, `f32`, `f64`, `usize`, `isize` |
| **Strings** | UTF-8 with 22-byte Small-String Optimization (SSO), trailing `\0` for zero-copy C FFI, `StringView`, `.byteLength`/`.charLength`/`.graphemeLength` |
| **Memory Management** | Ownership + elided RC + in-place reuse + `mut`/`take`/`weak`/`Arena`/`@noalloc` |
| **Error Handling** | Value-based `Result<T, E>` + `?` + lightweight `try`/`catch` lowered to value returns + `panic` |
| **Generics** | Zero-cost compile-time monomorphization |
| **Concurrency** | Stackless `async`/`await` C11 state machines + OS threads + `Mutex`/`Channel`/`task_group` |
| **Systems & FFI** | `extern "C"`, `unsafe:` blocks, `quds bindgen`, `Ptr<T>`, `@export`, `@packed`, `@align`, `--freestanding` |
| **Build & Debug** | `.quds` → portable C11 + tree shaking + `#line` DWARF/PDB + native profilers |
