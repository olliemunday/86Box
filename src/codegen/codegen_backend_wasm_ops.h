#ifndef _CODEGEN_BACKEND_WASM_OPS_H_
#define _CODEGEN_BACKEND_WASM_OPS_H_

/*WebAssembly bytecode emitter for the wasm backend.

  The function body of the block being compiled is emitted into one static
  buffer (the generic code's block_write_data/block_pos are not used). Each
  wasm_* call appends one instruction; operands go on the wasm value stack
  in the order the instruction takes them, e.g.

      wasm_local_get(a); wasm_i32_const(5); wasm_op(WASM_I32_ADD); wasm_local_set(d);

  Structured control flow: every wasm_block()/wasm_loop()/wasm_if() adds one
  level, wasm_end() removes it. A forward label (wasm_label_t) is a block:
  wasm_label_open() emits the block, wasm_label_br()/wasm_label_br_if()
  branch forward to its end, wasm_label_place() emits that end. Branch depths
  are computed from the levels when the branch is emitted, so nothing is
  patched afterwards. The IR's own jumps (UOP_TYPE_JUMP) use the same levels:
  the prologue opens one block per jump destination of the IR
  (codegen_backend_wasm.c, wasm_br_to_dest()).

  C calls (wasm_call_c()) go through call_indirect on the program's function
  table; the C function pointer is the table index, and the type comes from
  the program's own wasm binary (parsed once at init), so the module's type
  section always matches the callee exactly.*/

#include <stdint.h>

/*Value types*/
#define WASM_TYPE_I32 0x7f
#define WASM_TYPE_I64 0x7e
#define WASM_TYPE_F32 0x7d
#define WASM_TYPE_F64 0x7c

/*Opcodes (only the ones without immediates are used with wasm_op())*/
#define WASM_UNREACHABLE   0x00
#define WASM_NOP           0x01
#define WASM_BLOCK         0x02
#define WASM_LOOP          0x03
#define WASM_IF            0x04
#define WASM_ELSE          0x05
#define WASM_END           0x0b
#define WASM_BR            0x0c
#define WASM_BR_IF         0x0d
#define WASM_RETURN        0x0f
#define WASM_CALL          0x10
#define WASM_CALL_INDIRECT 0x11
/*Tail calls*/
#define WASM_RETURN_CALL_INDIRECT 0x13
#define WASM_DROP          0x1a
#define WASM_SELECT        0x1b
#define WASM_LOCAL_GET     0x20
#define WASM_LOCAL_SET     0x21
#define WASM_LOCAL_TEE     0x22

#define WASM_I32_LOAD      0x28
#define WASM_I64_LOAD      0x29
#define WASM_F32_LOAD      0x2a
#define WASM_F64_LOAD      0x2b
#define WASM_I32_LOAD8_S   0x2c
#define WASM_I32_LOAD8_U   0x2d
#define WASM_I32_LOAD16_S  0x2e
#define WASM_I32_LOAD16_U  0x2f
#define WASM_I64_LOAD8_U   0x31
#define WASM_I64_LOAD16_U  0x33
#define WASM_I64_LOAD32_U  0x35
#define WASM_I32_STORE     0x36
#define WASM_I64_STORE     0x37
#define WASM_F32_STORE     0x38
#define WASM_F64_STORE     0x39
#define WASM_I32_STORE8    0x3a
#define WASM_I32_STORE16   0x3b
#define WASM_I64_STORE8    0x3c
#define WASM_I64_STORE16   0x3d
#define WASM_I64_STORE32   0x3e

#define WASM_I32_CONST     0x41
#define WASM_I64_CONST     0x42
#define WASM_F32_CONST     0x43
#define WASM_F64_CONST     0x44

#define WASM_I32_EQZ       0x45
#define WASM_I32_EQ        0x46
#define WASM_I32_NE        0x47
#define WASM_I32_LT_S      0x48
#define WASM_I32_LT_U      0x49
#define WASM_I32_GT_S      0x4a
#define WASM_I32_GT_U      0x4b
#define WASM_I32_LE_S      0x4c
#define WASM_I32_LE_U      0x4d
#define WASM_I32_GE_S      0x4e
#define WASM_I32_GE_U      0x4f
#define WASM_I64_EQZ       0x50
#define WASM_I64_EQ        0x51
#define WASM_I64_NE        0x52
#define WASM_I64_LT_S      0x53
#define WASM_I64_LT_U      0x54
#define WASM_I64_GT_S      0x55
#define WASM_I64_GT_U      0x56
#define WASM_I64_LE_S      0x57
#define WASM_I64_LE_U      0x58
#define WASM_I64_GE_S      0x59
#define WASM_I64_GE_U      0x5a
#define WASM_F64_EQ        0x61
#define WASM_F64_NE        0x62
#define WASM_F64_LT        0x63
#define WASM_F64_GT        0x64
#define WASM_F64_LE        0x65
#define WASM_F64_GE        0x66

#define WASM_I32_CLZ       0x67
#define WASM_I32_CTZ       0x68
#define WASM_I32_POPCNT    0x69
#define WASM_I32_ADD       0x6a
#define WASM_I32_SUB       0x6b
#define WASM_I32_MUL       0x6c
#define WASM_I32_DIV_S     0x6d
#define WASM_I32_DIV_U     0x6e
#define WASM_I32_REM_S     0x6f
#define WASM_I32_REM_U     0x70
#define WASM_I32_AND       0x71
#define WASM_I32_OR        0x72
#define WASM_I32_XOR       0x73
#define WASM_I32_SHL       0x74
#define WASM_I32_SHR_S     0x75
#define WASM_I32_SHR_U     0x76
#define WASM_I32_ROTL      0x77
#define WASM_I32_ROTR      0x78
#define WASM_I64_CLZ       0x79
#define WASM_I64_CTZ       0x7a
#define WASM_I64_POPCNT    0x7b
#define WASM_I64_ADD       0x7c
#define WASM_I64_SUB       0x7d
#define WASM_I64_MUL       0x7e
#define WASM_I64_DIV_S     0x7f
#define WASM_I64_DIV_U     0x80
#define WASM_I64_REM_S     0x81
#define WASM_I64_REM_U     0x82
#define WASM_I64_AND       0x83
#define WASM_I64_OR        0x84
#define WASM_I64_XOR       0x85
#define WASM_I64_SHL       0x86
#define WASM_I64_SHR_S     0x87
#define WASM_I64_SHR_U     0x88
#define WASM_I64_ROTL      0x89
#define WASM_I64_ROTR      0x8a
#define WASM_F64_ABS       0x99
#define WASM_F64_NEG       0x9a
#define WASM_F64_CEIL      0x9b
#define WASM_F64_FLOOR     0x9c
#define WASM_F64_TRUNC     0x9d
#define WASM_F64_NEAREST   0x9e
#define WASM_F64_SQRT      0x9f
#define WASM_F64_ADD       0xa0
#define WASM_F64_SUB       0xa1
#define WASM_F64_MUL       0xa2
#define WASM_F64_DIV       0xa3
#define WASM_F64_MIN       0xa4
#define WASM_F64_MAX       0xa5
#define WASM_F64_COPYSIGN  0xa6

#define WASM_I32_WRAP_I64        0xa7
#define WASM_I32_TRUNC_F64_S     0xaa
#define WASM_I64_EXTEND_I32_S    0xac
#define WASM_I64_EXTEND_I32_U    0xad
#define WASM_I64_TRUNC_F64_S     0xb0
#define WASM_F32_DEMOTE_F64      0xb6
#define WASM_F64_CONVERT_I32_S   0xb7
#define WASM_F64_CONVERT_I64_S   0xb9
#define WASM_F64_PROMOTE_F32     0xbb
#define WASM_I32_REINTERPRET_F32 0xbc
#define WASM_I64_REINTERPRET_F64 0xbd
#define WASM_F32_REINTERPRET_I32 0xbe
#define WASM_F64_REINTERPRET_I64 0xbf
#define WASM_I32_EXTEND8_S       0xc0
#define WASM_I32_EXTEND16_S      0xc1

/*Raw bytes and LEB128*/
void     wasm_emit_byte(uint8_t v);
void     wasm_emit_uleb(uint32_t v);
void     wasm_emit_sleb32(int32_t v);
void     wasm_emit_sleb64(int64_t v);
/*A uleb always 5 bytes long, for a value patched later with
  wasm_patch_uleb5(); returns its position in the body*/
uint32_t wasm_emit_uleb5(uint32_t v);
void     wasm_patch_uleb5(uint32_t pos, uint32_t v);

/*Instructions*/
void wasm_op(uint8_t op);
void wasm_i32_const(uint32_t v);
void wasm_i64_const(uint64_t v);
void wasm_f64_const(double v);
void wasm_local_get(int idx);
void wasm_local_set(int idx);
void wasm_local_tee(int idx);
/*Memory access at the address on the stack plus offset (no alignment
  assumed: the access may be misaligned)*/
void wasm_load(uint8_t op, uint32_t offset);
void wasm_store(uint8_t op, uint32_t offset);
/*Load from a fixed address in linear memory (cpu_state, globals)*/
void wasm_load_abs(uint8_t op, const void *p);
/*Push the fixed address of a store; the value goes on top, then wasm_store(op, 0)*/
void wasm_addr(const void *p);
void wasm_drop(void);
void wasm_return(void);
/*return_call_indirect of type 0, () -> (), through table 0: the table index
  on the stack*/
void wasm_return_call_indirect_void(void);

/*Structured control flow. blocktype is void (0x40) for all of them*/
void wasm_block(void);
void wasm_loop(void);
void wasm_if(void);
void wasm_else(void);
void wasm_end(void);
void wasm_br(int depth);
void wasm_br_if(int depth);
/*Current nesting level inside the function body (0 = function level)*/
int  wasm_level(void);

/*Forward labels*/
typedef struct wasm_label_t {
    int level;
} wasm_label_t;
wasm_label_t wasm_label_open(void);
void         wasm_label_br(wasm_label_t label);
void         wasm_label_br_if(wasm_label_t label);
void         wasm_label_place(wasm_label_t label);
/*Branch to the block opened at level (wasm_level() right after it opened)*/
void         wasm_br_level(int level);
void         wasm_br_if_level(int level);

/*Function types*/
#define WASM_SIG_MAX_PARAMS 8
typedef struct wasm_sig_t {
    uint8_t nparams;
    uint8_t params[WASM_SIG_MAX_PARAMS];
    uint8_t nresults;
    uint8_t result;
} wasm_sig_t;
/*Index of sig in the type section of the module being built (added if
  new). Type 0 is () -> (), the block function's.*/
int wasm_type_index(const wasm_sig_t *sig);
/*The type of the C function at table index fn, from the program's binary.
  Returns 0 if unknown (not in the table).*/
int wasm_func_sig(const void *fn, wasm_sig_t *sig);

/*call_indirect to the C function fn with nargs i32 arguments already on the
  stack. Parameters past nargs get 0. The i32 arguments given must be i32
  parameters. want_result: 1 leaves the result on the stack as an i32
  (an i64 result is wrapped), 0 drops any result. Returns 0 on success, -1
  if the call cannot be made (unknown function, mismatched types): the block
  is then marked failed and left to the interpreter.*/
int wasm_call_c(const void *fn, int nargs, int want_result);
/*The same with the arguments taken from the UOP_LOAD_FUNC_ARG_n locals,
  converted to each parameter's type (i32, or i64 zero-extended)*/
int wasm_call_c_args(const void *fn, int want_result);

/*Per block: start a new body, and assemble the module around it. The
  module imports "e" "m" (the shared memory) and "e" "t" (the function
  table) and exports "0", the block function. Returns its size, 0 if it
  does not fit or the body is not well nested. wasm_func_build() gives the
  function body alone (as in the code section, without its size), and
  wasm_module_build_funcs() a module of n such bodies, function c exported
  as c in base 36.*/
void     wasm_body_begin(void);
int      wasm_body_failed(void);
uint32_t wasm_body_size(void);
uint32_t wasm_module_build(uint8_t *out, uint32_t max, uint32_t mem_pages_min, uint32_t mem_pages_max);
uint32_t wasm_func_build(uint8_t *out, uint32_t max);
uint32_t wasm_module_build_funcs(uint8_t *out, uint32_t max, uint32_t mem_pages_min, uint32_t mem_pages_max,
                                 uint8_t *const *bodies, const uint32_t *sizes, int n);

/*Set by the backend when the body cannot be finished*/
void wasm_body_fail(void);

#endif
