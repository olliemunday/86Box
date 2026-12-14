#ifndef _CODEGEN_BACKEND_WASM_DEFS_H_
#define _CODEGEN_BACKEND_WASM_DEFS_H_

/*WebAssembly backend: register model (see pc-emulation/86box-wasm-jit-design.md).

  Each code block is one wasm function () -> () in a module of its own. The
  host registers the allocator hands out are locals of that function:

    locals  0..15  integer host registers (i32), host reg number n = local n
    locals 16..23  FP host registers (f64), host reg number n = local 16 + n.
                   An x87 value is the double itself; a 64-bit MMX value is
                   kept as its bit pattern (f64.reinterpret_i64 /
                   i64.reinterpret_f64 around each integer operation).
                   local.get/set and f64.load/store are bit exact, so NaN
                   payloads survive moves; only f64 arithmetic may change them.
    locals 24..27  call arguments loaded by UOP_LOAD_FUNC_ARG_n (i32)
    locals 28..35  i32 scratch for handlers (WASM_LOCAL_T0..T7)
    locals 36..37  f64 scratch (WASM_LOCAL_FT0..FT1)
    locals 38..39  i64 scratch (WASM_LOCAL_LT0..LT1)

  A uop operand's _real field is (host reg number | IREG size). Sizes D and Q
  live in the FP set, the others (L, W, B, BH) in the integer set
  (wasm_reg_local()). Locals survive C calls, so no host register is volatile.*/

#define CODEGEN_HOST_REGS    16
#define CODEGEN_HOST_FP_REGS 8

#define WASM_LOCAL_INT_BASE  0
#define WASM_LOCAL_FP_BASE   16
#define WASM_LOCAL_ARG(n)    (24 + (n))
#define WASM_LOCAL_T0        28
#define WASM_LOCAL_T1        29
#define WASM_LOCAL_T2        30
#define WASM_LOCAL_T3        31
/*Used by wasm_int_set() only*/
#define WASM_LOCAL_INSERT    32
/*Guest address of a memory access (codegen_backend_wasm_uops_mem.c)*/
#define WASM_LOCAL_ADDR      33
/*readlookup2[]/writelookup2[] entry of that access*/
#define WASM_LOCAL_LOOKUP    34
/*Value of a store*/
#define WASM_LOCAL_VALUE     35
#define WASM_LOCAL_FT0       36
#define WASM_LOCAL_FT1       37
#define WASM_LOCAL_LT0       38
#define WASM_LOCAL_LT1       39

#define WASM_LOCALS_I32_TEMP 12 /*24..35*/
#define WASM_LOCALS_F64_TEMP 2  /*36..37*/
#define WASM_LOCALS_I64_TEMP 2  /*38..39*/

/*Scratch area in linear memory standing in for the native backends' stack
  frame: the IREG_temp* registers and the FPU TOP difference live at the
  "stack offsets" codegen_reg.c gives them (codegen_direct_*_stack()). Only
  one block runs at a time and blocks do not nest, so one static area is
  enough.*/
#define WASM_FRAME_SIZE      128

#endif
