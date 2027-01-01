/* Disposable BIOS disk only. Mark its first sector before issuing CF9. */
.code16
.globl _start
_start:
    cli
    xor %ax,%ax
    mov %ax,%ss
    mov $0x7c00,%sp
    mov %ax,%ds
    mov %ax,%es
    sti
    cmpb $1,marker
    je second
    movb $1,marker
    mov $0x7c00,%bx
    mov $0x0301,%ax
    mov $1,%cx
    xor %dh,%dh
    int $0x13
    jc fail
    mov $0x3f8,%dx
    mov $65,%al
    out %al,%dx
    mov $0xcf9,%dx
    mov $6,%al
    out %al,%dx
    jmp idle
second:
    mov $66,%al
    jmp finish
fail:
    mov $69,%al
finish:
    mov $0x3f8,%dx
    out %al,%dx
    mov $0x604,%dx
    mov $0x2000,%ax
    out %ax,%dx
idle:
    hlt
    jmp idle
marker: .byte 0
.org 510
.word 0xaa55
