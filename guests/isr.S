# Interrupt entry stubs, 16 bytes apart, one for each of vectors 0-63.
    .code32
    .text
    .globl isr_stubs, isr_spurious
    .balign 16
isr_stubs:
    .set vec, 0
    .rept 64
    .balign 16
    # The CPU pushes an error code for these; push a dummy for the others.
    .if (vec == 8) || ((vec >= 10) && (vec <= 14)) || (vec == 17) || (vec == 21) || (vec == 29) || (vec == 30)
    .else
    pushl $0
    .endif
    pushl $vec
    jmp isr_common
    .set vec, vec + 1
    .endr

isr_common:
    pushal
    cld
    pushl %esp              # IsrFrame*
    call isr_dispatch
    addl $4, %esp
    popal
    addl $8, %esp           # vector and error code
    iret

isr_spurious:               # spurious APIC interrupts get no EOI
    iret
