    .syntax unified
    .arm
    .global _start
_start:
    ldr sp, =stack_top
    bl test_main
    mov r7, #1          @ Linux exit(r0)
    svc #0
    .bss
    .align 3
    .space 65536
stack_top:
