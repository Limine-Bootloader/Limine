PHDRS
{
    text PT_LOAD FLAGS(0x05);
    data PT_LOAD FLAGS(0x06);
}

SECTIONS
{
    . = 0;
    .head : { KEEP(*(.head)) } :text
    .text : { *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) *(.srodata .srodata.*) }
    .data : { *(.data .data.*) *(.sdata .sdata.*) } :data
    .got : { *(.got) }
    .got.plt : { *(.got.plt) }
    .bss : {
        __bss_start = .;
        *(.bss .bss.*)
        *(.sbss .sbss.*)
        *(COMMON)
        __bss_end = .;
        . = ALIGN(16);
        . += 65536;
        stack_top = .;
    }
    _end = .;
    _image_size = _end;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
        *(.comment)
        *(.riscv.attributes)
        *(.ARM.attributes)
    }
}
