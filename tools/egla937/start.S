.section .text.start,"ax"
.global _start
_start:
    b go
    .long 0
    .ascii "HOMEBREW"
    .ascii "NRO0"
    .long 0
    .long image_size
    .long 0
    .long 0, text_size
    .long text_size, 0x1000
    .long text_size + 0x1000, 0x5000
    .long 0
    .org _start + 0x80
go:
    adrp x0, report
    add x0, x0, :lo12:report
    bl guest_main
    svc #0x07
1:  b 1b
.section .data.report,"aw"
.balign 4096
.global report
report: .space 0x5000
.section .rodata
.balign 4096
.space 0x1000
