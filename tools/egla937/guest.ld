SECTIONS {
  . = 0;
  .text : { *(.text.start) *(.text*) . = ALIGN(0x1000); }
  text_size = .;
  .rodata : { *(.rodata*) . = ALIGN(0x1000); }
  ASSERT(. == text_size + 0x1000, "rodata must be one page")
  .data : { *(.data.report) *(.data*) *(.bss*) }
  . = ALIGN(0x1000);
  image_size = .;
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.ARM*) }
}
