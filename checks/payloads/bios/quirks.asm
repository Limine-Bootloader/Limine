; A boot record that boots the second disk's MBR in its place, or with FROM_CD
; the first CD's boot image, after giving the BIOS the quirk that one of these
; defines picks:
;   BAD_EDID: the EDID that VBE/DDC gives has a wrong checksum.
;   BASE_EDID: VBE/DDC gives the base EDID block whichever is asked for.
;   CLEAR_CX: INT 13h clears CX on return from the function given in AH.
;   CLOCK_BUSY: of the calls of INT 1Ah AH=02h and AH=04h, CLOCK_BUSY_CALLS in
;     a row fail, from that one on, as while the clock is being updated.
;   E820_MAP: INT 15h AX=E820h gives a map of 512MiB whose main entry ends off
;     a page boundary.
;   FREE_KIB: the free base memory size at 40:13h is lowered to it, and an INT
;     13h handler lies where that memory ends, as an option ROM would have it.
;     With 0, for a BIOS that gives no size, there is no handler.
;   GOOD_READS: past that many extended reads, each one more fails unless a
;     reset came right before it. With MAX_SECTORS, those of more sectors than
;     that fail even so.
;   KEYBOARD_OFF: the keyboard interface is left disabled.
;   LOWERED: 40:13h is lowered to the size that the check puts at offset 438,
;     by an option ROM that is done with the memory.
;   LOWER_HALVES: INT 13h destroys the upper halves of the 32-bit registers.
;   ODD_PITCH: the rows of VBE modes are 2 bytes longer, or 32 at 24 bits per
;     pixel, and so no longer a whole number of pixels.
;   PLAIN_CD: INT 13h AH=48h gives the first CD as a fixed disk.
;   NO_SERIAL: the BIOS data area names no serial port.
;   MEDIUM_SIZE: with 0, INT 13h AH=48h gives no size for the third disk, and
;     with anything else, one that is that many sectors too large. A read of it
;     that fails puts a "!" on the debug console.
;   NO_1024: the VBE modes 1024 pixels wide have no framebuffer address, though
;     their attributes promise one.

bits 16
org 0x600

%ifdef FROM_CD
; What SeaBIOS numbers the first CD.
BOOT_DRIVE equ 0xe0
%else
BOOT_DRIVE equ 0x81
%endif

; Point an interrupt at a handler, keeping the vector it had in old_int.
%macro hook 2
    mov eax, [%1 * 4]
    mov [old_int], eax
    mov word [%1 * 4], %2
    mov word [%1 * 4 + 2], 0
%endmacro

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7c00
    ; Out of the way of the boot sector it loads.
    mov si, 0x7c00
    mov di, 0x600
    mov cx, 256
    cld
    rep movsw
    jmp 0:relocated

relocated:
    sti
%ifdef FROM_CD
    ; El Torito's boot record gives the boot catalogue, which gives the image.
    mov eax, 17
    call read
    mov eax, [0x7c00 + 0x47]
    call read
    mov eax, [0x7c00 + 0x20 + 8]
%else
    xor eax, eax
%endif
    call read

    cli
%ifdef CLOCK_BUSY
    hook 0x1a, int1a
%endif
%ifdef E820_MAP
    hook 0x15, int15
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
%ifdef KEYBOARD_OFF
    mov al, 0xad
    out 0x64, al
%endif
%ifdef LOWERED
    mov ax, [free_kib]
    mov [0x413], ax
%endif
%ifdef NO_SERIAL
    mov word [0x400], 0
%endif
%ifdef GOOD_READS
    hook 0x13, int13
%endif
%ifdef CLEAR_CX
    hook 0x13, int13
%endif
%ifdef LOWER_HALVES
    hook 0x13, int13
%endif
%ifdef PLAIN_CD
    hook 0x13, int13
%endif
%ifdef MEDIUM_SIZE
    hook 0x13, int13
%endif
%ifdef NO_1024
    hook 0x10, int10
%endif
%ifdef BAD_EDID
    hook 0x10, int10
%endif
%ifdef BASE_EDID
    hook 0x10, int10
%endif
%ifdef ODD_PITCH
    hook 0x10, int10
%endif
    sti

    mov si, s_boot
    call puts
    mov dl, BOOT_DRIVE
    jmp 0:0x7c00

; Read the boot drive's sector EAX to 0:7c00.
read:
    mov [dap.lba], eax
    mov si, dap
    mov dl, BOOT_DRIVE
    mov ah, 0x42
    int 0x13
    jc fail
    ret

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

%ifdef CLOCK_BUSY
int1a:
    cmp ah, 0x02
    je .clock
    cmp ah, 0x04
    je .clock
    jmp far [cs:old_int]
.clock:
    cmp word [cs:good_clock_reads], 0
    je .busy
    dec word [cs:good_clock_reads]
    jmp far [cs:old_int]
.busy:
    cmp word [cs:bad_clock_reads], 0
    je .pass
    dec word [cs:bad_clock_reads]
    sti
    stc
    retf 2
.pass:
    jmp far [cs:old_int]

good_clock_reads: dw CLOCK_BUSY - 1
bad_clock_reads: dw CLOCK_BUSY_CALLS
%endif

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

%ifdef GOOD_READS
int13:
    cmp ah, 0x42
    je .read
    test ah, ah
    jnz .pass
    mov byte [cs:ready], 1
.pass:
    jmp far [cs:old_int]
.read:
    cmp word [cs:good_reads], 0
    je .bad
    dec word [cs:good_reads]
    jmp .pass
.bad:
%ifdef MAX_SECTORS
    cmp word [si + 2], MAX_SECTORS
    ja .fail
%endif
    cmp byte [cs:ready], 0
    je .fail
    mov byte [cs:ready], 0
    jmp .pass
.fail:
    ; Drive not ready, and none of the sectors read.
    mov ah, 0xaa
    mov word [si + 2], 0
    sti
    stc
    retf 2

good_reads: dw GOOD_READS
ready: db 0
%endif

%ifdef CLEAR_CX
int13:
    cmp ah, CLEAR_CX
    je .clear
    jmp far [cs:old_int]
.clear:
    pushf
    call far [cs:old_int]
    mov cx, 0
    sti
    retf 2
%endif

%ifdef LOWER_HALVES
int13:
    pushf
    call far [cs:old_int]
    pushf
    or eax, 0xdead0000
    or ebx, 0xdead0000
    or ecx, 0xdead0000
    or edx, 0xdead0000
    or esi, 0xdead0000
    or edi, 0xdead0000
    or ebp, 0xdead0000
    or esp, 0xdead0000
    popf
    sti
    retf 2
%endif

%ifdef PLAIN_CD
int13:
    cmp ah, 0x48
    jne .pass
    cmp dl, 0xe0
    je .plain
.pass:
    jmp far [cs:old_int]
.plain:
    pushf
    call far [cs:old_int]
    ; The information flags, and the pointer to the device parameters.
    mov word [si + 2], 0
    mov dword [si + 0x1a], 0xffffffff
    iret
%endif

%ifdef NO_1024
int10:
    cmp ax, 0x4f01
    je .mode_info
    jmp far [cs:old_int]
.mode_info:
    pushf
    call far [cs:old_int]
    cmp word [es:di + 0x12], 1024
    jne .done
    mov dword [es:di + 0x28], 0
.done:
    iret
%endif

%ifdef MEDIUM_SIZE
int13:
    cmp dl, 0x82
    jne .pass
    cmp ah, 0x42
    je .read
    cmp ah, 0x48
    je .parameters
.pass:
    jmp far [cs:old_int]
.read:
    pushf
    call far [cs:old_int]
    jnc .done
    push ax
    mov al, '!'
    out 0xe9, al
    pop ax
.done:
    sti
    retf 2
.parameters:
    pushf
    call far [cs:old_int]
%if MEDIUM_SIZE = 0
    mov dword [si + 0x10], 0
%else
    add dword [si + 0x10], MEDIUM_SIZE
%endif
    iret
%endif

%ifdef ODD_PITCH
int10:
    cmp ax, 0x4f01
    je .mode_info
    jmp far [cs:old_int]
.mode_info:
    pushf
    call far [cs:old_int]
    push bx
    mov bx, 2
    cmp byte [es:di + 0x19], 24
    jne .add
    mov bx, 32
.add:
    ; BytesPerScanLine and LinBytesPerScanLine.
    add [es:di + 0x10], bx
    add [es:di + 0x32], bx
    pop bx
    iret
%endif

%ifdef BAD_EDID
int10:
    cmp ax, 0x4f15
    jne .pass
    cmp bl, 0x01
    je .read_edid
.pass:
    jmp far [cs:old_int]
.read_edid:
    pushf
    call far [cs:old_int]
    inc byte [es:di + 127]
    iret
%endif

%ifdef BASE_EDID
int10:
    cmp ax, 0x4f15
    jne .pass
    xor dx, dx
.pass:
    jmp far [cs:old_int]
%endif

old_int: dd 0

dap:
    db 0x10, 0
    dw 1
    dw 0x7c00, 0
.lba:
    dq 0

s_boot: db "Quirk in place before Limine", 10, 0
s_fail: db "Quirk boot record: disk read failed", 10, 0

times 438-($-$$) db 0
free_kib: dw 0
times 510-($-$$) db 0
dw 0xaa55
