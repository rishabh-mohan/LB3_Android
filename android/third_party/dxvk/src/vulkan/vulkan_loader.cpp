#include "vulkan_loader.h"
#ifdef __ANDROID__
#include <dlfcn.h>
extern "C" void *lb3_open_vulkan(void);
#endif

namespace dxvk::vk {

#ifdef __ANDROID__
  static PFN_vkGetInstanceProcAddr getInstanceProcAddrFn() {
    static PFN_vkGetInstanceProcAddr fn = []() {
      void *h = lb3_open_vulkan();
      return h ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(h, "vkGetInstanceProcAddr")) : nullptr;
    }();
    return fn;
  }
#else
  static PFN_vkGetInstanceProcAddr getInstanceProcAddrFn() {
    return vkGetInstanceProcAddr;
  }
#endif

  PFN_vkVoidFunction LibraryLoader::sym(const char* name) const {
    auto fn = getInstanceProcAddrFn();
    return fn ? fn(nullptr, name) : nullptr;
  }
  
  
  InstanceLoader::InstanceLoader(bool owned, VkInstance instance)
  : m_instance(instance), m_owned(owned) { }
  
  
  PFN_vkVoidFunction InstanceLoader::sym(const char* name) const {
    auto fn = getInstanceProcAddrFn();
    return fn ? fn(m_instance, name) : nullptr;
  }
  
  
  DeviceLoader::DeviceLoader(bool owned, VkInstance instance, VkDevice device)
  : m_getDeviceProcAddr(reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      getInstanceProcAddrFn()(instance, "vkGetDeviceProcAddr"))),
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