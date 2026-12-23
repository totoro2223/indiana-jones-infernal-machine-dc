! void dc_switch(uint32_t *save_sp, uint32_t new_sp)
! Guarda en la pila lo que la ABI obliga a conservar y salta a la otra pila.
! El marco (15 palabras) lo arma tambien dc_os.c para los hilos nuevos.
    .text
    .balign 32
    .globl _dc_switch
_dc_switch:
    mov.l   r14,@-r15
    mov.l   r13,@-r15
    mov.l   r12,@-r15
    mov.l   r11,@-r15
    mov.l   r10,@-r15
    mov.l   r9,@-r15
    mov.l   r8,@-r15
    sts.l   pr,@-r15
    sts.l   mach,@-r15
    sts.l   macl,@-r15
    sts.l   fpscr,@-r15
    fmov.s  fr15,@-r15
    fmov.s  fr14,@-r15
    fmov.s  fr13,@-r15
    fmov.s  fr12,@-r15
    mov.l   r15,@r4
    mov     r5,r15
    fmov.s  @r15+,fr12
    fmov.s  @r15+,fr13
    fmov.s  @r15+,fr14
    fmov.s  @r15+,fr15
    lds.l   @r15+,fpscr
    lds.l   @r15+,macl
    lds.l   @r15+,mach
    lds.l   @r15+,pr
    mov.l   @r15+,r8
    mov.l   @r15+,r9
    mov.l   @r15+,r10
    mov.l   @r15+,r11
    mov.l   @r15+,r12
    mov.l   @r15+,r13
    rts
    mov.l   @r15+,r14
