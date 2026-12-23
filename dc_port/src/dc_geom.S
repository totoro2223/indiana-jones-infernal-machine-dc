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
