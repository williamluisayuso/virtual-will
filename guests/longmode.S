# void long_mode_run(LongModeArgs*): goes to 64-bit mode, computes, comes back.
# The struct layout is in longmode.h. Interrupts must be off (the IDT is 32-bit).
    .code32
    .text
    .globl long_mode_run
long_mode_run:
    pushl %ebp
    pushl %ebx
    pushl %esi
    pushl %edi
    movl 20(%esp), %edi

    movl %cr4, %eax
    orl $0x20, %eax             # PAE
    movl %eax, %cr4
    movl 0(%edi), %eax
    movl %eax, %cr3
    movl $0xC0000080, %ecx      # EFER
    rdmsr
    orl $0x100, %eax            # LME
    wrmsr
    movl %cr0, %eax
    orl $0x80000000, %eax       # PG: long mode becomes active
    movl %eax, %cr0
    ljmp $0x08, $in_64

    .code64
in_64:
    movl %edi, %edi             # upper halves are undefined after the switch
    movl %esp, %esp
    movl $0xC0000080, %ecx
    rdmsr
    movl %eax, 4(%rdi)          # efer: LMA should be set

    movq 8(%rdi), %r8           # a
    movq 16(%rdi), %r15         # b
    movq %r8, %rax
    mulq %r15
    movq %rax, 24(%rdi)         # low half of a * b
    movq %rdx, 32(%rdi)         # high half
    pushq %r8                   # 64-bit stack operations
    addq %r15, (%rsp)
    popq %r9
    rolq $17, %r9
    movq %r9, 40(%rdi)          # rol(a + b, 17)

    movl 48(%rdi), %esi         # an MMIO address, read through the page tables
    movl (%rsi), %eax
    movl %eax, 52(%rdi)

    movl $back_in_32, %eax
    pushq $0x10
    pushq %rax
    lretq

    .code32
back_in_32:
    movl $0x18, %eax
    movl %eax, %ds
    movl %eax, %es
    movl %eax, %ss
    movl %cr0, %eax
    andl $0x7FFFFFFF, %eax
    movl %eax, %cr0
    movl $0xC0000080, %ecx
    rdmsr
    andl $0xFFFFFEFF, %eax
    wrmsr
    movl %cr4, %eax
    andl $0xFFFFFFDF, %eax
    movl %eax, %cr4
    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret
