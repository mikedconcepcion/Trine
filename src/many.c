/* HOW. The pool's own threads, which persist, so a batch costs a barrier and not thread creation. Each worker
 * takes the next item from one shared counter until none is left: a worker on a busy core takes fewer, and
 * nothing waits on the slowest worker's fixed share. Which worker ran which item depends on timing, so the job
 * writes item i's result to slot i, and nothing else depends on it. */
#include "trine_int.h"
#include <stdlib.h>
#if defined(_WIN32)
  #include <windows.h>
#else
  #include <unistd.h>
#endif

typedef struct {
    const TrineMany *job;
    uint64_t n, next;               /* next: the shared counter; 64 bits, so it cannot wrap */
    uint32_t ran;                   /* workers that ran an item */
    uint32_t stride;                /* CTL_STATIC only: the workers */
} Many;

static void one_worker(void *ctx, uint32_t lo, uint32_t hi, uint32_t w)
{
    (void)lo; (void)hi;
    Many *m = ctx;
    const TrineMany *j = m->job;
    void *state = NULL;
    int opened = 0;
#ifdef TRINE_MANY_CTL_STATIC
    for (uint64_t i = w; i < m->n; i += m->stride) {
#else
    for (uint64_t i; (i = __atomic_fetch_add(&m->next, 1u, __ATOMIC_RELAXED)) < m->n; ) {
#endif
        if (!opened) {
            state = j->open ? j->open(j->ctx, w) : NULL;
            opened = 1;
            __atomic_fetch_add(&m->ran, 1u, __ATOMIC_RELAXED);
        }
        j->run(j->ctx, state, (uint32_t)i);
    }
    if (opened && j->close) j->close(j->ctx, state);
}

int trine_run_many(TrinePool *p, uint32_t n, const TrineMany *job)
{
    if (!job || !job->run) return -1;
    if (n == 0) return 0;
    Many m = { .job = job, .n = n };
#ifdef TRINE_MANY_CTL_SKIP
    m.next = 1;
#endif
    m.stride = (uint32_t)(p ? trine_pool_threads(p) : 1);
    if (!trine_pool_run_each(p, one_worker, &m)) {   /* no pool, one worker, or inside an item: here, in order */
        m.stride = 1;
        one_worker(&m, 0, 0, 0);
    }
    return (int)m.ran;
}

int trine_cores(void)
{
#if defined(_WIN32)
    DWORD len = 0;
    DWORD_PTR mine, all;
    GetLogicalProcessorInformation(NULL, &len);
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION *info = malloc(len ? len : 1);
    int n = 0;
    if (info && GetLogicalProcessorInformation(info, &len) && GetProcessAffinityMask(GetCurrentProcess(), &mine, &all))
        for (DWORD i = 0; i < len / sizeof *info; i++)
            if (info[i].Relationship == RelationProcessorCore && (info[i].ProcessorMask & mine)) n++;
    free(info);
    return n > 0 ? n : 1;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
#endif
}
