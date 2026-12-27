; Boot sector that exercises the diskette adapter through INT 13h: formats
; tracks 0-1 (both sides) of drive B, writes a pattern, reads it back, and
; prints PASS or FAIL plus the BIOS status.   nasm -f bin -o floppy_test.img
        cpu 8086
        org 0x7C00
buffer  equ 0x8000
table   equ 0x7E00
        jmp short start
        nop
start:  cli
        xor ax, ax
        mov ds, ax
        mov es, ax
        mov ss, ax
        mov sp, 0x7C00
        cld
        ; like DOS, switch the BIOS's 8-sector parameter table to 9 sectors
        lds si, [0x1E*4]
        mov di, table
        mov cx, 11
        rep movsb
        mov ds, ax
        mov byte [table+4], 9
        mov word [0x1E*4], table
        mov [0x1E*4+2], ax
        sti
        xor ah, ah
        mov dl, 1
        int 0x13
        mov cx, 0x0001          ; track 0
        mov dx, 0x0001          ; head 0, drive B
.track: ; build the C,H,R,N table for this track
        mov di, buffer
        mov bl, 1
.id:    mov al, ch
        stosb
        mov al, dh
        stosb
        mov al, bl
        stosb
        mov al, 2
        stosb
        inc bl
        cmp bl, 10
        jb .id
        mov cl, 1
        mov bx, buffer
        mov ax, 0x0509
        int 0x13
        jc fail
        ; freshly formatted sectors must read back as the F6h filler
        mov ax, 0x0209
        mov bx, buffer
        int 0x13
        jc fail
        push cx
        mov di, buffer
        mov cx, 9*256
        mov ax, 0xF6F6
        repe scasw
        pop cx
        jne mismatch
        ; write a pattern, wipe the buffer, read and compare
        mov al, 0x5A
        xor al, ch
        xor al, dh
        call fill
        mov ax, 0x0309
        mov bx, buffer
        int 0x13
        jc fail
        xor al, al
        call fill
        mov ax, 0x0209
        mov bx, buffer
        int 0x13
        jc fail
        mov al, 0x5A
        xor al, ch
        xor al, dh
        mov ah, al
        push cx
        mov di, buffer
        mov cx, 9*256
        repe scasw
        pop cx
        jne mismatch
        xor dh, 1               ; other side, then next track
        jnz .track
        inc ch
        cmp ch, 2
        jb .track
        mov si, pass
        jmp short print
mismatch:
        mov ah, 0xEE
fail:   mov al, ah
        mov cl, 4
        shr al, cl
        call hex
        mov [status], al
        mov al, ah
        call hex
        mov [status+1], al
        mov si, failed
print:  lodsb
        test al, al
        jz $
        mov ah, 0x0E
        mov bx, 7
        int 0x10
        jmp short print
hex:    and al, 0x0F
        cmp al, 10
        sbb al, 0x69
        das
        ret
fill:   push cx
        mov di, buffer
        mov cx, 9*512
        rep stosb
        pop cx
        ret
pass:   db "FLOPPY PASS", 0
failed: db "FLOPPY FAIL "
status: db "00", 0
        times 510-($-$$) db 0
        dw 0xAA55
        times 368640-($-$$) db 0
