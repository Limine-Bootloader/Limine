; A network boot program that boots the one appended to it in its place, after
; giving the PXE stack the quirk that one of these defines picks:
;   LOWERED: 40:13h is lowered to the size that the check puts at offset 1022.
;   LOWER_HALVES: API calls destroy the upper halves of the 32-bit registers.
;   NO_REPLY: PXENV_GET_CACHED_INFO has no reply of a boot server.

bits 16
org 0x600

SIZE equ 1024

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7c00
    ; Out of the way of the program it boots.
    mov si, 0x7c00
    mov di, 0x600
    mov cx, SIZE / 2
    cld
    rep movsw
    jmp 0:relocated

relocated:
    mov si, 0x7c00 + SIZE
    mov di, 0x7c00
    mov cx, (0x10000 - 0x7c00 - SIZE) / 2
    rep movsw
    sti

    ; The installation check gives PXENV+, and that !PXE (PXE 2.1, 3.1.1).
    mov ax, 0x5650
    int 0x1a
    cmp ax, 0x564e
    jne fail
    les bx, [es:bx + 0x28]
    cmp dword [es:bx], '!PXE'
    jne fail

    ; Take the place of EntryPointSP, and make up for it in the checksum.
    mov eax, [es:bx + 0x10]
    mov [old_entry], eax
    mov dword [es:bx + 0x10], entry
    mov byte [es:bx + 5], 0
    movzx cx, byte [es:bx + 4]
    mov si, bx
    xor al, al
.sum:
    add al, [es:si]
    inc si
    loop .sum
    neg al
    mov [es:bx + 5], al

%ifdef LOWERED
    mov ax, [free_kib]
    mov [0x413], ax
%endif

    mov si, s_boot
    call puts
    jmp 0:0x7c00

fail:
    mov si, s_fail
    call puts
.halt:
    cli
    hlt
    jmp .halt

puts:
    lodsb
    test al, al
    jz .done
    out 0xe9, al
    jmp puts
.done:
    ret

; The stack holds the opcode, and the offset and segment of its parameters.
entry:
%ifdef LOWERED
    jmp far [cs:old_entry]
%endif
%ifdef LOWER_HALVES
    push bp
    mov bp, sp
    push word [bp + 10]
    push word [bp + 8]
    push word [bp + 6]
    call far [cs:old_entry]
    add sp, 6
    pop bp
    or eax, 0xdead0000
    or ebx, 0xdead0000
    or ecx, 0xdead0000
    or edx, 0xdead0000
    or esi, 0xdead0000
    or edi, 0xdead0000
    or ebp, 0xdead0000
    or esp, 0xdead0000
    retf
%endif
%ifdef NO_REPLY
    push bp
    mov bp, sp
    push es
    push bx
    les bx, [bp + 8]
    cmp word [bp + 6], 0x71
    jne .pass
    cmp word [es:bx + 2], 3
    jne .pass
    mov ax, 1
    mov [es:bx], ax
    pop bx
    pop es
    pop bp
    retf
.pass:
    pop bx
    pop es
    pop bp
    jmp far [cs:old_entry]
%endif

old_entry: dd 0

s_boot: db "Quirk in place before Limine", 10, 0
s_fail: db "Quirk boot program: no !PXE structure", 10, 0

times SIZE-2-($-$$) db 0
free_kib: dw 0
