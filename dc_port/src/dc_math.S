! Matematicas del juego. Sustituyen a las versiones C, que quedan como ref_* para dc_asmtest.c.
! Matriz: 12 floats, 3x3 por filas y despues la traslacion. Se admite salida == entrada.
    .text

! void math_scalar_util_3(const float *a, const float *b, float *out)   out = a * b
    .balign 32
    .globl _math_scalar_util_3
_math_scalar_util_3:
    frchg                       ! a, traspuesta, al banco de XMTRX
    fmov.s  @r4+,fr0
    fmov.s  @r4+,fr4
    fmov.s  @r4+,fr8
    fmov.s  @r4+,fr1
    fmov.s  @r4+,fr5
    fmov.s  @r4+,fr9
    fmov.s  @r4+,fr2
    fmov.s  @r4+,fr6
    fmov.s  @r4+,fr10
    fmov.s  @r4+,fr12
    fmov.s  @r4+,fr13
    fmov.s  @r4,fr14
    fldi0   fr3
    fldi0   fr7
    fldi0   fr11
    fldi1   fr15
    frchg
    fmov.s  @r5+,fr0            ! columnas de b
    fmov.s  @r5+,fr4
    fmov.s  @r5+,fr8
    fmov.s  @r5+,fr1
    fmov.s  @r5+,fr5
    fmov.s  @r5+,fr9
    fmov.s  @r5+,fr2
    fmov.s  @r5+,fr6
    fmov.s  @r5+,fr10
    fldi0   fr3
    fldi0   fr7
    ftrv    xmtrx,fv0
    fldi0   fr11
    ftrv    xmtrx,fv4
    add     #36,r6
    ftrv    xmtrx,fv8
    fmov.s  fr10,@-r6           ! aun no se toca out[9..11]: puede ser b
    fmov.s  fr6,@-r6
    fmov.s  fr2,@-r6
    fmov.s  fr9,@-r6
    fmov.s  fr5,@-r6
    fmov.s  fr1,@-r6
    fmov.s  fr8,@-r6
    fmov.s  fr4,@-r6
    fmov.s  fr0,@-r6
    fmov.s  @r5+,fr0
    fmov.s  @r5+,fr1
    fmov.s  @r5,fr2
    fldi1   fr3
    ftrv    xmtrx,fv0
    add     #48,r6
    fmov.s  fr2,@-r6
    fmov.s  fr1,@-r6
    rts
    fmov.s  fr0,@-r6

! fr4, fr7, fr10 = a3x3 * v; deja r4 en la traslacion y r6 tras el resultado
    .macro  ROTATE
    fmov.s  @r4+,fr4
    fmov.s  @r4+,fr5
    fmov.s  @r4+,fr6
    fmov.s  @r5+,fr0
    fmov.s  @r4+,fr7
    fmul    fr0,fr4
    fmov.s  @r4+,fr8
    fmov.s  @r4+,fr9
    fmul    fr0,fr7
    fmov.s  @r4+,fr10
    fmov.s  @r4+,fr11
    fmul    fr0,fr10
    fmov.s  @r5+,fr0
    fmov.s  @r4+,fr1
    fmac    fr0,fr5,fr4
    fmac    fr0,fr8,fr7
    fmac    fr0,fr11,fr10
    fmov.s  @r5,fr0
    add     #12,r6
    fmac    fr0,fr6,fr4
    fmac    fr0,fr9,fr7
    fmac    fr0,fr1,fr10
    .endm

! void math_scalar_util_4(const float *a, const float *v, float *out)   out = a3x3 * v + t
    .balign 32
    .globl _math_scalar_util_4
_math_scalar_util_4:
    ROTATE
    fmov.s  @r4+,fr2
    fmov.s  @r4+,fr3
    fmov.s  @r4,fr5
    fadd    fr2,fr4
    fadd    fr3,fr7
    fadd    fr5,fr10
    fmov.s  fr10,@-r6
    fmov.s  fr7,@-r6
    rts
    fmov.s  fr4,@-r6

! void math_scalar_util_5(const float *a, const float *v, float *out)   out = a3x3 * v
    .balign 32
    .globl _math_scalar_util_5
_math_scalar_util_5:
    ROTATE
    fmov.s  fr10,@-r6
    fmov.s  fr7,@-r6
    rts
    fmov.s  fr4,@-r6

! float vec3_normalize(float *v)   devuelve la longitud
    .balign 32
    .globl _vec3_normalize
_vec3_normalize:
    mov     r4,r5
! float math_scalar_util_2(float *dst, const float *src)
    .globl _math_scalar_util_2
_math_scalar_util_2:
    fmov.s  @r5+,fr4
    fmov.s  @r5+,fr5
    fmov.s  @r5,fr6
    fldi0   fr7
    fldi1   fr1
    fipr    fv4,fv4             ! fr7 = longitud al cuadrado
    fldi0   fr2
    add     #12,r4
    fmov    fr7,fr0
    fcmp/eq fr1,fr7
    bt      1f                  ! ya unitario o nulo: se copia tal cual
    fcmp/eq fr2,fr7
    bt      1f
    fsrra   fr7                 ! 1 / longitud
    fmul    fr7,fr4
    fmul    fr7,fr5
    fmul    fr7,fr6
    fmul    fr7,fr0
1:  fmov.s  fr6,@-r4
    fmov.s  fr5,@-r4
    rts
    fmov.s  fr4,@-r4

! void rle_zero_fill_writer(const int8_t *src, uint8_t *dst, const uint8_t *dst_end)
! Visibilidad de salas. Control >= 0: control + 3 ceros; < 0: copia control + 129 bytes.
    .balign 32
    .globl _rle_zero_fill_writer
_rle_zero_fill_writer:
    mov     #0,r3
.Lctrl:
    mov.b   @r4+,r1
    cmp/pz  r1
    bf/s    .Lcopy
    mov     r5,r0
    add     #3,r1
.Lhead:                         ! ceros sueltos hasta alinear
    tst     #3,r0
    bt      .Lwords
    dt      r1
    mov.b   r3,@r0
    bf/s    .Lhead
    add     #1,r0
    bra     .Lnext
    mov     r0,r5
.Lwords:
    mov     r0,r5
    mov     r1,r2
    shlr2   r2
    tst     r2,r2
    bt      .Ltail
2:  dt      r2
    mov.l   r3,@r5
    bf/s    2b
    add     #4,r5
.Ltail:
    mov     r1,r0
    and     #3,r0
    tst     r0,r0
    bt      .Lnext
3:  dt      r0
    mov.b   r3,@r5
    bf/s    3b
    add     #1,r5
.Lnext:
    cmp/hs  r6,r5
    bf      .Lctrl
    rts
    nop
.Lcopy:
    add     #127,r1
    add     #2,r1
4:  mov.b   @r4+,r0
    dt      r1
    mov.b   r0,@r5
    bf/s    4b
    add     #1,r5
    bra     .Lnext
    nop
