.text
.globl fgs_adds
.p2align 4
.seh_proc fgs_adds
fgs_adds:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_adds
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_subs
.p2align 4
.seh_proc fgs_subs
fgs_subs:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_subs
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_muls
.p2align 4
.seh_proc fgs_muls
fgs_muls:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_muls
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_divs
.p2align 4
.seh_proc fgs_divs
fgs_divs:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_divs
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_addd
.p2align 4
.seh_proc fgs_addd
fgs_addd:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_addd
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_subd
.p2align 4
.seh_proc fgs_subd
fgs_subd:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_subd
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_muld
.p2align 4
.seh_proc fgs_muld
fgs_muld:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_muld
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_divd
.p2align 4
.seh_proc fgs_divd
fgs_divd:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_divd
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_addr
.p2align 4
.seh_proc fgs_addr
fgs_addr:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_addr
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_subr
.p2align 4
.seh_proc fgs_subr
fgs_subr:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_subr
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_mulr
.p2align 4
.seh_proc fgs_mulr
fgs_mulr:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_mulr
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_divr
.p2align 4
.seh_proc fgs_divr
fgs_divr:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_divr
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_fmas
.p2align 4
.seh_proc fgs_fmas
fgs_fmas:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_fmas
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_fmss
.p2align 4
.seh_proc fgs_fmss
fgs_fmss:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_fmss
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_fnmas
.p2align 4
.seh_proc fgs_fnmas
fgs_fnmas:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_fnmas
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_fnmss
.p2align 4
.seh_proc fgs_fnmss
fgs_fnmss:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_fnmss
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_padd
.p2align 4
.seh_proc fgs_padd
fgs_padd:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_padd
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_psub
.p2align 4
.seh_proc fgs_psub
fgs_psub:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_psub
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_pmul
.p2align 4
.seh_proc fgs_pmul
fgs_pmul:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_pmul
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_pdiv
.p2align 4
.seh_proc fgs_pdiv
fgs_pdiv:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_pdiv
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_pmadd
.p2align 4
.seh_proc fgs_pmadd
fgs_pmadd:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_pmadd
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_pmsub
.p2align 4
.seh_proc fgs_pmsub
fgs_pmsub:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_pmsub
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_widen
.p2align 4
.seh_proc fgs_widen
fgs_widen:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_widen
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_forces
.p2align 4
.seh_proc fgs_forces
fgs_forces:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_forces
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_f25
.p2align 4
.seh_proc fgs_f25
fgs_f25:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_f25
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_narrow
.p2align 4
.seh_proc fgs_narrow
fgs_narrow:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_narrow
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_cvs
.p2align 4
.seh_proc fgs_cvs
fgs_cvs:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 callq fgc_cvs
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_w8
.p2align 4
.seh_proc fgs_w8
fgs_w8:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 movl %eax, %edi
 movq %rcx, %rsi
 callq fgc_w8
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_w16
.p2align 4
.seh_proc fgs_w16
fgs_w16:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 movl %eax, %edi
 movq %rcx, %rsi
 callq fgc_w16
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_w32
.p2align 4
.seh_proc fgs_w32
fgs_w32:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 movl %eax, %edi
 movq %rcx, %rsi
 callq fgc_w32
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_w64
.p2align 4
.seh_proc fgs_w64
fgs_w64:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 movl %eax, %edi
 movq %rcx, %rsi
 callq fgc_w64
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_psql
.p2align 4
.seh_proc fgs_psql
fgs_psql:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 movl %eax, %edi
 callq fgc_psql
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_psqst
.p2align 4
.seh_proc fgs_psqst
fgs_psqst:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 movl %eax, %edi
 callq fgc_psqst
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
.globl fgs_psqscp
.p2align 4
.seh_proc fgs_psqscp
fgs_psqscp:
 pushq %rsi
 .seh_pushreg %rsi
 pushq %rdi
 .seh_pushreg %rdi
 pushq %r8
 .seh_pushreg %r8
 pushq %r9
 .seh_pushreg %r9
 pushq %r10
 .seh_pushreg %r10
 pushq %r11
 .seh_pushreg %r11
 subq $216, %rsp
 .seh_stackalloc 216
 .seh_endprologue
 vmovaps %xmm3, 0(%rsp)
 vmovaps %xmm4, 16(%rsp)
 vmovaps %xmm5, 32(%rsp)
 vmovaps %xmm6, 48(%rsp)
 vmovaps %xmm7, 64(%rsp)
 vmovaps %xmm8, 80(%rsp)
 vmovaps %xmm9, 96(%rsp)
 vmovaps %xmm10, 112(%rsp)
 vmovaps %xmm11, 128(%rsp)
 vmovaps %xmm12, 144(%rsp)
 vmovaps %xmm13, 160(%rsp)
 vmovaps %xmm14, 176(%rsp)
 vmovaps %xmm15, 192(%rsp)
 movl %eax, %edi
 callq fgc_psqscp
 vmovaps 0(%rsp), %xmm3
 vmovaps 16(%rsp), %xmm4
 vmovaps 32(%rsp), %xmm5
 vmovaps 48(%rsp), %xmm6
 vmovaps 64(%rsp), %xmm7
 vmovaps 80(%rsp), %xmm8
 vmovaps 96(%rsp), %xmm9
 vmovaps 112(%rsp), %xmm10
 vmovaps 128(%rsp), %xmm11
 vmovaps 144(%rsp), %xmm12
 vmovaps 160(%rsp), %xmm13
 vmovaps 176(%rsp), %xmm14
 vmovaps 192(%rsp), %xmm15
 addq $216, %rsp
 popq %r11
 popq %r10
 popq %r9
 popq %r8
 popq %rdi
 popq %rsi
 retq
 .seh_endproc
