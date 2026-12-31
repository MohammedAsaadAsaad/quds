# Freestanding, Bare-Metal & Universal Systems Guide

Native Quds compiles to portable C11 with zero garbage collector and zero mandatory OS runtime, making it suitable for **operating system kernels, bootloaders, embedded firmware, drivers, shared C-ABI libraries, and high-level applications**.

## 1. Freestanding Mode (`--freestanding`)

Passing `--freestanding` (or setting `freestanding = true` in `quds.toml` `[build]`) switches both the compiler and runtime into C11 freestanding mode:

- Defines `QUDS_FREESTANDING` and compiles with `-ffreestanding -fno-builtin`.
- Links with `-ffreestanding -nostdlib` (zero `libc`, zero `libpthread`, zero hosted `int main()`).
- Uses only C11 freestanding headers (`<stdint.h>`, `<stddef.h>`, `<stdbool.h>`).
- Provides weak fallback implementations of `memcpy`, `memmove`, `memset`, `memcmp`, and `strlen` in `runtime/quds_rt.c`.
- Provides optional weak kernel hooks you can override in C or Quds (`@export`):
  - `void *quds_kalloc(size_t size)` — kernel heap allocator hook
  - `void quds_kfree(void *ptr, size_t size)` — kernel free hook
  - `_Noreturn void quds_kpanic(const char *file, uint32_t line, const char *msg, size_t len)` — panic/halt handler
  - `void quds_kprint(const char *data, size_t len)` — serial/VGA console hook

## 2. Low-Level Systems Primitives

| Feature | Syntax | Safety | Purpose |
| :--- | :--- | :--- | :--- |
| **C-ABI Export** | `@export` / `@export("kmain")` | Safe | Emits external unmangled C symbol on functions, `static var`, or `const` for bootloaders, ISRs, and native C-ABI callers |
| **Linker Section** | `@section(".rodata.boot")` | Safe | Places functions, constants, or `static var` into an exact ELF/PE linker section (kept by tree shaking) |
| **Naked / Used / Noinline** | `@naked`, `@used`, `@noinline` | Safe | Prologue-free ISR/context-switch stubs, linker-retained symbols, and explicit non-inlining |
| **Packed & Aligned Layout** | `@packed`, `@align(4096)` | Safe | Exact hardware/wire layout, page-aligned descriptors, cache-line alignment, and DMA buffers |
| **Compile-Time Layout** | `size_of<T>()`, `align_of<T>()` | Safe | Returns `usize` compile-time `sizeof` / `_Alignof` |
| **No-Allocation Guard** | `@noalloc` | Safe | Statically rejects heap allocations (`E251`) in ISRs, drivers, and early boot paths |
| **Raw Pointers** | `Ptr<T>`, `addr_of(x)`, `addr to Ptr<u16>` | `unsafe:` (`E261` outside) | Direct physical/virtual address manipulation |
| **Dereference & Offset** | `p.read()`, `p.write(v)`, `p.offset(n)` | `unsafe:` (`E261` outside) | Typed memory loads, stores, and pointer arithmetic |
| **Volatile MMIO** | `p.volatile_read()`, `p.volatile_write(v)` | `unsafe:` (`E261` outside) | Emits `*(volatile T *)` so the optimizer never elides hardware register / VGA / MMIO accesses |
| **Inline Assembly** | `asm("outb %0, %1", in("a", v), in("Nd", p))` | `unsafe:` (`E261` outside) | Direct CPU instructions (port I/O, `cli`/`sti`, `hlt`, `rdtsc`, MSR/CR registers) with `out(...)`, `in(...)`, `clobber(...)` |
| **Hardware Atomics & Fences** | `Ptr.atomic_*`, `core/atomic` (`AtomicU32/U64/Bool`, `SpinLock`, `fence_*`, `cpu_relax`) | Raw `Ptr` in `unsafe:`; `core/atomic` Safe | Lock-free multi-core synchronization, DMA/MMIO memory barriers, and zero-OS TTAS spinlocks |
| **Bit & Register Helpers** | `core/bits` (`clz`, `ctz`, `popcnt`, `rotl/rotr`, `bswap`, `bit_extract/bit_insert`) | Safe | Zero-dependency, `@noalloc` bitfield and register manipulation |
| **Null Check** | `p.is_null()` | Safe | Tests `p == NULL` |

## 3. Bare-Metal `quds.toml` Example

See the complete runnable example in [`examples/baremetal_kernel/`](../examples/baremetal_kernel/) (zero C source files — port I/O, VGA MMIO, SpinLock, and page-table bitfields are all written in pure Quds):

```toml
[package]
name = "quds_kernel.elf"
version = "0.1.0"
entry = "src/kernel.quds"

[build]
freestanding = true
opt = "release"
cycle_check = false
linker_script = "native/linker.ld"
asm_sources = ["native/boot.S"]
cflags = ["-fno-stack-protector", "-fno-pic", "-fno-pie"]
ldflags = ["-no-pie", "-Wl,--build-id=none"]
```

Build the freestanding ELF kernel image:

```bash
cd examples/baremetal_kernel
quds build
readelf -h -l -s quds_kernel.elf
```

## 4. Embedding Quds via Standard C-ABI (`-c` / `--emit-obj`)

To compile a Quds module into a standard relocatable object file (`.o`) with exported C-ABI symbols and no `main()`:

```bash
quds build my_lib.quds -c -o my_lib.o
cc main.c my_lib.o -o app
```
