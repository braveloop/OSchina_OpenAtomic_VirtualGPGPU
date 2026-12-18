OUTPUT_ARCH(riscv)
SECTIONS {
    . = LOAD_ADDRESS;
    .text : { KEEP(*(.entry)) *(.text*) }
    .rodata : { *(.rodata*) *(.srodata*) }
    .data : { *(.data*) *(.sdata*) }
    .bss : { *(.bss*) *(.sbss*) *(COMMON) }
    ASSERT(SIZEOF(.bss) == 0, "early stages must not use BSS")
}
