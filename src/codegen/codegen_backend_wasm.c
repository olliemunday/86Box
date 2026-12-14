/*WebAssembly backend of the new dynamic recompiler (wasm32, Emscripten).
  Design and work contract: pc-emulation/86box-wasm-jit-design.md.

  Each compiled code block is one wasm module, compiled and instantiated
  synchronously as the block is finished. The module imports the program's
  shared memory and its function table, exports its one function, and that
  function is put in a slot of the table: the slot number is a C function
  pointer the dispatcher calls (codegen_backend_wasm.h).

  This file: init, the per-block check that decides whether the block can be
  compiled at all (codegen_backend_ir_check()), prologue/epilogue, the jumps
  inside a block, the register load/store helpers of the register allocator
  (codegen_direct_*), the table slots, the JS glue and the statistics.*/
#if defined __wasm32__

#    include <inttypes.h>
#    include <stdint.h>
#    include <stdio.h>
#    include <stdlib.h>
#    include <string.h>
#    include <emscripten.h>
#    include <86box/86box.h>
#    include "cpu.h"
#    include <86box/mem.h>
#    include <86box/plat.h>
#    include <86box/plat_unused.h>
#    include "x86.h"
#    include "x86seg_common.h"
#    include "x86seg.h"
#    include "x87_sf.h"
#    include "x87.h"
#    include "386_common.h"

#    include "codegen.h"
#    include "codegen_allocator.h"
#    include "codegen_backend.h"
#    include "codegen_ir_defs.h"
#    include "codegen_reg.h"
#    include "codegen_backend_wasm_ops.h"
#    include "codegen_backend_wasm_uops.h"
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
#        include "codegen_link.h"
#    endif

/*Host registers: their numbers are the local numbers (codegen_backend_wasm_defs.h).
  Locals keep their values across C calls, so none is volatile.*/
host_reg_def_t codegen_host_reg_list[CODEGEN_HOST_REGS] = {
    { 0, 0 },
    { 1, 0 },
    { 2, 0 },
    { 3, 0 },
    { 4, 0 },
    { 5, 0 },
    { 6, 0 },
    { 7, 0 },
    { 8, 0 },
    { 9, 0 },
    { 10, 0 },
    { 11, 0 },
    { 12, 0 },
    { 13, 0 },
    { 14, 0 },
    { 15, 0 }
};

host_reg_def_t codegen_host_fp_reg_list[CODEGEN_HOST_FP_REGS] = {
    { 0, 0 },
    { 1, 0 },
    { 2, 0 },
    { 3, 0 },
    { 4, 0 },
    { 5, 0 },
    { 6, 0 },
    { 7, 0 }
};

/*The routes are not code: three distinct addresses the generic code and the
  handlers compare uop->p with (wasm_emit_route())*/
static uint8_t wasm_routes[3];
void          *codegen_exit_rout = &wasm_routes[0];
void          *codegen_gpf_rout  = &wasm_routes[1];
void          *codegen_ss_rout   = &wasm_routes[2];

/*Stands in for the native backends' stack frame (IREG_temp*, the FPU TOP
  difference): codegen_direct_*_stack() take offsets into it*/
static uint8_t wasm_frame[WASM_FRAME_SIZE] __attribute__((aligned(16)));

codegen_wasm_runs_t codegen_wasm_runs;
codegen_wasm_sec_t  codegen_wasm_sec;
int                 codegen_wasm_threshold;

#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
codegen_link_slot_t codegen_link_slots[BLOCK_SIZE][CODEGEN_LINK_SLOTS];

/*Blocks link only if the engine has tail calls (codegen_wasm_js_tail_calls())*/
static int wasm_link_ok;
/*Exits of the block being compiled that took a slot*/
static int wasm_link_site;
#    endif

/*JS glue*/
EM_JS(int, codegen_wasm_js_init, (void), {
    /*Signature of every function in the program's table, from the program's
      own binary: call_indirect from a block module must name the exact type*/
    try {
        var b = getBinarySync(wasmBinaryFile);
        var pos = 8;
        function uleb() {
            var r = 0, s = 0, x;
            do {
                x = b[pos++];
                r += (x & 0x7f) * Math.pow(2, s);
                s += 7;
            } while (x & 0x80);
            return r;
        }
        function sleb() {
            var r = 0, s = 0, x;
            do {
                x = b[pos++];
                r |= (x & 0x7f) << s;
                s += 7;
            } while (x & 0x80);
            if ((s < 32) && (x & 0x40))
                r |= -1 << s;
            return r;
        }
        function limits() {
            var f = uleb();
            uleb();
            if (f & 1)
                uleb();
        }
        function skipexpr() {
            /*Constant expressions only: i32.const, ref.func, ref.null, global.get*/
            var v = -1;
            for (;;) {
                var op = b[pos++];
                if (op == 0x0b)
                    return v;
                if (op == 0x41)
                    v = sleb();
                else if (op == 0xd2)
                    v = uleb();
                else if (op == 0xd0) {
                    pos++;
                    v = -1;
                } else if (op == 0x23)
                    uleb();
                else
                    throw 'element expression op ' + op;
            }
        }
        var types = [];
        var funcs = [];
        var tab = [];
        while (pos < b.length) {
            var id = b[pos++];
            var size = uleb();
            var end = pos + size;
            if (id == 1) {
                var n = uleb();
                for (var i = 0; i < n; i++) {
                    if (b[pos++] != 0x60)
                        throw 'type form';
                    var np = uleb();
                    var p = Array.from(b.subarray(pos, pos + np));
                    pos += np;
                    var nr = uleb();
                    var r = Array.from(b.subarray(pos, pos + nr));
                    pos += nr;
                    types.push([ p, r ]);
                }
            } else if (id == 2) {
                var n = uleb();
                for (var i = 0; i < n; i++) {
                    var l = uleb();
                    pos += l;
                    l = uleb();
                    pos += l;
                    var kind = b[pos++];
                    if (kind == 0)
                        funcs.push(uleb());
                    else if (kind == 1) {
                        pos++;
                        limits();
                    } else if (kind == 2)
                        limits();
                    else if (kind == 3)
                        pos += 2;
                    else if (kind == 4) {
                        pos++;
                        uleb();
                    } else
                        throw 'import kind ' + kind;
                }
            } else if (id == 3) {
                var n = uleb();
                for (var i = 0; i < n; i++)
                    funcs.push(uleb());
            } else if (id == 9) {
                var n = uleb();
                for (var i = 0; i < n; i++) {
                    var flags = uleb();
                    var table = 0, offset = -1, exprs = (flags & 4) != 0;
                    if (flags & 1) {
                        /*passive or declarative: no table index*/
                        pos++;
                    } else {
                        if (flags & 2)
                            table = uleb();
                        offset = skipexpr();
                        if (flags & 2)
                            pos++;
                    }
                    var m = uleb();
                    for (var j = 0; j < m; j++) {
                        var f = exprs ? skipexpr() : uleb();
                        if (!(flags & 1) && (table == 0) && (f >= 0) && (offset >= 0))
                            tab[offset + j] = f;
                    }
                }
            }
            pos = end;
        }
        var t = new Int32Array(tab.length).fill(-1);
        for (var i = 0; i < tab.length; i++) {
            if (tab[i] !== undefined)
                t[i] = funcs[tab[i]];
        }
        Module['wasmJitTypes'] = types;
        Module['wasmJitTab'] = t;
        return types.length ? t.length : 0;
    } catch (e) {
        console.error('wasm jit: cannot read the program binary: ' + e);
        return 0;
    }
});

EM_JS(int, codegen_wasm_js_func_sig, (uint32_t fn, uint8_t *out), {
    var t = Module['wasmJitTab'];
    if (!t || (fn >= t.length) || (t[fn] < 0))
        return 0;
    var ty = Module['wasmJitTypes'][t[fn]];
    if ((ty[0].length > 8) || (ty[1].length > 1))
        return 0;
    HEAPU8[out] = ty[0].length;
    for (var i = 0; i < ty[0].length; i++)
        HEAPU8[out + 1 + i] = ty[0][i];
    HEAPU8[out + 9] = ty[1].length;
    HEAPU8[out + 10] = ty[1].length ? ty[1][0] : 0;
    return 1;
});

EM_JS(int, codegen_wasm_js_instantiate, (const uint8_t *p, uint32_t len, uint32_t slot), {
    try {
        var mod = new WebAssembly.Module(HEAPU8.slice(p, p + len));
        var inst = new WebAssembly.Instance(mod, { 'e': { 'm': wasmMemory, 't': wasmTable } });
        var f = inst.exports['0'];
        wasmTable.set(slot, f);
        if ((typeof wasmTableMirror != 'undefined') && (slot < wasmTableMirror.length))
            wasmTableMirror[slot] = f;
        return 1;
    } catch (e) {
        var n = Module['wasmJitErrors'] = (Module['wasmJitErrors'] || 0) + 1;
        if (n <= 5)
            console.error('wasm jit: module rejected: ' + e);
        return 0;
    }
});

/*A module of n block functions (wasm_module_build_funcs()): function c goes
  into table slot slots[c]*/
EM_JS(int, codegen_wasm_js_instantiate_funcs, (const uint8_t *p, uint32_t len, const uint32_t *slots, int n), {
    try {
        var mod = new WebAssembly.Module(HEAPU8.slice(p, p + len));
        var inst = new WebAssembly.Instance(mod, { 'e': { 'm': wasmMemory, 't': wasmTable } });
        var ex = inst.exports;
        var mirror = (typeof wasmTableMirror != 'undefined') ? wasmTableMirror : null;
        for (var c = 0; c < n; c++) {
            var slot = HEAPU32[(slots >> 2) + c];
            var f = ex[c.toString(36)];
            wasmTable.set(slot, f);
            if (mirror && (slot < mirror.length))
                mirror[slot] = f;
        }
        return 1;
    } catch (e) {
        var k = Module['wasmJitErrors'] = (Module['wasmJitErrors'] || 0) + 1;
        if (k <= 5)
            console.error('wasm jit: batch module rejected: ' + e);
        return 0;
    }
});

/*1 if the engine validates return_call_indirect (tail calls)*/
EM_JS(int, codegen_wasm_js_tail_calls, (void), {
    try {
        return WebAssembly.validate(new Uint8Array([
            0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
            0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
            0x03, 0x02, 0x01, 0x00,
            0x04, 0x04, 0x01, 0x70, 0x00, 0x00,
            0x0a, 0x09, 0x01, 0x07, 0x00, 0x41, 0x00, 0x13, 0x00, 0x00, 0x0b
        ])) ? 1 : 0;
    } catch (e) {
        return 0;
    }
});

EM_JS(int, codegen_wasm_js_table_grow, (int n), {
    try {
        return wasmTable.grow(n);
    } catch (e) {
        console.error('wasm jit: table.grow: ' + e);
        return -1;
    }
});

EM_JS(int, codegen_wasm_js_table_size, (void), {
    return wasmTable.length;
});

EM_JS(void, codegen_wasm_js_table_clear, (uint32_t slot), {
    wasmTable.set(slot, null);
    if ((typeof wasmTableMirror != 'undefined') && (slot < wasmTableMirror.length))
        wasmTableMirror[slot] = undefined;
});

/*Emscripten's getenv() does not see node's environment*/
EM_JS(int, codegen_wasm_js_env_int, (const char *name, int def), {
    if ((typeof process == 'undefined') || !process.env)
        return def;
    var v = process.env[UTF8ToString(name)];
    if ((v === undefined) || !v.length)
        return def;
    var n = parseInt(v);
    return isNaN(n) ? def : n;
});

EM_JS(int, codegen_wasm_js_env_list, (const char *name, int *out, int max), {
    if ((typeof process == 'undefined') || !process.env)
        return 0;
    var v = process.env[UTF8ToString(name)];
    if (!v)
        return 0;
    var n = 0;
    v.split(',').forEach(function(s) {
        var x = parseInt(s.trim());
        if (!isNaN(x) && (n < max))
            HEAP32[(out >> 2) + n++] = x;
    });
    return n;
});

/*Process CPU time in ms (user + system, all threads), for WASM_JIT_SECOND*/
EM_JS(double, codegen_wasm_js_cpu_ms, (void), {
    if ((typeof process == 'undefined') || !process.cpuUsage)
        return 0;
    var u = process.cpuUsage();
    return (u.user + u.system) / 1000;
});

/*WASM_JIT_DUMP=dir: write the module of a block to dir/<n>-<pc>[-bad].wasm*/
EM_JS(void, codegen_wasm_js_dump, (const uint8_t *p, uint32_t len, int n, uint32_t pc, int bad), {
    try {
        var dir = process.env['WASM_JIT_DUMP'];
        if (!dir)
            return;
        var fs = require('fs');
        var name = dir + '/' + String(n).padStart(6, '0') + '-' + (pc >>> 0).toString(16) + (bad ? '-bad' : "") + '.wasm';
        fs.writeFileSync(name, HEAPU8.slice(p, p + len));
    } catch (e) {
    }
});

/*Knobs and statistics*/
enum {
    WASM_LEFT_MISSING,   /*a uop without a handler*/
    WASM_LEFT_KNOB,      /*a uop disabled by WASM_JIT_DISABLE_UOPS*/
    WASM_LEFT_CAP,       /*WASM_JIT_MAX_BLOCKS reached*/
    WASM_LEFT_DISABLED,  /*WASM_JIT_DISABLE, or init failed*/
    WASM_LEFT_BACKWARD,  /*a jump backwards inside the block*/
    WASM_LEFT_HANDLER,   /*a handler could not handle its operands*/
    WASM_LEFT_BUILD,     /*the module did not fit or was not well nested*/
    WASM_LEFT_INSTANCE,  /*the module did not compile or instantiate*/
    WASM_LEFT_SLOT,      /*no table slot*/
    WASM_LEFT_NR
};
static const char *const wasm_left_names[WASM_LEFT_NR] = {
    "missing uop", "uop disabled", "block cap", "jit disabled", "backward jump",
    "handler unsupported", "module build", "instantiate", "table slot"
};

static struct {
    int      disabled;
    int      max_blocks;
    int      log;
    int      dump_max;
    int      timing;
    int      second;
    uint8_t  uop_disabled[UOP_MAX];

    uint64_t compiled;
    uint64_t left[WASM_LEFT_NR];
    uint64_t missing_blocks[UOP_MAX]; /*blocks containing the uop, left for a missing uop*/
    uint64_t missing_only[UOP_MAX];   /*blocks where it was the only missing type*/
    uint64_t handler_failed[UOP_MAX]; /*handler gave up on its operands*/
    uint64_t instantiated;
    uint64_t module_bytes;
    double   emit_ms;
    double   instantiate_ms;
    int      slots_live;
    int      slots_peak;
    uint64_t freed;
    uint64_t batches;      /*batch modules instantiated*/
    uint64_t batch_funcs;  /*block functions in them*/
    uint64_t batch_dropped; /*pending blocks freed before their batch*/
} wasm_stats;

/*The compile time statistics, only with WASM_JIT_TIMING=1 or WASM_JIT_LOG:
  emscripten_get_now() leaves wasm for JS, three times per block (1% of a
  Windows 95 boot)*/
static double
wasm_now(void)
{
    return wasm_stats.timing ? emscripten_get_now() : 0.0;
}

/*Table slots. A free slot holds null; freed slots are reused first.*/
#    define WASM_SLOT_CHUNK 1024
static uint32_t *wasm_slot_free;
static int       wasm_slot_free_nr;
static int       wasm_slot_free_size;

static uint32_t
wasm_slot_alloc(void)
{
    if (!wasm_slot_free_nr) {
        int base = codegen_wasm_js_table_grow(WASM_SLOT_CHUNK);

        if (base <= 0)
            return 0;
        if (wasm_slot_free_size < WASM_SLOT_CHUNK) {
            uint32_t *n = realloc(wasm_slot_free, (wasm_slot_free_size + WASM_SLOT_CHUNK) * sizeof(uint32_t));

            if (!n)
                return 0;
            wasm_slot_free = n;
            wasm_slot_free_size += WASM_SLOT_CHUNK;
        }
        /*Lowest first*/
        for (int c = WASM_SLOT_CHUNK - 1; c >= 0; c--)
            wasm_slot_free[wasm_slot_free_nr++] = base + c;
    }
    wasm_stats.slots_live++;
    if (wasm_stats.slots_live > wasm_stats.slots_peak)
        wasm_stats.slots_peak = wasm_stats.slots_live;
    return wasm_slot_free[--wasm_slot_free_nr];
}

static void
wasm_slot_release(uint32_t slot)
{
    if (wasm_slot_free_nr == wasm_slot_free_size) {
        uint32_t *n = realloc(wasm_slot_free, (wasm_slot_free_size + WASM_SLOT_CHUNK) * sizeof(uint32_t));

        if (!n)
            return; /*leaked: never reused*/
        wasm_slot_free = n;
        wasm_slot_free_size += WASM_SLOT_CHUNK;
    }
    codegen_wasm_js_table_clear(slot);
    wasm_stats.freed++;
    wasm_slot_free[wasm_slot_free_nr++] = slot;
    wasm_stats.slots_live--;
}

/*Batches (WASM_JIT_BATCH=n): a finished block's function body is kept on
  the pending list instead of becoming a module of its own, and the block is
  interpreted (slot 0) until the list is turned into one module of up to n
  functions: when it is full, or WASM_JIT_BATCH_AGE dispatcher calls
  (exec386_dynarec(), one per CPU quantum) after its first entry. A module's
  fixed cost (tens of microseconds) is paid once per batch, and blocks
  compiled together, which tend to run together, share one module's code
  space instead of crossing between thousands of modules.
  The mem block's second word is the block's index in the list + 1 (0 when
  not pending); freeing the mem block drops the entry. A function of a batch
  is reachable only through its table slot, which is released as with a
  module of its own: the batch module lives while any of its slots does.*/
#    define WASM_BATCH_MAX 512
/*Measured on the Windows 95 boot (86box-wasm-jit-design.md, Performance)*/
#    define WASM_BATCH_DEFAULT     256
#    define WASM_BATCH_AGE_DEFAULT 8
#    define WASM_THRESHOLD_DEFAULT 8
typedef struct wasm_pend_t {
    uint8_t *data; /*the block's head mem block, NULL once dropped*/
    uint8_t *body;
    uint32_t size;
} wasm_pend_t;
static wasm_pend_t wasm_pend[WASM_BATCH_MAX];
static int         wasm_pend_nr; /*entries used, dropped ones included*/
static int         wasm_pend_age;
static int         wasm_batch_max;
static int         wasm_batch_age;
int                codegen_wasm_pending;

static void
wasm_pend_drop(uint8_t *data)
{
    uint32_t i = ((uint32_t *) data)[1];

    ((uint32_t *) data)[1] = 0;
    if (!i || (i > (uint32_t) wasm_pend_nr) || (wasm_pend[i - 1].data != data))
        return;
    free(wasm_pend[i - 1].body);
    wasm_pend[i - 1].data = NULL;
    wasm_pend[i - 1].body = NULL;
    wasm_stats.batch_dropped++;
}

void
codegen_backend_wasm_code_clear(uint8_t *data)
{
    *(uint32_t *) data = 0;
    if (((uint32_t *) data)[1])
        wasm_pend_drop(data);
}

void
codegen_backend_wasm_code_free(uint8_t *data)
{
    uint32_t slot = *(uint32_t *) data;

    if (slot) {
        *(uint32_t *) data = 0;
        wasm_slot_release(slot);
    }
    if (((uint32_t *) data)[1])
        wasm_pend_drop(data);
}

void
codegen_backend_init(void)
{
    codeblock_t *block;
    uint8_t      large_block = 0;
    uint8_t      large_hash  = 0;
    int          list[64];
    int          nr;

    codeblock      = plat_mmap(BLOCK_SIZE * sizeof(codeblock_t), 0, &large_block);
    codeblock_hash = plat_mmap(HASH_SIZE * sizeof(codeblock_t *), 0, &large_hash);

    for (int c = 0; c < BLOCK_SIZE; c++)
        codeblock[c].valid = 0;

    /*Block 0 owns a mem block, as with the other backends*/
    block_current         = 0;
    block_pos             = 0;
    block                 = &codeblock[block_current];
    block->head_mem_block = codegen_allocator_allocate(NULL, block_current);
    block->data           = codeblock_allocator_get_ptr(block->head_mem_block);
    block_write_data      = NULL;

    memset(&wasm_stats, 0, sizeof(wasm_stats));
    wasm_stats.disabled   = codegen_wasm_js_env_int("WASM_JIT_DISABLE", 0);
    wasm_stats.max_blocks = codegen_wasm_js_env_int("WASM_JIT_MAX_BLOCKS", -1);
    wasm_stats.log        = codegen_wasm_js_env_int("WASM_JIT_LOG", 0);
    wasm_stats.dump_max   = codegen_wasm_js_env_int("WASM_JIT_DUMP_MAX", 200);
    wasm_stats.second     = codegen_wasm_js_env_int("WASM_JIT_SECOND", 0);
    codegen_wasm_threshold = codegen_wasm_js_env_int("WASM_JIT_THRESHOLD", WASM_THRESHOLD_DEFAULT);
    wasm_batch_max         = codegen_wasm_js_env_int("WASM_JIT_BATCH", WASM_BATCH_DEFAULT);
    wasm_batch_age         = codegen_wasm_js_env_int("WASM_JIT_BATCH_AGE", WASM_BATCH_AGE_DEFAULT);
    if (wasm_batch_max > WASM_BATCH_MAX)
        wasm_batch_max = WASM_BATCH_MAX;
    if (wasm_batch_max == 1)
        wasm_batch_max = 0;
    wasm_stats.timing     = codegen_wasm_js_env_int("WASM_JIT_TIMING", 0) || wasm_stats.log || wasm_stats.second;
    nr                    = codegen_wasm_js_env_list("WASM_JIT_DISABLE_UOPS", list, 64);
    for (int c = 0; c < nr; c++) {
        if ((list[c] >= 0) && (list[c] < UOP_MAX))
            wasm_stats.uop_disabled[list[c]] = 1;
    }

#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    wasm_link_ok = codegen_wasm_js_tail_calls() && !codegen_wasm_js_env_int("WASM_JIT_NO_LINK", 0);
#    endif

    if (!wasm_stats.disabled) {
        int entries = codegen_wasm_js_init();

        if (!entries)
            wasm_stats.disabled = 1;
        else if (wasm_stats.log)
            printf("wasm jit: %d table entries typed, table size %d\n", entries, codegen_wasm_js_table_size());
    }
}

void
codegen_set_rounding_mode(int mode)
{
    /*The raw x87 rounding mode (0 nearest, 1 down, 2 up, 3 toward zero), as
      the LoongArch backend keeps it: wasm has one rounding mode, so the FPU
      handlers round explicitly from this*/
    cpu_state.new_fp_control = mode & 3;
}

/*Jumps inside the block. codegen_backend_ir_check() collects the distinct
  destinations of the IR's jump uops (all forward), the prologue opens one
  wasm block per destination, the farthest outermost, and the end of each
  is placed where codegen_set_jump_dest() is first called for it.*/
static int     wasm_nr_dests;
static int     wasm_dest_uop[UOP_NR_MAX + 1];   /*destination uop of each*/
static int     wasm_dest_level[UOP_NR_MAX + 1]; /*its block's level*/
static uint8_t wasm_dest_ended[UOP_NR_MAX + 1];
static int     wasm_dest_of_uop[UOP_NR_MAX + 1]; /*uop index -> dest index, -1 if none*/
static uint8_t wasm_dest_marker[UOP_NR_MAX + 1]; /*uop->p of a jump points in here*/

static codeblock_t *wasm_cur_block;
static double       wasm_t_start;
static uint8_t      wasm_module_buf[640 * 1024];

static void
wasm_left(codeblock_t *block, int reason)
{
    *(uint32_t *) &block->data[BLOCK_START] = 0;
    wasm_stats.left[reason]++;
}

int
codegen_backend_ir_check(ir_data_t *ir, codeblock_t *block)
{
    static uint8_t missing[UOP_MAX];
    int            nr_missing = 0;
    int            missing_knob = 0;
    int            last_missing = 0;

    if (wasm_stats.disabled) {
        wasm_left(block, WASM_LEFT_DISABLED);
        return 0;
    }

    memset(missing, 0, sizeof(missing));
    for (int c = 0; c < ir->wr_pos; c++) {
        uint32_t type = ir->uops[c].type;
        int      t    = type & UOP_MASK;

        if (t == UOP_INVALID)
            continue;
        if ((t >= UOP_MAX) || !uop_handlers[t] || wasm_stats.uop_disabled[t]) {
            if (t >= UOP_MAX)
                t = 0;
            if (!missing[t]) {
                missing[t] = 1;
                nr_missing++;
                last_missing = t;
            }
            if (uop_handlers[t])
                missing_knob = 1;
        }
    }
    if (nr_missing) {
        for (int t = 0; t < UOP_MAX; t++) {
            if (missing[t])
                wasm_stats.missing_blocks[t]++;
        }
        if (nr_missing == 1)
            wasm_stats.missing_only[last_missing]++;
        wasm_left(block, missing_knob ? WASM_LEFT_KNOB : WASM_LEFT_MISSING);
        return 0;
    }

    if ((wasm_stats.max_blocks >= 0) && (wasm_stats.compiled >= (uint64_t) wasm_stats.max_blocks)) {
        wasm_left(block, WASM_LEFT_CAP);
        return 0;
    }

    /*Jump destinations, in order*/
    memset(wasm_dest_of_uop, 0xff, sizeof(int) * (ir->wr_pos + 1));
    for (int c = 0; c < ir->wr_pos; c++) {
        uop_t *uop = &ir->uops[c];

        if (((uop->type & UOP_MASK) == UOP_INVALID) || !(uop->type & UOP_TYPE_JUMP))
            continue;
        if ((uop->jump_dest_uop <= c) || (uop->jump_dest_uop > ir->wr_pos)) {
            wasm_left(block, WASM_LEFT_BACKWARD);
            return 0;
        }
        wasm_dest_of_uop[uop->jump_dest_uop] = 0;
    }
    wasm_nr_dests = 0;
    for (int c = 0; c <= ir->wr_pos; c++) {
        if (wasm_dest_of_uop[c] == 0) {
            wasm_dest_of_uop[c]                = wasm_nr_dests;
            wasm_dest_uop[wasm_nr_dests]   = c;
            wasm_dest_ended[wasm_nr_dests] = 0;
            wasm_nr_dests++;
        }
    }

    wasm_cur_block = block;
    wasm_t_start   = wasm_now();
    return 1;
}

void
codegen_backend_prologue(codeblock_t *block)
{
    block_pos = BLOCK_START;
    wasm_body_begin();
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    wasm_link_site = 0;
#    endif

    /*The farthest destination outermost*/
    for (int d = wasm_nr_dests - 1; d >= 0; d--) {
        wasm_block();
        wasm_dest_level[d] = wasm_level();
    }

    if (block->flags & CODEBLOCK_HAS_FPU) {
        wasm_addr(&wasm_frame[IREG_TOP_diff_stack_offset]);
        wasm_load_abs(WASM_I32_LOAD, &cpu_state.TOP);
        wasm_i32_const(block->TOP);
        wasm_op(WASM_I32_SUB);
        wasm_store(WASM_I32_STORE, 0);
    }
}

void
codegen_set_jump_dest(UNUSED(codeblock_t *block), void *p)
{
    int d;

    if (((uint8_t *) p < wasm_dest_marker) || ((uint8_t *) p >= &wasm_dest_marker[wasm_nr_dests])) {
        wasm_body_fail();
        return;
    }
    d = (uint8_t *) p - wasm_dest_marker;
    if (wasm_dest_ended[d])
        return;
    if (wasm_level() != wasm_dest_level[d]) {
        wasm_body_fail();
        return;
    }
    wasm_end();
    wasm_dest_ended[d] = 1;
}

static int
wasm_dest_index(uop_t *uop)
{
    int d;

    if ((uop->jump_dest_uop < 0) || (uop->jump_dest_uop > UOP_NR_MAX))
        return -1;
    d = wasm_dest_of_uop[uop->jump_dest_uop];
    if ((d < 0) || (d >= wasm_nr_dests) || wasm_dest_ended[d])
        return -1;
    return d;
}

void
wasm_br_dest(uop_t *uop)
{
    int d = wasm_dest_index(uop);

    if (d < 0) {
        wasm_body_fail();
        return;
    }
    uop->p = &wasm_dest_marker[d];
    wasm_br_level(wasm_dest_level[d]);
}

void
wasm_br_if_dest(uop_t *uop)
{
    int d = wasm_dest_index(uop);

    if (d < 0) {
        wasm_body_fail();
        wasm_drop();
        return;
    }
    uop->p = &wasm_dest_marker[d];
    wasm_br_if_level(wasm_dest_level[d]);
}

/*For --audio-debug (wasm_main.c): time spent turning batches into modules, and blocks compiled*/
extern int wasm_audio_debug;
double     wasm_jit_flush_ms;
uint64_t   wasm_jit_flush_funcs;

static void wasm_batch_flush_(void);

/*Turn the pending list into one module*/
static void
wasm_batch_flush(void)
{
    if (wasm_audio_debug) {
        const double t0 = emscripten_get_now();
        wasm_jit_flush_funcs += wasm_pend_nr;
        wasm_batch_flush_();
        wasm_jit_flush_ms += emscripten_get_now() - t0;
    } else
        wasm_batch_flush_();
}

static void
wasm_batch_flush_(void)
{
    static uint8_t *bodies[WASM_BATCH_MAX];
    static uint32_t sizes[WASM_BATCH_MAX];
    static uint32_t slots[WASM_BATCH_MAX];
    static int      idx[WASM_BATCH_MAX];
    int             n     = 0;
    uint32_t        total = 4096;
    uint32_t        size  = 0;
    uint8_t        *buf;
    double          t;
    int             ok = 0;

    for (int c = 0; c < wasm_pend_nr; c++) {
        if (!wasm_pend[c].data)
            continue;
        bodies[n] = wasm_pend[c].body;
        sizes[n]  = wasm_pend[c].size;
        idx[n]    = c;
        total += wasm_pend[c].size + 16;
        n++;
    }
    t = wasm_now();
    if (n) {
        int nslots = 0;

        buf = malloc(total);
        if (buf)
            size = wasm_module_build_funcs(buf, total, __builtin_wasm_memory_size(0), 65536, bodies, sizes, n);
        for (; size && (nslots < n); nslots++) {
            slots[nslots] = wasm_slot_alloc();
            if (!slots[nslots])
                break;
        }
        if (size && (nslots == n))
            ok = codegen_wasm_js_instantiate_funcs(buf, size, slots, n);
        if (!ok) {
            while (nslots > 0) {
                nslots--;
                if (slots[nslots])
                    wasm_slot_release(slots[nslots]);
            }
        }
        for (int c = 0; c < n; c++) {
            uint8_t *data = wasm_pend[idx[c]].data;

            ((uint32_t *) data)[1] = 0;
            if (ok) {
                *(uint32_t *) data = slots[c];
                wasm_stats.compiled++;
            } else {
                *(uint32_t *) data = 0;
                wasm_stats.left[size ? WASM_LEFT_INSTANCE : WASM_LEFT_BUILD]++;
            }
        }
        if (ok) {
            wasm_stats.instantiated++;
            wasm_stats.module_bytes += size;
            wasm_stats.batches++;
            wasm_stats.batch_funcs += n;
        }
        free(buf);
    }
    wasm_stats.instantiate_ms += wasm_now() - t;
    for (int c = 0; c < wasm_pend_nr; c++) {
        free(wasm_pend[c].body);
        wasm_pend[c].body = NULL;
        wasm_pend[c].data = NULL;
    }
    wasm_pend_nr         = 0;
    codegen_wasm_pending = 0;
}

void
codegen_backend_wasm_tick(void)
{
    if (wasm_pend_nr && (++wasm_pend_age >= wasm_batch_age))
        wasm_batch_flush();
}

/*Put the finished body on the pending list. 0 if it is not kept.*/
static int
wasm_batch_add(codeblock_t *block)
{
    uint32_t size = wasm_func_build(wasm_module_buf, sizeof(wasm_module_buf));
    uint8_t *body;

    if (!size)
        return 0;
    body = malloc(size);
    if (!body)
        return 0;
    memcpy(body, wasm_module_buf, size);
    if (!wasm_pend_nr)
        wasm_pend_age = 0;
    wasm_pend[wasm_pend_nr].data = block->data;
    wasm_pend[wasm_pend_nr].body = body;
    wasm_pend[wasm_pend_nr].size = size;
    wasm_pend_nr++;
    ((uint32_t *) block->data)[1] = wasm_pend_nr;
    *(uint32_t *) &block->data[BLOCK_START] = 0;
    codegen_wasm_pending = 1;
    return 1;
}

void
codegen_backend_epilogue(codeblock_t *block)
{
    uint32_t size;
    uint32_t slot;
    double   t;

    /*The function's end returns, or links*/
    if (!wasm_body_failed())
        wasm_emit_link_exit(block);
    if (wasm_body_failed()) {
        wasm_left(block, WASM_LEFT_HANDLER);
        wasm_cur_block = NULL;
        return;
    }
    if (wasm_batch_max) {
        int added = wasm_batch_add(block);

        wasm_stats.emit_ms += wasm_now() - wasm_t_start;
        if (!added)
            wasm_left(block, WASM_LEFT_BUILD);
        else if (wasm_pend_nr >= wasm_batch_max)
            wasm_batch_flush();
        wasm_cur_block = NULL;
        return;
    }
    size = wasm_module_build(wasm_module_buf, sizeof(wasm_module_buf), __builtin_wasm_memory_size(0), 65536);
    t    = wasm_now();
    wasm_stats.emit_ms += t - wasm_t_start;
    if (!size) {
        wasm_left(block, WASM_LEFT_BUILD);
        wasm_cur_block = NULL;
        return;
    }

    slot = wasm_slot_alloc();
    if (!slot) {
        wasm_left(block, WASM_LEFT_SLOT);
        wasm_cur_block = NULL;
        return;
    }
    if (!codegen_wasm_js_instantiate(wasm_module_buf, size, slot)) {
        wasm_stats.instantiate_ms += wasm_now() - t;
        /*The slot holds nothing: back to the free list*/
        wasm_slot_release(slot);
        if (wasm_stats.left[WASM_LEFT_INSTANCE] < (uint64_t) wasm_stats.dump_max)
            codegen_wasm_js_dump(wasm_module_buf, size, (int) wasm_stats.left[WASM_LEFT_INSTANCE], block->pc, 1);
        wasm_left(block, WASM_LEFT_INSTANCE);
        wasm_cur_block = NULL;
        return;
    }
    wasm_stats.instantiate_ms += wasm_now() - t;
    wasm_stats.instantiated++;
    wasm_stats.module_bytes += size;

    if (wasm_stats.compiled < (uint64_t) wasm_stats.dump_max)
        codegen_wasm_js_dump(wasm_module_buf, size, (int) wasm_stats.compiled, block->pc, 0);
    if (wasm_stats.log >= 2)
        printf("wasm jit: block %" PRIu64 " pc %08x: %u bytes, slot %u\n", wasm_stats.compiled, block->pc, size, slot);

    *(uint32_t *) &block->data[BLOCK_START] = slot;
    wasm_stats.compiled++;
    wasm_cur_block = NULL;
}

void
wasm_uop_unsupported(uop_t *uop)
{
    int t = uop->type & UOP_MASK;

    if (!wasm_body_failed() && (t < UOP_MAX)) {
        wasm_stats.handler_failed[t]++;
        if (wasm_stats.log)
            printf("wasm jit: %s unsupported: dest %03x src %03x %03x %03x\n",
                   codegen_wasm_uop_names[t] ? codegen_wasm_uop_names[t] : "?",
                   uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real, uop->src_reg_c_real);
    }
    wasm_body_fail();
}

/*Integer operands*/
void
wasm_int_get(int real, int mode)
{
    int l = wasm_reg_local(real);

    switch (IREG_GET_SIZE(real)) {
        case IREG_SIZE_L:
            wasm_local_get(l);
            break;

        case IREG_SIZE_W:
            wasm_local_get(l);
            switch (mode) {
                case WASM_EXT_ZX:
                    wasm_i32_const(0xffff);
                    wasm_op(WASM_I32_AND);
                    break;
                case WASM_EXT_SX:
                    wasm_op(WASM_I32_EXTEND16_S);
                    break;
                case WASM_EXT_TOP:
                    wasm_i32_const(16);
                    wasm_op(WASM_I32_SHL);
                    break;
                case WASM_EXT_REPL:
                    wasm_i32_const(16);
                    wasm_op(WASM_I32_SHL);
                    wasm_local_get(l);
                    wasm_i32_const(0xffff);
                    wasm_op(WASM_I32_AND);
                    wasm_op(WASM_I32_OR);
                    break;
            }
            break;

        case IREG_SIZE_B:
            wasm_local_get(l);
            switch (mode) {
                case WASM_EXT_ZX:
                    wasm_i32_const(0xff);
                    wasm_op(WASM_I32_AND);
                    break;
                case WASM_EXT_SX:
                    wasm_op(WASM_I32_EXTEND8_S);
                    break;
                case WASM_EXT_TOP:
                    wasm_i32_const(24);
                    wasm_op(WASM_I32_SHL);
                    break;
                case WASM_EXT_REPL:
                    wasm_i32_const(0xff);
                    wasm_op(WASM_I32_AND);
                    wasm_i32_const(0x01010101);
                    wasm_op(WASM_I32_MUL);
                    break;
            }
            break;

        case IREG_SIZE_BH:
            wasm_local_get(l);
            switch (mode) {
                case WASM_EXT_ZX:
                    wasm_i32_const(8);
                    wasm_op(WASM_I32_SHR_U);
                    wasm_i32_const(0xff);
                    wasm_op(WASM_I32_AND);
                    break;
                case WASM_EXT_SX:
                    wasm_i32_const(16);
                    wasm_op(WASM_I32_SHL);
                    wasm_i32_const(24);
                    wasm_op(WASM_I32_SHR_S);
                    break;
                case WASM_EXT_TOP:
                    wasm_i32_const(16);
                    wasm_op(WASM_I32_SHL);
                    wasm_i32_const(0xff000000);
                    wasm_op(WASM_I32_AND);
                    break;
                case WASM_EXT_REPL:
                    wasm_i32_const(8);
                    wasm_op(WASM_I32_SHR_U);
                    wasm_i32_const(0xff);
                    wasm_op(WASM_I32_AND);
                    wasm_i32_const(0x01010101);
                    wasm_op(WASM_I32_MUL);
                    break;
            }
            break;

        default:
            /*D/Q: not an integer operand*/
            wasm_i32_const(0);
            wasm_body_fail();
            break;
    }
}

void
wasm_int_set(int real)
{
    int l = wasm_reg_local(real);

    switch (IREG_GET_SIZE(real)) {
        case IREG_SIZE_L:
            wasm_local_set(l);
            break;
        case IREG_SIZE_W:
            wasm_i32_const(0xffff);
            wasm_op(WASM_I32_AND);
            wasm_local_get(l);
            wasm_i32_const(0xffff0000);
            wasm_op(WASM_I32_AND);
            wasm_op(WASM_I32_OR);
            wasm_local_set(l);
            break;
        case IREG_SIZE_B:
            wasm_i32_const(0xff);
            wasm_op(WASM_I32_AND);
            wasm_local_get(l);
            wasm_i32_const(0xffffff00);
            wasm_op(WASM_I32_AND);
            wasm_op(WASM_I32_OR);
            wasm_local_set(l);
            break;
        case IREG_SIZE_BH:
            wasm_i32_const(0xff);
            wasm_op(WASM_I32_AND);
            wasm_i32_const(8);
            wasm_op(WASM_I32_SHL);
            wasm_local_get(l);
            wasm_i32_const(0xffff00ff);
            wasm_op(WASM_I32_AND);
            wasm_op(WASM_I32_OR);
            wasm_local_set(l);
            break;
        default:
            wasm_drop();
            wasm_body_fail();
            break;
    }
}

/*Leave the block at an exit that can link: everything is written back and
  cpu_state.pc set, as at the block's end. Each exit has a slot of its own,
  shared from the first again past CODEGEN_LINK_SLOTS. Returns 0 if it
  emitted the link, -1 if linking is off (nothing emitted).*/
int
wasm_emit_link_exit(UNUSED(codeblock_t *block))
{
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    codegen_link_slot_t *slot;

    /*No link with the debug registers: the loop checks them per block*/
    if (!wasm_link_ok || !codegen_block_link || cpu_debug_regs_486)
        return -1;
    slot = &codegen_link_slots[get_block_nr(block)][wasm_link_site++ % CODEGEN_LINK_SLOTS];
    wasm_i32_const((uint32_t) (uintptr_t) slot);
    if (wasm_call_c((void *) codegen_wasm_link, 1, 1))
        return 0; /*the body failed*/
    wasm_local_tee(WASM_LOCAL_T0);
    wasm_if();
    wasm_local_get(WASM_LOCAL_T0);
    wasm_return_call_indirect_void();
    wasm_end();
    wasm_return();
    return 0;
#    else
    return -1;
#    endif
}

/*Exits*/
int
wasm_is_route(void *p)
{
    return (p == codegen_exit_rout) || (p == codegen_gpf_rout) || (p == codegen_ss_rout);
}

int
wasm_emit_route(void *p)
{
    if (p == codegen_exit_rout) {
        wasm_return();
        return 0;
    }
    if (p == codegen_gpf_rout) {
        wasm_i32_const(0);
        wasm_i32_const(0);
        wasm_call_c((void *) x86gpf, 2, 0);
        wasm_return();
        return 0;
    }
    if (p == codegen_ss_rout) {
        wasm_i32_const(0);
        wasm_i32_const(0);
        wasm_call_c((void *) x86ss, 2, 0);
        wasm_return();
        return 0;
    }
    wasm_body_fail();
    return -1;
}

/*CODEGEN_BACKEND_HAS_LAZY_WRITEBACK: a lazy uop (an access, or a check
  whose only way out is a fault route) leaves the dirty registers and the
  held immediates in place; its exit makes their stores first
  (codegen_lazy_site, NULL for any other uop). The exit arms below are the
  only exits of those uops.*/
static void
wasm_lazy_stores(void)
{
#    ifdef CODEGEN_BACKEND_HAS_LAZY_WRITEBACK
    if (codegen_lazy_site && codegen_lazy_site->nr)
        codegen_reg_lazy_stores(wasm_cur_block, codegen_lazy_site);
#    endif
}

void
wasm_exit_if(void *p)
{
    wasm_if();
    wasm_lazy_stores();
    wasm_emit_route(p);
    wasm_end();
}

void
wasm_exit_if_nonzero(void)
{
    wasm_if();
    wasm_lazy_stores();
    wasm_return();
    wasm_end();
}

void
wasm_exit_if_abrt(void)
{
    wasm_load_abs(WASM_I32_LOAD8_U, &cpu_state.abrt);
    wasm_exit_if_nonzero();
}

/*Register allocator loads and stores (codegen_reg.c). host_reg is the
  host register number: a local of the integer set, or of the FP set for
  the _64/_double forms.*/
static void
wasm_direct_read(int local, uint8_t op, const void *p)
{
    wasm_load_abs(op, p);
    wasm_local_set(local);
}

static void
wasm_direct_write(const void *p, uint8_t op, int local)
{
    wasm_addr(p);
    wasm_local_get(local);
    wasm_store(op, 0);
}

/*Address of base[(TOP difference + reg_idx) & 7], elements of size bytes*/
static void
wasm_st_addr(void *base, int reg_idx, int size)
{
    wasm_load_abs(WASM_I32_LOAD, &wasm_frame[IREG_TOP_diff_stack_offset]);
    wasm_i32_const(reg_idx);
    wasm_op(WASM_I32_ADD);
    wasm_i32_const(7);
    wasm_op(WASM_I32_AND);
    if (size > 1) {
        wasm_i32_const(size == 8 ? 3 : 2);
        wasm_op(WASM_I32_SHL);
    }
    wasm_i32_const((uint32_t) (uintptr_t) base);
    wasm_op(WASM_I32_ADD);
}

void
codegen_direct_read_8(UNUSED(codeblock_t *block), int host_reg, void *p)
{
    wasm_direct_read(WASM_LOCAL_INT_BASE + host_reg, WASM_I32_LOAD8_U, p);
}
void
codegen_direct_read_16(UNUSED(codeblock_t *block), int host_reg, void *p)
{
    wasm_direct_read(WASM_LOCAL_INT_BASE + host_reg, WASM_I32_LOAD16_U, p);
}
void
codegen_direct_read_32(UNUSED(codeblock_t *block), int host_reg, void *p)
{
    wasm_direct_read(WASM_LOCAL_INT_BASE + host_reg, WASM_I32_LOAD, p);
}
void
codegen_direct_read_64(UNUSED(codeblock_t *block), int host_reg, void *p)
{
    wasm_direct_read(WASM_LOCAL_FP_BASE + host_reg, WASM_F64_LOAD, p);
}
void
codegen_direct_read_pointer(UNUSED(codeblock_t *block), int host_reg, void *p)
{
    wasm_direct_read(WASM_LOCAL_INT_BASE + host_reg, WASM_I32_LOAD, p);
}
void
codegen_direct_read_double(UNUSED(codeblock_t *block), int host_reg, void *p)
{
    wasm_direct_read(WASM_LOCAL_FP_BASE + host_reg, WASM_F64_LOAD, p);
}
void
codegen_direct_read_st_8(UNUSED(codeblock_t *block), int host_reg, void *base, int reg_idx)
{
    wasm_st_addr(base, reg_idx, 1);
    wasm_load(WASM_I32_LOAD8_U, 0);
    wasm_local_set(WASM_LOCAL_INT_BASE + host_reg);
}
void
codegen_direct_read_st_64(UNUSED(codeblock_t *block), int host_reg, void *base, int reg_idx)
{
    wasm_st_addr(base, reg_idx, 8);
    wasm_load(WASM_F64_LOAD, 0);
    wasm_local_set(WASM_LOCAL_FP_BASE + host_reg);
}
void
codegen_direct_read_st_double(UNUSED(codeblock_t *block), int host_reg, void *base, int reg_idx)
{
    wasm_st_addr(base, reg_idx, 8);
    wasm_load(WASM_F64_LOAD, 0);
    wasm_local_set(WASM_LOCAL_FP_BASE + host_reg);
}

void
codegen_direct_write_8(UNUSED(codeblock_t *block), void *p, int host_reg)
{
    wasm_direct_write(p, WASM_I32_STORE8, WASM_LOCAL_INT_BASE + host_reg);
}
void
codegen_direct_write_16(UNUSED(codeblock_t *block), void *p, int host_reg)
{
    wasm_direct_write(p, WASM_I32_STORE16, WASM_LOCAL_INT_BASE + host_reg);
}
void
codegen_direct_write_32(UNUSED(codeblock_t *block), void *p, int host_reg)
{
    wasm_direct_write(p, WASM_I32_STORE, WASM_LOCAL_INT_BASE + host_reg);
}
void
codegen_direct_write_64(UNUSED(codeblock_t *block), void *p, int host_reg)
{
    wasm_direct_write(p, WASM_F64_STORE, WASM_LOCAL_FP_BASE + host_reg);
}
void
codegen_direct_write_pointer(UNUSED(codeblock_t *block), void *p, int host_reg)
{
    wasm_direct_write(p, WASM_I32_STORE, WASM_LOCAL_INT_BASE + host_reg);
}
void
codegen_direct_write_ptr(UNUSED(codeblock_t *block), void *p, int host_reg)
{
    wasm_direct_write(p, WASM_I32_STORE, WASM_LOCAL_INT_BASE + host_reg);
}
void
codegen_direct_write_double(UNUSED(codeblock_t *block), void *p, int host_reg)
{
    wasm_direct_write(p, WASM_F64_STORE, WASM_LOCAL_FP_BASE + host_reg);
}
void
codegen_direct_write_st_8(UNUSED(codeblock_t *block), void *base, int reg_idx, int host_reg)
{
    wasm_st_addr(base, reg_idx, 1);
    wasm_local_get(WASM_LOCAL_INT_BASE + host_reg);
    wasm_store(WASM_I32_STORE8, 0);
}
void
codegen_direct_write_st_64(UNUSED(codeblock_t *block), void *base, int reg_idx, int host_reg)
{
    wasm_st_addr(base, reg_idx, 8);
    wasm_local_get(WASM_LOCAL_FP_BASE + host_reg);
    wasm_store(WASM_F64_STORE, 0);
}
void
codegen_direct_write_st_double(UNUSED(codeblock_t *block), void *base, int reg_idx, int host_reg)
{
    wasm_st_addr(base, reg_idx, 8);
    wasm_local_get(WASM_LOCAL_FP_BASE + host_reg);
    wasm_store(WASM_F64_STORE, 0);
}

void
codegen_direct_read_16_stack(UNUSED(codeblock_t *block), int host_reg, int stack_offset)
{
    wasm_direct_read(WASM_LOCAL_INT_BASE + host_reg, WASM_I32_LOAD16_U, &wasm_frame[stack_offset]);
}
void
codegen_direct_read_32_stack(UNUSED(codeblock_t *block), int host_reg, int stack_offset)
{
    wasm_direct_read(WASM_LOCAL_INT_BASE + host_reg, WASM_I32_LOAD, &wasm_frame[stack_offset]);
}
void
codegen_direct_read_64_stack(UNUSED(codeblock_t *block), int host_reg, int stack_offset)
{
    wasm_direct_read(WASM_LOCAL_FP_BASE + host_reg, WASM_F64_LOAD, &wasm_frame[stack_offset]);
}
void
codegen_direct_read_pointer_stack(UNUSED(codeblock_t *block), int host_reg, int stack_offset)
{
    wasm_direct_read(WASM_LOCAL_INT_BASE + host_reg, WASM_I32_LOAD, &wasm_frame[stack_offset]);
}
void
codegen_direct_read_double_stack(UNUSED(codeblock_t *block), int host_reg, int stack_offset)
{
    wasm_direct_read(WASM_LOCAL_FP_BASE + host_reg, WASM_F64_LOAD, &wasm_frame[stack_offset]);
}

void
codegen_direct_write_32_stack(UNUSED(codeblock_t *block), int stack_offset, int host_reg)
{
    wasm_direct_write(&wasm_frame[stack_offset], WASM_I32_STORE, WASM_LOCAL_INT_BASE + host_reg);
}
void
codegen_direct_write_64_stack(UNUSED(codeblock_t *block), int stack_offset, int host_reg)
{
    wasm_direct_write(&wasm_frame[stack_offset], WASM_F64_STORE, WASM_LOCAL_FP_BASE + host_reg);
}
void
codegen_direct_write_pointer_stack(UNUSED(codeblock_t *block), int stack_offset, int host_reg)
{
    wasm_direct_write(&wasm_frame[stack_offset], WASM_I32_STORE, WASM_LOCAL_INT_BASE + host_reg);
}
void
codegen_direct_write_double_stack(UNUSED(codeblock_t *block), int stack_offset, int host_reg)
{
    wasm_direct_write(&wasm_frame[stack_offset], WASM_F64_STORE, WASM_LOCAL_FP_BASE + host_reg);
}

void
codegen_direct_write_8_imm(UNUSED(codeblock_t *block), void *p, uint8_t imm_data)
{
    wasm_addr(p);
    wasm_i32_const(imm_data);
    wasm_store(WASM_I32_STORE8, 0);
}
void
codegen_direct_write_16_imm(UNUSED(codeblock_t *block), void *p, uint16_t imm_data)
{
    wasm_addr(p);
    wasm_i32_const(imm_data);
    wasm_store(WASM_I32_STORE16, 0);
}
void
codegen_direct_write_32_imm(UNUSED(codeblock_t *block), void *p, uint32_t imm_data)
{
    wasm_addr(p);
    wasm_i32_const(imm_data);
    wasm_store(WASM_I32_STORE, 0);
}
void
codegen_direct_write_32_imm_stack(UNUSED(codeblock_t *block), int stack_offset, uint32_t imm_data)
{
    wasm_addr(&wasm_frame[stack_offset]);
    wasm_i32_const(imm_data);
    wasm_store(WASM_I32_STORE, 0);
}

/*Statistics, printed at the end of bench mode*/
void
codegen_backend_wasm_second_stats(void)
{
    static uint64_t compiled, bytes, freed;
    static double   emit_ms, inst_ms;
    static uint64_t link_hit, link_miss;
    static double   cpu_last;
    uint64_t        hit = 0, miss = 0;
    double          cpu = codegen_wasm_js_cpu_ms();

    if (!wasm_stats.second)
        return;
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    {
        const codegen_wasm_link_stats_t *l = &codegen_wasm_link_stats;

        hit  = l->hit;
        miss = l->miss_key + l->miss_gen + l->miss_event + l->miss_time + l->miss_block;
    }
#    endif
    printf("jit s: cpu %6.0f ms | compiled %5" PRIu64 " (%6.0f KB) emit %5.0f ms inst %5.0f ms | marks %5u compiles %5u interp %7u flushes %5u freed %5" PRIu64 " ins m %7u c %7u"
           " | link hit %9" PRIu64 " miss %8" PRIu64 " | live %d\n",
           cpu - cpu_last, wasm_stats.compiled - compiled, (wasm_stats.module_bytes - bytes) / 1024.0, wasm_stats.emit_ms - emit_ms,
           wasm_stats.instantiate_ms - inst_ms, codegen_wasm_sec.marks, codegen_wasm_sec.compiles, codegen_wasm_sec.interp,
           codegen_wasm_sec.flushes, wasm_stats.freed - freed, codegen_wasm_sec.mark_ins, codegen_wasm_sec.compile_ins, hit - link_hit, miss - link_miss, wasm_stats.slots_live);
    compiled = wasm_stats.compiled;
    bytes    = wasm_stats.module_bytes;
    freed    = wasm_stats.freed;
    emit_ms  = wasm_stats.emit_ms;
    inst_ms  = wasm_stats.instantiate_ms;
    link_hit = hit;
    link_miss = miss;
    cpu_last  = cpu;
    memset(&codegen_wasm_sec, 0, sizeof(codegen_wasm_sec));
}

static int
wasm_cmp_desc(const void *a, const void *b)
{
    uint64_t x = wasm_stats.missing_blocks[*(const int *) a];
    uint64_t y = wasm_stats.missing_blocks[*(const int *) b];

    return (x < y) ? 1 : ((x > y) ? -1 : 0);
}

void
codegen_backend_wasm_print_stats(void)
{
    uint64_t left = 0;
    uint64_t runs;

#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    /*codegen_wasm_link() counts its hits only there; print them as runs once*/
    codegen_wasm_runs.compiled += codegen_wasm_link_stats.hit;
#    endif
    runs = codegen_wasm_runs.compiled + codegen_wasm_runs.interpreted;
    int      order[UOP_MAX];
    int      nr = 0;

    for (int c = 0; c < WASM_LEFT_NR; c++)
        left += wasm_stats.left[c];

    printf("wasm jit: blocks compiled %" PRIu64 ", left to the interpreter %" PRIu64 "%s\n",
           wasm_stats.compiled, left, wasm_stats.disabled ? " (jit disabled)" : "");
    for (int c = 0; c < WASM_LEFT_NR; c++) {
        if (wasm_stats.left[c])
            printf("wasm jit:   %-20s %" PRIu64 "\n", wasm_left_names[c], wasm_stats.left[c]);
    }
    printf("wasm jit: block runs compiled %" PRIu64 " (%.1f%%), interpreted %" PRIu64 "\n",
           codegen_wasm_runs.compiled, runs ? (100.0 * codegen_wasm_runs.compiled / runs) : 0.0,
           codegen_wasm_runs.interpreted);
    printf("wasm jit: modules instantiated %" PRIu64 " (avg %.0f bytes), table slots live %d (peak %d), table size %d\n",
           wasm_stats.instantiated, wasm_stats.instantiated ? ((double) wasm_stats.module_bytes / wasm_stats.instantiated) : 0.0,
           wasm_stats.slots_live, wasm_stats.slots_peak, codegen_wasm_js_table_size());
    if (wasm_stats.batches)
        printf("wasm jit: batches %" PRIu64 " (avg %.1f blocks), pending blocks dropped %" PRIu64 "\n",
               wasm_stats.batches, (double) wasm_stats.batch_funcs / wasm_stats.batches, wasm_stats.batch_dropped);
    if (!wasm_stats.timing)
        printf("wasm jit: compile time not measured (WASM_JIT_TIMING=1)\n");
    else
        printf("wasm jit: compile time %.0f ms: emit %.0f ms, compile+instantiate %.0f ms (%.0f us per module)\n",
           wasm_stats.emit_ms + wasm_stats.instantiate_ms, wasm_stats.emit_ms, wasm_stats.instantiate_ms,
           wasm_stats.instantiated ? (1000.0 * wasm_stats.instantiate_ms / wasm_stats.instantiated) : 0.0);

    for (int t = 0; t < UOP_MAX; t++) {
        if (wasm_stats.missing_blocks[t])
            order[nr++] = t;
    }
    qsort(order, nr, sizeof(int), wasm_cmp_desc);
    if (nr)
        printf("wasm jit: missing uops (blocks containing it / blocks where it is the only one missing):\n");
    for (int c = 0; c < nr; c++) {
        int t = order[c];

        printf("wasm jit:   %02x %-24s %8" PRIu64 " %8" PRIu64 "\n", t,
               codegen_wasm_uop_names[t] ? codegen_wasm_uop_names[t] : "?",
               wasm_stats.missing_blocks[t], wasm_stats.missing_only[t]);
    }
    nr = 0;
    for (int t = 0; t < UOP_MAX; t++) {
        if (wasm_stats.handler_failed[t])
            nr++;
    }
    if (nr)
        printf("wasm jit: handlers that gave up (blocks):\n");
    for (int t = 0; t < UOP_MAX; t++) {
        if (wasm_stats.handler_failed[t])
            printf("wasm jit:   %02x %-24s %8" PRIu64 "\n", t,
                   codegen_wasm_uop_names[t] ? codegen_wasm_uop_names[t] : "?", wasm_stats.handler_failed[t]);
    }
#    ifdef CODEGEN_BACKEND_HAS_BLOCK_LINK
    {
        const codegen_wasm_link_stats_t *l = &codegen_wasm_link_stats;
        uint64_t miss = l->miss_key + l->miss_gen + l->miss_event + l->miss_time + l->miss_block;

        printf("wasm jit: links %s: hit %" PRIu64 " (%.1f%% of compiled runs), miss %" PRIu64
               " (key %" PRIu64 ", changed %" PRIu64 ", event %" PRIu64 ", time %" PRIu64 ", block %" PRIu64 ")\n",
               wasm_link_ok ? "on" : "off", l->hit, codegen_wasm_runs.compiled ? (100.0 * l->hit / codegen_wasm_runs.compiled) : 0.0,
               miss, l->miss_key, l->miss_gen, l->miss_event, l->miss_time, l->miss_block);
    }
#    endif
    fflush(stdout);
}

const char *const codegen_wasm_uop_names[UOP_MAX] = {
    [0x00] = "LOAD_FUNC_ARG_0",
    [0x01] = "LOAD_FUNC_ARG_1",
    [0x02] = "LOAD_FUNC_ARG_2",
    [0x03] = "LOAD_FUNC_ARG_3",
    [0x08] = "LOAD_FUNC_ARG_0_IMM",
    [0x09] = "LOAD_FUNC_ARG_1_IMM",
    [0x0a] = "LOAD_FUNC_ARG_2_IMM",
    [0x0b] = "LOAD_FUNC_ARG_3_IMM",
    [0x10] = "CALL_FUNC",
    [0x11] = "CALL_INSTRUCTION_FUNC",
    [0x12] = "STORE_P_IMM",
    [0x13] = "STORE_P_IMM_8",
    [0x14] = "LOAD_SEG",
    [0x15] = "JMP",
    [0x16] = "CALL_FUNC_RESULT",
    [0x17] = "JMP_DEST",
    [0x18] = "NOP_BARRIER",
    [0x19] = "STORE_P_IMM_16",
    [0x1a] = "CALL_FUNC_RESULT_ORDERED",
    [0x1f] = "LOG_INSTR",
    [0x20] = "MOV_PTR",
    [0x21] = "MOV_IMM",
    [0x22] = "MOV",
    [0x23] = "MOVZX",
    [0x24] = "MOVSX",
    [0x25] = "MOV_DOUBLE_INT",
    [0x26] = "MOV_INT_DOUBLE",
    [0x27] = "MOV_INT_DOUBLE_64",
    [0x28] = "MOV_REG_PTR",
    [0x29] = "MOVZX_REG_PTR_8",
    [0x2a] = "MOVZX_REG_PTR_16",
    [0x30] = "ADD",
    [0x31] = "ADD_IMM",
    [0x32] = "AND",
    [0x33] = "AND_IMM",
    [0x34] = "ADD_LSHIFT",
    [0x35] = "OR",
    [0x36] = "OR_IMM",
    [0x37] = "SUB",
    [0x38] = "SUB_IMM",
    [0x39] = "XOR",
    [0x3a] = "XOR_IMM",
    [0x3b] = "ANDN",
    [0x3c] = "SMI_EXIT_IMM",
    [0x3d] = "SMI_EXIT",
    [0x3e] = "CALL_REP_STRING",
    [0x3f] = "CALL_FUNC_ORDERED",
    [0x40] = "MEM_LOAD_ABS",
    [0x41] = "MEM_LOAD_REG",
    [0x42] = "MEM_STORE_ABS",
    [0x43] = "MEM_STORE_REG",
    [0x44] = "MEM_STORE_IMM_8",
    [0x45] = "MEM_STORE_IMM_16",
    [0x46] = "MEM_STORE_IMM_32",
    [0x47] = "MEM_LOAD_SINGLE",
    [0x48] = "CMP_IMM_JZ",
    [0x49] = "MEM_LOAD_DOUBLE",
    [0x4a] = "MEM_STORE_SINGLE",
    [0x4b] = "MEM_STORE_DOUBLE",
    [0x4c] = "CMP_JB",
    [0x4d] = "CMP_JNBE",
    [0x4e] = "MEM_LOAD_REG_EA",
    [0x50] = "SAR",
    [0x51] = "SAR_IMM",
    [0x52] = "SHL",
    [0x53] = "SHL_IMM",
    [0x54] = "SHR",
    [0x55] = "SHR_IMM",
    [0x56] = "ROL",
    [0x57] = "ROL_IMM",
    [0x58] = "ROR",
    [0x59] = "ROR_IMM",
    [0x60] = "CMP_IMM_JZ_DEST",
    [0x61] = "CMP_IMM_JNZ_DEST",
    [0x62] = "CMP_JB_DEST",
    [0x63] = "CMP_JNB_DEST",
    [0x64] = "CMP_JO_DEST",
    [0x65] = "CMP_JNO_DEST",
    [0x66] = "CMP_JZ_DEST",
    [0x67] = "CMP_JNZ_DEST",
    [0x68] = "CMP_JL_DEST",
    [0x69] = "CMP_JNL_DEST",
    [0x6a] = "CMP_JBE_DEST",
    [0x6b] = "CMP_JNBE_DEST",
    [0x6c] = "CMP_JLE_DEST",
    [0x6d] = "CMP_JNLE_DEST",
    [0x6e] = "CMP_IMM_JZ_DEST_COLD",
    [0x6f] = "FCMP_JWITHIN_DEST_COLD",
    [0x70] = "TEST_JNS_DEST",
    [0x71] = "TEST_JS_DEST",
    [0x72] = "CMP_SET",
    [0x73] = "TEST_SET",
    [0x74] = "BSWAP",
    [0x75] = "IMUL",
    [0x76] = "IMUL_OV",
    [0x77] = "MUL_HI",
    [0x78] = "IMUL_HI",
    [0x79] = "BSF",
    [0x7a] = "BSR",
    [0x7b] = "TEST_IMM_JZ_DEST_COLD",
    [0x80] = "FP_ENTER",
    [0x81] = "FADD",
    [0x82] = "FSUB",
    [0x83] = "FMUL",
    [0x84] = "FDIV",
    [0x85] = "FCOM",
    [0x86] = "FABS",
    [0x87] = "FCHS",
    [0x88] = "FTST",
    [0x89] = "FSQRT",
    [0x8a] = "FROUND_S",
    [0x8b] = "FP_ENTER_ORDERED",
    [0x90] = "MMX_ENTER",
    [0x91] = "PADDB",
    [0x92] = "PADDW",
    [0x93] = "PADDD",
    [0x94] = "PADDSB",
    [0x95] = "PADDSW",
    [0x96] = "PADDUSB",
    [0x97] = "PADDUSW",
    [0x98] = "PSUBB",
    [0x99] = "PSUBW",
    [0x9a] = "PSUBD",
    [0x9b] = "PSUBSB",
    [0x9c] = "PSUBSW",
    [0x9d] = "PSUBUSB",
    [0x9e] = "PSUBUSW",
    [0x9f] = "PSLLW_IMM",
    [0xa0] = "PSLLD_IMM",
    [0xa1] = "PSLLQ_IMM",
    [0xa2] = "PSRAW_IMM",
    [0xa3] = "PSRAD_IMM",
    [0xa5] = "PSRLW_IMM",
    [0xa6] = "PSRLD_IMM",
    [0xa7] = "PSRLQ_IMM",
    [0xa8] = "PCMPEQB",
    [0xa9] = "PCMPEQW",
    [0xaa] = "PCMPEQD",
    [0xab] = "PCMPGTB",
    [0xac] = "PCMPGTW",
    [0xad] = "PCMPGTD",
    [0xae] = "PUNPCKLBW",
    [0xaf] = "PUNPCKLWD",
    [0xb0] = "PUNPCKLDQ",
    [0xb1] = "PUNPCKHBW",
    [0xb2] = "PUNPCKHWD",
    [0xb3] = "PUNPCKHDQ",
    [0xb4] = "PACKSSWB",
    [0xb5] = "PACKSSDW",
    [0xb6] = "PACKUSWB",
    [0xb7] = "PMULLW",
    [0xb8] = "PMULHW",
    [0xb9] = "PMADDWD",
    [0xba] = "PFADD",
    [0xbb] = "PFSUB",
    [0xbc] = "PFMUL",
    [0xbd] = "PFMAX",
    [0xbe] = "PFMIN",
    [0xbf] = "PFCMPEQ",
    [0xc0] = "PFCMPGE",
    [0xc1] = "PFCMPGT",
    [0xc2] = "PF2ID",
    [0xc3] = "PI2FD",
    [0xc4] = "PFRCP",
    [0xc5] = "PFRSQRT",
    [0xc6] = "PFACC",
    [0xc7] = "PMULHRW",
    [0xc8] = "PAVGUSB",
    [0xc9] = "PF2IW",
    [0xca] = "PI2FW",
    [0xcb] = "PFNACC",
    [0xcc] = "PFPNACC",
    [0xcd] = "PSWAPD",
    [0xce] = "FCMP_JWITHIN_DEST",
    [0xcf] = "CMP_JNWITHIN",
    [0xd0] = "FP_CONTROL_SET",
    [0xd1] = "FDIV_JSLOW_DEST",
    [0xd2] = "FDIV_FLAGS_JSLOW_DEST",
    [0xd3] = "FCOM_SIGNED_ZERO",
    [0xd4] = "FCOM_CHKCOP",
    [0xd5] = "CMN_IMM_JC",
    [0xd6] = "CMP_JNWITHIN_TOP",
};

#endif
