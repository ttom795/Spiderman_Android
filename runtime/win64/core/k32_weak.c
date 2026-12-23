/* Weak stand-ins for kernel32-module helpers (k32.h), so any k32_*.c file that
 * compiles can be linked on its own while the rest of the module is still
 * being written. The module's real definitions replace these automatically
 * (strong symbols win). Nothing here is used once the whole module links. */
#define K32_INTERNAL
#include "core_int.h"
#include "../k32.h"
#include <time.h>

#define WEAK __attribute__((weak))

WEAK size_t k32_w_to_utf8(const WCHAR *w, char *out, size_t n) { rt64_w2a(w, out, n); return strlen(out); }
WEAK size_t k32_utf8_to_w(const char *s, WCHAR *out, size_t n) { return rt64_a2w(s, out, n) + 1; }
WEAK uint64_t k32_filetime_from_unix(int64_t sec, long nsec) { return (uint64_t)sec * 10000000ull + (uint64_t)nsec / 100 + 116444736000000000ull; }
uint64_t rt64_mono_ns(void);
WEAK uint64_t k32_now_100ns(void) { return rt64_mono_ns() / 100; }
WEAK DWORD k32_current_tid(void) { RtThread *t = rt64_thread_current(); return t ? t->tid : 0; }
WEAK uint64_t k32_call(uint64_t fn, int n, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    uint64_t a[4] = { a0, a1, a2, a3 };
    return rt64_call_guest(fn, n, a);
}
WEAK K32Thread *k32_self(void) {
    static __thread K32Thread *self;
    if (!self) {
        self = calloc(1, sizeof *self);
        self->tid = k32_current_tid(); self->pt = pthread_self();
        pthread_cond_init(&self->resume_cv, NULL);
    }
    return self;
}
WEAK void k32_file_close(K32Obj *o) { (void)o; }
WEAK void k32_find_free(void *f) { (void)f; }
WEAK DWORD k32_ncpu(void) { return rt64_ncpu; }
