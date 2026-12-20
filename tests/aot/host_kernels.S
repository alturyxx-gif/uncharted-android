/* Synthetic guest calls to native services through both guest calling conventions. */
.text
.p2align 4
.globl aot_host_sysv
.type aot_host_sysv,@function
aot_host_sysv:
.cfi_startproc
    mov %rdi, %r11
    sub $88, %rsp
    .cfi_adjust_cfa_offset 88
    movq $7, 0(%rsp)
    movq $8, 8(%rsp)
    movq $9, 16(%rsp)
    movq $10, 24(%rsp)
    movq $11, 32(%rsp)
    movq $12, 40(%rsp)
    movq $13, 48(%rsp)
    movq $14, 56(%rsp)
    movq $15, 64(%rsp)
    movq $16, 72(%rsp)
    mov $1, %edi
    mov $2, %esi
    mov $3, %edx
    mov $4, %ecx
    mov $5, %r8d
    mov $6, %r9d
    call *%r11
    add $88, %rsp
    .cfi_adjust_cfa_offset -88
    ret
.cfi_endproc
.size aot_host_sysv, .-aot_host_sysv

.p2align 4
.globl aot_host_ms
.type aot_host_ms,@function
aot_host_ms:
.cfi_startproc
    mov %rdi, %r11
    sub $136, %rsp
    .cfi_adjust_cfa_offset 136
    /* Four shadow-space words, then arguments 5 through 16. */
    movq $0x5a5a, 0(%rsp)
    movq $0x5a5a, 8(%rsp)
    movq $0x5a5a, 16(%rsp)
    movq $0x5a5a, 24(%rsp)
    movq $5, 32(%rsp)
    movq $6, 40(%rsp)
    movq $7, 48(%rsp)
    movq $8, 56(%rsp)
    movq $9, 64(%rsp)
    movq $10, 72(%rsp)
    movq $11, 80(%rsp)
    movq $12, 88(%rsp)
    movq $13, 96(%rsp)
    movq $14, 104(%rsp)
    movq $15, 112(%rsp)
    movq $16, 120(%rsp)
    mov $1, %ecx
    mov $2, %edx
    mov $3, %r8d
    mov $4, %r9d
    call *%r11
    add $136, %rsp
    .cfi_adjust_cfa_offset -136
    ret
.cfi_endproc
.size aot_host_ms, .-aot_host_ms

.p2align 4
.globl aot_nested
.type aot_nested,@function
aot_nested:
.cfi_startproc
    lea (%rdi,%rsi), %rax
    ret
.cfi_endproc
.size aot_nested, .-aot_nested

.p2align 4
.globl aot_read_tls
.type aot_read_tls,@function
aot_read_tls:
.cfi_startproc
    mov %gs:0, %rax
    ret
.cfi_endproc
.size aot_read_tls, .-aot_read_tls

.p2align 4
.globl aot_host_repeat
.type aot_host_repeat,@function
aot_host_repeat:
.cfi_startproc
    push %rbx
    .cfi_adjust_cfa_offset 8
    push %r12
    .cfi_adjust_cfa_offset 8
    push %r13
    .cfi_adjust_cfa_offset 8
    mov %rdi,%rbx
    mov %rsi,%r12
    xor %r13d,%r13d
    test %r12,%r12
    jz 2f
1:  mov %rbx,%rdi
    call aot_host_sysv
    add %rax,%r13
    dec %r12
    jnz 1b
2:  mov %r13,%rax
    pop %r13
    .cfi_adjust_cfa_offset -8
    pop %r12
    .cfi_adjust_cfa_offset -8
    pop %rbx
    .cfi_adjust_cfa_offset -8
    ret
.cfi_endproc
.size aot_host_repeat, .-aot_host_repeat
.section .note.GNU-stack,"",@progbits
