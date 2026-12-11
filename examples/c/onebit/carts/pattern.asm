; ONE-BIT demo: animate a 1-bit XOR pattern over the framebuffer.
; The pointer walks 0x2000..0x3fff, one pixel at a time.

start:
        LDAI $20
        STA PTRH
        LDAI $00
        STA PTRL
fill:
        LDA PTRL
        XOR PTRH
        XOR phase
        STP
        INCP
        LDA PTRH
        XOR endhi
        JZ frame
        JMP fill
frame:
        IN INP
        XOR one
        XOR phase
        STA phase
        JMP start

phase:  .byte 0
one:    .byte 1
endhi:  .byte $40
