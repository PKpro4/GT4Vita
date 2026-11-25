    .text
    .globl port_missing
port_missing:
    pop     %eax
    sub     $5, %eax
    push    %eax
    call    port_missing_hit
    add     $4, %esp
    xor     %eax, %eax
    ret
