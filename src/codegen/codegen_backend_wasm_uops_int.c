/*WebAssembly backend: integer move, arithmetic, logic and shift uops.

  The pattern: read each source with wasm_int_get() (which extracts the
  operand's sized value from its host register), compute on i32, and store
  with wasm_int_set() (which inserts the low bits by the destination's size
  and keeps the rest of the host register). Operands of other sizes (D/Q,
  the FP set) go to wasm_uop_unsupported(): Q-sized integer work is the MMX
  handlers' (codegen_backend_wasm_uops_mmx.c).

  To add a binary operation: one line with wasm_binop()/wasm_binop_imm() if
  the result's low bits depend only on the operands' low bits (add, sub,
  logic, shl), or a function choosing the extension (WASM_EXT_SX for an
  arithmetic shift, _REPL for a rotate) as SHR/SAR/ROL do below.*/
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

/*dest = a op b, a and b extended by mode*/
static int
wasm_binop(uop_t *uop, int mode, uint8_t op)
{
    /*MMX PAND/POR/PXOR (codegen_backend_wasm_uops_mmx.c)*/
    if (IREG_GET_SIZE(uop->dest_reg_a_real) == IREG_SIZE_Q)
        return wasm_mmx_logic(uop, op);
    if (!wasm_reg_is_int(uop->dest_reg_a_real) || !wasm_reg_is_int(uop->src_reg_a_real) || !wasm_reg_is_int(uop->src_reg_b_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_a_real, mode);
    wasm_int_get(uop->src_reg_b_real, WASM_EXT_ZX);
    wasm_op(op);
    wasm_int_set(uop->dest_reg_a_real);
    return 0;
}

/*dest = a op imm*/
static int
wasm_binop_imm(uop_t *uop, int mode, uint8_t op, uint32_t imm)
{
    if (!wasm_reg_is_int(uop->dest_reg_a_real) || !wasm_reg_is_int(uop->src_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_a_real, mode);
    wasm_i32_const(imm);
    wasm_op(op);
    wasm_int_set(uop->dest_reg_a_real);
    return 0;
}

/*Moves*/
int
codegen_MOV(UNUSED(codeblock_t *block), uop_t *uop)
{
    int dest = uop->dest_reg_a_real;
    int src  = uop->src_reg_a_real;

    if (wasm_reg_is_int(dest) && wasm_reg_is_int(src)) {
        wasm_int_get(src, WASM_EXT_ZX);
        wasm_int_set(dest);
    } else if (wasm_reg_is_fp(dest) && wasm_reg_is_fp(src) && (IREG_GET_SIZE(dest) == IREG_GET_SIZE(src))) {
        /*Bit exact: a copy of an f64 local never touches the payload*/
        wasm_local_get(wasm_reg_local(src));
        wasm_local_set(wasm_reg_local(dest));
    } else
        wasm_uop_unsupported(uop);
    return 0;
}

int
codegen_MOV_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    int dest = uop->dest_reg_a_real;

    if (wasm_reg_is_int(dest)) {
        wasm_i32_const(uop->imm_data);
        wasm_int_set(dest);
    } else if (IREG_GET_SIZE(dest) == IREG_SIZE_Q) {
        wasm_i64_const((uint32_t) uop->imm_data);
        wasm_op(WASM_F64_REINTERPRET_I64);
        wasm_local_set(wasm_reg_local(dest));
    } else
        wasm_uop_unsupported(uop);
    return 0;
}

int
codegen_MOV_PTR(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (IREG_GET_SIZE(uop->dest_reg_a_real) != IREG_SIZE_L) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_i32_const((uint32_t) (uintptr_t) uop->p);
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}

int
codegen_MOV_REG_PTR(UNUSED(codeblock_t *block), uop_t *uop)
{
    int dest = uop->dest_reg_a_real;

    switch (IREG_GET_SIZE(dest)) {
        case IREG_SIZE_L:
            wasm_load_abs(WASM_I32_LOAD, uop->p);
            wasm_local_set(wasm_reg_local(dest));
            break;
        case IREG_SIZE_W:
            wasm_load_abs(WASM_I32_LOAD16_U, uop->p);
            wasm_int_set(dest);
            break;
        case IREG_SIZE_B:
        case IREG_SIZE_BH:
            wasm_load_abs(WASM_I32_LOAD8_U, uop->p);
            wasm_int_set(dest);
            break;
        case IREG_SIZE_D:
        case IREG_SIZE_Q:
            wasm_load_abs(WASM_F64_LOAD, uop->p);
            wasm_local_set(wasm_reg_local(dest));
            break;
        default:
            wasm_uop_unsupported(uop);
            break;
    }
    return 0;
}

int
codegen_MOVZX_REG_PTR_8(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_reg_is_int(uop->dest_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_load_abs(WASM_I32_LOAD8_U, uop->p);
    wasm_int_set(uop->dest_reg_a_real);
    return 0;
}

int
codegen_MOVZX_REG_PTR_16(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_reg_is_int(uop->dest_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_load_abs(WASM_I32_LOAD16_U, uop->p);
    wasm_int_set(uop->dest_reg_a_real);
    return 0;
}

int
codegen_MOVZX(UNUSED(codeblock_t *block), uop_t *uop)
{
    int dest = uop->dest_reg_a_real;
    int src  = uop->src_reg_a_real;

    if (wasm_reg_is_int(dest) && wasm_reg_is_int(src)) {
        wasm_int_get(src, WASM_EXT_ZX);
        wasm_int_set(dest);
    } else if ((IREG_GET_SIZE(dest) == IREG_SIZE_Q) && (IREG_GET_SIZE(src) == IREG_SIZE_L)) {
        /*MOVD mm, r32*/
        wasm_local_get(wasm_reg_local(src));
        wasm_op(WASM_I64_EXTEND_I32_U);
        wasm_op(WASM_F64_REINTERPRET_I64);
        wasm_local_set(wasm_reg_local(dest));
    } else if ((IREG_GET_SIZE(dest) == IREG_SIZE_L) && (IREG_GET_SIZE(src) == IREG_SIZE_Q)) {
        /*MOVD r32, mm*/
        wasm_local_get(wasm_reg_local(src));
        wasm_op(WASM_I64_REINTERPRET_F64);
        wasm_op(WASM_I32_WRAP_I64);
        wasm_local_set(wasm_reg_local(dest));
    } else
        wasm_uop_unsupported(uop);
    return 0;
}

int
codegen_MOVSX(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_reg_is_int(uop->dest_reg_a_real) || !wasm_reg_is_int(uop->src_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_a_real, WASM_EXT_SX);
    wasm_int_set(uop->dest_reg_a_real);
    return 0;
}

/*Arithmetic and logic*/
int
codegen_ADD(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_ZX, WASM_I32_ADD);
}
int
codegen_ADD_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_ZX, WASM_I32_ADD, uop->imm_data);
}
int
codegen_SUB(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_ZX, WASM_I32_SUB);
}
int
codegen_SUB_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_ZX, WASM_I32_SUB, uop->imm_data);
}
int
codegen_AND(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_ZX, WASM_I32_AND);
}
int
codegen_AND_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_ZX, WASM_I32_AND, uop->imm_data);
}
int
codegen_OR(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_ZX, WASM_I32_OR);
}
int
codegen_OR_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_ZX, WASM_I32_OR, uop->imm_data);
}
int
codegen_XOR(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_ZX, WASM_I32_XOR);
}
int
codegen_XOR_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_ZX, WASM_I32_XOR, uop->imm_data);
}

/*dest = a + (b << imm), for effective addresses*/
int
codegen_ADD_LSHIFT(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_reg_is_int(uop->dest_reg_a_real) || !wasm_reg_is_int(uop->src_reg_a_real) || !wasm_reg_is_int(uop->src_reg_b_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_a_real, WASM_EXT_ZX);
    wasm_int_get(uop->src_reg_b_real, WASM_EXT_ZX);
    if (uop->imm_data) {
        wasm_i32_const(uop->imm_data);
        wasm_op(WASM_I32_SHL);
    }
    wasm_op(WASM_I32_ADD);
    wasm_int_set(uop->dest_reg_a_real);
    return 0;
}

/*Shifts and rotates. The count is used mod 32, as the native backends'
  shift instructions do; the generic code masks x86 counts first. For 8 and
  16 bits a count past the width gives 0 (SHL/SHR) or the sign (SAR) in the
  low bits, and a rotate of the replicated value is the sized rotate.*/
int
codegen_SHL(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_ZX, WASM_I32_SHL);
}
int
codegen_SHL_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_ZX, WASM_I32_SHL, uop->imm_data);
}
int
codegen_SHR(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_ZX, WASM_I32_SHR_U);
}
int
codegen_SHR_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_ZX, WASM_I32_SHR_U, uop->imm_data);
}
int
codegen_SAR(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_SX, WASM_I32_SHR_S);
}
int
codegen_SAR_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_SX, WASM_I32_SHR_S, uop->imm_data);
}
int
codegen_ROL(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_REPL, WASM_I32_ROTL);
}
int
codegen_ROL_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_REPL, WASM_I32_ROTL, uop->imm_data);
}
int
codegen_ROR(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop(uop, WASM_EXT_REPL, WASM_I32_ROTR);
}
int
codegen_ROR_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_binop_imm(uop, WASM_EXT_REPL, WASM_I32_ROTR, uop->imm_data);
}

/*Immediate stores to fixed addresses (cpu_state and other globals)*/
static int
wasm_store_p_imm(uop_t *uop, uint8_t op)
{
    wasm_addr(uop->p);
    wasm_i32_const(uop->imm_data);
    wasm_store(op, 0);
    return 0;
}
int
codegen_STORE_P_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_store_p_imm(uop, WASM_I32_STORE);
}
int
codegen_STORE_P_IMM_8(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_store_p_imm(uop, WASM_I32_STORE8);
}
int
codegen_STORE_P_IMM_16(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_store_p_imm(uop, WASM_I32_STORE16);
}

/*CODEGEN_BACKEND_HAS_INT_UOPS: SETcc, BSWAP, BSF/BSR and the multiplies*/

/*Push the condition cc (uop_cc_t) of A - B, with A and B the operands in
  the top bits of an i32 (wasm_int_get(WASM_EXT_TOP)), so every flag is the
  operand width's: A in WASM_LOCAL_T0, B in WASM_LOCAL_T1*/
static int
wasm_cc_of_sub(int cc)
{
    switch (cc) {
        case UOP_CC_O:
        case UOP_CC_NO:
            /*Overflow of A - B in bit 31 of (A ^ B) & (A ^ (A - B))*/
            wasm_local_get(WASM_LOCAL_T0);
            wasm_local_get(WASM_LOCAL_T1);
            wasm_op(WASM_I32_XOR);
            wasm_local_get(WASM_LOCAL_T0);
            wasm_local_get(WASM_LOCAL_T0);
            wasm_local_get(WASM_LOCAL_T1);
            wasm_op(WASM_I32_SUB);
            wasm_op(WASM_I32_XOR);
            wasm_op(WASM_I32_AND);
            wasm_i32_const(0);
            wasm_op((cc == UOP_CC_O) ? WASM_I32_LT_S : WASM_I32_GE_S);
            return 0;
        case UOP_CC_S:
        case UOP_CC_NS:
            wasm_local_get(WASM_LOCAL_T0);
            wasm_local_get(WASM_LOCAL_T1);
            wasm_op(WASM_I32_SUB);
            wasm_i32_const(0);
            wasm_op((cc == UOP_CC_S) ? WASM_I32_LT_S : WASM_I32_GE_S);
            return 0;
        default:
            break;
    }
    wasm_local_get(WASM_LOCAL_T0);
    wasm_local_get(WASM_LOCAL_T1);
    switch (cc) {
        case UOP_CC_B:
            wasm_op(WASM_I32_LT_U);
            break;
        case UOP_CC_NB:
            wasm_op(WASM_I32_GE_U);
            break;
        case UOP_CC_Z:
            wasm_op(WASM_I32_EQ);
            break;
        case UOP_CC_NZ:
            wasm_op(WASM_I32_NE);
            break;
        case UOP_CC_BE:
            wasm_op(WASM_I32_LE_U);
            break;
        case UOP_CC_NBE:
            wasm_op(WASM_I32_GT_U);
            break;
        case UOP_CC_L:
            wasm_op(WASM_I32_LT_S);
            break;
        case UOP_CC_NL:
            wasm_op(WASM_I32_GE_S);
            break;
        case UOP_CC_LE:
            wasm_op(WASM_I32_LE_S);
            break;
        case UOP_CC_NLE:
            wasm_op(WASM_I32_GT_S);
            break;
        default:
            wasm_op(WASM_DROP);
            wasm_op(WASM_DROP);
            wasm_i32_const(0);
            return -1;
    }
    return 0;
}

/*UOP_CMP_SET: dest (L) = (a CMP b satisfies imm), a and b both B, W or L*/
int
codegen_CMP_SET(UNUSED(codeblock_t *block), uop_t *uop)
{
    int a = uop->src_reg_a_real;
    int b = uop->src_reg_b_real;

    if ((IREG_GET_SIZE(uop->dest_reg_a_real) != IREG_SIZE_L) || !wasm_reg_is_int(a) || (wasm_reg_bits(a) != wasm_reg_bits(b)) ||
        (IREG_GET_SIZE(a) == IREG_SIZE_BH) != (IREG_GET_SIZE(b) == IREG_SIZE_BH)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(a, WASM_EXT_TOP);
    wasm_local_set(WASM_LOCAL_T0);
    wasm_int_get(b, WASM_EXT_TOP);
    wasm_local_set(WASM_LOCAL_T1);
    if (wasm_cc_of_sub(uop->imm_data & 0xf)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}

/*UOP_TEST_SET: dest (L) = (a TEST a satisfies imm): Z, NZ, S or NS*/
int
codegen_TEST_SET(UNUSED(codeblock_t *block), uop_t *uop)
{
    int a = uop->src_reg_a_real;

    if ((IREG_GET_SIZE(uop->dest_reg_a_real) != IREG_SIZE_L) || !wasm_reg_is_int(a)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(a, WASM_EXT_TOP);
    switch (uop->imm_data & 0xf) {
        case UOP_CC_Z:
            wasm_op(WASM_I32_EQZ);
            break;
        case UOP_CC_NZ:
            wasm_i32_const(0);
            wasm_op(WASM_I32_NE);
            break;
        case UOP_CC_S:
            wasm_i32_const(0);
            wasm_op(WASM_I32_LT_S);
            break;
        case UOP_CC_NS:
            wasm_i32_const(0);
            wasm_op(WASM_I32_GE_S);
            break;
        default:
            wasm_drop();
            wasm_uop_unsupported(uop);
            return 0;
    }
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}

/*All-L operands of the uops below*/
static int
wasm_all_l(uop_t *uop, int nsrc)
{
    return (IREG_GET_SIZE(uop->dest_reg_a_real) == IREG_SIZE_L) && (IREG_GET_SIZE(uop->src_reg_a_real) == IREG_SIZE_L) &&
           ((nsrc < 2) || (IREG_GET_SIZE(uop->src_reg_b_real) == IREG_SIZE_L));
}

/*UOP_BSWAP: dest = src with its bytes reversed*/
int
codegen_BSWAP(UNUSED(codeblock_t *block), uop_t *uop)
{
    int src = wasm_reg_local(uop->src_reg_a_real);

    if (!wasm_all_l(uop, 1)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    /*Swap the bytes of each half, then the halves*/
    wasm_local_get(src);
    wasm_i32_const(0xff00ff00);
    wasm_op(WASM_I32_AND);
    wasm_i32_const(8);
    wasm_op(WASM_I32_SHR_U);
    wasm_local_get(src);
    wasm_i32_const(0x00ff00ff);
    wasm_op(WASM_I32_AND);
    wasm_i32_const(8);
    wasm_op(WASM_I32_SHL);
    wasm_op(WASM_I32_OR);
    wasm_i32_const(16);
    wasm_op(WASM_I32_ROTL);
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}

/*The 64-bit product of a and b, each extended by ext (an i64 extend op)*/
static void
wasm_mul64(uop_t *uop, uint8_t ext)
{
    wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
    wasm_op(ext);
    wasm_local_get(wasm_reg_local(uop->src_reg_b_real));
    wasm_op(ext);
    wasm_op(WASM_I64_MUL);
}

/*UOP_IMUL: dest = low 32 bits of a * b*/
int
codegen_IMUL(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_all_l(uop, 2)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
    wasm_local_get(wasm_reg_local(uop->src_reg_b_real));
    wasm_op(WASM_I32_MUL);
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}

/*UOP_IMUL_OV: dest = 1 if the signed product does not fit 32 bits*/
int
codegen_IMUL_OV(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_all_l(uop, 2)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_mul64(uop, WASM_I64_EXTEND_I32_S);
    wasm_local_tee(WASM_LOCAL_LT0);
    wasm_local_get(WASM_LOCAL_LT0);
    wasm_op(WASM_I32_WRAP_I64);
    wasm_op(WASM_I64_EXTEND_I32_S);
    wasm_op(WASM_I64_NE);
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}

/*UOP_MUL_HI, UOP_IMUL_HI: dest = high 32 bits of the product*/
static int
wasm_mul_hi(uop_t *uop, int is_signed)
{
    if (!wasm_all_l(uop, 2)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_mul64(uop, is_signed ? WASM_I64_EXTEND_I32_S : WASM_I64_EXTEND_I32_U);
    wasm_i64_const(32);
    wasm_op(WASM_I64_SHR_U);
    wasm_op(WASM_I32_WRAP_I64);
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}
int
codegen_MUL_HI(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mul_hi(uop, 0);
}
int
codegen_IMUL_HI(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mul_hi(uop, 1);
}

/*UOP_BSF, UOP_BSR: dest = a ? index of its lowest / highest set bit : b*/
static int
wasm_bit_scan(uop_t *uop, int reverse)
{
    int a = wasm_reg_local(uop->src_reg_a_real);

    if (!wasm_all_l(uop, 2)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(a);
    if (reverse) {
        wasm_op(WASM_I32_CLZ);
        wasm_i32_const(31);
        wasm_op(WASM_I32_XOR);
    } else
        wasm_op(WASM_I32_CTZ);
    wasm_local_get(wasm_reg_local(uop->src_reg_b_real));
    wasm_local_get(a);
    wasm_op(WASM_SELECT);
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}
int
codegen_BSF(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_bit_scan(uop, 0);
}
int
codegen_BSR(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_bit_scan(uop, 1);
}

#endif
