    .syntax unified
    .arm
    .global _start
_start:
    ldr sp, =stack_top
    bl test_main
    mov r7, #1
    svc #0
    .bss
    .align 3
    .space 262144
stack_top:
