/* Host driver entry (x86-64 Linux test builds; the Android build has its own
 * entry that does the same steps from SDL_main):
 *   rt64_host <Spider-Man.exe> [game_dir] [save_dir]
 * Order: shim tables, kernel32 module (if linked), image, PEB, main thread,
 * TLS callbacks (DLL_PROCESS_ATTACH), then the PE entry point. */
#include "core_int.h"
#include <unistd.h>
#include <sys/stat.h>

const char *rt64_game_dir = ".";
const char *rt64_save_dir = "./save";

/* kernel32 module hooks (k32.h); weak so the core links without it */
extern void     (*k32_thread_attach)(size_t) __attribute__((weak));
extern void     (*k32_thread_detach)(void) __attribute__((weak));
extern uint64_t (*k32_guest_call)(uint64_t, int, const uint64_t *) __attribute__((weak));
extern void    *(*k32_local_alloc)(size_t) __attribute__((weak));
extern void     (*k32_local_free)(void *) __attribute__((weak));
extern void     (*k32_exit)(int) __attribute__((weak));
void k32_init(const char *, const char *, const char *) __attribute__((weak));
/* the kernel32 module registers its own six tables (RT64_PRIO_REAL) from a constructor in k32_sys.c */
extern const W64Shim w64_d3dc_shims[] __attribute__((weak));
void vreg_init(const char *) __attribute__((weak));
/* exceptions (tools/lift64/rt/eh.c): RaiseException, RtlUnwindEx, RtlVirtualUnwind, ... */
int  eh_register_image(uint64_t base, uint64_t size) __attribute__((weak));
void eh_set_log(void (*log)(const char *fmt, ...)) __attribute__((weak));
extern const W64Shim eh_shims[] __attribute__((weak));   /* EhShim: same layout, fn takes (CPU *) */

static void hook_attach(size_t n) { if (!rt64_thread_current()) rt64_thread_attach(n); }
static void hook_detach(void) { rt64_thread_detach(rt64_thread_current()); }
static void *hook_alloc(size_t n) { return rt64_heap_alloc(NULL, 0, n); }
static void hook_free(void *p) { rt64_heap_free(NULL, p); }
static void hook_exit(int code) { rt64_log("process exit %d", code); fflush(NULL); }

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s Spider-Man.exe [game_dir] [save_dir]\n", argv[0]); return 2; }
    if (argc > 2) rt64_game_dir = argv[2];
    else { char *d = strdup(argv[1]); char *s = strrchr(d, '/'); if (s) { *s = 0; rt64_game_dir = d; } }
    if (argc > 3) rt64_save_dir = argv[3];
    mkdir(rt64_save_dir, 0755);

    rt64_shims_init();
    rt64_register_shims(w64_d3dc_shims, RT64_PRIO_REAL);
    rt64_register_shims_ex(eh_shims, RT64_PRIO_REAL, W64_FLOAT_ARGS);
    if (eh_set_log) eh_set_log(rt64_log);
    /* kernel32 module hooks: guest threads get a TEB/stack, guest callbacks run as lifted code,
     * memory it hands to the game comes from the guest heap (no host malloc) */
    if (&k32_thread_attach) { k32_thread_attach = hook_attach; k32_thread_detach = hook_detach; }
    if (&k32_guest_call) k32_guest_call = rt64_call_guest;
    if (&k32_local_alloc) k32_local_alloc = hook_alloc;
    if (&k32_local_free) k32_local_free = hook_free;
    if (&k32_exit) k32_exit = hook_exit;
    if (k32_init) k32_init(rt64_game_dir, rt64_save_dir, getenv("RT64_LOG"));
    if (vreg_init) vreg_init(rt64_save_dir);

    /* map the image before anything else can take its range */
    if (rt64_load_image(argv[1])) return 1;
    if (eh_register_image) eh_register_image(rt64_image.base, rt64_image.size);
    rt64_process_init();
    rt64_thread_attach(0);
    rt64_log("start-up: PEB %p, main thread TEB %p", (void *)rt64_peb, (void *)rt64_thread_current()->teb);

    if (rt64_image.tls_callbacks_va) {
        for (uint64_t *cb = (uint64_t *)(uintptr_t)rt64_image.tls_callbacks_va; *cb; cb++) {
            rt64_log("start-up: TLS callback %#llx (DLL_PROCESS_ATTACH)", (unsigned long long)*cb);
            uint64_t a[3] = { rt64_image.base, 1, 0 };
            rt64_call_guest(*cb, 3, a);
        }
    }
    if (getenv("RT64_TEST_BINK")) {                 /* load the recompiled bink2w64.dll and try a few calls */
        uint64_t rt64_load_library(const char *p), rt64_module_export(uint64_t h, const char *name);
        uint64_t h = rt64_load_library("bink2w64.dll");
        rt64_log("test: LoadLibrary(bink2w64.dll) -> %#llx", (unsigned long long)h);
        if (h) {
            uint64_t rt64_bink_trace(const char *name, uint64_t real);
            uint64_t ge = rt64_module_export(h, "BinkGetError"), op = rt64_bink_trace("BinkOpen", rt64_module_export(h, "BinkOpen"));
            uint64_t cl = rt64_module_export(h, "BinkClose"), nx = rt64_module_export(h, "BinkNextFrame");
            rt64_log("test: BinkOpen %#llx BinkGetError %#llx", (unsigned long long)op, (unsigned long long)ge);
            const char *f = getenv("RT64_TEST_BINK");
            uint64_t a[2] = { (uint64_t)(uintptr_t)f, 0 };
            uint64_t b = rt64_call_guest(op, 2, a);
            const char *e = (const char *)(uintptr_t)rt64_call_guest(ge, 0, NULL);
            rt64_log("test: BinkOpen(%s) -> %#llx, error \"%s\"", f, (unsigned long long)b, e ? e : "(null)");
            if (b) {
                uint32_t w = *(uint32_t *)(uintptr_t)b, hgt = *(uint32_t *)(uintptr_t)(b + 4), fr = *(uint32_t *)(uintptr_t)(b + 8);
                rt64_log("test: %ux%u, %u frames", w, hgt, fr);
                uint64_t dc = rt64_module_export(h, "BinkDoFrame"), x[1] = { b };
                for (int i = 0; i < 5 && i + 1 < (int)fr; i++) { rt64_call_guest(dc, 1, x); rt64_call_guest(nx, 1, x); }
                rt64_log("test: decoded 5 frames");
                rt64_call_guest(cl, 1, x);
            }
        }
        if (getenv("RT64_TEST_BINK_ONLY")) return 0;
    }
    rt64_log("start-up: entry point %#llx", (unsigned long long)rt64_image.entry);
    uint64_t r = rt64_call_guest(rt64_image.entry, 0, NULL);
    { void br12_vk_report(void) __attribute__((weak)); if (br12_vk_report) br12_vk_report(); }
    rt64_log("start-up: entry point returned %llu", (unsigned long long)r);
    return (int)(r & 0xFF);
}
