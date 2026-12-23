/* The port's kernel32 events and semaphores for vkd3d-proton (struct vkd3d_port_sync_ops in
 * tools/vkd3d/vkd3d-proton-port.patch). The game hands ID3D12Fence::SetEventOnCompletion its own
 * event handles and waits on the swapchain's latency handle, so vkd3d-proton signals and creates
 * handles through these instead of Linux eventfds. Field order must match the patch. */
#include "k32.h"
#include <stdint.h>

HANDLE w64_CreateEventA(void *sa, BOOL manual, BOOL initial, LPCSTR name);
HANDLE w64_CreateSemaphoreA(void *sa, LONG init, LONG max, LPCSTR name);
BOOL w64_SetEvent(HANDLE h);
BOOL w64_ReleaseSemaphore(HANDLE h, LONG n, LONG *prev);
DWORD w64_WaitForSingleObject(HANDLE h, DWORD ms);
BOOL w64_CloseHandle(HANDLE h);
BOOL w64_DuplicateHandle(HANDLE sp, HANDLE src, HANDLE dp, HANDLE *dst, DWORD access, BOOL inherit, DWORD opts);

static HANDLE s_create_event(void) { return w64_CreateEventA(NULL, FALSE, FALSE, NULL); }
static HANDLE s_create_semaphore(UINT initial, UINT maximum) { return w64_CreateSemaphoreA(NULL, (LONG)initial, (LONG)maximum, NULL); }
static int s_set_event(HANDLE h) { return w64_SetEvent(h) ? 1 : 0; }
static int s_release_semaphore(HANDLE h, UINT n, int32_t *prev) { LONG p = 0; BOOL ok = w64_ReleaseSemaphore(h, (LONG)n, &p); if (prev) *prev = p; return ok ? 1 : 0; }
static uint32_t s_wait(HANDLE h, uint32_t ms) { return w64_WaitForSingleObject(h, ms); }
static int s_close(HANDLE h) { return w64_CloseHandle(h) ? 1 : 0; }
static HANDLE s_duplicate(HANDLE h) {
    HANDLE d = NULL, self = (HANDLE)(intptr_t)-1;
    return w64_DuplicateHandle(self, h, self, &d, 0, FALSE, 2 /* DUPLICATE_SAME_ACCESS */) ? d : NULL;
}

static const struct {
    HANDLE (*create_event)(void);
    HANDLE (*create_semaphore)(UINT, UINT);
    int (*set_event)(HANDLE);
    int (*release_semaphore)(HANDLE, UINT, int32_t *);
    uint32_t (*wait)(HANDLE, uint32_t);
    int (*close)(HANDLE);
    HANDLE (*duplicate)(HANDLE);
} OPS = { s_create_event, s_create_semaphore, s_set_event, s_release_semaphore, s_wait, s_close, s_duplicate };

const void *rt64_vkd3d_sync_ops(void) { return &OPS; }
