SECTIONS { . = 0; .text : { *s.o(.text*) *(.text*) *(.rodata*) *(.data*) } /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) } }
