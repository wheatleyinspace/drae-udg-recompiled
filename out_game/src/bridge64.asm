; bridge64.asm - Win64 ABI guest-to-host native call bridge
;
; void bridge_call64(CPU *c, uint64_t fn)
;   rcx = CPU *c
;   rdx = native host function address
;
; Copies up to 16 stack arguments (128 bytes) from [c->rsp + 0x28] onto the
; host stack at [rsp + 0x20], loads RCX/RDX/R8/R9 and XMM0..XMM3 from CPU,
; calls fn on the real host OS stack, and writes RAX and XMM0 back to CPU.

OPTION CASEMAP:NONE

.code

bridge_call64 PROC FRAME
    push rbx
    .pushreg rbx
    push rsi
    .pushreg rsi
    push rdi
    .pushreg rdi
    sub rsp, 160            ; 32 bytes shadow space + 128 bytes (16 qword stack args)
    .allocstack 160         ; entry RSP%16==8, 3 pushes -> %16==0, -160 -> %16==0
    .endprolog

    mov rbx, rcx            ; rbx = CPU *c
    mov r11, rdx            ; r11 = target fn

    ; Copy 16 qwords from [c->rsp + 0x28] to host [rsp + 0x20]
    mov rsi, QWORD PTR [rbx + 32]   ; c->rsp (offset 32)
    add rsi, 40                     ; skip retaddr (8) + shadow space (32)
    lea rdi, [rsp + 32]
    mov ecx, 16
    cld
    rep movsq

    ; Load first 4 SSE float/double args
    movdqu xmm0, XMMWORD PTR [rbx + 184 + 0]
    movdqu xmm1, XMMWORD PTR [rbx + 184 + 16]
    movdqu xmm2, XMMWORD PTR [rbx + 184 + 32]
    movdqu xmm3, XMMWORD PTR [rbx + 184 + 48]

    ; Load first 4 integer/pointer args
    mov rcx, QWORD PTR [rbx + 8]    ; c->rcx
    mov rdx, QWORD PTR [rbx + 16]   ; c->rdx
    mov r8,  QWORD PTR [rbx + 64]   ; c->r8
    mov r9,  QWORD PTR [rbx + 72]   ; c->r9

    call r11

    ; Store integer and SSE return values
    mov QWORD PTR [rbx + 0], rax
    movdqu XMMWORD PTR [rbx + 184 + 0], xmm0

    add rsp, 160
    pop rdi
    pop rsi
    pop rbx
    ret
bridge_call64 ENDP

END
