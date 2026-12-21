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

// Looping variants: the workload runs n (rdi > 0) times inside guest code, so a
// measurement reflects the translated code rather than the cost of entering it.
function aot_loop_integer
    mov %rsi,%rax
1:  imul $37,%rax,%rax
    rol $13,%rax
    xor %rdi,%rax
    dec %rdi
    jnz 1b
    ret
end aot_loop_integer

function aot_loop_flags
    xor %r8d,%r8d
    mov %rsi,%rax
1:  add %rdx,%rax
    setc %cl
    seto %r9b
    movzbl %cl,%ecx
    movzbl %r9b,%r9d
    lea (%rcx,%r9,2),%rcx
    add %rcx,%r8
    rol $7,%rdx
    dec %rdi
    jnz 1b
    xor %r8,%rax
    ret
end aot_loop_flags

function aot_loop_simd
    movdqu (%rsi),%xmm0
    movdqu (%rdx),%xmm1
1:  paddd %xmm1,%xmm0
    pxor %xmm0,%xmm1
    pshufd $0x39,%xmm0,%xmm0
    dec %rdi
    jnz 1b
    movdqu %xmm0,(%rsi)
    movq %xmm0,%rax
    ret
end aot_loop_simd

// rsi: 64-byte buffer; unaligned 8-byte loads and stores inside it
function aot_loop_memory
    xor %eax,%eax
    mov %rdx,%rcx
1:  mov %rcx,%r8
    and $31,%r8
    mov (%rsi,%r8),%r9
    xor %rax,%r9
    add %r9,%rax
    mov %r9,1(%rsi,%r8)
    add $7,%rcx
    dec %rdi
    jnz 1b
    ret
end aot_loop_memory

// Affine 8-byte stride: aligned inputs can avoid the LSE2 split guard.
function aot_loop_stride
    xor %eax,%eax
    test %rdi,%rdi
    jz 2f
1:  add (%rsi),%rax
    add $8,%rsi
    dec %rdi
    jnz 1b
2:  ret
end aot_loop_stride

// A guest-only vector calling convention exercises XMM4..7 across a call.
function aot_vector_leaf
    paddq %xmm5,%xmm4
    pxor %xmm6,%xmm4
    paddq %xmm7,%xmm4
    movq %xmm4,%rax
    ret
end aot_vector_leaf

function aot_loop_vectorcall
    push %rbx
    .cfi_adjust_cfa_offset 8
    mov %rdi,%rbx
    movdqu (%rsi),%xmm4
    movdqu (%rdx),%xmm5
    pshufd $0x4e,%xmm4,%xmm6
    pshufd $0xb1,%xmm5,%xmm7
    xor %eax,%eax
    test %rbx,%rbx
    jz 2f
1:  call aot_vector_leaf
    dec %rbx
    jnz 1b
2:  pop %rbx
    .cfi_adjust_cfa_offset -8
    ret
end aot_loop_vectorcall

function aot_loop_atomic
    xor %eax,%eax
1:  mov %rdx,%rcx
    lock xadd %rcx,(%rsi)
    add %rcx,%rax
    dec %rdi
    jnz 1b
    ret
end aot_loop_atomic

function aot_loop_direct
    push %rbx
    push %r12
    sub $8,%rsp
    mov %rdi,%rbx
    mov %rsi,%r12
1:  mov %r12,%rdi
    mov %rbx,%rsi
    call aot_integer
    mov %rax,%r12
    dec %rbx
    jnz 1b
    mov %r12,%rax
    add $8,%rsp
    pop %r12
    pop %rbx
    ret
end aot_loop_direct

function aot_loop_indirect
    push %rbx
    push %r12
    push %r13
    mov %rdi,%rbx
    mov %rsi,%r12
1:  lea aot_integer(%rip),%rax
    lea aot_flags(%rip),%rcx
    test $1,%bl
    cmovne %rcx,%rax
    mov %r12,%rdi
    mov %rbx,%rsi
    call *%rax
    add %rax,%r12
    dec %rbx
    jnz 1b
    mov %r12,%rax
    pop %r13
    pop %r12
    pop %rbx
    ret
end aot_loop_indirect

.section .note.GNU-stack,"",@progbits
