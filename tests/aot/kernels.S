// SysV x86-64 leaf kernels shared by the native oracle and both lifters.
.text
.macro function name
.globl \name
.type \name,@function
\name:
.cfi_startproc
.endm

.macro end name
.cfi_endproc
.size \name,.-\name
.endm

function aot_integer
    mov %rdi,%rax
    imul $37,%rax,%rax
    rol $13,%rax
    xor %rsi,%rax
    ret
end aot_integer

function aot_flags
    mov %rdi,%rax
    add %rsi,%rax
    setc %cl
    seto %dl
    setz %al
    movzbl %cl,%ecx
    movzbl %dl,%edx
    movzbl %al,%eax
    lea (%rax,%rcx,2),%eax
    lea (%rax,%rdx,4),%eax
    ret
end aot_flags

function aot_simd
    movdqu (%rdi),%xmm0
    movdqu (%rsi),%xmm1
    paddd %xmm1,%xmm0
    pxor %xmm1,%xmm0
    movdqu %xmm0,(%rdi)
    movq %xmm0,%rax
    ret
end aot_simd

function aot_memory
    mov 1(%rdi),%rax
    xor (%rsi),%rax
    mov %rax,1(%rdi)
    ret
end aot_memory

function aot_atomic
    mov %rsi,%rax
    lock xadd %rax,(%rdi)
    ret
end aot_atomic

function aot_direct
    sub $8,%rsp
    call aot_integer
    add $8,%rsp
    xor $19,%rax
    ret
end aot_direct

function aot_indirect
    lea aot_integer(%rip),%rax
    lea aot_flags(%rip),%rcx
    test %rdx,%rdx
    cmovne %rcx,%rax
    jmp *%rax
end aot_indirect

.section .note.GNU-stack,"",@progbits
