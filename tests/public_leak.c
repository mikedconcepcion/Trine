/* each PROBE names one internal thing. `build.sh api` compiles every
 * probe twice: against trine_int.h it must compile (so it names something
 * real), and against the public trine.h it must FAIL, naming that thing (so it
 * failed for that reason). PROBE 0 names nothing and must always compile. */
#ifdef INTERNAL
#include "../src/trine_int.h"
#else
#include "../src/trine.h"
#endif

int main(void)
{
#if PROBE == 1
    return T_OP(0u);                                    /* the instruction encoding */
#elif PROBE == 2
    return OP_HOST;                                     /* the opcodes */
#elif PROBE == 3
    return (int)TR_LEN(0);                              /* the reference layout */
#elif PROBE == 4
    return (int)TH_GEN(0u);                             /* object headers */
#elif PROBE == 5
    static TrineMem m; uint8_t *p;
    return trine_deref(&m, 0, 0, 8, &p);                /* the deref check */
#elif PROBE == 6
    return (int)sizeof(struct TrineSave);               /* the save area's layout */
#elif PROBE == 7
    return (int)TRINE_MAGIC;                            /* the image header */
#elif PROBE == 8
    static TrineJitCtx c;
    return (int)c.trap;                                 /* the JIT's native interface */
#elif PROBE == 9
    static TrineMem m; int64_t r;
    return trine_alloc_pool(&m, 8, &r);                 /* allocation */
#elif PROBE == 10
    return (int)sizeof(TrineVM);                        /* the VM's layout */
#elif PROBE == 11
    return (int)sizeof(TrineImage);                     /* the image's layout */
#elif PROBE == 12
    return (int)sizeof(TrineMem);                       /* guest memory's bookkeeping */
#else
    return 0;
#endif
}
