/* The standard host (SPEC §11): answers a guest's `host K` requests under
 * grants an operator gives. A layer above the engine, not part of it: link
 * host/stdhost.c with the engine when you want it.
 *
 *   TrineStdHost *h = trine_stdhost_new();
 *   trine_stdhost_grant(h, TSH_G_STDOUT | TSH_G_RANDOM, 42);
 *   int trap = trine_vm_call(vm, trine_image_entry(img), 0);
 *   while (trap == TRAP_HOST && trine_stdhost_answer(h, vm) == 0)
 *       trap = trine_vm_resume(vm, 0);
 *
 * Every request and reply is recorded in memory (up to 16 MiB), so any run can
 * be saved (trine_stdhost_log) and replayed exactly (trine_stdhost_replay). */
#ifndef TRINE_STDHOST_H
#define TRINE_STDHOST_H

#include "../src/trine.h"
#include <stddef.h>
#include <stdint.h>

/* §11.3 errors: a request never traps the guest; it gets one of these in r0. */
enum {
    TSH_DENIED = -1, TSH_BAD_HANDLE = -2, TSH_BAD_REQUEST = -3, TSH_NOT_FOUND = -4,
    TSH_LIMIT = -5, TSH_IO = -6, TSH_UNSUPPORTED = -7
};
/* §11.5 services */
enum { TSH_READ = 1, TSH_WRITE = 2, TSH_ARGC = 3, TSH_ARG = 4, TSH_CLOCK = 5, TSH_RANDOM = 6,
       TSH_OPEN = 7, TSH_CLOSE = 8, TSH_SIZE = 9,             /* 7-9: files, §11.9 */
       TSH_WAIT = 10, TSH_WATCH = 11 };                      /* 10-11: serving, §11.11 */
#define TSH_K_PRIVATE 4096u     /* K >= this belongs to the embedder (§11.2) */
/* §11.6 grants */
enum { TSH_G_STDIN = 1, TSH_G_STDOUT = 2, TSH_G_STDERR = 4, TSH_G_CLOCK = 8, TSH_G_RANDOM = 16 };

typedef struct TrineStdHost TrineStdHost;

TrineStdHost *trine_stdhost_new(void);
void trine_stdhost_free(TrineStdHost *h);
/* Adds grants (OR of TSH_G_*); `seed` seeds RANDOM when TSH_G_RANDOM is given. */
void trine_stdhost_grant(TrineStdHost *h, unsigned grants, uint64_t seed);
/* §11.9: grant the directory `path` (rw: writing too). Returns its handle (3, 4,
 * ... in grant order), or -1 if it is not an existing directory. */
int trine_stdhost_grant_dir(TrineStdHost *h, const char *path, int rw);
/* The program's arguments (ARGC, ARG). Borrowed: they must outlive the host. */
void trine_stdhost_args(TrineStdHost *h, int argc, char **argv);
/* Answer every request from this log instead of the world. 0, or -1 (with the
 * reason in trine_stdhost_error) if it is not a complete version-2 log, or it
 * names a different image than trine_stdhost_image gave. Borrowed. */
int trine_stdhost_replay(TrineStdHost *h, const uint8_t *log, size_t len);
/* The image's bytes, as loaded: the log's header records their SHA-256, and a
 * replay refuses a log recorded from other bytes. 0, or -1 when replaying a log
 * from a different image. Optional: a log without it names no image. */
int trine_stdhost_image(TrineStdHost *h, const uint8_t *bytes, size_t n);
/* Answer the request `vm` stopped at (trine_vm_trap(vm) == TRAP_HOST). Returns
 *   0   answered (r0 set): resume the VM
 *   1   not the standard host's (K >= 4096): the embedder answers or stops
 *  -1   a replay diverged: trine_stdhost_error says where; the VM is untouched */
int trine_stdhost_answer(TrineStdHost *h, TrineVM *vm);
const char *trine_stdhost_error(const TrineStdHost *h);
/* The recording so far (§11.7 format); valid until the next answer or free. */
const uint8_t *trine_stdhost_log(const TrineStdHost *h, size_t *len);
/* §11.10: the name of standard service `k` ("read" ... "watch"), or NULL if k is
 * not one. `needs` (may be NULL) gets the grants that can let it succeed, spelled
 * as the CLI's --grant takes them ("stdin|dir:PATH"), or "-" for none. */
const char *trine_stdhost_service(uint32_t k, const char **needs);

#endif /* TRINE_STDHOST_H */
