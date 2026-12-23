/* Host test for runtime/win64/xaudio2.c (XAudio2 2.9 on FAudio).
 *
 * The core needs a lifted game to link, so this test brings a small stand-in
 * for the parts of the core xaudio2.c uses. Its call_vt() does exactly what
 * core/dispatch.c call_shim does when lifted code calls through a vtable entry
 * that is a thunk: integer args from rcx/rdx/r8/r9 then the stack, or (CPU *)
 * for W64_FLOAT_ARGS shims. "Guest" callback objects are guest-style objects
 * (vtable pointer first, no IUnknown) whose slots hold host functions; the
 * stand-in rt64_call_guest calls them and checks the calling thread was
 * attached as a guest thread first, as the real one requires.
 *
 * It plays a 440 Hz tone through a source voice into SDL's "disk" audio driver
 * and checks the samples written, the voice and engine callbacks, GetState,
 * the float-argument methods (SetVolume, SetFrequencyRatio) and the
 * stack-passed float (CreateSourceVoice MaxFrequencyRatio).
 *
 * Build and run: runtime/win64/test/xaudio2_test.sh */
#include "rt64.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <unistd.h>
#include <time.h>

/* ------------------------------------------------ stand-in for the core */
typedef struct { const W64Shim *t; unsigned flags; } Tab;
static Tab g_tabs[16]; static int g_ntabs;
void rt64_register_shims(const W64Shim *t, int prio) { (void)prio; g_tabs[g_ntabs++] = (Tab){ t, 0 }; }
void rt64_register_shims_ex(const W64Shim *t, int prio, unsigned fl) { (void)prio; g_tabs[g_ntabs++] = (Tab){ t, fl }; }
typedef struct { void *fn; unsigned flags; const char *name; } Th;
static Th g_th[256]; static int g_nth;
static uint8_t g_thunk_area[256 * 16];
static const W64Shim *find(const char *dll, const char *name, unsigned *flags) {
    for (int i = 0; i < g_ntabs; i++)
        for (const W64Shim *e = g_tabs[i].t; e->name; e++)
            if (!strcasecmp(e->dll, dll) && !strcmp(e->name, name)) { *flags = g_tabs[i].flags; return e; }
    return NULL;
}
uint64_t rt64_thunk_of(const char *dll, const char *name) {
    unsigned fl = 0; const W64Shim *e = find(dll, name, &fl);
    if (!e) { fprintf(stderr, "no shim %s!%s\n", dll, name); exit(2); }
    g_th[g_nth] = (Th){ e->fn, fl, e->name };
    return (uint64_t)(uintptr_t)&g_thunk_area[16 * g_nth++];
}
uint64_t rt64_proc_address(const char *dll, const char *name) { return rt64_thunk_of(dll, name); }
int rt64_is_thunk(uint64_t va) { return va >= (uint64_t)(uintptr_t)g_thunk_area && va < (uint64_t)(uintptr_t)&g_thunk_area[16 * g_nth]; }

static __thread RtThread *g_cur;
static int g_attached;
RtThread *rt64_thread_current(void) { return g_cur; }
RtThread *rt64_thread_attach(size_t n) { (void)n; g_cur = calloc(1, sizeof *g_cur); __atomic_add_fetch(&g_attached, 1, __ATOMIC_SEQ_CST); return g_cur; }
void rt64_thread_detach(RtThread *t) { free(t); g_cur = NULL; }
static int g_unattached_calls;
uint64_t rt64_call_guest(uint64_t va, int nargs, const uint64_t *a) {
    if (!g_cur) __atomic_add_fetch(&g_unattached_calls, 1, __ATOMIC_SEQ_CST);
    uint64_t x[4] = { 0 }; for (int i = 0; i < nargs && i < 4; i++) x[i] = a[i];
    return ((uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t))(uintptr_t)va)(x[0], x[1], x[2], x[3]);
}
void *rt64_heap_alloc(void *h, uint32_t fl, size_t n) { (void)h; return fl & 8 ? calloc(1, n) : malloc(n); }
void rt64_heap_free(void *h, void *p) { (void)h; free(p); }
size_t rt64_heap_size(void *p) { (void)p; return 0; }
void *rt64_process_heap(void) { return NULL; }
void *rt64_mmap(size_t n) { return calloc(1, n); }
void rt64_munmap(void *p, size_t n) { (void)n; free(p); }
void rt64_log(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); putchar('\n'); }

/* lifted code's `call [vtbl + slot*8]`: what dispatch.c call_shim does with a thunk */
typedef uint64_t (*Fn14)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                         uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static uint64_t call_vt(void *obj, int slot, int n, const uint64_t *args, float xmm1) {
    uint64_t t = (*(const uint64_t **)obj)[slot];
    if (!rt64_is_thunk(t)) { fprintf(stderr, "slot %d is not a thunk\n", slot); exit(2); }
    Th *th = &g_th[(t - (uint64_t)(uintptr_t)g_thunk_area) / 16];
    uint64_t a[14] = { (uint64_t)(uintptr_t)obj };
    for (int i = 0; i < n; i++) a[i + 1] = args[i];
    if (th->flags & W64_FLOAT_ARGS) {
        static CPU c; memset(&c, 0, sizeof c);
        c.r[1] = a[0]; c.r[2] = a[1]; c.r[8] = a[2]; c.r[9] = a[3]; c.xmm[1].f[0] = xmm1;
        ((void (*)(CPU *))th->fn)(&c);
        return c.r[0];
    }
    return ((Fn14)th->fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13]);
}
int xa_vt_slot(const char *name);
#define SLOT(n) xa_vt_slot(n)

/* ------------------------------------------------ guest callback objects */
static volatile int g_buf_start, g_buf_end, g_stream_end, g_pass_start, g_eng_pass, g_errors;
static volatile uint64_t g_ctx_start, g_ctx_end;
static uint64_t cb_pass_start(uint64_t self, uint64_t bytes) { (void)self; (void)bytes; g_pass_start++; return 0; }
static uint64_t cb_nop(uint64_t self) { (void)self; return 0; }
static uint64_t cb_stream_end(uint64_t self) { (void)self; g_stream_end++; return 0; }
static uint64_t cb_buf_start(uint64_t self, uint64_t ctx) { (void)self; g_ctx_start = ctx; g_buf_start++; return 0; }
static uint64_t cb_buf_end(uint64_t self, uint64_t ctx) { (void)self; g_ctx_end = ctx; g_buf_end++; return 0; }
static uint64_t cb_err(uint64_t self, uint64_t ctx, uint64_t hr) { (void)self; (void)ctx; (void)hr; g_errors++; return 0; }
static uint64_t ecb_pass(uint64_t self) { (void)self; g_eng_pass++; return 0; }
static uint64_t ecb_err(uint64_t self, uint64_t hr) { (void)self; (void)hr; g_errors++; return 0; }
static const uint64_t VCB_VT[7] = { (uint64_t)(uintptr_t)cb_pass_start, (uint64_t)(uintptr_t)cb_nop,
    (uint64_t)(uintptr_t)cb_stream_end, (uint64_t)(uintptr_t)cb_buf_start, (uint64_t)(uintptr_t)cb_buf_end,
    (uint64_t)(uintptr_t)cb_nop, (uint64_t)(uintptr_t)cb_err };
static const uint64_t ECB_VT[3] = { (uint64_t)(uintptr_t)ecb_pass, (uint64_t)(uintptr_t)cb_nop, (uint64_t)(uintptr_t)ecb_err };
static struct { const uint64_t *vt; } g_vcb = { VCB_VT }, g_ecb = { ECB_VT };

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } else printf("ok   %s\n", #c); } while (0)
static uint64_t PTR(const void *p) { return (uint64_t)(uintptr_t)p; }
static uint64_t FB(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

#pragma pack(push, 1)
typedef struct { uint16_t wFormatTag, nChannels; uint32_t nSamplesPerSec, nAvgBytesPerSec; uint16_t nBlockAlign, wBitsPerSample, cbSize; } WFX;
#pragma pack(pop)
/* xaudio2.h packs its structures to 1 byte */
#pragma pack(push, 1)
typedef struct { uint32_t Flags, AudioBytes; const uint8_t *pAudioData; uint32_t PlayBegin, PlayLength, LoopBegin, LoopLength, LoopCount; void *pContext; } XBUF;
typedef struct { void *pCurrentBufferContext; uint32_t BuffersQueued; uint64_t SamplesPlayed; } XSTATE;
typedef struct { uint32_t Flags; void *pOutputVoice; } XSEND;
typedef struct { uint32_t SendCount; XSEND *pSends; } XSENDS;
typedef struct { uint32_t CreationFlags, ActiveFlags, InputChannels, InputSampleRate; } XDETAILS;
#pragma pack(pop)
_Static_assert(sizeof(XBUF) == 44 && sizeof(XSTATE) == 20 && sizeof(XSENDS) == 12, "xaudio2.h sizes");

int main(void) {
    const char *out = "/tmp/xaudio2_test_out.raw";
    unlink(out);
    setenv("SDL_AUDIODRIVER", "disk", 1);
    setenv("SDL_DISKAUDIOFILE", out, 1);
    rt64_thread_attach(0);                                   /* the "game" thread is a guest thread */
    g_attached = 0;

    /* GetProcAddress(LoadLibrary("XAudio2_9.dll"), "XAudio2Create") */
    unsigned fl; const W64Shim *cr = find("XAudio2_9.dll", "XAudio2Create", &fl);
    CHECK(cr != NULL);
    void *xa = NULL;
    CHECK(((uint64_t (*)(uint64_t, uint64_t, uint64_t))cr->fn)(PTR(&xa), 0, 1) == 0 && xa);

    /* QueryInterface(IID_IXAudio2 2.9) / bad IID */
    static const uint8_t iid29[16] = { 0xCF,0xE3,0x02,0x2B, 0x0B,0x2E, 0xC3,0x4E, 0xBE,0x45,0x1B,0x2A,0x3F,0xE7,0x21,0x0D };
    static const uint8_t bad[16] = { 1 };
    void *q = NULL; uint64_t a3[3];
    a3[0] = PTR(iid29); a3[1] = PTR(&q); CHECK(call_vt(xa, SLOT("IXAudio2_QueryInterface"), 2, a3, 0) == 0 && q == xa);
    CHECK((uint32_t)call_vt(xa, SLOT("IXAudio2_Release"), 0, NULL, 0) == 1);
    a3[0] = PTR(bad); CHECK((uint32_t)call_vt(xa, SLOT("IXAudio2_QueryInterface"), 2, a3, 0) == 0x80004002u);

    uint64_t a[8];
    a[0] = PTR(&g_ecb); CHECK(call_vt(xa, SLOT("IXAudio2_RegisterForCallbacks"), 1, a, 0) == 0);
    void *mv = NULL;
    a[0] = PTR(&mv); a[1] = 2; a[2] = 48000; a[3] = 0; a[4] = 0; a[5] = 0; a[6] = 6 /* GameMedia */;
    CHECK(call_vt(xa, SLOT("IXAudio2_CreateMasteringVoice"), 7, a, 0) == 0 && mv);
    uint32_t mask = 0; a[0] = PTR(&mask);
    CHECK(call_vt(mv, SLOT("Master_GetChannelMask"), 1, a, 0) == 0 && mask == 3 /* FL|FR */);

    /* a stereo submix at 48 kHz feeding the master; the source sends only to it */
    void *smx = NULL;
    a[0] = PTR(&smx); a[1] = 2; a[2] = 48000; a[3] = 0; a[4] = 0; a[5] = 0; a[6] = 0;
    CHECK(call_vt(xa, SLOT("IXAudio2_CreateSubmixVoice"), 7, a, 0) == 0 && smx);
    XDETAILS dd = { 0 }; a[0] = PTR(&dd); call_vt(smx, SLOT("Voice_GetVoiceDetails"), 1, a, 0);
    CHECK(dd.InputChannels == 2 && dd.InputSampleRate == 48000);
    XSEND snd = { 0, smx }; XSENDS sends = { 1, &snd };

    /* 48 kHz mono float32, 1 s of 440 Hz at 0.8 */
    const int N = 48000;
    float *pcm = malloc(N * 4);
    for (int i = 0; i < N; i++) pcm[i] = 0.8f * (float)sin(2 * M_PI * 440.0 * i / 48000.0);
    WFX wf = { 3 /* IEEE_FLOAT */, 1, 48000, 48000 * 4, 4, 32, 0 };
    void *sv = NULL;
    a[0] = PTR(&sv); a[1] = PTR(&wf); a[2] = 0; a[3] = FB(2.0f) /* stack float */; a[4] = PTR(&g_vcb); a[5] = PTR(&sends); a[6] = 0;
    CHECK(call_vt(xa, SLOT("IXAudio2_CreateSourceVoice"), 7, a, 0) == 0 && sv);
    /* SetOutputVoices with the same packed list must also be accepted */
    a[0] = PTR(&sends); CHECK(call_vt(sv, SLOT("Voice_SetOutputVoices"), 1, a, 0) == 0);
    /* SetVolume(0.5): float in xmm1; GetVolume reads it back */
    a[0] = 0; CHECK(call_vt(sv, SLOT("Voice_SetVolume"), 1, a, 0.5f) == 0);
    float vol = 0; a[0] = PTR(&vol); call_vt(sv, SLOT("Voice_GetVolume"), 1, a, 0); CHECK(vol == 0.5f);
    /* SetFrequencyRatio(1.5) within MaxFrequencyRatio 2.0, then back to 1.0 */
    float fr = 0; a[0] = 0;
    CHECK(call_vt(sv, SLOT("Source_SetFrequencyRatio"), 1, a, 1.5f) == 0);
    a[0] = PTR(&fr); call_vt(sv, SLOT("Source_GetFrequencyRatio"), 1, a, 0); CHECK(fr == 1.5f);
    a[0] = 0; call_vt(sv, SLOT("Source_SetFrequencyRatio"), 1, a, 1.0f);

    XBUF b = { 0x40 /* END_OF_STREAM */, (uint32_t)(N * 4), (const uint8_t *)pcm, 0, 0, 0, 0, 0, (void *)0x1234 };
    a[0] = PTR(&b); a[1] = 0; CHECK(call_vt(sv, SLOT("Source_SubmitSourceBuffer"), 2, a, 0) == 0);
    a[0] = 0; a[1] = 0;
    CHECK(call_vt(xa, SLOT("IXAudio2_StartEngine"), 0, NULL, 0) == 0);
    CHECK(call_vt(sv, SLOT("Source_Start"), 2, a, 0) == 0);
    double t0 = now();
    usleep(300000);                                          /* mid-play: SamplesPlayed counts up */
    XSTATE mid; a[0] = PTR(&mid); a[1] = 0; call_vt(sv, SLOT("Source_GetState"), 2, a, 0);
    printf("mid-play: queued %u, played %llu, ctx %p\n", mid.BuffersQueued, (unsigned long long)mid.SamplesPlayed, mid.pCurrentBufferContext);
    CHECK(mid.BuffersQueued == 1 && mid.pCurrentBufferContext == (void *)0x1234);
    CHECK(mid.SamplesPlayed > 4800 && mid.SamplesPlayed < (uint64_t)N);
    while (!g_stream_end && now() - t0 < 5.0) usleep(10000);
    usleep(150000);                                          /* let the disk driver flush the tail */

    printf("buf_start %d ctx %#llx, buf_end %d ctx %#llx\n", g_buf_start, (unsigned long long)g_ctx_start, g_buf_end, (unsigned long long)g_ctx_end);
    CHECK(g_buf_start == 1 && g_ctx_start == 0x1234);
    CHECK(g_buf_end == 1 && g_ctx_end == 0x1234);
    CHECK(g_stream_end == 1);
    CHECK(g_pass_start > 10);
    CHECK(g_eng_pass > 10);
    CHECK(g_errors == 0);
    CHECK(g_unattached_calls == 0);                          /* every guest call came from an attached thread */
    CHECK(g_attached == 1);                                  /* the audio thread was adopted once */
    XSTATE st; a[0] = PTR(&st); a[1] = 0; call_vt(sv, SLOT("Source_GetState"), 2, a, 0);
    printf("state: queued %u, played %llu, ctx %p\n", st.BuffersQueued, (unsigned long long)st.SamplesPlayed, st.pCurrentBufferContext);
    /* XAudio2: SamplesPlayed restarts from 0 when an END_OF_STREAM buffer finishes */
    CHECK(st.BuffersQueued == 0 && st.SamplesPlayed == 0 && st.pCurrentBufferContext == NULL);

    call_vt(sv, SLOT("Voice_DestroyVoice"), 0, NULL, 0);
    call_vt(smx, SLOT("Voice_DestroyVoice"), 0, NULL, 0);
    call_vt(mv, SLOT("Voice_DestroyVoice"), 0, NULL, 0);
    call_vt(xa, SLOT("IXAudio2_StopEngine"), 0, NULL, 0);
    CHECK((uint32_t)call_vt(xa, SLOT("IXAudio2_Release"), 0, NULL, 0) == 0);

    /* the samples SDL's disk driver wrote: FAudio's device format is float32 stereo 48 kHz */
    FILE *f = fopen(out, "rb");
    CHECK(f != NULL);
    if (f) {
        fseek(f, 0, SEEK_END); long bytes = ftell(f); fseek(f, 0, SEEK_SET);
        long frames = bytes / 8;
        float *s = malloc(bytes); size_t got = fread(s, 1, bytes, f); fclose(f); (void)got;
        long first = -1, last = -1; double sum = 0; long zc = 0, n = 0; float prev = 0, peak = 0;
        for (long i = 0; i < frames; i++) {
            float l = s[2 * i], r = s[2 * i + 1];
            if (fabsf(l) > 1e-4f) { if (first < 0) first = i; last = i; }
            if (first >= 0) { sum += (double)l * l; n++; if ((prev < 0) != (l < 0)) zc++; prev = l; if (fabsf(l) > peak) peak = fabsf(l); }
            (void)r;
        }
        long len = last - first + 1;
        double rms = n ? sqrt(sum / n) : 0, freq = len > 0 ? zc / 2.0 / (len / 48000.0) : 0;
        int lr_equal = 1;
        for (long i = first; i <= last && i >= 0; i++) if (fabsf(s[2 * i] - s[2 * i + 1]) > 1e-5f) { lr_equal = 0; break; }
        printf("written: %ld frames; tone frames %ld..%ld (%ld = %.3f s), peak %.3f, rms %.3f, %.1f Hz, L==R %d\n",
               frames, first, last, len, len / 48000.0, peak, rms, freq, lr_equal);
        CHECK(len > 47000 && len <= 48100);                  /* 1 s of tone */
        CHECK(fabs(peak - 0.4) < 0.02);                      /* 0.8 amplitude x 0.5 volume */
        CHECK(fabs(freq - 440.0) < 3.0);
        CHECK(lr_equal);                                     /* mono -> both front channels */
        free(s);
    }
    free(pcm);
    printf(fails ? "%d FAILED\n" : "all checks passed\n", fails);
    return fails != 0;
}
