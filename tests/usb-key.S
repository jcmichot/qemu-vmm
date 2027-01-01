/* Isolated nested test only. Accept a synthetic 'k' via BIOS keyboard
 * service and report success on COM1. Never print other keystrokes. */
.code16
.globl _start
_start:
    cli
    xor %ax,%ax
    mov %ax,%ss
    mov $0x7c00,%sp
    sti
    mov $0x3f8,%dx
    mov $87,%al
    out %al,%dx
wait_key:
    xor %ah,%ah
    int $0x16
    cmp $107,%al
    jne wait_key
    mov $0x3f8,%dx
    mov $75,%al
    out %al,%dx
    mov $0x604,%dx
    mov $0x2000,%ax
    out %ax,%dx
idle:
    hlt
    jmp idle
.org 510
.word 0xaa55
