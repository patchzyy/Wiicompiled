// wrappers.S for arm64, and the entry of the c++ side. a wrapper takes an address in x9 and a value in x10 or in v0
// to v2. results are in x9 or v0. it keeps everything except x9-x11, x16, x17 and v0-v3.

.text
.macro function symbol
    .p2align 4
#ifdef __APPLE__
    .globl _\symbol
_\symbol:
#else
    .globl \symbol
    .type \symbol, %function
\symbol:
#endif
    .cfi_startproc
.endm

.macro endfunction symbol
    ret
    .cfi_endproc
#ifndef __APPLE__
    .size \symbol, .-\symbol
#endif
.endm

.macro call symbol
#ifdef __APPLE__
    bl _\symbol
#else
    bl \symbol
#endif
.endm

.macro address reg, symbol
#ifdef __APPLE__
    adrp \reg, _\symbol@PAGE
    add \reg, \reg, _\symbol@PAGEOFF
#else
    adrp \reg, \symbol
    add \reg, \reg, :lo12:\symbol
#endif
.endm

// compact unwind tables can't describe an epilogue
.macro epilogue_stack size
#ifndef __APPLE__
    .cfi_def_cfa sp, \size
#endif
.endm

// x29 points at the frame record, with the saved pairs right below it like compact unwind tables want them
.macro frame_record offset
    stp x29, x30, [sp, #\offset]
    add x29, sp, #\offset
    .cfi_def_cfa x29, 16
    .cfi_offset x30, -8
    .cfi_offset x29, -16
.endm

// x0 = context, x9 = the function to run. x1 is for that function
function fg_enter
    stp x22, x21, [sp, #-48]!
    .cfi_def_cfa_offset 48
    stp x20, x19, [sp, #16]
    frame_record 32
    .cfi_offset x19, -24
    .cfi_offset x20, -32
    .cfi_offset x21, -40
    .cfi_offset x22, -48
    mov x19, x0
    // the flat guest base, checked by support.cpp
#ifdef __APPLE__
    movz x20, #0x80, lsl #32
#else
    movz x20, #0x10, lsl #32
#endif
    address x21, _ZN12MemoryInline22g_fullReadablePageBiasE
    address x22, _ZN12MemoryInline22g_fullWritablePageBiasE
    blr x9
    epilogue_stack 48
    ldp x29, x30, [sp, #32]
    ldp x20, x19, [sp, #16]
    ldp x22, x21, [sp], #48
    epilogue_stack 0
endfunction fg_enter

// 32 bytes for words are at the bottom of the frame
.macro save symbol
    function \symbol
    sub sp, sp, #320
    .cfi_def_cfa_offset 320
    frame_record 304
    stp x0, x1, [sp, #32]
    stp x2, x3, [sp, #48]
    stp x4, x5, [sp, #64]
    stp x6, x7, [sp, #80]
    stp x8, x12, [sp, #96]
    stp x13, x14, [sp, #112]
    str x15, [sp, #128]
    stp d4, d5, [sp, #144]
    stp d6, d7, [sp, #160]
    stp d16, d17, [sp, #176]
    stp d18, d19, [sp, #192]
    stp d20, d21, [sp, #208]
    stp d22, d23, [sp, #224]
    stp d24, d25, [sp, #240]
    stp d26, d27, [sp, #256]
    stp d28, d29, [sp, #272]
    stp d30, d31, [sp, #288]
.endm

.macro restore symbol
    ldp x0, x1, [sp, #32]
    ldp x2, x3, [sp, #48]
    ldp x4, x5, [sp, #64]
    ldp x6, x7, [sp, #80]
    ldp x8, x12, [sp, #96]
    ldp x13, x14, [sp, #112]
    ldr x15, [sp, #128]
    ldp d4, d5, [sp, #144]
    ldp d6, d7, [sp, #160]
    ldp d16, d17, [sp, #176]
    ldp d18, d19, [sp, #192]
    ldp d20, d21, [sp, #208]
    ldp d22, d23, [sp, #224]
    ldp d24, d25, [sp, #240]
    ldp d26, d27, [sp, #256]
    ldp d28, d29, [sp, #272]
    ldp d30, d31, [sp, #288]
    epilogue_stack 320
    ldp x29, x30, [sp, #304]
    add sp, sp, #320
    epilogue_stack 0
    endfunction \symbol
.endm

// floats are already where the helper takes and returns them. result = bits of an integer result
.macro wrapper name, address=0, value=0, result=0
    save fgs_\name
    .if \address
        mov w0, w9
    .endif
    .if \value
        mov x1, x10
    .endif
    call fgc_\name
    .if \result == 32
        mov w9, w0
    .endif
    .if \result == 64
        mov x9, x0
    .endif
    restore fgs_\name
.endm

.macro load_words count
    save fgs_l\count
    mov w0, w9
    mov x1, sp
    mov w2, #\count
    call fgc_l
    ldp q0, q1, [sp]
    restore fgs_l\count
.endm

.macro store_words count
    save fgs_s\count
    stp q0, q1, [sp]
    mov w0, w9
    mov x1, sp
    mov w2, #\count
    call fgc_s
    restore fgs_s\count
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
wrapper cvs, result=32
wrapper w8, address=1, value=1
wrapper w16, address=1, value=1
wrapper w32, address=1, value=1
wrapper w64, address=1, value=1
wrapper m8, address=1, value=1
wrapper m16, address=1, value=1
wrapper m32, address=1, value=1
wrapper m64, address=1, value=1
wrapper r8, address=1, result=32
wrapper r16, address=1, result=32
wrapper r32, address=1, result=32
wrapper r64, address=1, result=64
wrapper psql, address=1
wrapper psqst, address=1
wrapper psqscp, address=1
load_words 4
load_words 8
store_words 4
store_words 8

#ifndef __APPLE__
.section .note.GNU-stack,"",%progbits
#endif
