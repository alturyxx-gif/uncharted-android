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
// Continuous message passing (no handshake): a consumer that reads the flag and then the data must never see
// data < flag on x86 (TSO keeps both the two stores and the two loads in order). Returns data - flag.
.globl aot_mp_check
.type aot_mp_check,@function
aot_mp_check:
.cfi_startproc
    mov 8(%rdi),%rcx
    mov (%rdi),%rax
    sub %rcx,%rax
    ret
.cfi_endproc
.size aot_mp_check,.-aot_mp_check

// The producer side: n rounds of data = i, flag = i inside guest code (rdi slots, rsi n)
.globl aot_mp_produce
.type aot_mp_produce,@function
aot_mp_produce:
.cfi_startproc
    mov $1,%rax
1:  mov %rax,(%rdi)
    mov %rax,8(%rdi)
    inc %rax
    cmp %rsi,%rax
    jbe 1b
    ret
.cfi_endproc
.size aot_mp_produce,.-aot_mp_produce

// The consumer side: n checks inside guest code; returns how many saw data < flag
.globl aot_mp_consume
.type aot_mp_consume,@function
aot_mp_consume:
.cfi_startproc
    xor %eax,%eax
1:  mov 8(%rdi),%rcx
    mov (%rdi),%rdx
    cmp %rcx,%rdx
    adc $0,%rax
    dec %rsi
    jnz 1b
    ret
.cfi_endproc
.size aot_mp_consume,.-aot_mp_consume

.section .note.GNU-stack,"",@progbits
