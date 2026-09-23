OUTPUT_ARCH(riscv)
ENTRY(_start)

SECTIONS
{
    . = 0;
    .text : ALIGN(4) {
        KEEP(*(.text._start))
        *(.text .text.*)
    }
    .rodata : { *(.rodata .rodata.* .srodata .srodata.*) }
    .data : { *(.data .data.* .sdata .sdata.*) }
    .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) }
    .init_array : { *(.init_array .init_array.*) }
    .tdata : { *(.tdata .tdata.* .tbss .tbss.*) }
    /DISCARD/ : {
        *(.comment)
        *(.eh_frame .eh_frame.*)
        *(.gcc_except_table .gcc_except_table.*)
        *(.fini_array .fini_array.*)
        *(.ctors .ctors.*)
        *(.dtors .dtors.*)
        *(.riscv.attributes)
    }
    ASSERT(_start == 0, "device kernel entry must be zero")
    ASSERT(SIZEOF(.text) > 0, "device kernel must not be empty")
    ASSERT((SIZEOF(.text) + SIZEOF(.rodata)) <= 4096,
           "device kernel exceeds one GPUVM page")
    ASSERT(SIZEOF(.data) == 0 && SIZEOF(.bss) == 0,
           "device kernel contains writable static storage")
    ASSERT(SIZEOF(.init_array) == 0,
           "device kernel contains static initialization")
    ASSERT(SIZEOF(.tdata) == 0, "device kernel contains TLS")
}
