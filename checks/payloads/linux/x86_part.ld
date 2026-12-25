/* Both parts are position independent, so link them at 0. The tables -pie
   makes come before .bss, which the flat binary must not contain. */

PHDRS
{
    text PT_LOAD FLAGS(0x05);
    data PT_LOAD FLAGS(0x06);
    dynamic PT_DYNAMIC FLAGS(0x06);
}

SECTIONS
{
    . = PART_BASE;
    .text : {
        *(.entry)
        *(.text .text.*)
    } :text
    .rodata : { *(.rodata .rodata.*) }
    .dynsym : { *(.dynsym) }
    .dynstr : { *(.dynstr) }
    .gnu.hash : { *(.gnu.hash) }
    .hash : { *(.hash) }
    .data : { *(.data .data.*) } :data
    .got : { *(.got) }
    .got.plt : { *(.got.plt) }
    .dynamic : { *(.dynamic) } :data :dynamic
    .bss : { *(.bss .bss.*) *(COMMON) } :data

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
        *(.comment)
        *(.interp)
    }
}
