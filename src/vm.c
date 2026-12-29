/* The embedding API's objects: versions, an image behind a pointer,
 * a VM's life, and the calls that read and write one.
 *
 * Everything here is a thin door. The work happens in image.c (loading and
 * proving), mem.c (memory) and interp.c (running); this file exists so that no
 * host ever sees a layout, which is what lets 1.0 freeze the API while the
 * engine keeps changing underneath it. */
#include "trine_int.h"
#include <stdlib.h>

uint32_t    trine_api(void)     { return TRINE_API; }
const char *trine_release(void) { return TRINE_RELEASE; }

/* ---- images --------------------------------------------------------------- */

int trine_image_load(TrineImage **out, const uint8_t *bytes, size_t nbytes,
                     char *err, size_t errsz)
{
    *out = NULL;
    TrineImage *img = calloc(1, sizeof *img);
    if (!img) {
        if (err && errsz) snprintf(err, errsz, "out of memory");
        return 1;
    }
    int rc = trine_image_load_into(img, bytes, nbytes, err, errsz);
    if (rc) { trine_image_release(img); free(img); return rc; }
    *out = img;
    return 0;
}

void trine_image_free(TrineImage *img)
{
    if (!img) return;
    trine_image_release(img);
    free(img);
}

uint32_t trine_image_entry(const TrineImage *img) { return img->entry; }
uint32_t trine_image_mem  (const TrineImage *img) { return img->n_mem; }
uint32_t trine_image_exports(const TrineImage *img) { return img->n_exports; }

const char *trine_image_export(const TrineImage *img, uint32_t i, uint32_t *pc)
{
    if (i >= img->n_exports) return NULL;
    if (pc) *pc = img->ex_pc[i];
    return img->ex_names + img->ex_off[i];
}

int trine_image_lookup(const TrineImage *img, const char *name, uint32_t *pc)
{
    for (uint32_t i = 0; i < img->n_exports; i++)
        if (strcmp(img->ex_names + img->ex_off[i], name) == 0) {
            if (pc) *pc = img->ex_pc[i];
            return 0;
        }
    return -1;
}

/* ---- a VM's life ------------------------------------------------------------ */

/* The image's data items placed in the VM's memory, once (here): each a static pool
 * object filled from the image. 0, or 1 with nothing kept in the table when one does not fit or the table cannot
 * be made. */
int trine_vm_place_items(TrineVM *vm)
{
    const TrineImage *img = vm->img;
    if (!img->n_items || vm->mem.dref) return 0;
    int64_t *dr = calloc(img->n_items, sizeof *dr);
    const uint8_t *src = img->data;
    int bad = !dr;
    for (uint32_t k = 0; !bad && k < img->n_items; k++) {
        bad = trine_alloc_static(&vm->mem, src, img->isize[k], &dr[k]) != 0;
        src += img->isize[k];
    }
    if (bad) { free(dr); return 1; }
    vm->mem.dref = dr; vm->mem.n_dref = img->n_items;
    return 0;
}

int trine_vm_new(TrineVM **out, const TrineImage *img, TrinePool *pool,
                 const TrineJit *jit, const TrineOptions *opt)
{
    *out = NULL;
    TrineOptions o = TRINE_OPTIONS_INIT;
    if (opt) {
        /* An older host passes a smaller struct: its missing fields keep their
         * defaults. A newer one passes fields this engine does not know, and
         * must be refused rather than half-obeyed. */
        if (opt->size < offsetof(TrineOptions, mem) + sizeof o.mem || opt->size > sizeof o)
            return TRINE_REFUSED;
        memcpy(&o, opt, opt->size);
    }
    uint32_t mem = o.mem ? o.mem : img->n_mem;
    if (mem < img->n_mem || mem > TRINE_MAX_MEM) return TRINE_REFUSED;
#ifndef TRINE_VM_CTL_ODDMEM
    /* a multiple of 8, as the loader asks of an image's. With any other
     * the pool started unaligned and refused the program's own blocks: every `free` trapped. */
    if (mem & 7) return TRINE_REFUSED;
#endif
    uint32_t depth = o.depth ? o.depth : TRINE_CALL_DEPTH;
    if (depth > TRINE_MAX_DEPTH) return TRINE_REFUSED;
#ifndef TRINE_VM_CTL_ANYJIT
    if (!trine_jit_serves(jit, img)) return TRINE_REFUSED;     /* another image's JIT */
#endif

    TrineVM *vm = calloc(1, sizeof *vm);
    if (!vm) return TRAP_ALLOC;
    vm->pool = pool;
    vm->jit  = jit;
    vm->img  = img;
    vm->depth  = depth;
    vm->cstack = depth <= TRINE_CALL_DEPTH ? vm->cstack0 : malloc((size_t)depth * sizeof *vm->cstack);
    if (!vm->cstack) { free(vm); return TRAP_ALLOC; }
    if (trine_mem_init(&vm->mem, mem)) {
        if (vm->cstack != vm->cstack0) free(vm->cstack);
        free(vm); return TRAP_ALLOC;
    }
#ifndef TRINE_VM_CTL_LAZYITEMS
    /* the data items are placed here, while the memory is empty and the
     * loader's proof that they fit holds. Until then they were placed at the first call, after whatever the host
     * had put, and a put that left too little room made that call answer `alloc` with the items half placed. They
     * are pool objects, at the other end of memory from the host's arena objects, so their references are the same. */
    if (trine_vm_place_items(vm)) { trine_vm_free(vm); return TRAP_ALLOC; }
#endif
    *out = vm;
    return 0;
}

void trine_vm_free(TrineVM *vm)
{
    if (!vm) return;
    trine_mem_free(&vm->mem);
    if (vm->cstack != vm->cstack0) free(vm->cstack);
    free(vm);
}

/* ---- reading and writing one ------------------------------------------------ */

int      trine_vm_trap    (const TrineVM *vm) { return vm->trap; }
int64_t  trine_vm_trap_arg(const TrineVM *vm) { return vm->trap_arg; }
uint32_t trine_vm_pc      (const TrineVM *vm) { return vm->pc; }
uint64_t trine_vm_steps   (const TrineVM *vm) { return vm->steps; }

int64_t trine_vm_reg(const TrineVM *vm, unsigned r)      { return vm->R[r % TRINE_NREG]; }
void    trine_vm_set_reg(TrineVM *vm, unsigned r, int64_t v) { vm->R[r % TRINE_NREG] = v; }

uint32_t trine_vm_mem_size(const TrineVM *vm) { return vm->mem.n_mem; }
uint32_t trine_vm_mem_used(const TrineVM *vm)
{
    return vm->mem.arena_cur + (vm->mem.n_mem - vm->mem.pool_cur);
}

void trine_vm_reset(TrineVM *vm) { trine_reset(&vm->mem); }
uint64_t trine_vm_resets(const TrineVM *vm) { return vm->mem.resets; }

/* lent memory (trine.h); writable. */
static int lend(TrineVM *vm, const void *bytes, size_t n, int rw)
{
    if (!vm) return -1;
    if (!bytes || n == 0) { vm->mem.lent = NULL; vm->mem.lent_end = vm->mem.lent_wend = 0; return 0; }
    if (n < TRINE_HDR_SZ || n > TRINE_LEND_MAX) return -1;
    vm->mem.lent = bytes;
    vm->mem.lent_end = (uint64_t)n - (TRINE_HDR_SZ - 1u);
#ifdef TRINE_LEND_CTL_RWREAD   /* CONTROL ONLY: a writable lend treated as read-only; test_lend must fail */
    rw = 0;
#endif
    vm->mem.lent_wend = rw ? vm->mem.lent_end : 0;
    return 0;
}
int trine_vm_lend(TrineVM *vm, const void *bytes, size_t n) { return lend(vm, bytes, n, 0); }
int trine_vm_lend_rw(TrineVM *vm, void *bytes, size_t n) { return lend(vm, bytes, n, 1); }
uint64_t trine_lend_header(uint32_t size, uint16_t gen)
{ return TH_MAKE(gen, TRINE_POOL_EPOCH, size, TRINE_DISC_POOL); }
int64_t trine_lend_ref(uint32_t at, uint32_t len, uint16_t gen)
{ return TR_MAKE(TRINE_BORROWED_BASE + at, len, gen); }
