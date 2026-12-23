/* D3D12 bridge (d3d12_bridge.c, d3d12_thunks.c): the game calls vkd3d-proton's own objects.
 * Compiled with vkd3d-proton's headers (vkd3d_inc/), not the runtime's Windows headers. */
#pragma once
#define COBJMACROS
#include <vulkan/vulkan.h>
#include "vkd3d_windows.h"
#include "vkd3d_d3d12.h"
#include "vkd3d_d3d12sdklayers.h"
#include "vkd3d_dxgi1_5.h"
#include "vkd3d_swapchain_factory.h"
#include "x64.h"
#include <stdint.h>
#include <string.h>

/* Win64 argument i (0 = this): rcx, rdx, r8, r9, then the stack above the return address and the
 * 32-byte shadow space. */
static inline uint64_t br12_arg(CPU *c, int i) {
    static const int R[4] = { 1, 2, 8, 9 };
    return i < 4 ? c->r[R[i]] : *(uint64_t *)(uintptr_t)(c->r[4] + 8 * (uint64_t)(i + 1));
}
static inline float br12_argf(CPU *c, int i) {
    if (i < 4) return c->xmm[i].f[0];
    float f; memcpy(&f, (void *)(uintptr_t)(c->r[4] + 8 * (uint64_t)(i + 1)), 4); return f;
}
static inline double br12_argd(CPU *c, int i) {
    if (i < 4) return c->xmm[i].d[0];
    double d; memcpy(&d, (void *)(uintptr_t)(c->r[4] + 8 * (uint64_t)(i + 1)), 8); return d;
}
/* A value of 1, 2, 4 or 8 bytes is in the slot; anything else is passed by reference on Win64. */
#define W64_ARG(T, c, i) ({ T v_; uint64_t u_ = br12_arg(c, i);                                   \
    if (sizeof(T) <= 8 && (sizeof(T) & (sizeof(T) - 1)) == 0) memcpy(&v_, &u_, sizeof(T));        \
    else memcpy(&v_, (const void *)(uintptr_t)u_, sizeof(T));                                      \
    v_; })

typedef void (*Br12Conv)(CPU *c, void *fn);
typedef struct { const char *name; const GUID *iid; int parent, nslots; const Br12Conv *conv; } Br12Iface;
extern const Br12Iface br12_ifaces[];
extern const int br12_niface;

/* A D3D12 call that failed: logged (first times per method) with the first bytes of its description. */
void br12_failed(const char *method, HRESULT hr, const void *desc);
/* draws, dispatches, ExecuteIndirect, ExecuteCommandLists since start (frame log) */
extern _Atomic unsigned long long br12_stats[4];
void br12_pso_created(HRESULT r);
void br12_viewports(unsigned n, const void *vp);
void br12_dsv_created(void *res, size_t handle);
void br12_om_set(void *cl, unsigned nrt, size_t dsv);
int br12_skip_draw(void *cl);
/* 0.1.112 d3d12_asyncpso.c: graphics pipelines built in the background */
int br12_apso_create(void *device, void *fn, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d, REFIID riid, void **out, HRESULT *hr);
void *br12_apso_resolve(void *cl, void *pso);
void *br12_apso_real(void *pso);
int br12_apso_skip(void *cl);
void br12_register(void *obj, int iface);
int br12_skip_tiny(void *cl, unsigned idx_per_instance);   /* 0.1.103 */
void br12_rtv_created(void *res, size_t handle);
void br12_om_cube(void *cl, unsigned nrt, const D3D12_CPU_DESCRIPTOR_HANDLE *rtv);
void br12_cube_reset(void *cl);
int br12_skip_dsv_clear(void *cl, size_t handle);
int br12_is_atlas(void *res);
const D3D12_HEAP_DESC *br12_heap_desc_fix(const D3D12_HEAP_DESC *d, D3D12_HEAP_DESC *tmp);
void br12_shadow_heap_mark(void *heap);
void br12_heap_created(void *heap, const D3D12_HEAP_DESC *orig);
void br12_heap_plain(void *heap, const D3D12_HEAP_DESC *d);   /* 0.1.132 */
int br12_footprints_fix(void *dev, const void *desc, UINT first, UINT num, UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *lay,
                        UINT *rows, UINT64 *rsz, UINT64 *total, uint64_t ret);   /* 0.1.132; ret: the game's return address (0.1.134) */
void br12_released(void *obj);
void br12_heap_getdesc(void *heap, D3D12_HEAP_DESC *d);
void br12_res_getdesc(void *res, D3D12_RESOURCE_DESC *d);
void br12_res_getdesc1(void *res, D3D12_RESOURCE_DESC1 *d);
int br12_copy_region_fix(void *cl, const D3D12_TEXTURE_COPY_LOCATION **dst, UINT *dx, UINT *dy, const D3D12_TEXTURE_COPY_LOCATION **src, const D3D12_BOX **box, D3D12_TEXTURE_COPY_LOCATION *td, D3D12_TEXTURE_COPY_LOCATION *ts);
void br12_mapped(void *res, UINT sub, void *ptr);
void br12_jobs_reset(void *cl);
void br12_jobs_execute(UINT n, void *const *lists);
int br12_copy_resource_fix(void *cl, void *dst, void *src);
const D3D12_RESOURCE_BARRIER *br12_barriers_fix(UINT n, const D3D12_RESOURCE_BARRIER *b);
/* 0.1.100: how much of the game's big CBV/SRV/UAV descriptor tables it really writes (d3d12_bridge.c) */
void br12_desc_heap_made(void *dev, void *heap, const D3D12_DESCRIPTOR_HEAP_DESC *d);
void br12_desc_note(SIZE_T ptr, UINT count);
void br12_desc_report(void);
const D3D12_SHADER_RESOURCE_VIEW_DESC *br12_srv_fix(void *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *d, D3D12_SHADER_RESOURCE_VIEW_DESC *t);
int br12_is_shrunk(void *res);
void *br12_heap_real(void *dev, void *heap);
int br12_committed_redirect(void *dev, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out, HRESULT *hr);
int br12_placed_redirect(void *dev, void *heap, UINT64 off, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out, HRESULT *hr);
int br12_rs_viewports(void *cl, unsigned n, const D3D12_VIEWPORT *v);
int br12_rs_scissors(void *cl, unsigned n, const D3D12_RECT *r);
void br12_rs_reset(void *cl);
void rt64_pin_fast(const char *who);
const D3D12_RECT *br12_clear_rects(size_t dsv, unsigned n, const D3D12_RECT *r, D3D12_RECT *tmp);
const D3D12_RECT *br12_clear_rtv_rects(size_t rtv, unsigned n, const D3D12_RECT *r, D3D12_RECT *tmp);
void br12_mem_heap(const D3D12_HEAP_DESC *desc, uint64_t ret);
void br12_mem_committed(void *device, const D3D12_HEAP_PROPERTIES *props, const void *desc);
/* 0.1.70: big heaps / committed buffers (>= 16 MB): guest call stack at creation and the game's name for them (SetName) in the log */
/* 0.1.75: CreateCommittedResource1 / 2 (no protected session, no sampler feedback) through the same texture path */
int br12_committed_redirect1(void *dev, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS hf, const void *desc, D3D12_RESOURCE_STATES st,
                             const D3D12_CLEAR_VALUE *cv, void *prot, REFIID riid, void **out, HRESULT *hr, int desc1);
int br12_placed_redirect1(void *dev, void *heap, UINT64 off, const void *desc, D3D12_RESOURCE_STATES st,
                          const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out, HRESULT *hr);
void br12_big_heap(void *heap, const D3D12_HEAP_DESC *d);
void br12_big_res(void *res, const void *desc);
void br12_named(void *obj, const WCHAR *name);
/* Makes obj's vtable callable by the game as interface iface (index into br12_ifaces). */
void br12_register(void *obj, int iface);
/* Same, with the interface named by an IID (unknown IIDs: IUnknown only). */
void br12_register_iid(void *obj, const GUID *iid);

/* GPU pass timer (d3d12_gputime.c; RT64_GPU_PASSES=1) */
void br12_gt_pso_created(void *pso, int kind, const void *desc);
void br12_gt_view(void *res, size_t handle);
void br12_gt_mark(void *cl, int kind, unsigned x, unsigned y, unsigned z);
void br12_gt_draw(void *cl);
void br12_gt_om(void *cl, unsigned nrt, const D3D12_CPU_DESCRIPTOR_HANDLE *rtv, size_t dsv);
void br12_gt_pso(void *cl, void *pso);
void br12_gt_reset(void *cl);
void br12_gt_close(void *cl);
void br12_gt_submit(void *queue, unsigned n, void *const *lists);
void br12_gt_frame(void);
int br12_cs_skip(void *cl, unsigned gz);   /* gz: groups in Z (6 = cube faces) */
void br12_fence_poll(void *fence, uint64_t v);
void br12_gt_method(void *conv);
