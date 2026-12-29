# Entry from Virtual Will: 32-bit protected mode, paging off, interrupts off,
# EBX = RAM bytes. Calls int guest_main(uint32_t ram_bytes) and exits with its result.
    .code32
    .section .text.start, "x"
    .globl start
start:
    cli
    cld
    movl $stack_top, %esp
    movl $bss_start, %edi
    movl $bss_end, %ecx
    subl %edi, %ecx
    xorl %eax, %eax
    rep stosb               # the stack is in .bss but still unused here
    pushl %ebx
    call guest_main
    outb %al, $0xF4         # debug exit
    # Still running, so debug exit is broken. Triple fault rather than hang.
    lidt null_idt
    ud2
null_idt:
    .word 0
    .long 0

    .bss
    .balign 16
    .space 16384
stack_top:
