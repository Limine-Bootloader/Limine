; A boot record that gives the BIOS a quirk and then boots the second disk's MBR
; in its place. One of these defines picks the quirk:
;   E820_MAP: INT 15h AX=E820h gives a map of 512MiB whose main entry ends off
;     a page boundary.
;   FREE_KIB: the free base memory size at 40:13h is lowered to it, and an INT
;     13h handler lies where that memory ends, as an option ROM would have it.
;     With 0, a size no BIOS gives, there is no handler.

bits 16
org 0x600

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7c00
    ; Out of the way of the MBR it loads.
    mov si, 0x7c00
    mov di, 0x600
    mov cx, 256
    cld
    rep movsw
    jmp 0:relocated

relocated:
%ifdef E820_MAP
    mov eax, [0x15 * 4]
    mov [old_int], eax
    mov word [0x15 * 4], int15
    mov word [0x15 * 4 + 2], 0
%endif
%ifdef FREE_KIB
    mov word [0x413], FREE_KIB
%if FREE_KIB != 0
    mov eax, [0x13 * 4]
    mov [old_int], eax
    mov ax, FREE_KIB * 1024 / 16
    mov es, ax
    xor di, di
    mov si, int13
    mov cx, old_int + 4 - int13
    rep movsb
    mov word [0x13 * 4], 0
    mov [0x13 * 4 + 2], ax
    xor ax, ax
    mov es, ax
%endif
%endif
    sti

    mov si, dap
    mov dl, 0x81
    mov ah, 0x42
    int 0x13
    jc fail
    mov si, s_boot
    call puts
    mov dl, 0x81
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

%ifdef E820_MAP
int15:
    cmp ax, 0xe820
    je .map
    jmp far [cs:old_int]
.map:
    push si
    push di
    push ds
    push cs
    pop ds
    imul si, bx, 20
    add si, map
    mov cx, 10
    cld
    rep movsw
    pop ds
    pop di
    pop si
    inc bx
    cmp bx, (map_end - map) / 20
    jb .more
    xor ebx, ebx
.more:
    mov eax, 0x534d4150
    mov ecx, 20
    ; CF in the FLAGS image the IRET pops.
    push bp
    mov bp, sp
    and byte [bp + 6], ~1
    pop bp
    iret

%macro entry 3
    dq %1, %2 - %1
    dd %3
%endmacro

map:
    entry 0, 0x9fc00, 1
    entry 0x9fc00, 0xa0000, 2
    entry 0xf0000, 0x100000, 2
    entry 0x100000, 0x1ffdfc00, 1
    entry 0x1ffdfc00, 0x20000000, 2
    entry 0xfffc0000, 0x100000000, 2
map_end:
%endif

%ifdef FREE_KIB
int13:
    jmp far [cs:old_int - int13]
%endif

old_int: dd 0

dap:
    db 0x10, 0
    dw 1
    dw 0x7c00, 0
    dq 0

s_boot: db "Quirk in place before Limine", 10, 0
s_fail: db "Quirk boot record: disk read failed", 10, 0

times 440-($-$$) db 0
times 510-($-$$) db 0
dw 0xaa55
