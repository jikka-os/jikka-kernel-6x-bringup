#include <stdio.h>
#include <dlfcn.h>
#include <vulkan/vulkan.h>

typedef struct hw_module_methods_t {
    int (*open)(const void *module, const char *id, void **device);
} hw_module_methods_t;
typedef struct hw_module_t {
    uint32_t tag; uint16_t mod_api; uint16_t hal_api;
    const char *id; const char *name; const char *author;
    hw_module_methods_t *methods;
    void *dso; uint64_t reserved[32-7];
} hw_module_t;
typedef struct hw_device_t {
    uint32_t tag; uint32_t version; hw_module_t *module;
    uint64_t reserved[12]; int (*close)(void *device);
} hw_device_t;
typedef struct hwvulkan_device_t {
    hw_device_t common;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
} hwvulkan_device_t;

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/dev/stage/libvulkan_freedreno.so";
    void *h = dlopen(path, RTLD_NOW);
    if (!h) { fprintf(stderr, "dlopen failed: %s\n", dlerror()); return 1; }
    hw_module_t *hmi = dlsym(h, "HMI");
    if (!hmi) { fprintf(stderr, "no HMI\n"); return 1; }
    printf("HMI loaded: id=%s name=%s author=%s\n", hmi->id, hmi->name, hmi->author);
    hwvulkan_device_t *dev = NULL;
    int rc = hmi->methods->open(hmi, "hwvulkan_device", (void**)&dev);
    printf("open() = %d, dev=%p\n", rc, (void*)dev);
    if (rc || !dev) return 2;
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = dev->CreateInstance(&ci, NULL, &inst);
    printf("vkCreateInstance = %d\n", r);
    if (r != VK_SUCCESS) return 3;
    PFN_vkEnumeratePhysicalDevices enumDev = (PFN_vkEnumeratePhysicalDevices)dev->GetInstanceProcAddr(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties getProps = (PFN_vkGetPhysicalDeviceProperties)dev->GetInstanceProcAddr(inst, "vkGetPhysicalDeviceProperties");
    uint32_t cnt = 0;
    enumDev(inst, &cnt, NULL);
    printf("Physical devices: %u\n", cnt);
    if (cnt > 0) {
        VkPhysicalDevice devs[4];
        if (cnt > 4) cnt = 4;
        enumDev(inst, &cnt, devs);
        for (uint32_t i = 0; i < cnt; i++) {
            VkPhysicalDeviceProperties p;
            getProps(devs[i], &p);
            printf("GPU[%u]: %s (Vulkan %u.%u.%u, driverVer=0x%x, vendor=0x%x, dev=0x%x)\n",
                   i, p.deviceName,
                   VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion),
                   p.driverVersion, p.vendorID, p.deviceID);
        }
    }
    return 0;
}
