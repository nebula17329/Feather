    .intel_syntax noprefix
    .text
    .globl gd_opti_tokenizer_entry
    .globl gd_opti_editor_tokenizer_entry
    .globl gd_opti_static_group_entry
    .globl gd_opti_property_groups_entry
    .globl gd_opti_base_hsv_entry
    .globl gd_opti_detail_hsv_entry
    .globl gd_opti_editor_visibility_prefetch
    .globl gd_opti_editor_opacity_base
    .globl gd_opti_editor_opacity_detail
    .globl gd_opti_editor_pulse_base
    .globl gd_opti_editor_color_sprite

gd_opti_tokenizer_entry:
    mov rcx, rsi
    lea rdx, [rbp-0x41]
    lea r8, [rbp-0x71]
    mov r9, r13
    call gd_opti_tokenize_properties
    test al, al
    jz 1f
    xor r12d, r12d
    mov r15d, dword ptr [rsp+0x38]
    jmp qword ptr [rip+gd_opti_tokenizer_resume]
1:
    mov rax, qword ptr [rbp-0x71]
    mov ecx, 0x4b
    jmp qword ptr [rip+gd_opti_tokenizer_native]

gd_opti_editor_tokenizer_entry:
    lea rcx, [r15+rdx]
    lea rdx, [rbp-0x80]
    lea r8, [rsp+0x40]
    mov r9, r13
    call gd_opti_tokenize_properties
    test al, al
    jz 1f
    xor r12d, r12d
    jmp qword ptr [rip+gd_opti_editor_tokenizer_resume]
1:
    mov rdx, qword ptr [rsp+0x68]
    lea r8, [r15+rdx]
    jmp qword ptr [rip+gd_opti_editor_tokenizer_native]

gd_opti_static_group_entry:
    mov rcx, rsi
    mov rdx, rbx
    mov r8, rdi
    call gd_opti_transfer_static_group
    jmp qword ptr [rip+gd_opti_static_group_resume]

gd_opti_property_groups_entry:
    xor edx, edx
    mov rax, qword ptr [r14]
    cmp qword ptr [rax+57*8], 0
    je 1f
    mov rdx, qword ptr [r15]
    add rdx, 57*32
1:
    mov rcx, rdi
    call gd_opti_read_group_property
    test al, al
    jz 2f
    xor ebx, ebx
    xor esi, esi
    mov dword ptr [rsp+0x30], esi
    mov qword ptr [rbp-0x68], rbx
    jmp qword ptr [rip+gd_opti_property_groups_resume]
2:
    mov rax, qword ptr [r14]
    cmp qword ptr [rax+57*8], 0
    jne 3f
    jmp qword ptr [rip+gd_opti_property_groups_absent]
3:
    jmp qword ptr [rip+gd_opti_property_groups_present]

    .macro hsv_property name, key, color_offset
gd_opti_\name\()_hsv_entry:
    mov rax, qword ptr [r14]
    cmp qword ptr [rax+\key*8], 0
    je 1f
    mov rdx, qword ptr [r15]
    add rdx, \key*32
    mov rcx, qword ptr [rdi+\color_offset]
    call gd_opti_read_hsv_property
    test al, al
    jz 2f
    xor r12d, r12d
    jmp qword ptr [rip+gd_opti_\name\()_hsv_resume]
1:
    jmp qword ptr [rip+gd_opti_\name\()_hsv_absent]
2:
    jmp qword ptr [rip+gd_opti_\name\()_hsv_present]
    .endm

    hsv_property base, 43, 0x450
    hsv_property detail, 44, 0x458

gd_opti_editor_visibility_prefetch:
    mov rax, qword ptr [r12+0x3380]
    mov rdi, qword ptr [rax+8*r14]
    cmp dword ptr [r12+0x3398], 4096
    jl 1f
    lea r11, [r14+6]
    cmp r11d, dword ptr [r12+0x3398]
    jge 1f
    mov r11, qword ptr [rax+8*r11]
    prefetcht0 byte ptr [r11]
    prefetcht0 byte ptr [r11+0x380]
    prefetcht0 byte ptr [r11+0x450]
    prefetcht0 byte ptr [r11+0x4b0]
1:
    jmp qword ptr [rip+gd_opti_editor_visibility_resume]

    .macro opacity_loop label, index
gd_opti_editor_opacity_\label:
    movsx eax, word ptr [rdi+0x498]
    test ax, ax
    jle 1f
    cmp dword ptr [r12+0x89c], 0
    jne 2f
    mov r11, qword ptr [r12+0x968]
    cmp qword ptr [r11+0x1c0], 0
    jne 2f
    movd r11d, xmm1
    and r11d, 0x7fffffff
    jz 1f
    sub r11d, 0x00800000
    cmp r11d, 0x7f000000
    jae 2f
1:
    jmp qword ptr [rip+gd_opti_editor_opacity_skip+8*\index]
2:
    jmp qword ptr [rip+gd_opti_editor_opacity_native+8*\index]
    .endm

    opacity_loop base, 0
    opacity_loop detail, 1

gd_opti_editor_pulse_base:
    cmp word ptr [rdi+0x498], 0
    jle 1f
    cmp dword ptr [r12+0x89c], 0
    jne 2f
    mov r11, qword ptr [r12+0x968]
    cmp qword ptr [r11+0x180], 0
    jne 2f
1:
    jmp qword ptr [rip+gd_opti_editor_pulse_skip]
2:
    jmp qword ptr [rip+gd_opti_editor_pulse_native]

gd_opti_editor_color_sprite:
    xor r10d, r10d
    test edx, edx
    cmovns r10d, edx
    mov eax, 1101
    cmp r10d, eax
    cmovg r10d, eax
    mov rax, qword ptr [rcx+0x2f8]
    mov rax, qword ptr [rax+8*r10]
    test rax, rax
    jz 1f
    ret
1:
    jmp qword ptr [rip+gd_opti_editor_color_sprite_native]
