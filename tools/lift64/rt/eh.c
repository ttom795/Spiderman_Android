/* Exceptions through lifted code: the Windows side (RaiseException, RtlUnwindEx,
 * RtlVirtualUnwind, ...) over the guest stack. See eh.h for the design and for
 * what the core must call. The algorithms follow Windows' documented x64
 * exception handling (and Wine's implementation of it); the differences are
 * where the guest calls handlers and how execution resumes:
 *
 *  - Handlers (language handlers, unwind handlers, the consolidate callback)
 *    run as guest code via rt_call, on the guest stack below the current frame,
 *    with a sentinel return address (EH_SENTINEL_*). A walk that reaches a
 *    sentinel continues from a CONTEXT the runtime stored above it: for a
 *    handler call, the context where the exception was raised (Windows would
 *    walk through RtlpExecuteHandlerForException, RtlDispatchException and
 *    RaiseException back to the thrower); for the consolidate callback, the
 *    target frame (Windows' RcConsolidateFrames machine frame).
 *  - Every structure guest code sees (EXCEPTION_RECORD, CONTEXT,
 *    DISPATCHER_CONTEXT) lives on the guest stack.
 *  - Resuming at a CONTEXT: the innermost exception anchor (x64.h) whose entry
 *    rsp is above the context's rsp is the frame that owns it. Load the context
 *    into CPU and _longjmp there; the lifted function reloads its
 *    registers and jumps to the label of ctx->Rip.
 * Thread safety: all state is per call (guest stack) except the image table,
 * which is filled before threads start.
 */
#include "eh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stddef.h>

_Static_assert(offsetof(WCONTEXT, ContextFlags) == 0x30, "CONTEXT layout");
_Static_assert(offsetof(WCONTEXT, EFlags) == 0x44, "CONTEXT layout");
_Static_assert(offsetof(WCONTEXT, Gpr) == 0x78, "CONTEXT layout");
_Static_assert(offsetof(WCONTEXT, Rip) == 0xF8, "CONTEXT layout");
_Static_assert(offsetof(WCONTEXT, FltSave) == 0x100, "CONTEXT layout");
_Static_assert(offsetof(WCONTEXT, Xmm) == 0x1A0, "CONTEXT layout");
_Static_assert(offsetof(WCONTEXT, VectorRegister) == 0x300, "CONTEXT layout");
_Static_assert(sizeof(WCONTEXT) == 0x4D0, "CONTEXT size");
_Static_assert(sizeof(WEXCEPTION_RECORD) == 0x98, "EXCEPTION_RECORD size");
_Static_assert(sizeof(WDISPATCHER_CONTEXT) == 0x50, "DISPATCHER_CONTEXT size");

#define RSP 4
#define CONTEXT_FULL_AMD64 0x10000Bu     /* CONTEXT_AMD64 | CONTROL | INTEGER | FLOATING_POINT */
#define SENT_MAGIC_H 0x4548484E444C5231ull   /* "1RLDNHHE": a handler call frame */
#define SENT_MAGIC_C 0x454843534C4E4331ull   /* a consolidate callback frame */
#define MAX_DEPTH 4096

/* ------------------------------------------------------------------ log */
static void log_default(const char *fmt, ...) {
    va_list a; va_start(a, fmt);
    fputs("[eh] ", stderr); vfprintf(stderr, fmt, a); fputc('\n', stderr);
    va_end(a);
}
static void (*elog)(const char *fmt, ...) = log_default;
void eh_set_log(void (*log)(const char *fmt, ...)) { elog = log ? log : log_default; }
static EhUnhandledHook g_unhandled;
void eh_set_unhandled_hook(EhUnhandledHook h) { g_unhandled = h; }
void (*eh_resume_hook)(CPU *c, const WCONTEXT *ctx);

/* --------------------------------------------------------------- images */
typedef struct { uint64_t base, size; const WRUNTIME_FUNCTION *pdata; uint32_t n; } EhImage;
static EhImage g_img[32];
static int g_nimg;

int eh_register_image(uint64_t base, uint64_t size) {
    const uint8_t *b = (const uint8_t *)(uintptr_t)base;
    if (b[0] != 'M' || b[1] != 'Z' || g_nimg >= 32) return -1;
    uint32_t pe = *(const uint32_t *)(b + 0x3C);
    const uint8_t *opt = b + pe + 24;
    if (*(const uint32_t *)(b + pe) != 0x4550 || *(const uint16_t *)opt != 0x20B) return -1;
    uint32_t ndirs = *(const uint32_t *)(opt + 108);
    uint32_t rva = 0, sz = 0;
    if (ndirs > 3) { rva = *(const uint32_t *)(opt + 112 + 24); sz = *(const uint32_t *)(opt + 112 + 28); }
    EhImage *im = &g_img[g_nimg];
    im->base = base; im->size = size;
    im->pdata = (const WRUNTIME_FUNCTION *)(uintptr_t)(base + rva);
    im->n = rva ? sz / sizeof(WRUNTIME_FUNCTION) : 0;
    /* entries are sorted by BeginAddress (the linker guarantees it); drop a zero tail */
    while (im->n && !im->pdata[im->n - 1].BeginAddress) im->n--;
    g_nimg++;
    elog("registered image %#llx (%u .pdata entries)", (unsigned long long)base, im->n);
    return 0;
}
static const EhImage *image_of(uint64_t pc) {
    for (int i = 0; i < g_nimg; i++)
        if (pc >= g_img[i].base && pc < g_img[i].base + g_img[i].size) return &g_img[i];
    return NULL;
}

/* The sentinels' "functions": recognised by address in eh_virtual_unwind. */
static const WRUNTIME_FUNCTION g_sentinel_rf[2] = { { 0x000, 0x010, 0 }, { 0x010, 0x020, 0 } };
#define SENTINEL_BASE (EH_SENTINEL_HANDLER & ~0xFFFull)

const WRUNTIME_FUNCTION *eh_lookup_function(uint64_t pc, uint64_t *image_base) {
    if (pc == EH_SENTINEL_HANDLER || pc == EH_SENTINEL_CONSOLIDATE) {
        if (image_base) *image_base = SENTINEL_BASE;
        return &g_sentinel_rf[pc == EH_SENTINEL_CONSOLIDATE];
    }
    const EhImage *im = image_of(pc);
    if (image_base) *image_base = im ? im->base : 0;
    if (!im || !im->n) return NULL;
    uint32_t rva = (uint32_t)(pc - im->base);
    uint32_t lo = 0, hi = im->n;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (rva < im->pdata[m].BeginAddress) hi = m;
        else if (rva >= im->pdata[m].EndAddress) lo = m + 1;
        else return &im->pdata[m];
    }
    return NULL;
}

/* ----------------------------------------------------------- unwinding */
enum { UWOP_PUSH_NONVOL, UWOP_ALLOC_LARGE, UWOP_ALLOC_SMALL, UWOP_SET_FPREG, UWOP_SAVE_NONVOL,
       UWOP_SAVE_NONVOL_FAR, UWOP_EPILOG, UWOP_SPARE, UWOP_SAVE_XMM128, UWOP_SAVE_XMM128_FAR,
       UWOP_PUSH_MACHFRAME };

static int opcode_slots(uint8_t op) {
    switch (op & 15) {
    case UWOP_ALLOC_LARGE: return 2 + ((op >> 4) != 0);
    case UWOP_SAVE_NONVOL: case UWOP_SAVE_XMM128: case UWOP_EPILOG: return 2;
    case UWOP_SAVE_NONVOL_FAR: case UWOP_SAVE_XMM128_FAR: return 3;
    default: return 1;
    }
}
#define U8(a)  (*(const uint8_t *)(uintptr_t)(a))
#define U16(a) (*(const uint16_t *)(uintptr_t)(a))
#define U32(a) (*(const uint32_t *)(uintptr_t)(a))
#define G64(a) (*(const uint64_t *)(uintptr_t)(a))

/* Wine's is_inside_epilog: the bytes at pc are an epilog (add/lea rsp, pops, ret/jmp-in-function). */
static int inside_epilog(uint64_t pc, uint64_t base, const WRUNTIME_FUNCTION *rf) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)pc;
    if ((p[0] & 0xF8) == 0x48) {
        switch (p[1]) {
        case 0x81: if (p[0] == 0x48 && p[2] == 0xC4) { p += 7; break; } return 0;
        case 0x83: if (p[0] == 0x48 && p[2] == 0xC4) { p += 4; break; } return 0;
        case 0x8D:
            if (p[0] & 0x06) return 0;
            if (((p[2] >> 3) & 7) != 4) return 0;
            if ((p[2] & 7) == 4) return 0;
            if ((p[2] >> 6) == 1) { p += 4; break; }
            if ((p[2] >> 6) == 2) { p += 7; break; }
            return 0;
        }
    }
    for (int guard = 0; guard < 64; guard++) {
        if ((*p & 0xF0) == 0x40) p++;
        switch (*p) {
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            p++; continue;
        case 0xC2: case 0xC3: return 1;
        case 0xE9: {
            p += 5 + *(const int32_t *)(p + 1);
            uint64_t r = (uint64_t)(uintptr_t)p - base;
            if (r >= rf->BeginAddress && r < rf->EndAddress) continue;
            return 0;
        }
        case 0xEB: {
            p += 2 + (int8_t)p[1];
            uint64_t r = (uint64_t)(uintptr_t)p - base;
            if (r >= rf->BeginAddress && r < rf->EndAddress) continue;
            return 0;
        }
        case 0xF3: return p[1] == 0xC3;
        }
        return 0;
    }
    return 0;
}
static void interpret_epilog(uint64_t pc, WCONTEXT *ctx) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)pc;
    for (int guard = 0; guard < 64; guard++) {
        uint8_t rex = 0;
        if ((*p & 0xF0) == 0x40) rex = *p++ & 0x0F;
        switch (*p) {
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            ctx->Gpr[*p - 0x58 + (rex & 1) * 8] = G64(WCTX_RSP(ctx));
            WCTX_RSP(ctx) += 8; p++; continue;
        case 0x81: WCTX_RSP(ctx) += *(const int32_t *)(p + 2); p += 6; continue;
        case 0x83: WCTX_RSP(ctx) += (int8_t)p[2]; p += 3; continue;
        case 0x8D:
            if ((p[1] >> 6) == 1) { WCTX_RSP(ctx) = ctx->Gpr[(p[1] & 7) + (rex & 1) * 8] + (int8_t)p[2]; p += 3; }
            else { WCTX_RSP(ctx) = ctx->Gpr[(p[1] & 7) + (rex & 1) * 8] + *(const int32_t *)(p + 2); p += 6; }
            continue;
        case 0xC2: ctx->Rip = G64(WCTX_RSP(ctx)); WCTX_RSP(ctx) += 8 + *(const uint16_t *)(p + 1); return;
        case 0xC3: case 0xF3: ctx->Rip = G64(WCTX_RSP(ctx)); WCTX_RSP(ctx) += 8; return;
        case 0xE9: p += 5 + *(const int32_t *)(p + 1); continue;
        case 0xEB: p += 2 + (int8_t)p[1]; continue;
        }
        return;
    }
}

/* What a sentinel frame unwinds to (see the file comment). */
typedef struct { uint64_t magic; uint64_t raise_ctx; uint64_t establisher; } EhCallInfo;
static int sentinel_unwind(uint64_t pc, WCONTEXT *ctx, uint64_t *establisher) {
    if (pc != EH_SENTINEL_HANDLER && pc != EH_SENTINEL_CONSOLIDATE) return 0;
    uint64_t rsp = WCTX_RSP(ctx);          /* just above the sentinel return address */
    uint64_t magic = G64(rsp + 0x20), info = G64(rsp + 0x28);
    if (establisher) *establisher = rsp;
    if (pc == EH_SENTINEL_HANDLER && magic == SENT_MAGIC_H)
        *ctx = *(const WCONTEXT *)(uintptr_t)((const EhCallInfo *)(uintptr_t)info)->raise_ctx;
    else if (pc == EH_SENTINEL_CONSOLIDATE && magic == SENT_MAGIC_C)
        *ctx = *(const WCONTEXT *)(uintptr_t)info;
    else {
        elog("corrupt sentinel frame at rsp %#llx", (unsigned long long)rsp);
        ctx->Rip = 0;
    }
    return 1;
}

uint64_t eh_virtual_unwind(int type, uint64_t base, uint64_t pc, const WRUNTIME_FUNCTION *rf, WCONTEXT *ctx,
                           uint64_t *handler_data, uint64_t *establisher) {
    if (handler_data) *handler_data = 0;
    if (rf == &g_sentinel_rf[0] || rf == &g_sentinel_rf[1] || pc == EH_SENTINEL_HANDLER || pc == EH_SENTINEL_CONSOLIDATE) {
        uint64_t e = 0;
        sentinel_unwind(pc, ctx, &e);
        if (establisher) *establisher = e;
        return 0;
    }
    uint64_t frame = WCTX_RSP(ctx), est = frame;
    int mach_frame = 0;
    uint32_t prolog_offset = ~0u;
    uint64_t info = 0;
    for (int chain = 0; chain < 32; chain++) {
        info = base + rf->UnwindData;
        uint8_t ver = U8(info) & 7, flags = U8(info) >> 3, prolog = U8(info + 1), count = U8(info + 2);
        uint8_t freg = U8(info + 3) & 15, foff = U8(info + 3) >> 4;
        if (ver != 1 && ver != 2) { elog("unwind info version %u at %#llx", ver, (unsigned long long)info); return 0; }
        if (freg) frame = ctx->Gpr[freg] - (uint64_t)foff * 16;
        if (pc >= base + rf->BeginAddress && pc < base + rf->BeginAddress + prolog) {
            prolog_offset = (uint32_t)(pc - base - rf->BeginAddress);
        } else {
            prolog_offset = ~0u;
            if (count && chain == 0 && inside_epilog(pc, base, rf)) {
                interpret_epilog(pc, ctx);
                if (establisher) *establisher = frame;
                return 0;
            }
        }
        for (uint32_t i = 0; i < count; i += opcode_slots(U8(info + 4 + 2 * i + 1))) {
            uint64_t slot = info + 4 + 2 * i;
            uint8_t off = U8(slot), op = U8(slot + 1) & 15, oi = U8(slot + 1) >> 4;
            if (prolog_offset < off) continue;
            uint64_t a;
            switch (op) {
            case UWOP_PUSH_NONVOL: ctx->Gpr[oi] = G64(WCTX_RSP(ctx)); WCTX_RSP(ctx) += 8; break;
            case UWOP_ALLOC_LARGE: WCTX_RSP(ctx) += oi ? U32(slot + 2) : (uint64_t)U16(slot + 2) * 8; break;
            case UWOP_ALLOC_SMALL: WCTX_RSP(ctx) += (uint64_t)(oi + 1) * 8; break;
            case UWOP_SET_FPREG: WCTX_RSP(ctx) = est = frame; break;
            case UWOP_SAVE_NONVOL: a = frame + (uint64_t)U16(slot + 2) * 8; ctx->Gpr[oi] = G64(a); break;
            case UWOP_SAVE_NONVOL_FAR: a = frame + U32(slot + 2); ctx->Gpr[oi] = G64(a); break;
            case UWOP_SAVE_XMM128: a = frame + (uint64_t)U16(slot + 2) * 16; memcpy(&ctx->Xmm[oi], (const void *)(uintptr_t)a, 16); break;
            case UWOP_SAVE_XMM128_FAR: a = frame + U32(slot + 2); memcpy(&ctx->Xmm[oi], (const void *)(uintptr_t)a, 16); break;
            case UWOP_PUSH_MACHFRAME:
                if (oi) WCTX_RSP(ctx) += 8;
                ctx->Rip = G64(WCTX_RSP(ctx));
                ctx->SegCs = (uint16_t)G64(WCTX_RSP(ctx) + 8);
                ctx->EFlags = (uint32_t)G64(WCTX_RSP(ctx) + 16);
                WCTX_RSP(ctx) = G64(WCTX_RSP(ctx) + 24);
                mach_frame = 1;
                break;
            case UWOP_EPILOG: if (ver == 2) break; /* fallthrough */
            default: elog("unknown unwind code %u at %#llx", op, (unsigned long long)slot); break;
            }
        }
        if (!(flags & UNW_FLAG_CHAININFO)) break;
        rf = (const WRUNTIME_FUNCTION *)(uintptr_t)(info + 4 + 2 * ((count + 1) & ~1u));
    }
    if (!mach_frame) { ctx->Rip = G64(WCTX_RSP(ctx)); WCTX_RSP(ctx) += 8; }
    if (establisher) *establisher = est;
    uint8_t flags = U8(info) >> 3, count = U8(info + 2);
    if (!(flags & type & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER))) return 0;
    if (prolog_offset != ~0u) return 0;
    uint64_t h = info + 4 + 2 * ((count + 1) & ~1u);
    if (handler_data) *handler_data = h + 4;
    return base + U32(h);
}

/* One frame up, as the dispatcher sees it (pdata, leaf, or sentinel). 0 when the walk must stop. */
static int step_frame(WCONTEXT *ctx, int type, uint64_t *base, const WRUNTIME_FUNCTION **rf, uint64_t *handler,
                      uint64_t *hdata, uint64_t *est) {
    uint64_t pc = ctx->Rip;
    *handler = *hdata = 0; *base = 0;
    if (!pc) return 0;
    if (pc == EH_SENTINEL_HANDLER || pc == EH_SENTINEL_CONSOLIDATE) {
        *rf = eh_lookup_function(pc, base);
        sentinel_unwind(pc, ctx, est);
        return ctx->Rip != 0;
    }
    *rf = eh_lookup_function(pc, base);
    if (*rf) {
        *handler = eh_virtual_unwind(type, *base, pc, *rf, ctx, hdata, est);
        return 1;
    }
    if (!image_of(pc)) return 0;          /* not guest code: the bottom of the guest stack */
    *est = WCTX_RSP(ctx);                 /* a leaf function: the return address is at rsp */
    ctx->Rip = G64(WCTX_RSP(ctx));
    WCTX_RSP(ctx) += 8;
    return 1;
}

/* ------------------------------------------------------- CPU <-> CONTEXT */
static uint32_t eflags_of(CPU *c) {
    return 0x202u | (c->f.cf ? 1u : 0) | (c->f.pf ? 4u : 0) | (c->f.zf ? 0x40u : 0) | (c->f.sf ? 0x80u : 0) |
           (c->df ? 0x400u : 0) | (c->f.of ? 0x800u : 0);
}
/* the context of the caller of a shim: rsp points at the return address */
static void ctx_from_caller(CPU *c, WCONTEXT *ctx) {
    memset(ctx, 0, sizeof *ctx);
    ctx->ContextFlags = CONTEXT_FULL_AMD64;
    memcpy(ctx->Gpr, c->r, sizeof ctx->Gpr);
    ctx->Rip = G64(c->r[RSP]);
    WCTX_RSP(ctx) = c->r[RSP] + 8;
    ctx->MxCsr = c->mxcsr;
    memcpy(ctx->FltSave + 0x18, &c->mxcsr, 4);
    memcpy(ctx->Xmm, c->xmm, sizeof ctx->Xmm);
    ctx->EFlags = eflags_of(c);
    ctx->SegCs = 0x33; ctx->SegDs = ctx->SegEs = ctx->SegSs = 0x2B; ctx->SegFs = 0x53; ctx->SegGs = 0x2B;
}
static void ctx_to_cpu(const WCONTEXT *ctx, CPU *c) {
    memcpy(c->r, ctx->Gpr, sizeof c->r);
    memcpy(c->xmm, ctx->Xmm, sizeof c->xmm);
    if (ctx->MxCsr) c->mxcsr = ctx->MxCsr;
    uint32_t e = ctx->EFlags;
    c->f.cf = e & 1; c->f.pf = (e >> 2) & 1; c->f.zf = (e >> 6) & 1; c->f.sf = (e >> 7) & 1; c->f.of = (e >> 11) & 1;
    c->df = (e >> 10) & 1;
}

/* --------------------------------------------------- guest stack, calls */
typedef struct { uint64_t sp; } GStack;
static void *galloc(GStack *g, size_t n) {
    g->sp = (g->sp - n) & ~15ull;
    void *p = (void *)(uintptr_t)g->sp;
    memset(p, 0, n);
    return p;
}
/* Call guest code fn(a1..a4) below g->sp; ret is the (sentinel) return address,
 * with magic/info stored above it for the unwinder. Registers are preserved. */
static uint64_t guest_call(CPU *c, uint64_t sp, uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                           uint64_t ret, uint64_t magic, uint64_t info) {
    uint64_t save[16]; memcpy(save, c->r, sizeof save);
    Flags sf = c->f; uint32_t sdf = c->df;
    uint64_t R = (sp & ~15ull) - 0x48;              /* entry rsp = 8 mod 16, as after a call */
    *(uint64_t *)(uintptr_t)R = ret;
    *(uint64_t *)(uintptr_t)(R + 0x28) = magic;
    *(uint64_t *)(uintptr_t)(R + 0x30) = info;
    c->r[RSP] = R; c->r[1] = a1; c->r[2] = a2; c->r[8] = a3; c->r[9] = a4; c->df = 0;
    rt_call(c, fn);
    uint64_t rax = c->r[0];
    memcpy(c->r, save, sizeof save); c->f = sf; c->df = sdf;
    return rax;
}

static void stack_bounds(CPU *c, uint64_t *lo, uint64_t *hi) {
    *lo = 0; *hi = ~0ull;
    if (c->gs_base) {
        uint64_t b = G64(c->gs_base + 8), l = G64(c->gs_base + 0x10);
        if (b > l) { *hi = b; *lo = l; }
    }
}

/* ------------------------------------------------------------- resume */
static int has_target(const EHAnchor *a, uint64_t rip) {
    for (uint32_t i = 0; i < a->ntargets; i++) if (a->targets[i] == rip) return 1;
    return 0;
}
static void __attribute__((noreturn)) resume(CPU *c, const WCONTEXT *ctx) {
    if (eh_resume_hook) eh_resume_hook(c, ctx);
    EHAnchor *a = c->eh_head;
    while (a && !(a->entry_rsp > WCTX_RSP(ctx))) a = a->prev;
    if (!a || !has_target(a, ctx->Rip)) {
        elog("cannot resume at %#llx (rsp %#llx): %s", (unsigned long long)ctx->Rip, (unsigned long long)WCTX_RSP(ctx),
             a ? "the owning frame's function has no label there" : "no anchored frame owns that rsp");
        if (a) elog("  innermost candidate frame: function %#llx, entry rsp %#llx", (unsigned long long)a->func,
                    (unsigned long long)a->entry_rsp);
        rt_trap(c, ctx->Rip, "exception resume target not reachable");
    }
    ctx_to_cpu(ctx, c);
    c->eh_rip = ctx->Rip;
    c->eh_head = a;
    _longjmp(a->jb, 1);
}

/* RtlRestoreContext: consolidate callback / longjmp buffer, then resume. */
static void __attribute__((noreturn)) restore_context(CPU *c, GStack *g, WCONTEXT *ctx, WEXCEPTION_RECORD *rec) {
    if (rec && rec->ExceptionCode == STATUS_UNWIND_CONSOLIDATE && rec->NumberParameters >= 1) {
        WCONTEXT *tctx = galloc(g, sizeof *tctx);
        *tctx = *ctx;                                   /* the callback's frame unwinds to the target frame */
        ctx->Rip = guest_call(c, g->sp, rec->ExceptionInformation[0], (uint64_t)(uintptr_t)rec, 0, 0, 0,
                              EH_SENTINEL_CONSOLIDATE, SENT_MAGIC_C, (uint64_t)(uintptr_t)tctx);
    } else if (rec && rec->ExceptionCode == STATUS_LONGJUMP && rec->NumberParameters >= 1) {
        uint64_t jb = rec->ExceptionInformation[0];     /* _JUMP_BUFFER */
        static const int regs[] = { 3, 4, 5, 6, 7, 12, 13, 14, 15 };
        for (int i = 0; i < 9; i++) ctx->Gpr[regs[i]] = G64(jb + 8 + 8 * i);
        ctx->Rip = G64(jb + 0x50);
        ctx->MxCsr = U32(jb + 0x58);
        for (int i = 0; i < 10; i++) memcpy(&ctx->Xmm[6 + i], (const void *)(uintptr_t)(jb + 0x60 + 16 * i), 16);
    }
    resume(c, ctx);
}

/* ---------------------------------------------------- dispatch (phase 1) */
static void log_exception(const WEXCEPTION_RECORD *rec, const char *what) {
    elog("%s: code %#x flags %#x at %#llx (%u params: %#llx %#llx %#llx %#llx)", what, rec->ExceptionCode,
         rec->ExceptionFlags, (unsigned long long)rec->ExceptionAddress, rec->NumberParameters,
         (unsigned long long)rec->ExceptionInformation[0], (unsigned long long)rec->ExceptionInformation[1],
         (unsigned long long)rec->ExceptionInformation[2], (unsigned long long)rec->ExceptionInformation[3]);
    if (rec->ExceptionCode == 0xE06D7363u && rec->NumberParameters >= 4) {   /* C++: name the thrown type */
        uint64_t ti = rec->ExceptionInformation[2], ib = rec->ExceptionInformation[3];
        const EhImage *im = image_of(ti);
        if (im && ib == im->base) {
            uint32_t cta = U32(ti + 12);
            if (cta && cta < im->size && (int32_t)U32(ib + cta) > 0) {
                uint32_t ct = U32(ib + cta + 4), td = ct && ct < im->size ? U32(ib + ct + 4) : 0;
                if (td && td < im->size) elog("  C++ exception of type %.120s", (const char *)(uintptr_t)(ib + td + 16));
            }
        }
    }
}

/* 0: a handler returned ExceptionContinueExecution (orig holds where); -1: unhandled */
static int dispatch(CPU *c, GStack *g, WEXCEPTION_RECORD *rec, WCONTEXT *orig) {
    WCONTEXT *ctx = galloc(g, sizeof *ctx);
    WDISPATCHER_CONTEXT *dc = galloc(g, sizeof *dc);
    EhCallInfo *ci = galloc(g, sizeof *ci);
    *ctx = *orig;
    uint64_t lo, hi, nested_frame = 0;
    stack_bounds(c, &lo, &hi);
    for (int depth = 0; depth < MAX_DEPTH; depth++) {
        uint64_t pc = ctx->Rip, base, handler, hdata, est = 0;
        const WRUNTIME_FUNCTION *rf = NULL;
        if (pc == EH_SENTINEL_HANDLER) rec->ExceptionFlags |= EH_NESTED_CALL;   /* raised inside a handler */
        if (!step_frame(ctx, UNW_FLAG_EHANDLER, &base, &rf, &handler, &hdata, &est)) break;
        if ((est & 7) || est < lo || est > hi) { rec->ExceptionFlags |= EH_STACK_INVALID; break; }
        if (handler) {
            dc->ControlPc = pc; dc->ImageBase = base; dc->FunctionEntry = (uint64_t)(uintptr_t)rf;
            dc->EstablisherFrame = est; dc->TargetIp = 0; dc->ContextRecord = (uint64_t)(uintptr_t)ctx;
            dc->LanguageHandler = handler; dc->HandlerData = hdata; dc->HistoryTable = 0; dc->ScopeIndex = 0;
            ci->magic = SENT_MAGIC_H; ci->raise_ctx = (uint64_t)(uintptr_t)orig; ci->establisher = est;
            uint64_t disp = guest_call(c, g->sp, handler, (uint64_t)(uintptr_t)rec, est, (uint64_t)(uintptr_t)orig,
                                       (uint64_t)(uintptr_t)dc, EH_SENTINEL_HANDLER, SENT_MAGIC_H, (uint64_t)(uintptr_t)ci);
            switch ((uint32_t)disp) {
            case ExceptionContinueExecution:
                if (rec->ExceptionFlags & EH_NONCONTINUABLE) {
                    log_exception(rec, "a handler tried to continue a noncontinuable exception");
                    rt_trap(c, rec->ExceptionAddress, "STATUS_NONCONTINUABLE_EXCEPTION");
                }
                return 0;
            case ExceptionContinueSearch: break;
            case ExceptionNestedException:
                rec->ExceptionFlags |= EH_NESTED_CALL;
                if (est > nested_frame) nested_frame = est;
                break;
            case ExceptionCollidedUnwind: break;   /* only the runtime's own frames return this */
            default:
                log_exception(rec, "invalid disposition from a handler");
                rt_trap(c, handler, "STATUS_INVALID_DISPOSITION");
            }
        }
        if (nested_frame && est == nested_frame) { rec->ExceptionFlags &= ~EH_NESTED_CALL; nested_frame = 0; }
        if (WCTX_RSP(ctx) >= hi) break;
    }
    return -1;
}

void eh_raise(CPU *c, uint32_t code, uint32_t flags, uint32_t nparams, const uint64_t *params) {
    GStack g = { c->r[RSP] - 8 };
    WEXCEPTION_RECORD *rec = galloc(&g, sizeof *rec);
    WCONTEXT *ctx = galloc(&g, sizeof *ctx);
    ctx_from_caller(c, ctx);
    rec->ExceptionCode = code;
    rec->ExceptionFlags = flags & EH_NONCONTINUABLE;
    rec->ExceptionAddress = ctx->Rip;
    rec->NumberParameters = nparams > 15 ? 15 : nparams;
    for (uint32_t i = 0; i < rec->NumberParameters; i++) rec->ExceptionInformation[i] = params ? params[i] : 0;
    uint64_t ret_rip = ctx->Rip, ret_rsp = WCTX_RSP(ctx);
    int r = dispatch(c, &g, rec, ctx);
    if (r != 0 && g_unhandled && g_unhandled(c, rec, ctx)) r = 0;
    if (r == 0) {
        if (ctx->Rip == ret_rip && WCTX_RSP(ctx) == ret_rsp) {   /* continue right after the RaiseException call */
            ctx_to_cpu(ctx, c);
            c->r[RSP] = ret_rsp - 8;                               /* the core pops the return address */
            return;
        }
        resume(c, ctx);
    }
    log_exception(rec, "unhandled exception");
    rt_trap(c, rec->ExceptionAddress, "unhandled guest exception");
}

/* ------------------------------------------------------ unwind (phase 2) */
static void __attribute__((noreturn)) unwind_ex(CPU *c, uint64_t end_frame, uint64_t target_ip,
                                                WEXCEPTION_RECORD *rec, uint64_t retval) {
    GStack g = { c->r[RSP] - 8 };
    WCONTEXT *ctx = galloc(&g, sizeof *ctx), *nctx = galloc(&g, sizeof *nctx);
    WDISPATCHER_CONTEXT *dc = galloc(&g, sizeof *dc);
    EhCallInfo *ci = galloc(&g, sizeof *ci);
    ctx_from_caller(c, ctx);                       /* the frame that called RtlUnwindEx */
    if (!rec) {
        rec = galloc(&g, sizeof *rec);
        rec->ExceptionCode = STATUS_UNWIND;
        rec->ExceptionAddress = ctx->Rip;
    }
    rec->ExceptionFlags |= EH_UNWINDING | (end_frame ? 0 : EH_EXIT_UNWIND);
    uint64_t lo, hi;
    stack_bounds(c, &lo, &hi);
    int depth;
    for (depth = 0; depth < MAX_DEPTH; depth++) {
        uint64_t pc = ctx->Rip, base, handler, hdata, est = 0;
        const WRUNTIME_FUNCTION *rf = NULL;
        *nctx = *ctx;
        if (!step_frame(nctx, UNW_FLAG_UHANDLER, &base, &rf, &handler, &hdata, &est)) {
            if (end_frame) { elog("unwind to frame %#llx ran off the stack", (unsigned long long)end_frame);
                             rt_trap(c, target_ip, "STATUS_INVALID_UNWIND_TARGET"); }
            break;
        }
        if ((est & 7) || est < lo || est > hi) { rec->ExceptionFlags |= EH_STACK_INVALID; break; }
        if (handler) {
            if (end_frame && est > end_frame) {
                elog("unwind passed its target frame %#llx (at %#llx)", (unsigned long long)end_frame, (unsigned long long)est);
                rt_trap(c, target_ip, "STATUS_INVALID_UNWIND_TARGET");
            }
            if (est == end_frame) rec->ExceptionFlags |= EH_TARGET_UNWIND;
            dc->ControlPc = pc; dc->ImageBase = base; dc->FunctionEntry = (uint64_t)(uintptr_t)rf;
            dc->EstablisherFrame = est; dc->TargetIp = target_ip; dc->ContextRecord = (uint64_t)(uintptr_t)ctx;
            dc->LanguageHandler = handler; dc->HandlerData = hdata; dc->HistoryTable = 0; dc->ScopeIndex = 0;
            ci->magic = SENT_MAGIC_H; ci->raise_ctx = (uint64_t)(uintptr_t)ctx; ci->establisher = est;
            guest_call(c, g.sp, handler, (uint64_t)(uintptr_t)rec, est, (uint64_t)(uintptr_t)ctx,
                       (uint64_t)(uintptr_t)dc, EH_SENTINEL_HANDLER, SENT_MAGIC_H, (uint64_t)(uintptr_t)ci);
            rec->ExceptionFlags &= ~EH_COLLIDED_UNWIND;
        }
        if (est == end_frame) break;
        *ctx = *nctx;
        if (WCTX_RSP(ctx) >= hi) break;
    }
    if (!end_frame) {                               /* exit unwind: nothing to resume */
        elog("exit unwind finished");
        rt_trap(c, ctx->Rip, "exit unwind");
    }
    if (rec->ExceptionCode != STATUS_UNWIND_CONSOLIDATE) ctx->Rip = target_ip;
    ctx->Gpr[0] = retval;
    restore_context(c, &g, ctx, rec);
}

/* ------------------------------------------------------------- shims */
#define ARG(n) (*(uint64_t *)(uintptr_t)(c->r[RSP] + 8 * (n)))   /* n >= 5: stack args (n*8 above the return address) */

static void s_RaiseException(CPU *c) {
    uint32_t n = (uint32_t)c->r[8];
    uint64_t args = c->r[9], p[15] = { 0 };
    if (n > 15) n = 15;
    for (uint32_t i = 0; i < n && args; i++) p[i] = G64(args + 8 * i);
    eh_raise(c, (uint32_t)c->r[1], (uint32_t)c->r[2], n, p);
}
static void s_RtlUnwindEx(CPU *c) { unwind_ex(c, c->r[1], c->r[2], (WEXCEPTION_RECORD *)(uintptr_t)c->r[8], c->r[9]); }
static void s_RtlUnwind(CPU *c) { unwind_ex(c, c->r[1], c->r[2], (WEXCEPTION_RECORD *)(uintptr_t)c->r[8], c->r[9]); }
static void s_RtlCaptureContext(CPU *c) { ctx_from_caller(c, (WCONTEXT *)(uintptr_t)c->r[1]); }
static void s_RtlRestoreContext(CPU *c) {
    GStack g = { c->r[RSP] - 8 };
    WCONTEXT *ctx = galloc(&g, sizeof *ctx);
    *ctx = *(WCONTEXT *)(uintptr_t)c->r[1];
    restore_context(c, &g, ctx, (WEXCEPTION_RECORD *)(uintptr_t)c->r[2]);
}
static void s_RtlLookupFunctionEntry(CPU *c) {
    uint64_t base = 0;
    const WRUNTIME_FUNCTION *rf = eh_lookup_function(c->r[1], &base);
    if (c->r[2]) *(uint64_t *)(uintptr_t)c->r[2] = base;
    c->r[0] = (uint64_t)(uintptr_t)rf;
}
static void s_RtlVirtualUnwind(CPU *c) {
    uint64_t hd = 0, est = 0;
    uint64_t h = eh_virtual_unwind((int)c->r[1], c->r[2], c->r[8], (const WRUNTIME_FUNCTION *)(uintptr_t)c->r[9],
                                   (WCONTEXT *)(uintptr_t)ARG(5), &hd, &est);
    if (ARG(6)) *(uint64_t *)(uintptr_t)ARG(6) = hd;
    if (ARG(7)) *(uint64_t *)(uintptr_t)ARG(7) = est;
    c->r[0] = h;
}
static void s_RtlPcToFileHeader(CPU *c) {
    const EhImage *im = image_of(c->r[1]);
    uint64_t b = im ? im->base : 0;
    if (c->r[2]) *(uint64_t *)(uintptr_t)c->r[2] = b;
    c->r[0] = b;
}
static void s_RtlCaptureStackBackTrace(CPU *c) {
    uint32_t skip = (uint32_t)c->r[1], count = (uint32_t)c->r[2];
    uint64_t out = c->r[8], hashp = c->r[9], hash = 0;
    WCONTEXT ctx; ctx_from_caller(c, &ctx);
    uint32_t n = 0;
    for (uint32_t i = 0; n < count && i < MAX_DEPTH; i++) {
        if (i >= skip) { *(uint64_t *)(uintptr_t)(out + 8 * n++) = ctx.Rip; hash += ctx.Rip; }
        uint64_t base, h, hd, est; const WRUNTIME_FUNCTION *rf;
        if (!step_frame(&ctx, UNW_FLAG_NHANDLER, &base, &rf, &h, &hd, &est)) break;
    }
    if (hashp) *(uint32_t *)(uintptr_t)hashp = (uint32_t)hash;
    c->r[0] = n;
}

const EhShim eh_shims[] = {
    { "KERNEL32.dll", "RaiseException", s_RaiseException },
    { "KERNEL32.dll", "RtlUnwindEx", s_RtlUnwindEx },
    { "KERNEL32.dll", "RtlUnwind", s_RtlUnwind },
    { "KERNEL32.dll", "RtlCaptureContext", s_RtlCaptureContext },
    { "KERNEL32.dll", "RtlRestoreContext", s_RtlRestoreContext },
    { "KERNEL32.dll", "RtlLookupFunctionEntry", s_RtlLookupFunctionEntry },
    { "KERNEL32.dll", "RtlVirtualUnwind", s_RtlVirtualUnwind },
    { "KERNEL32.dll", "RtlPcToFileHeader", s_RtlPcToFileHeader },
    { "KERNEL32.dll", "RtlCaptureStackBackTrace", s_RtlCaptureStackBackTrace },
    { "ntdll.dll", "RtlUnwindEx", s_RtlUnwindEx },
    { "ntdll.dll", "RtlUnwind", s_RtlUnwind },
    { "ntdll.dll", "RtlCaptureContext", s_RtlCaptureContext },
    { "ntdll.dll", "RtlRestoreContext", s_RtlRestoreContext },
    { "ntdll.dll", "RtlLookupFunctionEntry", s_RtlLookupFunctionEntry },
    { "ntdll.dll", "RtlVirtualUnwind", s_RtlVirtualUnwind },
    { "ntdll.dll", "RtlPcToFileHeader", s_RtlPcToFileHeader },
    { "ntdll.dll", "RtlCaptureStackBackTrace", s_RtlCaptureStackBackTrace },
    { NULL, NULL, NULL }
};
