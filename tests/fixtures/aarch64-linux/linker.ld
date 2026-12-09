OUTPUT_ARCH(aarch64)
ENTRY(_start)
PHDRS { text PT_LOAD FILEHDR PHDRS FLAGS(5); }
SECTIONS {
    . = 0x400000 + SIZEOF_HEADERS;
    .text : { *(.text*) } :text
    .rodata : { *(.rodata*) } :text
    /DISCARD/ : { *(.comment*) *(.note*) *(.eh_frame*) }
}
