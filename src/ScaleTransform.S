    .intel_syntax noprefix
    .text
    .globl gd_opti_scale_pivot_entry
    .globl gd_opti_scale_size_entry

gd_opti_scale_pivot_entry:
    test r13, r13
    jz .Lempty_pivot
    mov rcx, r14
    mov rdx, r13
    lea r8, [rbp-0x28]
    mov r9, rsp
    call gd_opti_scale_pivot
    test al, al
    jnz .Lempty_pivot
    mov r15, [r13+0x38]
    jmp qword ptr [rip+gd_opti_scale_pivot_resume]
.Lempty_pivot:
    jmp qword ptr [rip+gd_opti_scale_pivot_empty]

gd_opti_scale_size_entry:
    test r8b, r8b
    jnz .Lempty_size
    test r13, r13
    jz .Lempty_size
    sub rsp, 0x30
    mov [rsp+0x20], rdx
    mov rcx, r13
    movaps xmm1, xmm10
    movaps xmm2, xmm11
    movzx r9d, dl
    call gd_opti_scale_size
    mov rdx, [rsp+0x20]
    add rsp, 0x30
    jmp qword ptr [rip+gd_opti_scale_size_resume]
.Lempty_size:
    jmp qword ptr [rip+gd_opti_scale_size_empty]
