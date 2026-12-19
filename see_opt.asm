; Least valuable legal recapturer on a 0x88 word board.
; Match chess.c's probe order, including ties between equal attackers.
; AX:DX = Pos *, BX = target, CX = side. AX returns the square or -1.
; DS:SI holds the board base, DI the doubled target, BX the doubled probe.
; CL is the piece color, CH the best slider code so far. Bishop, rook and
; queen codes have the same order as their values in chess.c.
; Board entries are 16-bit piece codes 0..14, read here by their low byte.
; Preserves SI, DI and BP. May change DS and ES.

        .8086
        NAME    see_opt

_TEXT   SEGMENT BYTE PUBLIC USE16 'CODE'
        ASSUME  CS:_TEXT
        EXTRN   _king_line:BYTE
        EXTRN   see_legal_:FAR
        PUBLIC  see_lva_asm_

see_side    EQU -2
see_best    EQU -4

; Pawn or knight. DL is the expected piece code.
LEAPER  MACRO
        LOCAL   next
        test    bx,0110h
        jnz     next
        cmp     byte ptr [bx+si],dl
        jne     next
        call    legal_attacker
        jz      next
        jmp     selected
next:
        ENDM

; Queen or the other slider for this direction. DL is the queen code.
RAY     MACRO   stride,piece,rook_tail
        LOCAL   scan,qualifies,remember,next
        mov     bx,di
scan:
        add     bx,stride
        test    bx,0110h
        jnz     next
        mov     al,[bx+si]
        test    al,al
        jz      scan
        cmp     al,ch
        jae     next
        cmp     al,dl
        je      qualifies
        mov     ah,cl
        or      ah,piece
        cmp     al,ah
        jne     next
qualifies:
        call    legal_attacker
        jz      next
        IF      piece EQ 3
        ; Only a bishop or queen reaches this branch. Bishops (3 or 11)
        ; have bit 2 clear. The first legal bishop wins after pawn/knight
        ; probes, so no later ray can change the selected square.
        test    al,4
        jnz     remember
        jmp     selected
remember:
        ENDIF
        mov     [bp+see_best],bx
        mov     ch,al
        IFNB    <rook_tail>
        cmp     al,dl
        je      next
        jmp     rook_tail
        ENDIF
next:
        ENDM

see_lva_asm_ PROC FAR
        push    si
        push    di
        push    bp
        mov     bp,sp
        push    cx
        mov     si,ax
        mov     ds,dx
        mov     di,bx
        shl     di,1
        mov     ax,-1
        push    ax

        add     cl,cl
        add     cl,cl
        add     cl,cl
        mov     dl,cl
        inc     dl
        lea     bx,[di-34]
        test    cl,cl
        jz      pawn_first
        lea     bx,[di+30]
pawn_first:
        LEAPER
        add     bx,4
        LEAPER

        inc     dl
        lea     bx,[di-66]
        LEAPER
        lea     bx,[di-62]
        LEAPER
        lea     bx,[di-36]
        LEAPER
        lea     bx,[di-28]
        LEAPER
        lea     bx,[di+28]
        LEAPER
        lea     bx,[di+36]
        LEAPER
        lea     bx,[di+62]
        LEAPER
        lea     bx,[di+66]
        LEAPER

        mov     dl,cl
        add     dl,5
        mov     ch,cl
        add     ch,6
        RAY     -34,3
        RAY     -32,4,rook_after_minus32
        RAY     -30,3
        RAY     -2,4,rook_after_horizontal
        RAY     2,4,rook_after_horizontal
        RAY     30,3
        RAY     32,4
        RAY     34,3

finish_sliders:
        mov     bx,[bp+see_best]
        cmp     bx,-1
        jne     selected
        mov     bx,[bp+see_side]
        shl     bx,1
        mov     bx,[bx+si+262]           ; p->ks[side]
        test    bx,bx
        js      no_attacker
        shl     bx,1
        mov     al,cl
        or      al,6
        cmp     byte ptr [bx+si],al
        jne     no_attacker
        mov     dx,bx
        sub     bx,di
        sar     bx,1
        xor     bh,bh
        test    byte ptr ss:_king_line[bx],2
        jz      no_attacker
        mov     bx,dx
        call    legal_attacker
        jz      no_attacker
selected:
        mov     ax,bx
        shr     ax,1
        jmp     short done
no_attacker:
        mov     ax,-1
done:
        mov     sp,bp
        pop     bp
        pop     di
        pop     si
        retf

; The first legal rook cannot be displaced by another rook or a queen.
; Only the remaining diagonals can still provide a better attacker.
rook_after_minus32:
        RAY     -30,3
rook_after_horizontal:
        RAY     30,3
        RAY     34,3
        jmp     finish_sliders
see_lva_asm_ ENDP

; Test BX's attacker with the shared C legality check. Restore the scan
; registers and leave ZF set if the attacker was illegal.
legal_attacker:
        ; see_legal(Pos *p, from, to, side) uses AX:DX, BX, CX, SI.
        push    ds
        push    ax
        push    bx
        push    cx
        push    dx
        push    si
        mov     ax,si
        mov     dx,ds
        shr     bx,1
        mov     cx,di
        shr     cx,1
        mov     si,[bp+see_side]
        call    see_legal_
        test    ax,ax
        pop     si
        pop     dx
        pop     cx
        pop     bx
        pop     ax
        pop     ds
        ret

_TEXT   ENDS
        END
