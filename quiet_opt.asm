; quiet_opt.asm - ordinary quiet moves for the 16-bit DOS engine.
; Castling is appended by gen_quiets in C. The board and direction orders
; below match gen_quiet_steps_c, including single pushes before doubles.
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
        cmp     word ptr ds:[bp+si], 0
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
        cmp     word ptr ds:[bp+si], 0
        jnz     short done
        QUIET_EMIT
        add     bp, delta
        jmp     short scan
done:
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
qg_scan:
        mov     al, [bx+si]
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
        ; from = (from + 9) & ~8, expressed in doubled square offsets.
        add     bx, 18
        and     bl, 0efh
        cmp     bx, 100h
        jb      short qg_scan
        mov     ax, di
        pop     bx
        sub     ax, bx
        shr     ax, 1
        pop     bp
        pop     di
        pop     si
        ret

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
        cmp     word ptr ds:[bp+si], 0
        jnz     short qg_white_done
        QUIET_EMIT
        cmp     ch, 20h
        jne     short qg_white_done
        add     bp, 32
        cmp     word ptr ds:[bp+si], 0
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
        cmp     word ptr ds:[bp+si], 0
        jnz     short qg_black_done
        QUIET_EMIT
        cmp     ch, 0c0h
        jne     short qg_black_done
        sub     bp, 32
        cmp     word ptr ds:[bp+si], 0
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
