    .global _start
_start:
    movl $stack_top, %esp
    call test_main
    movl %eax, %ebx
    movl $1, %eax
    int $0x80
    .bss
    .align 16
    .space 262144
stack_top:
