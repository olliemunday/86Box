/*WebAssembly backend: x87 uops.

  An x87 register is an f64 local holding the double itself. Moves and
  memory loads/stores of doubles are bit exact; the arithmetic is wasm's
  f64 arithmetic, the same instructions the interpreter compiled to wasm
  uses for its `a + b`, so both give the same results, NaN payloads
  included (V8 on the host decides those, the same way for both).

  Rounding: wasm arithmetic rounds to nearest only. The frontend compiles
  arithmetic, FST m32 and FSQRT only with RC = nearest
  (codegen_fpu_rc_nearest); any other RC leaves those instructions to the
  interpreter. FIST takes the rounding when it runs: codegen_set_rounding_mode
  and UOP_FP_CONTROL_SET keep the raw x87 RC (0 nearest, 1 down, 2 up,
  3 chop) in cpu_state.new_fp_control, and MOV_INT_DOUBLE(_64) round with
  f64.nearest/floor/ceil/trunc picked from it (f64.nearest is ties-to-even,
  as x87_fround_rc). The double -> integer conversions use the saturating
  truncations (never trap) with explicit range/NaN checks giving the
  integer indefinite (0x8000, 0x80000000, 0x8000000000000000), as
  x87_fround16/32/x87_fround do; the frontend also range-checks FIST first
  (codegen_fpu_guard_int_range, UOP_FCMP_JWITHIN_DEST).

  The divide's fast path (UOP_FDIV_JSLOW_DEST, UOP_FDIV_FLAGS_JSLOW_DEST)
  follows x87_divide_fast (x87.c) without FMA: the exact remainder comes
  from Dekker's product, written in the same order as the interpreter's
  C version, which is the one the wasm interpreter build runs.

  Memory: the fast path is readlookup2[]/writelookup2[] + address, for an
  access aligned to its size, as the integer handlers
  (codegen_backend_wasm_uops_mem.c); the slow path calls
  readmemll/readmemql/writememll/writememql (the 64-bit ones through
  wasm_fpu_call(), which keeps an i64 result/parameter) and leaves the
  block on cpu_state.abrt.*/
#if defined __wasm32__

#    include <stdint.h>
#    include <string.h>
#    include <86box/86box.h>
#    include "cpu.h"
#    include <86box/mem.h>
#    include <86box/plat_unused.h>
#    include "x87_sf.h"
#    include "x87.h"

#    include "codegen.h"
#    include "codegen_backend.h"
#    include "codegen_ir_defs.h"
#    include "codegen_reg.h"
#    include "codegen_backend_wasm_ops.h"
#    include "codegen_backend_wasm_uops.h"

/*Non-trapping float-to-int conversions (0xfc prefix)*/
#    define WASM_PREFIX_FC          0xfc
#    define WASM_I32_TRUNC_SAT_F64_S 0x02
#    define WASM_I64_TRUNC_SAT_F64_S 0x06

static void
wasm_trunc_sat(uint8_t op)
{
    wasm_emit_byte(WASM_PREFIX_FC);
    wasm_emit_uleb(op);
}

static int
wasm_is_d(int real)
{
    return IREG_GET_SIZE(real) == IREG_SIZE_D;
}
static int
wasm_is_q(int real)
{
    return IREG_GET_SIZE(real) == IREG_SIZE_Q;
}

/*call_indirect to fn with the arguments already on the stack, whose types
  must be params[0..nparams-1] exactly; result is the result type kept on
  the stack (0: none, any result dropped). Unlike wasm_call_c() this takes
  and returns i64 as is (readmemql, writememql).*/
static int
wasm_fpu_call(const void *fn, const uint8_t *params, int nparams, uint8_t result)
{
    wasm_sig_t sig;

    if (!wasm_func_sig(fn, &sig) || (sig.nparams != nparams) || memcmp(sig.params, params, nparams) || (result && ((sig.nresults != 1) || (sig.result != result)))) {
        wasm_body_fail();
        return -1;
    }
    wasm_i32_const((uint32_t) (uintptr_t) fn);
    wasm_emit_byte(WASM_CALL_INDIRECT);
    wasm_emit_uleb(wasm_type_index(&sig));
    wasm_emit_byte(0x00);
    if (!result && sig.nresults)
        wasm_drop();
    return 0;
}

/*Memory*/

/*WASM_LOCAL_ADDR = seg + addr_reg (+ imm), 16 bits with is_a16*/
static int
wasm_fpu_mem_addr(uop_t *uop)
{
    if ((IREG_GET_SIZE(uop->src_reg_a_real) != IREG_SIZE_L) || !wasm_reg_is_int(uop->src_reg_b_real))
        return -1;
    wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
    wasm_int_get(uop->src_reg_b_real, WASM_EXT_ZX);
    wasm_op(WASM_I32_ADD);
    if (uop->imm_data) {
        wasm_i32_const(uop->imm_data);
        wasm_op(WASM_I32_ADD);
    }
    if (uop->is_a16) {
        wasm_i32_const(0xffff);
        wasm_op(WASM_I32_AND);
    }
    wasm_local_set(WASM_LOCAL_ADDR);
    return 0;
}

/*Push the fast path condition (lookup entry valid, access aligned), with
  WASM_LOCAL_LOOKUP set to the entry*/
static void
wasm_fpu_mem_fast_cond(const uintptr_t *lookup, int size)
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
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_i32_const(size - 1);
    wasm_op(WASM_I32_AND);
    wasm_op(WASM_I32_EQZ);
    wasm_op(WASM_I32_AND);
}

static void
wasm_fpu_host_addr(void)
{
    wasm_local_get(WASM_LOCAL_LOOKUP);
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_op(WASM_I32_ADD);
}

static const uint8_t wasm_params_i32[1]     = { WASM_TYPE_I32 };
static const uint8_t wasm_params_i32_i32[2] = { WASM_TYPE_I32, WASM_TYPE_I32 };
static const uint8_t wasm_params_i32_i64[2] = { WASM_TYPE_I32, WASM_TYPE_I64 };

/*UOP_MEM_LOAD_SINGLE: dest = (double) (float) seg:[addr_reg]*/
int
codegen_MEM_LOAD_SINGLE(UNUSED(codeblock_t *block), uop_t *uop)
{
    int dest = uop->dest_reg_a_real;

    if (!wasm_is_d(dest) || wasm_fpu_mem_addr(uop)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_fpu_mem_fast_cond(readlookup2, 4);
    wasm_if();
    wasm_fpu_host_addr();
    wasm_load(WASM_I32_LOAD, 0);
    wasm_local_set(WASM_LOCAL_VALUE);
    wasm_else();
    wasm_local_get(WASM_LOCAL_ADDR);
    if (wasm_fpu_call((void *) readmemll, wasm_params_i32, 1, WASM_TYPE_I32)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_set(WASM_LOCAL_VALUE);
    wasm_exit_if_abrt();
    wasm_end();
    wasm_local_get(WASM_LOCAL_VALUE);
    wasm_op(WASM_F32_REINTERPRET_I32);
    wasm_op(WASM_F64_PROMOTE_F32);
    wasm_local_set(wasm_reg_local(dest));
    return 0;
}

/*UOP_MEM_LOAD_DOUBLE: dest = (double) seg:[addr_reg]*/
int
codegen_MEM_LOAD_DOUBLE(UNUSED(codeblock_t *block), uop_t *uop)
{
    int dest = uop->dest_reg_a_real;

    if (!wasm_is_d(dest) || wasm_fpu_mem_addr(uop)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_fpu_mem_fast_cond(readlookup2, 8);
    wasm_if();
    wasm_fpu_host_addr();
    wasm_load(WASM_I64_LOAD, 0);
    wasm_local_set(WASM_LOCAL_LT0);
    wasm_else();
    wasm_local_get(WASM_LOCAL_ADDR);
    if (wasm_fpu_call((void *) readmemql, wasm_params_i32, 1, WASM_TYPE_I64)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_set(WASM_LOCAL_LT0);
    wasm_exit_if_abrt();
    wasm_end();
    wasm_local_get(WASM_LOCAL_LT0);
    wasm_op(WASM_F64_REINTERPRET_I64);
    wasm_local_set(wasm_reg_local(dest));
    return 0;
}

/*UOP_MEM_STORE_SINGLE: seg:[addr_reg] = (float) src_reg_c (rounded to
  nearest: the frontend compiles it only with RC nearest)*/
int
codegen_MEM_STORE_SINGLE(UNUSED(codeblock_t *block), uop_t *uop)
{
    int src = uop->src_reg_c_real;

    if (!wasm_is_d(src) || wasm_fpu_mem_addr(uop)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(wasm_reg_local(src));
    wasm_op(WASM_F32_DEMOTE_F64);
    wasm_op(WASM_I32_REINTERPRET_F32);
    wasm_local_set(WASM_LOCAL_VALUE);
    wasm_fpu_mem_fast_cond(writelookup2, 4);
    wasm_if();
    wasm_fpu_host_addr();
    wasm_local_get(WASM_LOCAL_VALUE);
    wasm_store(WASM_I32_STORE, 0);
    wasm_else();
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_local_get(WASM_LOCAL_VALUE);
    if (wasm_fpu_call((void *) writememll, wasm_params_i32_i32, 2, 0)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_exit_if_abrt();
    wasm_end();
    return 0;
}

/*UOP_MEM_STORE_DOUBLE: seg:[addr_reg] = src_reg_c*/
int
codegen_MEM_STORE_DOUBLE(UNUSED(codeblock_t *block), uop_t *uop)
{
    int src = uop->src_reg_c_real;

    if (!wasm_is_d(src) || wasm_fpu_mem_addr(uop)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(wasm_reg_local(src));
    wasm_op(WASM_I64_REINTERPRET_F64);
    wasm_local_set(WASM_LOCAL_LT0);
    wasm_fpu_mem_fast_cond(writelookup2, 8);
    wasm_if();
    wasm_fpu_host_addr();
    wasm_local_get(WASM_LOCAL_LT0);
    wasm_store(WASM_I64_STORE, 0);
    wasm_else();
    wasm_local_get(WASM_LOCAL_ADDR);
    wasm_local_get(WASM_LOCAL_LT0);
    if (wasm_fpu_call((void *) writememql, wasm_params_i32_i64, 2, 0)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_exit_if_abrt();
    wasm_end();
    return 0;
}

/*UOP_FP_ENTER, UOP_FP_ENTER_ORDERED: #NM (x86_int(7)) and leave the block
  when CR0.EM or CR0.TS is set. imm_data is oldpc, imm_data2 the cycles
  this exit charges.*/
int
codegen_FP_ENTER(UNUSED(codeblock_t *block), uop_t *uop)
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
    wasm_i32_const(7);
    if (wasm_call_c((void *) x86_int, 1, 0)) {
        wasm_end();
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_return();
    wasm_end();
    return 0;
}

/*Arithmetic: dest = a op b (D)*/
static int
wasm_fp_binop(uop_t *uop, uint8_t op)
{
    if (!wasm_is_d(uop->dest_reg_a_real) || !wasm_is_d(uop->src_reg_a_real) || !wasm_is_d(uop->src_reg_b_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
    wasm_local_get(wasm_reg_local(uop->src_reg_b_real));
    wasm_op(op);
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}
int
codegen_FADD(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fp_binop(uop, WASM_F64_ADD);
}
int
codegen_FSUB(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fp_binop(uop, WASM_F64_SUB);
}
int
codegen_FMUL(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fp_binop(uop, WASM_F64_MUL);
}
int
codegen_FDIV(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fp_binop(uop, WASM_F64_DIV);
}

/*dest = op(src) (D)*/
static int
wasm_fp_unop(uop_t *uop, uint8_t op, uint8_t op2)
{
    if (!wasm_is_d(uop->dest_reg_a_real) || !wasm_is_d(uop->src_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(wasm_reg_local(uop->src_reg_a_real));
    wasm_op(op);
    if (op2)
        wasm_op(op2);
    wasm_local_set(wasm_reg_local(uop->dest_reg_a_real));
    return 0;
}
/*f64.abs/neg only touch the sign bit, as fabs() and unary minus*/
int
codegen_FABS(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fp_unop(uop, WASM_F64_ABS, 0);
}
int
codegen_FCHS(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fp_unop(uop, WASM_F64_NEG, 0);
}
int
codegen_FSQRT(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fp_unop(uop, WASM_F64_SQRT, 0);
}
int
codegen_FROUND_S(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fp_unop(uop, WASM_F32_DEMOTE_F64, WASM_F64_PROMOTE_F32);
}

/*Compares. Push x87_compare(a, b)'s answer: C0|C2|C3 unordered, C3
  equal, C0 less, 0 greater. a_local/b_local are f64 locals.*/
static void
wasm_fcom_push(int a_local, int b_local)
{
    wasm_i32_const(FPU_SW_C0 | FPU_SW_C2 | FPU_SW_C3);
    wasm_i32_const(FPU_SW_C3);
    wasm_i32_const(FPU_SW_C0);
    wasm_i32_const(0);
    wasm_local_get(a_local);
    wasm_local_get(b_local);
    wasm_op(WASM_F64_LT);
    wasm_op(WASM_SELECT);
    wasm_local_get(a_local);
    wasm_local_get(b_local);
    wasm_op(WASM_F64_EQ);
    wasm_op(WASM_SELECT);
    wasm_local_get(a_local);
    wasm_local_get(a_local);
    wasm_op(WASM_F64_NE);
    wasm_local_get(b_local);
    wasm_local_get(b_local);
    wasm_op(WASM_F64_NE);
    wasm_op(WASM_I32_OR);
    wasm_op(WASM_SELECT);
}

/*The answer on the stack becomes value when the images of a and b are
  ia and ib*/
static void
wasm_fcom_images(int a_local, int b_local, uint64_t ia, uint64_t ib, uint32_t value)
{
    wasm_local_set(WASM_LOCAL_T0);
    wasm_i32_const(value);
    wasm_local_get(WASM_LOCAL_T0);
    wasm_local_get(a_local);
    wasm_op(WASM_I64_REINTERPRET_F64);
    wasm_i64_const(ia);
    wasm_op(WASM_I64_EQ);
    wasm_local_get(b_local);
    wasm_op(WASM_I64_REINTERPRET_F64);
    wasm_i64_const(ib);
    wasm_op(WASM_I64_EQ);
    wasm_op(WASM_I32_AND);
    wasm_op(WASM_SELECT);
}

static int
wasm_fcom(uop_t *uop, int signed_zero, int chkcop)
{
    int a, b;

    if (!wasm_reg_is_int(uop->dest_reg_a_real) || !wasm_is_d(uop->src_reg_a_real) || !wasm_is_d(uop->src_reg_b_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    a = wasm_reg_local(uop->src_reg_a_real);
    b = wasm_reg_local(uop->src_reg_b_real);
    wasm_fcom_push(a, b);
    /*-0 against +0: less (opFCOMPP on a 287XL or later)*/
    if (signed_zero)
        wasm_fcom_images(a, b, 0x8000000000000000ULL, 0, FPU_SW_C0);
    /*x87_compare()'s CHKCOP case: equal*/
    if (chkcop)
        wasm_fcom_images(a, b, 0x3fec1a6ff866a936ULL, 0x3fec1a6ff866a938ULL, FPU_SW_C3);
    wasm_int_set(uop->dest_reg_a_real);
    return 0;
}
int
codegen_FCOM(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fcom(uop, 0, 0);
}
int
codegen_FCOM_SIGNED_ZERO(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fcom(uop, 1, 0);
}
int
codegen_FCOM_CHKCOP(UNUSED(codeblock_t *block), uop_t *uop)
{
    return wasm_fcom(uop, uop->imm_data ? 1 : 0, 1);
}
/*UOP_FTST: compare with +0 (-0 is equal)*/
int
codegen_FTST(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_reg_is_int(uop->dest_reg_a_real) || !wasm_is_d(uop->src_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_f64_const(0.0);
    wasm_local_set(WASM_LOCAL_FT0);
    wasm_fcom_push(wasm_reg_local(uop->src_reg_a_real), WASM_LOCAL_FT0);
    wasm_int_set(uop->dest_reg_a_real);
    return 0;
}

/*UOP_FCMP_JWITHIN_DEST: lo < src < hi, both ordered (a NaN fails)*/
int
codegen_FCMP_JWITHIN_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    int src = uop->src_reg_a_real;

    if (!wasm_is_d(src) || !wasm_is_d(uop->src_reg_b_real) || !wasm_is_d(uop->src_reg_c_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_get(wasm_reg_local(src));
    wasm_local_get(wasm_reg_local(uop->src_reg_b_real));
    wasm_op(WASM_F64_GT);
    wasm_local_get(wasm_reg_local(src));
    wasm_local_get(wasm_reg_local(uop->src_reg_c_real));
    wasm_op(WASM_F64_LT);
    wasm_op(WASM_I32_AND);
    wasm_br_if_dest(uop);
    return 0;
}

/*Integer conversions*/

/*UOP_MOV_DOUBLE_INT: dest = (double) src (W and L sign-extended, Q the
  int64 bit pattern of an FP local); exact but for large int64, which round
  to nearest as (double) int64 does*/
int
codegen_MOV_DOUBLE_INT(UNUSED(codeblock_t *block), uop_t *uop)
{
    int dest = uop->dest_reg_a_real;
    int src  = uop->src_reg_a_real;

    if (!wasm_is_d(dest)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    if (wasm_is_q(src)) {
        wasm_local_get(wasm_reg_local(src));
        wasm_op(WASM_I64_REINTERPRET_F64);
        wasm_op(WASM_F64_CONVERT_I64_S);
    } else if ((wasm_reg_bits(src) == 32) || (wasm_reg_bits(src) == 16)) {
        wasm_int_get(src, WASM_EXT_SX);
        wasm_op(WASM_F64_CONVERT_I32_S);
    } else {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_local_set(wasm_reg_local(dest));
    return 0;
}

/*WASM_LOCAL_FT0 = src rounded to an integral value by the x87 RC in
  cpu_state.new_fp_control (0 nearest-even, 1 down, 2 up, 3 chop)*/
static void
wasm_fp_round_rc(int src_local)
{
    wasm_load_abs(WASM_I32_LOAD, &cpu_state.new_fp_control);
    wasm_i32_const(3);
    wasm_op(WASM_I32_AND);
    wasm_local_set(WASM_LOCAL_T0);
    wasm_local_get(src_local);
    wasm_op(WASM_F64_NEAREST);
    wasm_local_get(src_local);
    wasm_op(WASM_F64_FLOOR);
    wasm_local_get(src_local);
    wasm_op(WASM_F64_CEIL);
    wasm_local_get(src_local);
    wasm_op(WASM_F64_TRUNC);
    wasm_local_get(WASM_LOCAL_T0);
    wasm_i32_const(2);
    wasm_op(WASM_I32_EQ);
    wasm_op(WASM_SELECT); /*up : chop*/
    wasm_local_get(WASM_LOCAL_T0);
    wasm_i32_const(1);
    wasm_op(WASM_I32_EQ);
    wasm_op(WASM_SELECT); /*down : that*/
    wasm_local_get(WASM_LOCAL_T0);
    wasm_op(WASM_I32_EQZ);
    wasm_op(WASM_SELECT); /*nearest : that*/
    wasm_local_set(WASM_LOCAL_FT0);
}

/*UOP_MOV_INT_DOUBLE: dest (W, L) = src rounded by the RC; a NaN or a value
  out of the integer's range gives the integer indefinite, as
  x87_fround16/x87_fround32*/
int
codegen_MOV_INT_DOUBLE(UNUSED(codeblock_t *block), uop_t *uop)
{
    int    dest = uop->dest_reg_a_real;
    int    src  = uop->src_reg_a_real;
    int    bits = wasm_reg_bits(dest);
    double lo, hi;

    if (!wasm_is_d(src) || ((bits != 32) && (bits != 16))) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    lo = (bits == 32) ? -2147483648.0 : -32768.0;
    hi = (bits == 32) ? 2147483647.0 : 32767.0;
    wasm_fp_round_rc(wasm_reg_local(src));
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_trunc_sat(WASM_I32_TRUNC_SAT_F64_S);
    wasm_i32_const((bits == 32) ? 0x80000000 : 0x8000);
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_f64_const(lo);
    wasm_op(WASM_F64_GE);
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_f64_const(hi);
    wasm_op(WASM_F64_LE);
    wasm_op(WASM_I32_AND);
    wasm_op(WASM_SELECT);
    wasm_int_set(dest);
    return 0;
}

/*UOP_MOV_INT_DOUBLE_64: dest (Q) = src_reg_b (the int64 of FILD m64, Q)
  when the tag src_reg_c has TAG_UINT64, else src_reg_a (D) rounded by the
  RC, the indefinite for a NaN or a value out of range (x87_fround)*/
int
codegen_MOV_INT_DOUBLE_64(UNUSED(codeblock_t *block), uop_t *uop)
{
    int dest = uop->dest_reg_a_real;
    int src  = uop->src_reg_a_real;

    if (!wasm_is_q(dest) || !wasm_is_d(src) || !wasm_is_q(uop->src_reg_b_real) || !wasm_reg_is_int(uop->src_reg_c_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_fp_round_rc(wasm_reg_local(src));
    wasm_local_get(wasm_reg_local(uop->src_reg_b_real));
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_trunc_sat(WASM_I64_TRUNC_SAT_F64_S);
    wasm_i64_const(0x8000000000000000ULL);
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_f64_const(-9223372036854775808.0);
    wasm_op(WASM_F64_GE);
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_f64_const(9223372036854775808.0);
    wasm_op(WASM_F64_LT);
    wasm_op(WASM_I32_AND);
    wasm_op(WASM_SELECT);
    wasm_op(WASM_F64_REINTERPRET_I64);
    wasm_int_get(uop->src_reg_c_real, WASM_EXT_ZX);
    wasm_i32_const(TAG_UINT64);
    wasm_op(WASM_I32_AND);
    wasm_op(WASM_SELECT);
    wasm_local_set(wasm_reg_local(dest));
    return 0;
}

/*UOP_FP_CONTROL_SET: src (W) is the control word just loaded. The RC goes
  to new_fp_control as codegen_set_rounding_mode() keeps it on wasm (the
  raw mode), and FERR# is lowered (x87_ferr_clear)*/
int
codegen_FP_CONTROL_SET(UNUSED(codeblock_t *block), uop_t *uop)
{
    if (!wasm_reg_is_int(uop->src_reg_a_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_addr(&cpu_state.new_fp_control);
    wasm_int_get(uop->src_reg_a_real, WASM_EXT_ZX);
    wasm_i32_const(10);
    wasm_op(WASM_I32_SHR_U);
    wasm_i32_const(3);
    wasm_op(WASM_I32_AND);
    wasm_store(WASM_I32_STORE, 0);
    wasm_addr(&fpu_ferr);
    wasm_i32_const(0);
    wasm_store(WASM_I32_STORE, 0);
    wasm_addr(&fpu_ignne);
    wasm_i32_const(0);
    wasm_store(WASM_I32_STORE, 0);
    return 0;
}

/*The divide's fast path (x87_divide_fast, x87.c)*/

/*Push the biased exponent of the f64 local (i32)*/
static void
wasm_fp_exponent(int local)
{
    wasm_local_get(local);
    wasm_op(WASM_I64_REINTERPRET_F64);
    wasm_i64_const(52);
    wasm_op(WASM_I64_SHR_U);
    wasm_op(WASM_I32_WRAP_I64);
    wasm_i32_const(0x7ff);
    wasm_op(WASM_I32_AND);
}

/*UOP_FDIV_JSLOW_DEST: to ptr when num (src_reg_a) or den (src_reg_b) has
  its exponent outside 553..1493 (a memory operand of the single kind:
  897..1493), or the quotient q (src_reg_c) has a zero fraction*/
int
codegen_FDIV_JSLOW_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    int kind   = (uop->imm_data >> 11) & 3;
    int lo_num = ((uop->imm_data & 0x200) && (kind == 1)) ? 897 : 553;
    int lo_den = ((uop->imm_data & 0x400) && (kind == 1)) ? 897 : 553;

    if (!wasm_is_d(uop->src_reg_a_real) || !wasm_is_d(uop->src_reg_b_real) || !wasm_is_d(uop->src_reg_c_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    wasm_fp_exponent(wasm_reg_local(uop->src_reg_a_real));
    wasm_i32_const(lo_num);
    wasm_op(WASM_I32_SUB);
    wasm_i32_const(1493 - lo_num);
    wasm_op(WASM_I32_GT_U);
    wasm_fp_exponent(wasm_reg_local(uop->src_reg_b_real));
    wasm_i32_const(lo_den);
    wasm_op(WASM_I32_SUB);
    wasm_i32_const(1493 - lo_den);
    wasm_op(WASM_I32_GT_U);
    wasm_op(WASM_I32_OR);
    wasm_local_get(wasm_reg_local(uop->src_reg_c_real));
    wasm_op(WASM_I64_REINTERPRET_F64);
    wasm_i64_const(0x000fffffffffffffULL);
    wasm_op(WASM_I64_AND);
    wasm_op(WASM_I64_EQZ);
    wasm_op(WASM_I32_OR);
    wasm_br_if_dest(uop);
    return 0;
}

/*Push the sign bit of the f64 local (i32 0/1)*/
static void
wasm_fp_signbit(int local)
{
    wasm_local_get(local);
    wasm_op(WASM_I64_REINTERPRET_F64);
    wasm_i64_const(63);
    wasm_op(WASM_I64_SHR_U);
    wasm_op(WASM_I32_WRAP_I64);
}

/*local = hi half of Veltkamp's split of src: t = 134217729 * src,
  t - (t - src)*/
static void
wasm_fp_split_hi(int src, int local)
{
    wasm_f64_const(134217729.0);
    wasm_local_get(src);
    wasm_op(WASM_F64_MUL);
    wasm_local_set(local);
    wasm_local_get(local);
    wasm_local_get(local);
    wasm_local_get(src);
    wasm_op(WASM_F64_SUB);
    wasm_op(WASM_F64_SUB);
    wasm_local_set(local);
}

/*UOP_FDIV_FLAGS_JSLOW_DEST: dest (L) = the status bits of the divide num
  (src_reg_b) / den (src_reg_c) with the host quotient q (src_reg_a): PE
  when the exact remainder r = num - q * den is not zero, C1 when r and num
  have opposite signs. At 24 bits (imm 0x2000) a single midpoint q with
  r != 0 or a single that is not normal goes to ptr, and when the single
  differs from q the bits are that rounding's. PE raised and unmasked goes
  to ptr as well.*/
int
codegen_FDIV_FLAGS_JSLOW_DEST(UNUSED(codeblock_t *block), uop_t *uop)
{
    int q, num, den;
    int pc24 = uop->imm_data & 0x2000;

    if ((IREG_GET_SIZE(uop->dest_reg_a_real) != IREG_SIZE_L) || !wasm_is_d(uop->src_reg_a_real) || !wasm_is_d(uop->src_reg_b_real) || !wasm_is_d(uop->src_reg_c_real)) {
        wasm_uop_unsupported(uop);
        return 0;
    }
    q   = wasm_reg_local(uop->src_reg_a_real);
    num = wasm_reg_local(uop->src_reg_b_real);
    den = wasm_reg_local(uop->src_reg_c_real);

    /*Dekker's exact product q * den = p + e, as x87_divide_fast without
      FMA: qh in FT0, bh in FT1, ql = q - qh, bl = den - bh, p = q * den*/
    wasm_fp_split_hi(q, WASM_LOCAL_FT0);
    wasm_fp_split_hi(den, WASM_LOCAL_FT1);
    /*num - p*/
    wasm_local_get(num);
    wasm_local_get(q);
    wasm_local_get(den);
    wasm_op(WASM_F64_MUL);
    wasm_op(WASM_F64_SUB);
    /*e = ((qh * bh - p) + qh * bl + ql * bh) + ql * bl*/
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_local_get(WASM_LOCAL_FT1);
    wasm_op(WASM_F64_MUL);
    wasm_local_get(q);
    wasm_local_get(den);
    wasm_op(WASM_F64_MUL);
    wasm_op(WASM_F64_SUB);
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_local_get(den);
    wasm_local_get(WASM_LOCAL_FT1);
    wasm_op(WASM_F64_SUB);
    wasm_op(WASM_F64_MUL);
    wasm_op(WASM_F64_ADD);
    wasm_local_get(q);
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_op(WASM_F64_SUB);
    wasm_local_get(WASM_LOCAL_FT1);
    wasm_op(WASM_F64_MUL);
    wasm_op(WASM_F64_ADD);
    wasm_local_get(q);
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_op(WASM_F64_SUB);
    wasm_local_get(den);
    wasm_local_get(WASM_LOCAL_FT1);
    wasm_op(WASM_F64_SUB);
    wasm_op(WASM_F64_MUL);
    wasm_op(WASM_F64_ADD);
    /*r = (num - p) - e*/
    wasm_op(WASM_F64_SUB);
    wasm_local_set(WASM_LOCAL_FT0);

    /*T1 = r != 0 ? PE | C1 (sign(r) != sign(num)) : 0*/
    wasm_fp_signbit(WASM_LOCAL_FT0);
    wasm_fp_signbit(num);
    wasm_op(WASM_I32_XOR);
    wasm_i32_const(9);
    wasm_op(WASM_I32_SHL);
    wasm_i32_const(FPU_SW_Precision);
    wasm_op(WASM_I32_OR);
    wasm_i32_const(0);
    wasm_local_get(WASM_LOCAL_FT0);
    wasm_f64_const(0.0);
    wasm_op(WASM_F64_NE);
    wasm_op(WASM_SELECT);
    wasm_local_set(WASM_LOCAL_T1);

    /*T2 = the conditions that go to the software divide*/
    if (pc24) {
        /*a single midpoint (fraction bits 28..0 = 1 0...0) with r != 0*/
        wasm_local_get(q);
        wasm_op(WASM_I64_REINTERPRET_F64);
        wasm_op(WASM_I32_WRAP_I64);
        wasm_i32_const(0x1fffffff);
        wasm_op(WASM_I32_AND);
        wasm_i32_const(0x10000000);
        wasm_op(WASM_I32_EQ);
        wasm_local_get(WASM_LOCAL_FT0);
        wasm_f64_const(0.0);
        wasm_op(WASM_F64_NE);
        wasm_op(WASM_I32_AND);
        /*the single not normal: biased exponent - 1 > 253 unsigned*/
        wasm_local_get(q);
        wasm_op(WASM_F32_DEMOTE_F64);
        wasm_op(WASM_I32_REINTERPRET_F32);
        wasm_i32_const(23);
        wasm_op(WASM_I32_SHR_U);
        wasm_i32_const(0xff);
        wasm_op(WASM_I32_AND);
        wasm_i32_const(1);
        wasm_op(WASM_I32_SUB);
        wasm_i32_const(253);
        wasm_op(WASM_I32_GT_U);
        wasm_op(WASM_I32_OR);
        wasm_local_set(WASM_LOCAL_T2);
        /*res = (double) (float) q in FT1; res != q: PE, C1 for the larger
          magnitude*/
        wasm_local_get(q);
        wasm_op(WASM_F32_DEMOTE_F64);
        wasm_op(WASM_F64_PROMOTE_F32);
        wasm_local_set(WASM_LOCAL_FT1);
        wasm_i32_const(FPU_SW_Precision | FPU_SW_C1);
        wasm_i32_const(FPU_SW_Precision);
        wasm_local_get(WASM_LOCAL_FT1);
        wasm_op(WASM_F64_ABS);
        wasm_local_get(q);
        wasm_op(WASM_F64_ABS);
        wasm_op(WASM_F64_GT);
        wasm_op(WASM_SELECT);
        wasm_local_get(WASM_LOCAL_T1);
        wasm_local_get(WASM_LOCAL_FT1);
        wasm_local_get(q);
        wasm_op(WASM_F64_NE);
        wasm_op(WASM_SELECT);
        wasm_local_set(WASM_LOCAL_T1);
    } else {
        wasm_i32_const(0);
        wasm_local_set(WASM_LOCAL_T2);
    }
    /*PE raised and unmasked (the uop is an order barrier: npxc is in
      cpu_state)*/
    wasm_load_abs(WASM_I32_LOAD16_U, &cpu_state.npxc);
    wasm_i32_const(FPU_SW_Precision);
    wasm_op(WASM_I32_XOR);
    wasm_local_get(WASM_LOCAL_T1);
    wasm_op(WASM_I32_AND);
    wasm_i32_const(FPU_SW_Precision);
    wasm_op(WASM_I32_AND);
    wasm_local_get(WASM_LOCAL_T2);
    wasm_op(WASM_I32_OR);
    wasm_local_set(WASM_LOCAL_T2);

    wasm_local_get(WASM_LOCAL_T1);
    wasm_int_set(uop->dest_reg_a_real);
    wasm_local_get(WASM_LOCAL_T2);
    wasm_br_if_dest(uop);
    return 0;
}

#endif
