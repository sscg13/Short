; quiet_opt.asm - ordinary quiet moves for the 16-bit DOS engine.
; Castling is appended by gen_quiets in C. The board and direction orders
; below match gen_quiet_steps_c, including single pushes before doubles.
; The low byte holds the complete piece code, including zero for empty.
;
; Watcom large model: AX:DX = Pos *, BX:CX = u16 *, AX returns the count.
; DS:SI is the board, ES:DI is the output, BX and BP are doubled squares,
; DX is the encoded origin and CL is the moving color. DF is clear.
; Preserves SI, DI and BP with the same convention as gen_caps_asm.

        .8086
        NAME    quiet_opt

_TEXT   SEGMENT BYTE PUBLIC USE16 'CODE'
        ASSUME  CS:_TEXT

        EXTRN   _mf:WORD
        EXTRN   _mt:WORD
        PUBLIC  gen_quiet_steps_asm_

QUIET_EMIT MACRO
        mov     ax, dx
        or      ax, ss:_mt[bp]
        stosw
        ENDM

QUIET_STEP MACRO delta
        LOCAL   done
        mov     bp, bx
        add     bp, delta
        test    bp, 110h
        jnz     short done
        cmp     byte ptr ds:[bp+si], 0
        jnz     short done
        QUIET_EMIT
done:
        ENDM

QUIET_RAY MACRO delta
        LOCAL   scan, done
        mov     bp, bx
        add     bp, delta
scan:
        test    bp, 110h
        jnz     short done
        cmp     byte ptr ds:[bp+si], 0
        jnz     short done
        QUIET_EMIT
        add     bp, delta
        jmp     short scan
done:
        ENDM

; Keep BX on the rank base while empty squares fall through. Only an
; occupied square needs its own offset for move emission and resuming.
QUIET_PROBE MACRO displacement, occupied
        mov     al, [bx+si+displacement]
        test    al, al
        jnz     short occupied
        ENDM

QUIET_OCCUPIED MACRO entry, displacement
entry:
        add     bx, displacement
        jmp     short qg_occupied
        ENDM

gen_quiet_steps_asm_ PROC FAR
        push    si
        push    di
        push    bp
        push    bx
        mov     si, ax
        mov     ds, dx
        mov     di, bx
        mov     es, cx
        xor     cx, cx
        cmp     word ptr [si+256], 0
        je      short qg_white
        mov     cl, 8
qg_white:
        xor     bx, bx
qg_file_a:
        QUIET_PROBE  0, qg_occupied
qg_file_b:
        QUIET_PROBE  2, qg_occupied_b
qg_file_c:
        QUIET_PROBE  4, qg_occupied_c
qg_file_d:
        QUIET_PROBE  6, qg_occupied_d
qg_file_e:
        QUIET_PROBE  8, qg_occupied_e
qg_file_f:
        QUIET_PROBE 10, qg_occupied_f
qg_file_g:
        QUIET_PROBE 12, qg_occupied_g
qg_file_h:
        QUIET_PROBE 14, qg_occupied_h
qg_rank_done:
        add     bl, 32
        jnc     short qg_file_a          ; wrap only after the last rank
        mov     ax, di
        pop     bx
        sub     ax, bx
        shr     ax, 1
        pop     bp
        pop     di
        pop     si
        ret

        QUIET_OCCUPIED qg_occupied_b,  2
        QUIET_OCCUPIED qg_occupied_c,  4
        QUIET_OCCUPIED qg_occupied_d,  6
        QUIET_OCCUPIED qg_occupied_e,  8
        QUIET_OCCUPIED qg_occupied_f, 10
        QUIET_OCCUPIED qg_occupied_g, 12
        QUIET_OCCUPIED qg_occupied_h, 14
qg_occupied:
        xor     al, cl
        dec     al
        cmp     al, 5
        ja      short qg_next
        mov     dx, ss:_mf[bx]
        xor     ah, ah
        mov     bp, ax
        shl     bp, 1
        jmp     word ptr cs:qg_piece[bp]
qg_next:
        ; BX now denotes the occupied square. The file selects the next
        ; probe, while the probe itself needs the rank base.
        mov     bp, bx
        and     bp, 1eh
        and     bl, 0e0h
        jmp     word ptr cs:qg_resume[bp]
qg_resume:
        dw      qg_file_b, qg_file_c, qg_file_d, qg_file_e
        dw      qg_file_f, qg_file_g, qg_file_h, qg_rank_done

qg_piece:
        dw      qg_pawn, qg_knight, qg_bishop, qg_rook, qg_queen, qg_king

qg_pawn:
        mov     ch, bl
        and     ch, 0e0h
        test    cl, cl
        jnz     short qg_black_pawn

        cmp     ch, 0c0h
        je      short qg_white_done     ; promoting push belongs to gen_caps
        mov     bp, bx
        add     bp, 32
        test    bp, 110h
        jnz     short qg_white_done
        cmp     byte ptr ds:[bp+si], 0
        jnz     short qg_white_done
        QUIET_EMIT
        cmp     ch, 20h
        jne     short qg_white_done
        add     bp, 32
        cmp     byte ptr ds:[bp+si], 0
        jnz     short qg_white_done
        QUIET_EMIT
qg_white_done:
        jmp     qg_next

qg_black_pawn:
        cmp     ch, 20h
        je      short qg_black_done
        mov     bp, bx
        sub     bp, 32
        test    bp, 110h
        jnz     short qg_black_done
        cmp     byte ptr ds:[bp+si], 0
        jnz     short qg_black_done
        QUIET_EMIT
        cmp     ch, 0c0h
        jne     short qg_black_done
        sub     bp, 32
        cmp     byte ptr ds:[bp+si], 0
        jnz     short qg_black_done
        QUIET_EMIT
qg_black_done:
        jmp     qg_next

qg_knight:
        QUIET_STEP -66
        QUIET_STEP -62
        QUIET_STEP -36
        QUIET_STEP -28
        QUIET_STEP  28
        QUIET_STEP  36
        QUIET_STEP  62
        QUIET_STEP  66
        jmp     qg_next

qg_bishop:
        QUIET_RAY -34
        QUIET_RAY -30
        QUIET_RAY  30
        QUIET_RAY  34
        jmp     qg_next

qg_rook:
        QUIET_RAY -32
        QUIET_RAY   2
        QUIET_RAY  32
        QUIET_RAY  -2
        jmp     qg_next

qg_queen:
        QUIET_RAY -34
        QUIET_RAY -32
        QUIET_RAY -30
        QUIET_RAY  -2
        QUIET_RAY   2
        QUIET_RAY  30
        QUIET_RAY  32
        QUIET_RAY  34
        jmp     qg_next

qg_king:
        QUIET_STEP -34
        QUIET_STEP -32
        QUIET_STEP -30
        QUIET_STEP  -2
        QUIET_STEP   2
        QUIET_STEP  30
        QUIET_STEP  32
        QUIET_STEP  34
        jmp     qg_next
gen_quiet_steps_asm_ ENDP

_TEXT   ENDS
        END
