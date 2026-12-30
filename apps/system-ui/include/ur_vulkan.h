#ifndef UR_VULKAN_H
#define UR_VULKAN_H

/*
 * Small, Python-ctypes-safe Vulkan discovery ABI.
 *
 * This library loads the system Vulkan loader at runtime and uses only public
 * Vulkan entry points. It creates a VkInstance so the loader can discover
 * installed ICDs, but it never creates a VkDevice, queue, command buffer, or
 * allocation. Kernel DRM drivers and firmware therefore remain outside this
 * library.
 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define URV_MAX_NAME 256
#define URV_MAX_VERSION 64
#define URV_MAX_DRIVER 256
#define URV_MAX_DEVICES 16

enum urv_vendor {
    URV_VENDOR_OTHER = 0,
    URV_VENDOR_INTEL = 0x8086,
    URV_VENDOR_AMD = 0x1002
};

typedef struct urv_device {
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t api_version;
    uint32_t driver_version;
    uint32_t device_type;
    char device_name[URV_MAX_NAME];
    char driver_name[URV_MAX_DRIVER];
    char driver_info[URV_MAX_VERSION];
} urv_device;

/* Returns 0 on success, -1 on failure; use urv_last_error() for details. */
int urv_enumerate_devices(urv_device *devices, size_t capacity, size_t *count);
const char *urv_last_error(void);

#ifdef __cplusplus
}
#endif
#endif
