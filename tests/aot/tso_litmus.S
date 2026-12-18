.text
.globl aot_publish
.type aot_publish,@function
aot_publish:
.cfi_startproc
    mov %rdx,(%rdi)
    mov %rsi,8(%rdi)
    ret
.cfi_endproc
.size aot_publish,.-aot_publish

.globl aot_consume
.type aot_consume,@function
aot_consume:
.cfi_startproc
1:
    mov 8(%rdi),%rax
    cmp %rsi,%rax
    jne 1b
    mov (%rdi),%rax
    ret
.cfi_endproc
.size aot_consume,.-aot_consume

.globl aot_atomic
.type aot_atomic,@function
aot_atomic:
.cfi_startproc
    mov %rsi,%rax
    lock xadd %rax,(%rdi)
    ret
.cfi_endproc
.size aot_atomic,.-aot_atomic
.section .note.GNU-stack,"",@progbits
