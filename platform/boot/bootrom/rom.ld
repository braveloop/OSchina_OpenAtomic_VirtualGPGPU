OUTPUT_ARCH(riscv)
ENTRY(_start)
SECTIONS {
    . = 0x87000000;
    .text : { KEEP(*(.text.entry)) *(.text*) }
    .rodata : { *(.rodata*) *(.srodata*) }
    . = ALIGN(4096);
    .data : { *(.data*) *(.sdata*) }
    .bss (NOLOAD) : { *(.bss*) *(.sbss*) *(COMMON) }
    . = ALIGN(16) + 0x20000;
    __stack_top = .;
    ASSERT(. < 0x88000000, "BROM scratch memory overflow")
}
