# void NativeKernel(const void* mtx, const void* in, void* out, uint32_t count)
# mtx: 8 float pairs, rows 0-1 by column then rows 2-3 by column.
# in:  per vector three splatted pairs (x,x) (y,y) (z,z); out: two pairs per vector.
# Uses GQR0, which must hold 0 (plain floats).
    .text
    .globl NativeKernel
    .type NativeKernel, @function
NativeKernel:
    cmpwi   6, 0
    beqlr
    psq_l   0, 0(3), 0, 0
    psq_l   1, 8(3), 0, 0
    psq_l   2, 16(3), 0, 0
    psq_l   3, 24(3), 0, 0
    psq_l   4, 32(3), 0, 0
    psq_l   5, 40(3), 0, 0
    psq_l   6, 48(3), 0, 0
    psq_l   7, 56(3), 0, 0
    mtctr   6
1:
    psq_l   8, 0(4), 0, 0
    psq_l   9, 8(4), 0, 0
    psq_l   10, 16(4), 0, 0
    ps_madd 11, 0, 8, 3
    ps_madd 12, 4, 8, 7
    ps_madd 11, 1, 9, 11
    ps_madd 12, 5, 9, 12
    ps_madd 11, 2, 10, 11
    ps_madd 12, 6, 10, 12
    psq_st  11, 0(5), 0, 0
    psq_st  12, 8(5), 0, 0
    addi    4, 4, 24
    addi    5, 5, 16
    bdnz    1b
    blr
    .size NativeKernel, .-NativeKernel

# uint32_t ReadGqr0(void)
# The Espresso's user-mode copy, UGQR0 (SPR 896); GQR0 (SPR 912) is supervisor-only.
    .globl ReadGqr0
    .type ReadGqr0, @function
ReadGqr0:
    mfspr   3, 896
    blr
    .size ReadGqr0, .-ReadGqr0
