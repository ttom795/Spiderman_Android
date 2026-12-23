/* GPU pass timer (RT64_GPU_PASSES=1).
 *
 * vkd3d-proton's queue profile only gives GPU time per submission (one submit was ~560 ms of GPU
 * time in log 8283b021). This splits command lists into segments with D3D12 timestamp queries:
 * a new segment starts at every OMSetRenderTargets (draws into that target), and every Dispatch /
 * ExecuteIndirect is a segment of its own. The queries are resolved into one persistently mapped
 * readback ring at Close, read 8 presents after the list was submitted, and every 20 s the log gets
 * the segments that cost the most GPU time per frame, named by size and shader hash:
 *   "gpu passes: dispatch 240x135x1 cs#1a2b3c4d 210.4 ms (x2) | draw 384x216 rt2 120 draws 12.1 ms | ..."
 * Off (one well-predicted branch per hooked call) unless that variable is set. */
#include "d3d12_br.h"
#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

void w64_log(const char *fmt, ...);
extern _Atomic unsigned br12_presents;

static int g_on = -1;
static inline int gt_on(void) {
    if (__builtin_expect(g_on < 0, 0)) g_on = getenv("RT64_GPU_PASSES") != NULL;
    return g_on;
}
/* 0.1.140: with the option off, the pass timer still runs by itself for 20 s every 2 minutes (from 90 s after the first
 * frame), so every log says how much GPU time a frame takes and where it goes. TJ's 0.1.139 log: the render thread
 * waited 4-12 s of every 20 s for GPU fences in gameplay with no GPU numbers to say why. Command lists take part from
 * their next Reset while a window is open (List.on). RT64_GPU_SAMPLE=0: no windows. */
static _Atomic int g_live;
static inline int gt_live(void) { return gt_on() || atomic_load_explicit(&g_live, memory_order_relaxed); }

/* ------------------------------------------------------------ shader ids and view sizes */
#define PS_N 16384
static _Atomic uintptr_t g_pso_key[PS_N];
static uint32_t g_pso_id[PS_N];
static unsigned slot_of(uintptr_t k, unsigned n) { return (unsigned)(((uint64_t)k >> 4) * 0x9E3779B97F4A7C15ull >> 40) & (n - 1); }
static int pso_slot(uintptr_t p, int add) {
    for (unsigned i = slot_of(p, PS_N), n = 0; n < PS_N; i = (i + 1) & (PS_N - 1), n++) {
        uintptr_t k = atomic_load_explicit(&g_pso_key[i], memory_order_acquire);
        if (k == p) return (int)i;
        if (!k) { if (!add) return -1; uintptr_t z = 0; if (atomic_compare_exchange_strong(&g_pso_key[i], &z, p) || z == p) return (int)i; }
    }
    return -1;
}
static uint32_t bytecode_id(const D3D12_SHADER_BYTECODE *b) {
    if (!b || !b->pShaderBytecode || b->BytecodeLength < 20) return 0;
    const uint8_t *p = b->pShaderBytecode;
    if (memcmp(p, "DXBC", 4)) return 0;
    uint32_t id; memcpy(&id, p + 4, 4);                  /* first bytes of the container's digest */
    return id ? id : 1;
}
/* kind 0 graphics (pixel shader, or vertex shader without one), 1 compute */
void br12_gt_pso_created(void *pso, int kind, const void *desc) {
    if (!pso || !desc) return;                       /* always: the shader throttle needs the ids too */
    uint32_t id = kind ? bytecode_id(&((const D3D12_COMPUTE_PIPELINE_STATE_DESC *)desc)->CS)
                       : bytecode_id(&((const D3D12_GRAPHICS_PIPELINE_STATE_DESC *)desc)->PS);
    if (!id && !kind) id = bytecode_id(&((const D3D12_GRAPHICS_PIPELINE_STATE_DESC *)desc)->VS);
    int i = pso_slot((uintptr_t)pso, 1);
    if (i >= 0) g_pso_id[i] = id;
}
static uint32_t pso_id(void *pso) { int i = pso ? pso_slot((uintptr_t)pso, 0) : -1; return i >= 0 ? g_pso_id[i] : 0; }

#define VW_N 16384
static _Atomic size_t g_vw_key[VW_N];
static _Atomic uint32_t g_vw_wh[VW_N];
void br12_gt_view(void *res, size_t handle) {
    if (!gt_on() || !res || !handle) return;
    D3D12_RESOURCE_DESC d; memset(&d, 0, sizeof d);
    ((ID3D12Resource *)res)->lpVtbl->GetDesc((ID3D12Resource *)res, &d);
    uint32_t wh = (uint32_t)(d.Width > 0xFFFF ? 0xFFFF : d.Width) | (uint32_t)(d.Height > 0xFFFF ? 0xFFFF : d.Height) << 16;
    for (unsigned i = slot_of(handle, VW_N), n = 0; n < VW_N; i = (i + 1) & (VW_N - 1), n++) {
        size_t k = atomic_load_explicit(&g_vw_key[i], memory_order_acquire);
        if (k == handle) { atomic_store(&g_vw_wh[i], wh); return; }
        if (!k) { size_t z = 0; if (atomic_compare_exchange_strong(&g_vw_key[i], &z, handle) || z == handle) { atomic_store(&g_vw_wh[i], wh); return; } }
    }
}
static uint32_t view_wh(size_t handle) {
    if (!handle) return 0;
    for (unsigned i = slot_of(handle, VW_N), n = 0; n < VW_N; i = (i + 1) & (VW_N - 1), n++) {
        size_t k = atomic_load_explicit(&g_vw_key[i], memory_order_acquire);
        if (k == handle) return atomic_load(&g_vw_wh[i]);
        if (!k) return 0;
    }
    return 0;
}

/* ------------------------------------------------------------ per command list */
typedef struct { uint8_t kind, nrt; uint16_t w, h; uint32_t x, y, z, pso, draws; } Tag;   /* kind 0 draw, 1 dispatch, 2 indirect */
#define MAXQ 1024
typedef struct {
    ID3D12QueryHeap *qh;
    int bad;                         /* a copy list or bundle: no timestamps */
    int on;                          /* timed since its last Reset */
    unsigned n;                      /* queries written; tags[i] = segment that starts at query i */
    uint32_t pso;                    /* current pipeline's shader id */
    Tag gfx;                         /* the bound render target, for draw segments */
    Tag tags[MAXQ];
    Tag *rec_tags; unsigned rec_n; uint64_t rec_off; int rec;   /* closed, waiting to be submitted */
} List;
#define CL_N 2048
static _Atomic uintptr_t g_cl_key[CL_N];
static List *_Atomic g_cl_val[CL_N];
static List *list_of(void *cl) {
    uintptr_t p = (uintptr_t)cl;
    for (unsigned i = slot_of(p, CL_N), n = 0; n < CL_N; i = (i + 1) & (CL_N - 1), n++) {
        uintptr_t k = atomic_load_explicit(&g_cl_key[i], memory_order_acquire);
        if (k == p) { List *l = atomic_load(&g_cl_val[i]); if (l) return l; }
        if (!k) {
            uintptr_t z = 0;
            if (!atomic_compare_exchange_strong(&g_cl_key[i], &z, p) && z != p) continue;
            List *l = atomic_load(&g_cl_val[i]);
            if (l) return l;
            l = calloc(1, sizeof *l);
            if (!l) return NULL;
            D3D12_COMMAND_LIST_TYPE t = ((ID3D12GraphicsCommandList *)cl)->lpVtbl->GetType((ID3D12GraphicsCommandList *)cl);
            l->bad = !(t == D3D12_COMMAND_LIST_TYPE_DIRECT || t == D3D12_COMMAND_LIST_TYPE_COMPUTE);
            List *none = NULL;
            if (!atomic_compare_exchange_strong(&g_cl_val[i], &none, l)) { free(l); l = none; }
            return l;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ readback ring */
#define RB_N (1u << 19)               /* 512K timestamps, 4 MB */
static ID3D12Resource *g_rb;
static const uint64_t *g_rbp;
static uint64_t g_rb_next;
static pthread_mutex_t g_rb_lock = PTHREAD_MUTEX_INITIALIZER;
static const GUID iid_dev = { 0x189819f1, 0x1db6, 0x4b57, { 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7 } };
static const GUID iid_res = { 0x696442be, 0xa72e, 0x4059, { 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad } };
static const GUID iid_qh  = { 0x0d9658ae, 0xed45, 0x469e, { 0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4 } };

static ID3D12Device *device_of(void *cl) {
    ID3D12Device *d = NULL;
    ((ID3D12GraphicsCommandList *)cl)->lpVtbl->GetDevice((ID3D12GraphicsCommandList *)cl, &iid_dev, (void **)&d);
    if (d) d->lpVtbl->Release(d);                       /* the list keeps it alive */
    return d;
}
static int rb_ready(ID3D12Device *d) {
    if (g_rbp) return 1;
    pthread_mutex_lock(&g_rb_lock);
    if (!g_rb && d) {
        D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd; memset(&rd, 0, sizeof rd);
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = (UINT64)RB_N * 8; rd.Height = 1; rd.DepthOrArraySize = 1;
        rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource *r = NULL;
        if (d->lpVtbl->CreateCommittedResource(d, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &iid_res, (void **)&r) >= 0 && r) {
            void *p = NULL; D3D12_RANGE all = { 0, (SIZE_T)RB_N * 8 };
            if (r->lpVtbl->Map(r, 0, &all, &p) >= 0 && p) { g_rb = r; g_rbp = p; w64_log("gpu passes: timer on (4 MB readback ring)"); }
            else r->lpVtbl->Release(r);
        }
        if (!g_rbp) { static int said; if (!said++) w64_log("gpu passes: could not make the readback buffer; timer off"); g_on = 0; }
    }
    pthread_mutex_unlock(&g_rb_lock);
    return g_rbp != NULL;
}

static void stamp(void *cl, List *l, Tag t) {
    if (l->n >= MAXQ - 1) return;                       /* list too long: the rest goes uncounted */
    if (!l->qh) {
        ID3D12Device *d = device_of(cl);
        if (!d || !rb_ready(d)) { l->bad = 1; return; }
        D3D12_QUERY_HEAP_DESC qd = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, MAXQ, 0 };
        if (d->lpVtbl->CreateQueryHeap(d, &qd, &iid_qh, (void **)&l->qh) < 0 || !l->qh) { l->qh = NULL; l->bad = 1; return; }
    }
    ((ID3D12GraphicsCommandList *)cl)->lpVtbl->EndQuery((ID3D12GraphicsCommandList *)cl, l->qh, D3D12_QUERY_TYPE_TIMESTAMP, l->n);
    l->tags[l->n++] = t;
}

/* before a Dispatch (kind 1) or ExecuteIndirect (kind 2); kind 0 = back to drawing (after one) */
void br12_gt_mark(void *cl, int kind, unsigned x, unsigned y, unsigned z) {
    if (!gt_live()) return;
    List *l = list_of(cl);
    if (!l || l->bad || !l->on) return;
    Tag t;
    if (kind) { memset(&t, 0, sizeof t); t.kind = (uint8_t)kind; t.x = x; t.y = y; t.z = z; t.pso = l->pso; }
    else t = l->gfx;
    stamp(cl, l, t);
}
void br12_gt_draw(void *cl) {
    if (!gt_live()) return;
    List *l = list_of(cl);
    if (!l || l->bad || !l->on) return;
    if (!l->n || l->tags[l->n - 1].kind) stamp(cl, l, l->gfx);
    if (l->n) l->tags[l->n - 1].draws++;
}
void br12_gt_om(void *cl, unsigned nrt, const D3D12_CPU_DESCRIPTOR_HANDLE *rtv, size_t dsv) {
    if (!gt_live()) return;
    List *l = list_of(cl);
    if (!l || l->bad || !l->on) return;
    uint32_t wh = nrt && rtv ? view_wh(rtv[0].ptr) : 0;
    if (!wh) wh = view_wh(dsv);
    memset(&l->gfx, 0, sizeof l->gfx);
    l->gfx.nrt = (uint8_t)nrt; l->gfx.w = (uint16_t)wh; l->gfx.h = (uint16_t)(wh >> 16);
    stamp(cl, l, l->gfx);
}
void br12_gt_pso(void *cl, void *pso) {
    List *l = list_of(cl);                           /* always: the shader throttle needs it */
    if (l) l->pso = pso_id(pso);
}
void br12_gt_reset(void *cl) {
    List *l = list_of(cl);
    if (!l) return;
    if (l->rec) { free(l->rec_tags); l->rec_tags = NULL; l->rec = 0; }   /* closed but never submitted */
    l->n = 0; l->pso = 0; memset(&l->gfx, 0, sizeof l->gfx);
    l->on = gt_live();
}
void br12_gt_close(void *cl) {
    List *l = list_of(cl);
    if (!l || !l->on) return;
    l->on = 0;
    if (l->bad || l->n < 1 || !l->qh) return;
    ID3D12GraphicsCommandList *g = cl;
    g->lpVtbl->EndQuery(g, l->qh, D3D12_QUERY_TYPE_TIMESTAMP, l->n);      /* end of the last segment */
    unsigned n = l->n + 1;
    pthread_mutex_lock(&g_rb_lock);
    if (g_rb_next + n > RB_N) g_rb_next = 0;
    uint64_t off = g_rb_next; g_rb_next += n;
    pthread_mutex_unlock(&g_rb_lock);
    g->lpVtbl->ResolveQueryData(g, l->qh, D3D12_QUERY_TYPE_TIMESTAMP, 0, n, g_rb, off * 8);
    if (l->rec) free(l->rec_tags);
    l->rec_tags = malloc(sizeof(Tag) * l->n);
    if (!l->rec_tags) { l->rec = 0; return; }
    memcpy(l->rec_tags, l->tags, sizeof(Tag) * l->n);
    l->rec_n = n; l->rec_off = off; l->rec = 1;
}

/* ------------------------------------------------------------ submitted records */
typedef struct { Tag *tags; unsigned n; uint64_t off; unsigned frame; } Rec;
#define PEND_N 8192
static Rec g_pend[PEND_N];
static unsigned g_pend_head, g_pend_tail;
static pthread_mutex_t g_pend_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_freq;

void br12_gt_submit(void *queue, unsigned n, void *const *lists) {
    if (!lists || !g_rbp) return;                    /* nothing was ever timed */
    if (!g_freq && queue) {
        ID3D12CommandQueue *q = queue;
        D3D12_COMMAND_QUEUE_DESC qd; memset(&qd, 0, sizeof qd); q->lpVtbl->GetDesc(q, &qd);
        UINT64 f = 0;
        if (qd.Type == D3D12_COMMAND_LIST_TYPE_DIRECT && q->lpVtbl->GetTimestampFrequency(q, &f) >= 0) g_freq = f;
    }
    unsigned frame = atomic_load(&br12_presents);
    pthread_mutex_lock(&g_pend_lock);
    for (unsigned i = 0; i < n; i++) {
        List *l = lists[i] ? list_of(lists[i]) : NULL;
        if (!l || !l->rec) continue;
        if (g_pend_head - g_pend_tail >= PEND_N) { free(l->rec_tags); }
        else { g_pend[g_pend_head++ & (PEND_N - 1)] = (Rec){ l->rec_tags, l->rec_n, l->rec_off, frame }; }
        l->rec_tags = NULL; l->rec = 0;
    }
    pthread_mutex_unlock(&g_pend_lock);
}

/* ------------------------------------------------------------ totals, logged every 20 s */
typedef struct { Tag key; uint64_t ticks; uint32_t count; uint64_t draws; } Agg;
#define AG_N 4096
static Agg g_ag[AG_N];
static uint64_t g_ag_total;
static unsigned g_ag_frames0;
static double g_ag_t0;
static uint64_t tag_hash(const Tag *t) {
    uint64_t h = t->kind * 0x9E3779B97F4A7C15ull;
    h = (h ^ t->x) * 0xff51afd7ed558ccdull; h = (h ^ t->y) * 0xff51afd7ed558ccdull; h = (h ^ t->z) * 0xc4ceb9fe1a85ec53ull;
    h = (h ^ t->pso) * 0xff51afd7ed558ccdull; h = (h ^ t->w ^ (uint64_t)t->h << 16 ^ (uint64_t)t->nrt << 32) * 0xc4ceb9fe1a85ec53ull;
    return h ^ h >> 29;
}
static int same(const Tag *a, const Tag *b) {
    return a->kind == b->kind && a->x == b->x && a->y == b->y && a->z == b->z && a->pso == b->pso && a->w == b->w && a->h == b->h && a->nrt == b->nrt;
}
static void add(const Tag *t, uint64_t dt) {
    Tag k = *t; k.draws = 0;
    for (unsigned i = (unsigned)tag_hash(&k) & (AG_N - 1), n = 0; n < AG_N; i = (i + 1) & (AG_N - 1), n++) {
        if (!g_ag[i].count && !g_ag[i].ticks) { g_ag[i].key = k; }
        else if (!same(&g_ag[i].key, &k)) continue;
        g_ag[i].ticks += dt; g_ag[i].count++; g_ag[i].draws += t->draws;
        return;
    }
}
static int cmp_ag(const void *a, const void *b) {
    uint64_t x = ((const Agg *)a)->ticks, y = ((const Agg *)b)->ticks;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void report(unsigned frames, double secs, int sampled) {
    if (!g_freq || !frames || !g_ag_total) { memset(g_ag, 0, sizeof g_ag); g_ag_total = 0; return; }
    qsort(g_ag, AG_N, sizeof *g_ag, cmp_ag);
    double ms = 1000.0 / (double)g_freq / frames;      /* ticks -> ms per frame */
    char line[1600]; int o = snprintf(line, sizeof line, "gpu passes%s: %.1f ms of GPU work per frame over %u frames (a frame took %.0f ms); top:",
                                      sampled ? " (20 s sample)" : "", g_ag_total * ms, frames, secs * 1000.0 / frames);
    for (int i = 0; i < 12 && g_ag[i].ticks && o < (int)sizeof line - 120; i++) {
        const Agg *a = &g_ag[i]; const Tag *k = &a->key;
        double per = a->ticks * ms; double times = (double)a->count / frames;
        if (per < 0.05) break;
        if (k->kind == 1) o += snprintf(line + o, sizeof line - o, " | dispatch %ux%ux%u cs#%08x %.1f ms (x%.1f)", k->x, k->y, k->z, k->pso, per, times);
        else if (k->kind == 2) o += snprintf(line + o, sizeof line - o, " | indirect max %u #%08x %.1f ms (x%.1f)", k->x, k->pso, per, times);
        else o += snprintf(line + o, sizeof line - o, " | draw %ux%u rt%u %.0f draws %.1f ms (x%.1f)", k->w, k->h, k->nrt, (double)a->draws / frames, per, times);
    }
    w64_log("%s", line);
    memset(g_ag, 0, sizeof g_ag); g_ag_total = 0;
}
static void tw_report(void);
static void mc_report(double secs);
/* the sampling windows (gt_on() off): live 20 s, then the records drain, then the report; next one 100 s later */
static void sample_step(double s, unsigned now) {
    static int mode = -1; static double next, t0, drain; static unsigned f0, frames;
    if (mode < 0) { const char *e = getenv("RT64_GPU_SAMPLE"); mode = !(e && *e == '0'); next = s + 90.0; }
    if (!mode) return;
    int live = atomic_load_explicit(&g_live, memory_order_relaxed);
    if (!live && !drain && s >= next) {
        memset(g_ag, 0, sizeof g_ag); g_ag_total = 0;
        t0 = s; f0 = now; atomic_store(&g_live, 1);
    } else if (live && s - t0 >= 20.0) {
        atomic_store(&g_live, 0); frames = now - f0; drain = s;
    } else if (drain) {
        pthread_mutex_lock(&g_pend_lock); int empty = g_pend_tail == g_pend_head; pthread_mutex_unlock(&g_pend_lock);
        if (empty || s - drain >= 10.0) { report(frames, 20.0, 1); drain = 0; next = s + 100.0; }
    }
}
/* from present_log, on the present thread */
void br12_gt_frame(void) {
    unsigned now = atomic_load(&br12_presents);
    if (!gt_on()) {
        static unsigned tick;
        if ((tick++ & 7) == 0 || atomic_load_explicit(&g_live, memory_order_relaxed)) {
            struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
            sample_step(t.tv_sec + t.tv_nsec / 1e9, now);
        }
    }
    if (!g_rbp) return;
    for (;;) {
        Rec r;
        pthread_mutex_lock(&g_pend_lock);
        int have = g_pend_tail != g_pend_head && g_pend[g_pend_tail & (PEND_N - 1)].frame + 8 <= now;
        if (have) r = g_pend[g_pend_tail++ & (PEND_N - 1)];
        pthread_mutex_unlock(&g_pend_lock);
        if (!have) break;
        const uint64_t *ts = g_rbp + r.off;
        int ok = ts[0] != 0;
        for (unsigned i = 0; ok && i + 1 < r.n; i++) if (ts[i + 1] < ts[i]) ok = 0;
        if (ok && ts[r.n - 1] - ts[0] < g_freq * 10)       /* a list over 10 s of GPU time: not believable */
            for (unsigned i = 0; i + 1 < r.n; i++) { uint64_t dt = ts[i + 1] - ts[i]; add(&r.tags[i], dt); g_ag_total += dt; }
        free(r.tags);
    }
    if (!gt_on()) return;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    double s = t.tv_sec + t.tv_nsec / 1e9;
    if (!g_ag_t0) { g_ag_t0 = s; g_ag_frames0 = now; }
    if (s - g_ag_t0 >= 20.0) { report(now - g_ag_frames0, s - g_ag_t0, 0); tw_report(); mc_report(s - g_ag_t0); g_ag_t0 = s; g_ag_frames0 = now; }
}

/* ------------------------------------------------------------ shader throttle
 * Log f79de98b: in the open world two compute shaders took ~150 ms of every frame's ~160-360 ms
 * of GPU time on the Adreno 610 (dispatch 48x27x16: a screen-tile x depth-slice volume, the shape of
 * volumetric fog / clustered lighting). They are now off by default (0.1.58-0.1.60 ran them every 8th
 * frame, which still gave ~300 ms spikes); with N > 0 they run once every N frames and between runs their output
 * from the last run is reused. The table below is fixed (id as in the "gpu passes" lines, N = 1 normal, 8 = every 8th frame,
 * 0 = never). */
typedef struct { uint32_t id; int every; _Atomic unsigned last; _Atomic unsigned long long skipped, ran; } Tw;
static Tw g_tw[64] = { { 0xdfee7836u, 0 }, { 0xb3411afau, 0 },   /* off by default (user, 2026-12-13): every-8th-frame runs still cost ~300 ms spikes */
                       { 0xd5d291acu, 0 },                        /* cubemap 8x8x6, up to 72 ms/frame (log 907de418); user: "Turn off the cube maps entirely - no reflections is fine" */
                       /* 0.1.101 (user, 2026-12-14: "add the compute shaders to the port by default and set them to 0"):
                          the costliest open-world compute passes in the 0.1.100 GPU profile (57-96 ms per frame) */
                       { 0xe967dfe4u, 0 },                        /* 256x1x1, 7-15 ms, twice per frame */
                       { 0x73fb713cu, 0 },                        /* Nx1x1, up to 13 ms. (0.1.129 had it on as a T-pose guess; it was not that: off again, TJ) */
                       { 0x22090a2cu, 0 },                        /* 4x4x1 reflection filtering, ~4.8 ms */
                       { 0xb77da402u, 0 },                        /* 1x256x1, ~3.5 ms, twice per frame */
                       { 0x89d0c024u, 0 } };                      /* 32x32x1, ~3 ms, twice per frame */
static int g_ntw = 8;
/* 0.1.61: every dispatch with 6 groups in Z (one per cube face) is skipped too, whatever the shader
 * (e.g. cs#22090a2c 4x4x6 filtering the reflection cubemaps; its 4x4x1 / 2x2x1 runs stay).
 * RT64_TW_CUBE=1 turns them back on. */
static int g_cube_off = 1;
static _Atomic unsigned long long g_cube_skipped;
static pthread_once_t g_tw_once = PTHREAD_ONCE_INIT;
static void tw_load(void);
int br12_cube_off(void) { pthread_once(&g_tw_once, tw_load); return g_cube_off; }   /* also the cube-face draw skip (d3d12_bridge.c) */
static void tw_load(void) {
    /* 0.1.73: RT64_TW_* (port_settings.c), over the defaults: fog = the two volumetric
       fog / clustered-lighting shaders (N: run every N frames, 0 off, 1 always), cubecs = the cubemap shader,
       cube 1 = cube-face work back on */
    { const char *e = getenv("RT64_TW_FOG");
      if (e) for (int k = 0; k < g_ntw; k++) if (g_tw[k].id == 0xdfee7836u || g_tw[k].id == 0xb3411afau) g_tw[k].every = atoi(e) < 0 ? 1 : atoi(e); }
    { const char *e = getenv("RT64_TW_CUBECS");
      if (e) for (int k = 0; k < g_ntw; k++) if (g_tw[k].id == 0xd5d291acu) g_tw[k].every = atoi(e) ? 1 : 0; }
    { const char *e = getenv("RT64_TW_SKINCS");   /* 0.1.130: character skinning compute pass (TJ) */
      if (e) for (int k = 0; k < g_ntw; k++) if (g_tw[k].id == 0x73fb713cu) g_tw[k].every = atoi(e) ? 1 : 0; }
    { const char *e = getenv("RT64_TW_CUBE"); if (e) g_cube_off = atoi(e) == 0; }
    char line[512]; int o = snprintf(line, sizeof line, "shader throttle:");
    for (int k = 0; k < g_ntw && o < (int)sizeof line - 48; k++)
        o += g_tw[k].every ? snprintf(line + o, sizeof line - o, " cs#%08x every %d", g_tw[k].id, g_tw[k].every)
                           : snprintf(line + o, sizeof line - o, " cs#%08x off", g_tw[k].id);
    if (g_cube_off && o < (int)sizeof line - 32) o += snprintf(line + o, sizeof line - o, " cube-face dispatches (z=6) off");
    w64_log("%s", line);
}
/* before a Dispatch: 1 = skip it */
int br12_cs_skip(void *cl, unsigned gz) {
    pthread_once(&g_tw_once, tw_load);
    if (g_cube_off && gz == 6) { g_cube_skipped++; return 1; }
    List *l = list_of(cl);
    if (!l || !l->pso) return 0;
    for (int k = 0; k < g_ntw; k++) {
        Tw *t = &g_tw[k];
        if (t->id != l->pso) continue;
        if (t->every == 1) return 0;
        unsigned now = atomic_load(&br12_presents), last = atomic_load(&t->last);
        if (t->every > 0 && (!t->ran || now == last || now - last >= (unsigned)t->every)) {
            atomic_store(&t->last, now); t->ran++; return 0;
        }
        t->skipped++;
        return 1;
    }
    return 0;
}
static void tw_report(void) {
    char line[512]; int o = snprintf(line, sizeof line, "shader throttle:"); int any = 0;
    for (int k = 0; k < g_ntw && o < (int)sizeof line - 64; k++) {
        if (!g_tw[k].ran && !g_tw[k].skipped) continue;
        o += snprintf(line + o, sizeof line - o, " cs#%08x ran %llu, skipped %llu;", g_tw[k].id, (unsigned long long)g_tw[k].ran, (unsigned long long)g_tw[k].skipped);
        any = 1;
    }
    if (g_cube_skipped && o < (int)sizeof line - 48) { o += snprintf(line + o, sizeof line - o, " cube-face dispatches skipped %llu;", (unsigned long long)g_cube_skipped); any = 1; }
    { unsigned long long br12_cube_draws(void); unsigned long long cd = br12_cube_draws();
      if (cd && o < (int)sizeof line - 40) { o += snprintf(line + o, sizeof line - o, " cube-face draws skipped %llu;", cd); any = 1; } }
    if (any) w64_log("%s", line);
}

/* ------------------------------------------------------------ fence polling back-off
 * The streaming thread polls GPU fences in a loop while the GPU is busy. After 64 reads in a row
 * that return the same value from the same fence, each further unchanged read sleeps 100 us, so a
 * busy-wait stops occupying a fast core (the GPU-bound frame rate is unchanged by it). */
static _Thread_local void *t_fence; static _Thread_local uint64_t t_fval; static _Thread_local unsigned t_same;
void br12_fence_poll(void *fence, uint64_t v) {
    if (fence == t_fence && v == t_fval) {
        if (++t_same > 64) { struct timespec ts = { 0, 100000 }; nanosleep(&ts, NULL); }
    } else { t_fence = fence; t_fval = v; t_same = 0; }
}

/* ------------------------------------------------------------ D3D12 calls by method (timer on)
 * Counted in br12_try_call by converter address; logged as libmain.so offsets every 20 s, resolved
 * against the unstripped build to method names. */
#define MC_N 1024
static _Atomic uintptr_t g_mc_key[MC_N];
static _Atomic unsigned long long g_mc_n[MC_N];
void br12_gt_method(void *conv) {
    if (!gt_on()) return;
    uintptr_t p = (uintptr_t)conv;
    for (unsigned i = slot_of(p, MC_N), n = 0; n < MC_N; i = (i + 1) & (MC_N - 1), n++) {
        uintptr_t k = atomic_load_explicit(&g_mc_key[i], memory_order_relaxed);
        if (k == p) { atomic_fetch_add_explicit(&g_mc_n[i], 1, memory_order_relaxed); return; }
        if (!k) { uintptr_t z = 0; if (atomic_compare_exchange_strong(&g_mc_key[i], &z, p) || z == p) { atomic_fetch_add_explicit(&g_mc_n[i], 1, memory_order_relaxed); return; } }
    }
}
#include <dlfcn.h>
static void mc_report(double secs) {
    uintptr_t base = 0; Dl_info di;
    if (dladdr((void *)mc_report, &di)) base = (uintptr_t)di.dli_fbase;
    struct { uintptr_t k; unsigned long long n; } top[10]; int nt = 0;
    for (unsigned i = 0; i < MC_N; i++) {
        uintptr_t k = atomic_load(&g_mc_key[i]); if (!k) continue;
        unsigned long long n = atomic_exchange(&g_mc_n[i], 0); if (!n) continue;
        int full = nt == 10;
        if (full && n <= top[9].n) continue;
        int j = full ? 9 : nt++;
        top[j].k = k; top[j].n = n;
        for (; j > 0 && top[j].n > top[j - 1].n; j--) { __typeof__(top[0]) x = top[j]; top[j] = top[j - 1]; top[j - 1] = x; }
    }
    if (!nt) return;
    char line[700]; int o = snprintf(line, sizeof line, "d3d12 calls per second by method (libmain.so offset):");
    for (int i = 0; i < nt && o < (int)sizeof line - 40; i++)
        o += snprintf(line + o, sizeof line - o, " +%#lx %.0f", (unsigned long)(top[i].k - base), top[i].n / secs);
    w64_log("%s", line);
}
