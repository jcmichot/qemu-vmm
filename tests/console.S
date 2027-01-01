/* A tiny real-mode serial echo guest for detached-console lifecycle tests.
 * Build: as --32 -o console.o console.S && ld -m elf_i386 -Ttext 0x7c00
 *        --oformat binary -o console.raw console.o
 */
.code16
.global _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %ss
    movw $0x7c00, %sp
    /* COM1, 115200 baud, 8N1 */
    movw $0x3fb, %dx
    movb $0x80, %al
    outb %al, %dx
    movw $0x3f8, %dx
    movb $1, %al
    outb %al, %dx
    incw %dx
    xorb %al, %al
    outb %al, %dx
    movw $0x3fb, %dx
    movb $3, %al
    outb %al, %dx
    movw $message, %si
next:
    lodsb
    testb %al, %al
    jz receive
    call send
    jmp next
receive:
    movw $0x3fd, %dx
    inb %dx, %al
    testb $1, %al
    jz receive
    movw $0x3f8, %dx
    inb %dx, %al
    call send
    jmp receive
send:
    pushw %ax
wait_tx:
    movw $0x3fd, %dx
    inb %dx, %al
    testb $0x20, %al
    jz wait_tx
    popw %ax
    movw $0x3f8, %dx
    outb %al, %dx
    ret
message:
    .asciz "CONSOLE-READY\r\n"
.org 510
.word 0xaa55
