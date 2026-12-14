#ifndef _CODEGEN_BACKEND_WASM_UOPS_H_
#define _CODEGEN_BACKEND_WASM_UOPS_H_

/*Shared by the wasm backend's uop handler files (codegen_backend_wasm_uops*.c).

  A handler is int codegen_X(codeblock_t *block, uop_t *uop). It emits wasm
  through codegen_backend_wasm_ops.h and returns 0. When it cannot handle the
  operands it got (an operand size it does not implement, say), it calls
  wasm_uop_unsupported(uop) and returns 0: the block is finished but not
  instantiated, so it is left to the interpreter, and the uop is counted in
  the statistics. A handler never calls fatal() for that.

  Operands: uop->*_real is (host reg number | IREG size). Integer operands
  are read with wasm_int_get() and written with wasm_int_set(), which do the
  sub-register extraction/insertion for the sizes L, W, B and BH. D and Q
  sized operands are FP locals (wasm_reg_local()).

  Exits: uop->p of a non-_DEST jump uop is one of the routes
  (codegen_exit_rout, codegen_gpf_rout, codegen_ss_rout). wasm_exit_if()
  takes an i32 condition from the stack and leaves the block through that
  route if it is nonzero. Jumps inside the block (the _DEST uops):
  wasm_br_if_dest(uop) takes an i32 condition and branches forward to the
  uop's destination; wasm_br_dest(uop) branches unconditionally.*/

#include "codegen_backend_wasm_ops.h"

struct uop_t;

/*Local of the host register in a _real field*/
static inline int
wasm_reg_is_fp(int real)
{
    int size = IREG_GET_SIZE(real);

    return (size == IREG_SIZE_D) || (size == IREG_SIZE_Q);
}
static inline int
wasm_reg_local(int real)
{
    return wasm_reg_is_fp(real) ? (WASM_LOCAL_FP_BASE + IREG_GET_REG(real)) : (WASM_LOCAL_INT_BASE + IREG_GET_REG(real));
}
/*Width in bits of an integer operand: 32, 16 or 8 (B and BH); 0 for D/Q*/
static inline int
wasm_reg_bits(int real)
{
    switch (IREG_GET_SIZE(real)) {
        case IREG_SIZE_L:
            return 32;
        case IREG_SIZE_W:
            return 16;
        case IREG_SIZE_B:
        case IREG_SIZE_BH:
            return 8;
        default:
            return 0;
    }
}
static inline int
wasm_reg_is_int(int real)
{
    return wasm_reg_bits(real) != 0;
}

/*How wasm_int_get() leaves the operand on the stack*/
enum {
    WASM_EXT_ZX,   /*zero-extended to 32 bits*/
    WASM_EXT_SX,   /*sign-extended to 32 bits*/
    WASM_EXT_TOP,  /*in the top bits: value << (32 - bits). Compares of these
                     give the unsigned/signed order of the sized values, and
                     an i32.sub gives the sized overflow in bit 31*/
    WASM_EXT_REPL, /*replicated to fill 32 bits (8 -> x4, 16 -> x2), so an
                     i32.rotl/rotr by n gives the sized rotate in the low bits*/
};
void wasm_int_get(int real, int mode);
/*Store the i32 on the stack to the integer operand real: its low bits are
  inserted into the host register (W, B: bits 0-15/0-7, BH: bits 8-15),
  the other bits of the register are kept. Bits of the value above the
  operand's width are ignored.*/
void wasm_int_set(int real);

/*The block cannot be compiled: it is finished, then left to the interpreter*/
void wasm_uop_unsupported(struct uop_t *uop);

/*Exits and jumps*/
int  wasm_is_route(void *p);
/*Emit the code of an exit route at the current position. -1 (and the block
  fails) if p is not a route*/
int  wasm_emit_route(void *p);
/*i32 condition on the stack: if nonzero, leave through route p*/
void wasm_exit_if(void *p);
/*i32 condition on the stack: if nonzero, leave the block (codegen_exit_rout)*/
void wasm_exit_if_nonzero(void);
void wasm_br_dest(struct uop_t *uop);
void wasm_br_if_dest(struct uop_t *uop);

/*Abort check after a memory access through the C helpers: leave the block
  (codegen_exit_rout) if cpu_state.abrt is set*/
void wasm_exit_if_abrt(void);
/*A linkable exit (the block's end, UOP_JMP to codegen_exit_rout): 0 if it
  emitted the link (which ends in a return), -1 if linking is off*/
int wasm_emit_link_exit(codeblock_t *block);

/*Handlers of the other files*/
#define WASM_UOP(name) int codegen_##name(codeblock_t *block, struct uop_t *uop)

/*codegen_backend_wasm_uops_int.c*/
WASM_UOP(MOV);
WASM_UOP(MOV_IMM);
WASM_UOP(MOV_PTR);
WASM_UOP(MOV_REG_PTR);
WASM_UOP(MOVZX_REG_PTR_8);
WASM_UOP(MOVZX_REG_PTR_16);
WASM_UOP(MOVZX);
WASM_UOP(MOVSX);
WASM_UOP(ADD);
WASM_UOP(ADD_IMM);
WASM_UOP(ADD_LSHIFT);
WASM_UOP(SUB);
WASM_UOP(SUB_IMM);
WASM_UOP(AND);
WASM_UOP(AND_IMM);
WASM_UOP(OR);
WASM_UOP(OR_IMM);
WASM_UOP(XOR);
WASM_UOP(XOR_IMM);
WASM_UOP(SHL);
WASM_UOP(SHL_IMM);
WASM_UOP(SHR);
WASM_UOP(SHR_IMM);
WASM_UOP(SAR);
WASM_UOP(SAR_IMM);
WASM_UOP(ROL);
WASM_UOP(ROL_IMM);
WASM_UOP(ROR);
WASM_UOP(ROR_IMM);
WASM_UOP(STORE_P_IMM);
WASM_UOP(STORE_P_IMM_8);
WASM_UOP(STORE_P_IMM_16);
WASM_UOP(CMP_SET);
WASM_UOP(TEST_SET);
WASM_UOP(BSWAP);
WASM_UOP(IMUL);
WASM_UOP(IMUL_OV);
WASM_UOP(MUL_HI);
WASM_UOP(IMUL_HI);
WASM_UOP(BSF);
WASM_UOP(BSR);

/*codegen_backend_wasm_uops_mem.c*/
WASM_UOP(MEM_LOAD_ABS);
WASM_UOP(MEM_LOAD_REG);
WASM_UOP(MEM_LOAD_REG_EA);
WASM_UOP(MEM_STORE_ABS);
WASM_UOP(MEM_STORE_REG);
WASM_UOP(MEM_STORE_IMM_8);
WASM_UOP(MEM_STORE_IMM_16);
WASM_UOP(MEM_STORE_IMM_32);
WASM_UOP(CMP_IMM_JZ);
WASM_UOP(CMP_JB);
WASM_UOP(CMP_JNBE);
WASM_UOP(CMP_JNWITHIN);
WASM_UOP(CMN_IMM_JC);
WASM_UOP(CMP_JNWITHIN_TOP);

/*codegen_backend_wasm_uops_fpu.c*/
WASM_UOP(MEM_LOAD_SINGLE);
WASM_UOP(MEM_LOAD_DOUBLE);
WASM_UOP(MEM_STORE_SINGLE);
WASM_UOP(MEM_STORE_DOUBLE);
WASM_UOP(FP_ENTER);
WASM_UOP(FADD);
WASM_UOP(FSUB);
WASM_UOP(FMUL);
WASM_UOP(FDIV);
WASM_UOP(FABS);
WASM_UOP(FCHS);
WASM_UOP(FSQRT);
WASM_UOP(FROUND_S);
WASM_UOP(FCOM);
WASM_UOP(FCOM_SIGNED_ZERO);
WASM_UOP(FCOM_CHKCOP);
WASM_UOP(FTST);
WASM_UOP(FCMP_JWITHIN_DEST);
WASM_UOP(MOV_DOUBLE_INT);
WASM_UOP(MOV_INT_DOUBLE);
WASM_UOP(MOV_INT_DOUBLE_64);
WASM_UOP(FP_CONTROL_SET);
WASM_UOP(FDIV_JSLOW_DEST);
WASM_UOP(FDIV_FLAGS_JSLOW_DEST);

/*codegen_backend_wasm_uops_mem.c: guest address and fast-path condition
  of a memory access, shared with the Q-sized accesses of the MMX file*/
int  wasm_mem_addr(struct uop_t *uop, int has_addr_reg, uint32_t imm);
void wasm_mem_fast_cond(const uintptr_t *lookup, int size, int ea_rule);

/*codegen_backend_wasm_uops_mmx.c*/
int wasm_mmx_logic(struct uop_t *uop, uint8_t op); /*Q-sized AND/OR/XOR*/
int wasm_mmx_mem_load_q(struct uop_t *uop, int has_addr_reg);
int wasm_mmx_mem_store_q(struct uop_t *uop, int has_addr_reg, int src);
WASM_UOP(MMX_ENTER);
WASM_UOP(PADDB);
WASM_UOP(PADDW);
WASM_UOP(PADDD);
WASM_UOP(PADDSB);
WASM_UOP(PADDSW);
WASM_UOP(PADDUSB);
WASM_UOP(PADDUSW);
WASM_UOP(PSUBB);
WASM_UOP(PSUBW);
WASM_UOP(PSUBD);
WASM_UOP(PSUBSB);
WASM_UOP(PSUBSW);
WASM_UOP(PSUBUSB);
WASM_UOP(PSUBUSW);
WASM_UOP(PSLLW_IMM);
WASM_UOP(PSLLD_IMM);
WASM_UOP(PSLLQ_IMM);
WASM_UOP(PSRAW_IMM);
WASM_UOP(PSRAD_IMM);
WASM_UOP(PSRLW_IMM);
WASM_UOP(PSRLD_IMM);
WASM_UOP(PSRLQ_IMM);
WASM_UOP(PCMPEQB);
WASM_UOP(PCMPEQW);
WASM_UOP(PCMPEQD);
WASM_UOP(PCMPGTB);
WASM_UOP(PCMPGTW);
WASM_UOP(PCMPGTD);
WASM_UOP(PUNPCKLBW);
WASM_UOP(PUNPCKLWD);
WASM_UOP(PUNPCKLDQ);
WASM_UOP(PUNPCKHBW);
WASM_UOP(PUNPCKHWD);
WASM_UOP(PUNPCKHDQ);
WASM_UOP(PACKSSWB);
WASM_UOP(PACKSSDW);
WASM_UOP(PACKUSWB);
WASM_UOP(PMULLW);
WASM_UOP(PMULHW);
WASM_UOP(PMADDWD);
WASM_UOP(ANDN);

/*Names of the uop types, for the statistics and logs (NULL when unused)*/
extern const char *const codegen_wasm_uop_names[];

#endif
