    .intel_syntax noprefix
    .section .rdata,"dr"
    .globl gd_opti_rotation_begin
    .globl gd_opti_rotation_end

gd_opti_rotation_begin:
    mov byte ptr [rbx+0x350], 1
    mov byte ptr [rbx+0x352], 1

    movupd xmm3, xmmword ptr [rbx+0x3b8]
    cvtps2pd xmm4, qword ptr [rbx+0x2a0]
    movapd xmm0, xmm3
    subpd xmm0, xmm4
    cvtps2pd xmm1, qword ptr [rsp+0x48]
    subpd xmm0, xmm1
    cvtpd2ps xmm0, xmm0
    movq qword ptr [rsp+0x68], xmm0
    cvtps2pd xmm0, xmm0

    movapd xmm1, xmm0
    unpcklpd xmm1, xmm1                     # x, x
    unpckhpd xmm0, xmm0                     # y, y
    cvtps2pd xmm2, qword ptr [rbp-0x80]     # a, b
    movapd xmm5, xmm1
    shufpd xmm5, xmm2, 2                    # x, b
    shufpd xmm2, xmm1, 2                    # a, x
    mulpd xmm5, xmm2                        # x*a, b*x
    cvtps2pd xmm2, qword ptr [rbp-0x78]     # c, d
    mulpd xmm2, xmm0                        # c*y, d*y
    movapd xmm0, xmm2
    shufpd xmm0, xmm5, 2                    # c*y, b*x
    shufpd xmm5, xmm2, 2                    # x*a, d*y
    addpd xmm0, xmm5
    cvtps2pd xmm1, qword ptr [rbp-0x70]     # tx, ty
    addpd xmm0, xmm1
    cvtpd2ps xmm0, xmm0
    movq qword ptr [rsp+0x58], xmm0

    ucomiss xmm6, xmm7
    movq xmm2, qword ptr [rsp+0x50]
    addps xmm2, xmm0
    cvtps2pd xmm2, xmm2
    subpd xmm2, xmm3
    addpd xmm2, xmm4
    addpd xmm2, xmm3
    movupd xmmword ptr [rbx+0x3b8], xmm2
    lea rax, [rsp+0x58]

    .byte 0xe9
    .long gd_opti_rotation_end - . - 4
    .fill 0xec - (. - gd_opti_rotation_begin), 1, 0x90
gd_opti_rotation_end:
