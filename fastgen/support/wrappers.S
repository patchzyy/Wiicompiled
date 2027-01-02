// slow paths keep the register allocator's live temporaries across sysv helpers.
#ifdef __AVX__
#define vector_move vmovaps
#else
#define vector_move movaps
#endif

.text
.macro save_xmm reg, offset
    vector_move \reg, \offset(%rsp)
#ifdef _WIN32
    .seh_savexmm \reg, \offset
#endif
.endm

.macro wrapper name, args=0
    .p2align 4
    .globl fgs_\name
#ifdef _WIN32
    .seh_proc fgs_\name
#else
    .type fgs_\name, @function
#endif
fgs_\name:
#ifndef _WIN32
    .cfi_startproc
#endif
    subq $264, %rsp
#ifdef _WIN32
    .seh_stackalloc 264
#else
    .cfi_def_cfa_offset 272
#endif
    movq %rsi, 208(%rsp)
#ifdef _WIN32
    .seh_savereg %rsi, 208
#endif
    movq %rdi, 216(%rsp)
#ifdef _WIN32
    .seh_savereg %rdi, 216
#endif
    save_xmm %xmm6, 48
    save_xmm %xmm7, 64
    save_xmm %xmm8, 80
    save_xmm %xmm9, 96
    save_xmm %xmm10, 112
    save_xmm %xmm11, 128
    save_xmm %xmm12, 144
    save_xmm %xmm13, 160
    save_xmm %xmm14, 176
    save_xmm %xmm15, 192
#ifdef _WIN32
    .seh_endprologue
#endif
    movq %r8, 224(%rsp)
    movq %r9, 232(%rsp)
    movq %r10, 240(%rsp)
    movq %r11, 248(%rsp)
    vector_move %xmm3, 0(%rsp)
    vector_move %xmm4, 16(%rsp)
    vector_move %xmm5, 32(%rsp)
    .if \args >= 1
        movl %eax, %edi
    .endif
    .if \args == 2
        movq %rcx, %rsi
    .endif
    callq fgc_\name
    vector_move 0(%rsp), %xmm3
    vector_move 16(%rsp), %xmm4
    vector_move 32(%rsp), %xmm5
    vector_move 48(%rsp), %xmm6
    vector_move 64(%rsp), %xmm7
    vector_move 80(%rsp), %xmm8
    vector_move 96(%rsp), %xmm9
    vector_move 112(%rsp), %xmm10
    vector_move 128(%rsp), %xmm11
    vector_move 144(%rsp), %xmm12
    vector_move 160(%rsp), %xmm13
    vector_move 176(%rsp), %xmm14
    vector_move 192(%rsp), %xmm15
    movq 208(%rsp), %rsi
    movq 216(%rsp), %rdi
    movq 224(%rsp), %r8
    movq 232(%rsp), %r9
    movq 240(%rsp), %r10
    movq 248(%rsp), %r11
    addq $264, %rsp
#ifndef _WIN32
    .cfi_def_cfa_offset 8
#endif
    retq
#ifdef _WIN32
    .seh_endproc
#else
    .cfi_endproc
    .size fgs_\name, .-fgs_\name
#endif
.endm

wrapper adds
wrapper subs
wrapper muls
wrapper divs
wrapper addd
wrapper subd
wrapper muld
wrapper divd
wrapper addr
wrapper subr
wrapper mulr
wrapper divr
wrapper fmas
wrapper fmss
wrapper fnmas
wrapper fnmss
wrapper padd
wrapper psub
wrapper pmul
wrapper pdiv
wrapper pmadd
wrapper pmsub
wrapper widen
wrapper forces
wrapper f25
wrapper narrow
wrapper cvs
wrapper w8, 2
wrapper w16, 2
wrapper w32, 2
wrapper w64, 2
wrapper m8, 2
wrapper m16, 2
wrapper m32, 2
wrapper m64, 2
wrapper psql, 1
wrapper psqst, 1
wrapper psqscp, 1

#ifndef _WIN32
.section .note.GNU-stack,"",@progbits
#endif
