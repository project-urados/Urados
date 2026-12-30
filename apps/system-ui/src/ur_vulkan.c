#define _POSIX_C_SOURCE 200809L
#include "ur_vulkan.h"

#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * This file deliberately does not include Vulkan headers or link to the
 * Vulkan loader. It uses only the ABI records needed for discovery and calls
 * the installed ICD's public loader-facing entry point directly.
 */
typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef uint32_t VkResult;
typedef uint32_t VkStructureType;
typedef uint32_t VkFlags;

#define VK_SUCCESS 0u
#define VK_INCOMPLETE 5u
#define VK_MAX_PHYSICAL_DEVICE_NAME_SIZE 256
#define VK_API_VERSION_1_0 ((1u << 22) | (0u << 12) | 0u)
#define VK_STRUCTURE_TYPE_APPLICATION_INFO 0u
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO 1u
#define URV_MAX_ICD_JSON 8192
#define URV_MAX_ICDS 32

typedef struct VkApplicationInfo {
    VkStructureType sType;
    const void *pNext;
    const char *pApplicationName;
    uint32_t applicationVersion;
    const char *pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo;

typedef struct VkInstanceCreateInfo {
    VkStructureType sType;
    const void *pNext;
    VkFlags flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    /* The remaining fields are not consumed. Keep ample storage so the ICD
     * cannot overwrite this ABI shim as Vulkan structures grow. */
    uint8_t unused[4096];
} VkPhysicalDeviceProperties;

typedef void *(*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void (*PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult (*PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
typedef void (*PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties *);
typedef VkResult (*PFN_vkNegotiateLoaderICDInterfaceVersion)(uint32_t *);

static _Thread_local char g_error[256];

static void set_error(const char *message)
{
    (void)snprintf(g_error, sizeof(g_error), "%s", message);
}

const char *urv_last_error(void)
{
    return g_error;
}

static void copy_string(char *destination, size_t capacity, const char *source)
{
    if (capacity != 0)
        (void)snprintf(destination, capacity, "%s", source ? source : "");
}

static int has_suffix(const char *value, const char *suffix)
{
    size_t value_len = strlen(value);
    size_t suffix_len = strlen(suffix);
    return value_len >= suffix_len && strcmp(value + value_len - suffix_len, suffix) == 0;
}

/* Extract a simple JSON string value without pulling in a JSON dependency. */
static int json_string_value(const char *json, const char *key, char *out, size_t out_size)
{
    char needle[128];
    const char *start;
    const char *end;
    size_t length;

    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >= (int)sizeof(needle))
        return -1;
    start = strstr(json, needle);
    if (!start) return -1;
    start = strchr(start + strlen(needle), ':');
    if (!start) return -1;
    start++;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') start++;
    if (*start++ != '"') return -1;
    end = start;
    while (*end && *end != '"') {
        if (*end == '\\' && end[1]) end++;
        end++;
    }
    if (*end != '"') return -1;
    length = (size_t)(end - start);
    if (length == 0 || length >= out_size) return -1;
    memcpy(out, start, length);
    out[length] = '\0';
    return 0;
}

static int read_file(const char *path, char *buffer, size_t size)
{
    FILE *stream = fopen(path, "r");
    size_t length;
    int failed;
    if (!stream) return -1;
    length = fread(buffer, 1, size - 1, stream);
    buffer[length] = '\0';
    failed = ferror(stream);
    fclose(stream);
    return failed ? -1 : 0;
}

static int resolve_icd_path(const char *json_path, const char *library_path,
                            char *resolved, size_t resolved_size)
{
    /* Debian commonly stores a soname such as libvulkan_radeon.so. Resolve
     * those through ld.so; only paths containing a slash are JSON-relative. */
    if (library_path[0] == '/' || !strchr(library_path, '/')) {
        if (snprintf(resolved, resolved_size, "%s", library_path) >= (int)resolved_size)
            return -1;
        return 0;
    }
    {
        char directory[PATH_MAX];
        const char *slash = strrchr(json_path, '/');
        size_t length = slash ? (size_t)(slash - json_path) : 0;
        if (length == 0) {
            if (snprintf(resolved, resolved_size, "%s", library_path) >= (int)resolved_size)
                return -1;
        } else {
            if (length >= sizeof(directory)) return -1;
            memcpy(directory, json_path, length);
            directory[length] = '\0';
            if (snprintf(resolved, resolved_size, "%s/%s", directory, library_path) >=
                (int)resolved_size)
                return -1;
        }
    }
    return 0;
}

static int enumerate_icd(const char *icd_path, urv_device *devices, size_t capacity,
                         size_t *count, int *loaded)
{
    void *icd = NULL;
    PFN_vkGetInstanceProcAddr get_proc;
    PFN_vkCreateInstance create_instance;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkEnumeratePhysicalDevices enumerate;
    PFN_vkGetPhysicalDeviceProperties get_properties;
    PFN_vkNegotiateLoaderICDInterfaceVersion negotiate;
    VkApplicationInfo application_info;
    VkInstanceCreateInfo create_info;
    VkPhysicalDevice physical_devices[URV_MAX_DEVICES];
    uint32_t device_count = URV_MAX_DEVICES;
    VkInstance instance = NULL;
    VkResult result;

    icd = dlopen(icd_path, RTLD_LOCAL | RTLD_NOW);
    if (!icd) return -1;
    *loaded = 1;
    get_proc = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
    if (!get_proc) goto done;
    negotiate = (PFN_vkNegotiateLoaderICDInterfaceVersion)
        dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (negotiate) {
        uint32_t interface_version = 5;
        if (negotiate(&interface_version) != VK_SUCCESS) goto done;
    }
    create_instance = (PFN_vkCreateInstance)get_proc(NULL, "vkCreateInstance");
    if (!create_instance) goto done;

    memset(&application_info, 0, sizeof(application_info));
    application_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application_info.pApplicationName = "Urados GPU bridge";
    application_info.pEngineName = "Urados";
    application_info.apiVersion = VK_API_VERSION_1_0;
    memset(&create_info, 0, sizeof(create_info));
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &application_info;
    result = create_instance(&create_info, NULL, &instance);
    if (result != VK_SUCCESS) goto done;

    destroy_instance = (PFN_vkDestroyInstance)get_proc(instance, "vkDestroyInstance");
    enumerate = (PFN_vkEnumeratePhysicalDevices)get_proc(instance, "vkEnumeratePhysicalDevices");
    get_properties = (PFN_vkGetPhysicalDeviceProperties)
        get_proc(instance, "vkGetPhysicalDeviceProperties");
    if (!destroy_instance || !enumerate || !get_properties) goto destroy;
    result = enumerate(instance, &device_count, physical_devices);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) goto destroy;
    if (device_count > URV_MAX_DEVICES) device_count = URV_MAX_DEVICES;
    for (uint32_t index = 0; index < device_count && *count < URV_MAX_DEVICES; index++) {
        VkPhysicalDeviceProperties properties;
        memset(&properties, 0, sizeof(properties));
        get_properties(physical_devices[index], &properties);
        if (*count < capacity && devices) {
            urv_device *out = &devices[*count];
            memset(out, 0, sizeof(*out));
            out->vendor_id = properties.vendorID;
            out->device_id = properties.deviceID;
            out->api_version = properties.apiVersion;
            out->driver_version = properties.driverVersion;
            out->device_type = properties.deviceType;
            copy_string(out->device_name, sizeof(out->device_name), properties.deviceName);
        }
        (*count)++;
    }

destroy:
    if (destroy_instance && instance) destroy_instance(instance, NULL);
done:
    dlclose(icd);
    return 0;
}

static int enumerate_json_directory(const char *directory, urv_device *devices,
                                    size_t capacity, size_t *count, int *loaded)
{
    DIR *dir = opendir(directory);
    struct dirent *entry;
    char json_path[PATH_MAX];
    char json[URV_MAX_ICD_JSON];
    char library_path[PATH_MAX];
    char resolved[PATH_MAX];
    int result = 0;
    if (!dir) return 0;
    while ((entry = readdir(dir)) != NULL) {
        if (!has_suffix(entry->d_name, ".json")) continue;
        if (snprintf(json_path, sizeof(json_path), "%s/%s", directory, entry->d_name) >=
            (int)sizeof(json_path)) continue;
        if (read_file(json_path, json, sizeof(json)) != 0 ||
            json_string_value(json, "library_path", library_path, sizeof(library_path)) != 0 ||
            resolve_icd_path(json_path, library_path, resolved, sizeof(resolved)) != 0)
            continue;
        if (enumerate_icd(resolved, devices, capacity, count, loaded) != 0)
            result = -1;
    }
    closedir(dir);
    return result;
}

int urv_enumerate_devices(urv_device *devices, size_t capacity, size_t *count)
{
    const char *explicit_icd;
    const char *directories[] = {
        "/etc/vulkan/icd.d",
        "/usr/local/share/vulkan/icd.d",
        "/usr/share/vulkan/icd.d",
    };
    int loaded = 0;

    if (!count || (capacity != 0 && !devices)) {
        set_error("invalid output arguments");
        return -1;
    }
    *count = 0;
    g_error[0] = '\0';
    explicit_icd = getenv("URV_ICD_PATH");
    if (explicit_icd && *explicit_icd) {
        (void)enumerate_icd(explicit_icd, devices, capacity, count, &loaded);
    } else {
        for (size_t index = 0; index < sizeof(directories) / sizeof(directories[0]); index++)
            (void)enumerate_json_directory(directories[index], devices, capacity, count, &loaded);
    }
    if (!loaded) {
        set_error("no loadable Vulkan ICD found; set URV_ICD_PATH or install an ICD JSON");
        return -1;
    }
    return 0;
}
