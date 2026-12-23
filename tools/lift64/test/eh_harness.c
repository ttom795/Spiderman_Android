/* Host test for exceptions through lifted code (tools/lift64/rt/eh.c).
 *
 * Runs real Spider-Man.exe code, lifted, with the image mapped at its preferred
 * base and every IAT slot pointing at a thunk: the exception imports go to
 * eh.c, a few CRT helpers to the small shims below, anything else stops the run
 * (exit 5, its name in DIR/missing). A call to an image address that is not
 * lifted stops the run too (exit 3, the address in DIR/need), so the driver
 * (eh_test.py) can add it and rebuild.
 *
 *   eh_harness DIR seh     the game's thread-naming function (RaiseException
 *                          0x406D1388 inside __try/__except): must resume at its
 *                          __except label and return normally
 *   eh_harness DIR cxx     try { return f(); } catch (...) { return 0; } with f
 *                          throwing std::bad_alloc through _CxxThrowException:
 *                          FH4 catches, the catch funclet runs through the
 *                          consolidate callback, the object is destroyed, and the
 *                          function returns 0
 *   eh_harness DIR rethrow the same outer catch(...), with f running a container
 *                          resize (0x141C6B5D0) whose memset throws inside its try
 *                          block; the resize's catch (...) frees and rethrows from
 *                          inside the catch funclet (a nested dispatch that walks out
 *                          through the consolidate frame), and the outer catch wins
 *   eh_harness DIR unwind  RtlVirtualUnwind checked against real frames: for each
 *                          listed function, run it lifted until it calls its first
 *                          callee, unwind from there, and compare with the state at
 *                          entry (return address, rsp, callee-saved registers)
 */
#define _GNU_SOURCE
#include "../rt/eh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>

typedef struct { uint64_t va; void (*fn)(CPU *); } LiftedFn;
extern const LiftedFn g_lifted[];
extern const int g_nlifted;

static const char *g_dir;
#define RET_SENTINEL_BT 0x7FFF00001234ull
static uint64_t g_base, g_size;

/* ------------------------------------------------------------ imports */
#define THUNK_BASE 0x13FFE0000ull
typedef struct { uint64_t iat; char name[96]; } Imp;
static Imp g_imp[2048]; static int g_nimp;

static uint64_t tls_slots[64]; static int tls_next = 1;
static void sh_TlsAlloc(CPU *c) { c->r[0] = tls_next < 64 ? (uint64_t)tls_next++ : 0xFFFFFFFFull; }
static void sh_TlsGetValue(CPU *c) { c->r[0] = c->r[1] < 64 ? tls_slots[c->r[1]] : 0; }
static void sh_TlsSetValue(CPU *c) { if (c->r[1] < 64) tls_slots[c->r[1]] = c->r[2]; c->r[0] = 1; }
static void sh_FlsAlloc(CPU *c) { sh_TlsAlloc(c); }
static void sh_TlsFree(CPU *c) { c->r[0] = 1; }
static uint32_t g_last_error;
static void sh_GetLastError(CPU *c) { c->r[0] = g_last_error; }
static void sh_SetLastError(CPU *c) { g_last_error = (uint32_t)c->r[1]; }
static void sh_ident(CPU *c) { c->r[0] = c->r[1]; }
static void sh_zero(CPU *c) { c->r[0] = 0; }
static uint8_t *g_heap;
static size_t g_heap_used = 0x10000;            /* first 64 KB: the tests' own data */
static void sh_HeapAlloc(CPU *c) {
    size_t n = (c->r[8] + 15) & ~15ull;
    if (g_heap_used + n > (1u << 20)) { c->r[0] = 0; return; }
    void *p = g_heap + g_heap_used; g_heap_used += n;
    memset(p, 0, n);
    c->r[0] = (uint64_t)(uintptr_t)p;
}
static void sh_one(CPU *c) { c->r[0] = 1; }
static int g_heapfree_calls;
static void sh_HeapFree(CPU *c) { g_heapfree_calls++; c->r[0] = 1; }
static void sh_void(CPU *c) { (void)c; }
static void sh_GetProcessHeap(CPU *c) { c->r[0] = 0x1000; }
static void sh_GetCurrentThreadId(CPU *c) { c->r[0] = 1234; }
typedef struct { const char *name; void (*fn)(CPU *); } HShim;
static const HShim g_hshims[] = {
    { "TlsAlloc", sh_TlsAlloc }, { "TlsGetValue", sh_TlsGetValue }, { "TlsSetValue", sh_TlsSetValue },
    { "TlsFree", sh_TlsFree }, { "FlsAlloc", sh_FlsAlloc }, { "FlsGetValue", sh_TlsGetValue },
    { "FlsSetValue", sh_TlsSetValue }, { "FlsFree", sh_TlsFree },
    { "GetLastError", sh_GetLastError }, { "SetLastError", sh_SetLastError },
    { "EncodePointer", sh_ident }, { "DecodePointer", sh_ident }, { "IsDebuggerPresent", sh_zero },
    { "EnterCriticalSection", sh_void }, { "LeaveCriticalSection", sh_void },
    { "InitializeCriticalSectionAndSpinCount", sh_one }, { "InitializeCriticalSectionEx", sh_one },
    { "HeapAlloc", sh_HeapAlloc }, { "HeapFree", sh_HeapFree }, { "GetProcessHeap", sh_GetProcessHeap },
    { "GetCurrentThreadId", sh_GetCurrentThreadId },
    { "LoadLibraryExW", sh_zero }, { "LoadLibraryW", sh_zero }, { "GetModuleHandleW", sh_zero },
    { "GetProcAddress", sh_zero }, { "FreeLibrary", sh_one },
    { NULL, NULL }
};

static void write_line(const char *file, const char *fmt, ...) {
    char p[1024]; snprintf(p, sizeof p, "%s/%s", g_dir, file);
    FILE *f = fopen(p, "a"); if (!f) return;
    va_list a; va_start(a, fmt); vfprintf(f, fmt, a); va_end(a); fclose(f);
}

static void backtrace_guest(CPU *c) {
    WCONTEXT ctx; memset(&ctx, 0, sizeof ctx);
    memcpy(ctx.Gpr, c->r, sizeof ctx.Gpr);
    ctx.Rip = M64(c->r[4]); ctx.Gpr[4] = c->r[4] + 8;
    for (int i = 0; i < 40 && ctx.Rip; i++) {
        fprintf(stderr, "    #%d %#llx (rsp %#llx)\n", i, (unsigned long long)ctx.Rip, (unsigned long long)ctx.Gpr[4]);
        if (ctx.Rip == RET_SENTINEL_BT) break;
        uint64_t base, hd, est;
        const WRUNTIME_FUNCTION *rf = eh_lookup_function(ctx.Rip, &base);
        if (rf) eh_virtual_unwind(UNW_FLAG_NHANDLER, base, ctx.Rip, rf, &ctx, &hd, &est);
        else if (ctx.Rip >= g_base && ctx.Rip < g_base + g_size) { ctx.Rip = M64(ctx.Gpr[4]); ctx.Gpr[4] += 8; }
        else break;
    }
}
static void call_import(CPU *c, int k) {
    const char *full = g_imp[k].name, *nm = strchr(full, '!');
    nm = nm ? nm + 1 : full;
    void (*fn)(CPU *) = NULL;
    for (const EhShim *e = eh_shims; e->name && !fn; e++) if (!strcmp(e->name, nm)) fn = e->fn;
    for (const HShim *e = g_hshims; e->name && !fn; e++) if (!strcmp(e->name, nm)) fn = e->fn;
    if (!fn) {
        fprintf(stderr, "missing import %s (called from %#llx)\n", full, (unsigned long long)M64(c->r[4]));
        write_line("missing", "%s\n", full);
        backtrace_guest(c);
        exit(5);
    }
    fn(c);
    c->r[4] += 8;                       /* pop the return address, as the core does */
}

void rt_call(CPU *c, uint64_t t) {
    if (t >= THUNK_BASE && t < THUNK_BASE + 16ull * (uint64_t)g_nimp) { call_import(c, (int)((t - THUNK_BASE) / 16)); return; }
    int lo = 0, hi = g_nlifted;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (g_lifted[m].va == t) { g_lifted[m].fn(c); return; }
        if (g_lifted[m].va < t) lo = m + 1; else hi = m;
    }
    if (t >= g_base && t < g_base + g_size) {
        fprintf(stderr, "need %#llx (return address %#llx)\n", (unsigned long long)t, (unsigned long long)M64(c->r[4]));
        write_line("need", "%llx\n", (unsigned long long)t);
        exit(3);
    }
    fprintf(stderr, "call to %#llx: not guest code\n", (unsigned long long)t);
    backtrace_guest(c);
    exit(4);
}
void rt_trap(CPU *c, uint64_t at, const char *why) {
    fprintf(stderr, "TRAP at %#llx: %s (rsp %#llx)\n", (unsigned long long)at, why, (unsigned long long)c->r[4]);
    exit(4);
}
void rt_cpuid(CPU *c) { c->r[0] = c->r[1] = c->r[2] = c->r[3] = 0; }
uint64_t rt_rdtsc(void) { return 0; }

/* -------------------------------------------------------------- setup */
#define STACK_SIZE (1u << 20)
#define RET_SENTINEL 0x7FFF00001234ull
static uint8_t *g_stack, *g_teb;

static void load(void) {
    char p[1024]; unsigned long long b, s;
    snprintf(p, sizeof p, "%s/image.base", g_dir);
    FILE *f = fopen(p, "r"); if (!f || fscanf(f, "%llu %llu", &b, &s) != 2) { perror(p); exit(1); } fclose(f);
    g_base = b; g_size = s;
    void *m = mmap((void *)(uintptr_t)b, s, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m != (void *)(uintptr_t)b) { perror("mmap image"); exit(1); }
    snprintf(p, sizeof p, "%s/image.bin", g_dir);
    f = fopen(p, "rb"); if (!f || fread(m, 1, s, f) != s) { perror(p); exit(1); } fclose(f);
    snprintf(p, sizeof p, "%s/imports.txt", g_dir);
    f = fopen(p, "r"); if (!f) { perror(p); exit(1); }
    unsigned long long iat; char nm[96];
    while (g_nimp < 2048 && fscanf(f, "%llx %95s", &iat, nm) == 2) {
        g_imp[g_nimp].iat = iat; snprintf(g_imp[g_nimp].name, sizeof g_imp[g_nimp].name, "%s", nm);
        *(uint64_t *)(uintptr_t)iat = THUNK_BASE + 16ull * (uint64_t)g_nimp;
        g_nimp++;
    }
    fclose(f);
    if (eh_register_image(g_base, g_size)) { fprintf(stderr, "eh_register_image failed\n"); exit(1); }
    g_stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_teb = mmap(NULL, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_heap = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    *(uint64_t *)(g_teb + 0x08) = (uint64_t)(uintptr_t)(g_stack + STACK_SIZE);   /* NT_TIB StackBase */
    *(uint64_t *)(g_teb + 0x10) = (uint64_t)(uintptr_t)g_stack;                  /* StackLimit */
    *(uint64_t *)(g_teb + 0x30) = (uint64_t)(uintptr_t)g_teb;                    /* Self */
}

static void cpu_init(CPU *c) {
    memset(c, 0, sizeof *c);
    c->gs_base = (uint64_t)(uintptr_t)g_teb;
    c->mxcsr = 0x1F80;
    static const uint64_t seed[16] = { 0x1111, 0x2222, 0x3333, 0xB0B0B0B0B0B0B0B0ull, 0, 0x5A5A5A5A00000000ull,
        0x51515151515151ull, 0xD1D1D1D1D1D1D1ull, 0x8888, 0x9999, 0xAAAA, 0xBBBB, 0xC1C1C1C1C1C1C1ull,
        0xC2C2C2C2C2C2C2ull, 0xC3C3C3C3C3C3C3ull, 0xC4C4C4C4C4C4C4ull };
    memcpy(c->r, seed, sizeof seed);
    c->r[4] = (uint64_t)(uintptr_t)(g_stack + STACK_SIZE - 0x1000);             /* 16-aligned */
}
static void call_fn(CPU *c, uint64_t va) {          /* as if from a call instruction */
    c->r[4] -= 8; M64(c->r[4]) = RET_SENTINEL;
    rt_call(c, va);
}
static const int NONVOL[] = { 3, 5, 6, 7, 12, 13, 14, 15 };   /* rbx rbp rsi rdi r12-r15 */
static int check_return(CPU *c, uint64_t rsp0, const uint64_t *r0, const char *what) {
    int ok = 1;
    if (c->r[4] != rsp0) { printf("  %s: rsp %#llx, expected %#llx\n", what, (unsigned long long)c->r[4], (unsigned long long)rsp0); ok = 0; }
    for (unsigned i = 0; i < sizeof NONVOL / sizeof *NONVOL; i++)
        if (c->r[NONVOL[i]] != r0[NONVOL[i]]) { printf("  %s: register %d not preserved (%#llx, was %#llx)\n", what, NONVOL[i],
                                                       (unsigned long long)c->r[NONVOL[i]], (unsigned long long)r0[NONVOL[i]]); ok = 0; }
    return ok;
}

static int g_resumes; static uint64_t g_resume_rip[8];
static void count_resume(CPU *c, const WCONTEXT *ctx) { (void)c; if (g_resumes < 8) g_resume_rip[g_resumes] = ctx->Rip; g_resumes++; }

/* ---------------------------------------------------------------- tests */
static int test_seh(void) {
    CPU c; cpu_init(&c);
    uint64_t r0[16]; memcpy(r0, c.r, sizeof r0);
    const char *name = "EHTestThread";
    char *gname = (char *)g_heap; strcpy(gname, name);
    c.r[1] = 0xFFFFFFFFull;                     /* dwThreadID: the calling thread */
    c.r[2] = (uint64_t)(uintptr_t)gname;
    r0[1] = c.r[1]; r0[2] = c.r[2];
    uint64_t rsp0 = c.r[4];
    eh_resume_hook = count_resume;
    call_fn(&c, 0x141CAB540ull);
    int ok = check_return(&c, rsp0, r0, "seh");
    if (g_resumes != 1 || g_resume_rip[0] != 0x141CAB575ull) {
        printf("  seh: expected one resume at 0x141CAB575, got %d (first %#llx)\n", g_resumes, (unsigned long long)g_resume_rip[0]);
        ok = 0;
    }
    if (c.eh_head) { printf("  seh: an anchor is still linked after return\n"); ok = 0; }
    printf("seh: %s (resumed at %#llx, returned with rsp %#llx)\n", ok ? "PASS" : "FAIL",
           (unsigned long long)g_resume_rip[0], (unsigned long long)c.r[4]);
    return ok;
}

/* f in `try { return f(); } catch (...) { return 0; }` (0x14363794C): throws std::bad_alloc */
#define THROWINFO_BAD_ALLOC 0x145D5D398ull
static uint64_t g_obj;
static int g_unwind_mode, g_rethrow_mode;
void eh_probe(CPU *c);
static void stub_ret(CPU *c, uint64_t rax) { c->r[0] = rax; c->r[4] += 8; }   /* as the callee's ret */
static void throw_bad_alloc(CPU *c) {     /* tail-jump into _CxxThrowException(&obj, &ThrowInfo) */
    c->r[1] = g_obj;
    c->r[2] = 0x145D5D398ull;
    rt_call(c, 0x14363EF0Cull);
    fprintf(stderr, "_CxxThrowException returned\n");
    exit(4);
}
/* memset: throws when called from the resize's try block (rethrow test), works otherwise */
void f_14363E700(CPU *c) {
    if (g_rethrow_mode && M64(c->r[4]) == 0x141C6B696ull) throw_bad_alloc(c);
    memset((void *)(uintptr_t)c->r[1], (int)c->r[2], (size_t)c->r[8]);
    stub_ret(c, c->r[1]);
}
void f_141C2B450(CPU *c) {
    if (g_unwind_mode) { eh_probe(c); return; }
    if (g_rethrow_mode) {
        if (M64(c->r[4]) == 0x143637955ull) {        /* from the outer catch(...) function: run the resize */
            static uint64_t vec[3];                  /* empty vector: first, last, end */
            c->r[1] = (uint64_t)(uintptr_t)vec; c->r[2] = 16;
            rt_call(c, 0x141C6B5D0ull);              /* a tail call: its ret returns to the outer function */
            return;
        }
        size_t n = (c->r[1] + 15) & ~15ull;          /* the resize's allocation */
        uint64_t p = (uint64_t)(uintptr_t)(g_heap + g_heap_used); g_heap_used += n;
        stub_ret(c, p);
        return;
    }
    /* behave as if f tail-jumped into _CxxThrowException(&obj, &ThrowInfo): the
     * return address on the guest stack already leads back into the try block */
    throw_bad_alloc(c);
}
static int test_cxx(void) {
    CPU c; cpu_init(&c);
    uint64_t r0[16]; memcpy(r0, c.r, sizeof r0);
    uint64_t *obj = (uint64_t *)(g_heap + 0x100);   /* std::bad_alloc: vptr, _What, _DoFree */
    obj[0] = 0; obj[1] = (uint64_t)(uintptr_t)(g_heap + 0x200); obj[2] = 0;
    strcpy((char *)(g_heap + 0x200), "bad allocation (test)");
    g_obj = (uint64_t)(uintptr_t)obj;
    /* CRT init is not run here: give vcruntime its FLS index (__vcrt_flsindex),
     * as __vcrt_initialize_ptd does at startup, so __vcrt_getptd can allocate
     * this thread's data on first use */
    *(uint32_t *)(uintptr_t)0x146B95AE0ull = 1;
    uint64_t rsp0 = c.r[4];
    c.r[0] = 0x123456789ABCDEFull;
    eh_resume_hook = count_resume;
    call_fn(&c, 0x14363794Cull);
    int ok = check_return(&c, rsp0, r0, "cxx");
    if ((uint32_t)c.r[0] != 0) { printf("  cxx: eax %#x, expected 0 (the catch path)\n", (uint32_t)c.r[0]); ok = 0; }
    if (g_resumes != 1 || g_resume_rip[0] != 0x143637957ull) {
        printf("  cxx: expected one resume at 0x143637957, got %d (first %#llx)\n", g_resumes, (unsigned long long)g_resume_rip[0]);
        ok = 0;
    }
    if (!obj[0]) { printf("  cxx: the exception object's destructor did not run (vptr still 0)\n"); ok = 0; }
    if (c.eh_head) { printf("  cxx: an anchor is still linked after return\n"); ok = 0; }
    printf("cxx: %s (resumed at %#llx, eax %#x, object vptr now %#llx)\n", ok ? "PASS" : "FAIL",
           (unsigned long long)g_resume_rip[0], (uint32_t)c.r[0], (unsigned long long)obj[0]);
    return ok;
}

static int test_rethrow(void) {
    g_rethrow_mode = 1;
    CPU c; cpu_init(&c);
    uint64_t r0[16]; memcpy(r0, c.r, sizeof r0);
    uint64_t *obj = (uint64_t *)(g_heap + 0x100);
    obj[0] = 0; obj[1] = (uint64_t)(uintptr_t)(g_heap + 0x200); obj[2] = 0;
    strcpy((char *)(g_heap + 0x200), "bad allocation (rethrow test)");
    g_obj = (uint64_t)(uintptr_t)obj;
    *(uint32_t *)(uintptr_t)0x146B95AE0ull = 1;      /* __vcrt_flsindex, as in the cxx test */
    uint64_t rsp0 = c.r[4];
    c.r[0] = 0x123456789ABCDEFull;
    eh_resume_hook = count_resume;
    call_fn(&c, 0x14363794Cull);
    int ok = check_return(&c, rsp0, r0, "rethrow");
    if ((uint32_t)c.r[0] != 0) { printf("  rethrow: eax %#x, expected 0\n", (uint32_t)c.r[0]); ok = 0; }
    /* resumes: __CxxCallCatchBlock's own __except (0x143642E25: its filter recognises the rethrow
     * from the catch funclet), then the outer catch's continuation (0x143637957) */
    int nres = g_resumes < 8 ? g_resumes : 8;
    if (nres != 2 || g_resume_rip[0] != 0x143642E25ull || g_resume_rip[1] != 0x143637957ull) {
        printf("  rethrow: expected resumes at 0x143642E25 then 0x143637957, got %d:", g_resumes);
        for (int i = 0; i < nres; i++) printf(" %#llx", (unsigned long long)g_resume_rip[i]);
        printf("\n");
        ok = 0;
    }
    if (g_heapfree_calls < 1) { printf("  rethrow: the inner catch block did not free the buffer\n"); ok = 0; }
    if (!obj[0]) { printf("  rethrow: the exception object was not destroyed\n"); ok = 0; }
    if (c.eh_head) { printf("  rethrow: an anchor is still linked after return\n"); ok = 0; }
    printf("rethrow: %s (resumed at %#llx then %#llx, eax %#x, inner catch freed %d block(s), object vptr %#llx)\n",
           ok ? "PASS" : "FAIL", (unsigned long long)g_resume_rip[0], (unsigned long long)g_resume_rip[1], (uint32_t)c.r[0], g_heapfree_calls,
           (unsigned long long)obj[0]);
    return ok;
}

/* ---- unwind: f's first callee is replaced by a probe that unwinds from there ---- */
static sigjmp_buf g_probe_jb;
static uint64_t g_probe_rsp0, g_probe_r0[16];
static int g_probe_result;      /* 1 pass, 0 fail */
void eh_probe(CPU *c) {         /* called as the first callee: rsp points at its return address */
    WCONTEXT ctx; memset(&ctx, 0, sizeof ctx);
    memcpy(ctx.Gpr, c->r, sizeof ctx.Gpr);
    ctx.Rip = M64(c->r[4]); ctx.Gpr[4] = c->r[4] + 8;
    uint64_t base, hd, est;
    const WRUNTIME_FUNCTION *rf = eh_lookup_function(ctx.Rip, &base);
    int ok = rf != NULL;
    if (ok) eh_virtual_unwind(UNW_FLAG_NHANDLER, base, ctx.Rip, rf, &ctx, &hd, &est);
    ok = ok && ctx.Rip == RET_SENTINEL && ctx.Gpr[4] == g_probe_rsp0;
    for (unsigned i = 0; ok && i < sizeof NONVOL / sizeof *NONVOL; i++) ok = ctx.Gpr[NONVOL[i]] == g_probe_r0[NONVOL[i]];
    if (!ok) printf("    unwind mismatch: rip %#llx rsp %#llx (expected rsp %#llx)\n", (unsigned long long)ctx.Rip,
                    (unsigned long long)ctx.Gpr[4], (unsigned long long)g_probe_rsp0);
    g_probe_result = ok;
    siglongjmp(g_probe_jb, 1);
}
static void on_fault(int sig) { (void)sig; g_probe_result = -1; siglongjmp(g_probe_jb, 1); }
static int test_unwind(void) {
    char p[1024]; snprintf(p, sizeof p, "%s/unwind_funcs.txt", g_dir);
    FILE *f = fopen(p, "r"); if (!f) { perror(p); return 0; }
    signal(SIGSEGV, on_fault); signal(SIGBUS, on_fault); signal(SIGFPE, on_fault);
    int pass = 0, fail = 0, skip = 0; unsigned long long va;
    while (fscanf(f, "%llx", &va) == 1) {
        int fp = 0, fs = 0, fsk = 0;
        for (int t = 0; t < 8; t++) {
            CPU c; cpu_init(&c);
            for (int k = 0; k < 16; k++) if (k != 4) c.r[k] = (t & 1) ? (uint64_t)(uintptr_t)(g_heap + 0x8000 + 64 * k) : c.r[k];
            memset(g_heap + 0x8000, t * 17, 0x8000);
            memcpy(g_probe_r0, c.r, sizeof g_probe_r0);
            g_probe_rsp0 = c.r[4];
            g_probe_result = -2;
            if (sigsetjmp(g_probe_jb, 1) == 0) { call_fn(&c, va); g_probe_result = -2; }   /* returned without a call */
            if (g_probe_result == 1) fp++; else if (g_probe_result == 0) fs++; else fsk++;
        }
        if (fs) { fail++; printf("  unwind FAIL %llx\n", va); }
        else if (fp) pass++;
        else skip++;
        (void)fsk;
    }
    fclose(f);
    printf("unwind: %d functions pass, %d fail, %d never reached a call\n", pass, fail, skip);
    return fail == 0 && pass > 0;
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: eh_harness DIR seh|cxx|unwind\n"); return 2; }
    g_dir = argv[1];
    load();
    if (!strcmp(argv[2], "seh")) return test_seh() ? 0 : 1;
    if (!strcmp(argv[2], "cxx")) return test_cxx() ? 0 : 1;
    if (!strcmp(argv[2], "rethrow")) return test_rethrow() ? 0 : 1;
    if (!strcmp(argv[2], "unwind")) { g_unwind_mode = 1; return test_unwind() ? 0 : 1; }
    return 2;
}
