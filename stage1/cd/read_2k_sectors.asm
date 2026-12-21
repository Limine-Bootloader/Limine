bits 16

; --- Read sectors from disk ---
; IN:
; eax <- start LBA (2k sectors)
; cx <- number of 2k sectors (1 to 32)
; dl <- drive number
; ds <- ZERO
; bx <- buffer offset (a multiple of 16)
; es <- buffer segment

; OUT:
; Carry if error

align 8
dapack:
    dapack_size:    db 0x10
    dapack_null:    db 0x00
    dapack_nblocks: dw 0
    dapack_offset:  dw 0
    dapack_segment: dw 0
    dapack_LBA:     dq 0

read_2k_sectors:
    pusha

    ; BX could wrap before the buffer's end.
    shr bx, 4
    mov bp, es
    add bp, bx
    mov ebx, eax

    call .read
    jnc .done

    ; Some BIOSes fail every transfer of more than some number of sectors.
    mov si, cx
    mov cx, 1
  .next:
    call .read
    jc .done
    inc ebx
    ; This leaves carry clear, as conventional memory ends at 0xa000:0.
    add bp, 2048 / 16
    dec si
    jnz .next

  .done:
    popa
    ret

  ; Read CX sectors from LBA EBX on to BP:0, with carry set on error.
  .read:
    ; A drive may fail a read for a passing reason, such as a disc that has yet
    ; to spin up, so each gets three attempts, with a reset between them (Ralf
    ; Brown's Interrupt List 61, INT 13h AH=02h).
    mov di, 3
  .attempt:
    ; A failed read overwrites the packet's count (EDD-3 (T13 1572D revision
    ; 3), 8.18), and a BIOS may change the rest, so each attempt writes it all.
    mov word [dapack_size], 0x0010
    mov word [dapack_nblocks], cx
    mov word [dapack_offset], 0
    mov word [dapack_segment], bp
    mov dword [dapack_LBA], ebx
    mov dword [dapack_LBA+4], 0

    mov ah, 0x42
    call .int13
    jnc .read_done
    ; This keeps carry set.
    dec di
    jz .read_done

    xor ah, ah
    call .int13
    jmp .attempt
  .read_done:
    ret

  ; DL may not survive INT 13h, nor may the upper halves of registers, as the
  ; authors of Hyper saw on a Samsung NF110.
  .int13:
    pushad
    push ds
    push es
    mov si, dapack
    int 0x13
    pop es
    pop ds
    popad
    ret
