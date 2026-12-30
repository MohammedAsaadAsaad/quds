/* Minimal freestanding x86_64/ARM64-aware kernel boot entry with Multiboot2 header */

.section .multiboot2, "a"
.align 8
multiboot2_header_start:
    .long 0xE85250D6                                    /* Multiboot2 magic */
    .long 0                                             /* architecture 0 = i386/x86 */
    .long multiboot2_header_end - multiboot2_header_start
    .long -(0xE85250D6 + 0 + (multiboot2_header_end - multiboot2_header_start))
    /* End tag */
    .word 0
    .word 0
    .long 8
multiboot2_header_end:

.section .bss
.align 16
stack_bottom:
    .skip 16384
stack_top:

.section .text
.global _start
.type _start, @function
_start:
#if defined(__x86_64__)
    lea stack_top(%rip), %rsp
    and $-16, %rsp
    call kmain
1:
    cli
    hlt
    jmp 1b
#elif defined(__aarch64__)
    adrp x0, stack_top
    add  x0, x0, :lo12:stack_top
    mov  sp, x0
    bl   kmain
1:
    wfe
    b    1b
#else
    call kmain
1:
    jmp 1b
#endif
.size _start, . - _start

.section .note.GNU-stack,"",@progbits
