# A bootable CD for SeaBIOS, and in the section .data a square wave for a sound track after it. Reads
# through the BIOS and with commands of its own to the drive at 170h with IRQ 15, plays the
# sound and then says what becomes of the disc; see cdrom_test in CMakeLists.txt.
#
# For the GNU assembler. Every address is written as a distance from `code`, so that it
# needs no linker.
    .intel_syntax noprefix
    .code16
    .text
    .set base, 0x7C00
    .set buffer, 0x9000
    .macro at reg, label
    mov \reg, base + \label - code
    .endm
    .macro print label
    at si, \label
    call puts
    .endm
    .macro send label
    at si, \label
    call packet
    .endm

    .org 16 * 2048              # the volume descriptors: primary, El Torito, end
    .ascii "\001CD001\001"
    .org 17 * 2048
    .ascii "\000CD001\001EL TORITO SPECIFICATION"
    .org 17 * 2048 + 0x47
    .long 19
    .org 18 * 2048
    .ascii "\377CD001\001"
    .org 19 * 2048              # the boot catalogue: validation, and an entry without emulation
    .byte 1, 0, 0, 0
    .fill 24, 1, 0
    .word 0x55AA, 0xAA55
    .byte 0x88, 0, 0, 0, 0, 0
    .word 8                     # sectors of 512 bytes
    .long 20

    .org 20 * 2048
code:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7000
    sti
    cld
    mov [base + drive - code], dl

    # One sector through the BIOS.
    print t_bios
    at si, request
    mov ah, 0x42
    int 0x13
    jc failed
    mov si, buffer
    call puts

    # Two sectors with a command of our own, a block and an interrupt for each.
    mov word ptr [0x77 * 4], base + interrupt - code
    mov word ptr [0x77 * 4 + 2], 0
    in al, 0xA1
    and al, 0x7F
    out 0xA1, al
    in al, 0x21
    and al, 0xFB
    out 0x21, al
    print t_packet
    send read
    call block
    call puts
    call wait
    call block
    call puts
    call wait
    mov al, [base + status - code]
    call hex                    # 50: done
    mov dx, 0x172
    in al, dx
    call hex                    # 03: a status, for the host

    # Where the second track and the end of the disc are, and the sound between them.
    print t_play
    send toc
    call block
    mov ax, [si + 8]
    mov [base + play - code + 2], ax
    mov ax, [si + 10]
    mov [base + play - code + 4], ax
    call hex                    # 00 1B
    mov al, ah
    call hex
    mov ax, [si + 18]
    xchg al, ah
    sub ax, 27
    xchg al, ah
    mov [base + play - code + 7], ax
    call wait
    send play
    mov al, [base + status - code]
    call hex
    mov word ptr [base + last - code], 0

    # The disc: is there one, and is it the same?
    print t_disc
1:  send ready
    xor ax, ax
    test byte ptr [base + status - code], 1
    jz 2f
    send sense
    call block
    mov al, [si + 2]
    mov ah, [si + 12]
    push ax
    call wait
    pop ax
2:  cmp ax, [base + last - code]
    je 1b
    mov [base + last - code], ax
    call hex
    mov al, ah
    call hex
    jmp 1b

failed:
    print t_failed
1:  hlt
    jmp 1b

packet:                         # sends the command at SI and waits for the answer
    mov dx, 0x174
    xor al, al
    out dx, al
    inc dx
    mov al, 0x08                # blocks of 2048 bytes
    out dx, al
    mov dl, 0x77
    mov al, 0xA0
    out dx, al
1:  in al, dx
    and al, 0x88
    cmp al, 0x08
    jne 1b
    mov dl, 0x70
    mov cx, 6
    rep outsw
wait:
    hlt                         # the timer ends this, too
    cmp byte ptr [base + arrived - code], 0
    je wait
    mov byte ptr [base + arrived - code], 0
    ret

block:                          # what the drive has for us, to SI
    mov dx, 0x175
    in al, dx
    mov ah, al
    dec dx
    in al, dx
    mov cx, ax
    shr cx, 1
    mov dl, 0x70
    mov di, buffer
    mov si, di
    rep insw
    ret

interrupt:
    push ax
    push dx
    mov dx, 0x177
    in al, dx
    mov cs:[base + status - code], al
    mov byte ptr cs:[base + arrived - code], 1
    mov al, 0x20
    out 0xA0, al
    out 0x20, al
    pop dx
    pop ax
    iret

puts:                           # the string at SI
    lodsb
    test al, al
    jz 1f
    call putc
    jmp puts
1:  ret
putc:
    push ax
    push bx
    mov ah, 0x0E
    mov bx, 7
    int 0x10
    pop bx
    pop ax
    ret
hex:                            # AL, with a space before it
    push ax
    mov al, ' '
    call putc
    pop ax
    push ax
    shr al, 4
    call digit
    pop ax
    push ax
    and al, 15
    call digit
    pop ax
    ret
digit:
    cmp al, 10
    jb 1f
    add al, 7
1:  add al, '0'
    jmp putc

drive:   .byte 0
status:  .byte 0
arrived: .byte 0
last:    .word 0
request: .byte 16, 0
         .word 1, buffer, 0
         .quad 24
read:    .byte 0x28, 0, 0, 0, 0, 25, 0, 0, 2, 0, 0, 0
toc:     .byte 0x43, 0, 0, 0, 0, 0, 2, 0, 20, 0, 0, 0
play:    .byte 0x45, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
ready:   .fill 12, 1, 0
sense:   .byte 0x03, 0, 0, 0, 18, 0, 0, 0, 0, 0, 0, 0
t_bios:   .asciz "\r\nREAD "
t_packet: .asciz "\r\nREAD "
t_play:   .asciz "\r\nPLAY"
t_disc:   .asciz "\r\nDISC"
t_failed: .asciz "FAILED"

    .org 24 * 2048
    .asciz "BY BIOS"
    .org 25 * 2048
    .asciz "BY PACKET"
    .org 26 * 2048
    .asciz ", NEXT"
    .org 27 * 2048

    .data
    .rept 4000                  # eight seconds of 501 Hz
    .fill 44, 4, 0x30003000
    .fill 44, 4, 0xD000D000
    .endr
