/* Exceptions through lifted code: interface (tools/lift64/rt/eh.c).
 *
 * The game's own exception code is lifted and runs unchanged: _CxxThrowException,
 * __CxxFrameHandler3/4, __C_specific_handler, __GSHandlerCheck*, the catch and
 * __finally funclets. This module is the part Windows supplies underneath them:
 * RaiseException, RtlUnwindEx, RtlUnwind, RtlVirtualUnwind,
 * RtlLookupFunctionEntry, RtlCaptureContext, RtlRestoreContext,
 * RtlPcToFileHeader and RtlCaptureStackBackTrace. They walk the GUEST stack
 * with the images' own .pdata / UNWIND_INFO, and call handlers as guest code
 * (rt_call). Execution resumes at a catch continuation or an __except block
 * through the exception anchors the lifter puts in those functions (x64.h
 * EHAnchor): the runtime loads the target CONTEXT into CPU and longjmps into the
 * function's host frame, discarding every host frame in between.
 *
 * What the core must do:
 *   1. After mapping each PE image (the exe, and DLLs ported later):
 *          eh_register_image(base, size);
 *      (reads the exception directory from the mapped headers).
 *   2. Register the shims: every function in eh_shims[] takes (CPU *c), reads its
 *      Win64 arguments from c->r / the guest stack itself and leaves the result in
 *      c->r[0], i.e. rt64_register_shims_ex((const W64Shim *)eh_shims,
 *      RT64_PRIO_REAL, W64_FLOAT_ARGS). EhShim has W64Shim's layout. The core pops
 *      the return address afterwards, as for every shim.
 *   3. Fill the TEB's NT_TIB StackBase/StackLimit (gs:[8], gs:[0x10]): the stack
 *      walk stops at StackBase.
 *   4. Optionally: eh_set_unhandled_hook (UnhandledExceptionFilter / the
 *      SetUnhandledExceptionFilter callback, VEH) and eh_set_log.
 * Lifted functions never call this module directly: only through the imports.
 */
#pragma once
#include "../x64.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Windows x64 structures (winnt.h layouts) ---- */
typedef struct { uint64_t Low; int64_t High; } M128A;

typedef struct __attribute__((aligned(16))) WCONTEXT {
    uint64_t P1Home, P2Home, P3Home, P4Home, P5Home, P6Home;   /* 0x00 */
    uint32_t ContextFlags, MxCsr;                              /* 0x30 */
    uint16_t SegCs, SegDs, SegEs, SegFs, SegGs, SegSs;         /* 0x38 */
    uint32_t EFlags;                                           /* 0x44 */
    uint64_t Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;                     /* 0x48 */
    uint64_t Gpr[16];                                          /* 0x78: Rax Rcx Rdx Rbx Rsp Rbp Rsi Rdi R8..R15 */
    uint64_t Rip;                                              /* 0xF8 */
    union {                                                    /* 0x100: XMM_SAVE_AREA32 */
        uint8_t FltSave[512];
        struct { M128A Header[2]; M128A Legacy[8]; M128A Xmm[16]; uint8_t pad[96]; };
    };
    M128A VectorRegister[26];                                  /* 0x300 */
    uint64_t VectorControl, DebugControl, LastBranchToRip, LastBranchFromRip,
             LastExceptionToRip, LastExceptionFromRip;         /* 0x4A0 */
} WCONTEXT;                                                    /* 0x4D0 */

typedef struct WEXCEPTION_RECORD {
    uint32_t ExceptionCode, ExceptionFlags;
    uint64_t ExceptionRecord;          /* struct WEXCEPTION_RECORD * */
    uint64_t ExceptionAddress;
    uint32_t NumberParameters, pad;
    uint64_t ExceptionInformation[15];
} WEXCEPTION_RECORD;                   /* 0x98 */

typedef struct { uint32_t BeginAddress, EndAddress, UnwindData; } WRUNTIME_FUNCTION;

typedef struct WDISPATCHER_CONTEXT {
    uint64_t ControlPc, ImageBase;
    uint64_t FunctionEntry;            /* WRUNTIME_FUNCTION * */
    uint64_t EstablisherFrame, TargetIp;
    uint64_t ContextRecord;            /* WCONTEXT * */
    uint64_t LanguageHandler, HandlerData, HistoryTable;
    uint32_t ScopeIndex, Fill0;
} WDISPATCHER_CONTEXT;                 /* 0x50 */

#define WCTX_RSP(ctx) ((ctx)->Gpr[4])

/* exception flags, dispositions, codes */
#define EH_NONCONTINUABLE   0x01
#define EH_UNWINDING        0x02
#define EH_EXIT_UNWIND      0x04
#define EH_STACK_INVALID    0x08
#define EH_NESTED_CALL      0x10
#define EH_TARGET_UNWIND    0x20
#define EH_COLLIDED_UNWIND  0x40
#define ExceptionContinueExecution 0
#define ExceptionContinueSearch    1
#define ExceptionNestedException   2
#define ExceptionCollidedUnwind    3
#define STATUS_UNWIND_CONSOLIDATE   0x80000029u
#define STATUS_LONGJUMP             0x80000026u
#define STATUS_UNWIND               0xC0000027u
#define STATUS_NONCONTINUABLE_EXCEPTION 0xC0000025u
#define STATUS_INVALID_DISPOSITION  0xC0000026u
#define UNW_FLAG_NHANDLER  0
#define UNW_FLAG_EHANDLER  1
#define UNW_FLAG_UHANDLER  2
#define UNW_FLAG_CHAININFO 4

/* Return addresses the runtime pushes when it calls guest code (a handler, the
 * consolidate callback). They are never executed; RtlLookupFunctionEntry and
 * RtlVirtualUnwind recognise them and continue the walk where Windows would. */
#define EH_SENTINEL_HANDLER     0x13FFFF000ull
#define EH_SENTINEL_CONSOLIDATE 0x13FFFF010ull

/* ---- interface for the core ---- */
int  eh_register_image(uint64_t base, uint64_t size);
typedef struct { const char *dll; const char *name; void (*fn)(CPU *); } EhShim;   /* W64Shim layout */
extern const EhShim eh_shims[];
/* Called when no frame handles an exception; may resume (return 1 after filling
 * *ctx: execution continues there) or return 0 (the runtime logs and exits). */
typedef int (*EhUnhandledHook)(CPU *c, WEXCEPTION_RECORD *rec, WCONTEXT *ctx);
void eh_set_unhandled_hook(EhUnhandledHook h);
void eh_set_log(void (*log)(const char *fmt, ...));
/* Test hook: called just before the runtime resumes at ctx->Rip (it may not return). */
extern void (*eh_resume_hook)(CPU *c, const WCONTEXT *ctx);

/* the C entry points behind the shims (usable by other runtime code) */
const WRUNTIME_FUNCTION *eh_lookup_function(uint64_t pc, uint64_t *image_base);
uint64_t eh_virtual_unwind(int type, uint64_t base, uint64_t pc, const WRUNTIME_FUNCTION *rf, WCONTEXT *ctx,
                           uint64_t *handler_data, uint64_t *establisher);
void eh_raise(CPU *c, uint32_t code, uint32_t flags, uint32_t nparams, const uint64_t *params);

#ifdef __cplusplus
}
#endif
