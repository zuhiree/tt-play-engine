/*
 * TT Vulkan - TT Play's own Vulkan helper, loaded by Wine as "libvulkan.so.1".
 *
 * It sits between Wine and the phone's real Vulkan loader and adds what Wine
 * and DXVK need but a phone driver (for example Arm Mali) does not offer:
 *   - VK_KHR_wayland_surface + VK_KHR_swapchain that show pictures on TT Display
 *   - VK_EXT_map_memory_placed for 32-bit Windows games
 *   - BC (DXT) texture formats, decoded on the CPU when uploaded
 *   - desktop-only features DXVK asks for, reported and then made safe
 *
 * Copyright (c) 2026 Top Tutorials. MIT License (see LICENSE in this folder).
 */
#ifndef TTVK_H
#define TTVK_H

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WAYLAND_KHR
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TTVK_EXPORT __attribute__((visibility("default")))
#define TTVK_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* ------------------------------------------------------------ logging */
void ttvk_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define TTVK_ERR(...)  ttvk_log(0, __VA_ARGS__)
#define TTVK_INFO(...) ttvk_log(1, __VA_ARGS__)
#define TTVK_DBG(...)  ttvk_log(2, __VA_ARGS__)
/* logs a message only the first time this line runs */
#define TTVK_ONCE(...) do { static int once_; if (!__atomic_exchange_n(&once_, 1, __ATOMIC_RELAXED)) ttvk_log(1, __VA_ARGS__); } while (0)

/* ------------------------------------------------------------ handle map */
typedef struct ttvk_map {
    pthread_mutex_t lock;
    uint64_t *keys;
    void **vals;
    size_t cap, count;
} ttvk_map;

#define TTVK_MAP_INIT { PTHREAD_MUTEX_INITIALIZER, NULL, NULL, 0, 0 }
void  ttvk_map_put(ttvk_map *m, uint64_t key, void *val);
void *ttvk_map_get(ttvk_map *m, uint64_t key);
void *ttvk_map_take(ttvk_map *m, uint64_t key);   /* remove and return */
#define HKEY(h) ((uint64_t)(uintptr_t)(h))

/* ------------------------------------------------------------ objects */
typedef struct ttvk_instance ttvk_instance;
typedef struct ttvk_pdev ttvk_pdev;
typedef struct ttvk_device ttvk_device;

struct ttvk_instance {
    VkInstance handle;
    uint32_t api_version;
    bool real_surface;          /* real VK_KHR_surface was enabled */
    PFN_vkGetInstanceProcAddr gipa;
#define TTVK_INSTANCE_FUNCS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(EnumeratePhysicalDeviceGroups) \
    X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceProperties2) \
    X(GetPhysicalDeviceFeatures) X(GetPhysicalDeviceFeatures2) \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceMemoryProperties2) \
    X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceFormatProperties) X(GetPhysicalDeviceFormatProperties2) \
    X(GetPhysicalDeviceImageFormatProperties) X(GetPhysicalDeviceImageFormatProperties2) \
    X(EnumerateDeviceExtensionProperties) X(CreateDevice) X(GetDeviceProcAddr)
#define X(n) PFN_vk##n n;
    TTVK_INSTANCE_FUNCS(X)
#undef X
};

/* core features (VkPhysicalDeviceFeatures member offsets) TT Vulkan may report
 * as present although the driver lacks them; their use is made safe later. */
struct ttvk_pdev {
    VkPhysicalDevice handle;
    ttvk_instance *inst;
    bool ready;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mem;   /* the driver's real memory types */
    VkPhysicalDeviceFeatures feats;         /* the driver's real features */
    VkPhysicalDeviceFeatures faked;         /* VK_TRUE where TT Vulkan pretends */
    uint32_t queue_family_count;
    VkQueueFamilyProperties qf[16];
    /* the driver's device extensions */
    bool x_swapchain, x_map2, x_placed, x_sem_fd, x_fence_fd, x_tf, x_host_query_reset;
    bool x_ext_host;
    /* what TT Vulkan adds */
    bool emu_bc, emu_placed, emu_map2;
    bool tf_streams_faked, tf_faked, tf_ext_faked;
    uint32_t hidden_host_types;   /* memory types shown without HOST_VISIBLE */
};

typedef struct ttvk_chunk {
    struct ttvk_chunk *next;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *ptr;
    VkDeviceSize size, used;
    bool coherent;
    VkDeviceSize atom;
} ttvk_chunk;

struct ttvk_device {
    VkDevice handle;
    ttvk_pdev *pd;
    ttvk_instance *inst;
    PFN_vkGetDeviceProcAddr gdpa;
    bool en_swapchain, en_sem_fd, en_fence_fd, en_map2;
    bool emu_bc, emu_placed, emu_map2, sanitize;
    VkPhysicalDeviceFeatures enabled;     /* features really enabled on the driver */
    VkQueue any_queue;
    uint32_t any_queue_family;
    pthread_mutex_t lock;                 /* staging chunks */
    ttvk_chunk *free_chunks;
    int free_count;
#define TTVK_DEVICE_FUNCS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(GetDeviceQueue2) X(DeviceWaitIdle) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(CreateImageView) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) X(BindBufferMemory2) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) X(MapMemory2KHR) X(UnmapMemory2KHR) \
    X(FlushMappedMemoryRanges) X(InvalidateMappedMemoryRanges) \
    X(CreateCommandPool) X(DestroyCommandPool) X(ResetCommandPool) \
    X(AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(ResetCommandBuffer) \
    X(CmdPipelineBarrier) X(CmdCopyImageToBuffer) X(CmdCopyBufferToImage) X(CmdCopyImage) \
    X(CmdCopyBufferToImage2) X(CmdCopyImage2) X(CmdCopyImageToBuffer2) \
    X(CmdSetViewport) X(CmdSetScissor) X(CmdSetDepthBias) \
    X(QueueSubmit) X(QueueSubmit2) X(QueueWaitIdle) \
    X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) \
    X(ImportSemaphoreFdKHR) X(ImportFenceFdKHR) \
    X(CreateGraphicsPipelines) X(CmdBeginQuery) X(CmdEndQuery)
#define X(n) PFN_vk##n n;
    TTVK_DEVICE_FUNCS(X)
#undef X
};

typedef struct ttvk_queue {
    ttvk_device *dev;
    uint32_t family;
} ttvk_queue;

/* ------------------------------------------------------------ shared state */
extern ttvk_map ttvk_instances, ttvk_pdevs, ttvk_devices, ttvk_queues;
ttvk_pdev   *ttvk_pdev_get(VkPhysicalDevice pd);
ttvk_device *ttvk_device_get(VkDevice d);
ttvk_queue  *ttvk_queue_get(VkQueue q);
int ttvk_env_int(const char *name, int def);

uint32_t ttvk_find_memory_type(const ttvk_pdev *pd, uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid);

/* ------------------------------------------------------------ WSI (ttvk_wsi.c) */
PFN_vkVoidFunction ttvk_wsi_proc(const char *name);
VkResult ttvk_queue_present(VkQueue queue, const VkPresentInfoKHR *info);

/* ------------------------------------------------------------ memory (ttvk_mem.c) */
PFN_vkVoidFunction ttvk_mem_proc(const char *name);
void ttvk_mem_fill_features(ttvk_pdev *pd, void *pnext_chain);
void ttvk_mem_fill_properties(ttvk_pdev *pd, void *pnext_chain);

/* ------------------------------------------------------------ BC textures (ttvk_bc.c) */
PFN_vkVoidFunction ttvk_bc_proc(const char *name);
bool ttvk_bc_substitute(VkFormat f, VkFormat *sub);
void ttvk_bc_format_properties(ttvk_pdev *pd, VkFormat f, VkFormatProperties *out);
VkResult ttvk_bc_image_format_properties(ttvk_pdev *pd, VkFormat f, VkImageType type, VkImageTiling tiling,
                                         VkImageUsageFlags usage, VkImageCreateFlags flags,
                                         VkImageFormatProperties *out);
void ttvk_bc_device_destroyed(ttvk_device *dev);

/* ------------------------------------------------------------ exported entry point */
TTVK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name);

/* ------------------------------------------------------------ pNext helpers */
const void *ttvk_find_struct(const void *chain, VkStructureType type);

#endif
