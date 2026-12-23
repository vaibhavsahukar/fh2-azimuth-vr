; gamestubs.asm - Phase 5 detour stubs for the game's camera functions (x64, MASM / ml64).
; They save every volatile register that can carry an argument or a return value (rax, rcx, rdx, r8-r11, xmm0-xmm5),
; call a C helper in gamecode.cpp, restore everything and continue in the MinHook trampoline, so the game function sees
; exactly the registers and stack its caller set up (stack arguments included).
;
; VrFovStub      : fov setter (rcx = object, xmm1 = fov). VrFovFilter(obj, fov, retaddr) returns the fov to use; only
;                  the low float of xmm1 is replaced.
; VrPostEntryN   : entry of a position-copy function. VrPostEnter(N, rcx, retaddr) remembers the caller's return
;                  address on a per-thread stack; if it returns non-zero the return address on the stack is replaced by
;                  VrPostRetN, so the original function returns into VrPostRetN.
; VrPostRetN     : runs after the original returned (rax/xmm0 = its return value, preserved). VrPostLeave(N) applies the
;                  pose offset and returns the real return address, which this stub then returns to.

EXTERN VrFovFilter:PROC
EXTERN VrAspFilter:PROC
EXTERN VrPostEnter:PROC
EXTERN VrPostLeave:PROC
EXTERN g_vrFovTramp:QWORD
EXTERN g_vrAspTramp:QWORD
EXTERN g_vrPostTramp:QWORD

FRAMESZ EQU 0C8h        ; entry rsp = 8 mod 16, so rsp = 0 mod 16 after the sub; return address at [rsp+FRAMESZ]

SAVEREGS MACRO
    mov [rsp+20h], rax
    mov [rsp+28h], rcx
    mov [rsp+30h], rdx
    mov [rsp+38h], r8
    mov [rsp+40h], r9
    mov [rsp+48h], r10
    mov [rsp+50h], r11
    movdqu xmmword ptr [rsp+60h], xmm0
    movdqu xmmword ptr [rsp+70h], xmm1
    movdqu xmmword ptr [rsp+80h], xmm2
    movdqu xmmword ptr [rsp+90h], xmm3
    movdqu xmmword ptr [rsp+0A0h], xmm4
    movdqu xmmword ptr [rsp+0B0h], xmm5
ENDM

RESTOREREGS MACRO
    movdqu xmm5, xmmword ptr [rsp+0B0h]
    movdqu xmm4, xmmword ptr [rsp+0A0h]
    movdqu xmm3, xmmword ptr [rsp+90h]
    movdqu xmm2, xmmword ptr [rsp+80h]
    movdqu xmm1, xmmword ptr [rsp+70h]
    movdqu xmm0, xmmword ptr [rsp+60h]
    mov r11, [rsp+50h]
    mov r10, [rsp+48h]
    mov r9, [rsp+40h]
    mov r8, [rsp+38h]
    mov rdx, [rsp+30h]
    mov rcx, [rsp+28h]
    mov rax, [rsp+20h]
ENDM

.code

VrFovStub PROC FRAME
    sub rsp, FRAMESZ
    .allocstack FRAMESZ
    .endprolog
    SAVEREGS
    mov r8, [rsp+FRAMESZ]               ; caller's return address (rcx and xmm1 are still the original arguments)
    call VrFovFilter
    movss dword ptr [rsp+70h], xmm0     ; new fov into the low float of the saved xmm1
    RESTOREREGS
    add rsp, FRAMESZ
    jmp qword ptr [g_vrFovTramp]
VrFovStub ENDP

; aspect setter (rcx = object, xmm1 = aspect), same scheme (vrhook_st7)
VrAspStub PROC FRAME
    sub rsp, FRAMESZ
    .allocstack FRAMESZ
    .endprolog
    SAVEREGS
    mov r8, [rsp+FRAMESZ]               ; caller's return address (rcx and xmm1 are still the original arguments)
    call VrAspFilter
    movss dword ptr [rsp+70h], xmm0     ; new aspect into the low float of the saved xmm1
    RESTOREREGS
    add rsp, FRAMESZ
    jmp qword ptr [g_vrAspTramp]
VrAspStub ENDP

VrPostEntry0 PROC FRAME
    sub rsp, FRAMESZ
    .allocstack FRAMESZ
    .endprolog
    SAVEREGS
    mov rdx, rcx
    xor ecx, ecx
    mov r8, [rsp+FRAMESZ]
    call VrPostEnter
    test rax, rax
    jz pe0_keep
    lea rax, VrPostRet0
    mov [rsp+FRAMESZ], rax
pe0_keep:
    RESTOREREGS
    add rsp, FRAMESZ
    jmp qword ptr [g_vrPostTramp]
VrPostEntry0 ENDP

VrPostEntry1 PROC FRAME
    sub rsp, FRAMESZ
    .allocstack FRAMESZ
    .endprolog
    SAVEREGS
    mov rdx, rcx
    mov ecx, 1
    mov r8, [rsp+FRAMESZ]
    call VrPostEnter
    test rax, rax
    jz pe1_keep
    lea rax, VrPostRet1
    mov [rsp+FRAMESZ], rax
pe1_keep:
    RESTOREREGS
    add rsp, FRAMESZ
    jmp qword ptr [g_vrPostTramp+8]
VrPostEntry1 ENDP

; reached by the original function's RET: rsp = (its entry rsp) + 8 = 0 mod 16
VrPostRet0 PROC
    sub rsp, FRAMESZ+8                  ; [rsp+FRAMESZ] becomes the slot for the real return address
    SAVEREGS
    xor ecx, ecx
    call VrPostLeave
    mov [rsp+FRAMESZ], rax
    RESTOREREGS
    add rsp, FRAMESZ
    ret
VrPostRet0 ENDP

VrPostRet1 PROC
    sub rsp, FRAMESZ+8
    SAVEREGS
    mov ecx, 1
    call VrPostLeave
    mov [rsp+FRAMESZ], rax
    RESTOREREGS
    add rsp, FRAMESZ
    ret
VrPostRet1 ENDP



VrPostEntry2 PROC FRAME
    sub rsp, FRAMESZ
    .allocstack FRAMESZ
    .endprolog
    SAVEREGS
    mov rdx, rcx
    mov ecx, 2
    mov r8, [rsp+FRAMESZ]
    call VrPostEnter
    test rax, rax
    jz pe2_keep
    lea rax, VrPostRet2
    mov [rsp+FRAMESZ], rax
pe2_keep:
    RESTOREREGS
    add rsp, FRAMESZ
    jmp qword ptr [g_vrPostTramp+16]
VrPostEntry2 ENDP

VrPostRet2 PROC
    sub rsp, FRAMESZ+8
    SAVEREGS
    mov ecx, 2
    call VrPostLeave
    mov [rsp+FRAMESZ], rax
    RESTOREREGS
    add rsp, FRAMESZ
    ret
VrPostRet2 ENDP

VrPostEntry3 PROC FRAME
    sub rsp, FRAMESZ
    .allocstack FRAMESZ
    .endprolog
    SAVEREGS
    mov rdx, rcx
    mov ecx, 3
    mov r8, [rsp+FRAMESZ]
    call VrPostEnter
    test rax, rax
    jz pe3_keep
    lea rax, VrPostRet3
    mov [rsp+FRAMESZ], rax
pe3_keep:
    RESTOREREGS
    add rsp, FRAMESZ
    jmp qword ptr [g_vrPostTramp+24]
VrPostEntry3 ENDP

VrPostRet3 PROC
    sub rsp, FRAMESZ+8
    SAVEREGS
    mov ecx, 3
    call VrPostLeave
    mov [rsp+FRAMESZ], rax
    RESTOREREGS
    add rsp, FRAMESZ
    ret
VrPostRet3 ENDP

END