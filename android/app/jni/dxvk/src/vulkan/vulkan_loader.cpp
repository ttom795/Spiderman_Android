#include "vulkan_loader.h"

#ifdef __ANDROID__
#include <dlfcn.h>
#include <cstdlib>
#include <string>
#include <adrenotools/driver.h>
#include "../util/log/log.h"
#include "../util/util_string.h"
#endif


namespace dxvk::vk {

#ifdef __ANDROID__
  // PORT 0.3: a custom Vulkan driver (Turnip, Mr. Purple's Adreno builds...)
  // chosen in the launcher is loaded with adrenotools. The launcher passes it
  // in LB_DRIVER_DIR / LB_DRIVER_LIB, plus the app's native library dir
  // (where the adrenotools hooks are) in LB_HOOK_DIR and a temp dir.
  static PFN_vkGetInstanceProcAddr loadGetInstanceProcAddr() {
    // Spider-Man port: one Vulkan driver per process, shared with vkd3d-proton (D3D12):
    // libmain.so's rt64_vk_gipa() loads it (custom driver through adrenotools, or the system one).
    if (void* m = dlopen("libmain.so", RTLD_NOW | RTLD_NOLOAD)) {
      auto shared = reinterpret_cast<PFN_vkGetInstanceProcAddr (*)()>(dlsym(m, "rt64_vk_gipa"));
      if (shared) {
        if (PFN_vkGetInstanceProcAddr p = shared()) {
          Logger::info("Port: Vulkan driver shared with D3D12");
          return p;
        }
      }
    }
    const char* dir  = getenv("LB_DRIVER_DIR");
    const char* lib  = getenv("LB_DRIVER_LIB");
    const char* hook = getenv("LB_HOOK_DIR");
    const char* tmp  = getenv("LB_DRIVER_TMP");
    Logger::info(str::format("Port: GPU driver ", dir && *dir ? dir : "(system)", lib && *lib ? lib : ""));
    if (dir && *dir && lib && *lib && hook && *hook) {
      std::string d = dir;
      if (d.back() != '/') d += '/';
      void* h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, tmp, hook,
                                           d.c_str(), lib, nullptr, nullptr);
      if (h) {
        auto p = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(h, "vkGetInstanceProcAddr"));
        if (p) {
          Logger::info(str::format("Port: custom Vulkan driver ", d, lib));
          return p;
        }
      }
      Logger::err(str::format("Port: could not load custom driver ", d, lib, " (", h ? "no vkGetInstanceProcAddr" : dlerror() ? dlerror() : "adrenotools failed", "), using the system driver"));
    }
    return vkGetInstanceProcAddr;
  }

  // Resolved on first use (not at library load) so the result reaches log.txt.
  static PFN_vkVoidFunction VKAPI_PTR GetInstanceProcAddr(VkInstance instance, const char* name) {
    static const PFN_vkGetInstanceProcAddr gipa = loadGetInstanceProcAddr();
    return gipa(instance, name);
  }
#else
  static const PFN_vkGetInstanceProcAddr GetInstanceProcAddr = vkGetInstanceProcAddr;
#endif


  PFN_vkVoidFunction LibraryLoader::sym(const char* name) const {
    return dxvk::vk::GetInstanceProcAddr(nullptr, name);
  }
  
  
  InstanceLoader::InstanceLoader(bool owned, VkInstance instance)
  : m_instance(instance), m_owned(owned) { }
  
  
  PFN_vkVoidFunction InstanceLoader::sym(const char* name) const {
    return dxvk::vk::GetInstanceProcAddr(m_instance, name);
  }
  
  
  DeviceLoader::DeviceLoader(bool owned, VkInstance instance, VkDevice device)
  : m_getDeviceProcAddr(reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      dxvk::vk::GetInstanceProcAddr(instance, "vkGetDeviceProcAddr"))),
    m_device(device), m_owned(owned) { }
  
  
  PFN_vkVoidFunction DeviceLoader::sym(const char* name) const {
    return m_getDeviceProcAddr(m_device, name);
  }
  
  
  LibraryFn::LibraryFn() { }
  LibraryFn::~LibraryFn() { }
  
  
  InstanceFn::InstanceFn(bool owned, VkInstance instance)
  : InstanceLoader(owned, instance) { }
  InstanceFn::~InstanceFn() {
    if (m_owned)
      this->vkDestroyInstance(m_instance, nullptr);
  }
  
  
  DeviceFn::DeviceFn(bool owned, VkInstance instance, VkDevice device)
  : DeviceLoader(owned, instance, device) { }
  DeviceFn::~DeviceFn() {
    if (m_owned)
      this->vkDestroyDevice(m_device, nullptr);
  }
  
}