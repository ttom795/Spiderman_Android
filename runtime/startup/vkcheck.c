/* Vulkan version check of the GPU driver the game will use (the zip in the game folder, or the system's).
 *
 * The game renders through vkd3d-proton (D3D12 on Vulkan), which needs Vulkan 1.3. This asks the driver for the
 * highest version its GPU supports. The answer is kept in <filesDir>/vkcheck.txt keyed by the driver (a zip's
 * folder and meta.json time, or the system build fingerprint): a driver is only loaded again after it changes. */
#include "vkcheck.h"
#include <stdio.h>
#include <string.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <vulkan/vulkan.h>
#include <adrenotools/driver.h>
#include "device.h"
#include "start_log.h"

/* Loads the driver, makes an instance and reads every GPU's apiVersion. Returns the highest one,
 * or 0 when the driver could not be used at all. */
static uint32_t query(const char *dir, const char *lib, const char *tmp, const char *hook, char *gpu, int ngpu) {
    void *h = NULL;
    if (lib[0]) {
        h = adrenotools_open_libvulkan(RTLD_NOW | RTLD_LOCAL, ADRENOTOOLS_DRIVER_CUSTOM, tmp, hook, dir, lib, NULL, NULL);
        if (!h) { ll_line("Vulkan check: could not load the custom driver %s%s", dir, lib); return 0; }
    } else {
        h = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!h) { ll_line("Vulkan check: could not load libvulkan.so"); return 0; }
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr");
    uint32_t best = 0;
    if (gipa) {
        /* The instance version: some packaged drivers (Qualcomm builds) do not return
         * vkEnumerateInstanceVersion from vkGetInstanceProcAddr(NULL, ...), only as an export; and
         * some report the GPU's apiVersion as the instance version the app asked for. So when the
         * driver does not say, ask for 1.4, 1.3, 1.1 in turn: a driver refuses one it cannot do
         * (VK_ERROR_INCOMPATIBLE_DRIVER). */
        PFN_vkEnumerateInstanceVersion eiv = (PFN_vkEnumerateInstanceVersion)gipa(NULL, "vkEnumerateInstanceVersion");
        if (!eiv) eiv = (PFN_vkEnumerateInstanceVersion)dlsym(h, "vkEnumerateInstanceVersion");
        uint32_t iver = 0;
        if (eiv && eiv(&iver) != VK_SUCCESS) iver = 0;
        PFN_vkCreateInstance ci = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
        if (!ci) ci = (PFN_vkCreateInstance)dlsym(h, "vkCreateInstance");
#ifndef VK_API_VERSION_1_4
#define VK_API_VERSION_1_4 VK_MAKE_API_VERSION(0, 1, 4, 0)      /* older Vulkan headers */
#endif
        static const uint32_t tries[] = { VK_API_VERSION_1_4, VK_API_VERSION_1_3, VK_API_VERSION_1_1, VK_API_VERSION_1_0 };
        VkInstance inst = VK_NULL_HANDLE;
        for (int t = 0; ci && t < 4 && !inst; t++) {
            uint32_t want = iver ? (iver >= VK_API_VERSION_1_1 ? iver : VK_API_VERSION_1_0) : tries[t];
            VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "Spider-Man Recompiled", 1, NULL, 0, want };
            VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai, 0, NULL, 0, NULL };
            if (ci(&ii, NULL, &inst) != VK_SUCCESS) inst = VK_NULL_HANDLE;
            else if (!iver) { iver = want; ll_line("Vulkan check: the driver does not report its instance version; it accepts %u.%u",
                                                   VK_API_VERSION_MAJOR(want), VK_API_VERSION_MINOR(want)); }
            if (iver && !inst) break;                      /* it said its version and still refused: give up */
        }
        if (!iver) iver = VK_API_VERSION_1_0;
        if (inst) {
            PFN_vkEnumeratePhysicalDevices epd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
            PFN_vkGetPhysicalDeviceProperties gpp = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
            PFN_vkDestroyInstance di = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
            VkPhysicalDevice pd[8]; uint32_t n = 8;
            if (epd && gpp && epd(inst, &n, pd) >= 0) {
                for (uint32_t i = 0; i < n; i++) {
                    VkPhysicalDeviceProperties p; gpp(pd[i], &p);
                    /* what the GPU offers is capped by what the instance (loader + driver) offers */
                    uint32_t v = p.apiVersion;
                    if (VK_API_VERSION_MAJOR(iver) < VK_API_VERSION_MAJOR(v) ||
                        (VK_API_VERSION_MAJOR(iver) == VK_API_VERSION_MAJOR(v) && VK_API_VERSION_MINOR(iver) < VK_API_VERSION_MINOR(v))) v = iver;
                    if (v > best) { best = v; snprintf(gpu, ngpu, "%s", p.deviceName); }
                    ll_line("Vulkan check: GPU %u \"%s\": device Vulkan %u.%u.%u, driver %#x (instance %u.%u)", i, p.deviceName,
                            VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
                            p.driverVersion, VK_API_VERSION_MAJOR(iver), VK_API_VERSION_MINOR(iver));
                }
            }
            if (di) di(inst, NULL);
        } else ll_line("Vulkan check: vkCreateInstance failed");
    }
    dlclose(h);
    return best;
}

int vkc_check(const char *dir, const char *lib, int *major, int *minor) {
    char key[1400], cache[1100] = "", tmp[1100] = "", hook[1100] = "", gpu[128] = "", files[1024] = "";
    *major = *minor = 0;
    if (lib[0]) {
        struct stat st; char meta[1400]; snprintf(meta, sizeof meta, "%smeta.json", dir);
        long long t = stat(meta, &st) == 0 ? (long long)st.st_mtime : 0;
        snprintf(key, sizeof key, "v2|custom|%s%s|%lld", dir, lib, t);
    } else {
        char fp[PROP_VALUE_MAX] = "";
        __system_property_get("ro.build.fingerprint", fp);
        snprintf(key, sizeof key, "v2|system|%s", fp);
    }
    jb_files_dir(files, sizeof files);
    if (files[0]) {
        snprintf(cache, sizeof cache, "%s/vkcheck.txt", files);
        snprintf(tmp, sizeof tmp, "%s/driver_tmp/", files);
        mkdir(tmp, 0700);
    }
    jb_native_lib_dir(hook, sizeof hook);
    size_t hl = strlen(hook);
    if (hl && hook[hl - 1] != '/' && hl + 1 < sizeof hook) { hook[hl] = '/'; hook[hl + 1] = 0; }

    /* a known driver: the saved answer, no loading */
    FILE *f = cache[0] ? fopen(cache, "r") : NULL;
    if (f) {
        char line[1500]; int known = 0;
        if (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\n")] = 0;
            known = !strcmp(line, key) && fscanf(f, "%d %d", major, minor) == 2;
        }
        fclose(f);
        if (known) {
            ll_line("Vulkan check: %s supports Vulkan %d.%d (saved result)", lib[0] ? lib : "system driver", *major, *minor);
            return *major > 1 || *minor >= 3;
        }
        *major = *minor = 0;
    }
    uint32_t v = query(dir, lib, tmp, hook, gpu, sizeof gpu);
    *major = (int)VK_API_VERSION_MAJOR(v); *minor = (int)VK_API_VERSION_MINOR(v);
    int ok = *major > 1 || (*major == 1 && *minor >= 3);
    ll_line("Vulkan check: %s -> %s", lib[0] ? lib : "system driver", ok ? "OK" : v ? "below 1.3" : "no usable GPU");
    if (v && cache[0] && (f = fopen(cache, "w"))) { fprintf(f, "%s\n%d %d\n%s\n", key, *major, *minor, gpu); fclose(f); }
    return ok;
}
