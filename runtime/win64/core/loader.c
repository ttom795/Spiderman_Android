/* PE32+ loader: maps Spider-Man.exe at its preferred base (identity memory:
 * guest addresses are host addresses) and fills the import address table with
 * thunks (dispatch.c). The base must be free: lifted code has the image's
 * absolute addresses compiled in (relocation code is kept for a future
 * relocatable build).
 * The image is read/write data; it is never executed. */
#include "core_int.h"
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <strings.h>
#include <sys/stat.h>

/* Imports by ordinal. ws2_32's ordinals are fixed (ws2_32.def, unchanged since
 * Winsock 2), and the game imports all of its socket calls that way, so they're
 * translated to the names the shim tables use. Anything else stays "#N". */
static const struct { unsigned ord; const char *name; } WS2_ORD[] = {
    {1,"accept"},{2,"bind"},{3,"closesocket"},{4,"connect"},{5,"getpeername"},{6,"getsockname"},
    {7,"getsockopt"},{8,"htonl"},{9,"htons"},{10,"ioctlsocket"},{11,"inet_addr"},{12,"inet_ntoa"},
    {13,"listen"},{14,"ntohl"},{15,"ntohs"},{16,"recv"},{17,"recvfrom"},{18,"select"},{19,"send"},
    {20,"sendto"},{21,"setsockopt"},{22,"shutdown"},{23,"socket"},{51,"gethostbyaddr"},
    {52,"gethostbyname"},{53,"getprotobyname"},{57,"gethostname"},{111,"WSAGetLastError"},
    {112,"WSASetLastError"},{115,"WSAStartup"},{116,"WSACleanup"},{151,"__WSAFDIsSet"},
};
/* oleaut32's ordinals are fixed too (oleaut32.def). */
static const struct { unsigned ord; const char *name; } OLEAUT_ORD[] = {
    {2,"SysAllocString"},{3,"SysReAllocString"},{4,"SysAllocStringLen"},{5,"SysReAllocStringLen"},
    {6,"SysFreeString"},{7,"SysStringLen"},{8,"VariantInit"},{9,"VariantClear"},{10,"VariantCopy"},
    {11,"VariantCopyInd"},{12,"VariantChangeType"},{149,"SysStringByteLen"},{150,"SysAllocStringByteLen"},
};
const char *rt64_ordinal_name(const char *dll, unsigned ord) {
    if (dll && (!strcasecmp(dll, "OLEAUT32.dll") || !strcasecmp(dll, "OLEAUT32")))
        for (unsigned i = 0; i < sizeof OLEAUT_ORD / sizeof *OLEAUT_ORD; i++)
            if (OLEAUT_ORD[i].ord == ord) return OLEAUT_ORD[i].name;
    if (dll && (!strcasecmp(dll, "WS2_32.dll") || !strcasecmp(dll, "WS2_32")))
        for (unsigned i = 0; i < sizeof WS2_ORD / sizeof *WS2_ORD; i++)
            if (WS2_ORD[i].ord == ord) return WS2_ORD[i].name;
    return NULL;
}

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

RtImage rt64_image;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

int rt64_in_image(uint64_t va) { return va >= rt64_image.base && va < rt64_image.base + rt64_image.size; }

static int read_at(int fd, void *dst, size_t n, off_t off) {
    uint8_t *d = dst;
    while (n) {
        ssize_t r = pread(fd, d, n, off);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; }
        d += r; n -= (size_t)r; off += r;
    }
    return 0;
}

/* Image cache (Android): the PE's sections are not page-aligned in the file (FileAlignment
 * 0x200), so the image is laid out in anonymous memory, which the kernel can never drop:
 * 122 MB, most of it read-only (.text is only read for its jump tables, .rdata, .pdata).
 * With RT64_IMAGE_CACHE set, the laid-out image is written once to that file and mapped
 * MAP_PRIVATE from it: untouched pages are page cache (dropped and re-read under memory
 * pressure), written pages (IAT, .data, .bss) become private copies as before. The key
 * file next to it holds the exe's path, size and mtime; any change rebuilds the cache. */
#define IMAGE_CACHE_VERSION 1
static void image_key(const char *exe, uint32_t size_image, char *out, size_t n) {
    struct stat st;
    if (stat(exe, &st)) { snprintf(out, n, "?"); return; }
    snprintf(out, n, "v%d|%s|%lld|%lld|%u\n", IMAGE_CACHE_VERSION, exe, (long long)st.st_size,
             (long long)st.st_mtime, size_image);
}
static int image_cache_valid(const char *cache, const char *key) {
    char kp[1200], buf[1200]; snprintf(kp, sizeof kp, "%s.key", cache);
    int fd = open(kp, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    ssize_t r = read(fd, buf, sizeof buf - 1); close(fd);
    if (r <= 0) return 0;
    buf[r] = 0;
    return !strcmp(buf, key);
}
static void *image_cache_map(const char *cache, uint64_t pref, uint32_t size_image, int fixed) {
    int fd = open(cache, O_RDONLY | O_CLOEXEC); if (fd < 0) return MAP_FAILED;
    struct stat st;
    if (fstat(fd, &st) || (uint64_t)st.st_size != size_image) { close(fd); return MAP_FAILED; }
    void *m = mmap((void *)(uintptr_t)pref, size_image, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_NORESERVE | (fixed ? MAP_FIXED : MAP_FIXED_NOREPLACE), fd, 0);
    close(fd);
    return m;
}
static int image_cache_write(const char *cache, const char *key, const uint8_t *base, uint32_t size_image) {
    char tmp[1200], kp[1200]; snprintf(tmp, sizeof tmp, "%s.tmp", cache); snprintf(kp, sizeof kp, "%s.key", cache);
    unlink(kp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); if (fd < 0) return -1;
    size_t done = 0;
    while (done < size_image) {
        ssize_t w = write(fd, base + done, size_image - done);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
        done += (size_t)w;
    }
    if (fsync(fd) || close(fd) || rename(tmp, cache)) { unlink(tmp); return -1; }
    fd = open(kp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); if (fd < 0) return -1;
    ssize_t w = write(fd, key, strlen(key)); close(fd);
    return w == (ssize_t)strlen(key) ? 0 : -1;
}

int rt64_load_image(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { rt64_log("loader: cannot open %s (errno %d)", path, errno); return -1; }
    uint8_t hdr[4096];
    if (read_at(fd, hdr, sizeof hdr, 0) || hdr[0] != 'M' || hdr[1] != 'Z') { rt64_log("loader: not an MZ file"); close(fd); return -1; }
    uint32_t pe = rd32(hdr + 0x3C);
    if (pe > sizeof hdr - 0x108 || memcmp(hdr + pe, "PE\0\0", 4)) { rt64_log("loader: no PE header"); close(fd); return -1; }
    const uint8_t *fh = hdr + pe + 4, *oh = fh + 20;
    uint16_t nsec = rd16(fh + 2), ohsize = rd16(fh + 16);
    if (rd16(oh) != 0x20B) { rt64_log("loader: not PE32+"); close(fd); return -1; }
    uint64_t pref = rd64(oh + 24);
    uint32_t size_image = rd32(oh + 56), size_headers = rd32(oh + 60), entry_rva = rd32(oh + 16);
    const uint8_t *dd = oh + 112;                      /* data directories */
    uint32_t imp_rva = rd32(dd + 8), reloc_rva = rd32(dd + 40), reloc_size = rd32(dd + 44);
    uint32_t tls_rva = rd32(dd + 72);

    const char *cache = getenv("RT64_IMAGE_CACHE");
    char key[1300]; image_key(path, size_image, key, sizeof key);
    if (cache && *cache && image_cache_valid(cache, key)) {
        uint8_t *m = image_cache_map(cache, pref, size_image, 0);
        if (m != MAP_FAILED && (uint64_t)(uintptr_t)m == pref) {
            const uint8_t *sec = oh + ohsize;
            for (int i = 0; i < nsec; i++, sec += 40)
                if (rd32(sec + 36) & 0x20000000) { rt64_image.text_rva = rd32(sec + 12); rt64_image.text_size = rd32(sec + 8); }
            close(fd);
            rt64_log("loader: image mapped from the cache %s (pages the game never writes can be dropped under memory pressure)", cache);
            goto mapped;
        }
        if (m != MAP_FAILED) munmap(m, size_image);
        rt64_log("loader: image cache %s could not be mapped; reading the exe", cache);
    }
    {
    /* map: preferred base first, anywhere (relocated) if it's taken */
    uint8_t *base = mmap((void *)(uintptr_t)pref, size_image, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED || (uint64_t)(uintptr_t)base != pref) {
        /* The lifted code has the image's absolute addresses compiled in (every
         * rip-relative operand was resolved at lift time), so the image can only
         * live at its preferred base. The base relocations are kept for a future
         * relocatable build (lifted code adding a base offset). */
        if (base != MAP_FAILED) munmap(base, size_image);
        rt64_log("loader: FATAL: %#llx..%#llx is already in use; the recompiled code needs the image there",
                 (unsigned long long)pref, (unsigned long long)(pref + size_image));
        close(fd); return -1;
    }
    if (read_at(fd, base, size_headers < size_image ? size_headers : size_image, 0)) goto ioerr;
    const uint8_t *sec = oh + ohsize;
    for (int i = 0; i < nsec; i++, sec += 40) {
        char nm[9] = {0}; memcpy(nm, sec, 8);
        uint32_t vsize = rd32(sec + 8), va = rd32(sec + 12), rawsize = rd32(sec + 16), rawptr = rd32(sec + 20), ch = rd32(sec + 36);
        uint32_t n = rawsize < vsize ? rawsize : vsize;
        if (va + (uint64_t)n > size_image) n = size_image - va;
        if (n && read_at(fd, base + va, n, rawptr)) goto ioerr;
        /* the rest of the section (.bss) is already zero: fresh anonymous memory */
        if (ch & 0x20000000) { rt64_image.text_rva = va; rt64_image.text_size = vsize; }
        (void)nm;
    }
    close(fd);
    if (cache && *cache) {
        if (!image_cache_write(cache, key, base, size_image) && image_cache_map(cache, pref, size_image, 1) == (void *)base)
            rt64_log("loader: image written to the cache %s and mapped from it", cache);
        else
            rt64_log("loader: image cache %s not written (errno %d); the image stays in private memory", cache, errno);
    }
    }
mapped:;
    uint8_t *base = (uint8_t *)(uintptr_t)pref;          /* the image only ever lives at its preferred base */

    uint64_t delta = (uint64_t)(uintptr_t)base - pref;
    if (delta && reloc_rva && reloc_size) {
        uint8_t *r = base + reloc_rva, *end = r + reloc_size; unsigned n = 0;
        while (r + 8 <= end) {
            uint32_t page = rd32(r), bs = rd32(r + 4);
            if (bs < 8) break;
            for (uint32_t k = 8; k + 2 <= bs; k += 2) {
                uint16_t e = rd16(r + k);
                if ((e >> 12) == 10) { uint64_t *p = (uint64_t *)(base + page + (e & 0xFFF)); *p += delta; n++; }
                else if ((e >> 12) == 3) { uint32_t *p = (uint32_t *)(base + page + (e & 0xFFF)); *p += (uint32_t)delta; n++; }
            }
            r += bs;
        }
        rt64_log("loader: applied %u relocations (delta %#llx)", n, (unsigned long long)delta);
    }

    rt64_image.base = (uint64_t)(uintptr_t)base;
    rt64_image.size = size_image;
    rt64_image.entry = rt64_image.base + entry_rva;
    rt64_image.path = strdup(path);
    rt64_virt_register(base, size_image, 0x04 /* PAGE_READWRITE */, 1);

    /* imports: every IAT slot gets a thunk */
    unsigned nimp = 0, nmissing = 0;
    for (uint8_t *d = base + imp_rva; imp_rva && rd32(d + 12); d += 20) {
        const char *dll = (const char *)base + rd32(d + 12);
        uint32_t ilt = rd32(d) ? rd32(d) : rd32(d + 16), iat = rd32(d + 16);
        for (uint32_t k = 0;; k++) {
            uint64_t e = rd64(base + ilt + 8 * k);
            if (!e) break;
            char name[128];
            if (e >> 63) {
                const char *on = rt64_ordinal_name(dll, (unsigned)(e & 0xFFFF));
                if (on) snprintf(name, sizeof name, "%s", on);
                else snprintf(name, sizeof name, "#%u", (unsigned)(e & 0xFFFF));
            }
            else snprintf(name, sizeof name, "%s", (const char *)base + (uint32_t)e + 2);
            uint64_t th = rt64_proc_address(dll, name);
            if (!th) { th = rt64_thunk_of(dll, name); nmissing++; }
            *(uint64_t *)(base + iat + 8 * k) = th;
            nimp++;
        }
    }
    rt64_log("loader: %s at %p, entry %#llx, %u imports (%u not implemented yet)", path, (void *)base,
             (unsigned long long)rt64_image.entry, nimp, nmissing);

    if (tls_rva) {
        const uint8_t *t = base + tls_rva;
        rt64_image.tls_start = rd64(t);
        rt64_image.tls_end = rd64(t + 8);
        rt64_image.tls_index_va = rd64(t + 16);
        rt64_image.tls_callbacks_va = rd64(t + 24);
        rt64_image.tls_zero_fill = rd32(t + 32);
        if (rt64_image.tls_index_va) *(uint32_t *)(uintptr_t)rt64_image.tls_index_va = 0;   /* the exe's TLS index: slot 0 */
    }
    return 0;
ioerr:
    rt64_log("loader: read error in %s", path);
    close(fd);
    return -1;
}

/* ------------------------------------------------------------ recompiled DLLs
 * A DLL the game loads that is recompiled like the exe (gen64/<name>/, its own function table):
 * mapped at its preferred base (the lifted code has its addresses compiled in), sections copied,
 * imports bound to the runtime's functions, exceptions registered. modules.c hands out its base
 * as the HMODULE and resolves GetProcAddress from its export table; dispatch.c finds its code. */
static RtGuestDll g_dlls[4]; static int g_ndlls;
/* The DLLs load late (Bink on the first video), after the game has reserved gigabytes: hold
 * their preferred ranges from startup so nothing else can be placed there. */
#define GUEST_DLL_RESERVE_BASE 0x180000000ull
#define GUEST_DLL_RESERVE_SIZE 0x01000000ull           /* 16 MB: bink2w64 needs 0x7b000 */
static int g_reserved;
static void __attribute__((constructor)) guest_dll_reserve(void) {
    void *p = mmap((void *)(uintptr_t)GUEST_DLL_RESERVE_BASE, GUEST_DLL_RESERVE_SIZE, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0);
    if (p == (void *)(uintptr_t)GUEST_DLL_RESERVE_BASE) g_reserved = 1;
    else if (p != MAP_FAILED) munmap(p, GUEST_DLL_RESERVE_SIZE);
}
int  eh_register_image(uint64_t base, uint64_t size) __attribute__((weak));

const RtGuestDll *rt64_guest_dll_of(uint64_t va) {
    for (int i = 0; i < g_ndlls; i++) if (va >= g_dlls[i].base && va < g_dlls[i].base + g_dlls[i].size) return &g_dlls[i];
    return NULL;
}
const RtGuestDll *rt64_guest_dll_named(const char *name) {
    for (int i = 0; i < g_ndlls; i++) if (!strcmp(g_dlls[i].name, name)) return &g_dlls[i];
    return NULL;
}
const RtGuestDll *rt64_load_guest_dll(const char *path, const char *name, const RtFunc *funcs, size_t nfuncs) {
    const RtGuestDll *have = rt64_guest_dll_named(name);
    if (have || g_ndlls >= 4) return have;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { rt64_log("loader: cannot open %s (errno %d)", path, errno); return NULL; }
    uint8_t hdr[4096];
    if (read_at(fd, hdr, sizeof hdr, 0) || hdr[0] != 'M' || hdr[1] != 'Z') { close(fd); rt64_log("loader: %s is not a PE file", path); return NULL; }
    uint32_t pe = rd32(hdr + 0x3C);
    if (pe > sizeof hdr - 0x108 || memcmp(hdr + pe, "PE\0\0", 4)) { close(fd); return NULL; }
    const uint8_t *fh = hdr + pe + 4, *oh = fh + 20;
    uint16_t nsec = rd16(fh + 2), ohsize = rd16(fh + 16);
    if (rd16(oh) != 0x20B) { close(fd); rt64_log("loader: %s is not PE32+", path); return NULL; }
    uint64_t pref = rd64(oh + 24);
    uint32_t size_image = rd32(oh + 56), size_headers = rd32(oh + 60), entry_rva = rd32(oh + 16);
    const uint8_t *dd = oh + 112;
    uint32_t exp_rva = rd32(dd + 0), exp_size = rd32(dd + 4), imp_rva = rd32(dd + 8);
    int in_reserve = g_reserved && pref >= GUEST_DLL_RESERVE_BASE && pref + size_image <= GUEST_DLL_RESERVE_BASE + GUEST_DLL_RESERVE_SIZE;
    uint8_t *base = mmap((void *)(uintptr_t)pref, size_image, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | (in_reserve ? MAP_FIXED : MAP_FIXED_NOREPLACE) | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED || (uint64_t)(uintptr_t)base != pref) {
        if (base != MAP_FAILED) munmap(base, size_image);
        rt64_log("loader: %s: %#llx is in use; the recompiled code needs it there", path, (unsigned long long)pref);
        close(fd); return NULL;
    }
    if (read_at(fd, base, size_headers < size_image ? size_headers : size_image, 0)) goto bad;
    const uint8_t *sec = oh + ohsize;
    for (int i = 0; i < nsec; i++, sec += 40) {
        uint32_t vsize = rd32(sec + 8), va = rd32(sec + 12), rawsize = rd32(sec + 16), rawptr = rd32(sec + 20);
        uint32_t n = rawsize < vsize ? rawsize : vsize;
        if (va + (uint64_t)n > size_image) n = size_image - va;
        if (n && read_at(fd, base + va, n, rawptr)) goto bad;
    }
    close(fd);
    rt64_virt_register(base, size_image, 0x04, 1);
    unsigned nimp = 0, nmissing = 0;
    for (uint8_t *d = base + imp_rva; imp_rva && rd32(d + 12); d += 20) {
        const char *dll = (const char *)base + rd32(d + 12);
        uint32_t ilt = rd32(d) ? rd32(d) : rd32(d + 16), iat = rd32(d + 16);
        for (uint32_t k = 0;; k++) {
            uint64_t e = rd64(base + ilt + 8 * k);
            if (!e) break;
            char nm[128];
            if (e >> 63) {
                const char *on = rt64_ordinal_name(dll, (unsigned)(e & 0xFFFF));
                if (on) snprintf(nm, sizeof nm, "%s", on); else snprintf(nm, sizeof nm, "#%u", (unsigned)(e & 0xFFFF));
            }
            else snprintf(nm, sizeof nm, "%s", (const char *)base + (uint32_t)e + 2);
            uint64_t th = rt64_proc_address(dll, nm);
            if (!th) { th = rt64_thunk_of(dll, nm); nmissing++; rt64_log("loader: %s imports %s!%s: not implemented", name, dll, nm); }
            *(uint64_t *)(base + iat + 8 * k) = th;
            nimp++;
        }
    }
    if (eh_register_image) eh_register_image((uint64_t)(uintptr_t)base, size_image);
    RtGuestDll *g = &g_dlls[g_ndlls];
    snprintf(g->name, sizeof g->name, "%s", name);
    g->base = (uint64_t)(uintptr_t)base; g->size = size_image; g->entry = entry_rva ? g->base + entry_rva : 0;
    g->exp_rva = exp_rva; g->exp_size = exp_size; g->funcs = funcs; g->nfuncs = nfuncs;
    __atomic_store_n(&g_ndlls, g_ndlls + 1, __ATOMIC_RELEASE);
    rt64_log("loader: %s at %p, entry %#llx, %u imports (%u not implemented), %zu recompiled functions", path, (void *)base,
             (unsigned long long)g->entry, nimp, nmissing, nfuncs);
    return g;
bad:
    close(fd); munmap(base, size_image);
    rt64_log("loader: read error in %s", path);
    return NULL;
}
/* An export of a recompiled DLL by name (forwarders are not followed). */
uint64_t rt64_guest_dll_export(const RtGuestDll *g, const char *name) {
    if (!g || !g->exp_rva) return 0;
    const uint8_t *b = (const uint8_t *)(uintptr_t)g->base, *ed = b + g->exp_rva;
    uint32_t nnames = rd32(ed + 24), funcs = rd32(ed + 28), names = rd32(ed + 32), ords = rd32(ed + 36), ordbase = rd32(ed + 16);
    if ((uintptr_t)name < 0x10000) {
        uint32_t i = (uint32_t)(uintptr_t)name - ordbase;
        return i < rd32(ed + 20) ? g->base + rd32(b + funcs + 4 * i) : 0;
    }
    for (uint32_t i = 0; i < nnames; i++)
        if (!strcmp((const char *)b + rd32(b + names + 4 * i), name)) {
            uint32_t rva = rd32(b + funcs + 4 * rd16(b + ords + 2 * i));
            if (rva >= g->exp_rva && rva < g->exp_rva + g->exp_size) return 0;    /* a forwarder */
            return g->base + rva;
        }
    return 0;
}
