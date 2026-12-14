/*WebAssembly backend: MMX uops (MMX_ENTER, the packed P* uops, ANDN, and
  the Q-sized AND/OR/XOR and memory accesses the other files hand over).

  Value representation: an MMX register (or IREG_temp*_Q) is an FP host
  register, an f64 local holding the 64-bit pattern
  (codegen_backend_wasm_defs.h). Packed operations use wasm SIMD (the build
  has -msimd128): f64x2.splat puts the pattern in both 64-bit lanes of a
  v128, the i8x16/i16x8/i32x4 operation works on all lanes, and
  f64x2.extract_lane 0 gives the result's low 64 bits back. splat,
  replace_lane, extract_lane, shuffle and the integer lane operations are
  bit exact (no NaN canonicalisation), so the pattern survives. The upper
  lane is a don't-care. No v128 local is needed: where an operation takes
  a second v128 that does not matter (narrow, shuffle), a splat of any
  operand is pushed.

  Packing two registers into one v128: splat(a), f64x2.replace_lane 1 (b)
  gives [a, b], so i8x16.narrow_i16x8_s([a, b], x) has PACKSSWB in its low
  64 bits. Unpacks are an i8x16.shuffle of splat(a), splat(b).

  Shifts by immediate: wasm SIMD shifts take the count mod the lane width,
  x86 shifts saturate it, so counts past the width are resolved here at
  compile time (logical: 0, arithmetic: width - 1). The quad shifts are
  scalar i64 shifts. The shifts by an MMX register or memory count have no
  uop: the frontend leaves those instructions to the interpreter.*/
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

/*SIMD opcodes (prefix 0xfd, LEB128 opcode)*/
#    define SIMD_I8X16_SHUFFLE     0x0d
#    define SIMD_F64X2_SPLAT       0x14
#    define SIMD_F64X2_EXTRACT     0x21
#    define SIMD_F64X2_REPLACE     0x22
#    define SIMD_I8X16_EQ          0x23
#    define SIMD_I8X16_GT_S        0x27
#    define SIMD_I16X8_EQ          0x2d
#    define SIMD_I16X8_GT_S        0x31
#    define SIMD_I32X4_EQ          0x37
#    define SIMD_I32X4_GT_S        0x3b
#    define SIMD_V128_AND          0x4e
#    define SIMD_V128_ANDNOT       0x4f
#    define SIMD_V128_OR           0x50
#    define SIMD_V128_XOR          0x51
#    define SIMD_I8X16_NARROW_S    0x65
#    define SIMD_I8X16_NARROW_U    0x66
#    define SIMD_I8X16_ADD         0x6e
#    define SIMD_I8X16_ADD_SAT_S   0x6f
#    define SIMD_I8X16_ADD_SAT_U   0x70
#    define SIMD_I8X16_SUB         0x71
#    define SIMD_I8X16_SUB_SAT_S   0x72
#    define SIMD_I8X16_SUB_SAT_U   0x73
#    define SIMD_I16X8_NARROW_S    0x85
#    define SIMD_I16X8_SHL         0x8b
#    define SIMD_I16X8_SHR_S       0x8c
#    define SIMD_I16X8_SHR_U       0x8d
#    define SIMD_I16X8_ADD         0x8e
#    define SIMD_I16X8_ADD_SAT_S   0x8f
#    define SIMD_I16X8_ADD_SAT_U   0x90
#    define SIMD_I16X8_SUB         0x91
#    define SIMD_I16X8_SUB_SAT_S   0x92
#    define SIMD_I16X8_SUB_SAT_U   0x93
#    define SIMD_I16X8_MUL         0x95
#    define SIMD_I32X4_SHL         0xab
#    define SIMD_I32X4_SHR_S       0xac
#    define SIMD_I32X4_SHR_U       0xad
#    define SIMD_I32X4_ADD         0xae
#    define SIMD_I32X4_SUB         0xb1
#    define SIMD_I32X4_DOT_I16X8_S 0xba
#    define SIMD_I32X4_EXTMUL_LO_S 0xbc

static void
wasm_simd(uint32_t op)
{
    wasm_emit_byte(0xfd);
    wasm_emit_uleb(op);
}

static int
wasm_is_q(int real)
{
    return IREG_GET_SIZE(real) == IREG_SIZE_Q;
}

/*v128 with the Q operand in both lanes*/
static void
wasm_mmx_push(int real)
{
    wasm_local_get(wasm_reg_local(real));
    wasm_simd(SIMD_F64X2_SPLAT);
}
/*Low 64 bits of the v128 on the stack to the Q operand*/
static void
wasm_mmx_pop(int real)
{
    wasm_simd(SIMD_F64X2_EXTRACT);
    wasm_emit_byte(0);
    wasm_local_set(wasm_reg_local(real));
}
/*v128 [a, b]*/
static void
wasm_mmx_push_pair(int a, int b)
{
    wasm_mmx_push(a);
    wasm_local_get(wasm_reg_local(b));
    wasm_simd(SIMD_F64X2_REPLACE);
    wasm_emit_byte(1);
}

static int
wasm_mmx_check3(uop_t *uop)
{
    if (!wasm_is_q(uop->dest_reg_a_real) || !wasm_is_q(uop->src_reg_a_real) || !wasm_is_q(uop->src_reg_b_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    return 1;
}

/*dest = a op b, lane-wise*/
static int
wasm_mmx_binop(uop_t *uop, uint32_t op)
{
    if (!wasm_mmx_check3(uop))
        return 0;
    wasm_mmx_push(uop->src_reg_a_real);
    wasm_mmx_push(uop->src_reg_b_real);
    wasm_simd(op);
    wasm_mmx_pop(uop->dest_reg_a_real);
    return 0;
}

#    define MMX_BINOP(name, op)                               \
        int codegen_##name(UNUSED(codeblock_t *block), uop_t *uop) \
        {                                                     \
            return wasm_mmx_binop(uop, op);                   \
        }

MMX_BINOP(PADDB, SIMD_I8X16_ADD)
MMX_BINOP(PADDW, SIMD_I16X8_ADD)
MMX_BINOP(PADDD, SIMD_I32X4_ADD)
MMX_BINOP(PADDSB, SIMD_I8X16_ADD_SAT_S)
MMX_BINOP(PADDSW, SIMD_I16X8_ADD_SAT_S)
MMX_BINOP(PADDUSB, SIMD_I8X16_ADD_SAT_U)
MMX_BINOP(PADDUSW, SIMD_I16X8_ADD_SAT_U)
MMX_BINOP(PSUBB, SIMD_I8X16_SUB)
MMX_BINOP(PSUBW, SIMD_I16X8_SUB)
MMX_BINOP(PSUBD, SIMD_I32X4_SUB)
MMX_BINOP(PSUBSB, SIMD_I8X16_SUB_SAT_S)
MMX_BINOP(PSUBSW, SIMD_I16X8_SUB_SAT_S)
MMX_BINOP(PSUBUSB, SIMD_I8X16_SUB_SAT_U)
MMX_BINOP(PSUBUSW, SIMD_I16X8_SUB_SAT_U)
MMX_BINOP(PCMPEQB, SIMD_I8X16_EQ)
MMX_BINOP(PCMPEQW, SIMD_I16X8_EQ)
MMX_BINOP(PCMPEQD, SIMD_I32X4_EQ)
MMX_BINOP(PCMPGTB, SIMD_I8X16_GT_S)
MMX_BINOP(PCMPGTW, SIMD_I16X8_GT_S)
MMX_BINOP(PCMPGTD, SIMD_I32X4_GT_S)
MMX_BINOP(PMULLW, SIMD_I16X8_MUL)
/*The sums of products wrap: two 0x8000 pairs give 0x80000000, as on x86*/
MMX_BINOP(PMADDWD, SIMD_I32X4_DOT_I16X8_S)

/*UOP_ANDN: dest = ~a & b (v128.andnot(x, y) is x & ~y)*/
int
codegen_ANDN(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_mmx_check3(uop))
        return 0;
    wasm_mmx_push(uop->src_reg_b_real);
    wasm_mmx_push(uop->src_reg_a_real);
    wasm_simd(SIMD_V128_ANDNOT);
    wasm_mmx_pop(uop->dest_reg_a_real);
    return 0;
}

/*UOP_AND/OR/XOR with Q operands, from codegen_backend_wasm_uops_int.c:
  op is the i32 opcode it would have used*/
int
wasm_mmx_logic(uop_t *uop, uint8_t op)
{
    switch (op) {
        case WASM_I32_AND:
            return wasm_mmx_binop(uop, SIMD_V128_AND);
        case WASM_I32_OR:
            return wasm_mmx_binop(uop, SIMD_V128_OR);
        case WASM_I32_XOR:
            return wasm_mmx_binop(uop, SIMD_V128_XOR);
        default:
            wasm_uop_unsupported(uop);
            return 0;
    }
}

/*UOP_PMULHW: the high halves of the signed 32-bit products. Each product
  >> 16 fits 16 bits, so the narrow does not saturate.*/
int
codegen_PMULHW(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_mmx_check3(uop))
        return 0;
    wasm_mmx_push(uop->src_reg_a_real);
    wasm_mmx_push(uop->src_reg_b_real);
    wasm_simd(SIMD_I32X4_EXTMUL_LO_S);
    wasm_i32_const(16);
    wasm_simd(SIMD_I32X4_SHR_S);
    wasm_mmx_push(uop->src_reg_a_real); /*don't-care high half*/
    wasm_simd(SIMD_I16X8_NARROW_S);
    wasm_mmx_pop(uop->dest_reg_a_real);
    return 0;
}

/*PACKSSWB, PACKSSDW, PACKUSWB: narrow [a, b]*/
static int
wasm_mmx_pack(uop_t *uop, uint32_t op)
{
    if (!wasm_mmx_check3(uop))
        return 0;
    wasm_mmx_push_pair(uop->src_reg_a_real, uop->src_reg_b_real);
    wasm_mmx_push(uop->src_reg_a_real); /*don't-care high half*/
    wasm_simd(op);
    wasm_mmx_pop(uop->dest_reg_a_real);
    return 0;
}
int
codegen_PACKSSWB(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mmx_pack(uop, SIMD_I8X16_NARROW_S);
}
int
codegen_PACKSSDW(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mmx_pack(uop, SIMD_I16X8_NARROW_S);
}
/*i8x16.narrow_i16x8_u takes signed words and saturates to 0..255, which is
  PACKUSWB*/
int
codegen_PACKUSWB(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mmx_pack(uop, SIMD_I8X16_NARROW_U);
}

/*PUNPCK*: shuffle of a (bytes 0-7) and b (bytes 16-23). lo: the first
  byte of each element taken from the low (0) or high (4) half; size:
  element bytes*/
static int
wasm_mmx_unpack(uop_t *uop, int lo, int size)
{
    uint8_t lanes[16] = { 0 };
    int     n         = 0;

    if (!wasm_mmx_check3(uop))
        return 0;
    for (int e = 0; e < 4 / size; e++) {
        for (int c = 0; c < size; c++)
            lanes[n++] = lo + e * size + c;
        for (int c = 0; c < size; c++)
            lanes[n++] = 16 + lo + e * size + c;
    }
    wasm_mmx_push(uop->src_reg_a_real);
    wasm_mmx_push(uop->src_reg_b_real);
    wasm_simd(SIMD_I8X16_SHUFFLE);
    for (int c = 0; c < 16; c++)
        wasm_emit_byte(lanes[c]);
    wasm_mmx_pop(uop->dest_reg_a_real);
    return 0;
}
int
codegen_PUNPCKLBW(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mmx_unpack(uop, 0, 1);
}
int
codegen_PUNPCKLWD(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mmx_unpack(uop, 0, 2);
}
int
codegen_PUNPCKLDQ(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mmx_unpack(uop, 0, 4);
}
int
codegen_PUNPCKHBW(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mmx_unpack(uop, 4, 1);
}
int
codegen_PUNPCKHWD(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mmx_unpack(uop, 4, 2);
}
int
codegen_PUNPCKHDQ(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_mmx_unpack(uop, 4, 4);
}

/*Shifts by immediate. width: element bits; arith: sign fill*/
static int
wasm_mmx_shift_imm(uop_t *uop, uint32_t op, int width, int arith)
{
    uint32_t count = uop->imm_data & 0xff;

    if (!wasm_is_q(uop->dest_reg_a_real) || !wasm_is_q(uop->src_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    if (count >= width) {
        if (!arith) {
            wasm_i64_const(0);
            wasm_op(WASM_F64_REINTERPRET_I64);
            wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
            return 0;
        }
        count = width - 1;
    }
    if (width == 64) {
        wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
        if (count) {
            wasm_op(WASM_I64_REINTERPRET_F64);
            wasm_i64_const(count);
            wasm_op(op);
            wasm_op(WASM_F64_REINTERPRET_I64);
        }
        wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
        return 0;
    }
    if (!count) {
        wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
        wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
        return 0;
    }
    wasm_mmx_push(uop->src_reg_a_real);
    wasm_i32_const(count);
    wasm_simd(op);
    wasm_mmx_pop(uop->dest_reg_a_real);
    return 0;
}

#    define MMX_SHIFT(name, op, width, arith)                 \
        int codegen_##name(UNUSED(codeblock_t *block), uop_t *uop) \
        {                                                     \
            return wasm_mmx_shift_imm(uop, op, width, arith); \
        }

MMX_SHIFT(PSLLW_IMM, SIMD_I16X8_SHL, 16, 0)
MMX_SHIFT(PSLLD_IMM, SIMD_I32X4_SHL, 32, 0)
MMX_SHIFT(PSLLQ_IMM, WASM_I64_SHL, 64, 0)
MMX_SHIFT(PSRAW_IMM, SIMD_I16X8_SHR_S, 16, 1)
MMX_SHIFT(PSRAD_IMM, SIMD_I32X4_SHR_S, 32, 1)
MMX_SHIFT(PSRLW_IMM, SIMD_I16X8_SHR_U, 16, 0)
MMX_SHIFT(PSRLD_IMM, SIMD_I32X4_SHR_U, 32, 0)
MMX_SHIFT(PSRLQ_IMM, WASM_I64_SHR_U, 64, 0)

/*UOP_MMX_ENTER: #UD (CR0.EM) or #NM (CR0.TS) through
  codegen_mmx_unavailable(), charging imm_data2 cycles on that exit only,
  as the x86-64 backend does; otherwise every tag valid, TOP 0, ismmx.
  (A pending x87 exception was checked by the uops the frontend put before
  it.)*/
int
codegen_MMX_ENTER(UNUSED(codeblock_t *block), uop_t *uop)
{
    wasm_load_abs(WASM_I32_LOAD, &cr0);
    wasm_i32_const(0xc);
    wasm_op(WASM_I32_AND);
    wasm_if();
    wasm_addr(&cpu_state.oldpc);
    wasm_i32_const(uop->imm_data);
    wasm_store(WASM_I32_STORE, 0);
    if (uop->imm_data2) {
        wasm_addr(&cpu_state._cycles);
        wasm_load_abs(WASM_I32_LOAD, &cpu_state._cycles);
        wasm_i32_const(uop->imm_data2);
        wasm_op(WASM_I32_ADD);
        wasm_store(WASM_I32_STORE, 0);
    }
    if (wasm_call_c((void *) codegen_mmx_unavailable, 0, 0) || wasm_emit_route(codegen_exit_rout)) {
        wasm_end();
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_end();
    wasm_addr(&cpu_state.tag[0]);
    wasm_i64_const(0x0101010101010101ULL);
    wasm_store(WASM_I64_STORE, 0);
    wasm_addr(&cpu_state.TOP);
    wasm_i32_const(0);
    wasm_store(WASM_I32_STORE, 0);
    wasm_addr(&cpu_state.ismmx);
    wasm_i32_const(1);
    wasm_store(WASM_I32_STORE8, 0);
    return 0;
}

/*Q-sized guest memory accesses (MOVQ and the 64-bit memory operands),
  called by codegen_backend_wasm_uops_mem.c with its address helpers: the
  same inline fast path for an 8-byte aligned access, readmemql() /
  writememql() otherwise. Those take or return an i64, which wasm_call_c()
  does not pass through, so the call is emitted here.*/
static int
wasm_mmx_call_i64(const void *fn, int nparams, uint8_t param1, int has_result)
{
    wasm_sig_t sig;

    if (!wasm_func_sig(fn, &sig) || (sig.nparams != nparams) || (sig.params[0] != WASM_TYPE_I32))
        return -1;
    if ((nparams == 2) && (sig.params[1] != param1))
        return -1;
    if (has_result ? (!sig.nresults || (sig.result != WASM_TYPE_I64)) : sig.nresults)
        return -1;
    wasm_i32_const((uint32_t) (uintptr_t) fn);
    wasm_emit_byte(WASM_CALL_INDIRECT);
    wasm_emit_uleb(wasm_type_index(&sig));
    wasm_emit_byte(0x00);
    return 0;
}

int
wasm_mmx_mem_load_q(uop_t *uop, int has_addr_reg)
{
    int dest = uop->dest_reg_a_real;

    if (wasm_mem_addr(uop, has_addr_reg, uop->imm_data)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_mem_fast_cond(readlookup2, 8, 0);
    wasm_if();
    wasm_local_get(WASM_LOCAL_LOOKUP);
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_op(WASM_I32_ADD);
    wasm_load(WASM_F64_LOAD, 0);
    wasm_local_set(wasm_reg_local(dest));
    wasm_else();
    wasm_local_get(WASM_LOCAL_ADDR);
    if (wasm_mmx_call_i64((void *) readmemql, 1, 0, 1)) {
        wasm_end();
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_op(WASM_F64_REINTERPRET_I64);
    wasm_local_set(wasm_reg_local(dest));
    wasm_exit_if_abrt();
    wasm_end();
    return 0;
}

/*seg:[addr_reg + imm] (has_addr_reg) or seg:[imm] = src*/
int
wasm_mmx_mem_store_q(uop_t *uop, int has_addr_reg, int src)
{
    if (wasm_mem_addr(uop, has_addr_reg, uop->imm_data)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_mem_fast_cond(writelookup2, 8, 0);
    wasm_if();
    wasm_local_get(WASM_LOCAL_LOOKUP);
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_op(WASM_I32_ADD);
    wasm_local_get(wasm_reg_local(src));
    wasm_store(WASM_F64_STORE, 0);
    wasm_else();
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_local_get(wasm_reg_local(src));
    wasm_op(WASM_I64_REINTERPRET_F64);
    if (wasm_mmx_call_i64((void *) writememql, 2, WASM_TYPE_I64, 0)) {
        wasm_end();
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_exit_if_abrt();
    wasm_end();
    return 0;
}

#endif
