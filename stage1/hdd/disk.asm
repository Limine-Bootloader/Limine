; *****************************
;     Reads bytes from disk
; *****************************

; IN:
; EAX = Start address to load low 32
; EBP = Start address to load high 32
; DL = Drive number
; ES = Buffer segment
; BX = Buffer offset

; OUT:
; Carry if error

read_sectors:
    pusha

    mov si, .da_struct

    mov dword [si],    0x00010010
    mov word  [si+4],  bx
    mov word  [si+6],  es

    push dx
    push si

    push eax
    push ebp

    ; Get bytes per sector
    mov ah, 0x48
    mov si, .drive_params
    mov word [si], 30       ; buf_size
    mov word [si+2], 0      ; PhoenixBIOS 4.0 R6.0 fails AH=48h unless it is clear
    int 0x13
    jc .fail
    movzx ebp, word [si+24] ; bytes_per_sect

    ; A zero faults the divides below, and only a power of two from 512 to 4096
    ; divides the byte offsets the installer writes. Distrust anything else.
    lea ax, [bp-1]
    test ax, bp
    jnz .bad_size
    test bp, 0x1e00
    jnz .got_size
  .bad_size:
    mov bp, 512
  .got_size:

    ; Some BIOSes clear CX in AH=48h. Count sectors from the last byte
    ; of stage 2's load area so that a partial sector counts too.
    mov ax, STAGE2_LOAD_MAX - 1
    xor dx, dx
    div bp
    xchg ax, cx
    inc cx

    pop edx
    pop eax

    pop si

    ; EDX:EAX byte address to 64-bit LBA sector
    push eax
    xchg eax, edx
    xor edx, edx
    div ebp
    xchg ebx, eax
    pop eax
    div ebp
    mov dword [si+8],  eax
    mov dword [si+12], ebx

    pop dx

  .loop:
    mov ah, 0x42

    push cx
    clc
    int 0x13
    pop cx
    jc .done

    add word  [si+4], bp
    add dword [si+8], 1
    adc dword [si+12], 0

    loop .loop

    jmp short .done

  .fail:
    add sp, 12
    stc
  .done:
    popa
    ret

  .da_struct:    equ 0x8000
  .drive_params: equ 0x8010
