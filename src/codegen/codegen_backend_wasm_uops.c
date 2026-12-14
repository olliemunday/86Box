/*WebAssembly backend: control-flow, call, exit and barrier uops, and the
  handler table. Integer uops are in codegen_backend_wasm_uops_int.c, memory
  accesses and the checks that exit to a route in _uops_mem.c. Helpers and
  the handler contract: codegen_backend_wasm_uops.h.*/
#if defined __wasm32__

#    include <stdint.h>
#    include <86box/86box.h>
#    include "cpu.h"
#    include <86box/mem.h>
#    include <86box/plat_unused.h>
#    include "x86.h"
#    include "x86seg_common.h"
#    include "x86seg.h"
#    include "386_common.h"

#    include "codegen.h"
#    include "codegen_backend.h"
#    include "codegen_ir_defs.h"
#    include "codegen_reg.h"
#    include "codegen_backend_wasm_ops.h"
#    include "codegen_backend_wasm_uops.h"

/*Calls. C functions take their arguments from the LOAD_FUNC_ARG locals;
  parameters no LOAD_FUNC_ARG set get what the local holds (0 at the start
  of the block), as native code gets whatever is in the argument register.*/
static int
wasm_load_arg(uop_t *uop, int n)
{
    if (!wasm_reg_is_int(uop->src_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_a_real, WASM_EXT_ZX);
    wasm_local_set(WASM_LOCAL_ARG(n));
    return 0;
}
static int
codegen_LOAD_FUNC_ARG0(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_load_arg(uop, 0);
}
static int
codegen_LOAD_FUNC_ARG1(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_load_arg(uop, 1);
}
static int
codegen_LOAD_FUNC_ARG2(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_load_arg(uop, 2);
}
static int
codegen_LOAD_FUNC_ARG3(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_load_arg(uop, 3);
}

static int
wasm_load_arg_imm(uop_t *uop, int n)
{
    wasm_i32_const(uop->imm_data);
    wasm_local_set(WASM_LOCAL_ARG(n));
    return 0;
}
static int
codegen_LOAD_FUNC_ARG0_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_load_arg_imm(uop, 0);
}
static int
codegen_LOAD_FUNC_ARG1_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_load_arg_imm(uop, 1);
}
static int
codegen_LOAD_FUNC_ARG2_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_load_arg_imm(uop, 2);
}
static int
codegen_LOAD_FUNC_ARG3_IMM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_load_arg_imm(uop, 3);
}

/*UOP_CALL_FUNC, UOP_CALL_FUNC_ORDERED*/
static int
codegen_CALL_FUNC(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (wasm_call_c_args(uop->p, 0))
        wasm_uop_unsupported(uop);
    return 0;
}

/*UOP_CALL_FUNC_RESULT (UOP_CALL_FUNC_RESULT_ORDERED is the same uop on wasm,
  codegen_ir_defs.h)*/
static int
codegen_CALL_FUNC_RESULT(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (IREG_GET_SIZE(uop->dest_reg_a_real) != IREG_SIZE_L) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    if (wasm_call_c_args(uop->p, 1)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}

/*UOP_CALL_INSTRUCTION_FUNC, UOP_CALL_REP_STRING: p(imm), leave the block if
  it returns nonzero*/
static int
codegen_CALL_INSTRUCTION_FUNC(UNUSED(codeblock_t *block), uop_t *uop)
{
    wasm_i32_const(uop->imm_data);
    if (wasm_call_c(uop->p, 1, 1)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_exit_if_nonzero();
    return 0;
}

static int
codegen_LOAD_SEG(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_reg_is_int(uop->src_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_a_real, WASM_EXT_ZX);
    wasm_i32_const(0xffff);
    wasm_op(WASM_I32_AND);
    wasm_i32_const((uint32_t) (uintptr_t) uop->p);
    if (wasm_call_c((void *) loadseg, 2, 1)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_exit_if_nonzero();
    return 0;
}

/*UOP_JMP: always to a route*/
static int
codegen_JMP(codeblock_t *block, uop_t *uop)
{
    /*An unconditional jump out of the block is an ordinary hand-off (UOP_JMP
      writes registers back), so it can link like the block's end*/
    if ((uop->p == codegen_exit_rout) && !wasm_emit_link_exit(block))
        return 0;
    if (wasm_emit_route(uop->p))
        wasm_uop_unsupported(uop);
    return 0;
}

static int
codegen_JMP_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    wasm_br_dest(uop);
    return 0;
}

static int
codegen_NOP(UNUSED(codeblock_t *block), UNUSED(uop_t *uop))
{
    return 0;
}

/*UOP_SMI_EXIT_IMM, UOP_SMI_EXIT*/
static int
codegen_SMI_EXIT(UNUSED(codeblock_t *block), uop_t *uop)
{
    wasm_load_abs(WASM_I32_LOAD8_U, &cpu_state._smi_line);
    wasm_if();
    if (uop->type & UOP_TYPE_PARAMS_IMM) {
        wasm_addr(&cpu_state.pc);
        wasm_i32_const(uop->imm_data);
        wasm_store(WASM_I32_STORE, 0);
    }
    wasm_return();
    wasm_end();
    return 0;
}

/*Conditional jumps inside the block. Each pushes an i32 condition and
  hands it to wasm_br_if_dest().*/
static int
wasm_cmp_imm_dest(uop_t *uop, uint8_t op)
{
    int      real = uop->src_reg_a_real;
    uint32_t mask;

    if (!wasm_reg_is_int(real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    mask = (wasm_reg_bits(real) == 32) ? 0xffffffff : ((1u << wasm_reg_bits(real)) - 1);
    wasm_int_get(real, WASM_EXT_ZX);
    wasm_i32_const(uop->imm_data & mask);
    wasm_op(op);
    wasm_br_if_dest(uop);
    return 0;
}
static int
codegen_CMP_IMM_JZ_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_imm_dest(uop, WASM_I32_EQ);
}
static int
codegen_CMP_IMM_JNZ_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_imm_dest(uop, WASM_I32_NE);
}

/*src_reg_a op src_reg_b at the operands' width, both extended by mode*/
static int
wasm_cmp_dest(uop_t *uop, int mode, uint8_t op)
{
    if (!wasm_reg_is_int(uop->src_reg_a_real) || (wasm_reg_bits(uop->src_reg_a_real) != wasm_reg_bits(uop->src_reg_b_real))) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_a_real, mode);
    wasm_int_get(uop->src_reg_b_real, mode);
    wasm_op(op);
    wasm_br_if_dest(uop);
    return 0;
}
static int
codegen_CMP_JZ_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_ZX, WASM_I32_EQ);
}
static int
codegen_CMP_JNZ_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_ZX, WASM_I32_NE);
}
static int
codegen_CMP_JB_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_ZX, WASM_I32_LT_U);
}
static int
codegen_CMP_JNB_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_ZX, WASM_I32_GE_U);
}
static int
codegen_CMP_JBE_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_ZX, WASM_I32_LE_U);
}
static int
codegen_CMP_JNBE_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_ZX, WASM_I32_GT_U);
}
static int
codegen_CMP_JL_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_SX, WASM_I32_LT_S);
}
static int
codegen_CMP_JNL_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_SX, WASM_I32_GE_S);
}
static int
codegen_CMP_JLE_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_SX, WASM_I32_LE_S);
}
static int
codegen_CMP_JNLE_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_dest(uop, WASM_EXT_SX, WASM_I32_GT_S);
}

/*Overflow of src_reg_a - src_reg_b at their width: with both in the top
  bits, ((a ^ b) & (a ^ (a - b))) has it in bit 31*/
static int
wasm_cmp_overflow_dest(uop_t *uop, int overflow)
{
    if (!wasm_reg_is_int(uop->src_reg_a_real) || (wasm_reg_bits(uop->src_reg_a_real) != wasm_reg_bits(uop->src_reg_b_real))) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_a_real, WASM_EXT_TOP);
    wasm_local_set(WASM_LOCAL_T0);
    wasm_int_get(uop->src_reg_b_real, WASM_EXT_TOP);
    wasm_local_set(WASM_LOCAL_T1);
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
    wasm_op(overflow ? WASM_I32_LT_S : WASM_I32_GE_S);
    wasm_br_if_dest(uop);
    return 0;
}
static int
codegen_CMP_JO_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_overflow_dest(uop, 1);
}
static int
codegen_CMP_JNO_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_cmp_overflow_dest(uop, 0);
}

/*Sign bit of src_reg_a at its width*/
static int
wasm_test_sign_dest(uop_t *uop, uint8_t op)
{
    if (!wasm_reg_is_int(uop->src_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_int_get(uop->src_reg_a_real, WASM_EXT_TOP);
    wasm_i32_const(0);
    wasm_op(op);
    wasm_br_if_dest(uop);
    return 0;
}
static int
codegen_TEST_JS_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_test_sign_dest(uop, WASM_I32_LT_S);
}
static int
codegen_TEST_JNS_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_test_sign_dest(uop, WASM_I32_GE_S);
}

/*The handler table. A NULL entry leaves every block containing that uop to
  the interpreter (codegen_backend_ir_check()); the bench statistics rank
  them by the blocks they cost. Each TODO names the file that owns it
  (pc-emulation/86box-wasm-jit-design.md, file ownership).*/
const uOpFn uop_handlers[UOP_MAX] = {
    /*Calls, control flow, exits, barriers: this file*/
    [UOP_CALL_FUNC & UOP_MASK]                 = codegen_CALL_FUNC,
    [UOP_CALL_FUNC_ORDERED & UOP_MASK]         = codegen_CALL_FUNC,
    [UOP_CALL_FUNC_RESULT & UOP_MASK]          = codegen_CALL_FUNC_RESULT,
    [UOP_CALL_FUNC_RESULT_ORDERED & UOP_MASK]  = codegen_CALL_FUNC_RESULT,
    [UOP_CALL_INSTRUCTION_FUNC & UOP_MASK]     = codegen_CALL_INSTRUCTION_FUNC,
    [UOP_CALL_REP_STRING & UOP_MASK]           = codegen_CALL_INSTRUCTION_FUNC,
    [UOP_LOAD_FUNC_ARG_0 & UOP_MASK]           = codegen_LOAD_FUNC_ARG0,
    [UOP_LOAD_FUNC_ARG_1 & UOP_MASK]           = codegen_LOAD_FUNC_ARG1,
    [UOP_LOAD_FUNC_ARG_2 & UOP_MASK]           = codegen_LOAD_FUNC_ARG2,
    [UOP_LOAD_FUNC_ARG_3 & UOP_MASK]           = codegen_LOAD_FUNC_ARG3,
    [UOP_LOAD_FUNC_ARG_0_IMM & UOP_MASK]       = codegen_LOAD_FUNC_ARG0_IMM,
    [UOP_LOAD_FUNC_ARG_1_IMM & UOP_MASK]       = codegen_LOAD_FUNC_ARG1_IMM,
    [UOP_LOAD_FUNC_ARG_2_IMM & UOP_MASK]       = codegen_LOAD_FUNC_ARG2_IMM,
    [UOP_LOAD_FUNC_ARG_3_IMM & UOP_MASK]       = codegen_LOAD_FUNC_ARG3_IMM,
    [UOP_LOAD_SEG & UOP_MASK]                  = codegen_LOAD_SEG,
    [UOP_JMP & UOP_MASK]                       = codegen_JMP,
    [UOP_JMP_DEST & UOP_MASK]                  = codegen_JMP_DEST,
    [UOP_NOP_BARRIER & UOP_MASK]               = codegen_NOP,
    [UOP_SMI_EXIT_IMM & UOP_MASK]              = codegen_SMI_EXIT,
    [UOP_SMI_EXIT & UOP_MASK]                  = codegen_SMI_EXIT,
    [UOP_CMP_IMM_JZ_DEST & UOP_MASK]           = codegen_CMP_IMM_JZ_DEST,
    [UOP_CMP_IMM_JNZ_DEST & UOP_MASK]          = codegen_CMP_IMM_JNZ_DEST,
    [UOP_CMP_JB_DEST & UOP_MASK]               = codegen_CMP_JB_DEST,
    [UOP_CMP_JNB_DEST & UOP_MASK]              = codegen_CMP_JNB_DEST,
    [UOP_CMP_JO_DEST & UOP_MASK]               = codegen_CMP_JO_DEST,
    [UOP_CMP_JNO_DEST & UOP_MASK]              = codegen_CMP_JNO_DEST,
    [UOP_CMP_JZ_DEST & UOP_MASK]               = codegen_CMP_JZ_DEST,
    [UOP_CMP_JNZ_DEST & UOP_MASK]              = codegen_CMP_JNZ_DEST,
    [UOP_CMP_JL_DEST & UOP_MASK]               = codegen_CMP_JL_DEST,
    [UOP_CMP_JNL_DEST & UOP_MASK]              = codegen_CMP_JNL_DEST,
    [UOP_CMP_JBE_DEST & UOP_MASK]              = codegen_CMP_JBE_DEST,
    [UOP_CMP_JNBE_DEST & UOP_MASK]             = codegen_CMP_JNBE_DEST,
    [UOP_CMP_JLE_DEST & UOP_MASK]              = codegen_CMP_JLE_DEST,
    [UOP_CMP_JNLE_DEST & UOP_MASK]             = codegen_CMP_JNLE_DEST,
    [UOP_TEST_JS_DEST & UOP_MASK]              = codegen_TEST_JS_DEST,
    [UOP_TEST_JNS_DEST & UOP_MASK]             = codegen_TEST_JNS_DEST,
    /* TODO cold: UOP_CMP_IMM_JZ_DEST_COLD, UOP_TEST_IMM_JZ_DEST_COLD,
       UOP_FCMP_JWITHIN_DEST_COLD are only generated with
       CODEGEN_BACKEND_HAS_COLD_REGION, which this backend does not define */
    /* TODO log: UOP_LOG_INSTR (DEBUG_EXTRA only) */

    /*Integer moves and arithmetic: codegen_backend_wasm_uops_int.c*/
    [UOP_MOV & UOP_MASK]                       = codegen_MOV,
    [UOP_MOV_IMM & UOP_MASK]                   = codegen_MOV_IMM,
    [UOP_MOV_PTR & UOP_MASK]                   = codegen_MOV_PTR,
    [UOP_MOV_REG_PTR & UOP_MASK]               = codegen_MOV_REG_PTR,
    [UOP_MOVZX_REG_PTR_8 & UOP_MASK]           = codegen_MOVZX_REG_PTR_8,
    [UOP_MOVZX_REG_PTR_16 & UOP_MASK]          = codegen_MOVZX_REG_PTR_16,
    [UOP_MOVZX & UOP_MASK]                     = codegen_MOVZX,
    [UOP_MOVSX & UOP_MASK]                     = codegen_MOVSX,
    [UOP_ADD & UOP_MASK]                       = codegen_ADD,
    [UOP_ADD_IMM & UOP_MASK]                   = codegen_ADD_IMM,
    [UOP_ADD_LSHIFT & UOP_MASK]                = codegen_ADD_LSHIFT,
    [UOP_SUB & UOP_MASK]                       = codegen_SUB,
    [UOP_SUB_IMM & UOP_MASK]                   = codegen_SUB_IMM,
    [UOP_AND & UOP_MASK]                       = codegen_AND,
    [UOP_AND_IMM & UOP_MASK]                   = codegen_AND_IMM,
    [UOP_OR & UOP_MASK]                        = codegen_OR,
    [UOP_OR_IMM & UOP_MASK]                    = codegen_OR_IMM,
    [UOP_XOR & UOP_MASK]                       = codegen_XOR,
    [UOP_XOR_IMM & UOP_MASK]                   = codegen_XOR_IMM,
    [UOP_SHL & UOP_MASK]                       = codegen_SHL,
    [UOP_SHL_IMM & UOP_MASK]                   = codegen_SHL_IMM,
    [UOP_SHR & UOP_MASK]                       = codegen_SHR,
    [UOP_SHR_IMM & UOP_MASK]                   = codegen_SHR_IMM,
    [UOP_SAR & UOP_MASK]                       = codegen_SAR,
    [UOP_SAR_IMM & UOP_MASK]                   = codegen_SAR_IMM,
    [UOP_ROL & UOP_MASK]                       = codegen_ROL,
    [UOP_ROL_IMM & UOP_MASK]                   = codegen_ROL_IMM,
    [UOP_ROR & UOP_MASK]                       = codegen_ROR,
    [UOP_ROR_IMM & UOP_MASK]                   = codegen_ROR_IMM,
    [UOP_STORE_P_IMM & UOP_MASK]               = codegen_STORE_P_IMM,
    [UOP_STORE_P_IMM_8 & UOP_MASK]             = codegen_STORE_P_IMM_8,
    [UOP_STORE_P_IMM_16 & UOP_MASK]            = codegen_STORE_P_IMM_16,
    /*CODEGEN_BACKEND_HAS_INT_UOPS*/
    [UOP_CMP_SET & UOP_MASK]                   = codegen_CMP_SET,
    [UOP_TEST_SET & UOP_MASK]                  = codegen_TEST_SET,
    [UOP_BSWAP & UOP_MASK]                     = codegen_BSWAP,
    [UOP_IMUL & UOP_MASK]                      = codegen_IMUL,
    [UOP_IMUL_OV & UOP_MASK]                   = codegen_IMUL_OV,
    [UOP_MUL_HI & UOP_MASK]                    = codegen_MUL_HI,
    [UOP_IMUL_HI & UOP_MASK]                   = codegen_IMUL_HI,
    [UOP_BSF & UOP_MASK]                       = codegen_BSF,
    [UOP_BSR & UOP_MASK]                       = codegen_BSR,

    /*Memory and the checks that exit to a route: codegen_backend_wasm_uops_mem.c*/
    [UOP_MEM_LOAD_ABS & UOP_MASK]              = codegen_MEM_LOAD_ABS,
    [UOP_MEM_LOAD_REG & UOP_MASK]              = codegen_MEM_LOAD_REG,
    [UOP_MEM_LOAD_REG_EA & UOP_MASK]           = codegen_MEM_LOAD_REG_EA,
    [UOP_MEM_STORE_ABS & UOP_MASK]             = codegen_MEM_STORE_ABS,
    [UOP_MEM_STORE_REG & UOP_MASK]             = codegen_MEM_STORE_REG,
    [UOP_MEM_STORE_IMM_8 & UOP_MASK]           = codegen_MEM_STORE_IMM_8,
    [UOP_MEM_STORE_IMM_16 & UOP_MASK]          = codegen_MEM_STORE_IMM_16,
    [UOP_MEM_STORE_IMM_32 & UOP_MASK]          = codegen_MEM_STORE_IMM_32,
    [UOP_CMP_IMM_JZ & UOP_MASK]                = codegen_CMP_IMM_JZ,
    [UOP_CMP_JB & UOP_MASK]                    = codegen_CMP_JB,
    [UOP_CMP_JNBE & UOP_MASK]                  = codegen_CMP_JNBE,
    [UOP_CMP_JNWITHIN & UOP_MASK]              = codegen_CMP_JNWITHIN,
    [UOP_CMN_IMM_JC & UOP_MASK]                = codegen_CMN_IMM_JC,
    [UOP_CMP_JNWITHIN_TOP & UOP_MASK]          = codegen_CMP_JNWITHIN_TOP,
    [UOP_MEM_LOAD_SINGLE & UOP_MASK]           = codegen_MEM_LOAD_SINGLE,
    [UOP_MEM_LOAD_DOUBLE & UOP_MASK]           = codegen_MEM_LOAD_DOUBLE,
    [UOP_MEM_STORE_SINGLE & UOP_MASK]          = codegen_MEM_STORE_SINGLE,
    [UOP_MEM_STORE_DOUBLE & UOP_MASK]          = codegen_MEM_STORE_DOUBLE,

    /*x87: codegen_backend_wasm_uops_fpu.c*/
    [UOP_FP_ENTER & UOP_MASK]                  = codegen_FP_ENTER,
    [UOP_FP_ENTER_ORDERED & UOP_MASK]          = codegen_FP_ENTER,
    [UOP_FADD & UOP_MASK]                      = codegen_FADD,
    [UOP_FSUB & UOP_MASK]                      = codegen_FSUB,
    [UOP_FMUL & UOP_MASK]                      = codegen_FMUL,
    [UOP_FDIV & UOP_MASK]                      = codegen_FDIV,
    [UOP_FABS & UOP_MASK]                      = codegen_FABS,
    [UOP_FCHS & UOP_MASK]                      = codegen_FCHS,
    [UOP_FSQRT & UOP_MASK]                     = codegen_FSQRT,
    [UOP_FROUND_S & UOP_MASK]                  = codegen_FROUND_S,
    [UOP_FCOM & UOP_MASK]                      = codegen_FCOM,
    [UOP_FCOM_SIGNED_ZERO & UOP_MASK]          = codegen_FCOM_SIGNED_ZERO,
    [UOP_FCOM_CHKCOP & UOP_MASK]               = codegen_FCOM_CHKCOP,
    [UOP_FTST & UOP_MASK]                      = codegen_FTST,
    [UOP_FCMP_JWITHIN_DEST & UOP_MASK]         = codegen_FCMP_JWITHIN_DEST,
    [UOP_MOV_DOUBLE_INT & UOP_MASK]            = codegen_MOV_DOUBLE_INT,
    [UOP_MOV_INT_DOUBLE & UOP_MASK]            = codegen_MOV_INT_DOUBLE,
    [UOP_MOV_INT_DOUBLE_64 & UOP_MASK]         = codegen_MOV_INT_DOUBLE_64,
    [UOP_FP_CONTROL_SET & UOP_MASK]            = codegen_FP_CONTROL_SET,
    [UOP_FDIV_JSLOW_DEST & UOP_MASK]           = codegen_FDIV_JSLOW_DEST,
    [UOP_FDIV_FLAGS_JSLOW_DEST & UOP_MASK]     = codegen_FDIV_FLAGS_JSLOW_DEST,

    /*MMX: codegen_backend_wasm_uops_mmx.c (Q-sized AND/OR/XOR and memory
      accesses reach it through the int and mem handlers)*/
    [UOP_MMX_ENTER & UOP_MASK]                 = codegen_MMX_ENTER,
    [UOP_PADDB & UOP_MASK]                     = codegen_PADDB,
    [UOP_PADDW & UOP_MASK]                     = codegen_PADDW,
    [UOP_PADDD & UOP_MASK]                     = codegen_PADDD,
    [UOP_PADDSB & UOP_MASK]                    = codegen_PADDSB,
    [UOP_PADDSW & UOP_MASK]                    = codegen_PADDSW,
    [UOP_PADDUSB & UOP_MASK]                   = codegen_PADDUSB,
    [UOP_PADDUSW & UOP_MASK]                   = codegen_PADDUSW,
    [UOP_PSUBB & UOP_MASK]                     = codegen_PSUBB,
    [UOP_PSUBW & UOP_MASK]                     = codegen_PSUBW,
    [UOP_PSUBD & UOP_MASK]                     = codegen_PSUBD,
    [UOP_PSUBSB & UOP_MASK]                    = codegen_PSUBSB,
    [UOP_PSUBSW & UOP_MASK]                    = codegen_PSUBSW,
    [UOP_PSUBUSB & UOP_MASK]                   = codegen_PSUBUSB,
    [UOP_PSUBUSW & UOP_MASK]                   = codegen_PSUBUSW,
    [UOP_PSLLW_IMM & UOP_MASK]                 = codegen_PSLLW_IMM,
    [UOP_PSLLD_IMM & UOP_MASK]                 = codegen_PSLLD_IMM,
    [UOP_PSLLQ_IMM & UOP_MASK]                 = codegen_PSLLQ_IMM,
    [UOP_PSRAW_IMM & UOP_MASK]                 = codegen_PSRAW_IMM,
    [UOP_PSRAD_IMM & UOP_MASK]                 = codegen_PSRAD_IMM,
    [UOP_PSRLW_IMM & UOP_MASK]                 = codegen_PSRLW_IMM,
    [UOP_PSRLD_IMM & UOP_MASK]                 = codegen_PSRLD_IMM,
    [UOP_PSRLQ_IMM & UOP_MASK]                 = codegen_PSRLQ_IMM,
    [UOP_PCMPEQB & UOP_MASK]                   = codegen_PCMPEQB,
    [UOP_PCMPEQW & UOP_MASK]                   = codegen_PCMPEQW,
    [UOP_PCMPEQD & UOP_MASK]                   = codegen_PCMPEQD,
    [UOP_PCMPGTB & UOP_MASK]                   = codegen_PCMPGTB,
    [UOP_PCMPGTW & UOP_MASK]                   = codegen_PCMPGTW,
    [UOP_PCMPGTD & UOP_MASK]                   = codegen_PCMPGTD,
    [UOP_PUNPCKLBW & UOP_MASK]                 = codegen_PUNPCKLBW,
    [UOP_PUNPCKLWD & UOP_MASK]                 = codegen_PUNPCKLWD,
    [UOP_PUNPCKLDQ & UOP_MASK]                 = codegen_PUNPCKLDQ,
    [UOP_PUNPCKHBW & UOP_MASK]                 = codegen_PUNPCKHBW,
    [UOP_PUNPCKHWD & UOP_MASK]                 = codegen_PUNPCKHWD,
    [UOP_PUNPCKHDQ & UOP_MASK]                 = codegen_PUNPCKHDQ,
    [UOP_PACKSSWB & UOP_MASK]                  = codegen_PACKSSWB,
    [UOP_PACKSSDW & UOP_MASK]                  = codegen_PACKSSDW,
    [UOP_PACKUSWB & UOP_MASK]                  = codegen_PACKUSWB,
    [UOP_PMULLW & UOP_MASK]                    = codegen_PMULLW,
    [UOP_PMULHW & UOP_MASK]                    = codegen_PMULHW,
    [UOP_PMADDWD & UOP_MASK]                   = codegen_PMADDWD,
    [UOP_ANDN & UOP_MASK]                      = codegen_ANDN,
    /* TODO mmx (codegen_backend_wasm_uops_mmx.c), 3DNow!: UOP_PF*, UOP_PI2F*,
       UOP_PSWAPD, UOP_PMULHRW, UOP_PAVGUSB */
};

#endif
