/* Vulkan HAL for Lepton that gives one app its own Turnip and everything else Android's stock one.
 *
 * Mounted as /vendor/lib64/hw/vulkan.freedreno.so. Android's Vulkan loader dlopens that in each process
 * and calls open() once. Zygote doesn't open it, and Android names a process before its app's code runs. */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <android/log.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <vulkan/vulkan.h>

#include "shim.h"

/* From AOSP's hardware/hardware.h and hardware/hwvulkan.h, whose layout is fixed. */
struct hw_module_t;
struct hw_device_t; /* the start of struct hwvulkan_device_t */
struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id, struct hw_device_t **device);
};
struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    struct hw_module_methods_t *methods;
    void *dso;
    uint64_t reserved[32 - 7];
};
_Static_assert(sizeof(struct hw_module_t) == 248, "hw_module_t layout");
struct hwvulkan_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
    uint64_t reserved[12];
    int (*close)(struct hw_device_t *device);
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
};

#define HARDWARE_MODULE_TAG 0x48574D54 /* HWMT */
#ifndef STOCK
#define STOCK "/vendor/lib64/hw/vulkan.dcl_stock.so"
#endif
#ifndef CUSTOM
#define CUSTOM "/vendor/lib64/hw/vulkan.dcl_custom.so"
#endif
#define APP_PROPERTY "ro.dcl.vulkan.app"
#define LOG(level, ...) __android_log_print(ANDROID_LOG_##level, "dcl-vulkan", __VA_ARGS__)

struct match {
    const char *process;
    int found;
};

/* An app may name its processes anything, but they run as the user that owns its data. */
static int owns_data(const char *package, size_t length)
{
    char path[300];
    struct stat data;
    return snprintf(path, sizeof(path), "/data/data/%.*s", (int)length, package) < (int)sizeof(path) &&
           !stat(path, &data) && data.st_uid == getuid();
}

/* Looks for the process in the property's comma-separated names. "package" covers "package:name" too. */
static void match_process(void *cookie, const char *property, const char *names, uint32_t serial)
{
    struct match *match = cookie;
    (void)property;
    (void)serial;
    while (*names) {
        size_t length = strcspn(names, ",");
        const char *process = match->process;
        int named = !strncmp(process, names, length) && (process[length] == '\0' || process[length] == ':');
        if (length && (named || owns_data(names, length)))
            match->found = 1;
        names += length;
        names += *names == ',';
    }
}

static int is_app(void)
{
    char process[256];
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t size = read(fd, process, sizeof(process) - 1);
    close(fd);
    if (size <= 0)
        return 0;
    process[size] = '\0';
    const prop_info *property = __system_property_find(APP_PROPERTY);
    if (!property)
        return 0;
    /* Unlike __system_property_get, this also reads values over 91 characters. */
    struct match match = {.process = process};
    __system_property_read_callback(property, match_process, &match);
    LOG(INFO, "%s gets the %s driver", process, match.found ? "chosen" : "stock");
    return match.found;
}

/* A Turnip without support for this kernel's GPU driver loads and opens, and only then finds no GPU. */
static int finds_gpu(struct hw_device_t *opened)
{
    struct hwvulkan_device_t *device = (struct hwvulkan_device_t *)opened;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    uint32_t count = 0;
    VkResult result = device->CreateInstance(&info, NULL, &instance);
    if (result != VK_SUCCESS) {
        LOG(ERROR, "the chosen driver made no Vulkan instance: %d", result);
        return 0;
    }
    PFN_vkEnumeratePhysicalDevices enumerate =
        (PFN_vkEnumeratePhysicalDevices)device->GetInstanceProcAddr(instance, "vkEnumeratePhysicalDevices");
    PFN_vkDestroyInstance destroy =
        (PFN_vkDestroyInstance)device->GetInstanceProcAddr(instance, "vkDestroyInstance");
    result = enumerate ? enumerate(instance, &count, NULL) : VK_ERROR_INITIALIZATION_FAILED;
    if (destroy)
        destroy(instance, NULL);
    if (result != VK_SUCCESS || !count)
        LOG(ERROR, "the chosen driver found no GPU: %d", result);
    return result == VK_SUCCESS && count;
}

static int open_driver(const char *path, const char *id, struct hw_device_t **device)
{
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        LOG(ERROR, "%s did not load: %s", path, dlerror());
        return -ENOENT;
    }
    struct hw_module_t *module = dlsym(library, "HMI");
    if (!module || module->tag != HARDWARE_MODULE_TAG || !module->id || strcmp(module->id, "vulkan") ||
        !module->methods || !module->methods->open) {
        LOG(ERROR, "%s is not a Vulkan HAL", path);
        dlclose(library);
        return -EINVAL;
    }
    module->dso = library;
    int error = module->methods->open(module, id, device);
    /* The library stays loaded after a failure: it may have registered thread exit handlers. */
    if (error)
        LOG(ERROR, "%s did not open: %d", path, error);
    return error;
}

/* A process with two drivers: OpenGL ES, which Lepton runs on Vulkan through Mesa's zink, stays on the stock one.
 * Drivers made for phones hide extensions that zink needs, and Android's EGL then crashes. */
static struct {
    struct hwvulkan_device_t device, *stock, *custom;
    _Atomic(VkInstance) instances[256]; /* the custom driver's; an address can come back as a stock one */
} split;

static VkResult split_create(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *allocator, VkInstance *instance)
{
    const VkApplicationInfo *app = info->pApplicationInfo;
    int zink = app && app->pEngineName && !strcmp(app->pEngineName, "mesa zink");
    VkResult result = (zink ? split.stock : split.custom)->CreateInstance(info, allocator, instance);
    if (result != VK_SUCCESS)
        return result;
    for (size_t i = 0; i < sizeof(split.instances) / sizeof(*split.instances); i++) {
        VkInstance old = *instance;
        atomic_compare_exchange_strong(&split.instances[i], &old, NULL);
    }
    for (size_t i = 0; !zink && i < sizeof(split.instances) / sizeof(*split.instances); i++) {
        VkInstance empty = NULL;
        if (atomic_compare_exchange_strong(&split.instances[i], &empty, *instance))
            return result;
    }
    if (zink)
        return result;
    LOG(ERROR, "too many Vulkan instances");
    ((PFN_vkDestroyInstance)split.custom->GetInstanceProcAddr(*instance, "vkDestroyInstance"))(*instance, allocator);
    *instance = NULL;
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

static void split_destroy(VkInstance instance, const VkAllocationCallbacks *allocator)
{
    struct hwvulkan_device_t *driver = split.stock;
    if (!instance)
        return;
    for (size_t i = 0; i < sizeof(split.instances) / sizeof(*split.instances); i++) {
        VkInstance own = instance;
        if (atomic_compare_exchange_strong(&split.instances[i], &own, NULL))
            driver = split.custom;
    }
    ((PFN_vkDestroyInstance)driver->GetInstanceProcAddr(instance, "vkDestroyInstance"))(instance, allocator);
}

static PFN_vkVoidFunction split_get(VkInstance instance, const char *name)
{
    if (!instance && !strcmp(name, "vkCreateInstance"))
        return (PFN_vkVoidFunction)split_create;
    if (instance && !strcmp(name, "vkDestroyInstance"))
        return (PFN_vkVoidFunction)split_destroy;
    for (size_t i = 0; instance && i < sizeof(split.instances) / sizeof(*split.instances); i++)
        if (split.instances[i] == instance)
            return split.custom->GetInstanceProcAddr(instance, name);
    return (instance ? split.stock : split.custom)->GetInstanceProcAddr(instance, name);
}

static int split_close(struct hw_device_t *device)
{
    (void)device;
    split.custom->close((struct hw_device_t *)split.custom);
    return split.stock->close((struct hw_device_t *)split.stock);
}

static int open_split(const char *id, struct hw_device_t **device)
{
    struct hw_device_t *stock;
    if (open_driver(STOCK, id, &stock))
        return 0; /* keep the chosen driver alone */
    split.custom = (struct hwvulkan_device_t *)*device;
    split.stock = (struct hwvulkan_device_t *)stock;
    split.device = *split.custom;
    split.device.close = split_close;
    split.device.CreateInstance = split_create;
    split.device.GetInstanceProcAddr = split_get;
    *device = (struct hw_device_t *)&split.device;
    LOG(INFO, "OpenGL ES stays on the stock driver");
    return 0;
}

static int dispatch_open(const struct hw_module_t *module, const char *id, struct hw_device_t **device)
{
    (void)module;
    if (is_app()) {
        if (!open_driver(CUSTOM, id, device)) {
            if (finds_gpu(*device))
                return 0;
            /* Most Android builds know only Qualcomm's KGSL kernel driver. The shim translates for those. */
            int redirected = shim_attach((void *)((struct hwvulkan_device_t *)*device)->CreateInstance);
            LOG(INFO, "trying the chosen driver through KGSL translation (%d calls redirected)", redirected);
            if (redirected && finds_gpu(*device))
                return open_split(id, device);
            /* Only the device is closed: the library stays loaded, as above. */
            ((struct hwvulkan_device_t *)*device)->close(*device);
            *device = NULL;
        }
        LOG(WARN, "falling back to the stock driver");
    }
    return open_driver(STOCK, id, device);
}

static struct hw_module_methods_t methods = {.open = dispatch_open};

__attribute__((visibility("default"))) struct hw_module_t HMI = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = 0x0001, /* HWVULKAN_MODULE_API_VERSION_0_1 */
    .hal_api_version = 0x0100,    /* HARDWARE_HAL_API_VERSION */
    .id = "vulkan",
    .name = "Decky Compat Loader Vulkan dispatcher",
    .author = "Decky Compat Loader",
    .methods = &methods,
};
