ENTRY(_start)
SECTIONS { . = 0x10000; .text : { *(.text*) *(.rodata*) } .data : { *(.data*) *(.init_array*) } .bss : { *(.bss*) *(COMMON) } /DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes) *(.comment) } }
