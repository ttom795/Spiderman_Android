/* d3d12.dll: the game's D3D12 entry points, passed on to vkd3d-proton (d3d12_bridge.c).
 *
 * The game's renderer is D3D12-only (its D3D11 path is framework scaffolding that cannot draw the
 * game), so D3D12 runs on Vulkan through vkd3d-proton. StartActivity only starts the game when the
 * selected GPU driver has Vulkan 1.3. */
#include "win64_shim.h"
#include "rt64.h"
#include <stdint.h>

long d3d12br_CreateDevice(void *adapter, uint32_t level, const void *riid, void **out);
long d3d12br_SerializeRootSignature(const void *desc, uint32_t version, void **blob, void **err);
long d3d12br_SerializeVersionedRootSignature(const void *desc, void **blob, void **err);
long d3d12br_CreateRootSignatureDeserializer(int versioned, const void *data, size_t size, const void *riid, void **out);
long d3d12br_GetInterface(const void *clsid, const void *riid, void **out);

#define E_NOINTERFACE_ 0x80004002u

static uint32_t w64_D3D12CreateDevice(void *adapter, uint32_t level, const void *riid, void **out) {
    return (uint32_t)d3d12br_CreateDevice(adapter, level, riid, out);
}
/* No debug layer. */
static uint32_t w64_D3D12GetDebugInterface(const void *riid, void **out) { (void)riid; if (out) *out = NULL; return E_NOINTERFACE_; }
static uint32_t w64_D3D12EnableExperimentalFeatures(uint32_t n, const void *iids, void *structs, const void *sizes) {
    (void)n; (void)iids; (void)structs; (void)sizes; return E_NOINTERFACE_;
}
static uint32_t w64_D3D12SerializeRootSignature(const void *desc, uint32_t version, void **blob, void **err) {
    return (uint32_t)d3d12br_SerializeRootSignature(desc, version, blob, err);
}
static uint32_t w64_D3D12SerializeVersionedRootSignature(const void *desc, void **blob, void **err) {
    return (uint32_t)d3d12br_SerializeVersionedRootSignature(desc, blob, err);
}
static uint32_t w64_D3D12CreateRootSignatureDeserializer(const void *data, size_t size, const void *riid, void **out) {
    return (uint32_t)d3d12br_CreateRootSignatureDeserializer(0, data, size, riid, out);
}
static uint32_t w64_D3D12CreateVersionedRootSignatureDeserializer(const void *data, size_t size, const void *riid, void **out) {
    return (uint32_t)d3d12br_CreateRootSignatureDeserializer(1, data, size, riid, out);
}
static uint32_t w64_D3D12GetInterface(const void *clsid, const void *riid, void **out) {
    return (uint32_t)d3d12br_GetInterface(clsid, riid, out);
}

const W64Shim w64_d3d12_shims[] = {
    W64_SHIM("d3d12.dll", D3D12CreateDevice), W64_SHIM("d3d12.dll", D3D12GetDebugInterface),
    W64_SHIM("d3d12.dll", D3D12EnableExperimentalFeatures), W64_SHIM("d3d12.dll", D3D12SerializeRootSignature),
    W64_SHIM("d3d12.dll", D3D12SerializeVersionedRootSignature), W64_SHIM("d3d12.dll", D3D12CreateRootSignatureDeserializer),
    W64_SHIM("d3d12.dll", D3D12CreateVersionedRootSignatureDeserializer), W64_SHIM("d3d12.dll", D3D12GetInterface),
    { NULL, NULL, NULL }
};
