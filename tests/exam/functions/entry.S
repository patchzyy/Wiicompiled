// enters guest code with known callee-saved registers, and the ways back out of it.
.intel_syntax noprefix
.text

#ifdef _WIN32
#define BEGIN(name) .globl name; .def name; .scl 2; .type 32; .endef; .p2align 4; .seh_proc name; name:
#define PUSH(reg) push reg; .seh_pushreg reg
#define RESERVE(size) sub rsp, size; .seh_stackalloc size
#define BODY .seh_endprologue
#define END(name) .seh_endproc
#else
#define BEGIN(name) .globl name; .type name, @function; .p2align 4; name: .cfi_startproc
#define PUSH(reg) push reg; .cfi_adjust_cfa_offset 8; .cfi_rel_offset reg, 0
#define RESERVE(size) sub rsp, size; .cfi_adjust_cfa_offset size
#define BODY
#define END(name) .cfi_endproc; .size name, . - name
#endif

// sysv on both systems: int exam_enter(CpuContext* rdi, uint64_t target rsi, HostState* rdx)
BEGIN(exam_enter)
    PUSH(rbx)
    PUSH(rbp)
    PUSH(r12)
    PUSH(r13)
    PUSH(r14)
    PUSH(r15)
    RESERVE(56)
    BODY
    mov [rsp + 40], rdx
    mov [rip + exam_resume_stack], rsp
    mov rax, rsi
    mov rcx, rdi
    mov rbx, [rip + exam_host_pattern]
    mov rbp, [rip + exam_host_pattern + 8]
    mov rsi, [rip + exam_host_pattern + 16]
    mov r12, [rip + exam_host_pattern + 24]
    mov r13, [rip + exam_host_pattern + 32]
    mov r14, [rip + exam_host_pattern + 40]
    mov r15, [rip + exam_host_pattern + 48]
    movups xmm6, [rip + exam_host_pattern + 64]
    movups xmm7, [rip + exam_host_pattern + 80]
    movups xmm8, [rip + exam_host_pattern + 96]
    movups xmm9, [rip + exam_host_pattern + 112]
    movups xmm10, [rip + exam_host_pattern + 128]
    movups xmm11, [rip + exam_host_pattern + 144]
    movups xmm12, [rip + exam_host_pattern + 160]
    movups xmm13, [rip + exam_host_pattern + 176]
    movups xmm14, [rip + exam_host_pattern + 192]
    movups xmm15, [rip + exam_host_pattern + 208]
    call rax
    mov rdx, [rsp + 40]
    mov [rdx], rbx
    mov [rdx + 8], rbp
    mov [rdx + 16], rsi
    mov [rdx + 24], r12
    mov [rdx + 32], r13
    mov [rdx + 40], r14
    mov [rdx + 48], r15
    mov [rdx + 56], rdi
    movups [rdx + 64], xmm6
    movups [rdx + 80], xmm7
    movups [rdx + 96], xmm8
    movups [rdx + 112], xmm9
    movups [rdx + 128], xmm10
    movups [rdx + 144], xmm11
    movups [rdx + 160], xmm12
    movups [rdx + 176], xmm13
    movups [rdx + 192], xmm14
    movups [rdx + 208], xmm15
    xor eax, eax
exam_left:
    add rsp, 56
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret
END(exam_enter)

// jumped to with the outcome in eax, from any depth. nothing is unwound
.globl exam_abandon
.p2align 4
exam_abandon:
    mov rsp, [rip + exam_resume_stack]
    cld
    jmp exam_left

// jumped to in the place of a recorded call, so the exception leaves through the caller
BEGIN(exam_throw)
    RESERVE(40)
    BODY
    call exam_throw_now
    int3
END(exam_throw)

.bss
.globl exam_resume_stack
.p2align 3
exam_resume_stack:
    .zero 8

#ifndef _WIN32
.section .note.GNU-stack,"",@progbits
#endif
