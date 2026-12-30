# Native Quds — Memory Management Specification

## 1. Philosophy: Progressive Disclosure

Native Quds achieves **C-level performance without a stop-the-world garbage collector** and **without mandatory Rust-style lifetime annotations**:

- **Everyday code (90%):** Developers write clean Quds without ownership syntax. The compiler defaults to stack values, borrowed parameters, automatic move-on-last-use, elided non-atomic RC for shared heap objects, and in-place memory reuse.
- **Systems & library code (10%):** Opt-in modifiers (`mut`, `take`, `weak`, `Arena`, `@noalloc`) provide compile-time zero-copy, zero-allocation, and cycle-breaking contracts.

## 2. Four Memory Tiers

| Tier | Applies To | Runtime Overhead | C11 Lowering |
|---|---|---|---|
| **Tier 0: Stack Values** | Primitives (`int`, `double`, `bool`, sized numerics), fixed records, `value class` | **Zero** | Plain C stack `struct` / scalar |
| **Tier 1: Uniquely Owned Heap** | Heap allocations (`String`, `List<T>`, `class`) proven single-owner by escape analysis | **Zero RC** (`malloc` + deterministic `free`) | Owned C pointer freed at scope exit |
| **Tier 2: Shared Heap (Elided RC)** | Heap objects shared across multiple non-nested owners | **Non-atomic `rc++`/`rc--`** (elided across borrows & moves) | `QudsRcHeader` + `quds_retain` / `quds_release` |
| **Tier 3: Perceus In-Place Reuse** | Last-use transformations (`copyWith`, list/string updates) | **Zero alloc when `rc == 1`** | `if (obj->rc == 1) mutate_in_place else clone_and_release` |

## 3. Parameter Passing & Move Semantics

1. **Borrow by default (`param: T`):** Callee receives a read-only reference/value. No `rc++` or `rc--` is emitted at call sites.
2. **Exclusive mutable borrow (`mut param: T`):** Callee receives a mutable pointer (`T*`). Law of Exclusivity prevents aliasing another reference to the same binding during the call.
3. **Explicit ownership transfer (`take param: T`):** Caller must transfer ownership (last use or explicit `move`). Using the variable afterward is a compile-time error—guaranteeing zero hidden copy and zero RC bump.
4. **Automatic move on last use:** If a binding is not read after an assignment, return, or constructor call, the compiler transfers ownership directly instead of retaining and releasing.

## 4. Reference Cycles

1. **Static Acyclicity Analysis:** The compiler computes whether each type's reachability graph can form a mutable cycle. Primitives, `String`, `value class` without cyclic fields, and `List<int>` are **acyclic** and pay **zero** cycle-checking cost.
2. **`weak` References:** First-class non-owning back-pointers (`weak parent: Node?`) break cycles deterministically with zero collector cost.
3. **Localized Cycle Breaker (Nim ORC style):** For potentially-cyclic mutable `class` types only, objects whose `rc` decrements while remaining `> 0` are queued for localized trial-deletion—never scanning the entire heap and never touching acyclic data. Can be disabled via `--cycle-check=off` for real-time/embedded targets (with leak diagnostics available in debug builds).

## 5. Thread Safety & Concurrency

- **Thread-local by default:** Heap objects use fast non-atomic `rc++`/`rc--` and cannot be aliased across OS threads.
- **Zero-copy cross-thread move:** Uniquely owned objects (`take`) transfer across threads with zero copy and zero atomic RC.
- **Shared immutable data:** `readonly` frozen objects may be shared across threads using atomic RC.
- **Shared mutable state:** Requires explicit synchronization (`Mutex<T>`, `Atomic<T>`, channels).

## 6. Opt-In Arenas & `@noalloc`

- `using arena = Arena():` allocates temporary objects in a linear bump allocator freed in O(1) at block exit.
- `@noalloc` on a function instructs the compiler to reject any heap allocation or RC fallback inside that function (compile-time enforcement for audio/game/embedded hot loops).

## 7. Diagnostics & Visibility

- `quds build --memory-report` prints each function's inferred memory tier (`[stack]`, `[borrowed]`, `[moved]`, `[rc]`, `[reused]`, `[acyclic]`).
- Debug builds track live allocations and report any leaked objects (including cycles when `--cycle-check=off`) on program/test exit.
