#ifndef _CODEGEN_BACKEND_WASM_H_
#define _CODEGEN_BACKEND_WASM_H_

#include "codegen_backend_wasm_defs.h"

/*WebAssembly backend (wasm32, Emscripten). Design and work contract:
  pc-emulation/86box-wasm-jit-design.md.*/
#define CODEGEN_BACKEND_WASM

#define BLOCK_SIZE  0x4000
#define BLOCK_MASK  0x3fff
#define BLOCK_START 0

#define HASH_SIZE   0x20000
#define HASH_MASK   0x1ffff

#define HASH(l)     ((l) &0x1ffff)

#define BLOCK_MAX   0x3c0

/*Not an optional feature: the hook this backend needs to leave a block to
  the interpreter. codegen_ir_compile() asks codegen_backend_ir_check()
  before it allocates registers or emits anything; 0 means the block is not
  compiled (a uop without a handler, a debug knob, ...), and the dispatcher
  interprets it every time it runs until the block is recompiled.*/
#define CODEGEN_BACKEND_HAS_IR_CHECK
struct ir_data_t;
int codegen_backend_ir_check(struct ir_data_t *ir, codeblock_t *block);

/*Block linking (codegen_link.h). A block's end and its jumps out call
  codegen_wasm_link() (386_dynarec.c) with the exit's slot: it makes the
  checks the C loop would make between the two blocks and returns the next
  block's table index, which the block tail-calls (return_call_indirect), or
  0, and the block returns to the dispatcher. Slots are the generic ones
  (codegen_link_patch()); no link sets. Only with tail calls (checked at
  init): without them blocks end with the plain return.*/
#if !defined(USE_GDBSTUB)
#    define CODEGEN_BACKEND_HAS_BLOCK_LINK
extern int codegen_block_link;
struct codegen_link_slot_t;
extern struct codegen_link_slot_t *codegen_wasm_link_from;
uint32_t codegen_wasm_link(struct codegen_link_slot_t *slot);
typedef struct codegen_wasm_link_stats_t {
    uint64_t hit;
    uint64_t miss_key;   /*empty slot, or another pc/cs than it holds*/
    uint64_t miss_gen;   /*the target changed since the slot was filled*/
    uint64_t miss_event; /*something for the C loop to do*/
    uint64_t miss_time;  /*TSC moved in the block, timer due, slice over*/
    uint64_t miss_block; /*the target's lookup or pre-run checks*/
} codegen_wasm_link_stats_t;
extern codegen_wasm_link_stats_t codegen_wasm_link_stats;
#endif

/*The integer uops of the SETcc, BSWAP, BSF/BSR, CMPXCHG and multiply
  handlers (codegen_backend_wasm_uops_int.c): CMP_SET, TEST_SET, BSF, BSR,
  BSWAP, IMUL, IMUL_HI, IMUL_OV and MUL_HI*/
#define CODEGEN_BACKEND_HAS_INT_UOPS
/*Generic uop emitters store immediates with codegen_direct_write_*_imm*/
#define CODEGEN_BACKEND_HAS_MOV_IMM
/*The accesses and checks whose only way out of the block is a fault
  (codegen_uop_is_lazy) leave the dirty integer registers and the pending
  immediates in place and store them on that way out only: in the exit arm
  of wasm_exit_if()/wasm_exit_if_abrt() (codegen_backend_wasm.c)*/
#define CODEGEN_BACKEND_HAS_LAZY_WRITEBACK

/*The other optional CODEGEN_BACKEND_HAS_* features of the arm64 backend
  (cold regions, exit cycles, stack limit uops, ...) are left undefined for
  now: the generic code takes its plain paths.*/

/*x87 compares (codegen_backend_wasm_uops_fpu.c): FCOM_SIGNED_ZERO lets
  FCOMPP compile on a 287XL or later, FCOM_CHKCOP gives FCOM/FCOMP/FCOMPP
  x87_compare()'s CHKCOP case*/
#define CODEGEN_BACKEND_HAS_FCOM_SIGNED_ZERO
#define CODEGEN_BACKEND_HAS_FCOM_CHKCOP

/*Exit routes the generic code compares uop->p with. They are not code here:
  the handlers emit the route inline (wasm_emit_exit_route()).*/
extern void *codegen_gpf_rout;
extern void *codegen_ss_rout;
extern void *codegen_exit_rout;

/*block->data points at the head mem block of the block's code
  (codegen_allocator.c, MEM_BLOCK_SIZE bytes). Its first word is the table
  index of the block's wasm function: 0 (the null function pointer) when the
  block was left to the interpreter. The slot belongs to the mem block, so a
  kept version (codegen_block.c) keeps its function, and freeing the mem
  block releases the slot (codegen_backend_wasm_code_free()).*/
typedef void (*codegen_wasm_code_t)(void);

typedef struct codegen_wasm_runs_t {
    uint64_t compiled;
    uint64_t interpreted;
} codegen_wasm_runs_t;
extern codegen_wasm_runs_t codegen_wasm_runs;

static inline codegen_wasm_code_t
codegen_backend_wasm_code(const codeblock_t *block)
{
    uint32_t slot = *(const uint32_t *) &block->data[BLOCK_START];

    if (slot)
        codegen_wasm_runs.compiled++;
    else
        codegen_wasm_runs.interpreted++;
    return (codegen_wasm_code_t) (uintptr_t) slot;
}

/*Interpreted visits of a recorded block before the one that compiles it
  (WASM_JIT_THRESHOLD; 0 compiles on the second visit, as the other backends)*/
extern int codegen_wasm_threshold;

/*Blocks waiting on the pending list for their batch module
  (codegen_backend_wasm.c, WASM_JIT_BATCH); exec386_dynarec() ticks once per
  call while there are any*/
extern int codegen_wasm_pending;
void       codegen_backend_wasm_tick(void);

/*Called by the allocator for each mem block it frees or hands out*/
void codegen_backend_wasm_code_free(uint8_t *data);
void codegen_backend_wasm_code_clear(uint8_t *data);

/*Printed at the end of bench mode (src/wasm/wasm_main.c)*/
void codegen_backend_wasm_print_stats(void);

/*WASM_JIT_SECOND=1: one "jit s:" line per emulated second of bench mode
  with these counts for that second (wasm_main.c calls it after its line)*/
typedef struct codegen_wasm_sec_t {
    uint32_t marks;    /*first visits: block recorded while interpreted*/
    uint32_t compiles; /*compile passes (interpreted while compiled)*/
    uint32_t interp;   /*block runs interpreted by the dispatcher*/
    uint32_t flushes;  /*dirty code pages checked (codegen_check_flush)*/
    uint32_t mark_ins;    /*instructions interpreted by first visits*/
    uint32_t compile_ins; /*instructions interpreted by compile passes*/
} codegen_wasm_sec_t;
extern codegen_wasm_sec_t codegen_wasm_sec;
void codegen_backend_wasm_second_stats(void);

#endif
