#if defined __wasm32__

#    include <stdint.h>
#    include <string.h>
#    include <86box/86box.h>
#    include "cpu.h"
#    include <86box/mem.h>

#    include "codegen.h"
#    include "codegen_backend.h"
#    include "codegen_backend_wasm_defs.h"
#    include "codegen_backend_wasm_ops.h"

/*Function body of the block being compiled. A block is at most a few
  thousand uops; past the end the body fails and the block is interpreted.*/
#    define WASM_BODY_MAX (512 * 1024)
static uint8_t  wasm_body[WASM_BODY_MAX];
static uint32_t wasm_body_pos;
static int      wasm_body_level;
static int      wasm_body_bad;

/*Types, one numbering for every module (each carries all of them), so a
  function body can be moved into another module unchanged (batches,
  codegen_backend_wasm.c); 0 is () -> ()*/
#    define WASM_TYPES_MAX 128
static wasm_sig_t wasm_types[WASM_TYPES_MAX];
static int        wasm_nr_types = 1;

void
wasm_body_fail(void)
{
    wasm_body_bad = 1;
}

void
wasm_body_begin(void)
{
    wasm_body_pos   = 0;
    wasm_body_level = 0;
    wasm_body_bad   = 0;
}

int
wasm_body_failed(void)
{
    return wasm_body_bad;
}

uint32_t
wasm_body_size(void)
{
    return wasm_body_pos;
}

void
wasm_emit_byte(uint8_t v)
{
    if (wasm_body_pos >= WASM_BODY_MAX) {
        wasm_body_bad = 1;
        wasm_body_pos = 0;
    }
    wasm_body[wasm_body_pos++] = v;
}

void
wasm_emit_uleb(uint32_t v)
{
    do {
        uint8_t b = v & 0x7f;

        v >>= 7;
        if (v)
            b |= 0x80;
        wasm_emit_byte(b);
    } while (v);
}

void
wasm_emit_sleb32(int32_t v)
{
    int more = 1;

    while (more) {
        uint8_t b = v & 0x7f;

        v >>= 7; /*arithmetic*/
        if (((v == 0) && !(b & 0x40)) || ((v == -1) && (b & 0x40)))
            more = 0;
        else
            b |= 0x80;
        wasm_emit_byte(b);
    }
}

void
wasm_emit_sleb64(int64_t v)
{
    int more = 1;

    while (more) {
        uint8_t b = v & 0x7f;

        v >>= 7;
        if (((v == 0) && !(b & 0x40)) || ((v == -1) && (b & 0x40)))
            more = 0;
        else
            b |= 0x80;
        wasm_emit_byte(b);
    }
}

uint32_t
wasm_emit_uleb5(uint32_t v)
{
    uint32_t pos = wasm_body_pos;

    for (int i = 0; i < 4; i++)
        wasm_emit_byte(((v >> (i * 7)) & 0x7f) | 0x80);
    wasm_emit_byte((v >> 28) & 0x0f);
    return pos;
}

void
wasm_patch_uleb5(uint32_t pos, uint32_t v)
{
    if ((pos + 5) > wasm_body_pos)
        return;
    for (int i = 0; i < 4; i++)
        wasm_body[pos + i] = ((v >> (i * 7)) & 0x7f) | 0x80;
    wasm_body[pos + 4] = (v >> 28) & 0x0f;
}

void
wasm_op(uint8_t op)
{
    wasm_emit_byte(op);
}

void
wasm_i32_const(uint32_t v)
{
    wasm_emit_byte(WASM_I32_CONST);
    wasm_emit_sleb32((int32_t) v);
}

void
wasm_i64_const(uint64_t v)
{
    wasm_emit_byte(WASM_I64_CONST);
    wasm_emit_sleb64((int64_t) v);
}

void
wasm_f64_const(double v)
{
    uint8_t b[8];

    memcpy(b, &v, 8);
    wasm_emit_byte(WASM_F64_CONST);
    for (int i = 0; i < 8; i++)
        wasm_emit_byte(b[i]);
}

void
wasm_local_get(int idx)
{
    wasm_emit_byte(WASM_LOCAL_GET);
    wasm_emit_uleb(idx);
}

void
wasm_local_set(int idx)
{
    wasm_emit_byte(WASM_LOCAL_SET);
    wasm_emit_uleb(idx);
}

void
wasm_local_tee(int idx)
{
    wasm_emit_byte(WASM_LOCAL_TEE);
    wasm_emit_uleb(idx);
}

/*Alignment hint 0 everywhere: guest accesses may be misaligned, and the
  hint changes nothing in V8's code for an aligned one*/
void
wasm_load(uint8_t op, uint32_t offset)
{
    wasm_emit_byte(op);
    wasm_emit_uleb(0);
    wasm_emit_uleb(offset);
}

void
wasm_store(uint8_t op, uint32_t offset)
{
    wasm_emit_byte(op);
    wasm_emit_uleb(0);
    wasm_emit_uleb(offset);
}

void
wasm_load_abs(uint8_t op, const void *p)
{
    wasm_i32_const((uint32_t) (uintptr_t) p);
    wasm_load(op, 0);
}

void
wasm_addr(const void *p)
{
    wasm_i32_const((uint32_t) (uintptr_t) p);
}

void
wasm_drop(void)
{
    wasm_emit_byte(WASM_DROP);
}

void
wasm_return(void)
{
    wasm_emit_byte(WASM_RETURN);
}

void
wasm_return_call_indirect_void(void)
{
    wasm_emit_byte(WASM_RETURN_CALL_INDIRECT);
    wasm_emit_uleb(0);
    wasm_emit_byte(0x00);
}

void
wasm_block(void)
{
    wasm_emit_byte(WASM_BLOCK);
    wasm_emit_byte(0x40);
    wasm_body_level++;
}

void
wasm_loop(void)
{
    wasm_emit_byte(WASM_LOOP);
    wasm_emit_byte(0x40);
    wasm_body_level++;
}

void
wasm_if(void)
{
    wasm_emit_byte(WASM_IF);
    wasm_emit_byte(0x40);
    wasm_body_level++;
}

void
wasm_else(void)
{
    wasm_emit_byte(WASM_ELSE);
}

void
wasm_end(void)
{
    wasm_emit_byte(WASM_END);
    if (wasm_body_level <= 0)
        wasm_body_bad = 1;
    else
        wasm_body_level--;
}

void
wasm_br(int depth)
{
    if (depth < 0)
        wasm_body_bad = 1;
    wasm_emit_byte(WASM_BR);
    wasm_emit_uleb(depth);
}

void
wasm_br_if(int depth)
{
    if (depth < 0)
        wasm_body_bad = 1;
    wasm_emit_byte(WASM_BR_IF);
    wasm_emit_uleb(depth);
}

int
wasm_level(void)
{
    return wasm_body_level;
}

void
wasm_br_level(int level)
{
    wasm_br(wasm_body_level - level);
}

void
wasm_br_if_level(int level)
{
    wasm_br_if(wasm_body_level - level);
}

wasm_label_t
wasm_label_open(void)
{
    wasm_label_t label;

    wasm_block();
    label.level = wasm_body_level;
    return label;
}

void
wasm_label_br(wasm_label_t label)
{
    wasm_br_level(label.level);
}

void
wasm_label_br_if(wasm_label_t label)
{
    wasm_br_if_level(label.level);
}

void
wasm_label_place(wasm_label_t label)
{
    /*Only the innermost construct can be closed*/
    if (label.level != wasm_body_level)
        wasm_body_bad = 1;
    wasm_end();
}

/*Types*/
static int
wasm_sig_equal(const wasm_sig_t *a, const wasm_sig_t *b)
{
    if ((a->nparams != b->nparams) || (a->nresults != b->nresults))
        return 0;
    if (a->nresults && (a->result != b->result))
        return 0;
    return !memcmp(a->params, b->params, a->nparams);
}

int
wasm_type_index(const wasm_sig_t *sig)
{
    for (int c = 0; c < wasm_nr_types; c++) {
        if (wasm_sig_equal(&wasm_types[c], sig))
            return c;
    }
    if (wasm_nr_types == WASM_TYPES_MAX) {
        wasm_body_bad = 1;
        return 0;
    }
    wasm_types[wasm_nr_types] = *sig;
    return wasm_nr_types++;
}

/*JS glue (codegen_backend_wasm.c): out[0] = nparams, out[1..8] params,
  out[9] = nresults, out[10] = result*/
extern int codegen_wasm_js_func_sig(uint32_t fn, uint8_t *out);

#    define SIG_CACHE_SIZE 4096
static struct {
    uint32_t   fn;
    uint8_t    state; /*0 empty, 1 known, 2 unknown*/
    wasm_sig_t sig;
} sig_cache[SIG_CACHE_SIZE];

int
wasm_func_sig(const void *fn, wasm_sig_t *sig)
{
    uint32_t idx = (uint32_t) (uintptr_t) fn;
    uint32_t h   = (idx * 2654435761u) >> 20;

    for (int probe = 0; probe < SIG_CACHE_SIZE; probe++) {
        uint32_t c = (h + probe) & (SIG_CACHE_SIZE - 1);

        if (sig_cache[c].state && (sig_cache[c].fn == idx)) {
            *sig = sig_cache[c].sig;
            return sig_cache[c].state == 1;
        }
        if (!sig_cache[c].state) {
            uint8_t out[11];

            memset(out, 0, sizeof(out));
            sig_cache[c].fn = idx;
            if (idx && codegen_wasm_js_func_sig(idx, out) && (out[0] <= WASM_SIG_MAX_PARAMS) && (out[9] <= 1)) {
                memset(&sig_cache[c].sig, 0, sizeof(wasm_sig_t));
                sig_cache[c].sig.nparams  = out[0];
                memcpy(sig_cache[c].sig.params, &out[1], out[0]);
                sig_cache[c].sig.nresults = out[9];
                sig_cache[c].sig.result   = out[10];
                sig_cache[c].state        = 1;
            } else
                sig_cache[c].state = 2;
            *sig = sig_cache[c].sig;
            return sig_cache[c].state == 1;
        }
    }
    return 0;
}

static void
wasm_push_zero(uint8_t type)
{
    switch (type) {
        case WASM_TYPE_I64:
            wasm_i64_const(0);
            break;
        case WASM_TYPE_F64:
            wasm_f64_const(0.0);
            break;
        case WASM_TYPE_F32:
            wasm_emit_byte(WASM_F32_CONST);
            for (int i = 0; i < 4; i++)
                wasm_emit_byte(0);
            break;
        default:
            wasm_i32_const(0);
            break;
    }
}

static int
wasm_call_finish(const wasm_sig_t *sig, const void *fn, int want_result)
{
    wasm_emit_byte(WASM_CALL_INDIRECT);
    wasm_emit_uleb(wasm_type_index(sig));
    wasm_emit_byte(0x00); /*table 0, the imported one*/

    /*The table index goes after the arguments*/
    (void) fn;
    if (want_result) {
        if (!sig->nresults)
            return -1;
        if (sig->result == WASM_TYPE_I64)
            wasm_op(WASM_I32_WRAP_I64);
        else if (sig->result != WASM_TYPE_I32)
            return -1;
    } else if (sig->nresults)
        wasm_drop();
    return 0;
}

int
wasm_call_c(const void *fn, int nargs, int want_result)
{
    wasm_sig_t sig;

    if (!wasm_func_sig(fn, &sig) || (nargs > sig.nparams)) {
        wasm_body_bad = 1;
        return -1;
    }
    for (int c = 0; c < nargs; c++) {
        if (sig.params[c] != WASM_TYPE_I32) {
            wasm_body_bad = 1;
            return -1;
        }
    }
    for (int c = nargs; c < sig.nparams; c++)
        wasm_push_zero(sig.params[c]);
    wasm_i32_const((uint32_t) (uintptr_t) fn);
    if (wasm_call_finish(&sig, fn, want_result)) {
        wasm_body_bad = 1;
        return -1;
    }
    return 0;
}

int
wasm_call_c_args(const void *fn, int want_result)
{
    wasm_sig_t sig;

    if (!wasm_func_sig(fn, &sig) || (sig.nparams > 4)) {
        wasm_body_bad = 1;
        return -1;
    }
    for (int c = 0; c < sig.nparams; c++) {
        wasm_local_get(WASM_LOCAL_ARG(c));
        if (sig.params[c] == WASM_TYPE_I64)
            wasm_op(WASM_I64_EXTEND_I32_U);
        else if (sig.params[c] != WASM_TYPE_I32) {
            wasm_body_bad = 1;
            return -1;
        }
    }
    wasm_i32_const((uint32_t) (uintptr_t) fn);
    if (wasm_call_finish(&sig, fn, want_result)) {
        wasm_body_bad = 1;
        return -1;
    }
    return 0;
}

/*Module assembly*/
typedef struct wasm_out_t {
    uint8_t *p;
    uint32_t pos;
    uint32_t max;
    int      bad;
} wasm_out_t;

static void
out_byte(wasm_out_t *o, uint8_t v)
{
    if (o->pos >= o->max) {
        o->bad = 1;
        return;
    }
    o->p[o->pos++] = v;
}

static void
out_uleb(wasm_out_t *o, uint32_t v)
{
    do {
        uint8_t b = v & 0x7f;

        v >>= 7;
        if (v)
            b |= 0x80;
        out_byte(o, b);
    } while (v);
}

static void
out_bytes(wasm_out_t *o, const uint8_t *b, uint32_t n)
{
    if ((o->pos + n) > o->max) {
        o->bad = 1;
        return;
    }
    memcpy(&o->p[o->pos], b, n);
    o->pos += n;
}

static void
out_name(wasm_out_t *o, const char *s)
{
    uint32_t n = strlen(s);

    out_uleb(o, n);
    out_bytes(o, (const uint8_t *) s, n);
}

/*Sections are written with a 5-byte size patched at the end*/
static uint32_t
out_section_begin(wasm_out_t *o, uint8_t id)
{
    uint32_t pos;

    out_byte(o, id);
    pos = o->pos;
    for (int i = 0; i < 5; i++)
        out_byte(o, 0);
    return pos;
}

static void
out_section_end(wasm_out_t *o, uint32_t pos)
{
    uint32_t size = o->pos - pos - 5;

    if (o->bad)
        return;
    for (int i = 0; i < 4; i++)
        o->p[pos + i] = ((size >> (i * 7)) & 0x7f) | 0x80;
    o->p[pos + 4] = (size >> 28) & 0x0f;
}

/*The function body of the block being built, as the code section holds it
  after the size: the locals (codegen_backend_wasm_defs.h), the body, end*/
uint32_t
wasm_func_build(uint8_t *out, uint32_t max)
{
    wasm_out_t o = { out, 0, max, 0 };

    if (wasm_body_bad || wasm_body_level)
        return 0;
    out_uleb(&o, 5);
    out_uleb(&o, CODEGEN_HOST_REGS);
    out_byte(&o, WASM_TYPE_I32);
    out_uleb(&o, CODEGEN_HOST_FP_REGS);
    out_byte(&o, WASM_TYPE_F64);
    out_uleb(&o, WASM_LOCALS_I32_TEMP);
    out_byte(&o, WASM_TYPE_I32);
    out_uleb(&o, WASM_LOCALS_F64_TEMP);
    out_byte(&o, WASM_TYPE_F64);
    out_uleb(&o, WASM_LOCALS_I64_TEMP);
    out_byte(&o, WASM_TYPE_I64);
    out_bytes(&o, wasm_body, wasm_body_pos);
    out_byte(&o, WASM_END);
    return o.bad ? 0 : o.pos;
}

/*Export name of function n of a module: n in base 36*/
static void
out_func_name(wasm_out_t *o, int n)
{
    char b[8];
    int  l = 0;

    do {
        int d = n % 36;

        b[l++] = (d < 10) ? ('0' + d) : ('a' + d - 10);
        n /= 36;
    } while (n);
    out_uleb(o, l);
    while (l)
        out_byte(o, b[--l]);
}

uint32_t
wasm_module_build_funcs(uint8_t *out, uint32_t max, uint32_t mem_pages_min, uint32_t mem_pages_max,
                        uint8_t *const *bodies, const uint32_t *sizes, int n)
{
    static const uint8_t header[8] = { 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00 };
    wasm_out_t           o         = { out, 0, max, 0 };
    uint32_t             sec;

    out_bytes(&o, header, 8);

    /*Types*/
    sec = out_section_begin(&o, 1);
    out_uleb(&o, wasm_nr_types);
    for (int c = 0; c < wasm_nr_types; c++) {
        out_byte(&o, 0x60);
        out_uleb(&o, wasm_types[c].nparams);
        out_bytes(&o, wasm_types[c].params, wasm_types[c].nparams);
        out_uleb(&o, wasm_types[c].nresults);
        if (wasm_types[c].nresults)
            out_byte(&o, wasm_types[c].result);
    }
    out_section_end(&o, sec);

    /*Imports: the shared memory and the function table*/
    sec = out_section_begin(&o, 2);
    out_uleb(&o, 2);
    out_name(&o, "e");
    out_name(&o, "m");
    out_byte(&o, 0x02); /*memory*/
    out_byte(&o, 0x03); /*has max, shared*/
    out_uleb(&o, mem_pages_min);
    out_uleb(&o, mem_pages_max);
    out_name(&o, "e");
    out_name(&o, "t");
    out_byte(&o, 0x01); /*table*/
    out_byte(&o, 0x70); /*funcref*/
    out_byte(&o, 0x00); /*no max*/
    out_uleb(&o, 0);
    out_section_end(&o, sec);

    /*Functions: n, of type 0*/
    sec = out_section_begin(&o, 3);
    out_uleb(&o, n);
    for (int c = 0; c < n; c++)
        out_uleb(&o, 0);
    out_section_end(&o, sec);

    /*Exports: function c as c in base 36*/
    sec = out_section_begin(&o, 7);
    out_uleb(&o, n);
    for (int c = 0; c < n; c++) {
        out_func_name(&o, c);
        out_byte(&o, 0x00); /*func*/
        out_uleb(&o, c);
    }
    out_section_end(&o, sec);

    /*Code*/
    sec = out_section_begin(&o, 10);
    out_uleb(&o, n);
    for (int c = 0; c < n; c++) {
        out_uleb(&o, sizes[c]);
        out_bytes(&o, bodies[c], sizes[c]);
    }
    out_section_end(&o, sec);

    return o.bad ? 0 : o.pos;
}

uint32_t
wasm_module_build(uint8_t *out, uint32_t max, uint32_t mem_pages_min, uint32_t mem_pages_max)
{
    static uint8_t func[WASM_BODY_MAX + 64];
    uint8_t       *bodies[1] = { func };
    uint32_t       sizes[1];

    sizes[0] = wasm_func_build(func, sizeof(func));
    if (!sizes[0])
        return 0;
    return wasm_module_build_funcs(out, max, mem_pages_min, mem_pages_max, bodies, sizes, 1);
}

#endif
