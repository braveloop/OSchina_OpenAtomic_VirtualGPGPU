OUTPUT_ARCH(riscv)
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5);
  rodata PT_LOAD FLAGS(4);
  data PT_LOAD FLAGS(6);
}

SECTIONS
{
  . = 0x10000;
  .text : ALIGN(0x1000) {
    *(.text.start)
    *(.text .text.*)
  } :text

  . = ALIGN(0x1000);
  .rodata : {
    *(.rodata .rodata.*)
    *(.srodata .srodata.*)
  } :rodata

  . = ALIGN(0x1000);
  .data : {
    *(.data .data.*)
    *(.sdata .sdata.*)
  } :data
  .bss (NOLOAD) : {
    *(.bss .bss.*)
    *(.sbss .sbss.*)
    *(COMMON)
  } :data
  . = ALIGN(0x1000);
  PROVIDE(__user_image_end = .);

  /DISCARD/ : { *(.comment) *(.eh_frame .eh_frame.*) }
}
