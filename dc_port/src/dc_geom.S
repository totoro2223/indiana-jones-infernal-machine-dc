! Lo que en la N64 hacia el microcodigo Naboo con los vertices. Contratos en dc_geom.h.
    .text

! void dc_vtx_xform(DcVtx *out, const int16_t (*in)[4], int n)
    .balign 32
    .globl _dc_vtx_xform
_dc_vtx_xform:
    mova    xform_lim,r0
    fmov.s  @r0+,fr8            ! 640
    fmov.s  @r0+,fr9            ! 480
    fmov.s  @r0,fr10            ! NEAR_EPS
    fldi0   fr11
    mov.w   @r5+,r0
    mov.w   @r5+,r1
    mov.w   @r5+,r2
1:  lds     r0,fpul
    add     #2,r5
    float   fpul,fr0
    mov.w   @r5+,r0             ! el siguiente se lee mientras se calcula este
    lds     r1,fpul
    float   fpul,fr1
    mov.w   @r5+,r1
    lds     r2,fpul
    float   fpul,fr2
    mov.w   @r5+,r2
    fldi1   fr3
    add     #32,r4
    dt      r6
    movt    r7
    ftrv    xmtrx,fv0
    mov     #0,r3               ! marcas: 1 izq 2 der 4 arriba 8 abajo 16 delante del plano cercano
    fmov    fr3,fr4
    fmul    fr4,fr4
    fmov    fr3,fr5
    fmul    fr8,fr5             ! 640 w
    fmov    fr3,fr6
    fmul    fr9,fr6             ! 480 w
    fsrra   fr4                 ! 1 / |w|
    fcmp/gt fr2,fr10
    rotcl   r3
    fcmp/gt fr6,fr1
    rotcl   r3
    fcmp/gt fr1,fr11
    rotcl   r3
    fcmp/gt fr5,fr0
    rotcl   r3
    fcmp/gt fr0,fr11
    rotcl   r3
    fmov    fr0,fr5
    fmov    fr1,fr6
    fmul    fr4,fr5
    fmul    fr4,fr6
    mov.l   r3,@-r4
    fmov.s  fr4,@-r4
    fmov.s  fr6,@-r4
    fmov.s  fr5,@-r4
    fmov.s  fr3,@-r4
    fmov.s  fr2,@-r4
    fmov.s  fr1,@-r4
    fmov.s  fr0,@-r4
    tst     r7,r7
    bt/s    1b
    add     #32,r4
    rts
    nop
    .balign 4
    .globl _dc_xform_lim        ! ancho y alto de la imagen (dc_naboo.c)
_dc_xform_lim:
xform_lim:
    .float  640, 480, 1e-4

    .macro  LOAD_LIGHT          ! fv4 = direccion o posicion y 0; fr8..fr10 color; fr11 pendiente
    fmov.s  @r7+,fr4
    fmov.s  @r7+,fr5
    fmov.s  @r7+,fr6
    fmov.s  @r7+,fr7
    fmov.s  @r7+,fr8
    fmov.s  @r7+,fr9
    fmov.s  @r7+,fr10
    fmov.s  @r7+,fr11
    .endm

    .macro  ACCUMULATE          ! acc += fr0 * color
    fmov.s  @r4+,fr1
    fmov.s  @r4+,fr2
    fmov.s  @r4+,fr3
    fmac    fr0,fr8,fr1
    fmac    fr0,fr9,fr2
    fmac    fr0,fr10,fr3
    fmov.s  fr3,@-r4
    fmov.s  fr2,@-r4
    fmov.s  fr1,@-r4
    .endm

! void dc_light_dir(float (*acc)[4], const int8_t (*nrm)[4], int n, const DcLight *l)
    .balign 32
    .globl _dc_light_dir
_dc_light_dir:
    LOAD_LIGHT
1:  mov.b   @r5+,r0
    mov.b   @r5+,r1
    mov.b   @r5+,r2
    add     #1,r5
    lds     r0,fpul
    float   fpul,fr0
    lds     r1,fpul
    float   fpul,fr1
    lds     r2,fpul
    float   fpul,fr2
    fldi0   fr3
    fipr    fv4,fv0
    fcmp/gt fr7,fr3
    bf      2f                  ! de espaldas a la luz
    fmov    fr3,fr0
    ACCUMULATE
2:  dt      r6
    bf/s    1b
    add     #16,r4
    rts
    nop

! void dc_light_point(float (*acc)[4], const uint8_t *idx, int n, const DcLight *l)
    .balign 32
    .globl _dc_light_point
_dc_light_point:
    LOAD_LIGHT
    mov.l   @r7+,r3             ! posiciones
    mov.l   @r7,r7              ! salto entre indices
1:  mov.b   @r5,r0
    add     r7,r5
    extu.b  r0,r0
    add     r3,r0
    mov.w   @r0+,r1
    mov.w   @r0+,r2
    mov.w   @r0,r0
    lds     r1,fpul
    float   fpul,fr0
    lds     r2,fpul
    float   fpul,fr1
    lds     r0,fpul
    float   fpul,fr2
    fsub    fr4,fr0
    fsub    fr5,fr1
    fsub    fr6,fr2
    fldi0   fr3
    fipr    fv0,fv0             ! distancia al cuadrado
    fldi1   fr1
    fmov    fr3,fr0
    fmac    fr0,fr11,fr1        ! 1 + pendiente * d2
    fcmp/gt fr7,fr1
    bf      2f                  ! fuera de alcance
    fmov    fr1,fr0
    ACCUMULATE
2:  dt      r6
    bf/s    1b
    add     #16,r4
    rts
    nop

    .macro  CHANNEL reg         ! reg = min(255, byte * acc)
    mov.b   @r6+,r0
    fmov.s  @r5+,fr2
    extu.b  r0,r0
    lds     r0,fpul
    float   fpul,fr1
    fmul    fr2,fr1
    ftrc    fr1,fpul
    sts     fpul,\reg
    cmp/gt  r3,\reg
    bf      9f
    mov     r3,\reg
9:
    .endm

! void dc_light_end(uint32_t *argb, const float (*acc)[4], const uint8_t (*rgba)[4], int n)
    .balign 32
    .globl _dc_light_end
_dc_light_end:
    mov     #-1,r3
    extu.b  r3,r3
1:  CHANNEL r1
    shll8   r1
    CHANNEL r2
    or      r2,r1
    shll8   r1
    CHANNEL r2
    or      r2,r1
    CHANNEL r2
    shll16  r2
    shll8   r2
    or      r2,r1
    mov.l   r1,@r4
    dt      r7
    bf/s    1b
    add     #4,r4
    rts
    nop

! void dc_copy8(void *dst, const void *src, int n)   n grupos de 8 bytes, todo alineado a 8
    .balign 32
    .globl _dc_copy8
_dc_copy8:
    mov     r6,r0
    shlr2   r0                  ! de 32 en 32
    tst     r0,r0
    bt/s    2f
    fschg
1:  mov     r5,r1
    add     #32,r1
    pref    @r1
    fmov    @r5+,dr0
    dt      r0
    fmov    @r5+,dr2
    fmov    @r5+,dr4
    fmov    @r5+,dr6
    add     #32,r4
    fmov    dr6,@-r4
    fmov    dr4,@-r4
    fmov    dr2,@-r4
    fmov    dr0,@-r4
    bf/s    1b
    add     #32,r4
2:  mov     r6,r0
    and     #3,r0
    tst     r0,r0
    bt      4f
3:  fmov    @r5+,dr0
    dt      r0
    fmov    dr0,@r4
    bf/s    3b
    add     #8,r4
4:  rts
    fschg

! void dc_span_edge(int32_t (*lr)[2], int32_t x, int32_t n, int32_t k, int rows)   rows >= 1
! Bordes de la silueta (dc_shadow.c): por fila, lr = {minimo, maximo} de (x, n); luego x = n, n += k.
    .balign 32
    .globl _dc_span_edge
_dc_span_edge:
    mov.l   @r15,r3             ! filas
1:  cmp/gt  r6,r5
    bt/s    2f
    mov     r5,r0               ! x > n: al reves
    mov     r6,r1               ! x <= n
    bra     3f
    nop
2:  mov     r6,r0
    mov     r5,r1
3:  mov.l   @r4,r2
    cmp/gt  r0,r2
    bf      4f
    mov.l   r0,@r4
4:  mov.l   @(4,r4),r2
    cmp/gt  r2,r1
    bf      5f
    mov.l   r1,@(4,r4)
5:  mov     r6,r5
    add     r7,r6
    dt      r3
    bf/s    1b
    add     #8,r4
    rts
    nop

! void dc_span_or(uint32_t (*row)[2], const int32_t (*lr)[2], int rows, int max)   rows >= 1
! Enciende en cada fila de 64 bits los puntos [lr0 >> 16, lr1 >> 16] recortados a [1, max].
    .balign 32
    .globl _dc_span_or
_dc_span_or:
1:  mov.l   @r5+,r0             ! l
    mov.l   @r5+,r1             ! r
    shlr16  r0
    exts.w  r0,r0
    shlr16  r1
    exts.w  r1,r1
    mov     #1,r2
    cmp/ge  r2,r0
    bt      2f
    mov     r2,r0
2:  cmp/gt  r7,r1
    bf      3f
    mov     r7,r1
3:  cmp/ge  r0,r1
    bf      7f                  ! fila vacia
    mov     #-1,r2
    shld    r0,r2               ! desde l (mod 32)
    mov     r1,r3
    mov     #31,r0
    and     r0,r3
    add     #-31,r3
    mov     #-1,r0
    shld    r3,r0               ! hasta r (mod 32)
    mov     #32,r3
    tst     r3,r1
    bf      5f
    mov.l   @r4,r3              ! las dos puntas en la palabra baja
    and     r0,r2
    or      r2,r3
    bra     7f
    mov.l   r3,@r4
5:  mov     r5,r1
    add     #-8,r1
    mov.l   @r1,r1              ! l otra vez, sin recortar: negativo es < 32
    shlr16  r1
    exts.w  r1,r1
    mov     #32,r3
    cmp/ge  r3,r1
    bt      6f
    mov.l   @r4,r3              ! cruza de la baja a la alta
    or      r2,r3
    mov.l   r3,@r4
    mov.l   @(4,r4),r3
    or      r0,r3
    bra     7f
    mov.l   r3,@(4,r4)
6:  mov.l   @(4,r4),r3          ! las dos en la alta
    and     r0,r2
    or      r2,r3
    mov.l   r3,@(4,r4)
7:  dt      r6
    bf/s    1b
    add     #8,r4
    rts
    nop

! uint32_t dc_shadow_xform(float (*out)[8], const DcVtx *v, const float p[5])   p = dist, dist/3, fade, BEHIND, 0.5
! Los 32 vertices a la caja de la luz (XMTRX) y abiertos desde ella; devuelve el AND de las marcas.
    .balign 32
    .globl _dc_shadow_xform
_dc_shadow_xform:
    fmov.s  @r6+,fr4            ! dist
    fmov.s  @r6+,fr5            ! dist / 3
    fmov.s  @r6+,fr6            ! fade
    fmov.s  @r6+,fr7            ! BEHIND
    fmov.s  @r6,fr8             ! 0.5
    mov     #32,r7
    mov     #63,r2
    mov     r4,r1
    add     #24,r4
1:  fmov.s  @r5+,fr0
    fmov.s  @r5+,fr1
    add     #4,r5
    fmov.s  @r5+,fr2            ! w
    add     #16,r5
    pref    @r5
    fldi1   fr3
    ftrv    xmtrx,fv0           ! u, v, d
    fmov    fr4,fr9
    fadd    fr2,fr9             ! dist + d
    fcmp/gt fr5,fr9
    bt      2f
    fmov    fr5,fr9
2:  fsrra   fr9
    fmov    fr4,fr10
    fmul    fr9,fr10
    fmul    fr9,fr10            ! k
    fmov    fr0,fr11
    fsub    fr8,fr11
    fmul    fr10,fr11
    fadd    fr8,fr11            ! pu
    fmov    fr1,fr9
    fsub    fr8,fr9
    fmul    fr10,fr9
    fadd    fr8,fr9             ! pv
    mov     #0,r3
    fcmp/gt fr6,fr2             ! d > fade
    rotcl   r3
    fcmp/gt fr2,fr7             ! d < BEHIND
    rotcl   r3
    fldi1   fr10
    fcmp/gt fr10,fr9            ! pv > 1
    rotcl   r3
    fldi0   fr3
    fcmp/gt fr9,fr3             ! pv < 0
    rotcl   r3
    fcmp/gt fr10,fr11           ! pu > 1
    rotcl   r3
    fcmp/gt fr11,fr3            ! pu < 0
    rotcl   r3
    movca.l r0,@r1              ! la linea de 32 bytes se escribe aqui: no leerla de RAM
    fmov.s  fr9,@-r4
    fmov.s  fr11,@-r4
    mov.l   r3,@-r4
    fmov.s  fr2,@-r4
    fmov.s  fr1,@-r4
    fmov.s  fr0,@-r4
    and     r3,r2
    add     #32,r1
    dt      r7
    bf/s    1b
    add     #56,r4
    rts
    mov     r2,r0

! int dc_shadow_far(const DcVtx *v, const float p[4])   p = lo, hi, BEHIND, fade
! 1 si los 32 vertices (XMTRX) quedan del mismo lado fuera de la caja; sale en cuanto no.
    .balign 32
    .globl _dc_shadow_far
_dc_shadow_far:
    fmov.s  @r5+,fr4            ! lo
    fmov.s  @r5+,fr5            ! hi
    fmov.s  @r5+,fr6            ! BEHIND
    fmov.s  @r5,fr7             ! fade
    mov     #32,r7
    mov     #63,r2
1:  fmov.s  @r4+,fr0
    fmov.s  @r4+,fr1
    add     #4,r4
    fmov.s  @r4+,fr2
    add     #16,r4
    pref    @r4
    fldi1   fr3
    ftrv    xmtrx,fv0
    mov     #0,r3
    fcmp/gt fr7,fr2             ! d > fade
    rotcl   r3
    fcmp/gt fr2,fr6             ! d < BEHIND
    rotcl   r3
    fcmp/gt fr5,fr1             ! y > hi
    rotcl   r3
    fcmp/gt fr1,fr4             ! y < lo
    rotcl   r3
    fcmp/gt fr5,fr0             ! x > hi
    rotcl   r3
    fcmp/gt fr0,fr4             ! x < lo
    rotcl   r3
    and     r3,r2
    tst     r2,r2
    bt      3f
    dt      r7
    bf      1b
    rts
    mov     #1,r0
3:  rts
    mov     #0,r0
