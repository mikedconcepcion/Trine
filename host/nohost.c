/* Never linked into a shipped binary. */
#include "stdhost.h"

TrineStdHost *trine_stdhost_new(void) { return NULL; }
void trine_stdhost_free(TrineStdHost *h) { (void)h; }
void trine_stdhost_grant(TrineStdHost *h, unsigned g, uint64_t s) { (void)h; (void)g; (void)s; }
int trine_stdhost_grant_dir(TrineStdHost *h, const char *p, int rw) { (void)h; (void)p; (void)rw; return -1; }
void trine_stdhost_args(TrineStdHost *h, int c, char **v) { (void)h; (void)c; (void)v; }
int trine_stdhost_replay(TrineStdHost *h, const uint8_t *l, size_t n) { (void)h; (void)l; (void)n; return -1; }
int trine_stdhost_image(TrineStdHost *h, const uint8_t *b, size_t n) { (void)h; (void)b; (void)n; return 0; }
int trine_stdhost_answer(TrineStdHost *h, TrineVM *vm) { (void)h; (void)vm; return 1; }
const char *trine_stdhost_error(const TrineStdHost *h) { (void)h; return ""; }
const uint8_t *trine_stdhost_log(const TrineStdHost *h, size_t *n) { (void)h; *n = 0; return NULL; }
const char *trine_stdhost_service(uint32_t k, const char **n) { (void)k; if (n) *n = "-"; return NULL; }
