/* Flat image at 1 MiB, entered at its first byte. .bss is not in the file;
   start.S clears it. The RAM test uses memory from 2 MiB up. */
OUTPUT_FORMAT(pei-i386)
SECTIONS
{
    . = 0x100000;
    .text : { *(.text.start) *(.text*) *(.rdata*) *(.data*) . = ALIGN(16); }
    . = ALIGN(4096);
    bss_start = .;
    .bss : { *(.bss*) *(COMMON) }
    bss_end = .;
    .ctors : { *(.ctors*) *(.init_array*) }
    /DISCARD/ : { *(*) }
}
ASSERT(start == 0x100000, "entry point is not the first byte")
ASSERT(bss_end <= 0x200000, "image overlaps the RAM test area")
ASSERT(SIZEOF(.ctors) == 0, "static constructors would never run")
