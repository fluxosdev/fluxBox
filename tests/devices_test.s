# A boot sector and what it loads, for SeaBIOS on the 486: the processor's identity, the
# PS/2 mouse through the BIOS, two keys of the 101-key keyboard, and the Sound Blaster at
# 220h with IRQ 7 and DMA channel 1. Prints what it finds; see devices_test in CMakeLists.txt.
#
# For the GNU assembler. Every address is written as a distance from `start`, so that the
# code needs no linker.
    .intel_syntax noprefix
    .code16
    .text
    .set base, 0x7C00
    .macro at reg, label
    mov \reg, base + \label - start
    .endm
    .macro print label
    at si, \label
    call puts
    .endm

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7000
    sti
    cld
    mov ax, 0x0203              # the other sectors
    mov bx, base + 512
    mov cx, 0x0002
    xor dh, dh
    int 0x13
    jnc more
    print t_disk
stop:
    hlt
    jmp stop

puts:                           # the string at SI
    lodsb
    test al, al
    jz 1f
    call putc
    jmp puts
1:  ret
putc:
    push bx
    mov ah, 0x0E
    mov bx, 7
    int 0x10
    pop bx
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

t_disk: .asciz "disk error"
    .org 510
    .word 0xAA55

more:
    # The processor.
    print t_cpu
    xor eax, eax
    cpuid
    mov [base + vendor - start], ebx
    mov [base + vendor - start + 4], edx
    mov [base + vendor - start + 8], ecx
    print vendor

    # The mouse: packets of three bytes, our handler, on.
    print t_mouse
    mov ax, 0xC205
    mov bh, 3
    int 0x15
    jc failed
    mov ax, 0xC207
    at bx, mouse
    int 0x15
    jc failed
    mov ax, 0xC200
    mov bh, 1
    int 0x15
    jc failed
    print t_ready
1:  hlt
    cmp byte ptr [base + moved - start], 0
    je 1b
    mov al, [base + status - start]
    call hex
    mov al, [base + status - start + 1]
    call hex
    mov al, [base + status - start + 2]
    call hex

    # Two keys, with the function that knows them all.
    print t_keys
    mov cx, 2
1:  mov ah, 0x10
    int 0x16
    push ax
    mov al, ah
    call hex
    pop ax
    call hex
    loop 1b

    # The Sound Blaster.
    print t_sound
    mov dx, 0x226
    mov al, 1
    out dx, al
    mov cx, 100
1:  in al, 0x61
    loop 1b
    xor al, al
    out dx, al
    call receive
    call hex                    # AA
    mov al, 0xE1
    call send
    call receive
    call hex
    call receive
    call hex
    mov word ptr [0x0F * 4], base + sound - start
    mov word ptr [0x0F * 4 + 2], 0
    in al, 0x21
    and al, 0x7F
    out 0x21, al
    mov al, 5                   # 256 bytes from 9000h by channel 1
    out 0x0A, al
    mov al, 0x49
    out 0x0B, al
    out 0x0C, al
    xor al, al
    out 0x02, al
    mov al, 0x90
    out 0x02, al
    mov al, 0xFF
    out 0x03, al
    xor al, al
    out 0x03, al
    out 0x83, al
    mov al, 1
    out 0x0A, al
    at si, playing
    mov cx, 6
1:  lodsb
    call send
    loop 1b
1:  hlt
    cmp byte ptr [base + played - start], 0
    je 1b
    print t_played

    # 440 Hz on the FM chip.
    at si, tone
    mov cx, 8
1:  lodsb
    mov dx, 0x388
    out dx, al
    in al, dx
    lodsb
    inc dx
    out dx, al
    push cx
    mov cx, 20
2:  in al, dx
    loop 2b
    pop cx
    loop 1b
    print t_done
    jmp stop

failed:
    print t_failed
    jmp stop

send:
    push ax
    mov dx, 0x22C
1:  in al, dx
    test al, al
    js 1b
    pop ax
    out dx, al
    ret
receive:
    mov dx, 0x22E
1:  in al, dx
    test al, al
    jns 1b
    mov dl, 0x2A
    in al, dx
    ret

sound:                          # IRQ 7
    push ax
    push dx
    mov dx, 0x22E
    in al, dx
    mov byte ptr cs:[base + played - start], 1
    mov al, 0x20
    out 0x20, al
    pop dx
    pop ax
    iret

mouse:                          # the BIOS has pushed the status, X, Y and a zero
    push bp
    mov bp, sp
    push ax
    mov al, [bp + 12]
    mov cs:[base + status - start], al
    mov al, [bp + 10]
    mov cs:[base + status - start + 1], al
    mov al, [bp + 8]
    mov cs:[base + status - start + 2], al
    mov byte ptr cs:[base + moved - start], 1
    pop ax
    pop bp
    retf

moved:   .byte 0
played:  .byte 0
status:  .byte 0, 0, 0
playing: .byte 0x40, 156, 0xD1, 0x14, 0xFF, 0x00
tone:    .byte 0x20, 0x21, 0x40, 0x3F, 0x23, 0x21, 0x43, 0x00, 0x63, 0xF0, 0x83, 0x0F, 0xA0, 0x44, 0xB0, 0x32
t_cpu:    .asciz "\r\nCPU "
vendor:   .fill 13, 1, 0
t_mouse:  .asciz "\r\nMOUSE"
t_ready:  .asciz " READY"
t_keys:   .asciz "\r\nKEYS"
t_sound:  .asciz "\r\nSOUND"
t_played: .asciz " PLAYED"
t_done:   .asciz "\r\nDONE"
t_failed: .asciz " FAILED"
    .org 2048
