/* XAudio2 2.9 for the 64-bit runtime, on FAudio (android/app/jni/FAudio).
 *
 * Which XAudio2: Wwise (the game's audio engine) LoadLibrary's XAudio2_9.dll,
 * then 2_8, then falls back to the 2.7 COM class. dynload.c makes XAudio2_9.dll
 * load (2_8 and 2_7 are absent by design), so only the 2.9 path exists here:
 * GetProcAddress("XAudio2Create") -> xa_XAudio2Create. The game imports no
 * X3DAudio and no XAudio2 effects (Wwise does its own 3D and DSP).
 *
 * ---- Host objects the game calls through vtables ----
 * XAudio2 hands the game COM-style objects (IXAudio2, IXAudio2SourceVoice, ...)
 * and the game calls their methods as `call [vtbl + slot*8]` with `this` in rcx.
 * Lifted code turns every indirect call into rt_call(c, target), and rt_call
 * dispatches any target that is a thunk address (rt64_is_thunk) to the shim
 * registered for it, as a plain C function with the Win32 prototype
 * (rt64.h "How a shim is called"). So a host object is:
 *     struct { const uint64_t *vtbl; ...host fields... }
 * in guest-visible memory (the guest heap), where vtbl is an array of thunk
 * VAs obtained once with rt64_thunk_of("xaudio2_vt", "<Interface>_<Method>")
 * for methods registered in the W64Shim tables below under the pseudo-module
 * "xaudio2_vt" (never LoadLibrary'd: only reached through these vtables).
 *   - Integer/pointer arguments arrive as normal C arguments, `this` first.
 *   - A float in one of the first four argument slots arrives in xmm, so those
 *     methods (SetVolume, SetFrequencyRatio) are registered with W64_FLOAT_ARGS
 *     and take (CPU *c): this = c->r[1], the float = c->xmm[1].f[0], the next
 *     integer = c->r[8]; they set c->r[0] themselves.
 *   - A float from the fifth argument on is on the stack: it arrives as the low
 *     32 bits of a normal 64-bit argument (CreateSourceVoice MaxFrequencyRatio).
 * The same scheme works for any runtime-provided COM object (audio, input, ...).
 *
 * ---- Guest objects we call (callbacks) ----
 * IXAudio2VoiceCallback and IXAudio2EngineCallback are guest objects (no
 * IUnknown; slot 0 is the first method). FAudio calls our host callback
 * structs on its mixer thread (SDL's audio thread) or on the API caller's
 * thread; each forwards with rt64_call_guest(vtbl[slot], this, args...). A host
 * thread that is not yet a guest thread (SDL's audio thread) is adopted once:
 * kernel32's thread record (k32_self) and then the core's thread attach hook
 * (TEB, guest stack, TLS block) before its first guest call.
 *
 * Struct layouts: xaudio2.h packs every structure to 1 byte (#pragma pack(push, 1)),
 * and so does FAudio.h, so the game's structures are passed straight through to
 * FAudio: WAVEFORMATEX(TENSIBLE), XAUDIO2_BUFFER (pContext at offset 36),
 * XAUDIO2_VOICE_STATE (SamplesPlayed at 12), XAUDIO2_VOICE_DETAILS,
 * XAUDIO2_FILTER_PARAMETERS, XAUDIO2_PERFORMANCE_DATA, XAUDIO2_DEBUG_CONFIGURATION.
 * Structures declared here must be packed the same way (GuestSends below).
 * Send lists name our voice objects, so they are translated to FAudio voices.
 * Effect chains (XAPO COM objects) are not supported: logged once and ignored
 * (the game sets none).
 *
 * Which code calls this: Wwise's XAudio2 sink (GetWwiseXAudio2Interface). Its
 * version pick (0x143072dd0) checks the Windows version, then looks for
 * XAudio2_9.dll, XAudio2_8.dll, XAudio2_7.dll in that order; with Windows 10
 * reported (k32/vreg) it takes 2.9. bink2w64.dll also has an XAudio2 output
 * (BinkOpenXAudio2), relevant once Bink is converted.
 */
#include "win64_shim.h"
#include "rt64.h"
#include "../../android/app/jni/FAudio/include/FAudio.h"
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#define S_OK_          0
#define E_NOINTERFACE_ ((HRESULT)0x80004002u)
#define E_POINTER_     ((HRESULT)0x80004003u)
#define E_INVALIDARG_  ((HRESULT)0x80070057u)
#define E_OUTOFMEMORY_ ((HRESULT)0x8007000Eu)
#define VT_DLL "xaudio2_vt"

/* weak: the host unit test links without kernel32 and the core's hooks */
typedef struct K32Thread K32Thread;
extern K32Thread *k32_self(void) __attribute__((weak));
extern void (*k32_thread_attach)(size_t) __attribute__((weak));
extern void (*k32_thread_detach)(void) __attribute__((weak));
void xa_log(const char *fmt, ...) __attribute__((weak, format(printf, 1, 2)));
#define LOG(...) do { if (xa_log) xa_log(__VA_ARGS__); else rt64_log(__VA_ARGS__); } while (0)

/* ------------------------------------------------------------- objects */
enum { V_SOURCE, V_SUBMIX, V_MASTER };
typedef struct XVCb { FAudioVoiceCallback fcb; uint64_t guest; } XVCb;     /* fcb first: FAudio passes &fcb */
typedef struct XECb { FAudioEngineCallback fcb; uint64_t guest; struct XECb *next; } XECb;
typedef struct XEngine {
    const uint64_t *vtbl;
    FAudio *fa;
    uint32_t refs;
    XECb *cbs;
} XEngine;
typedef struct XVoice {
    const uint64_t *vtbl;
    FAudioVoice *fv;
    int kind;
    XEngine *eng;
    XVCb *cb;
} XVoice;

static const uint64_t *g_vt_engine, *g_vt_source, *g_vt_submix, *g_vt_master;
static pthread_once_t g_vt_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static void *gnew(size_t n) { return rt64_heap_alloc(rt64_process_heap(), 8 /* HEAP_ZERO_MEMORY */, n); }
static void gfree(void *p) { if (p) rt64_heap_free(rt64_process_heap(), p); }

/* ---------------------------------------------------- calling guest code */
/* A host thread we adopted (SDL's audio thread) gives its guest environment
 * (TEB, stack, TLS) back when it exits: a pthread key destructor. */
static pthread_key_t g_adopted;
static pthread_once_t g_adopted_once = PTHREAD_ONCE_INIT;
static void adopted_exit(void *t) {
    if (&k32_thread_detach && k32_thread_detach) k32_thread_detach();
    else rt64_thread_detach((RtThread *)t);
}
static void adopted_key(void) { pthread_key_create(&g_adopted, adopted_exit); }
static void guest_thread(void) {
    if (rt64_thread_current()) return;                 /* already a guest thread (API caller) */
    if (k32_self) k32_self();
    if (&k32_thread_attach && k32_thread_attach) k32_thread_attach(256 * 1024);
    else rt64_thread_attach(256 * 1024);
    pthread_once(&g_adopted_once, adopted_key);
    pthread_setspecific(g_adopted, rt64_thread_current());
    LOG("xaudio2: adopted host audio thread as a guest thread");
}
static void guest_method(uint64_t obj, int slot, int nargs, uint64_t a1, uint64_t a2) {
    if (!obj) return;
    guest_thread();
    const uint64_t *vt = (const uint64_t *)(uintptr_t)*(uint64_t *)(uintptr_t)obj;
    uint64_t args[3] = { obj, a1, a2 };
    rt64_call_guest(vt[slot], nargs + 1, args);
}
/* IXAudio2VoiceCallback slots */
static void FAUDIOCALL vcb_pass_start(FAudioVoiceCallback *c, uint32_t bytes) { guest_method(((XVCb *)c)->guest, 0, 1, bytes, 0); }
static void FAUDIOCALL vcb_pass_end(FAudioVoiceCallback *c) { guest_method(((XVCb *)c)->guest, 1, 0, 0, 0); }
static void FAUDIOCALL vcb_stream_end(FAudioVoiceCallback *c) { guest_method(((XVCb *)c)->guest, 2, 0, 0, 0); }
static void FAUDIOCALL vcb_buf_start(FAudioVoiceCallback *c, void *ctx) { guest_method(((XVCb *)c)->guest, 3, 1, (uint64_t)(uintptr_t)ctx, 0); }
static void FAUDIOCALL vcb_buf_end(FAudioVoiceCallback *c, void *ctx) { guest_method(((XVCb *)c)->guest, 4, 1, (uint64_t)(uintptr_t)ctx, 0); }
static void FAUDIOCALL vcb_loop_end(FAudioVoiceCallback *c, void *ctx) { guest_method(((XVCb *)c)->guest, 5, 1, (uint64_t)(uintptr_t)ctx, 0); }
static void FAUDIOCALL vcb_error(FAudioVoiceCallback *c, void *ctx, uint32_t hr) { guest_method(((XVCb *)c)->guest, 6, 2, (uint64_t)(uintptr_t)ctx, hr); }
/* IXAudio2EngineCallback slots */
static void FAUDIOCALL ecb_pass_start(FAudioEngineCallback *c) { guest_method(((XECb *)c)->guest, 0, 0, 0, 0); }
static void FAUDIOCALL ecb_pass_end(FAudioEngineCallback *c) { guest_method(((XECb *)c)->guest, 1, 0, 0, 0); }
static void FAUDIOCALL ecb_error(FAudioEngineCallback *c, uint32_t hr) { guest_method(((XECb *)c)->guest, 2, 1, hr, 0); }

/* ----------------------------------------------------------- helpers */
#pragma pack(push, 1)   /* xaudio2.h layout: XAUDIO2_SEND_DESCRIPTOR / XAUDIO2_VOICE_SENDS */
typedef struct { uint32_t Flags; XVoice *pOutputVoice; } GuestSend;           /* 12 bytes */
typedef struct { uint32_t SendCount; GuestSend *pSends; } GuestSends;          /* 12 bytes */
#pragma pack(pop)
_Static_assert(sizeof(GuestSend) == 12 && sizeof(GuestSends) == 12, "xaudio2.h packing");
/* translate a guest XAUDIO2_VOICE_SENDS (naming our voices) into FAudio's; returns 0 = use NULL */
static FAudioVoiceSends *sends_in(const GuestSends *g, FAudioVoiceSends *out, FAudioSendDescriptor *buf, int cap) {
    if (!g) return NULL;
    uint32_t n = g->SendCount < (uint32_t)cap ? g->SendCount : (uint32_t)cap;
    for (uint32_t i = 0; i < n; i++) {
        buf[i].Flags = g->pSends[i].Flags;
        buf[i].pOutputVoice = g->pSends[i].pOutputVoice ? g->pSends[i].pOutputVoice->fv : NULL;
    }
    out->SendCount = n; out->pSends = n ? buf : NULL;
    return out;
}
static const FAudioEffectChain *effects_in(const FAudioEffectChain *g) {
    if (g && g->EffectCount) {
        static int once; if (!once++) LOG("xaudio2: effect chain with %u effect(s) ignored (XAPO not supported)", g->EffectCount);
    }
    return NULL;
}
static FAudioVoice *fv_of(uint64_t v) { return v ? ((XVoice *)(uintptr_t)v)->fv : NULL; }
static float f32(uint64_t bits) { float f; uint32_t u = (uint32_t)bits; memcpy(&f, &u, 4); return f; }

static XVoice *voice_new(XEngine *e, int kind, FAudioVoice *fv, XVCb *cb) {
    XVoice *v = gnew(sizeof *v);
    if (!v) return NULL;
    v->vtbl = kind == V_SOURCE ? g_vt_source : kind == V_SUBMIX ? g_vt_submix : g_vt_master;
    v->fv = fv; v->kind = kind; v->eng = e; v->cb = cb;
    return v;
}

/* --------------------------------------------------------- IXAudio2 */
static const uint8_t IID_IUnknown_[16]  = { 0x00,0x00,0x00,0x00, 0x00,0x00, 0x00,0x00, 0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46 };
static const uint8_t IID_IXAudio2_9[16] = { 0xCF,0xE3,0x02,0x2B, 0x0B,0x2E, 0xC3,0x4E, 0xBE,0x45,0x1B,0x2A,0x3F,0xE7,0x21,0x0D };
static const uint8_t IID_IXAudio2_8[16] = { 0xC8,0xDA,0xD8,0x60, 0xA1,0x5A, 0x8E,0x4E, 0xB5,0x97,0x2F,0x5E,0x28,0x83,0xD4,0x84 };

static HRESULT E_QueryInterface(XEngine *e, const uint8_t *iid, void **out) {
    if (!out) return E_POINTER_;
    if (iid && (!memcmp(iid, IID_IUnknown_, 16) || !memcmp(iid, IID_IXAudio2_9, 16) || !memcmp(iid, IID_IXAudio2_8, 16))) {
        __atomic_add_fetch(&e->refs, 1, __ATOMIC_ACQ_REL); *out = e; return S_OK_;
    }
    *out = NULL; return E_NOINTERFACE_;
}
static uint32_t E_AddRef(XEngine *e) { return __atomic_add_fetch(&e->refs, 1, __ATOMIC_ACQ_REL); }
static uint32_t E_Release(XEngine *e) {
    uint32_t r = __atomic_sub_fetch(&e->refs, 1, __ATOMIC_ACQ_REL);
    if (!r) {
        FAudio_StopEngine(e->fa);
        pthread_mutex_lock(&g_lock);
        XECb *cbs = e->cbs; e->cbs = NULL;
        pthread_mutex_unlock(&g_lock);
        for (XECb *c = cbs; c; c = c->next) FAudio_UnregisterForCallbacks(e->fa, &c->fcb);
        FAudio_Release(e->fa);
        for (XECb *c = cbs, *n; c; c = n) { n = c->next; gfree(c); }
        gfree(e);
    }
    return r;
}
static HRESULT E_RegisterForCallbacks(XEngine *e, uint64_t guest) {
    if (!guest) return E_INVALIDARG_;
    XECb *c = gnew(sizeof *c);
    if (!c) return E_OUTOFMEMORY_;
    c->fcb.OnProcessingPassStart = ecb_pass_start; c->fcb.OnProcessingPassEnd = ecb_pass_end;
    c->fcb.OnCriticalError = ecb_error; c->guest = guest;
    pthread_mutex_lock(&g_lock); c->next = e->cbs; e->cbs = c; pthread_mutex_unlock(&g_lock);
    return (HRESULT)FAudio_RegisterForCallbacks(e->fa, &c->fcb);
}
static void E_UnregisterForCallbacks(XEngine *e, uint64_t guest) {
    pthread_mutex_lock(&g_lock);
    for (XECb **pp = &e->cbs; *pp; pp = &(*pp)->next)
        if ((*pp)->guest == guest) {
            XECb *c = *pp; *pp = c->next;
            pthread_mutex_unlock(&g_lock);
            FAudio_UnregisterForCallbacks(e->fa, &c->fcb);
            gfree(c);
            return;
        }
    pthread_mutex_unlock(&g_lock);
}
static HRESULT E_CreateSourceVoice(XEngine *e, XVoice **out, const FAudioWaveFormatEx *fmt, uint32_t flags,
                                   uint64_t max_ratio_bits, uint64_t guest_cb, const GuestSends *sends,
                                   const FAudioEffectChain *fx) {
    if (!out || !fmt) return E_POINTER_;
    XVCb *cb = NULL;
    if (guest_cb) {
        cb = gnew(sizeof *cb);
        if (!cb) return E_OUTOFMEMORY_;
        cb->fcb.OnVoiceProcessingPassStart = vcb_pass_start; cb->fcb.OnVoiceProcessingPassEnd = vcb_pass_end;
        cb->fcb.OnStreamEnd = vcb_stream_end; cb->fcb.OnBufferStart = vcb_buf_start;
        cb->fcb.OnBufferEnd = vcb_buf_end; cb->fcb.OnLoopEnd = vcb_loop_end; cb->fcb.OnVoiceError = vcb_error;
        cb->guest = guest_cb;
    }
    FAudioVoiceSends s; FAudioSendDescriptor sb[16];
    FAudioSourceVoice *sv = NULL;
    uint32_t hr = FAudio_CreateSourceVoice(e->fa, &sv, fmt, flags, f32(max_ratio_bits), cb ? &cb->fcb : NULL,
                                           sends_in(sends, &s, sb, 16), effects_in(fx));
    if (hr) { gfree(cb); *out = NULL; return (HRESULT)hr; }
    *out = voice_new(e, V_SOURCE, sv, cb);
    if (!*out) { FAudioVoice_DestroyVoice(sv); gfree(cb); return E_OUTOFMEMORY_; }
    return S_OK_;
}
static HRESULT E_CreateSubmixVoice(XEngine *e, XVoice **out, uint32_t ch, uint32_t rate, uint32_t flags, uint32_t stage,
                                   const GuestSends *sends, const FAudioEffectChain *fx) {
    if (!out) return E_POINTER_;
    FAudioVoiceSends s; FAudioSendDescriptor sb[16];
    FAudioSubmixVoice *v = NULL;
    uint32_t hr = FAudio_CreateSubmixVoice(e->fa, &v, ch, rate, flags, stage, sends_in(sends, &s, sb, 16), effects_in(fx));
    if (hr) { *out = NULL; return (HRESULT)hr; }
    *out = voice_new(e, V_SUBMIX, v, NULL);
    return *out ? S_OK_ : E_OUTOFMEMORY_;
}
static HRESULT E_CreateMasteringVoice(XEngine *e, XVoice **out, uint32_t ch, uint32_t rate, uint32_t flags,
                                      const WCHAR *device, const FAudioEffectChain *fx, uint32_t category) {
    if (!out) return E_POINTER_;
    (void)device;                                       /* the default output device (Android has one) */
    FAudioMasteringVoice *v = NULL;
    uint32_t hr = FAudio_CreateMasteringVoice8(e->fa, &v, ch, rate, flags, NULL, effects_in(fx), (FAudioStreamCategory)category);
    if (hr) { *out = NULL; LOG("xaudio2: CreateMasteringVoice failed %#x", hr); return (HRESULT)hr; }
    *out = voice_new(e, V_MASTER, v, NULL);
    if (*out) { FAudioVoiceDetails d; FAudioVoice_GetVoiceDetails(v, &d);
                LOG("xaudio2: mastering voice %u ch @ %u Hz", d.InputChannels, d.InputSampleRate); }
    return *out ? S_OK_ : E_OUTOFMEMORY_;
}
static HRESULT E_StartEngine(XEngine *e) { return (HRESULT)FAudio_StartEngine(e->fa); }
static void E_StopEngine(XEngine *e) { FAudio_StopEngine(e->fa); }
static HRESULT E_CommitChanges(XEngine *e, uint32_t op) { return (HRESULT)FAudio_CommitOperationSet(e->fa, op); }
static void E_GetPerformanceData(XEngine *e, FAudioPerformanceData *p) { if (p) FAudio_GetPerformanceData(e->fa, p); }
static void E_SetDebugConfiguration(XEngine *e, const FAudioDebugConfiguration *d, void *r) {
    (void)r; if (d) FAudio_SetDebugConfiguration(e->fa, (FAudioDebugConfiguration *)d, NULL);
}

/* ------------------------------------------------------ IXAudio2Voice */
static void V_GetVoiceDetails(XVoice *v, FAudioVoiceDetails *d) { if (d) FAudioVoice_GetVoiceDetails(v->fv, d); }
static HRESULT V_SetOutputVoices(XVoice *v, const GuestSends *g) {
    FAudioVoiceSends s; FAudioSendDescriptor sb[16];
    return (HRESULT)FAudioVoice_SetOutputVoices(v->fv, sends_in(g, &s, sb, 16));
}
static HRESULT V_SetEffectChain(XVoice *v, const FAudioEffectChain *fx) { (void)v; effects_in(fx); return S_OK_; }
static HRESULT V_EnableEffect(XVoice *v, uint32_t i, uint32_t op) { return (HRESULT)FAudioVoice_EnableEffect(v->fv, i, op); }
static HRESULT V_DisableEffect(XVoice *v, uint32_t i, uint32_t op) { return (HRESULT)FAudioVoice_DisableEffect(v->fv, i, op); }
static void V_GetEffectState(XVoice *v, uint32_t i, int32_t *on) { if (on) FAudioVoice_GetEffectState(v->fv, i, on); }
static HRESULT V_SetEffectParameters(XVoice *v, uint32_t i, const void *p, uint32_t n, uint32_t op) {
    return (HRESULT)FAudioVoice_SetEffectParameters(v->fv, i, p, n, op);
}
static HRESULT V_GetEffectParameters(XVoice *v, uint32_t i, void *p, uint32_t n) {
    return (HRESULT)FAudioVoice_GetEffectParameters(v->fv, i, p, n);
}
static HRESULT V_SetFilterParameters(XVoice *v, const FAudioFilterParameters *p, uint32_t op) {
    return (HRESULT)FAudioVoice_SetFilterParameters(v->fv, p, op);
}
static void V_GetFilterParameters(XVoice *v, FAudioFilterParameters *p) { if (p) FAudioVoice_GetFilterParameters(v->fv, p); }
static HRESULT V_SetOutputFilterParameters(XVoice *v, uint64_t dest, const FAudioFilterParameters *p, uint32_t op) {
    return (HRESULT)FAudioVoice_SetOutputFilterParameters(v->fv, fv_of(dest), p, op);
}
static void V_GetOutputFilterParameters(XVoice *v, uint64_t dest, FAudioFilterParameters *p) {
    if (p) FAudioVoice_GetOutputFilterParameters(v->fv, fv_of(dest), p);
}
static void V_SetVolume(CPU *c) {                       /* (this, float Volume, UINT32 OperationSet): W64_FLOAT_ARGS */
    XVoice *v = (XVoice *)(uintptr_t)c->r[1];
    c->r[0] = (uint32_t)FAudioVoice_SetVolume(v->fv, c->xmm[1].f[0], (uint32_t)c->r[8]);
}
static void V_GetVolume(XVoice *v, float *vol) { if (vol) FAudioVoice_GetVolume(v->fv, vol); }
static HRESULT V_SetChannelVolumes(XVoice *v, uint32_t n, const float *vols, uint32_t op) {
    return (HRESULT)FAudioVoice_SetChannelVolumes(v->fv, n, vols, op);
}
static void V_GetChannelVolumes(XVoice *v, uint32_t n, float *vols) { if (vols) FAudioVoice_GetChannelVolumes(v->fv, n, vols); }
static HRESULT V_SetOutputMatrix(XVoice *v, uint64_t dest, uint32_t src, uint32_t dst, const float *m, uint32_t op) {
    return (HRESULT)FAudioVoice_SetOutputMatrix(v->fv, fv_of(dest), src, dst, m, op);
}
static void V_GetOutputMatrix(XVoice *v, uint64_t dest, uint32_t src, uint32_t dst, float *m) {
    if (m) FAudioVoice_GetOutputMatrix(v->fv, fv_of(dest), src, dst, m);
}
static void V_DestroyVoice(XVoice *v) {
    FAudioVoice_DestroyVoice(v->fv);                    /* waits for the mixer: no callback runs after this */
    gfree(v->cb);
    v->vtbl = NULL; v->fv = NULL;
    gfree(v);
}
/* --------------------------------------------- IXAudio2SourceVoice */
static HRESULT S_Start(XVoice *v, uint32_t fl, uint32_t op) { return (HRESULT)FAudioSourceVoice_Start(v->fv, fl, op); }
static HRESULT S_Stop(XVoice *v, uint32_t fl, uint32_t op) { return (HRESULT)FAudioSourceVoice_Stop(v->fv, fl, op); }
static HRESULT S_SubmitSourceBuffer(XVoice *v, const FAudioBuffer *b, const FAudioBufferWMA *w) {
    return (HRESULT)FAudioSourceVoice_SubmitSourceBuffer(v->fv, b, w);
}
static HRESULT S_FlushSourceBuffers(XVoice *v) { return (HRESULT)FAudioSourceVoice_FlushSourceBuffers(v->fv); }
static HRESULT S_Discontinuity(XVoice *v) { return (HRESULT)FAudioSourceVoice_Discontinuity(v->fv); }
static HRESULT S_ExitLoop(XVoice *v, uint32_t op) { return (HRESULT)FAudioSourceVoice_ExitLoop(v->fv, op); }
static void S_GetState(XVoice *v, FAudioVoiceState *s, uint32_t fl) { if (s) FAudioSourceVoice_GetState(v->fv, s, fl); }
static void S_SetFrequencyRatio(CPU *c) {               /* (this, float Ratio, UINT32 OperationSet): W64_FLOAT_ARGS */
    XVoice *v = (XVoice *)(uintptr_t)c->r[1];
    c->r[0] = (uint32_t)FAudioSourceVoice_SetFrequencyRatio(v->fv, c->xmm[1].f[0], (uint32_t)c->r[8]);
}
static void S_GetFrequencyRatio(XVoice *v, float *r) { if (r) FAudioSourceVoice_GetFrequencyRatio(v->fv, r); }
static HRESULT S_SetSourceSampleRate(XVoice *v, uint32_t rate) { return (HRESULT)FAudioSourceVoice_SetSourceSampleRate(v->fv, rate); }
/* --------------------------------------------- IXAudio2MasteringVoice */
static HRESULT M_GetChannelMask(XVoice *v, uint32_t *mask) { return mask ? (HRESULT)FAudioMasteringVoice_GetChannelMask(v->fv, mask) : E_POINTER_; }

/* --------------------------------------------------------- shim tables */
#define M(n, f) { VT_DLL, n, (void *)(f) }
static const W64Shim g_vt_plain[] = {
    M("IXAudio2_QueryInterface", E_QueryInterface), M("IXAudio2_AddRef", E_AddRef), M("IXAudio2_Release", E_Release),
    M("IXAudio2_RegisterForCallbacks", E_RegisterForCallbacks), M("IXAudio2_UnregisterForCallbacks", E_UnregisterForCallbacks),
    M("IXAudio2_CreateSourceVoice", E_CreateSourceVoice), M("IXAudio2_CreateSubmixVoice", E_CreateSubmixVoice),
    M("IXAudio2_CreateMasteringVoice", E_CreateMasteringVoice), M("IXAudio2_StartEngine", E_StartEngine),
    M("IXAudio2_StopEngine", E_StopEngine), M("IXAudio2_CommitChanges", E_CommitChanges),
    M("IXAudio2_GetPerformanceData", E_GetPerformanceData), M("IXAudio2_SetDebugConfiguration", E_SetDebugConfiguration),
    M("Voice_GetVoiceDetails", V_GetVoiceDetails), M("Voice_SetOutputVoices", V_SetOutputVoices),
    M("Voice_SetEffectChain", V_SetEffectChain), M("Voice_EnableEffect", V_EnableEffect),
    M("Voice_DisableEffect", V_DisableEffect), M("Voice_GetEffectState", V_GetEffectState),
    M("Voice_SetEffectParameters", V_SetEffectParameters), M("Voice_GetEffectParameters", V_GetEffectParameters),
    M("Voice_SetFilterParameters", V_SetFilterParameters), M("Voice_GetFilterParameters", V_GetFilterParameters),
    M("Voice_SetOutputFilterParameters", V_SetOutputFilterParameters),
    M("Voice_GetOutputFilterParameters", V_GetOutputFilterParameters),
    M("Voice_GetVolume", V_GetVolume), M("Voice_SetChannelVolumes", V_SetChannelVolumes),
    M("Voice_GetChannelVolumes", V_GetChannelVolumes), M("Voice_SetOutputMatrix", V_SetOutputMatrix),
    M("Voice_GetOutputMatrix", V_GetOutputMatrix), M("Voice_DestroyVoice", V_DestroyVoice),
    M("Source_Start", S_Start), M("Source_Stop", S_Stop), M("Source_SubmitSourceBuffer", S_SubmitSourceBuffer),
    M("Source_FlushSourceBuffers", S_FlushSourceBuffers), M("Source_Discontinuity", S_Discontinuity),
    M("Source_ExitLoop", S_ExitLoop), M("Source_GetState", S_GetState),
    M("Source_GetFrequencyRatio", S_GetFrequencyRatio), M("Source_SetSourceSampleRate", S_SetSourceSampleRate),
    M("Master_GetChannelMask", M_GetChannelMask),
    { NULL, NULL, NULL }
};
static const W64Shim g_vt_float[] = {
    M("Voice_SetVolume", V_SetVolume), M("Source_SetFrequencyRatio", S_SetFrequencyRatio),
    { NULL, NULL, NULL }
};
#undef M

/* vtable layouts (XAudio2 2.9 headers, x64) */
static const char *const VT_ENGINE[] = { "IXAudio2_QueryInterface", "IXAudio2_AddRef", "IXAudio2_Release",
    "IXAudio2_RegisterForCallbacks", "IXAudio2_UnregisterForCallbacks", "IXAudio2_CreateSourceVoice",
    "IXAudio2_CreateSubmixVoice", "IXAudio2_CreateMasteringVoice", "IXAudio2_StartEngine", "IXAudio2_StopEngine",
    "IXAudio2_CommitChanges", "IXAudio2_GetPerformanceData", "IXAudio2_SetDebugConfiguration", NULL };
static const char *const VT_VOICE[] = { "Voice_GetVoiceDetails", "Voice_SetOutputVoices", "Voice_SetEffectChain",
    "Voice_EnableEffect", "Voice_DisableEffect", "Voice_GetEffectState", "Voice_SetEffectParameters",
    "Voice_GetEffectParameters", "Voice_SetFilterParameters", "Voice_GetFilterParameters",
    "Voice_SetOutputFilterParameters", "Voice_GetOutputFilterParameters", "Voice_SetVolume", "Voice_GetVolume",
    "Voice_SetChannelVolumes", "Voice_GetChannelVolumes", "Voice_SetOutputMatrix", "Voice_GetOutputMatrix",
    "Voice_DestroyVoice", NULL };
static const char *const VT_SOURCE_EXTRA[] = { "Source_Start", "Source_Stop", "Source_SubmitSourceBuffer",
    "Source_FlushSourceBuffers", "Source_Discontinuity", "Source_ExitLoop", "Source_GetState",
    "Source_SetFrequencyRatio", "Source_GetFrequencyRatio", "Source_SetSourceSampleRate", NULL };
static const char *const VT_MASTER_EXTRA[] = { "Master_GetChannelMask", NULL };

static const uint64_t *build_vt(const char *const *a, const char *const *b) {
    int n = 0; while (a[n]) n++;
    int m = 0; while (b && b[m]) m++;
    uint64_t *vt = rt64_mmap((size_t)(n + m) * 8);
    for (int i = 0; i < n; i++) vt[i] = rt64_thunk_of(VT_DLL, a[i]);
    for (int i = 0; i < m; i++) vt[n + i] = rt64_thunk_of(VT_DLL, b[i]);
    return vt;
}
static void vt_init(void) {
    g_vt_engine = build_vt(VT_ENGINE, NULL);
    g_vt_submix = build_vt(VT_VOICE, NULL);
    g_vt_source = build_vt(VT_VOICE, VT_SOURCE_EXTRA);
    g_vt_master = build_vt(VT_VOICE, VT_MASTER_EXTRA);
}
/* XAUDIO2_VOICE slot numbers, for the test */
int xa_vt_slot(const char *name) {
    const char *const *ls[] = { VT_ENGINE, VT_VOICE, VT_SOURCE_EXTRA, VT_MASTER_EXTRA };
    int base[] = { 0, 0, 19, 19 };
    for (int l = 0; l < 4; l++) for (int i = 0; ls[l][i]; i++) if (!strcmp(ls[l][i], name)) return base[l] + i;
    return -1;
}

/* ------------------------------------------------------ XAudio2Create */
#define FAUDIO_FLAGS_OK (FAUDIO_DEBUG_ENGINE | FAUDIO_1024_QUANTUM)
static HRESULT xa_XAudio2Create(XEngine **out, uint32_t flags, uint32_t processor) {
    (void)processor;                                    /* FAudio picks its own mixer thread */
    if (!out) return E_POINTER_;
    pthread_once(&g_vt_once, vt_init);
    FAudio *fa = NULL;
    uint32_t hr = FAudioCOMConstructEXT(&fa, 9);        /* XAudio2 2.9 behaviour */
    if (!hr) hr = FAudio_Initialize(fa, flags & FAUDIO_FLAGS_OK, FAUDIO_DEFAULT_PROCESSOR);
    if (hr) { if (fa) FAudio_Release(fa); *out = NULL; LOG("xaudio2: XAudio2Create failed %#x", hr); return (HRESULT)hr; }
    XEngine *e = gnew(sizeof *e);
    if (!e) { FAudio_Release(fa); *out = NULL; return E_OUTOFMEMORY_; }
    e->vtbl = g_vt_engine; e->fa = fa; e->refs = 1;
    *out = e;
    LOG("xaudio2: XAudio2Create (2.9 on FAudio) flags %#x -> %p", flags, (void *)e);
    return S_OK_;
}

const W64Shim w64_xaudio2_shims[] = {
    { "XAudio2_9.dll", "XAudio2Create", (void *)xa_XAudio2Create },
    { NULL, NULL, NULL }
};
static void __attribute__((constructor)) xa_register(void) {
    rt64_register_shims(w64_xaudio2_shims, RT64_PRIO_REAL);
    rt64_register_shims(g_vt_plain, RT64_PRIO_REAL);
    rt64_register_shims_ex(g_vt_float, RT64_PRIO_REAL, W64_FLOAT_ARGS);
}
