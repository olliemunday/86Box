/*WebAssembly backend: guest memory loads and stores, and the checks that
  leave the block through a route (segment limits, the FPU/MMX entry
  checks, ...).

  A guest access takes the inline fast path the native backends' load/store
  routines take: the host address is readlookup2[addr >> 12] + addr (or
  writelookup2[]), when that entry is not LOOKUP_INV and the access is
  aligned (MEM_LOAD_REG_EA: at most 0xffc into its page, as the
  interpreter's eal_r path). Otherwise it calls readmem*l()/writemem*l()
  and leaves the block if cpu_state.abrt is set.

  Q-sized loads (MEM_LOAD_ABS/REG) and MEM_STORE_REG go to the MMX file
  (wasm_mmx_mem_load_q/_store_q, using wasm_mem_addr/_fast_cond from
  here); single/double are the FPU handlers'.*/
#if defined __wasm32__

#    include <stdint.h>
#    include <86box/86box.h>
#    include "cpu.h"
#    include <86box/mem.h>
#    include <86box/plat_unused.h>

#    include "codegen.h"
#    include "codegen_backend.h"
#    include "codegen_ir_defs.h"
#    include "codegen_reg.h"
#    include "codegen_backend_wasm_ops.h"
#    include "codegen_backend_wasm_uops.h"

/*WASM_LOCAL_ADDR = seg + [addr_reg] + imm (16 bits with is_a16)*/
int
wasm_mem_addr(uop_t *uop, int has_addr_reg, uint32_t imm)
{
    if ((IREG_GET_SIZE(uop->src_reg_a_real) != IREG_SIZE_L) || (has_addr_reg && !wasm_reg_is_int(uop->src_reg_b_real)))
        return -1;
    wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
    if (has_addr_reg) {
        wasm_int_get(uop->src_reg_b_real, WASM_EXT_ZX);
        wasm_op(WASM_I32_ADD);
    }
    if (imm) {
        wasm_i32_const(imm);
        wasm_op(WASM_I32_ADD);
    }
    if (uop->is_a16) {
        wasm_i32_const(0xffff);
        wasm_op(WASM_I32_AND);
    }
    wasm_local_set(WASM_LOCAL_ADDR);
    return 0;
}

/*Push the condition for the fast path, with WASM_LOCAL_LOOKUP set to the
  lookup table entry of WASM_LOCAL_ADDR*/
void
wasm_mem_fast_cond(const uintptr_t *lookup, int size, int ea_rule)
{
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_i32_const(12);
    wasm_op(WASM_I32_SHR_U);
    wasm_i32_const(2);
    wasm_op(WASM_I32_SHL);
    wasm_load(WASM_I32_LOAD, (uint32_t) (uintptr_t) lookup);
    wasm_local_tee(WASM_LOCAL_LOOKUP);
    wasm_i32_const((uint32_t) LOOKUP_INV);
    wasm_op(WASM_I32_NE);
    if (ea_rule) {
        wasm_local_get(WASM_LOCAL_ADDR);
        wasm_i32_const(0xfff);
        wasm_op(WASM_I32_AND);
        wasm_i32_const(0xffc);
        wasm_op(WASM_I32_LE_U);
        wasm_op(WASM_I32_AND);
    } else if (size > 1) {
        wasm_local_get(WASM_LOCAL_ADDR);
        wasm_i32_const(size - 1);
        wasm_op(WASM_I32_AND);
        wasm_op(WASM_I32_EQZ);
        wasm_op(WASM_I32_AND);
    }
}

/*WASM_LOCAL_VALUE = the size-byte value at WASM_LOCAL_ADDR, zero-extended*/
static int
wasm_mem_load(int size, int ea_rule)
{
    static const uint8_t load_ops[5] = { 0, WASM_I32_LOAD8_U, WASM_I32_LOAD16_U, 0, WASM_I32_LOAD };
    void                *fn          = (size == 1) ? (void *) readmembl : ((size == 2) ? (void *) readmemwl : (void *) readmemll);

    wasm_mem_fast_cond(readlookup2, size, ea_rule);
    wasm_if();
    wasm_local_get(WASM_LOCAL_LOOKUP);
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_op(WASM_I32_ADD);
    wasm_load(load_ops[size], 0);
    wasm_local_set(WASM_LOCAL_VALUE);
    wasm_else();
    wasm_local_get(WASM_LOCAL_ADDR);
    if (wasm_call_c(fn, 1, 1))
        return -1;
    wasm_local_set(WASM_LOCAL_VALUE);
    wasm_exit_if_abrt();
    wasm_end();
    return 0;
}

/*Store WASM_LOCAL_VALUE (size bytes) at WASM_LOCAL_ADDR*/
static int
wasm_mem_store(int size)
{
    static const uint8_t store_ops[5] = { 0, WASM_I32_STORE8, WASM_I32_STORE16, 0, WASM_I32_STORE };
    void                *fn           = (size == 1) ? (void *) writemembl : ((size == 2) ? (void *) writememwl : (void *) writememll);

    wasm_mem_fast_cond(writelookup2, size, 0);
    wasm_if();
    wasm_local_get(WASM_LOCAL_LOOKUP);
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_op(WASM_I32_ADD);
    wasm_local_get(WASM_LOCAL_VALUE);
    wasm_store(store_ops[size], 0);
    wasm_else();
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_local_get(WASM_LOCAL_VALUE);
    if (wasm_call_c(fn, 2, 0))
        return -1;
    wasm_exit_if_abrt();
    wasm_end();
    return 0;
}

/*Bytes accessed for an integer operand: 1, 2, 4; 0 for others*/
static int
wasm_mem_size(int real)
{
    return wasm_reg_bits(real) / 8;
}

static int
wasm_mem_load_uop(uop_t *uop, int has_addr_reg, int ea_rule)
{
    int size = wasm_mem_size(uop->dest_reg_a_real);

    if ((IREG_GET_SIZE(uop->dest_reg_a_real) == IREG_SIZE_Q) && !ea_rule)
        return wasm_mmx_mem_load_q(uop, has_addr_reg);
    if (!size || (ea_rule && (size == 1)) || wasm_mem_addr(uop, has_addr_reg, ea_rule ? 0 : uop->imm_data) || wasm_mem_load(size, ea_rule)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(WASM_LOCAL_VALUE);
    wasm_int_set(uop->dest_reg_a_real);
    return 0;
}

/*UOP_MEM_LOAD_ABS: dest = seg:[imm]*/
int
codegen_MEM_LOAD_ABS(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mem_load_uop(uop, 0, 0);
}
/*UOP_MEM_LOAD_REG: dest = seg:[addr_reg + imm]*/
int
codegen_MEM_LOAD_REG(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mem_load_uop(uop, 1, 0);
}
/*UOP_MEM_LOAD_REG_EA: dest = seg:[addr_reg], 16 or 32 bits, misaligned
  allowed on the fast path*/
int
codegen_MEM_LOAD_REG_EA(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mem_load_uop(uop, 1, 1);
}

/*UOP_MEM_STORE_ABS: seg:[imm] = src_reg_b*/
int
codegen_MEM_STORE_ABS(UNUSED(codeblock_t *block), uop_t *uop)
{
    int size = wasm_mem_size(uop->src_reg_b_real);

    if (!size || wasm_mem_addr(uop, 0, uop->imm_data)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_b_real, WASM_EXT_ZX);
    wasm_local_set(WASM_LOCAL_VALUE);
    if (wasm_mem_store(size))
        wasm_uop_unsupported(uop);
    return 0;
}

/*UOP_MEM_STORE_REG: seg:[addr_reg + imm] = src_reg_c*/
int
codegen_MEM_STORE_REG(UNUSED(codeblock_t *block), uop_t *uop)
{
    int size = wasm_mem_size(uop->src_reg_c_real);

    if (IREG_GET_SIZE(uop->src_reg_c_real) == IREG_SIZE_Q)
        return wasm_mmx_mem_store_q(uop, 1, uop->src_reg_c_real);
    if (!size || wasm_mem_addr(uop, 1, uop->imm_data)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_c_real, WASM_EXT_ZX);
    wasm_local_set(WASM_LOCAL_VALUE);
    if (wasm_mem_store(size))
        wasm_uop_unsupported(uop);
    return 0;
}

/*UOP_MEM_STORE_IMM_8/16/32: seg:[addr_reg] = imm*/
static int
wasm_mem_store_imm(uop_t *uop, int size)
{
    if (wasm_mem_addr(uop, 1, 0)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_i32_const(uop->imm_data);
    wasm_local_set(WASM_LOCAL_VALUE);
    if (wasm_mem_store(size))
        wasm_uop_unsupported(uop);
    return 0;
}
int
codegen_MEM_STORE_IMM_8(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mem_store_imm(uop, 1);
}
int
codegen_MEM_STORE_IMM_16(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mem_store_imm(uop, 2);
}
int
codegen_MEM_STORE_IMM_32(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mem_store_imm(uop, 4);
}

/*Checks that leave the block through the route in uop->p*/

/*UOP_CMP_IMM_JZ: src == imm*/
int
codegen_CMP_IMM_JZ(UNUSED(codeblock_t *block), uop_t *uop)
{
    if ((IREG_GET_SIZE(uop->src_reg_a_real) != IREG_SIZE_L) || !wasm_is_route(uop->p)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
    wasm_i32_const(uop->imm_data);
    wasm_op(WASM_I32_EQ);
    wasm_exit_if(uop->p);
    return 0;
}

/*UOP_CMP_JB / UOP_CMP_JNBE: a < b / a > b, unsigned*/
static int
wasm_cmp_route(uop_t *uop, uint8_t op)
{
    if ((IREG_GET_SIZE(uop->src_reg_a_real) != IREG_SIZE_L) || (IREG_GET_SIZE(uop->src_reg_b_real) != IREG_SIZE_L) || !wasm_is_route(uop->p)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
    wasm_local_get(wasm_reg_local(uop->src_reg_b_real));
    wasm_op(op);
    wasm_exit_if(uop->p);
    return 0;
}
int
codegen_CMP_JB(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_route(uop, WASM_I32_LT_U);
}
int
codegen_CMP_JNBE(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_route(uop, WASM_I32_GT_U);
}

/*Push (src + imm) carrying out of 32 bits (0 for imm 0)*/
static void
wasm_carry_imm(int src_local, uint32_t imm)
{
    if (!imm) {
        wasm_i32_const(0);
        return;
    }
    wasm_local_get(src_local);
    wasm_i32_const(imm);
    wasm_op(WASM_I32_ADD);
    wasm_local_get(src_local);
    wasm_op(WASM_I32_LT_U);
}

/*UOP_CMP_JNWITHIN: src < lo || src + imm > hi, unsigned (the sum wraps as
  the native ADD does)*/
int
codegen_CMP_JNWITHIN(UNUSED(codeblock_t *block), uop_t *uop)
{
    int src, lo, hi;

    if ((IREG_GET_SIZE(uop->src_reg_a_real) != IREG_SIZE_L) || (IREG_GET_SIZE(uop->src_reg_b_real) != IREG_SIZE_L) || (IREG_GET_SIZE(uop->src_reg_c_real) != IREG_SIZE_L) || !wasm_is_route(uop->p)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    src = wasm_reg_local(uop->src_reg_a_real);
    lo  = wasm_reg_local(uop->src_reg_b_real);
    hi  = wasm_reg_local(uop->src_reg_c_real);
    wasm_local_get(src);
    wasm_local_get(lo);
    wasm_op(WASM_I32_LT_U);
    wasm_local_get(src);
    if (uop->imm_data) {
        wasm_i32_const(uop->imm_data);
        wasm_op(WASM_I32_ADD);
    }
    wasm_local_get(hi);
    wasm_op(WASM_I32_GT_U);
    wasm_op(WASM_I32_OR);
    wasm_exit_if(uop->p);
    return 0;
}

/*UOP_CMN_IMM_JC: src + imm carries out of 32 bits*/
int
codegen_CMN_IMM_JC(UNUSED(codeblock_t *block), uop_t *uop)
{
    if ((IREG_GET_SIZE(uop->src_reg_a_real) != IREG_SIZE_L) || !wasm_is_route(uop->p)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    if (!uop->imm_data)
        return 0;
    wasm_carry_imm(wasm_reg_local(uop->src_reg_a_real), uop->imm_data);
    wasm_exit_if(uop->p);
    return 0;
}

/*UOP_CMP_JNWITHIN_TOP: src < lo || src + imm carries out of 32 bits*/
int
codegen_CMP_JNWITHIN_TOP(UNUSED(codeblock_t *block), uop_t *uop)
{
    int src;

    if ((IREG_GET_SIZE(uop->src_reg_a_real) != IREG_SIZE_L) || (IREG_GET_SIZE(uop->src_reg_b_real) != IREG_SIZE_L) || !wasm_is_route(uop->p)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    src = wasm_reg_local(uop->src_reg_a_real);
    wasm_local_get(src);
    wasm_local_get(wasm_reg_local(uop->src_reg_b_real));
    wasm_op(WASM_I32_LT_U);
    wasm_carry_imm(src, uop->imm_data);
    wasm_op(WASM_I32_OR);
    wasm_exit_if(uop->p);
    return 0;
}

#endif
