    .intel_syntax noprefix
    .text

    .globl gd_opti_rect_test
gd_opti_rect_test:
    mov rsi, rax
    movss xmm0, dword ptr [rax]
    comiss xmm0, xmm12
    ja .Loutside
    movss xmm0, dword ptr [rax+8]
    addss xmm0, dword ptr [rax]
    comiss xmm11, xmm0
    ja .Loutside
    movss xmm0, dword ptr [rax+4]
    comiss xmm0, xmm9
    ja .Loutside
    movss xmm0, dword ptr [rax+12]
    addss xmm0, dword ptr [rax+4]
    comiss xmm10, xmm0
    jbe .Linside
    .org gd_opti_rect_test + 63, 0x90
.Loutside:

    .space 9
.Linside:

    .globl gd_opti_active_prefetch
gd_opti_active_prefetch:
    mov rax, qword ptr [rsi+0x3380]
    mov rdi, qword ptr [rax+8*rdx]
    lea r11, [rdx+8]
    cmp r11d, dword ptr [rsi+0x3398]
    jae 1f
    mov r11, qword ptr [rax+8*r11]
    prefetcht0 byte ptr [r11]
    prefetcht0 byte ptr [r11+0x530]
    prefetcht0 byte ptr [r11+0x440]
    prefetcht0 byte ptr [r11+0x380]
1:
    movsxd rax, dword ptr [rdi+0x530]
    jmp qword ptr [rip+gd_opti_active_resume]
